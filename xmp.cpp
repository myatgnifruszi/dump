#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <objbase.h>
#include <propidl.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <math.h>

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
#include "viewer plugins.h"
}

#define PLUGIN_EXPORT extern "C" __declspec(dllexport)

static HINSTANCE g_module;

struct Lock {
    CRITICAL_SECTION& cs;
    explicit Lock(CRITICAL_SECTION& s) : cs(s) { EnterCriticalSection(&cs); }
    ~Lock() { LeaveCriticalSection(&cs); }
};
struct GlobalMutex {
    CRITICAL_SECTION cs;
    GlobalMutex() { InitializeCriticalSection(&cs); }
};

static bool IsZip(const wchar_t* p) { return lstrcmpiW(PathFindExtensionW(p), L".zip") == 0; }
static bool IsPdf(const wchar_t* p) { return lstrcmpiW(PathFindExtensionW(p), L".pdf") == 0; }

static HANDLE OpenShared(const wchar_t* path, DWORD flags)
{
    return CreateFileW(path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, flags, nullptr);
}

template <class T>
static void Bind(HMODULE dll, T& fn, const char* name)
{
    fn = dll ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name)))
             : nullptr;
}

static HMODULE LoadExiv2()
{
    wchar_t module[32768] = {};
    GetModuleFileNameW(g_module, module, 32768);
    std::wstring path = module;
    path.erase(path.find_last_of(L"\\/") + 1);
    path += L"codec\\exiv2.dll";
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

// ================================================================ XMP (exiv2.dll)
// Runtime bridge to the MSVC x64 build of Exiv2 0.28.x. No headers or import libraries.

#ifndef __x86_64__
#error The exiv2 bridge supports x64 MinGW only.
#endif

// Calls fn(arg). Returns 0 if any exception escapes it. MinGW's catch(...) cannot
// handle MSVC exceptions, so this uses a Windows SEH scope table directly.
extern "C" int XvGuard(void (*fn)(void*), void* arg);
asm(".text\n"
    ".p2align 4\n"
    ".globl XvGuard\n"
    ".def XvGuard; .scl 2; .type 32; .endef\n"
    ".seh_proc XvGuard\n"
    "XvGuard:\n"
    "  subq $40, %rsp\n"
    "  .seh_stackalloc 40\n"
    "  .seh_endprologue\n"
    ".Lxv_try:\n"
    "  movq %rcx, %rax\n"
    "  movq %rdx, %rcx\n"
    "  call *%rax\n"
    "  nop\n"
    ".Lxv_end:\n"
    "  movl $1, %eax\n"
    "  addq $40, %rsp\n"
    "  ret\n"
    ".Lxv_fail:\n"
    "  xorl %eax, %eax\n"
    "  addq $40, %rsp\n"
    "  ret\n"
    "  .seh_handler __C_specific_handler, @except\n"
    "  .seh_handlerdata\n"
    "  .long 1\n"
    "  .rva .Lxv_try, .Lxv_end\n"
    "  .long 1\n"
    "  .rva .Lxv_fail\n"
    "  .text\n"
    "  .seh_endproc\n");

// MSVC release-mode std::string.
struct XvString {
    union { char buf[16]; char* ptr; };
    size_t size, cap;
};
static_assert(sizeof(XvString) == 32, "MSVC std::string ABI");

struct XvCall {
    void* fn;
    void* self;
    XvString* text;
    const uint8_t* data;
    size_t size;
    void* result;
    unsigned version;
};

// Thunks hold no objects with destructors, so unwinding through them is harmless.
static void XvVersion(void* p)
{
    XvCall& c = *static_cast<XvCall*>(p);
    c.version = reinterpret_cast<unsigned (*)()>(c.fn)();
}
static void XvOpen(void* p) // static function returning unique_ptr: hidden result first
{
    XvCall& c = *static_cast<XvCall*>(p);
    typedef void* (*Fn)(void**, const uint8_t*, size_t);
    reinterpret_cast<Fn>(c.fn)(&c.result, c.data, c.size);
}
static void XvReadMetadata(void* p) // Image vtable: 0 destructor, 1 print, 2 read
{
    XvCall& c = *static_cast<XvCall*>(p);
    void** table = *static_cast<void***>(c.self);
    reinterpret_cast<void (*)(void*)>(table[2])(c.self);
}
static void XvDestroy(void* p) // MSVC deleting destructor, inside the DLL's heap
{
    XvCall& c = *static_cast<XvCall*>(p);
    void** table = *static_cast<void***>(c.self);
    reinterpret_cast<void (*)(void*, unsigned)>(table[0])(c.self, 1);
}
static void XvGetXmp(void* p)
{
    XvCall& c = *static_cast<XvCall*>(p);
    c.result = reinterpret_cast<void* (*)(void*)>(c.fn)(c.self);
}
static void XvGetText(void* p) // member returning std::string: this, then result
{
    XvCall& c = *static_cast<XvCall*>(p);
    reinterpret_cast<void (*)(void*, XvString*)>(c.fn)(c.self, c.text);
}

typedef std::vector<std::pair<std::string, std::string>> XvPairs; // key, value (UTF-8)

class Exiv2Api {
    void* open = nullptr;
    void* xmpData = nullptr;
    void* key = nullptr;
    void* toString = nullptr;
    void (*release)(void*) = nullptr;

    // Finds the one export with this decorated-name prefix and suffix.
    static void* Find(HMODULE dll, const char* prefix, const char* suffix)
    {
        const BYTE* base = reinterpret_cast<const BYTE*>(dll);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        const IMAGE_DATA_DIRECTORY& dir =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!dir.VirtualAddress) return nullptr;
        const auto* exports =
            reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
        const DWORD* names =
            reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
        const size_t head = strlen(prefix), tail = strlen(suffix);
        const char* found = nullptr;
        for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
            const char* name = reinterpret_cast<const char*>(base + names[i]);
            const size_t n = strlen(name);
            if (n < head + tail || strncmp(name, prefix, head) ||
                strcmp(name + n - tail, suffix))
                continue;
            if (found) return nullptr; // ambiguous
            found = name;
        }
        return found ? reinterpret_cast<void*>(GetProcAddress(dll, found)) : nullptr;
    }

    std::string Text(void* fn, void* datum) const
    {
        XvString s = {};
        XvCall c = {};
        c.fn = fn;
        c.self = datum;
        c.text = &s;
        if (!XvGuard(XvGetText, &c)) return std::string();
        char* heap = s.cap > 15 ? s.ptr : nullptr;
        std::string result(heap ? heap : s.buf, s.size);
        if (heap) { // MSVC over-aligns blocks of 4096 bytes or more
            if (s.cap + 1 >= 4096) heap = reinterpret_cast<char**>(heap)[-1];
            release(heap);
        }
        return result;
    }

public:
    bool ok = false;

    Exiv2Api()
    {
        const HMODULE dll = LoadExiv2();
        if (!dll) return;
        XvCall version = {};
        version.fn = Find(dll, "?versionNumber@Exiv2@@YA", "XZ");
        if (!version.fn || !XvGuard(XvVersion, &version) ||
            (version.version >> 8) != 0x001C) // 0.28.x only
            return;
        open = Find(dll, "?open@ImageFactory@Exiv2@@SA", "PEBE_K@Z");
        xmpData = Find(dll, "?xmpData@Image@Exiv2@@UEAA", "XZ");
        key = Find(dll, "?key@Xmpdatum@Exiv2@@UEBA", "XZ");
        toString = Find(dll, "?toString@Xmpdatum@Exiv2@@UEBA", "XZ");
        Bind(GetModuleHandleW(L"ucrtbase.dll"), release, "free");
        ok = open && xmpData && key && toString && release;
    }

    // Parses an image or XMP packet held in memory.
    bool Read(const uint8_t* data, size_t size, XvPairs& out) const
    {
        if (!ok || !data || !size) return false;
        XvCall c = {};
        c.fn = open;
        c.data = data;
        c.size = size;
        if (!XvGuard(XvOpen, &c) || !c.result) return false;

        struct Owner {
            XvCall call;
            ~Owner() { XvGuard(XvDestroy, &call); }
        } image = { {} };
        image.call.self = c.result;
        if (!XvGuard(XvReadMetadata, &image.call)) return false;

        XvCall x = {};
        x.fn = xmpData;
        x.self = image.call.self;
        if (!XvGuard(XvGetXmp, &x) || !x.result) return false;

        // XmpData starts with std::vector<Xmpdatum>; Xmpdatum is {vtable, pimpl}.
        struct Range { BYTE* first; BYTE* last; BYTE* end; };
        const Range r = *static_cast<const Range*>(x.result);
        const size_t stride = 2 * sizeof(void*);
        if ((size_t)(r.last - r.first) % stride) return false;
        for (BYTE* p = r.first; p != r.last; p += stride) {
            if (*reinterpret_cast<void**>(p) != *reinterpret_cast<void**>(r.first))
                return false; // layout is not what was expected
            std::string name = Text(key, p);
            if (!name.empty()) out.emplace_back(std::move(name), Text(toString, p));
        }
        return true;
    }
};

static const Exiv2Api& GetExiv2()
{
    static Exiv2Api api;
    return api;
}

// ---- Raw packet search, for containers Exiv2 does not parse

struct XvScan {
    const uint8_t* data;
    size_t from, to;
    bool pdf;
    size_t begin, length;
    bool marked;
};

static void XvScanPackets(void* p) // guarded: mapped files can raise in-page errors
{
    XvScan& s = *static_cast<XvScan*>(p);
    static const char open[] = "<x:xmpmeta", close[] = "</x:xmpmeta>", mark[] = "/Metadata";
    const uint8_t* const end = s.data + s.to;
    for (const uint8_t* at = s.data + s.from; at < end;) {
        const uint8_t* a = std::search(at, end, open, open + 10);
        if (a == end) return;
        const uint8_t* b = std::search(a, end, close, close + 12);
        if (b == end) return;
        b += 12;
        const uint8_t* before = a - std::min<size_t>(512, a - s.data);
        const bool marked = s.pdf && std::search(before, a, mark, mark + 9) != a;
        // PDF: the newest metadata stream wins. Others: the first packet.
        if ((size_t)(b - a) <= 4u * 1024 * 1024 && (marked || !s.marked)) {
            s.begin = a - s.data;
            s.length = b - a;
            s.marked = marked;
            if (!s.pdf) return;
        }
        at = b;
    }
}

struct XvCopy { void* to; const void* from; size_t size; };
static void XvCopyBytes(void* p)
{
    XvCopy& c = *static_cast<XvCopy*>(p);
    memcpy(c.to, c.from, c.size);
}

// Searches the head and tail only, so large videos do not stall the window.
static std::string FindPacket(const uint8_t* data, size_t size, bool pdf)
{
    const size_t window = (pdf ? 32u : 8u) * 1024 * 1024;
    XvScan s = { data, 0, std::min(size, window * (pdf && size <= 2 * window ? 2 : 1)),
                 pdf, 0, 0, false };
    if (!XvGuard(XvScanPackets, &s)) return std::string();
    if (s.to < size && (pdf || !s.length)) {
        s.from = std::max(s.to, size - std::min(size, window));
        s.to = size;
        if (!XvGuard(XvScanPackets, &s)) return std::string();
    }
    std::string packet(s.length, ' ');
    XvCopy copy = { &packet[0], data + s.begin, s.length };
    if (!s.length || !XvGuard(XvCopyBytes, &copy)) return std::string();
    return packet;
}

// ---- Field selection

struct XmpField { std::wstring label, value; };
typedef std::shared_ptr<const std::vector<XmpField>> XmpList;

static std::wstring XmpWide(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)std::max(0, n), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static void XmpReplace(std::string& s, const char* from, const char* to)
{
    const size_t a = strlen(from), b = strlen(to);
    for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + b))
        s.replace(p, a, to);
}

static std::string XmpClean(std::string v)
{
    if (v.compare(0, 6, "lang=\"") == 0) { // LangAlt: keep the default (first) text
        const size_t p = v.find("\" ", 6);
        if (p != std::string::npos) v.erase(0, p + 2);
        const size_t next = v.find(", lang=\"");
        if (next != std::string::npos) v.erase(next);
    }
    XmpReplace(v, "<br>", "\n");
    XmpReplace(v, "\r\n", "\n");
    XmpReplace(v, "\r", "\n");
    const size_t a = v.find_first_not_of(" \t\n");
    if (a == std::string::npos) return std::string();
    v = v.substr(a, v.find_last_not_of(" \t\n") - a + 1);
    // "YYYY:MM:DD " -> "YYYY-MM-DDT"
    bool date = v.size() > 10 && v[4] == ':' && v[7] == ':' && v[10] == ' ';
    for (int i : { 0, 1, 2, 3, 5, 6, 8, 9 }) date = date && v[i] >= '0' && v[i] <= '9';
    if (date) {
        v[4] = v[7] = '-';
        v[10] = 'T';
    }
    return v;
}

static std::string XmpLeaf(const std::string& key)
{
    const size_t slash = key.rfind('/');
    size_t p = slash == std::string::npos ? key.rfind('.') : key.find(':', slash);
    if (p == std::string::npos) p = slash;
    std::string leaf = key.substr(p + 1);
    if (!leaf.empty() && leaf.back() == ']') leaf.erase(leaf.rfind('['));
    return leaf;
}

static XmpList XmpSelect(const XvPairs& raw, const std::vector<std::string>& wanted,
                         bool showMissing)
{
    std::vector<std::vector<size_t>> hits(wanted.size());
    std::vector<char> used(raw.size(), 0);
    std::vector<std::string> values(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        values[i] = XmpClean(raw[i].second);
        // Qualifiers and struct/array parents are not shown; empty values are.
        used[i] = raw[i].first.find('?') != std::string::npos ||
                  values[i].compare(0, 5, "type=") == 0;
    }
    for (size_t w = 0; w < wanted.size(); ++w) { // exact keys and struct members
        const std::string& k = wanted[w];
        for (size_t i = 0; i < raw.size(); ++i) {
            const std::string& have = raw[i].first;
            if (!used[i] && have.size() >= k.size() &&
                StrCmpNIA(have.c_str(), k.c_str(), (int)k.size()) == 0 &&
                (have.size() == k.size() || have[k.size()] == '/' || have[k.size()] == '[')) {
                hits[w].push_back(i);
                used[i] = 1;
            }
        }
    }
    for (size_t w = 0; w < wanted.size(); ++w) { // short tag name fallback
        if (!hits[w].empty()) continue;
        const std::string name = XmpLeaf(wanted[w]);
        // A filled value beats an empty one of the same name.
        for (int pass = 0; pass < 2 && hits[w].empty(); ++pass) {
            for (size_t i = 0; i < raw.size(); ++i) {
                if (!used[i] && (pass == 1 || !values[i].empty()) &&
                    raw[i].first.find('/') == std::string::npos &&
                    lstrcmpiA(XmpLeaf(raw[i].first).c_str(), name.c_str()) == 0) {
                    hits[w].push_back(i);
                    used[i] = 1;
                    break;
                }
            }
        }
    }
    auto fields = std::make_shared<std::vector<XmpField>>();
    const auto add = [&](const std::string& key, const std::string& value) {
        std::wstring label = XmpWide(XmpLeaf(key));
        if (!label.empty()) CharUpperBuffW(&label[0], 1);
        fields->push_back({ label, XmpWide(value) });
    };
    std::vector<char> shown(raw.size(), 0); // entries that get a row
    for (const auto& group : hits)
        for (size_t i : group) shown[i] = 1;
    for (size_t w = 0; w < wanted.size(); ++w) {
        for (size_t i : hits[w]) add(raw[i].first, values[i]);
        if (!showMissing || raw.empty() || !hits[w].empty()) continue;
        // No placeholder if an overlapping wanted line already shows this tag.
        const std::string& k = wanted[w];
        bool covered = false;
        for (size_t i = 0; i < raw.size() && !covered; ++i) {
            const std::string& have = raw[i].first;
            covered = shown[i] && have.size() >= k.size() &&
                      StrCmpNIA(have.c_str(), k.c_str(), (int)k.size()) == 0 &&
                      (have.size() == k.size() || have[k.size()] == '/' ||
                       have[k.size()] == '[');
        }
        if (!covered) add(k, std::string());
    }
    return fields;
}

// ---- Configuration and cache

// XMP-LAYOUT-PATCH
// XMP-V2-PATCH
struct XmpLayout { // 96-DPI units, fractional so physical pixels round-trip exactly
    bool hasPos, hasSize, hasDivider;
    double x, y; // relative to the top-left of the target area
    double w, h, divider; // h is the maximum height budget
};
struct XmpGeometry { int x, y, w, h, divider; }; // physical pixels, screen x/y
enum { kZoneNone, kZoneLeft, kZoneRight, kZoneDivider };
static const int kMinWidth = 120, kMinColumn = 24; // 96-DPI units
static const int kEdgeGrip = 6;

static int XmpPx(double units, UINT dpi) { return (int)lround(units * dpi / 96.0); }

// Locale-independent "a" or "a,b" with optional decimals.
static bool XmpParseUnits(const char* p, double* out, int count)
{
    const auto skip = [&p] { while (*p == ' ' || *p == '\t') ++p; };
    for (int i = 0; i < count; ++i) {
        skip();
        if (i) {
            if (*p++ != ',') return false;
            skip();
        }
        const bool minus = *p == '-';
        if (*p == '-' || *p == '+') ++p;
        double v = 0, place = 1;
        bool digits = false;
        for (; *p >= '0' && *p <= '9'; ++p, digits = true) v = v * 10 + (*p - '0');
        if (*p == '.')
            for (++p; *p >= '0' && *p <= '9'; ++p, digits = true)
                v += (*p - '0') * (place /= 10);
        if (!digits || v > 1000000) return false;
        out[i] = minus ? -v : v;
    }
    skip();
    return *p == '\0';
}

static std::string XmpFormatUnits(double v)
{
    const long n = lround(v * 100), a = n < 0 ? -n : n;
    char s[32];
    if (a % 100)
        snprintf(s, sizeof(s), "%s%ld.%02ld", n < 0 ? "-" : "", a / 100, a % 100);
    else
        snprintf(s, sizeof(s), "%s%ld", n < 0 ? "-" : "", a / 100);
    return s;
}

struct XmpLayoutStore {
    GlobalMutex mutex;
    XmpLayout layout = {};
    std::wstring file; // the .txt chosen by XmpReload
};
static XmpLayoutStore& GetLayoutStore()
{
    static XmpLayoutStore s;
    return s;
}
static XmpLayout CurrentLayout()
{
    XmpLayoutStore& s = GetLayoutStore();
    Lock lock(s.mutex.cs);
    return s.layout;
}

static bool XmpReadText(const wchar_t* path, std::string& text)
{
    const HANDLE f = OpenShared(path, FILE_ATTRIBUTE_NORMAL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER n = {};
    DWORD got = 0;
    bool ok = GetFileSizeEx(f, &n) && n.QuadPart >= 0 && n.QuadPart <= 1024 * 1024;
    if (ok) {
        text.assign((size_t)n.QuadPart, '\0');
        if (!text.empty())
            ok = ReadFile(f, &text[0], (DWORD)text.size(), &got, nullptr) &&
                 got == text.size();
    }
    CloseHandle(f);
    return ok;
}

static bool XmpWriteHandle(HANDLE f, const std::string& text)
{
    DWORD put = 0;
    return WriteFile(f, text.data(), (DWORD)text.size(), &put, nullptr) &&
           put == text.size();
}

static bool XmpWriteText(const std::wstring& path, const std::string& text)
{
    // Preferred: write a temporary file, then swap it in.
    const std::wstring temp = path + L".tmp";
    HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        const bool written = XmpWriteHandle(f, text);
        CloseHandle(f);
        if (written && ReplaceFileW(path.c_str(), temp.c_str(), nullptr,
                                    REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr))
            return true;
        DeleteFileW(temp.c_str());
    }
    // Fallback: overwrite in place (needs write access to the file only).
    f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool ok = XmpWriteHandle(f, text) && SetEndOfFile(f);
    CloseHandle(f);
    return ok;
}

// Rewrites only the @Pos, @Size and @Divider lines; all other bytes are kept.
static void SaveXmpLayout(const XmpLayout& layout)
{
    XmpLayoutStore& s = GetLayoutStore();
    Lock lock(s.mutex.cs);
    s.layout = layout; // kept for this session even if the file is read-only
    if (s.file.empty()) return;

    std::string text;
    if (!XmpReadText(s.file.c_str(), text)) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) return; // never clobber
        text.clear(); // new file: only @Pos, @Size, @Divider
    }
    if (text.compare(0, 2, "\xFF\xFE") == 0 || text.compare(0, 2, "\xFE\xFF") == 0)
        return; // UTF-16 is not supported

    static const char* const keys[3] = { "@Pos=", "@Size=", "@Divider=" };
    const std::string values[3] = {
        "@Pos=" + XmpFormatUnits(layout.x) + "," + XmpFormatUnits(layout.y),
        "@Size=" + XmpFormatUnits(layout.w) + "," + XmpFormatUnits(layout.h),
        "@Divider=" + XmpFormatUnits(layout.divider)
    };

    const char* eol = text.find("\r\n") != std::string::npos ||
                      text.find('\n') == std::string::npos ? "\r\n" : "\n";
    const size_t bom = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    std::string out = text.substr(0, bom);
    bool done[3] = {};
    for (size_t p = bom; p < text.size();) {
        const size_t nl = text.find('\n', p);
        const size_t next = nl == std::string::npos ? text.size() : nl + 1;
        size_t stop = nl == std::string::npos ? text.size() : nl;
        if (stop > p && text[stop - 1] == '\r') --stop;
        const std::string line = text.substr(p, stop - p);
        const size_t a = line.find_first_not_of(" \t");
        int which = -1;
        for (int k = 0; k < 3 && a != std::string::npos; ++k)
            if (StrCmpNIA(line.c_str() + a, keys[k], (int)strlen(keys[k])) == 0)
                which = k;
        if (which < 0) {
            out.append(text, p, next - p);
        } else if (!done[which]) { // later duplicates are dropped
            out += values[which];
            out.append(text, stop, next - stop);
            done[which] = true;
        }
        p = next;
    }
    for (int k = 0; k < 3; ++k) {
        if (done[k]) continue;
        if (out.size() > bom && out.back() != '\n') out += eol;
        out += values[k];
        out += eol;
    }
    if (out != text && !XmpWriteText(s.file, out))
        OutputDebugStringW(L"[xmp] could not save the layout\n");
}

struct XmpStore {
    GlobalMutex mutex; // also serializes every exiv2 call
    std::vector<std::string> wanted;
    bool showMissing = false;     // "@ShowMissing" in xmp.txt
    unsigned long long stamp = 0; // of the file named by XmpLayoutStore::file
    std::unordered_map<std::wstring, XmpList> cache;
};

static unsigned long long XmpStamp(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
    return ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) |
           a.ftLastWriteTime.dwLowDateTime;
}

static void XmpReload(XmpStore& store)
{
    wchar_t module[32768] = {};
    GetModuleFileNameW(g_module, module, 32768);
    std::wstring folder = module;
    const size_t cut = folder.find_last_of(L"\\/") + 1;
    std::wstring name = folder.substr(cut); // e.g. metadata.dll -> metadata.txt
    folder.erase(cut);
    name = name.substr(0, name.rfind(L'.')) + L".txt";

    std::wstring file = folder + name;
    unsigned long long stamp = XmpStamp(file);
    if (!stamp) {
        const std::wstring codec = folder + L"codec\\" + name;
        const unsigned long long other = XmpStamp(codec);
        if (other) {
            file = codec;
            stamp = other;
        }
    }
    XmpLayoutStore& shared = GetLayoutStore();
    Lock layoutLock(shared.mutex.cs); // no save can slip in while reading
    if (file == shared.file && stamp == store.stamp) return;

    std::string text; // stays empty if missing or unreadable
    if (stamp && !XmpReadText(file.c_str(), text)) text.clear();
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    XmpLayout layout = {};

    store.wanted.clear();
    store.showMissing = false;
    for (size_t p = 0; p < text.size();) {
        size_t end = text.find('\n', p);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(p, end - p);
        p = end + 1;
        const size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos || line[a] == '#' || line[a] == ';') continue;
        line = line.substr(a, line.find_last_not_of(" \t\r") - a + 1);
        if (line[0] == '@') { // directives are never tag names
            double v[2] = {};
            if (lstrcmpiA(line.c_str(), "@ShowMissing") == 0) {
                store.showMissing = true;
            } else if (StrCmpNIA(line.c_str(), "@Pos=", 5) == 0) {
                if (XmpParseUnits(line.c_str() + 5, v, 2)) {
                    layout.x = v[0];
                    layout.y = v[1];
                    layout.hasPos = true;
                }
            } else if (StrCmpNIA(line.c_str(), "@Size=", 6) == 0) {
                if (XmpParseUnits(line.c_str() + 6, v, 2) && v[0] > 0 && v[1] > 0) {
                    layout.w = v[0];
                    layout.h = v[1];
                    layout.hasSize = true;
                }
            } else if (StrCmpNIA(line.c_str(), "@Divider=", 9) == 0) {
                if (XmpParseUnits(line.c_str() + 9, v, 1) && v[0] > 0) {
                    layout.divider = v[0];
                    layout.hasDivider = true;
                }
            }
            continue;
        }

        XmpReplace(line, "Xmp.Iptc4xmpCore.", "Xmp.iptc.");
        XmpReplace(line, "Xmp.Iptc4xmpExt.", "Xmp.iptcExt.");
        store.wanted.push_back(line);
    }
    shared.layout = layout;
    shared.file = file;
    store.stamp = stamp;
    store.cache.clear();
}

// Read-only view of a whole file; pages are loaded only when touched.
struct XmpMapping {
    HANDLE file, mapping = nullptr;
    const uint8_t* data = nullptr;
    size_t size = 0;

    explicit XmpMapping(const wchar_t* path)
        : file(OpenShared(path, FILE_ATTRIBUTE_NORMAL))
    {
        LARGE_INTEGER n = {};
        if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &n) || n.QuadPart <= 0)
            return;
        mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping)
            data = static_cast<const uint8_t*>(
                MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
        if (data) size = (size_t)n.QuadPart;
    }
    ~XmpMapping()
    {
        if (data) UnmapViewOfFile(data);
        if (mapping) CloseHandle(mapping);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    XmpMapping(const XmpMapping&) = delete;
    XmpMapping& operator=(const XmpMapping&) = delete;
};

static void XmpParse(const uint8_t* data, size_t size, const wchar_t* name, XvPairs& raw)
{
    if (!data || !size) return;
    const Exiv2Api& api = GetExiv2();
    if (!IsPdf(name) && api.Read(data, size, raw) && !raw.empty())
        return;
    raw.clear();
    std::string packet = FindPacket(data, size, IsPdf(name));
    if (packet.empty()) return;
    packet.append(128, ' '); // Exiv2's XMP type test needs at least 80 bytes
    api.Read(reinterpret_cast<const uint8_t*>(packet.data()), packet.size(), raw);
}

// ================================================================ ZIP entries (7z.dll)

static const GUID kIidUnknown = { 0, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
#define SEVENZIP_IID(name, group, id) \
    static const GUID name = { 0x23170f69, 0x40c1, 0x278a, { 0, 0, 0, group, 0, id, 0, 0 } }

SEVENZIP_IID(IID_SeqInStream, 3, 0x01);
SEVENZIP_IID(IID_SeqOutStream, 3, 0x02);
SEVENZIP_IID(IID_InStream_, 3, 0x03);
SEVENZIP_IID(IID_Progress_, 0, 0x05);
SEVENZIP_IID(IID_InArchive_, 6, 0x60);
SEVENZIP_IID(IID_ExtractCallback_, 6, 0x20);

// Method order is the 7-Zip ABI.
struct ISeqInStream : IUnknown {
    STDMETHOD(Read)(void* data, UINT32 size, UINT32* processed) = 0;
};
struct IInStream_ : ISeqInStream {
    STDMETHOD(Seek)(INT64 offset, UINT32 origin, UINT64* position) = 0;
};
struct ISeqOutStream : IUnknown {
    STDMETHOD(Write)(const void* data, UINT32 size, UINT32* processed) = 0;
};
struct IProgress_ : IUnknown {
    STDMETHOD(SetTotal)(UINT64 total) = 0;
    STDMETHOD(SetCompleted)(const UINT64* done) = 0;
};
struct IExtractCallback_ : IProgress_ {
    STDMETHOD(GetStream)(UINT32 index, ISeqOutStream** out, INT32 mode) = 0;
    STDMETHOD(PrepareOperation)(INT32 mode) = 0;
    STDMETHOD(SetOperationResult)(INT32 result) = 0;
};
struct IInArchive_ : IUnknown {
    STDMETHOD(Open)(IInStream_* stream, const UINT64* maxCheck, IUnknown* callback) = 0;
    STDMETHOD(Close)() = 0;
    STDMETHOD(GetNumberOfItems)(UINT32* count) = 0;
    STDMETHOD(GetProperty)(UINT32 index, PROPID id, PROPVARIANT* value) = 0;
    STDMETHOD(Extract)(const UINT32* indices, UINT32 count, INT32 test,
                       IExtractCallback_* callback) = 0;
};

template <class I>
struct ComObject : I {
    LONG refs = 1;
    virtual ~ComObject() {}
    virtual bool Supports(REFIID iid) = 0;
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == kIidUnknown || Supports(iid)) {
            *out = static_cast<I*>(this);
            this->AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
};

struct FileStream : ComObject<IInStream_> {
    HANDLE file;
    explicit FileStream(HANDLE f) : file(f) {}
    ~FileStream() override { CloseHandle(file); }
    bool Supports(REFIID iid) override
    {
        return iid == IID_InStream_ || iid == IID_SeqInStream;
    }
    STDMETHODIMP Read(void* data, UINT32 size, UINT32* processed) override
    {
        DWORD got = 0;
        const BOOL ok = ReadFile(file, data, size, &got, nullptr);
        if (processed) *processed = got;
        return ok ? S_OK : E_FAIL;
    }
    STDMETHODIMP Seek(INT64 offset, UINT32 origin, UINT64* position) override
    {
        LARGE_INTEGER to, at = {};
        to.QuadPart = offset;
        if (origin > 2 || !SetFilePointerEx(file, to, &at, origin)) return E_FAIL;
        if (position) *position = (UINT64)at.QuadPart;
        return S_OK;
    }
};

struct MemoryStream : ComObject<ISeqOutStream> {
    std::vector<BYTE> data;
    size_t limit = 0;
    bool Supports(REFIID iid) override { return iid == IID_SeqOutStream; }
    STDMETHODIMP Write(const void* src, UINT32 size, UINT32* processed) override
    {
        const size_t take = std::min<size_t>(size, limit - data.size());
        const BYTE* p = static_cast<const BYTE*>(src);
        try { data.insert(data.end(), p, p + take); }
        catch (...) { return E_OUTOFMEMORY; }
        if (processed) *processed = (UINT32)take;
        return take == size ? S_OK : E_ABORT; // stop once the limit is reached
    }
};

struct EntryExtractor : ComObject<IExtractCallback_> {
    UINT32 target;
    MemoryStream* out;
    EntryExtractor(UINT32 index, size_t limit) : target(index), out(new MemoryStream)
    {
        out->limit = limit;
    }
    ~EntryExtractor() override { out->Release(); }
    bool Supports(REFIID iid) override
    {
        return iid == IID_ExtractCallback_ || iid == IID_Progress_;
    }
    STDMETHODIMP SetTotal(UINT64) override { return S_OK; }
    STDMETHODIMP SetCompleted(const UINT64*) override { return S_OK; }
    STDMETHODIMP PrepareOperation(INT32) override { return S_OK; }
    STDMETHODIMP SetOperationResult(INT32) override { return S_OK; }
    STDMETHODIMP GetStream(UINT32 index, ISeqOutStream** stream, INT32 mode) override
    {
        *stream = nullptr;
        if (mode == 0 && index == target) {
            out->AddRef();
            *stream = out;
        }
        return S_OK;
    }
};

typedef HRESULT(WINAPI* CreateObjectFn)(const GUID*, const GUID*, void**);

static CreateObjectFn GetSevenZip()
{
    static const CreateObjectFn create = [] {
        wchar_t module[32768] = {};
        GetModuleFileNameW(g_module, module, 32768);
        std::wstring path = module;
        path.erase(path.find_last_of(L"\\/") + 1);
        path += L"codec\\7z.dll";
        CreateObjectFn fn;
        Bind(LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH),
             fn, "CreateObject");
        return fn;
    }();
    return create;
}

struct ZipPage { UINT32 index; std::wstring name; };

struct ZipArchive {
    IInArchive_* handler = nullptr;
    bool open = false;

    explicit ZipArchive(const wchar_t* path)
    {
        const CreateObjectFn create = GetSevenZip();
        const GUID zip = { 0x23170f69, 0x40c1, 0x278a,
                           { 0x10, 0, 0, 0x01, 0x10, 0x01, 0, 0 } };
        if (!create ||
            create(&zip, &IID_InArchive_, reinterpret_cast<void**>(&handler)) != S_OK)
            return;
        const HANDLE file = OpenShared(path, FILE_ATTRIBUTE_NORMAL);
        if (file == INVALID_HANDLE_VALUE) return;
        FileStream* stream = new FileStream(file);
        const UINT64 maxCheck = 1 << 23;
        open = handler->Open(stream, &maxCheck, nullptr) == S_OK;
        stream->Release();
    }
    ~ZipArchive()
    {
        if (handler) {
            handler->Close();
            handler->Release();
        }
    }
    ZipArchive(const ZipArchive&) = delete;
    ZipArchive& operator=(const ZipArchive&) = delete;

    // Every file outside __MACOSX, in natural order; viewer.cpp must count the same way.
    std::vector<ZipPage> Pages() const
    {
        typedef void (WINAPI* FreeFn)(BSTR);
        static const FreeFn release = [] {
            FreeFn fn;
            Bind(LoadLibraryExW(L"oleaut32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
                 fn, "SysFreeString");
            return fn;
        }();
        std::vector<ZipPage> pages;
        UINT32 count = 0;
        if (!open || handler->GetNumberOfItems(&count) != S_OK) return pages;
        for (UINT32 i = 0; i < count; ++i) {
            PROPVARIANT name = {}, isDir = {};
            handler->GetProperty(i, 3 /* path */, &name);
            handler->GetProperty(i, 6 /* folder */, &isDir);
            const bool folder = isDir.vt == VT_BOOL && isDir.boolVal != VARIANT_FALSE;
            if (name.vt == VT_BSTR && name.bstrVal) {
                if (!folder && !wcsstr(name.bstrVal, L"__MACOSX"))
                    pages.push_back({ i, name.bstrVal });
                if (release) release(name.bstrVal);
            }
        }
        std::sort(pages.begin(), pages.end(), [](const ZipPage& a, const ZipPage& b) {
            return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
        });
        return pages;
    }

    // The start of one entry (all of it, unless it is very large).
    std::vector<BYTE> Read(const ZipPage& page) const
    {
        const size_t limit = 64u * 1024u * 1024u;
        EntryExtractor* callback = new EntryExtractor(page.index, limit);
        handler->Extract(&page.index, 1, 0, callback); // "aborted" at the limit is fine
        std::vector<BYTE> data = std::move(callback->out->data);
        callback->Release();
        return data;
    }
};

// viewer.dll's current ZIP page, read from its window data; -1 if unavailable.
// 104 is the offset of Viewer::page in viewer.cpp (MinGW x64).
static long long XmpShownEntry(HWND viewer)
{
    const BYTE* data =
        reinterpret_cast<const BYTE*>(GetWindowLongPtrW(viewer, GWLP_USERDATA));
    struct Head { void* session; BYTE other[96]; size_t page; } head = {};
    static_assert(sizeof(Head) == 112, "Viewer layout");
    SIZE_T got = 0;
    if (!data || !ReadProcessMemory(GetCurrentProcess(), data, &head, sizeof(head), &got) ||
        got != sizeof(head) || !head.session || head.page > 0x7FFFFFFF)
        return -1;
    return (long long)head.page;
}

// ================================================================ Lookup

static XmpList XmpNotice(const wchar_t* text)
{
    return std::make_shared<std::vector<XmpField>>(
        std::vector<XmpField>{ { L"XMP", text } });
}

// 'entry' is the ZIP page on screen; ignored for other files.
static XmpList LookupXmp(const std::wstring& path, long long entry)
{
    static XmpStore store;
    static std::wstring listed; // the ZIP that 'pages' belongs to
    static std::vector<ZipPage> pages;
    Lock lock(store.mutex.cs);
    XmpReload(store);
    const bool zip = IsZip(path.c_str());
    if (store.wanted.empty() || (zip && entry < 0)) return nullptr;
    if (!GetExiv2().ok)
        return XmpNotice(L"codec\\exiv2.dll did not load (needs 0.28.x MSVC x64)");
    if (zip && !GetSevenZip()) return XmpNotice(L"codec\\7z.dll did not load");

    const std::wstring file = path + L"|" + std::to_wstring(XmpStamp(path));
    const std::wstring id = file + L"|" + std::to_wstring(zip ? entry : 0);
    const auto found = store.cache.find(id);
    if (found != store.cache.end()) return found->second;

    XvPairs raw;
    if (zip) {
        const ZipArchive archive(path.c_str());
        if (!archive.open) return nullptr;
        if (file != listed) {
            pages = archive.Pages();
            listed = file;
        }
        if ((size_t)entry >= pages.size()) return nullptr;
        const std::vector<BYTE> data = archive.Read(pages[(size_t)entry]);
        XmpParse(data.data(), data.size(), pages[(size_t)entry].name.c_str(), raw);
    } else {
        const XmpMapping map(path.c_str());
        XmpParse(map.data, map.size, path.c_str(), raw);
    }
    const XmpList list = XmpSelect(raw, store.wanted, store.showMissing);
    if (store.cache.size() >= 500) store.cache.clear();
    store.cache.emplace(id, list);
    return list;
}

// ================================================================ Overlay window

static const wchar_t kViewerClass[] = L"Viewer"; // the class viewer.dll registers
static const wchar_t kOverlayClass[] = L"XmpOverlay";
static const wchar_t kProp[] = L"XmpOverlayState";
static const UINT kRefresh = WM_APP + 1;

struct Overlay {
    HWND viewer = nullptr, window = nullptr;
    std::wstring path;
    XmpList list;
    long long entry = -1; // ZIP page on screen
    bool pending = false, pressed = false, dirty = false;
    XmpGeometry drawn = {}; // geometry last rendered; h is the height limit
    UINT dpi = 96;          // DPI last rendered
    int drag = kZoneNone;
    XmpGeometry start = {}, live = {}; // physical pixels while dragging
    int anchorX = 0;                   // cursor x of the button press
};

// ---- DPI support, bound at run time

struct XmpDpiApi {
    typedef UINT (WINAPI* ForWindowFn)(HWND);
    typedef BOOL (WINAPI* ParamsFn)(UINT, UINT, PVOID, UINT, UINT);
    typedef HANDLE (WINAPI* SetContextFn)(HANDLE);
    typedef HRESULT (WINAPI* ForMonitorFn)(HMONITOR, int, UINT*, UINT*);
    ForWindowFn forWindow;
    ParamsFn params;
    SetContextFn setContext;
    ForMonitorFn forMonitor;

    XmpDpiApi()
    {
        const HMODULE user = GetModuleHandleW(L"user32.dll");
        Bind(user, forWindow, "GetDpiForWindow");
        Bind(user, params, "SystemParametersInfoForDpi");
        Bind(user, setContext, "SetThreadDpiAwarenessContext");
        Bind(LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
             forMonitor, "GetDpiForMonitor");
    }
};
static const XmpDpiApi& GetDpiApi()
{
    static XmpDpiApi api;
    return api;
}

// Makes cursor, monitor and window coordinates physical pixels on this thread.
struct XmpDpiScope {
    HANDLE previous = nullptr;
    XmpDpiScope()
    {
        const auto set = GetDpiApi().setContext;
        if (!set) return;
        previous = set(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-4))); // PMv2
        if (!previous)
            previous = set(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-3))); // PM
    }
    ~XmpDpiScope() { if (previous) GetDpiApi().setContext(previous); }
    XmpDpiScope(const XmpDpiScope&) = delete;
    XmpDpiScope& operator=(const XmpDpiScope&) = delete;
};

static UINT XmpSystemDpi()
{
    const HDC dc = GetDC(nullptr);
    const int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 0;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi > 0 ? (UINT)dpi : 96;
}

// DPI of the monitor the overlay is confined to.
static UINT XmpDpi(HWND viewer)
{
    const XmpDpiApi& api = GetDpiApi();
    UINT x = 0, y = 0;
    if (api.forMonitor &&
        SUCCEEDED(api.forMonitor(MonitorFromWindow(viewer, MONITOR_DEFAULTTONEAREST),
                                 0 /* effective */, &x, &y)) && x)
        return x;
    if (api.forWindow) {
        const UINT dpi = api.forWindow(viewer);
        if (dpi) return dpi;
    }
    return XmpSystemDpi();
}

// ---- Geometry

static int XmpClamp(int v, int lo, int hi) { return std::max(lo, std::min(v, hi)); }

static bool HasClass(HWND hwnd, const wchar_t* wanted)
{
    wchar_t name[64] = {};
    return GetClassNameW(hwnd, name, 64) && lstrcmpiW(name, wanted) == 0;
}

static RECT XmpMonitorRect(HWND viewer)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(viewer, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcMonitor;
}

// The whole monitor for the standalone viewer, else the viewer pane.
static RECT TargetArea(HWND viewer)
{
    RECT area = XmpMonitorRect(viewer);
    if (!HasClass(GetAncestor(viewer, GA_ROOT), L"dopus.viewpicframe"))
        GetWindowRect(viewer, &area);
    return area;
}

// Applies DPI scaling, defaults and monitor bounds to a saved layout.
// The bottom edge is clamped later, once the fitted height is known.
static XmpGeometry ResolveGeometry(HWND viewer, const XmpLayout& l)
{
    const RECT m = XmpMonitorRect(viewer);
    const RECT area = TargetArea(viewer);
    const UINT dpi = XmpDpi(viewer);
    const int monW = std::max<int>(1, m.right - m.left);
    const int monH = std::max<int>(1, m.bottom - m.top);
    const int minW = std::min(XmpPx(kMinWidth, dpi), monW);
    const int minCol = std::min(XmpPx(kMinColumn, dpi), minW / 2);

    XmpGeometry g = {};
    g.w = XmpClamp(l.hasSize ? XmpPx(l.w, dpi) : monW / 3, minW, monW);
    g.h = XmpClamp(l.hasSize ? XmpPx(l.h, dpi) : monH / 2, 1, monH);
    g.divider = XmpClamp(l.hasDivider ? XmpPx(l.divider, dpi) : g.w / 2,
                         minCol, g.w - minCol);
    g.x = XmpClamp(area.left + (l.hasPos ? XmpPx(l.x, dpi) : 0), m.left, m.right - g.w);
    g.y = XmpClamp(area.top + (l.hasPos ? XmpPx(l.y, dpi) : 0), m.top, m.bottom - 1);
    return g;
}

// ---- Mouse

static bool PrimaryDown() // GetAsyncKeyState reports physical buttons
{
    const int key = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    return (GetAsyncKeyState(key) & 0x8000) != 0;
}

static POINT CursorPoint()
{
    POINT p = { -1000000, -1000000 }; // hits nothing if the query fails
    GetCursorPos(&p);
    return p;
}

// Callers hold an XmpDpiScope, so everything here is in physical pixels.
static int HitZone(const Overlay& o, POINT p)
{
    RECT r = {};
    if (!IsWindowVisible(o.window) || !GetWindowRect(o.window, &r) || !PtInRect(&r, p))
        return kZoneNone;
    const int x = p.x - r.left;
    const int edge = XmpPx(kEdgeGrip, o.dpi);
    if (x < edge) return kZoneLeft;
    if (x >= (r.right - r.left) - edge) return kZoneRight;
    if (x >= o.drawn.divider - 1 && x <= o.drawn.divider + 1) return kZoneDivider;
    return kZoneNone;
}

static void SetSizeCursor() { SetCursor(LoadCursorW(nullptr, IDC_SIZEWE)); }

static void SetClickThrough(HWND window, bool on)
{
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    const LONG_PTR wanted = on ? style | WS_EX_TRANSPARENT
                               : style & ~(LONG_PTR)WS_EX_TRANSPARENT;
    if (wanted != style) SetWindowLongPtrW(window, GWL_EXSTYLE, wanted);
}

static void BeginDrag(Overlay& o, int zone, int x)
{
    o.anchorX = x;
    o.start = o.live = ResolveGeometry(o.viewer, CurrentLayout());
    o.drag = zone;
    SetClickThrough(o.window, false);
    // Mouse capture is only reliable for the foreground window's thread.
    SetForegroundWindow(GetAncestor(o.viewer, GA_ROOT));
    SetCapture(o.window);
    SetSizeCursor();
}

static void EndDrag(Overlay& o)
{
    if (o.drag == kZoneNone) return;
    o.drag = kZoneNone; // first: ReleaseCapture re-enters through WM_CAPTURECHANGED
    if (GetCapture() == o.window) ReleaseCapture();
    const XmpGeometry g = o.live, s = o.start;
    if (g.x == s.x && g.w == s.w && g.divider == s.divider) return; // unchanged

    // Only overwrite what the drag changed, so temporary clamps are not persisted.
    const RECT area = TargetArea(o.viewer);
    const double unit = 96.0 / o.dpi;
    XmpLayout out = CurrentLayout();
    if (!out.hasPos || g.x != s.x || g.w != s.w) out.x = (g.x - area.left) * unit;
    if (!out.hasPos) out.y = (g.y - area.top) * unit;
    if (!out.hasSize || g.w != s.w) out.w = g.w * unit;
    if (!out.hasSize) out.h = g.h * unit;
    if (!out.hasDivider || g.divider != s.divider) out.divider = g.divider * unit;
    out.hasPos = out.hasSize = out.hasDivider = true;
    SaveXmpLayout(out);
}

// ---- Drawing

static bool Render(Overlay& o, const XmpGeometry& g, const RECT& mon, UINT dpi)
{
    const int width = g.w;
    const int label = g.divider - 1, valueX = g.divider + 2;
    if (width <= valueX || label <= 0 || g.h <= 0) return false;

    NONCLIENTMETRICSW ncm = {};
    ncm.cbSize = sizeof(ncm);
    const XmpDpiApi& api = GetDpiApi();
    if (!api.params ||
        !api.params(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi)) {
        if (!SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
            return false;
        // These metrics are already at system DPI, so scale relative to that.
        ncm.lfMessageFont.lfHeight =
            MulDiv(ncm.lfMessageFont.lfHeight, (int)dpi, (int)XmpSystemDpi());
    }
    ncm.lfMessageFont.lfQuality = ANTIALIASED_QUALITY; // gray coverage, no color fringes
    HFONT font = CreateFontIndirectW(&ncm.lfMessageFont);
    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ oldFont = SelectObject(dc, font);
    TEXTMETRICW tm = {};
    GetTextMetricsW(dc, &tm);
    const int line = std::max<int>(1, tm.tmHeight);
    const UINT wrap = DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL;
    const int monH = std::max<int>(1, mon.bottom - mon.top);
    const int maxHeight = std::min(monH, std::max(g.h, line + 2));

    const std::vector<XmpField>& fields = *o.list;
    std::vector<int> lines;
    std::vector<char> cut(fields.size(), 0);
    long long total = 0;
    for (const XmpField& f : fields) {
        RECT r = { 0, 0, width - valueX, 0 };
        DrawTextW(dc, f.value.c_str(), -1, &r, wrap | DT_CALCRECT);
        lines.push_back(std::max<int>(1, (r.bottom + line - 1) / line));
        total += (long long)lines.back() * line;
    }
    while (total > maxHeight - 2) {
        const auto tallest = std::max_element(lines.begin(), lines.end());
        if (tallest == lines.end() || *tallest <= 1) break;
        --*tallest;
        cut[tallest - lines.begin()] = 1;
        total -= line;
    }

    // Lay out whole lines first: 1 px above the first row, 1 px below the last.
    size_t count = 0;
    int bottom = 1;
    for (; count < fields.size(); ++count) {
        const int room = (maxHeight - 1 - bottom) / line;
        if (room <= 0) break;
        if (lines[count] > room) {
            lines[count] = room;
            cut[count] = 1;
        }
        bottom += lines[count] * line;
    }
    const int finalHeight = bottom + 1;
    const int top = XmpClamp(g.y, mon.top, mon.bottom - finalHeight);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -finalHeight;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bitmap) {
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        int y = 1;
        for (size_t i = 0; i < count; ++i) {
            const int h = lines[i] * line;
            RECT left = { 0, y, label, y + line };
            RECT right = { valueX, y, width, y + h };
            DrawTextW(dc, fields[i].label.c_str(), -1, &left,
                      DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            DrawTextW(dc, fields[i].value.c_str(), -1, &right,
                      wrap | (cut[i] ? DT_END_ELLIPSIS : 0));
            y += h;
        }
        GdiFlush();
        // White text on black gives coverage c. Put it over a 0xAA black backdrop.
        BYTE* p = static_cast<BYTE*>(bits);
        for (size_t i = 0; i < (size_t)width * finalHeight; ++i, p += 4) {
            const unsigned c = p[1];
            p[0] = p[1] = p[2] = (BYTE)c;
            p[3] = (BYTE)(c + 0xAA * (255 - c) / 255);
        }
        POINT to = { g.x, top }, from = { 0, 0 };
        SIZE size = { width, finalHeight };
        BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        ok = UpdateLayeredWindow(o.window, nullptr, &to, &size, dc, &from, 0,
                                 &blend, ULW_ALPHA) != FALSE;
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
    }
    SelectObject(dc, oldFont);
    DeleteObject(font);
    DeleteDC(dc);
    if (ok) {
        o.drawn = g;
        o.dpi = dpi;
    }
    return ok;
}

static void Refresh(Overlay& o)
{
    const XmpDpiScope aware;
    if (IsZip(o.path.c_str())) { // follow page changes
        const long long entry = XmpShownEntry(o.viewer);
        if (entry != o.entry) {
            o.entry = entry;
            o.pending = true;
        }
    }
    if (o.pending) {
        o.pending = false;
        o.list = LookupXmp(o.path, o.entry);
        o.dirty = true;
        wchar_t text[64];
        wsprintfW(text, L"[xmp] fields: %u\n",
                  o.list ? (unsigned)o.list->size() : 0u);
        OutputDebugStringW(text);
    }
    const HWND root = GetAncestor(o.viewer, GA_ROOT);
    if (!o.list || o.list->empty() || o.pressed || !IsWindowVisible(o.viewer) ||
        IsIconic(root)) {
        EndDrag(o);
        ShowWindow(o.window, SW_HIDE);
        return;
    }
    const RECT mon = XmpMonitorRect(o.viewer);
    const UINT dpi = XmpDpi(o.viewer);
    const XmpGeometry g =
        o.drag ? o.live : ResolveGeometry(o.viewer, CurrentLayout());
    if (o.dirty || dpi != o.dpi || g.w != o.drawn.w || g.h != o.drawn.h ||
        g.divider != o.drawn.divider) {
        if (!Render(o, g, mon, dpi)) {
            o.dirty = true;
            ShowWindow(o.window, SW_HIDE);
            return;
        }
        o.dirty = false;
    } else { // a move needs no repaint
        RECT r = {};
        GetWindowRect(o.window, &r);
        const int y = XmpClamp(g.y, mon.top, mon.bottom - (r.bottom - r.top));
        if (g.x != r.left || y != r.top)
            SetWindowPos(o.window, nullptr, g.x, y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    const bool top = (GetWindowLongPtrW(root, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    const bool mine = (GetWindowLongPtrW(o.window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    if (top != mine)
        SetWindowPos(o.window, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!IsWindowVisible(o.window)) ShowWindow(o.window, SW_SHOWNOACTIVATE);
}

// Always computed from the drag's start, so repeated or merged events are harmless.
static void DragUpdate(Overlay& o)
{
    const XmpDpiScope aware;
    POINT p = {};
    if (!o.drag || !GetCursorPos(&p)) return;
    const int dx = p.x - o.anchorX;
    const RECT m = XmpMonitorRect(o.viewer);
    XmpGeometry g = o.start; // already inside the monitor
    const int minW = std::min(XmpPx(kMinWidth, o.dpi), g.w);
    const int minCol = std::min(XmpPx(kMinColumn, o.dpi), minW / 2);
    if (o.drag == kZoneLeft) { // the right edge stays put
        const int right = g.x + g.w;
        g.x = XmpClamp(g.x + dx, m.left, right - minW);
        g.w = right - g.x;
    } else if (o.drag == kZoneRight) {
        g.w = XmpClamp(g.w + dx, minW, m.right - g.x);
    } else {
        g.divider += dx;
    }
    g.divider = XmpClamp(g.divider, minCol, g.w - minCol);
    o.live = g;
    Refresh(o); // repaints at once
}

// The window is click-through except while the cursor is on an interactive zone.
// HTTRANSPARENT alone cannot pass clicks to other threads or processes.
static void PollMouse(Overlay& o)
{
    const XmpDpiScope aware;
    if (o.drag) { // WM_MOUSEMOVE drives the drag; this only ends an orphaned one
        if (!PrimaryDown()) {
            DragUpdate(o);
            EndDrag(o);
        }
        return;
    }
    if (PrimaryDown()) return; // do not interfere with a press or drag elsewhere
    SetClickThrough(o.window, HitZone(o, CursorPoint()) == kZoneNone);
}

static LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    const XmpDpiScope aware; // physical pixels for every message below
    Overlay* o = reinterpret_cast<Overlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCHITTEST) {
        const POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
        return o && (o->drag || HitZone(*o, p)) ? HTCLIENT : HTTRANSPARENT;
    }
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (o) {
        try {
            switch (msg) {
            case WM_TIMER:
                if (wp == 2) PollMouse(*o);
                else Refresh(*o);
                return 0;
            case kRefresh:
                Refresh(*o);
                return 0;
            case 0x02E0: // WM_DPICHANGED
                o->dirty = true;
                PostMessageW(hwnd, kRefresh, 0, 0);
                return 0;
            case WM_SETCURSOR:
                if (!o->drag && !HitZone(*o, CursorPoint())) break;
                SetSizeCursor();
                return TRUE;
            case WM_LBUTTONDOWN: {
                // Use the press position, not where the cursor has moved to since.
                POINT at = { (short)LOWORD(lp), (short)HIWORD(lp) };
                ClientToScreen(hwnd, &at);
                const int zone = HitZone(*o, at);
                if (zone) {
                    BeginDrag(*o, zone, at.x);
                    DragUpdate(*o);
                }
                return 0;
            }
            case WM_MOUSEMOVE:
                if (o->drag) {
                    SetSizeCursor(); // no WM_SETCURSOR while captured
                    DragUpdate(*o);
                }
                return 0;
            case WM_LBUTTONUP:
                DragUpdate(*o);
                EndDrag(*o);
                return 0;
            case WM_CAPTURECHANGED:
                EndDrag(*o);
                return 0;
            }
        } catch (...) { o->list.reset(); }
    }
    if (o && msg == WM_NCDESTROY) o->window = nullptr;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Creates the overlay, or recreates it if the viewer moved to another frame.
static void EnsureWindow(Overlay& o)
{
    const XmpDpiScope aware; // a window keeps the awareness it was created with
    const HWND root = GetAncestor(o.viewer, GA_ROOT);
    if (o.window && GetWindow(o.window, GW_OWNER) == root) return;
    if (o.window) DestroyWindow(o.window);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = g_module;
    wc.lpszClassName = kOverlayClass;
    RegisterClassW(&wc);
    o.window = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kOverlayClass, L"", WS_POPUP, 0, 0, 0, 0, root, nullptr, g_module, nullptr);
    if (!o.window) return;
    SetWindowLongPtrW(o.window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&o));
    SetTimer(o.window, 1, 100, nullptr); // follows moves, hiding and Z order
    SetTimer(o.window, 2, 30, nullptr);  // hover detection and drag tracking
    o.drag = kZoneNone;
    o.dirty = true;
}

// ================================================================ Watching viewer.dll

static void OnViewerMessage(HWND hwnd, UINT msg, LPARAM lp)
{
    switch (msg) {
    case DVPLUGINMSG_LOADW:
    case DVPLUGINMSG_CLEAR:
    case DVPLUGINMSG_CLEARFORDELETE:
    case WM_DESTROY:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        break;
    default:
        return;
    }
    if (!HasClass(hwnd, kViewerClass)) return;
    Overlay* o = static_cast<Overlay*>(GetPropW(hwnd, kProp));

    if (msg == DVPLUGINMSG_LOADW) {
        const wchar_t* path = reinterpret_cast<const wchar_t*>(lp);
        if (!path) return;
        if (!o) {
            o = new Overlay;
            o->viewer = hwnd;
            SetPropW(hwnd, kProp, o);
        }
        o->path = path;
        o->entry = -1;
        o->list.reset();
        o->pressed = false;
        o->pending = true;
        EnsureWindow(*o);
        if (o->window) {
            ShowWindow(o->window, SW_HIDE); // never show the previous file's data
            PostMessageW(o->window, kRefresh, 0, 0); // after the picture has loaded
        }
        return;
    }
    if (!o) return;
    if (msg == WM_DESTROY) {
        RemovePropW(hwnd, kProp);
        if (o->window) {
            SetWindowLongPtrW(o->window, GWLP_USERDATA, 0);
            DestroyWindow(o->window);
        }
        delete o;
        return;
    }
    if (msg == WM_LBUTTONDOWN) {
        o->pressed = true;
        if (o->window) ShowWindow(o->window, SW_HIDE);
        return;
    }
    if (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED) {
        o->pressed = false;
    } else { // cleared
        o->pending = false;
        o->list.reset();
        if (o->window) ShowWindow(o->window, SW_HIDE);
    }
    if (o->window) PostMessageW(o->window, kRefresh, 0, 0);
}

static LRESULT CALLBACK SentHook(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0) {
        const CWPSTRUCT* m = reinterpret_cast<const CWPSTRUCT*>(lp);
        try { OnViewerMessage(m->hwnd, m->message, m->lParam); } catch (...) {}
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static LRESULT CALLBACK PostedHook(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && wp == PM_REMOVE) {
        const MSG* m = reinterpret_cast<const MSG*>(lp);
        try { OnViewerMessage(m->hwnd, m->message, m->lParam); } catch (...) {}
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// Runs on the thread that is creating the window, before it receives its first file.
static void CALLBACK OnCreate(HWINEVENTHOOK, DWORD, HWND hwnd, LONG object, LONG child,
                              DWORD, DWORD)
{
    static thread_local bool hooked = false;
    if (hooked || !hwnd || object != OBJID_WINDOW || child != 0 ||
        !HasClass(hwnd, kViewerClass))
        return;
    const DWORD thread = GetCurrentThreadId();
    const HHOOK sent = SetWindowsHookExW(WH_CALLWNDPROC, SentHook, g_module, thread);
    const HHOOK posted = SetWindowsHookExW(WH_GETMESSAGE, PostedHook, g_module, thread);
    hooked = sent && posted;
    OutputDebugStringW(hooked ? L"[xmp] viewer found\n" : L"[xmp] hook failed\n");
}

// The event hook lives as long as this thread does.
static DWORD WINAPI Watch(void*)
{
    const HWINEVENTHOOK hook = SetWinEventHook(
        EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, g_module, OnCreate,
        GetCurrentProcessId(), 0, WINEVENT_INCONTEXT);
    OutputDebugStringW(hook ? L"[xmp] watching\n" : L"[xmp] watch failed\n");
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    return 0;
}

static void StartWatching()
{
    static LONG started = 0;
    if (InterlockedExchange(&started, 1)) return;
    HMODULE pinned = nullptr; // hooks point into this DLL, so it must stay loaded
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&g_module), &pinned);
    const HANDLE thread = CreateThread(nullptr, 0, Watch, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
}

// ================================================================ Plugin exports

// {7E3B9A52-1C6D-4F08-B2A4-93D5E8C1A76F}
static const GUID kPluginGuid =
    { 0x7e3b9a52, 0x1c6d, 0x4f08, { 0xb2, 0xa4, 0x93, 0xd5, 0xe8, 0xc1, 0xa7, 0x6f } };

PLUGIN_EXPORT BOOL DVP_IdentifyW(LPVIEWERPLUGININFOW info)
{
    if (!info) return FALSE;
    info->dwFlags = DVPFIF_ExtensionsOnly | DVPFIF_NoThumbnails |
                    DVPFIF_NoFileInformation;
    info->dwVersionHigh = MAKELONG(0, 2);
    info->dwVersionLow = 0;
    static wchar_t extensions[] = L".xmpoverlay-none"; // claims no real files
    info->lpszHandleExts = extensions;
    if (info->lpszName && info->cchNameMax)
        lstrcpynW(info->lpszName, L"XMP Overlay", info->cchNameMax);
    info->uiMajorFileType = DVPMajorType_Image;
    info->idPlugin = kPluginGuid;
    StartWatching();
    return TRUE;
}

PLUGIN_EXPORT BOOL DVP_IdentifyFileW(HWND, LPWSTR, LPVIEWERPLUGINFILEINFOW, HANDLE)
{
    return FALSE;
}

PLUGIN_EXPORT HWND DVP_CreateViewer(HWND, LPRECT, DWORD)
{
    return nullptr;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) g_module = instance;
    return TRUE;
}
