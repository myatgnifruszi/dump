#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <objbase.h>
#include <propidl.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#define VIEWER_SSE2 1
#endif

extern "C" {
#include "viewer plugins.h"
// FFmpeg headers only; the DLLs are loaded at run time from codec\.
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

// Exports a function from the DLL (replaces the .def file; build with -Wl,--kill-at).
#define PLUGIN_EXPORT extern "C" __declspec(dllexport)

// ================================================================ Settings

static const UINT kCounterMs = 100; // page index, layers panel and media bar idle time
static const UINT kToastMs = 100; // centered status text
static const int kButtonGap = 1; // pixels between media bar buttons
static const int kVolumeStep = 1; // percent per press of -, =, Ctrl+Up or Ctrl+Down
static const int kSnapDivisor = 100; // gaps up to 1/100 of the screen are closed
static const double kSeekStep = 5.0; // seconds
static const DWORD kTurnTimeoutMs = 1000; // longest wait for Opus to load the next file
static const DWORD kPresentTimeoutMs = 10000; // longest wait for a loaded file to appear
static const size_t kProbePdfBytes = 64u * 1024 * 1024; // largest PDF extracted to identify
static const size_t kProbeBytes = 64u * 1024; // first read when probing a file
static const size_t kMaxPacketBytes = 128u * 1024 * 1024; // demuxed data waiting to decode
static const long long kLastPage = LLONG_MAX; // clamped to the last page
static const SIZE kAudioSize = { 480, 160 }; // picture size for audio without cover art

static HINSTANCE g_module;
static const wchar_t kClass[] = L"Viewer";
static const UINT kStep = WM_APP + 1; // wParam = jump to an end, lParam = direction
static const UINT kLayersReady = WM_APP + 3; // a PSD has been composited again
static const UINT kMediaFrame = WM_APP + 4; // a new video frame or playback time
static const UINT kFit = WM_APP + 5; // make the viewer window cover the screen
static const UINT_PTR kCounterTimer = 1;
static const UINT_PTR kAnimTimer = 2;
static const UINT_PTR kToastTimer = 3;
static const UINT_PTR kTurnTimer = 4; // Opus loaded nothing (end of the folder)
static const UINT_PTR kZoomSettleTimer = 5; // the zoomed image has stopped moving
static const UINT kZoomSettleMs = 0;
static const UINT_PTR kRevealTimer = 0x444F5649; // set on the Opus frame; unlikely to clash
static const UINT kRevealMs = 50;
static const DWORD kDwmNoTransitions = 3; // DWMWA_TRANSITIONS_FORCEDISABLED
static const DWORD kDwmCloak = 13; // DWMWA_CLOAK

// {C4A7D2E1-5B38-4A9C-9E64-1F0B7A83D516}
static const GUID kPluginGuid =
    { 0xc4a7d2e1, 0x5b38, 0x4a9c, { 0x9e, 0x64, 0x1f, 0x0b, 0x7a, 0x83, 0xd5, 0x16 } };

typedef std::shared_ptr<std::vector<BYTE>> Bytes;
typedef std::atomic<bool> StopFlag;
static const StopFlag kNever{ false }; // for work that is never cancelled

static int Width(const RECT& r) { return r.right - r.left; }
static int Height(const RECT& r) { return r.bottom - r.top; }
static bool SameName(const wchar_t* a, const wchar_t* b) { return lstrcmpiW(a, b) == 0; }
static bool NaturalLess(const std::wstring& a, const std::wstring& b)
{
    return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
}

struct Lock {
    CRITICAL_SECTION& cs;
    explicit Lock(CRITICAL_SECTION& s) : cs(s) { EnterCriticalSection(&cs); }
    ~Lock() { LeaveCriticalSection(&cs); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

struct GlobalMutex {
    CRITICAL_SECTION cs;
    GlobalMutex() { InitializeCriticalSection(&cs); }
};

// ================================================================ File types

static bool HasExt(const wchar_t* path, std::initializer_list<const wchar_t*> list)
{
    const wchar_t* ext = PathFindExtensionW(path);
    return std::any_of(list.begin(), list.end(),
                       [ext](const wchar_t* e) { return SameName(ext, e); });
}
static bool IsZip(const wchar_t* path) { return HasExt(path, { L".zip" }); }
static bool IsPdf(const wchar_t* path) { return HasExt(path, { L".pdf" }); }
static bool IsPsd(const wchar_t* path) { return HasExt(path, { L".psd", L".psb" }); }
// Files with pages or layers.
static bool IsDocument(const wchar_t* path) { return IsZip(path) || IsPdf(path) || IsPsd(path); }
// Still and animated image formats the plugin can decode.
static bool IsSupportedImage(const wchar_t* path)
{
    return HasExt(path, { L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".webp",
                          L".jxl", L".gif" });
}

// Opens for reading without blocking renames or deletion.
static HANDLE OpenShared(const wchar_t* path, DWORD flags)
{
    return CreateFileW(path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, flags, nullptr);
}

// Reads up to 'limit' bytes from the start of a file.
// Returns the total file size, or 0 on failure. The file is closed again at once.
static long long ReadStart(const wchar_t* path, std::vector<BYTE>& data, size_t limit)
{
    HANDLE file = OpenShared(path, FILE_FLAG_SEQUENTIAL_SCAN);
    if (file == INVALID_HANDLE_VALUE) return 0;
    std::unique_ptr<void, BOOL (WINAPI*)(HANDLE)> guard(file, CloseHandle);

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) return 0;
    // Unsigned comparison: (long long)SIZE_MAX would be -1.
    const size_t count =
        (size_t)std::min<unsigned long long>((unsigned long long)size.QuadPart, limit);
    data.resize(count);
    // ReadFile takes a 32-bit length, so read in blocks.
    for (size_t done = 0; done < count;) {
        const DWORD want = (DWORD)std::min<size_t>(count - done, 64u * 1024 * 1024);
        DWORD got = 0;
        if (!ReadFile(file, data.data() + done, want, &got, nullptr) || !got) return 0;
        done += got;
    }
    return size.QuadPart;
}

// ================================================================ Libraries

// Loads a DLL from a folder below the plugin's own folder (codec\ by default).
// The altered search path makes its companion DLLs resolve from that folder too.
static HMODULE LoadLocal(const wchar_t* name, const wchar_t* folder = L"codec\\")
{
    wchar_t module[32768] = {};
    GetModuleFileNameW(g_module, module, 32768);
    std::wstring path = module;
    path.erase(path.find_last_of(L"\\/") + 1);
    path += folder;
    path += name;
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

// Returns the first codec DLL that loads and really exports the wanted function.
static HMODULE LoadAnyLocal(std::initializer_list<const wchar_t*> names, const char* required)
{
    for (const wchar_t* name : names) {
        HMODULE dll = LoadLocal(name);
        if (!dll) continue;
        if (GetProcAddress(dll, required)) return dll;
        FreeLibrary(dll);
    }
    return nullptr;
}

template <class T>
static void Bind(HMODULE dll, T& fn, const char* name)
{
    fn = dll ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name)))
             : nullptr;
}

// ================================================================ FFmpeg libraries

#define FFMPEG_FUNCTIONS(X) \
    X(util, av_malloc) X(util, av_freep) X(util, av_log_set_level) \
    X(util, av_frame_alloc) X(util, av_frame_free) X(util, av_frame_unref) \
    X(util, av_frame_move_ref) X(util, av_channel_layout_default) \
    X(util, av_channel_layout_uninit) X(util, av_display_rotation_get) \
    X(codec, avcodec_find_decoder) X(codec, avcodec_alloc_context3) \
    X(codec, avcodec_parameters_to_context) X(codec, avcodec_open2) \
    X(codec, avcodec_send_packet) X(codec, avcodec_receive_frame) \
    X(codec, avcodec_flush_buffers) X(codec, avcodec_free_context) \
    X(codec, av_packet_alloc) X(codec, av_packet_free) X(codec, av_packet_unref) \
    X(codec, av_packet_move_ref) X(codec, av_packet_side_data_get) \
    X(format, avformat_alloc_context) X(format, avformat_open_input) \
    X(format, avformat_find_stream_info) X(format, av_find_best_stream) \
    X(format, av_read_frame) X(format, av_seek_frame) X(format, avformat_close_input) \
    X(format, avio_alloc_context) X(format, avio_context_free) \
    X(format, av_guess_sample_aspect_ratio) X(format, av_demuxer_iterate) \
    X(scale, sws_getCachedContext) X(scale, sws_scale) X(scale, sws_freeContext) \
    X(scale, sws_getCoefficients) X(scale, sws_setColorspaceDetails) \
    X(resample, swr_alloc_set_opts2) X(resample, swr_init) X(resample, swr_free) \
    X(resample, swr_convert) X(resample, swr_get_out_samples)

struct Ffmpeg {
#define FF_DECLARE(dll, name) decltype(&::name) name = nullptr;
    FFMPEG_FUNCTIONS(FF_DECLARE)
#undef FF_DECLARE
    bool ok = false;

    // The DLL names carry the major version of the headers, so the ABI always matches.
    static HMODULE Load(const wchar_t* base, int major)
    {
        const std::wstring name = base + std::to_wstring(major) + L".dll";
        return LoadLocal(name.c_str());
    }

    Ffmpeg()
    {
        // Dependencies first.
        HMODULE util = Load(L"avutil-", LIBAVUTIL_VERSION_MAJOR);
        HMODULE resample = Load(L"swresample-", LIBSWRESAMPLE_VERSION_MAJOR);
        HMODULE codec = Load(L"avcodec-", LIBAVCODEC_VERSION_MAJOR);
        HMODULE format = Load(L"avformat-", LIBAVFORMAT_VERSION_MAJOR);
        HMODULE scale = Load(L"swscale-", LIBSWSCALE_VERSION_MAJOR);
        ok = true;
#define FF_BIND(dll, name) Bind(dll, this->name, #name); ok = ok && this->name;
        FFMPEG_FUNCTIONS(FF_BIND)
#undef FF_BIND
        if (ok) av_log_set_level(AV_LOG_QUIET);
    }
};

static const Ffmpeg& GetFfmpeg()
{
    static Ffmpeg ffmpeg;
    return ffmpeg;
}

// Audio and video files: every extension the loaded libavformat declares, plus
// common ones that some demuxers leave out.
static bool IsMedia(const wchar_t* path)
{
    const wchar_t* ext = PathFindExtensionW(path);
    if (!*ext || IsSupportedImage(path) || IsDocument(path)) return false;

    static const std::wstring known = [] {
        std::wstring list =
            L",mp4,m4v,m4a,m4b,m4r,mov,3gp,3g2,mj2,f4v,f4a,mkv,mka,mk3d,webm,avi,divx,"
            L"wmv,wma,asf,flv,mpg,mpeg,mpe,vob,m1v,m2v,ts,m2t,m2ts,mts,mp1,mp2,mp3,mpa,"
            L"aac,ac3,eac3,flac,wav,w64,aif,aiff,aifc,caf,au,snd,ogg,oga,ogv,ogm,spx,"
            L"opus,amr,awb,ape,wv,tta,tak,mpc,dts,dtshd,thd,mlp,ra,rm,rmvb,mxf,gxf,nut,"
            L"nsv,dv,y4m,ivf,h261,h263,h264,264,h265,265,hevc,vvc,266,obu,mjpg,mjpeg,"
            L"vc1,dsf,dff,voc,swf,wtv,dvr-ms,roq,bik,bk2,smk,str,pva,amv,";
        const Ffmpeg& f = GetFfmpeg();
        if (!f.ok) return list;
        // Not audio or video: pictures, text art, subtitles and playlists.
        const std::string skip =
            ",image2,tty,bin,xbin,adf,idf,hls,concat,dash,imf,ffmetadata,ass,srt,webvtt,"
            "microdvd,jacosub,sami,realtext,subviewer,subviewer1,vplayer,mpl2,pjs,stl,"
            "aqtitle,mpsub,lrc,scc,sup,vobsub,";
        void* state = nullptr;
        while (const AVInputFormat* demuxer = f.av_demuxer_iterate(&state)) {
            if (!demuxer->extensions || strstr(demuxer->name, "_pipe") ||
                skip.find("," + std::string(demuxer->name) + ",") != std::string::npos)
                continue;
            for (const char* c = demuxer->extensions; *c; ++c) list += (wchar_t)*c;
            list += L',';
        }
        return list;
    }();
    const std::wstring wanted = L"," + std::wstring(ext + 1) + L",";
    return StrStrIW(known.c_str(), wanted.c_str()) != nullptr;
}

// ================================================================ Skia (sk4d.dll): decoding only

// Must match sk_isize_t.
struct SkiaSize {
    int32_t width, height;
};
static const int kSkiaBgra = 6, kSkiaUnpremul = 3;

typedef std::unique_ptr<void, void (__cdecl*)(void*)> SkiaPtr;

struct Skia {
    void* (__cdecl* codecOpen)(const void*, size_t);
    void (__cdecl* codecClose)(void*);
    void (__cdecl* codecSize)(const void*, SkiaSize*);
    bool (__cdecl* codecPixels)(void*, void*, size_t, int, int, void*);
    bool ok = false;

    Skia()
    {
        HMODULE dll = LoadAnyLocal({ L"sk4d.dll" }, "sk4d_codec_make_without_copy");
        Bind(dll, codecOpen, "sk4d_codec_make_without_copy");
        Bind(dll, codecClose, "sk4d_codec_destroy");
        Bind(dll, codecSize, "sk4d_codec_get_dimensions");
        Bind(dll, codecPixels, "sk4d_codec_get_pixels");
        ok = codecOpen && codecClose && codecSize && codecPixels;
    }
};

static const Skia& GetSkia()
{
    static Skia skia;
    return skia;
}

// ================================================================ Image libraries

struct JxlFormat {
    uint32_t num_channels;
    int data_type, endianness;
    size_t align;
};
struct JxlInfo {
    int have_container;
    uint32_t xsize, ysize;
    uint8_t rest[1024];
};
typedef int (*JxlRunner)(void*, void*, void*, void*, uint32_t, uint32_t);

struct Codecs {
    void* (*tjInit)();
    int (*tjHeader)(void*, const unsigned char*, unsigned long, int*, int*, int*, int*);
    int (*tjDecode)(void*, const unsigned char*, unsigned long, unsigned char*,
                    int, int, int, int, int);
    int (*tjErrorCode)(void*);
    int (*tjDestroy)(void*);
    // JPEG XL
    void* (*jxlCreate)(const void*);
    void (*jxlDestroy)(void*);
    int (*jxlSubscribe)(void*, int);
    int (*jxlSetRunner)(void*, JxlRunner, void*);
    int (*jxlSetInput)(void*, const uint8_t*, size_t);
    void (*jxlCloseInput)(void*);
    int (*jxlProcess)(void*);
    int (*jxlGetInfo)(const void*, JxlInfo*);
    int (*jxlOutSize)(const void*, const JxlFormat*, size_t*);
    int (*jxlSetOut)(void*, const JxlFormat*, void*, size_t);
    JxlRunner jxlRunner;
    void* (*jxlRunnerCreate)(const void*, size_t);
    void (*jxlRunnerDestroy)(void*);
    size_t (*jxlThreads)();

    Codecs()
    {
        HMODULE jpeg = LoadAnyLocal({ L"libturbojpeg.dll", L"libjpeg-8.dll" },
                                    "tjInitDecompress");
        Bind(jpeg, tjInit, "tjInitDecompress");
        Bind(jpeg, tjHeader, "tjDecompressHeader3");
        Bind(jpeg, tjDecode, "tjDecompress2");
        Bind(jpeg, tjErrorCode, "tjGetErrorCode");
        Bind(jpeg, tjDestroy, "tjDestroy");

        HMODULE jxl = LoadAnyLocal({ L"jxl.dll", L"libjxl.dll" }, "JxlDecoderCreate");
        Bind(jxl, jxlCreate, "JxlDecoderCreate");
        Bind(jxl, jxlDestroy, "JxlDecoderDestroy");
        Bind(jxl, jxlSubscribe, "JxlDecoderSubscribeEvents");
        Bind(jxl, jxlSetRunner, "JxlDecoderSetParallelRunner");
        Bind(jxl, jxlSetInput, "JxlDecoderSetInput");
        Bind(jxl, jxlCloseInput, "JxlDecoderCloseInput");
        Bind(jxl, jxlProcess, "JxlDecoderProcessInput");
        Bind(jxl, jxlGetInfo, "JxlDecoderGetBasicInfo");
        Bind(jxl, jxlOutSize, "JxlDecoderImageOutBufferSize");
        Bind(jxl, jxlSetOut, "JxlDecoderSetImageOutBuffer");

        HMODULE threads = LoadAnyLocal({ L"jxl_threads.dll", L"libjxl_threads.dll" },
                                       "JxlThreadParallelRunner");
        Bind(threads, jxlRunner, "JxlThreadParallelRunner");
        Bind(threads, jxlRunnerCreate, "JxlThreadParallelRunnerCreate");
        Bind(threads, jxlRunnerDestroy, "JxlThreadParallelRunnerDestroy");
        Bind(threads, jxlThreads, "JxlThreadParallelRunnerDefaultNumWorkerThreads");
    }

    // Everything needed to read a JPEG XL header.
    bool JxlReady() const
    {
        return jxlCreate && jxlDestroy && jxlSubscribe && jxlSetInput && jxlCloseInput &&
               jxlProcess && jxlGetInfo;
    }
};

static const Codecs& GetCodecs()
{
    static Codecs codecs;
    return codecs;
}

// ================================================================ Images

static bool SizeAllowed(long long w, long long h)
{
    return w > 0 && h > 0;
}

struct Image {
    int width = 0, height = 0;
    std::vector<BYTE> pixels; // top-down BGRA

    bool Allocate(long long w, long long h)
    {
        if (!SizeAllowed(w, h)) return false;
        width = (int)w;
        height = (int)h;
        pixels.resize((size_t)(w * h) * 4);
        return true;
    }
};

// Exact x / 255 for x up to 255 * 255, without a division.
static inline unsigned Div255(unsigned x) { return (x + 1 + (x >> 8)) >> 8; }

// Puts transparency on white. Fully opaque blocks of four pixels are skipped at once.
static void FlattenAlpha(Image& img)
{
    BYTE* p = img.pixels.data();
    BYTE* const end = p + img.pixels.size();
    while (p != end) {
        BYTE* const block = p + std::min<ptrdiff_t>(16, end - p);
#ifdef VIEWER_SSE2
        if (block - p == 16 && (_mm_movemask_epi8(_mm_cmpeq_epi8(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)),
                _mm_set1_epi8(-1))) & 0x8888) == 0x8888) {
            p = block;
            continue;
        }
#endif
        for (; p != block; p += 4) {
            const unsigned a = p[3];
            if (a == 255) continue;
            for (int k = 0; k < 3; ++k) p[k] = (BYTE)(Div255(p[k] * a) + 255 - a);
            p[3] = 255;
        }
    }
}

// ================================================================ Scaling math

// The size an image is shown at inside a box: its own size if it already fits,
// otherwise shrunk until it does, keeping its shape. When one side fills the box and
// the other misses it only slightly, the sliver is closed so no margin remains.
static SIZE FitSize(SIZE img, SIZE box)
{
    if (img.cx <= 0 || img.cy <= 0) return {};
    SIZE size = img;
    if (img.cx > box.cx || img.cy > box.cy) {
        const long long iw = img.cx, ih = img.cy, bw = box.cx, bh = box.cy;
        if (iw * bh >= ih * bw)
            size = { (LONG)bw, std::max(1L, (LONG)((ih * bw + iw / 2) / iw)) };
        else
            size = { std::max(1L, (LONG)((iw * bh + ih / 2) / ih)), (LONG)bh };
    }
    if ((size.cx == box.cx || size.cy == box.cy) &&
        box.cx - size.cx <= box.cx / kSnapDivisor &&
        box.cy - size.cy <= box.cy / kSnapDivisor)
        return box;
    return size;
}

// Size at the given scale, rounded, at least 1 x 1.
static SIZE Scaled(double w, double h, double scale)
{
    return { std::max(1L, (LONG)(w * scale + 0.5)), std::max(1L, (LONG)(h * scale + 0.5)) };
}

// The zoomed size: the image scaled to cover the whole area.
static SIZE ZoomSize(SIZE source, const RECT& area)
{
    return Scaled(source.cx, source.cy,
                  std::max((double)Width(area) / source.cx,
                           (double)Height(area) / source.cy));
}

// ================================================================ PDF (pdfium.dll)

// These must match the structures in PDFium's public headers.
struct PdfFileAccess {
    unsigned long length;
    int (*getBlock)(void*, unsigned long, unsigned char*, unsigned long);
    void* param;
};
struct PdfSizeF {
    float width, height;
};

struct Pdfium {
    void (__stdcall* init)();
    void* (__stdcall* load)(PdfFileAccess*, const char*);
    void (__stdcall* close)(void*);
    int (__stdcall* pageCount)(void*);
    int (__stdcall* pageSize)(void*, int, PdfSizeF*);
    void* (__stdcall* loadPage)(void*, int);
    void (__stdcall* closePage)(void*);
    void* (__stdcall* bitmapCreate)(int, int, int, void*, int);
    void (__stdcall* bitmapFill)(void*, int, int, int, int, unsigned long);
    void (__stdcall* bitmapDestroy)(void*);
    void (__stdcall* render)(void*, void*, int, int, int, int, int, int);
    bool ok = false;

    Pdfium()
    {
        HMODULE dll = LoadAnyLocal({ L"pdfium.dll" }, "FPDF_LoadCustomDocument");
        Bind(dll, init, "FPDF_InitLibrary");
        Bind(dll, load, "FPDF_LoadCustomDocument");
        Bind(dll, close, "FPDF_CloseDocument");
        Bind(dll, pageCount, "FPDF_GetPageCount");
        Bind(dll, pageSize, "FPDF_GetPageSizeByIndexF");
        Bind(dll, loadPage, "FPDF_LoadPage");
        Bind(dll, closePage, "FPDF_ClosePage");
        Bind(dll, bitmapCreate, "FPDFBitmap_CreateEx");
        Bind(dll, bitmapFill, "FPDFBitmap_FillRect");
        Bind(dll, bitmapDestroy, "FPDFBitmap_Destroy");
        Bind(dll, render, "FPDF_RenderPageBitmap");
        ok = init && load && close && pageCount && pageSize && loadPage && closePage &&
             bitmapCreate && bitmapFill && bitmapDestroy && render;
        if (ok) init();
    }
};

static const Pdfium& GetPdfium()
{
    static Pdfium pdfium;
    return pdfium;
}

// PDFium is not thread-safe, so every call into it is made while holding this lock.
static CRITICAL_SECTION& PdfMutex()
{
    static GlobalMutex mutex;
    return mutex.cs;
}

// One open PDF, read from a file or from memory. A file is read on demand and may
// still be renamed or deleted.
struct PdfDocument {
    HANDLE file = INVALID_HANDLE_VALUE;
    Bytes data; // used when opened from memory
    PdfFileAccess access = {};
    void* doc = nullptr;
    int pages = 0;

    PdfDocument() = default;
    PdfDocument(const PdfDocument&) = delete;
    PdfDocument& operator=(const PdfDocument&) = delete;

    ~PdfDocument()
    {
        if (doc) {
            Lock lock(PdfMutex());
            GetPdfium().close(doc);
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }

    static int ReadBlock(void* param, unsigned long position, unsigned char* buffer,
                         unsigned long size)
    {
        OVERLAPPED at = {};
        at.Offset = position;
        DWORD got = 0;
        return ReadFile(static_cast<HANDLE>(param), buffer, size, &got, &at) && got == size;
    }

    static int ReadMemory(void* param, unsigned long position, unsigned char* buffer,
                          unsigned long size)
    {
        const std::vector<BYTE>& bytes = *static_cast<const std::vector<BYTE>*>(param);
        if (position > bytes.size() || size > bytes.size() - position) return 0;
        memcpy(buffer, bytes.data() + position, size);
        return 1;
    }

    // Fails for damaged and password-protected files.
    bool Open(const wchar_t* path)
    {
        if (!GetPdfium().ok) return false;
        file = OpenShared(path, FILE_FLAG_RANDOM_ACCESS);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 0xFFFFFFFFLL)
            return false;
        access = { (unsigned long)size.QuadPart, ReadBlock, file };
        return LoadDocument();
    }

    bool OpenMemory(Bytes bytes)
    {
        if (!GetPdfium().ok || !bytes || bytes->empty() ||
            (unsigned long long)bytes->size() > 0xFFFFFFFFULL)
            return false;
        data = std::move(bytes);
        access = { (unsigned long)data->size(), ReadMemory, data.get() };
        return LoadDocument();
    }

    bool LoadDocument()
    {
        const Pdfium& api = GetPdfium();
        Lock lock(PdfMutex());
        doc = api.load(&access, nullptr);
        if (!doc) return false;
        pages = api.pageCount(doc);
        return pages > 0;
    }

    // Pixel size of a page scaled to fit inside the box, or with 'cover' to cover it
    // (used for zoom detail). Pages are vector art, so small ones are enlarged too.
    // Returns 0 x 0 on failure.
    SIZE PageSize(int index, SIZE box, bool cover) const
    {
        PdfSizeF points = {};
        {
            Lock lock(PdfMutex());
            if (!GetPdfium().pageSize(doc, index, &points)) return {};
        }
        const double w = points.width, h = points.height;
        if (!(w > 0 && h > 0)) return {};
        const double sx = box.cx / w, sy = box.cy / h;
        const double wanted = cover ? std::max(sx, sy) : std::min(sx, sy);
        return Scaled(w, h, wanted);
    }

    // Renders a page on white at exactly the given size.
    bool Render(int index, SIZE size, Image& img, const StopFlag& stop) const
    {
        if (!img.Allocate(size.cx, size.cy)) return false;
        const Pdfium& api = GetPdfium();
        Lock lock(PdfMutex());
        if (stop) return false; // may have waited a while for the lock

        void* page = api.loadPage(doc, index);
        if (!page) return false;
        const int w = img.width, h = img.height;
        void* bitmap = api.bitmapCreate(w, h, 4 /* BGRA */, img.pixels.data(), w * 4);
        if (bitmap) {
            api.bitmapFill(bitmap, 0, 0, w, h, 0xFFFFFFFF);
            api.render(bitmap, page, 0, 0, w, h, 0, 0x01 /* annotations */);
            api.bitmapDestroy(bitmap);
        }
        api.closePage(page);
        return bitmap != nullptr;
    }
};

// ================================================================ GIF and WebP frames

static uint32_t Le16(const BYTE* p) { return p[0] | (p[1] << 8); }
static uint32_t Le24(const BYTE* p) { return Le16(p) | (p[2] << 16); }
static uint32_t Le32(const BYTE* p) { return Le24(p) | ((uint32_t)p[3] << 24); }
static uint32_t Be32(const BYTE* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | (p[2] << 8) | p[3];
}

// Decodes the first (or only) image with Skia to BGRA with straight alpha.
// The size is checked before any pixels are decoded.
static bool DecodeStill(const BYTE* data, size_t size, Image& img)
{
    const Skia& sk = GetSkia();
    if (!sk.ok) return false;
    const SkiaPtr codec(sk.codecOpen(data, size), sk.codecClose);
    if (!codec) return false;
    SkiaSize dim = {};
    sk.codecSize(codec.get(), &dim);
    return img.Allocate(dim.width, dim.height) &&
           sk.codecPixels(codec.get(), img.pixels.data(), (size_t)img.width * 4,
                          kSkiaBgra, kSkiaUnpremul, nullptr);
}

enum Dispose { kKeep, kClear, kRestore }; // what happens to a frame before the next one

struct AnimFrame {
    size_t start = 0, length = 0; // GIF: the image block; WebP: the chunks inside ANMF
    size_t control = 0; // GIF graphic control extension, 0 if none
    int x = 0, y = 0, width = 0, height = 0;
    UINT delay = 0; // milliseconds
    Dispose dispose = kKeep;
    bool blend = true;
};

struct AnimInfo {
    int width = 0, height = 0;
    uint32_t loops = 1; // 0 = forever
    std::vector<AnimFrame> frames; // complete frames only
};

static size_t GifPalette(BYTE packed)
{
    return (packed & 0x80) ? (size_t)3 << ((packed & 7) + 1) : 0;
}

static bool SkipGifBlocks(const std::vector<BYTE>& d, size_t& p)
{
    while (p < d.size()) {
        const size_t length = d[p];
        p += length + 1;
        if (!length) return true;
    }
    return false;
}

static void ParseGif(const std::vector<BYTE>& d, AnimInfo& info)
{
    if (d.size() < 13) return;
    info.width = (int)Le16(&d[6]);
    info.height = (int)Le16(&d[8]);
    size_t p = 13 + GifPalette(d[10]);
    AnimFrame frame;
    while (p + 2 <= d.size()) {
        if (d[p] == 0x21) { // extension
            if (d[p + 1] == 0xF9 && p + 8 <= d.size() && d[p + 2] == 4) {
                const int method = (d[p + 3] >> 2) & 7;
                frame.control = p;
                frame.dispose = method == 2 ? kClear : method == 3 ? kRestore : kKeep;
                frame.delay = Le16(&d[p + 4]) * 10;
            } else if (d[p + 1] == 0xFF && p + 19 <= d.size() && d[p + 2] == 11 &&
                       (memcmp(&d[p + 3], "NETSCAPE2.0", 11) == 0 ||
                        memcmp(&d[p + 3], "ANIMEXTS1.0", 11) == 0) &&
                       d[p + 14] == 3 && d[p + 15] == 1) {
                const uint32_t repeats = Le16(&d[p + 16]);
                info.loops = repeats ? repeats + 1 : 0;
            }
            p += 2;
            if (!SkipGifBlocks(d, p)) return;
        } else if (d[p] == 0x2C && p + 10 <= d.size()) { // image
            frame.start = p;
            frame.x = (int)Le16(&d[p + 1]);
            frame.y = (int)Le16(&d[p + 3]);
            frame.width = (int)Le16(&d[p + 5]);
            frame.height = (int)Le16(&d[p + 7]);
            p += 10 + GifPalette(d[p + 9]) + 1; // colors and LZW code size
            if (!SkipGifBlocks(d, p)) return;
            frame.length = p - frame.start;
            info.frames.push_back(frame);
            frame = AnimFrame();
        } else {
            return; // trailer or damage
        }
    }
}

static void ParseWebp(const std::vector<BYTE>& d, AnimInfo& info)
{
    for (size_t p = 12; p + 8 <= d.size();) {
        const size_t size = Le32(&d[p + 4]);
        if (size > d.size() - p - 8) return;
        const BYTE* body = &d[p] + 8;
        if (memcmp(&d[p], "VP8X", 4) == 0 && size >= 10) {
            info.width = (int)Le24(body + 4) + 1;
            info.height = (int)Le24(body + 7) + 1;
        } else if (memcmp(&d[p], "ANIM", 4) == 0 && size >= 6) {
            info.loops = Le16(body + 4);
        } else if (memcmp(&d[p], "ANMF", 4) == 0 && size > 16) {
            AnimFrame frame;
            frame.x = (int)Le24(body) * 2;
            frame.y = (int)Le24(body + 3) * 2;
            frame.width = (int)Le24(body + 6) + 1;
            frame.height = (int)Le24(body + 9) + 1;
            frame.delay = Le24(body + 12);
            frame.dispose = (body[15] & 1) ? kClear : kKeep;
            frame.blend = !(body[15] & 2);
            frame.start = p + 24;
            frame.length = size - 16;
            info.frames.push_back(frame);
        }
        p += 8 + size + (size & 1);
    }
}

// Draws a straight-alpha frame onto the straight-alpha composite.
static void Compose(Image& dst, const Image& src, int left, int top, bool blend)
{
    const int w = std::min(src.width, dst.width - left);
    const int h = std::min(src.height, dst.height - top);
    if (w <= 0 || h <= 0) return;
    for (int y = 0; y < h; ++y) {
        const BYTE* s = &src.pixels[(size_t)y * src.width * 4];
        BYTE* d = &dst.pixels[((size_t)(top + y) * dst.width + left) * 4];
        for (int x = 0; x < w; ++x, s += 4, d += 4) {
            const unsigned a = s[3];
            if (!blend || a == 255) {
                memcpy(d, s, 4);
            } else if (a) {
                const unsigned under = Div255(d[3] * (255 - a)), total = a + under;
                for (int k = 0; k < 3; ++k)
                    d[k] = (BYTE)((s[k] * a + d[k] * under + total / 2) / total);
                d[3] = (BYTE)total;
            }
        }
    }
}

// ================================================================ Animation decoder

// Decodes one frame at a time: each is wrapped as a still image for Skia. The frame
// after the one on screen is decoded ahead, so showing it costs only an upload.
struct AnimPlayer {
    Bytes data;
    AnimInfo info;
    bool webp = false;
    Image composite, saved; // straight alpha; 'saved' is for kRestore
    Image scratch; // the single frame being decoded (buffer reused)
    std::vector<BYTE> file; // single-frame file (buffer reused)
    Image ready, work; // next frame for the window; the worker's own buffer
    size_t readyIndex = 0;
    UINT readyDelay = 100;
    bool hasReady = false, failed = false; // guarded by cs, as is 'ready'
    size_t next = 0; // index of the next frame to decode
    UINT delay = 100; // duration of frame 0, in milliseconds
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE taken;
    HANDLE thread = nullptr;
    StopFlag quit{ false };

    AnimPlayer()
    {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&taken);
    }
    AnimPlayer(const AnimPlayer&) = delete;
    AnimPlayer& operator=(const AnimPlayer&) = delete;
    ~AnimPlayer()
    {
        {
            Lock lock(cs);
            quit = true;
        }
        WakeAllConditionVariable(&taken);
        if (thread) {
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
        }
        DeleteCriticalSection(&cs);
    }

    // Parses the file and decodes frame 0 into 'first'. Fails for still images.
    bool Open(Bytes bytes, Image& first, const StopFlag& stop)
    {
        data = std::move(bytes);
        webp = (*data)[0] == 'R';
        if (webp) ParseWebp(*data, info);
        else ParseGif(*data, info);
        if (info.frames.size() < 2 || !composite.Allocate(info.width, info.height))
            return false; // a new composite is zero filled, so transparent
        return Step(first, delay, stop);
    }

    void Rewind()
    {
        std::fill(composite.pixels.begin(), composite.pixels.end(), (BYTE)0);
        next = 0;
    }

    // After Open, the decoder state belongs to the worker thread.
    void Start()
    {
        thread = CreateThread(nullptr, 0, Run, this, 0, nullptr);
        if (!thread) failed = true;
    }

    static DWORD WINAPI Run(void* p)
    {
        static_cast<AnimPlayer*>(p)->DecodeAhead();
        return 0;
    }

    void DecodeAhead()
    {
        for (;;) {
            {
                Lock lock(cs);
                while (!quit && hasReady)
                    SleepConditionVariableCS(&taken, &cs, INFINITE);
                if (quit) return;
            }
            UINT duration = 100;
            bool ok = false;
            try {
                if (next >= info.frames.size()) Rewind();
                ok = Step(work, duration, quit); // unlocked
            } catch (...) {
            }
            Lock lock(cs);
            if (!ok) {
                failed = true;
                return;
            }
            std::swap(ready, work);
            readyIndex = next - 1;
            readyDelay = duration;
            hasReady = true;
        }
    }

    // 1 = a frame is ready, 0 = still decoding, -1 = cannot continue
    int Peek(size_t& index)
    {
        Lock lock(cs);
        if (hasReady) {
            index = readyIndex;
            return 1;
        }
        return failed ? -1 : 0;
    }

    // Call only after Peek returned 1.
    void Take(Image& shown, UINT& duration)
    {
        {
            Lock lock(cs);
            std::swap(shown, ready);
            duration = readyDelay;
            hasReady = false;
        }
        WakeAllConditionVariable(&taken);
    }

    // Builds a complete single-image file holding just this frame.
    void FrameFile(const AnimFrame& f)
    {
        const BYTE* d = data->data();
        file.clear();
        auto add = [this](const void* source, size_t count) {
            const BYTE* p = static_cast<const BYTE*>(source);
            file.insert(file.end(), p, p + count);
        };
        auto number = [this](uint32_t value, int bytes) {
            for (int i = 0; i < bytes; ++i) file.push_back((BYTE)(value >> (8 * i)));
        };
        if (webp) {
            add("RIFF", 4);
            number((uint32_t)f.length + 22, 4);
            add("WEBPVP8X", 8);
            number(10, 4);
            number(0x10 /* alpha */, 4);
            number(f.width - 1, 3);
            number(f.height - 1, 3);
            add(d + f.start, f.length);
        } else {
            add(d, 6);
            number(f.width, 2);
            number(f.height, 2);
            add(d + 10, 3 + GifPalette(d[10]));
            if (f.control) add(d + f.control, 8);
            number(0x2C, 1);
            number(0, 4); // at the top left corner
            add(d + f.start + 5, f.length - 5);
            number(0x3B, 1);
        }
    }

    void ClearArea(const AnimFrame& f)
    {
        const int w = std::min(f.width, composite.width - f.x);
        const int bottom = std::min(f.y + f.height, composite.height);
        if (w <= 0) return;
        for (int y = f.y; y < bottom; ++y)
            memset(&composite.pixels[((size_t)y * composite.width + f.x) * 4], 0,
                   (size_t)w * 4);
    }

    // Decodes frame 'next' onto the composite and writes the result, on white, to 'out'.
    bool Step(Image& out, UINT& duration, const StopFlag& stop)
    {
        if (stop || next >= info.frames.size()) return false;
        if (next) {
            const AnimFrame& previous = info.frames[next - 1];
            if (previous.dispose == kClear) ClearArea(previous);
            else if (previous.dispose == kRestore) composite = saved;
        }
        const AnimFrame& f = info.frames[next];
        if (f.dispose == kRestore) saved = composite;
        FrameFile(f);
        if (!DecodeStill(file.data(), file.size(), scratch)) return false;
        Compose(composite, scratch, f.x, f.y, f.blend);
        // Like web browsers, treat very short delays as 100 ms.
        duration = f.delay > 10 ? f.delay : 100u;
        out = composite;
        FlattenAlpha(out);
        ++next;
        return !stop;
    }
};

// ================================================================ Pictures

// Identifies pixel contents, so textures are uploaded only when something changed.
static uint64_t NextRevision()
{
    static std::atomic<uint64_t> revision{ 0 };
    return ++revision;
}

struct Picture {
    Image full; // the pixels as decoded; the current frame of an animation
    SIZE source = {}; // true display size
    std::shared_ptr<AnimPlayer> anim; // set for animations only
    uint32_t loops = 0; // 0 = forever
    int rotation = 0; // degrees clockwise, applied by the GPU
    bool video = false; // a playback frame, updated repeatedly
    uint64_t revision = NextRevision();
};

// ================================================================ Direct2D (System32\d2d1.dll)
// Declared here, so no Direct2D SDK header is needed. Methods are called through
// their COM vtable slots, whose order is fixed by the Windows ABI.

struct D2dSizeU { UINT32 width, height; };
struct D2dRectU { UINT32 left, top, right, bottom; };
struct D2dRectF { float left, top, right, bottom; };
struct D2dPoint2F { float x, y; };
struct D2dColorF { float r, g, b, a; };
struct D2dMatrix { float m11, m12, m21, m22, dx, dy; };
struct D2dPixelFormat { UINT32 format, alphaMode; };
struct D2dTargetProps {
    UINT32 type;
    D2dPixelFormat pixelFormat;
    float dpiX, dpiY;
    UINT32 usage, minLevel;
};
struct D2dHwndProps {
    HWND hwnd;
    D2dSizeU pixelSize;
    UINT32 presentOptions;
};
struct D2dBitmapProps {
    D2dPixelFormat pixelFormat;
    float dpiX, dpiY;
};

enum D2dSlot {
    kComQueryInterface = 0,
    kComRelease = 2,
    // ID2D1Factory
    kFactoryCreateHwndTarget = 14,
    // ID2D1HwndRenderTarget
    kTargetCreateBitmap = 4,
    kTargetDrawBitmap = 26,
    kTargetSetTransform = 30,
    kTargetSetAntialiasMode = 32,
    kTargetPushClip = 45,
    kTargetPopClip = 46,
    kTargetClear = 47,
    kTargetBeginDraw = 48,
    kTargetEndDraw = 49,
    kTargetGetMaxBitmapSize = 55,
    kTargetResize = 58,
    // ID2D1Bitmap
    kBitmapCopyFromMemory = 10,
    // ID2D1DeviceContext
    kCtxDrawImage = 83
};

static const UINT32 kDxgiBgra = 87; // DXGI_FORMAT_B8G8R8A8_UNORM
static const UINT32 kD2dPremultiplied = 1, kD2dIgnoreAlpha = 3;
static const UINT32 kD2dNearest = 0, kD2dLinear = 1;
static const int kTileGutter = 64; // neighbor pixels repeated around each tile
static const UINT32 kD2dHighQualityCubic = 5; // D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC
static const UINT32 kD2dSourceOver = 0; // D2D1_COMPOSITE_MODE_SOURCE_OVER
static const UINT32 kD2dAliased = 1; // primitive edges only; no seams between tiles
static const UINT32 kD2dPresentImmediately = 2; // D2D1_PRESENT_OPTIONS_IMMEDIATELY
static const HRESULT kD2dRecreateTarget = (HRESULT)0x8899000CL;

template <class R, class... A>
static R ComCall(void* object, int slot, A... args)
{
    typedef R (__stdcall* Fn)(void*, A...);
    void** table = *static_cast<void***>(object);
    return reinterpret_cast<Fn>(table[slot])(object, args...);
}

struct D2dRelease {
    void operator()(void* object) const { ComCall<ULONG>(object, kComRelease); }
};
typedef std::unique_ptr<void, D2dRelease> D2dPtr;

// A single-threaded factory. Each viewer window owns one, because Opus may run
// viewer windows on different threads.
static D2dPtr CreateD2dFactory()
{
    typedef HRESULT (WINAPI* CreateFn)(int, REFIID, const void*, void**);
    static const CreateFn create = [] {
        CreateFn fn;
        Bind(LoadLibraryExW(L"d2d1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
             fn, "D2D1CreateFactory");
        return fn;
    }();
    static const GUID iid = // ID2D1Factory
        { 0x06152247, 0x6f50, 0x465a, { 0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07 } };
    void* factory = nullptr;
    if (!create || FAILED(create(0 /* single threaded */, iid, nullptr, &factory)))
        factory = nullptr;
    return D2dPtr(factory);
}

static D2dPtr CreateD2dBitmap(void* target, int w, int h, UINT32 alphaMode)
{
    const D2dSizeU size = { (UINT32)w, (UINT32)h };
    const D2dBitmapProps props = { { kDxgiBgra, alphaMode }, 96.0f, 96.0f };
    void* bitmap = nullptr;
    if (FAILED(ComCall<HRESULT>(target, kTargetCreateBitmap, size, (const void*)nullptr,
                                (UINT32)0, &props, &bitmap)))
        bitmap = nullptr;
    return D2dPtr(bitmap);
}

// An image on the GPU. Images larger than the bitmap limit are split into tiles.
struct D2dImage {
    struct Tile {
        D2dPtr bitmap;
        D2dRectU area; // pixels held by the bitmap, including the gutter
        D2dRectU core; // pixels this tile is responsible for drawing
    };
    std::vector<Tile> tiles;
    int width = 0, height = 0;
    uint64_t revision = 0;

    void Reset()
    {
        tiles.clear();
        width = height = 0;
        revision = 0;
    }

    bool Upload(void* target, int limit, const Picture& pic)
    {
        if (pic.revision == revision) return true;
        const Image& img = pic.full;
        if (img.width <= 0 || img.height <= 0 || limit <= 0) return false;
        if (img.width != width || img.height != height) {
            Reset();
            // Only an axis longer than one bitmap is split and needs a gutter.
            const int gx = img.width > limit ? std::min(kTileGutter, limit / 4) : 0;
            const int gy = img.height > limit ? std::min(kTileGutter, limit / 4) : 0;
            const int stepX = limit - 2 * gx, stepY = limit - 2 * gy;
            for (int y = 0; y < img.height; y += stepY) {
                for (int x = 0; x < img.width; x += stepX) {
                    const int right = std::min(img.width, x + stepX);
                    const int bottom = std::min(img.height, y + stepY);
                    const int x0 = std::max(0, x - gx), y0 = std::max(0, y - gy);
                    const int w = std::min(img.width, right + gx) - x0;
                    const int h = std::min(img.height, bottom + gy) - y0;
                    // Alpha is ignored: media pixels are always shown opaque.
                    D2dPtr bitmap = CreateD2dBitmap(target, w, h, kD2dIgnoreAlpha);
                    if (!bitmap) {
                        Reset();
                        return false;
                    }
                    const D2dRectU area = { (UINT32)x0, (UINT32)y0,
                                            (UINT32)(x0 + w), (UINT32)(y0 + h) };
                    const D2dRectU core = { (UINT32)x, (UINT32)y,
                                            (UINT32)right, (UINT32)bottom };
                    tiles.push_back({ std::move(bitmap), area, core });
                }
            }
            width = img.width;
            height = img.height;
        }
        for (const Tile& t : tiles) {
            const void* pixels =
                &img.pixels[((size_t)t.area.top * img.width + t.area.left) * 4];
            if (FAILED(ComCall<HRESULT>(t.bitmap.get(), kBitmapCopyFromMemory,
                                        (const D2dRectU*)nullptr, pixels,
                                        (UINT32)(img.width * 4))))
                return false;
        }
        revision = pic.revision;
        return true;
    }

    // Draws into 'dst' (the box after rotation). Call between Begin and End.
    // With a device context, 'fast' selects bilinear sampling for a moving image;
    // otherwise the GPU prefilters and uses high quality cubic filtering.
    // 'context' may be null, in which case the bilinear sampler is used.
    void Draw(void* target, void* context, const RECT& dst, int rotation,
              SIZE screen, bool fast) const
    {
        const float cx = (dst.left + dst.right) * 0.5f;
        const float cy = (dst.top + dst.bottom) * 0.5f;
        float w = (float)Width(dst), h = (float)Height(dst); // before rotation
        if (rotation == 90 || rotation == 270) std::swap(w, h);
        const float left = cx - w * 0.5f, top = cy - h * 0.5f;

        const float c = rotation == 0 ? 1.0f : rotation == 180 ? -1.0f : 0.0f;
        const float s = rotation == 90 ? 1.0f : rotation == 270 ? -1.0f : 0.0f;
        const D2dMatrix turn = { c, s, -s, c,
                                 cx - c * cx + s * cy, cy - s * cx - c * cy };
        const float sx = w / width, sy = h / height;
        const UINT32 mode = fast ? kD2dLinear : kD2dHighQualityCubic;
        // Source pixels the filter needs beyond the visible ones.
        const float padX = fast ? 1.0f : ceilf(2.0f * std::max(1.0f, 1.0f / sx)) + 2.0f;
        const float padY = fast ? 1.0f : ceilf(2.0f * std::max(1.0f, 1.0f / sy)) + 2.0f;
        // The screen's opposite corners, relative to the turn's translation.
        const float ax = -turn.dx, ay = -turn.dy;
        const float bx = screen.cx - turn.dx, by = screen.cy - turn.dy;
        const D2dMatrix identity = { 1, 0, 0, 1, 0, 0 };
        const bool tiled = tiles.size() > 1;
        for (const Tile& t : tiles) {
            // The screen area this tile owns. Neighbors share exact edge values.
            const float cl = left + (float)t.core.left * sx;
            const float ct = top + (float)t.core.top * sy;
            const float cr = left + (float)t.core.right * sx;
            const float cb = top + (float)t.core.bottom * sy;
            const float px0 = c * cl - s * ct + turn.dx, py0 = s * cl + c * ct + turn.dy;
            const float px1 = c * cr - s * cb + turn.dx, py1 = s * cr + c * cb + turn.dy;
            const D2dRectF clip = { std::min(px0, px1), std::min(py0, py1),
                                    std::max(px0, px1), std::max(py0, py1) };
            if (clip.right <= 0 || clip.bottom <= 0 ||
                clip.left >= (float)screen.cx || clip.top >= (float)screen.cy)
                continue; // off screen: no work at all

            // Tile offset, then scale, then the turn about the center.
            const float x = left + t.area.left * sx, y = top + t.area.top * sy;
            const float tw = (float)(t.area.right - t.area.left);
            const float th = (float)(t.area.bottom - t.area.top);
            D2dRectF src = { 0, 0, tw, th };
            if (context) {
                // The screen mapped back into this tile's pixels.
                const float u0 = (c * ax + s * ay - x) / sx;
                const float u1 = (c * bx + s * by - x) / sx;
                const float v0 = (c * ay - s * ax - y) / sy;
                const float v1 = (c * by - s * bx - y) / sy;
                src = {
                    std::max(0.0f, floorf(std::min(u0, u1)) - padX),
                    std::max(0.0f, floorf(std::min(v0, v1)) - padY),
                    std::min(tw, ceilf(std::max(u0, u1)) + padX),
                    std::min(th, ceilf(std::max(v0, v1)) + padY) };
                if (src.left >= src.right || src.top >= src.bottom) continue;
            }

            // The clip keeps each gutter from drawing over the neighboring tile.
            if (tiled) {
                ComCall<void>(target, kTargetSetTransform, &identity);
                ComCall<void>(target, kTargetPushClip, &clip, kD2dAliased);
            }
            if (context) {
                // The offset is applied before the transform, so it is in tile pixels.
                const D2dPoint2F offset = { src.left, src.top };
                const D2dMatrix place = { c * sx, s * sx, -s * sy, c * sy,
                                          c * x - s * y + turn.dx,
                                          s * x + c * y + turn.dy };
                ComCall<void>(target, kTargetSetTransform, &place);
                ComCall<void>(context, kCtxDrawImage, t.bitmap.get(),
                              &offset, &src, mode, kD2dSourceOver);
            } else {
                const D2dRectF to = { x, y, x + tw * sx, y + th * sy };
                ComCall<void>(target, kTargetSetTransform, &turn);
                ComCall<void>(target, kTargetDrawBitmap, t.bitmap.get(), &to, 1.0f,
                              kD2dLinear, (const D2dRectF*)nullptr);
            }
            if (tiled) ComCall<void>(target, kTargetPopClip);
        }
        ComCall<void>(target, kTargetSetTransform, &identity);
    }
};

// A render target attached to one of our windows.
struct D2dSurface {
    HWND window = nullptr;
    D2dPtr target;
    D2dPtr context; // ID2D1DeviceContext of 'target'; null if unavailable
    SIZE size = {};
    int limit = 4096;
    D2dImage frame;
    D2dPtr ui;
    SIZE uiSize = {};

    void DropUi()
    {
        ui.reset();
        uiSize = {};
    }

    void Reset()
    {
        frame.Reset();
        DropUi();
        context.reset();
        target.reset();
        window = nullptr;
        size = {};
    }

    // Creates the target, or resizes it after the window changed size.
    // 'changed' is set when the whole window content has to be rebuilt.
    bool Prepare(void* factory, HWND hwnd, bool& changed)
    {
        changed = false;
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        if (IsRectEmpty(&rc)) return false;
        const D2dSizeU wanted = { (UINT32)rc.right, (UINT32)rc.bottom };

        if (target && window != hwnd) Reset();
        if (target) {
            if (size.cx == rc.right && size.cy == rc.bottom) return true;
            if (SUCCEEDED(ComCall<HRESULT>(target.get(), kTargetResize, &wanted))) {
                size = { rc.right, rc.bottom };
                changed = true;
                return true;
            }
            Reset();
        }

        // 96 DPI, so that one unit is one pixel.
        const D2dTargetProps props =
            { 0, { kDxgiBgra, kD2dPremultiplied }, 96.0f, 96.0f, 0, 0 };
        const D2dHwndProps hwndProps = { hwnd, wanted, kD2dPresentImmediately };
        void* created = nullptr;
        if (FAILED(ComCall<HRESULT>(factory, kFactoryCreateHwndTarget,
                                    &props, &hwndProps, &created)) || !created)
            return false;
        target.reset(created);
        static const GUID contextIid = // ID2D1DeviceContext
            { 0xe8f7fe7a, 0x191c, 0x466d,
              { 0xad, 0x95, 0x97, 0x56, 0x78, 0xbd, 0xa9, 0x98 } };
        void* queried = nullptr;
        if (SUCCEEDED(ComCall<HRESULT>(created, kComQueryInterface,
                                       &contextIid, &queried)))
            context.reset(queried);
        window = hwnd;
        const UINT32 most = ComCall<UINT32>(target.get(), kTargetGetMaxBitmapSize);
        limit = most ? (int)most : 4096;
        size = { rc.right, rc.bottom };
        changed = true;
        return true;
    }

    void Begin()
    {
        const D2dMatrix identity = { 1, 0, 0, 1, 0, 0 };
        const D2dColorF black = { 0, 0, 0, 1 };
        ComCall<void>(target.get(), kTargetBeginDraw);
        ComCall<void>(target.get(), kTargetSetAntialiasMode, kD2dAliased);
        ComCall<void>(target.get(), kTargetSetTransform, &identity);
        ComCall<void>(target.get(), kTargetClear, &black);
    }

    // Presents. On failure everything is released and false is returned.
    bool End()
    {
        const HRESULT result = ComCall<HRESULT>(target.get(), kTargetEndDraw,
                                                (UINT64*)nullptr, (UINT64*)nullptr);
        if (SUCCEEDED(result)) return true;
        const HWND hwnd = window;
        Reset();
        if (result == kD2dRecreateTarget) InvalidateRect(hwnd, nullptr, FALSE);
        return false;
    }

    // Uploads the changed part of the premultiplied overlay.
    void UploadUi(const BYTE* bits, SIZE full, RECT changed)
    {
        if (!target) return;
        if (!ui || uiSize.cx != full.cx || uiSize.cy != full.cy) {
            DropUi();
            ui = CreateD2dBitmap(target.get(), full.cx, full.cy, kD2dPremultiplied);
            if (!ui) return;
            uiSize = full;
            changed = { 0, 0, full.cx, full.cy };
        }
        if (IsRectEmpty(&changed)) return;
        const D2dRectU to = { (UINT32)changed.left, (UINT32)changed.top,
                              (UINT32)changed.right, (UINT32)changed.bottom };
        const void* from =
            bits + ((size_t)changed.top * full.cx + changed.left) * 4;
        if (FAILED(ComCall<HRESULT>(ui.get(), kBitmapCopyFromMemory, &to, from,
                                    (UINT32)(full.cx * 4))))
            DropUi();
    }

    void DrawUi() // 1:1
    {
        const D2dRectF to = { 0, 0, (float)uiSize.cx, (float)uiSize.cy };
        ComCall<void>(target.get(), kTargetDrawBitmap, ui.get(), &to, 1.0f,
                      kD2dNearest, (const D2dRectF*)nullptr);
    }
};

// ================================================================ PSD (psd_sdk.dll)

// These must match psd_info and psd_layer_info in the DLL.
struct PsdInfo {
    uint32_t width, height, channels, bits;
    uint32_t colorMode, version, layerCount, alphaCount;
    uint8_t hasIcc, hasXmp, hasThumbnail, hasMerged, hasTransparency, reserved[3];
};
struct PsdLayerInfo {
    uint32_t index;
    int32_t parent;
    uint32_t depth, type; // 1 open folder, 2 closed folder, 3 section divider
    int32_t left, top, right, bottom;
    uint8_t opacity, fill, visible, clipping;
    uint32_t blend;
    uint8_t hasUserMask, hasVectorMask;
    int32_t userLeft, userTop, userRight, userBottom;
    uint8_t userColor, userDensity;
    double userFeather;
    int32_t vectorLeft, vectorTop, vectorRight, vectorBottom;
    uint8_t vectorColor, vectorDensity;
    double vectorFeather;
    uint32_t channelCount;
    uint8_t passThrough, reserved[3];
    uint32_t id;
    int32_t smartObject;
};
static_assert(sizeof(PsdInfo) == 40, "psd_info ABI");
static_assert(sizeof(PsdLayerInfo) == 120, "psd_layer_info ABI");

typedef int (__stdcall* PsdCompositeFn)(const void*, uint8_t*, size_t, size_t,
                                        uint8_t*, size_t, uint32_t*, uint32_t*);
typedef int (__stdcall* PsdLayerFn)(const void*, uint32_t, uint8_t*, size_t, size_t,
                                    uint8_t*, size_t, uint32_t*, uint32_t*);

struct PsdApi {
    void* (__stdcall* open)(const uint8_t*, size_t);
    void (__stdcall* close)(void*);
    int (__stdcall* info)(const void*, PsdInfo*);
    int (__stdcall* layerInfo)(const void*, uint32_t, PsdLayerInfo*);
    int (__stdcall* layerName)(const void*, uint32_t, char*, size_t, size_t*);
    int (__stdcall* compositeWork)(const void*, size_t*);
    int (__stdcall* layerWork)(const void*, uint32_t, size_t*);
    PsdCompositeFn composite;
    PsdLayerFn layer, userMask, vectorMask;
    bool ok = false;

    PsdApi()
    {
        HMODULE dll = LoadAnyLocal({ L"psd_sdk.dll" }, "psd_open");
        Bind(dll, open, "psd_open");
        Bind(dll, close, "psd_close");
        Bind(dll, info, "psd_get_info");
        Bind(dll, layerInfo, "psd_get_layer_info");
        Bind(dll, layerName, "psd_get_layer_name");
        Bind(dll, compositeWork, "psd_get_composite_workbuf_len");
        Bind(dll, layerWork, "psd_get_layer_workbuf_len");
        Bind(dll, composite, "psd_decode_composite_into");
        Bind(dll, layer, "psd_decode_layer_into");
        Bind(dll, userMask, "psd_decode_layer_user_mask_into");
        Bind(dll, vectorMask, "psd_decode_layer_vector_mask_into");
        ok = open && close && info && layerInfo && layerName && compositeWork &&
             layerWork && composite && layer && userMask && vectorMask;
    }
};

static const PsdApi& GetPsd()
{
    static PsdApi api;
    return api;
}

static constexpr uint32_t Tag(const char (&s)[5])
{
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8) | (uint32_t)(uint8_t)s[3];
}

// Soft light for every (backdrop, layer) pair, computed once.
static const std::vector<uint8_t>& SoftLight()
{
    static const std::vector<uint8_t> table = [] {
        std::vector<uint8_t> t(65536);
        for (int i = 0; i < 65536; ++i) {
            const double x = (i >> 8) / 255.0, y = (i & 255) / 255.0;
            const double d = x <= 0.25 ? ((16 * x - 12) * x + 4) * x : sqrt(x);
            const double r = y <= 0.5 ? x - (1 - 2 * y) * x * (1 - x)
                                      : x + (2 * y - 1) * (d - x);
            t[i] = (uint8_t)std::clamp((int)(r * 255 + 0.5), 0, 255);
        }
        return t;
    }();
    return table;
}

// Photoshop's separable blend modes: b is the backdrop, s the layer, both 0..255.
// Modes not listed here are drawn as Normal.
static int BlendChannel(uint32_t mode, int b, int s)
{
    auto multiply = [](int x, int y) { return (int)Div255(x * y); };
    auto hard = [](int x, int y) {
        return y <= 127 ? (int)Div255(2 * y * x)
                        : 255 - (int)Div255(2 * (255 - y) * (255 - x));
    };
    auto dodge = [](int x, int y) {
        return x == 0 ? 0 : y >= 255 ? 255 : std::min(255, x * 255 / (255 - y));
    };
    auto burn = [](int x, int y) {
        return x == 255 ? 255 : y <= 0 ? 0 : 255 - std::min(255, (255 - x) * 255 / y);
    };

    switch (mode) {
    case Tag("mul "): return multiply(b, s);
    case Tag("scrn"): return b + s - multiply(b, s);
    case Tag("over"): return hard(s, b);
    case Tag("hLit"): return hard(b, s);
    case Tag("dark"): return std::min(b, s);
    case Tag("lite"): return std::max(b, s);
    case Tag("div "): return dodge(b, s);
    case Tag("idiv"): return burn(b, s);
    case Tag("lbrn"): return std::max(0, b + s - 255);
    case Tag("lddg"): return std::min(255, b + s);
    case Tag("vLit"): return s < 128 ? burn(b, 2 * s) : dodge(b, 2 * (s - 128));
    case Tag("lLit"): return std::clamp(b + 2 * s - 255, 0, 255);
    case Tag("pLit"): return s < 128 ? std::min(b, 2 * s) : std::max(b, 2 * s - 255);
    case Tag("hMix"): return b + s >= 255 ? 255 : 0;
    case Tag("diff"): return abs(b - s);
    case Tag("smud"): return std::max(0, b + s - 2 * multiply(b, s));
    case Tag("fsub"): return std::max(0, b - s);
    case Tag("fdiv"): return s == 0 ? 255 : std::min(255, b * 255 / s);
    case Tag("sLit"): return SoftLight()[(size_t)b * 256 + s];
    default: return s;
    }
}

#ifdef VIEWER_SSE2
// Div255 on eight 16-bit values, each at most 255 * 255.
static inline __m128i Div255x8(__m128i x)
{
    const __m128i sum = _mm_add_epi16(_mm_add_epi16(x, _mm_set1_epi16(1)),
                                      _mm_srli_epi16(x, 8));
    return _mm_srli_epi16(sum, 8);
}

// Normal "over" for two premultiplied pixels widened to 16 bits per channel.
// 's' is scaled by the opacity in place; returns what remains of 'd'.
static inline __m128i OverHalf(__m128i& s, __m128i d, __m128i opacity)
{
    s = Div255x8(_mm_mullo_epi16(s, opacity));
    const __m128i a = _mm_shufflehi_epi16(_mm_shufflelo_epi16(s, 0xFF), 0xFF);
    return Div255x8(_mm_mullo_epi16(d, _mm_sub_epi16(_mm_set1_epi16(255), a)));
}
#endif

// Normal mode, not atop: one row of premultiplied "over".
static void BlendNormalRow(BYTE* d, const BYTE* s, int count, unsigned opacity)
{
#ifdef VIEWER_SSE2
    const __m128i zero = _mm_setzero_si128();
    const __m128i ones = _mm_set1_epi8(-1);
    const __m128i op = _mm_set1_epi16((short)opacity);
    for (; count >= 4; count -= 4, s += 16, d += 16) {
        const __m128i src = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
        if ((_mm_movemask_epi8(_mm_cmpeq_epi8(src, zero)) & 0x8888) == 0x8888)
            continue; // all transparent
        __m128i* const to = reinterpret_cast<__m128i*>(d);
        if (opacity == 255 &&
            (_mm_movemask_epi8(_mm_cmpeq_epi8(src, ones)) & 0x8888) == 0x8888) {
            _mm_storeu_si128(to, src); // all opaque
            continue;
        }
        const __m128i under = _mm_loadu_si128(to);
        __m128i lo = _mm_unpacklo_epi8(src, zero), hi = _mm_unpackhi_epi8(src, zero);
        const __m128i dlo = OverHalf(lo, _mm_unpacklo_epi8(under, zero), op);
        const __m128i dhi = OverHalf(hi, _mm_unpackhi_epi8(under, zero), op);
        _mm_storeu_si128(to, _mm_adds_epu8(_mm_packus_epi16(lo, hi),
                                           _mm_packus_epi16(dlo, dhi)));
    }
#endif
    for (; count > 0; --count, s += 4, d += 4) {
        const unsigned as = Div255(s[3] * opacity);
        if (!as) continue;
        if (as == 255) {
            memcpy(d, s, 4);
            continue;
        }
        const unsigned keep = 255 - as;
        for (int k = 0; k < 4; ++k)
            d[k] = (BYTE)std::min(255u, Div255(s[k] * opacity) + Div255(d[k] * keep));
    }
}

// One row of any other blend mode, or of a clipping ('atop') layer.
template <bool kAtop>
static void BlendModeRow(BYTE* d, const BYTE* s, int count, uint32_t mode,
                         unsigned opacity)
{
    for (; count > 0; --count, s += 4, d += 4) {
        const unsigned as = Div255(s[3] * opacity);
        if (!as) continue;
        const unsigned ab = d[3];
        if constexpr (kAtop) {
            if (!ab) continue;
        }
        for (int k = 0; k < 3; ++k) {
            const unsigned ps = Div255(s[k] * opacity);
            unsigned value = Div255(d[k] * (255 - as));
            const int cs = (int)std::min(255u, ps * 255 / as);
            const int cb = ab ? (int)std::min(255u, d[k] * 255u / ab) : 0;
            value += Div255(Div255(as * ab) * BlendChannel(mode, cb, cs));
            if constexpr (!kAtop) value += Div255(ps * (255 - ab));
            d[k] = (BYTE)std::min(255u, value);
        }
        if constexpr (!kAtop) d[3] = (BYTE)std::min(255u, as + Div255(ab * (255 - as)));
    }
}

// Composites premultiplied src onto premultiplied dst at (left, top).
// 'atop' is used for clipping layers: the destination keeps its own transparency.
static void BlendOnto(Image& dst, const Image& src, int left, int top, uint32_t mode,
                      unsigned opacity, bool atop)
{
    const int x0 = std::max(0, left), y0 = std::max(0, top);
    const int x1 = std::min(dst.width, left + src.width);
    const int y1 = std::min(dst.height, top + src.height);
    if (x0 >= x1 || y0 >= y1 || !opacity) return;
    const bool normal = mode == Tag("norm") && !atop;

    for (int y = y0; y < y1; ++y) {
        const BYTE* s = &src.pixels[((size_t)(y - top) * src.width + (x0 - left)) * 4];
        BYTE* d = &dst.pixels[((size_t)y * dst.width + x0) * 4];
        if (normal) BlendNormalRow(d, s, x1 - x0, opacity);
        else if (atop) BlendModeRow<true>(d, s, x1 - x0, mode, opacity);
        else BlendModeRow<false>(d, s, x1 - x0, mode, opacity);
    }
}

static bool PsdSizeAllowed(long long w, long long h)
{
    return w > 0 && h > 0;
}

// The two canvas pixels around an output pixel center, kept inside [lo, hi), and
// the weight (0..256) of the second one.
struct PsdTap {
    int a, b;
    unsigned t;
};

static PsdTap TapAt(int at, double step, int lo, int hi)
{
    const double f = (at + 0.5) * step - 0.5;
    const int i = (int)floor(f);
    return { std::clamp(i, lo, hi - 1), std::clamp(i + 1, lo, hi - 1),
             (unsigned)((f - i) * 256 + 0.5) };
}

static unsigned Bilinear(unsigned p00, unsigned p01, unsigned p10, unsigned p11,
                         unsigned tx, unsigned ty)
{
    const unsigned top = p00 * (256 - tx) + p01 * tx;
    const unsigned bottom = p10 * (256 - tx) + p11 * tx;
    return (top * (256 - ty) + bottom * ty + 32768) >> 16;
}

struct PsdMask {
    RECT rc = {};
    unsigned outside = 0, density = 255;
    std::vector<uint8_t> pixels;

    // Coverage at a canvas position.
    unsigned At(int x, int y) const
    {
        unsigned value = outside;
        if (!pixels.empty() && x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom)
            value = pixels[(size_t)(y - rc.top) * Width(rc) + (x - rc.left)];
        return 255 - Div255((255 - value) * density);
    }
};

struct PsdLayer {
    PsdLayerInfo info = {};
    std::wstring name;
    bool Group() const { return info.type == 1 || info.type == 2; }
};

// A decoded layer: premultiplied pixels and their position on the output canvas.
struct PsdPatch {
    int x = 0, y = 0;
    Image image;
};

// One open PSD or PSB. 'layers' and 'children' never change after loading. All other
// work is done by one thread at a time.
struct PsdDocument {
    Bytes data; // borrowed by the handle until closed
    void* handle = nullptr;
    int width = 0, height = 0; // canvas size
    bool merged = false; // the file holds a flattened image
    std::vector<PsdLayer> layers; // bottom to top
    std::vector<std::vector<int>> children; // [0] = root, [i + 1] = group i
    double scale = 1.0; // canvas to output
    SIZE out = {};

    // Scratch buffers and decoded layers, used by the one rendering thread.
    mutable std::vector<uint8_t> workBuf, pixelBuf, maskBuf;
    mutable std::vector<PsdPatch> cachedPatches;
    mutable std::vector<uint8_t> cacheState; // 0 = uncached, 1 = decoded, 2 = empty

    PsdDocument() = default;
    PsdDocument(const PsdDocument&) = delete;
    PsdDocument& operator=(const PsdDocument&) = delete;
    ~PsdDocument() { if (handle) GetPsd().close(handle); }

    // Reads the file, unless 'data' was already filled from an archive.
    bool Load(const wchar_t* path, SIZE screen)
    {
        (void)screen; // full resolution is kept for GPU scaling and zoom
        const PsdApi& api = GetPsd();
        if (!api.ok) return false;
        if (!data) {
            data = std::make_shared<std::vector<BYTE>>();
            const long long total = ReadStart(path, *data, SIZE_MAX);
            if (total <= 0 || (unsigned long long)total != data->size()) return false;
        }
        if (data->empty()) return false;
        handle = api.open(data->data(), data->size());
        PsdInfo info = {};
        if (!handle || !api.info(handle, &info) ||
            !PsdSizeAllowed(info.width, info.height))
            return false;
        width = (int)info.width;
        height = (int)info.height;
        merged = info.hasMerged != 0;
        scale = 1.0;
        out = { width, height };

        layers.resize(info.layerCount);
        children.resize((size_t)info.layerCount + 1);
        cachedPatches.clear();
        cachedPatches.resize(info.layerCount);
        cacheState.assign(info.layerCount, 0);
        for (uint32_t i = 0; i < info.layerCount; ++i) {
            PsdLayer& layer = layers[i];
            if (!api.layerInfo(handle, i, &layer.info)) return false;
            layer.name = Name(i);
            const int parent = layer.info.parent;
            if (layer.info.type != 3 && parent >= -1 && parent < (int)info.layerCount)
                children[(size_t)(parent + 1)].push_back((int)i);
        }
        return true;
    }

    std::wstring Name(uint32_t i) const
    {
        size_t size = 0;
        if (!GetPsd().layerName(handle, i, nullptr, 0, &size) || size <= 1) return L"";
        std::string utf(size, '\0');
        if (!GetPsd().layerName(handle, i, &utf[0], size, &size)) return L"";
        const int count = MultiByteToWideChar(CP_UTF8, 0, utf.c_str(), -1, nullptr, 0);
        if (count <= 1) return L"";
        std::wstring name((size_t)count, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf.c_str(), -1, &name[0], count);
        name.resize((size_t)count - 1);
        // Trailing blanks would keep the text away from the right edge of the panel.
        while (!name.empty() &&
               (name.back() <= L' ' || name.back() == 0x00A0 || name.back() == 0x3000))
            name.pop_back();
        return name;
    }

    // Visibility as saved in the file.
    std::vector<char> Defaults() const
    {
        std::vector<char> visible(layers.size());
        std::transform(layers.begin(), layers.end(), visible.begin(),
                       [](const PsdLayer& l) { return (char)(l.info.visible != 0); });
        return visible;
    }

    void AddMask(std::vector<PsdMask>& masks, uint32_t i, PsdLayerFn decode, RECT rc,
                 unsigned color, unsigned density) const
    {
        PsdMask mask;
        mask.rc = rc;
        mask.outside = color;
        mask.density = density;
        const long long w = (long long)rc.right - rc.left, h = (long long)rc.bottom - rc.top;
        if (w > 0 && h > 0) {
            size_t need = 0;
            if (!PsdSizeAllowed(w, h) || !GetPsd().layerWork(handle, i, &need)) return;
            workBuf.resize(need);
            maskBuf.assign((size_t)(w * h), 0);
            if (!decode(handle, i, maskBuf.data(), maskBuf.size(), (size_t)w,
                        workBuf.data(), workBuf.size(), nullptr, nullptr))
                return;
            // The mask owns a copy: group masks outlive later decodes.
            mask.pixels.assign(maskBuf.begin(), maskBuf.end());
        }
        masks.push_back(std::move(mask));
    }

    std::vector<PsdMask> Masks(int i) const
    {
        const PsdLayerInfo& n = layers[i].info;
        std::vector<PsdMask> masks;
        if (n.hasUserMask)
            AddMask(masks, i, GetPsd().userMask,
                    { n.userLeft, n.userTop, n.userRight, n.userBottom },
                    n.userColor, n.userDensity);
        if (n.hasVectorMask)
            AddMask(masks, i, GetPsd().vectorMask,
                    { n.vectorLeft, n.vectorTop, n.vectorRight, n.vectorBottom },
                    n.vectorColor, n.vectorDensity);
        return masks;
    }

    static unsigned Coverage(const std::vector<PsdMask>& masks, int x, int y)
    {
        unsigned value = 255;
        for (const PsdMask& m : masks) value = Div255(value * m.At(x, y));
        return value;
    }

    // Coverage at an output pixel.
    unsigned OutputCoverage(const std::vector<PsdMask>& masks, int x, int y) const
    {
        if (scale >= 1.0) return Coverage(masks, x, y);
        const PsdTap h = TapAt(x, 1.0 / scale, 0, width);
        const PsdTap v = TapAt(y, 1.0 / scale, 0, height);
        return Bilinear(Coverage(masks, h.a, v.a), Coverage(masks, h.b, v.a),
                        Coverage(masks, h.a, v.b), Coverage(masks, h.b, v.b), h.t, v.t);
    }

    // Writes one premultiplied pixel from a straight-alpha source and final alpha.
    static void Premultiply(BYTE* d, const BYTE* s, unsigned a)
    {
        if (a == 255) {
            memcpy(d, s, 4);
        } else if (!a) {
            memset(d, 0, 4);
        } else {
            for (int k = 0; k < 3; ++k) d[k] = (BYTE)Div255(s[k] * a);
            d[3] = (BYTE)a;
        }
    }

    // Decodes a layer once: cropped to the canvas, masked, and copied 1:1 or sampled
    // bilinearly to the output size. Fails for layers without pixels.
    bool Patch(int i, const PsdPatch*& outPatch, const StopFlag& stop) const
    {
        if (cacheState[i] == 1) {
            outPatch = &cachedPatches[i];
            return true;
        }
        if (cacheState[i] == 2 || stop) return false;
        auto empty = [this, i] {
            cacheState[i] = 2;
            return false;
        };

        const PsdLayerInfo& n = layers[i].info;
        const long long w = (long long)n.right - n.left, h = (long long)n.bottom - n.top;
        const RECT canvas = { 0, 0, width, height };
        const RECT bounds = { n.left, n.top, n.right, n.bottom };
        RECT crop;
        if (!PsdSizeAllowed(w, h) || !IntersectRect(&crop, &canvas, &bounds))
            return empty();

        size_t need = 0;
        if (!GetPsd().layerWork(handle, i, &need)) return empty();
        workBuf.resize(need);
        pixelBuf.assign((size_t)(w * h) * 4, 0);
        if (!GetPsd().layer(handle, i, pixelBuf.data(), pixelBuf.size(), (size_t)w * 4,
                            workBuf.data(), workBuf.size(), nullptr, nullptr))
            return empty();

        const std::vector<PsdMask> masks = Masks(i);
        PsdPatch patch;
        patch.x = (int)(crop.left * scale + 0.5);
        patch.y = (int)(crop.top * scale + 0.5);
        if (!patch.image.Allocate(
                std::max(1, (int)(crop.right * scale + 0.5) - patch.x),
                std::max(1, (int)(crop.bottom * scale + 0.5) - patch.y)))
            return empty();

        // A canvas pixel of this layer, masked and premultiplied.
        auto fetch = [&](BYTE* to, int cx, int cy) {
            const BYTE* s = &pixelBuf[((size_t)(cy - n.top) * (size_t)w +
                                       (size_t)(cx - n.left)) * 4];
            unsigned a = s[3];
            if (a && !masks.empty()) a = Div255(a * Coverage(masks, cx, cy));
            Premultiply(to, s, a);
        };
        BYTE* d = patch.image.pixels.data();
        if (scale >= 1.0) { // 1:1, no resampling
            for (int y = 0; y < patch.image.height; ++y) {
                if (stop) return false; // stays uncached
                for (int x = 0; x < patch.image.width; ++x, d += 4)
                    fetch(d, patch.x + x, patch.y + y);
            }
        } else { // interpolate premultiplied values, so edges get no fringes
            const double step = 1.0 / scale;
            std::vector<PsdTap> columns((size_t)patch.image.width);
            for (int x = 0; x < patch.image.width; ++x)
                columns[x] = TapAt(patch.x + x, step, (int)crop.left, (int)crop.right);
            for (int y = 0; y < patch.image.height; ++y) {
                if (stop) return false; // stays uncached
                const PsdTap row =
                    TapAt(patch.y + y, step, (int)crop.top, (int)crop.bottom);
                for (int x = 0; x < patch.image.width; ++x, d += 4) {
                    const PsdTap& col = columns[x];
                    BYTE q[4][4];
                    fetch(q[0], col.a, row.a);
                    fetch(q[1], col.b, row.a);
                    fetch(q[2], col.a, row.b);
                    fetch(q[3], col.b, row.b);
                    for (int k = 0; k < 4; ++k)
                        d[k] = (BYTE)Bilinear(q[0][k], q[1][k], q[2][k], q[3][k],
                                              col.t, row.t);
                }
            }
        }
        cachedPatches[i] = std::move(patch);
        cacheState[i] = 1;
        outPatch = &cachedPatches[i];
        return true;
    }

    // Draws a single (non-group) layer, if it has pixels.
    void DrawLayer(int i, Image& into, uint32_t mode, unsigned opacity, bool atop,
                   const StopFlag& stop) const
    {
        const PsdPatch* patch = nullptr;
        if (Patch(i, patch, stop))
            BlendOnto(into, patch->image, patch->x, patch->y, mode, opacity, atop);
    }

    // Mixes 'changed' into 'canvas' by opacity and masks. Used for pass-through groups
    // (changed = canvas with the group applied).
    void Mix(Image& canvas, const Image& changed, unsigned opacity,
             const std::vector<PsdMask>& masks) const
    {
        size_t at = 0;
        for (int y = 0; y < canvas.height; ++y) {
            for (int x = 0; x < canvas.width; ++x, at += 4) {
                unsigned m = opacity;
                if (!masks.empty()) m = Div255(m * OutputCoverage(masks, x, y));
                if (!m) continue;
                for (int k = 0; k < 4; ++k)
                    canvas.pixels[at + k] = (BYTE)std::min(255u,
                        Div255(canvas.pixels[at + k] * (255 - m)) +
                        Div255(changed.pixels[at + k] * m));
            }
        }
    }

    // Draws one layer or group by itself into a transparent, canvas-sized image.
    bool Isolate(int i, Image& into, unsigned opacity, const std::vector<char>& visible,
                 const StopFlag& stop) const
    {
        if (!into.Allocate(out.cx, out.cy)) return false;
        if (!layers[i].Group()) {
            DrawLayer(i, into, Tag("norm"), opacity, false, stop);
            return !stop;
        }
        if (!RenderGroup(i, into, visible, stop)) return false;
        const std::vector<PsdMask> masks = Masks(i);
        if (masks.empty()) return true;
        BYTE* p = into.pixels.data();
        for (int y = 0; y < into.height; ++y) {
            for (int x = 0; x < into.width; ++x, p += 4) {
                const unsigned m = OutputCoverage(masks, x, y);
                if (m != 255)
                    for (int k = 0; k < 4; ++k) p[k] = (BYTE)Div255(p[k] * m);
            }
        }
        return true;
    }

    // True if drawing the group's content straight onto the backdrop looks the same
    // as isolating it first: nothing visible in it blends with what lies below.
    bool BlendsNormally(int parent, const std::vector<char>& visible) const
    {
        const std::vector<int>& list = children[(size_t)(parent + 1)];
        for (size_t j = 0; j < list.size();) {
            const int base = list[j];
            size_t end = j + 1;
            bool clipped = false;
            for (; end < list.size() && layers[list[end]].info.clipping; ++end)
                clipped = clipped || visible[list[end]] != 0;
            j = end;
            if (!visible[base]) continue;

            const PsdLayer& layer = layers[base];
            if (layer.Group() && layer.info.passThrough && !clipped) {
                if (!BlendsNormally(base, visible)) return false;
            } else if (layer.info.blend != Tag("norm") &&
                       !(layer.Group() && layer.info.blend == Tag("pass"))) {
                return false;
            }
        }
        return true;
    }

    bool RenderGroup(int parent, Image& canvas, const std::vector<char>& visible,
                     const StopFlag& stop) const
    {
        const std::vector<int>& list = children[(size_t)(parent + 1)];
        for (size_t j = 0; j < list.size();) {
            if (stop) return false;
            // A base layer and the clipping layers that sit on top of it.
            const int base = list[j];
            const size_t first = j + 1;
            size_t end = first;
            while (end < list.size() && layers[list[end]].info.clipping) ++end;
            j = end;
            if (!visible[base]) continue;

            const bool clipped = std::any_of(list.begin() + first, list.begin() + end,
                                             [&](int i) { return visible[i] != 0; });
            const PsdLayer& layer = layers[base];
            const unsigned fill = layer.Group() ? 255 : layer.info.fill;

            if (!clipped && !layer.Group()) {
                DrawLayer(base, canvas, layer.info.blend,
                          Div255(layer.info.opacity * fill), false, stop);
                continue;
            }
            if (!clipped && layer.info.passThrough) {
                const std::vector<PsdMask> masks = Masks(base);
                if (layer.info.opacity == 255 && masks.empty()) {
                    if (!RenderGroup(base, canvas, visible, stop)) return false;
                } else {
                    Image changed = canvas;
                    if (!RenderGroup(base, changed, visible, stop)) return false;
                    Mix(canvas, changed, layer.info.opacity, masks);
                }
                continue;
            }

            // A plain Normal group needs no temporary canvas.
            if (!clipped && layer.info.opacity == 255 && layer.info.blend == Tag("norm") &&
                !layer.info.hasUserMask && !layer.info.hasVectorMask &&
                BlendsNormally(base, visible)) {
                if (!RenderGroup(base, canvas, visible, stop)) return false;
                continue;
            }

            Image isolated;
            if (!Isolate(base, isolated, fill, visible, stop)) return false;
            for (size_t c = first; c < end; ++c) {
                const int i = list[c];
                if (!visible[i]) continue;
                const PsdLayerInfo& n = layers[i].info;
                if (layers[i].Group()) {
                    Image group;
                    if (!Isolate(i, group, 255, visible, stop)) return false;
                    BlendOnto(isolated, group, 0, 0, n.blend, n.opacity, true);
                } else {
                    DrawLayer(i, isolated, n.blend, Div255(n.opacity * n.fill), true, stop);
                }
            }
            const uint32_t mode =
                layer.info.blend == Tag("pass") ? Tag("norm") : layer.info.blend;
            BlendOnto(canvas, isolated, 0, 0, mode, layer.info.opacity, false);
        }
        return !stop;
    }

    // With the saved visibility, the file's own flattened image is used, which is
    // exactly what Photoshop showed. Otherwise the layers are composited here.
    bool Render(const std::vector<char>& visible, Image& img, const StopFlag& stop) const
    {
        const PsdApi& api = GetPsd();
        size_t need = 0;
        if (merged && visible == Defaults() && api.compositeWork(handle, &need)) {
            Image whole; // full canvas size
            whole.width = width;
            whole.height = height;
            whole.pixels.resize((size_t)width * height * 4);
            std::vector<uint8_t> work(need);
            if (api.composite(handle, whole.pixels.data(), whole.pixels.size(),
                              (size_t)width * 4, work.data(), work.size(),
                              nullptr, nullptr)) {
                // Already matted on white.
                for (size_t i = 3; i < whole.pixels.size(); i += 4) whole.pixels[i] = 255;
                if (out.cx == width && out.cy == height) {
                    img = std::move(whole);
                    return true;
                }
                if (!img.Allocate(out.cx, out.cy)) return false;
                BYTE* d = img.pixels.data();
                const double stepX = (double)width / img.width;
                const double stepY = (double)height / img.height;
                std::vector<PsdTap> columns((size_t)img.width);
                for (int x = 0; x < img.width; ++x)
                    columns[x] = TapAt(x, stepX, 0, width);
                for (int y = 0; y < img.height; ++y) {
                    if (stop) return false;
                    const PsdTap row = TapAt(y, stepY, 0, height);
                    const BYTE* top = &whole.pixels[(size_t)row.a * width * 4];
                    const BYTE* bottom = &whole.pixels[(size_t)row.b * width * 4];
                    for (int x = 0; x < img.width; ++x, d += 4) {
                        const PsdTap& col = columns[x];
                        const size_t a = (size_t)col.a * 4, b = (size_t)col.b * 4;
                        for (int k = 0; k < 4; ++k)
                            d[k] = (BYTE)Bilinear(top[a + k], top[b + k],
                                                  bottom[a + k], bottom[b + k],
                                                  col.t, row.t);
                    }
                }
                return !stop;
            }
        }
        if (layers.empty()) return false;

        Image canvas;
        if (!canvas.Allocate(out.cx, out.cy) || !RenderGroup(-1, canvas, visible, stop))
            return false;
        for (size_t i = 0; i < canvas.pixels.size(); i += 4) { // put on white
            BYTE* p = &canvas.pixels[i];
            const unsigned white = 255 - p[3];
            if (!white) continue;
            for (int k = 0; k < 3; ++k) p[k] = (BYTE)std::min(255u, p[k] + white);
            p[3] = 255;
        }
        img = std::move(canvas);
        return true;
    }
};

// ================================================================ Decoding

using JpegPtr = std::unique_ptr<void, int (*)(void*)>;
using JxlPtr = std::unique_ptr<void, void (*)(void*)>;

// Returns a decompressor that has read the JPEG header, or null.
static JpegPtr ReadJpegHeader(const std::vector<BYTE>& data, int& w, int& h, int& space)
{
    const Codecs& c = GetCodecs();
    JpegPtr tj(nullptr, c.tjDestroy);
    if (!c.tjInit || !c.tjHeader || !c.tjDestroy) return tj;
    tj.reset(c.tjInit());
    int sub = 0;
    if (tj && c.tjHeader(tj.get(), data.data(), (unsigned long)data.size(),
                         &w, &h, &sub, &space) != 0)
        tj.reset();
    return tj;
}

// Decodes at full native resolution; scaling is left to the GPU.
static bool DecodeJpeg(const std::vector<BYTE>& data, Image& img, SIZE screen, SIZE& source)
{
    const Codecs& c = GetCodecs();
    if (!c.tjDecode) return false;
    int w = 0, h = 0, space = 0;
    const JpegPtr tj = ReadJpegHeader(data, w, h, space);
    if (!tj || w <= 0 || h <= 0) return false;

    (void)screen; // full resolution is kept for zooming
    source = { w, h };
    if (!img.Allocate(w, h)) return false;

    const bool cmyk = space == 3 || space == 4; // CMYK or YCCK
    const int flags = 256 /* fast upsample */ | 2048 /* fast DCT */;
    // Keep images that only raised a warning, such as slightly truncated files.
    if (c.tjDecode(tj.get(), data.data(), (unsigned long)data.size(), img.pixels.data(),
                   img.width, img.width * 4, img.height,
                   cmyk ? 11 /* CMYK */ : 8 /* BGRA */, flags) != 0 &&
        (!c.tjErrorCode || c.tjErrorCode(tj.get()) != 0))
        return false;

    if (cmyk) { // assumes the usual inverted (Adobe) CMYK
        for (size_t i = 0; i < img.pixels.size(); i += 4) {
            BYTE* p = &img.pixels[i];
            const unsigned k = p[3];
            const BYTE r = (BYTE)Div255(p[0] * k), b = (BYTE)Div255(p[2] * k);
            p[0] = b;
            p[1] = (BYTE)Div255(p[1] * k);
            p[2] = r;
            p[3] = 255;
        }
    }
    return true;
}

// GIF and WebP, still or animated.
static bool DecodeGifOrWebp(const Bytes& data, Picture& pic, const StopFlag& stop)
{
    auto player = std::make_shared<AnimPlayer>();
    if (player->Open(data, pic.full, stop)) {
        player->Start();
        pic.loops = player->info.loops;
        pic.anim = player;
        return !stop;
    }
    // Still image, or an animation that could only show its first frame.
    if (stop || !DecodeStill(data->data(), data->size(), pic.full)) return false;
    FlattenAlpha(pic.full);
    return true;
}

// Subscribes to events and hands the whole file to a JPEG XL decoder.
static bool FeedJxl(void* dec, const std::vector<BYTE>& data, int events)
{
    const Codecs& c = GetCodecs();
    if (c.jxlSubscribe(dec, events) != 0 ||
        c.jxlSetInput(dec, data.data(), data.size()) != 0)
        return false;
    c.jxlCloseInput(dec);
    return true;
}

static bool DecodeJxl(const std::vector<BYTE>& data, Image& img)
{
    const Codecs& c = GetCodecs();
    if (!c.JxlReady() || !c.jxlOutSize || !c.jxlSetOut) return false;

    // No parallel runner: jxl.dll decodes on the calling thread.
    const JxlPtr dec(c.jxlCreate(nullptr), c.jxlDestroy);
    if (!dec) return false;
    if (!FeedJxl(dec.get(), data, 0x40 | 0x400 | 0x1000)) return false;

    const JxlFormat format = { 4, 2 /* uint8 */, 0, 0 };
    bool haveBuffer = false;
    for (;;) {
        const int status = c.jxlProcess(dec.get());
        if (status == 0x1000) break; // JXL_DEC_FULL_IMAGE
        if (status == 0) { // JXL_DEC_SUCCESS: valid only if pixels were requested
            if (!haveBuffer) return false;
            break;
        }
        if (status == 0x400) continue; // JXL_DEC_FRAME
        if (status == 0x40) { // basic info
            JxlInfo info = {};
            if (c.jxlGetInfo(dec.get(), &info) != 0 || !img.Allocate(info.xsize, info.ysize))
                return false;
        } else if (status == 5) { // needs output buffer
            size_t size = 0;
            if (c.jxlOutSize(dec.get(), &format, &size) != 0 || size != img.pixels.size() ||
                c.jxlSetOut(dec.get(), &format, img.pixels.data(), size) != 0)
                return false;
            haveBuffer = true;
        } else {
            return false;
        }
    }
    for (size_t i = 0; i < img.pixels.size(); i += 4) // RGBA to BGRA
        std::swap(img.pixels[i], img.pixels[i + 2]);
    return true;
}

static bool IsJxlData(const BYTE* d)
{
    return (d[0] == 0xFF && d[1] == 0x0A) || memcmp(d, "\0\0\0\x0CJXL ", 8) == 0;
}

static bool Decode(const Bytes& bytes, Picture& pic, SIZE screen, const StopFlag& stop)
{
    const std::vector<BYTE>& data = *bytes;
    if (stop || data.size() < 12) return false;
    const BYTE* d = data.data();
    if (d[0] == 0xFF && d[1] == 0xD8)
        return DecodeJpeg(data, pic.full, screen, pic.source);

    bool ok = false;
    const bool webp = memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0;
    if (webp || memcmp(d, "GIF8", 4) == 0) {
        ok = DecodeGifOrWebp(bytes, pic, stop); // flattens each frame itself
    } else {
        if (memcmp(d, "\x89PNG", 4) == 0) {
            ok = DecodeStill(d, data.size(), pic.full);
        } else if (IsJxlData(d)) {
            ok = DecodeJxl(data, pic.full);
            if (!ok) { // try Skia, after freeing any partial buffer
                pic.full = Image();
                ok = DecodeStill(d, data.size(), pic.full);
            }
        }
        if (ok) FlattenAlpha(pic.full);
    }
    if (ok) pic.source = { pic.full.width, pic.full.height };
    return ok;
}

// ================================================================ 7-Zip interfaces

#define SEVENZIP_IID(name, group, id) \
    static const GUID name = { 0x23170f69, 0x40c1, 0x278a, { 0, 0, 0, group, 0, id, 0, 0 } }

SEVENZIP_IID(IID_SeqInStream, 3, 0x01);
SEVENZIP_IID(IID_SeqOutStream, 3, 0x02);
SEVENZIP_IID(IID_InStream_, 3, 0x03);
SEVENZIP_IID(IID_Progress_, 0, 0x05);
SEVENZIP_IID(IID_InArchive_, 6, 0x60);
SEVENZIP_IID(IID_ExtractCallback_, 6, 0x20);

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
    STDMETHOD(GetArchiveProperty)(PROPID id, PROPVARIANT* value) = 0;
    STDMETHOD(GetNumberOfProperties)(UINT32* count) = 0;
    STDMETHOD(GetPropertyInfo)(UINT32 i, BSTR* name, PROPID* id, VARTYPE* type) = 0;
    STDMETHOD(GetNumberOfArchiveProperties)(UINT32* count) = 0;
    STDMETHOD(GetArchivePropertyInfo)(UINT32 i, BSTR* name, PROPID* id, VARTYPE* type) = 0;
};

template <class I>
struct ComObject : I {
    LONG refs = 1;
    virtual ~ComObject() {}
    virtual bool Supports(REFIID iid) = 0;
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == IID_IUnknown || Supports(iid)) {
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
        ULONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
};

struct FileStream : ComObject<IInStream_> {
    HANDLE file;
    explicit FileStream(const wchar_t* path) : file(OpenShared(path, 0)) {}
    ~FileStream() override { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
    bool Supports(REFIID iid) override { return iid == IID_InStream_ || iid == IID_SeqInStream; }
    STDMETHODIMP Read(void* data, UINT32 size, UINT32* processed) override
    {
        DWORD got = 0;
        BOOL ok = ReadFile(file, data, size, &got, nullptr);
        if (processed) *processed = got;
        return ok ? S_OK : E_FAIL;
    }
    STDMETHODIMP Seek(INT64 offset, UINT32 origin, UINT64* position) override
    {
        LARGE_INTEGER move, result;
        move.QuadPart = offset;
        if (!SetFilePointerEx(file, move, &result, origin)) return E_FAIL;
        if (position) *position = result.QuadPart;
        return S_OK;
    }
};

struct MemoryStream : ComObject<ISeqOutStream> {
    std::vector<BYTE> data;
    size_t limit = SIZE_MAX;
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

// Shared callback plumbing; derived classes supply the output stream.
struct ExtractCallback : ComObject<IExtractCallback_> {
    bool Supports(REFIID iid) override
    {
        return iid == IID_ExtractCallback_ || iid == IID_Progress_;
    }
    STDMETHODIMP SetTotal(UINT64) override { return S_OK; }
    STDMETHODIMP SetCompleted(const UINT64*) override { return S_OK; }
    STDMETHODIMP PrepareOperation(INT32) override { return S_OK; }
    STDMETHODIMP SetOperationResult(INT32) override { return S_OK; }
};

// ================================================================ ZIP archive

typedef HRESULT(WINAPI* CreateObjectFn)(const GUID*, const GUID*, void**);

struct Entry {
    UINT32 index;
    std::wstring name;
    UINT64 size; // uncompressed
};

// PDF and PSD entries are opened as documents of their own.
static bool IsEmbeddedDocument(const wchar_t* name) { return IsPdf(name) || IsPsd(name); }

// Entries that can be shown or played. They need their library to be present.
static bool IsArchivePage(const wchar_t* name)
{
    return IsSupportedImage(name) || (IsPdf(name) && GetPdfium().ok) ||
           (IsPsd(name) && GetPsd().ok) || (IsMedia(name) && GetFfmpeg().ok);
}

static size_t EntryLimit(const wchar_t*)
{
    return SIZE_MAX;
}

struct Archive {
    IInArchive_* handler = nullptr;
    std::vector<Entry> pages;

    Archive() = default;
    Archive(const Archive&) = delete;
    Archive& operator=(const Archive&) = delete;
    ~Archive()
    {
        if (handler) {
            handler->Close();
            handler->Release();
        }
    }

    bool Open(const wchar_t* path)
    {
        if (!IsZip(path)) return false;
        static const CreateObjectFn create = [] {
            CreateObjectFn fn;
            Bind(LoadLocal(L"7z.dll"), fn, "CreateObject"); // codec\ only
            return fn;
        }();
        if (!create) return false;

        const GUID clsid = { 0x23170f69, 0x40c1, 0x278a,
                             { 0x10, 0, 0, 0x01, 0x10, 0x01, 0, 0 } };
        if (create(&clsid, &IID_InArchive_, reinterpret_cast<void**>(&handler)) != S_OK)
            return false;

        FileStream* stream = new FileStream(path);
        const UINT64 maxCheck = 1 << 23;
        const bool ok = stream->file != INVALID_HANDLE_VALUE &&
                        handler->Open(stream, &maxCheck, nullptr) == S_OK;
        stream->Release();
        if (!ok) return false;

        UINT32 count = 0;
        handler->GetNumberOfItems(&count);
        for (UINT32 i = 0; i < count; ++i) {
            PROPVARIANT name = {}, isDir = {}, size = {};
            handler->GetProperty(i, 3 /* path */, &name);
            handler->GetProperty(i, 6 /* folder */, &isDir);
            handler->GetProperty(i, 7 /* size */, &size);
            const bool folder = isDir.vt == VT_BOOL && isDir.boolVal != VARIANT_FALSE;
            if (!folder && name.vt == VT_BSTR && name.bstrVal &&
                !wcsstr(name.bstrVal, L"__MACOSX") && IsArchivePage(name.bstrVal))
                pages.push_back({ i, name.bstrVal,
                                  size.vt == VT_UI8 ? size.uhVal.QuadPart : 0 });
            PropVariantClear(&name);
            PropVariantClear(&isDir);
            PropVariantClear(&size);
        }
        std::sort(pages.begin(), pages.end(), [](const Entry& a, const Entry& b) {
            return NaturalLess(a.name, b.name);
        });
        return !pages.empty();
    }
};

// Extracts a single entry into memory.
struct EntryExtractor : ExtractCallback {
    UINT32 target;
    MemoryStream* out;
    bool ok = false;

    explicit EntryExtractor(UINT32 index) : target(index), out(new MemoryStream) {}
    ~EntryExtractor() override { out->Release(); }
    STDMETHODIMP GetStream(UINT32 index, ISeqOutStream** stream, INT32 mode) override
    {
        *stream = nullptr;
        if (mode == 0 && index == target) {
            out->AddRef();
            *stream = out;
        }
        return S_OK;
    }
    STDMETHODIMP SetOperationResult(INT32 result) override
    {
        ok = result == 0;
        return S_OK;
    }
};

// 'data' receives whatever was extracted, even when the limit cut it short.
static bool ExtractEntry(Archive& archive, const Entry& entry, size_t limit,
                         std::vector<BYTE>& data)
{
    EntryExtractor* callback = new EntryExtractor(entry.index);
    callback->out->limit = limit;
    try { callback->out->data.reserve((size_t)std::min<UINT64>(entry.size, limit)); }
    catch (...) {}
    UINT32 index = entry.index;
    const bool ok = archive.handler->Extract(&index, 1, 0, callback) == S_OK && callback->ok;
    data = std::move(callback->out->data);
    callback->Release();
    return ok && !data.empty();
}

// ================================================================ Archive entry to file

struct FileWriter : ComObject<ISeqOutStream> {
    HANDLE file;
    const StopFlag& stop;
    FileWriter(HANDLE target, const StopFlag& cancel) : file(target), stop(cancel) {}
    bool Supports(REFIID iid) override { return iid == IID_SeqOutStream; }
    STDMETHODIMP Write(const void* src, UINT32 size, UINT32* processed) override
    {
        if (stop) return E_ABORT;
        DWORD done = 0;
        const BOOL ok = WriteFile(file, src, size, &done, nullptr);
        if (processed) *processed = done;
        return ok && done == size ? S_OK : E_FAIL; // for example, the disk is full
    }
};

struct FileExtractor : ExtractCallback {
    UINT32 target;
    HANDLE file;
    const StopFlag& stop;
    bool writing = false, ok = false;

    FileExtractor(UINT32 index, HANDLE out, const StopFlag& cancel)
        : target(index), file(out), stop(cancel) {}
    STDMETHODIMP SetCompleted(const UINT64*) override { return stop ? E_ABORT : S_OK; }
    STDMETHODIMP GetStream(UINT32 index, ISeqOutStream** stream, INT32 mode) override
    {
        *stream = nullptr;
        if (stop) return E_ABORT;
        if (mode == 0 && index == target) {
            *stream = new FileWriter(file, stop); // 7-Zip releases it
            writing = true;
        }
        return S_OK;
    }
    STDMETHODIMP SetOperationResult(INT32 result) override
    {
        if (writing) ok = result == 0;
        writing = false;
        return S_OK;
    }
};

// Extracts one entry to a temporary file that Windows deletes when it is closed.
static HANDLE ExtractToTemp(const wchar_t* zip, UINT32 index, const StopFlag& stop)
{
    wchar_t folder[MAX_PATH + 1] = {}, name[MAX_PATH] = {};
    const DWORD length = GetTempPathW(MAX_PATH, folder);
    if (!length || length > MAX_PATH || !GetTempFileNameW(folder, L"dov", 0, name))
        return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_DELETE,
                              nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        DeleteFileW(name);
        return file;
    }

    bool ok = false;
    Archive archive; // its own instance: 7-Zip handlers must not be shared by threads
    if (archive.Open(zip)) {
        FileExtractor* callback = new FileExtractor(index, file, stop);
        ok = archive.handler->Extract(&index, 1, 0, callback) == S_OK && callback->ok;
        callback->Release();
    }
    const LARGE_INTEGER begin = {};
    if (ok && !stop && SetFilePointerEx(file, begin, nullptr, FILE_BEGIN)) return file;
    CloseHandle(file);
    return INVALID_HANDLE_VALUE;
}

// ================================================================ Dimension probe

static bool ProbeJxl(const std::vector<BYTE>& data, long long& w, long long& h)
{
    const Codecs& c = GetCodecs();
    if (!c.JxlReady()) return false;
    const JxlPtr dec(c.jxlCreate(nullptr), c.jxlDestroy);
    JxlInfo info = {};
    if (!dec || !FeedJxl(dec.get(), data, 0x40) || c.jxlProcess(dec.get()) != 0x40 ||
        c.jxlGetInfo(dec.get(), &info) != 0)
        return false;
    w = info.xsize;
    h = info.ysize;
    return true;
}

// Reads the image size from encoded data, which may be only the start of a file.
static bool ProbeData(const std::vector<BYTE>& data, SIZE& size)
{
    if (data.size() < 12) return false;
    const BYTE* d = data.data();
    long long w = 0, h = 0; // stay zero, and are rejected, if nothing matches
    if (d[0] == 0xFF && d[1] == 0xD8) {
        int width = 0, height = 0, space = 0;
        if (ReadJpegHeader(data, width, height, space)) {
            w = width;
            h = height;
        }
    } else if (data.size() >= 24 && memcmp(d, "\x89PNG", 4) == 0) {
        w = Be32(d + 16);
        h = Be32(d + 20);
    } else if (memcmp(d, "GIF8", 4) == 0) {
        w = Le16(d + 6);
        h = Le16(d + 8);
    } else if (data.size() >= 26 && memcmp(d, "8BPS", 4) == 0) {
        h = Be32(d + 14);
        w = Be32(d + 18);
    } else if (data.size() >= 30 && memcmp(d, "RIFF", 4) == 0 &&
               memcmp(d + 8, "WEBP", 4) == 0) {
        if (memcmp(d + 12, "VP8X", 4) == 0) {
            w = Le24(d + 24) + 1;
            h = Le24(d + 27) + 1;
        } else if (memcmp(d + 12, "VP8 ", 4) == 0) {
            w = Le16(d + 26) & 0x3FFF;
            h = Le16(d + 28) & 0x3FFF;
        } else if (memcmp(d + 12, "VP8L", 4) == 0 && d[20] == 0x2F) {
            const uint32_t bits = Le32(d + 21);
            w = (bits & 0x3FFF) + 1;
            h = ((bits >> 14) & 0x3FFF) + 1;
        }
    } else if (IsJxlData(d)) {
        ProbeJxl(data, w, h);
    }

    if (w <= 0 || h <= 0) return false;
    size = { (LONG)w, (LONG)h };
    return true;
}

// Size of the first sorted entry in an archive.
static bool ProbeDimensions(Archive& archive, SIZE screen, SIZE& size)
{
    if (!archive.handler || archive.pages.empty()) return false;
    const Entry& first = archive.pages[0];
    if (IsMedia(first.name.c_str())) return false; // would need a full extraction
    const bool pdf = IsPdf(first.name.c_str());
    // A PDF has to be extracted completely, so large ones are not identified.
    if (pdf && first.size > kProbePdfBytes) return false;

    auto data = std::make_shared<std::vector<BYTE>>();
    // Images need the header only.
    ExtractEntry(archive, first, pdf ? kProbePdfBytes : kProbeBytes, *data);
    if (!pdf) return ProbeData(*data, size);

    PdfDocument document;
    if (!document.OpenMemory(data)) return false;
    size = document.PageSize(0, screen, false);
    return size.cx > 0;
}

// Size of a standalone image. Usually only the start of the file is needed.
static bool ProbeFile(const wchar_t* path, SIZE& size)
{
    std::vector<BYTE> data;
    const long long total = ReadStart(path, data, kProbeBytes);
    if (total <= 0) return false;
    if (ProbeData(data, size)) return true;
    // Large metadata blocks can push the dimensions past the first read.
    return total > (long long)data.size() &&
           ReadStart(path, data, SIZE_MAX) > 0 && ProbeData(data, size);
}

// ================================================================ Sessions

// One open file (a ZIP archive, a PDF, a PSD or a standalone image), or one PDF or
// PSD held in memory after extraction from a ZIP. Pages are decoded when asked for,
// on the window thread. A worker thread exists only once a PSD layer is toggled.
struct Session {
    Archive archive; // used for ZIP files only
    std::shared_ptr<PdfDocument> pdf; // used for PDF files only
    std::shared_ptr<PsdDocument> psd; // used for PSD files only
    std::wstring path, single; // full path and file name
    SIZE screen = {};
    size_t pages = 1;

    // PSD recompositing
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    HANDLE thread = nullptr;
    std::vector<char> wanted; // layer visibility asked for (guarded by cs)
    std::shared_ptr<Picture> latest; // newest composite (guarded by cs)
    bool dirty = false; // guarded by cs
    HWND notify = nullptr;
    StopFlag stop{ false };

    Session()
    {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&cv);
    }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session()
    {
        Cancel();
        if (thread) {
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
        }
        DeleteCriticalSection(&cs);
    }

    bool Paged() const { return pdf || !archive.pages.empty(); }

    const std::wstring& Name(size_t page) const
    {
        return archive.pages.empty() ? single : archive.pages[page].name;
    }

    void Cancel() // does not wait
    {
        {
            Lock lock(cs);
            stop = true;
        }
        WakeAllConditionVariable(&cv);
    }

    bool Done() const { return !thread || WaitForSingleObject(thread, 0) == WAIT_OBJECT_0; }

    bool Open(const wchar_t* file, SIZE monitor)
    {
        path = file;
        single = PathFindFileNameW(file);
        screen = monitor;
        if (IsPdf(file)) {
            pdf = std::make_shared<PdfDocument>();
            if (!pdf->Open(file)) return false;
            pages = (size_t)pdf->pages;
        } else if (IsPsd(file)) {
            if (!GetPsd().ok) return false;
            psd = std::make_shared<PsdDocument>();
        } else if (IsZip(file)) {
            if (!archive.Open(file)) return false;
            pages = archive.pages.size();
        } else if (!IsSupportedImage(file)) {
            return false;
        }
        return true;
    }

    // Opens a PDF or PSD held in memory.
    bool OpenEmbedded(const std::wstring& name, Bytes bytes, SIZE monitor)
    {
        path = single = name;
        screen = monitor;
        if (IsPdf(name.c_str())) {
            pdf = std::make_shared<PdfDocument>();
            if (!pdf->OpenMemory(std::move(bytes))) return false;
            pages = (size_t)pdf->pages;
        } else if (IsPsd(name.c_str()) && GetPsd().ok) {
            psd = std::make_shared<PsdDocument>();
            psd->data = std::move(bytes);
        } else {
            return false;
        }
        return true;
    }

    // The encoded bytes of an image or an embedded document; null on failure.
    Bytes Read(size_t page)
    {
        auto data = std::make_shared<std::vector<BYTE>>();
        if (archive.pages.empty()) {
            const long long total = ReadStart(path.c_str(), *data, SIZE_MAX);
            if (total <= 0 || (unsigned long long)total != data->size()) return nullptr;
        } else {
            const Entry& e = archive.pages[page];
            if (!ExtractEntry(archive, e, EntryLimit(e.name.c_str()), *data))
                return nullptr;
        }
        return data;
    }

    // Decodes one page; null on any failure.
    std::shared_ptr<Picture> LoadPage(size_t page)
    {
        try {
            auto pic = std::make_shared<Picture>();
            if (psd) {
                if (!psd->handle && !psd->Load(path.c_str(), screen)) return nullptr;
                if (!psd->Render(psd->Defaults(), pic->full, stop)) return nullptr;
                pic->source = { psd->width, psd->height };
            } else if (pdf) {
                pic->source = pdf->PageSize((int)page, screen, false);
                if (!pdf->Render((int)page,
                                 pdf->PageSize((int)page, screen, true),
                                 pic->full, stop))
                    return nullptr;
            } else {
                const Bytes bytes = Read(page);
                if (!bytes || !Decode(bytes, *pic, screen, stop)) return nullptr;
            }
            return pic;
        } catch (...) {
            return nullptr;
        }
    }

    void SetVisibility(HWND window, const std::vector<char>& visible)
    {
        {
            Lock lock(cs);
            wanted = visible;
            notify = window;
            dirty = true;
        }
        if (!thread) thread = CreateThread(nullptr, 0, Run, this, 0, nullptr);
        WakeAllConditionVariable(&cv);
    }

    std::shared_ptr<Picture> Take()
    {
        Lock lock(cs);
        return std::move(latest);
    }

    static DWORD WINAPI Run(void* p)
    {
        static_cast<Session*>(p)->Composite();
        return 0;
    }

    void Composite()
    {
        for (;;) {
            std::vector<char> visible;
            HWND target;
            {
                Lock lock(cs);
                while (!stop && !dirty) SleepConditionVariableCS(&cv, &cs, INFINITE);
                if (stop) return;
                dirty = false;
                target = notify;
                try { visible = wanted; } catch (...) { continue; }
            }
            std::shared_ptr<Picture> pic;
            try {
                pic = std::make_shared<Picture>();
                if (!psd->Render(visible, pic->full, stop)) pic.reset();
                else pic->source = { psd->width, psd->height };
            } catch (...) {
                pic.reset();
            }
            if (!pic) continue;
            {
                Lock lock(cs);
                latest = std::move(pic);
            }
            PostMessageW(target, kLayersReady, 0, 0);
        }
    }
};

// ================================================================ Media playback

static volatile LONG g_volume = 100; // percent, kept across files
static volatile LONG g_muted = 0;
static volatile LONG g_loop = 0;
static const int kRate = 48000; // output: 48 kHz, 16-bit stereo

static double Now()
{
    LARGE_INTEGER count, frequency;
    QueryPerformanceCounter(&count);
    QueryPerformanceFrequency(&frequency);
    return (double)count.QuadPart / (double)frequency.QuadPart;
}

struct MediaStatus {
    double position, duration;
    bool paused, video, failed;
};

// One audio or video file. A single thread demuxes, decodes and presents it.
// Audio is the master clock; files without audio follow the system timer.
struct Media {
    struct Sound {
        WAVEHDR header = {};
        std::vector<int16_t> data;
    };

    CRITICAL_SECTION cs;
    HANDLE thread = nullptr, wake = nullptr, ready = nullptr;
    StopFlag stop{ false };
    HWND window = nullptr;
    std::wstring path;
    long long entry = -1; // index inside a ZIP, or -1 for a plain file

    // Shared with the window thread, guarded by cs
    std::shared_ptr<Picture> latest;
    bool paused = false, posted = false;
    bool failed = false, ended = false, hasVideo = false;
    double seekTo = -1, position = 0, duration = 0;

    // Media thread only
    HANDLE file = INVALID_HANDLE_VALUE;
    AVIOContext* io = nullptr;
    AVFormatContext* format = nullptr;
    AVCodecContext* vdec = nullptr;
    AVCodecContext* adec = nullptr;
    int vi = -1, ai = -1, rotation = 0;
    bool still = false; // the video stream is cover art
    SwsContext* sws = nullptr;
    SwrContext* swr = nullptr;
    int inRate = 0, inFormat = -1, inChannels = 0;
    AVFrame* work = nullptr;
    AVFrame* pending = nullptr; // next video frame, waiting for its time
    AVFrame* last = nullptr; // frame on screen
    std::shared_ptr<Picture> pool[3]; // frame buffers, reused when no longer shown
    std::deque<AVPacket*> vq, aq;
    size_t queuedBytes = 0;
    HWAVEOUT out = nullptr;
    std::deque<std::unique_ptr<Sound>> sounds;
    long long written = 0; // samples sent since the last reset
    double start = 0, audioBase = 0, wallBase = 0, wallStart = 0;
    double pendingTime = 0, skip = 0;
    bool fileEof = false, vEof = false, aEof = false, audioStarted = false;
    bool havePending = false, showNext = true, running = true;

    Media()
    {
        InitializeCriticalSection(&cs);
        wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    Media(const Media&) = delete;
    Media& operator=(const Media&) = delete;
    ~Media()
    {
        Cancel();
        if (thread) {
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
        }
        Free();
        CloseHandle(wake);
        CloseHandle(ready);
        DeleteCriticalSection(&cs);
    }

    // ---- Window thread

    bool Start(HWND hwnd, const wchar_t* source)
    {
        window = hwnd;
        path = source;
        thread = CreateThread(nullptr, 0, Run, this, 0, nullptr);
        return thread != nullptr;
    }

    void Cancel()
    {
        stop = true;
        SetEvent(wake);
    }

    bool Done() const { return !thread || WaitForSingleObject(thread, 0) == WAIT_OBJECT_0; }

    // Returns true if playback is now paused.
    bool TogglePause()
    {
        bool result;
        {
            Lock lock(cs);
            if (ended) {
                seekTo = 0;
                paused = ended = false;
            } else {
                paused = !paused;
            }
            result = paused;
        }
        SetEvent(wake);
        return result;
    }

    void SeekTo(double seconds)
    {
        {
            Lock lock(cs);
            if (duration > 0) seconds = std::min(seconds, std::max(0.0, duration - 0.1));
            seekTo = position = std::max(0.0, seconds);
            ended = false;
        }
        SetEvent(wake);
    }

    void SeekBy(double seconds)
    {
        double from;
        {
            Lock lock(cs);
            from = seekTo >= 0 ? seekTo : position;
        }
        SeekTo(from + seconds);
    }

    MediaStatus Status()
    {
        Lock lock(cs);
        return { position, duration, paused, hasVideo, failed };
    }

    std::shared_ptr<Picture> Take()
    {
        Lock lock(cs);
        posted = false;
        return latest;
    }

    // ---- File access. Our own I/O, so the file can still be renamed or deleted.

    static int ReadFileData(void* p, uint8_t* buffer, int size)
    {
        DWORD got = 0;
        if (!ReadFile(static_cast<Media*>(p)->file, buffer, (DWORD)size, &got, nullptr))
            return AVERROR(EIO);
        return got ? (int)got : AVERROR_EOF;
    }

    static int64_t SeekFile(void* p, int64_t offset, int origin)
    {
        const HANDLE f = static_cast<Media*>(p)->file;
        LARGE_INTEGER move, result;
        if (origin & AVSEEK_SIZE)
            return GetFileSizeEx(f, &result) ? result.QuadPart : -1;
        move.QuadPart = offset;
        return SetFilePointerEx(f, move, &result, origin & ~AVSEEK_FORCE)
                   ? result.QuadPart : -1;
    }

    static int Interrupt(void* p) { return static_cast<Media*>(p)->stop ? 1 : 0; }

    bool OpenContainer()
    {
        const Ffmpeg& f = GetFfmpeg();
        if (!f.ok) return false;
        file = entry >= 0 ? ExtractToTemp(path.c_str(), (UINT32)entry, stop)
                          : OpenShared(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (file == INVALID_HANDLE_VALUE) return false;
        unsigned char* buffer = static_cast<unsigned char*>(f.av_malloc(65536));
        if (!buffer) return false;
        io = f.avio_alloc_context(buffer, 65536, 0, this, ReadFileData, nullptr, SeekFile);
        if (!io) {
            f.av_freep(&buffer);
            return false;
        }
        format = f.avformat_alloc_context();
        if (!format) return false;
        format->pb = io;
        format->interrupt_callback.callback = Interrupt;
        format->interrupt_callback.opaque = this;
        format->flags |= AVFMT_FLAG_NOBUFFER;
        if (f.avformat_open_input(&format, "", nullptr, nullptr) < 0) return false;
        format->probesize = 32 * 1024;
        format->max_analyze_duration = 0; // FFmpeg's default; probesize is the limit
        if (f.avformat_find_stream_info(format, nullptr) < 0) return false;
        // NOBUFFER discards what the analysis read, so go back to the beginning.
        const int64_t begin =
            format->start_time != AV_NOPTS_VALUE ? format->start_time : 0;
        if (f.av_seek_frame(format, -1, begin, AVSEEK_FLAG_BACKWARD) < 0)
            f.av_seek_frame(format, -1, 0, AVSEEK_FLAG_BYTE);

        vi = f.av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        ai = f.av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, vi, nullptr, 0);
        if (vi >= 0) {
            const AVStream* s = format->streams[vi];
            still = (s->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
            const AVPacketSideData* side = f.av_packet_side_data_get(
                s->codecpar->coded_side_data, s->codecpar->nb_coded_side_data,
                AV_PKT_DATA_DISPLAYMATRIX);
            if (side) {
                const double angle = -f.av_display_rotation_get(
                    reinterpret_cast<const int32_t*>(side->data));
                if (angle == angle) // not NaN
                    rotation = (((int)lround(angle / 90) % 4 + 4) % 4) * 90;
            }
        }
        return vi >= 0 || ai >= 0;
    }

    AVCodecContext* OpenDecoder(int index)
    {
        const Ffmpeg& f = GetFfmpeg();
        if (index < 0) return nullptr;
        const AVStream* s = format->streams[index];
        const AVCodec* codec = f.avcodec_find_decoder(s->codecpar->codec_id);
        AVCodecContext* context = codec ? f.avcodec_alloc_context3(codec) : nullptr;
        if (!context) return nullptr;
        if (f.avcodec_parameters_to_context(context, s->codecpar) >= 0) {
            context->pkt_timebase = s->time_base;
            context->thread_count = 0; // automatic
            if (f.avcodec_open2(context, codec, nullptr) >= 0) return context;
        }
        f.avcodec_free_context(&context);
        return nullptr;
    }

    bool Prepare()
    {
        const Ffmpeg& f = GetFfmpeg();
        if (!OpenContainer()) return false;
        vdec = OpenDecoder(vi);
        adec = OpenDecoder(ai);
        if (adec) {
            WAVEFORMATEX wave = {};
            wave.wFormatTag = WAVE_FORMAT_PCM;
            wave.nChannels = 2;
            wave.nSamplesPerSec = kRate;
            wave.wBitsPerSample = 16;
            wave.nBlockAlign = 4;
            wave.nAvgBytesPerSec = kRate * 4;
            if (waveOutOpen(&out, WAVE_MAPPER, &wave, (DWORD_PTR)wake, 0,
                            CALLBACK_EVENT) != MMSYSERR_NOERROR) {
                out = nullptr;
                f.avcodec_free_context(&adec); // no device: play silently
            }
        }
        if (!vdec && !adec) return false;
        work = f.av_frame_alloc();
        pending = f.av_frame_alloc();
        last = f.av_frame_alloc();
        if (!work || !pending || !last) return false;
        if (format->start_time != AV_NOPTS_VALUE)
            start = (double)format->start_time / AV_TIME_BASE;
        {
            Lock lock(cs);
            if (format->duration != AV_NOPTS_VALUE)
                duration = (double)format->duration / AV_TIME_BASE;
            hasVideo = vdec != nullptr;
        }

        bool haveArt = false;
        if (vdec && still) { // cover art: decode its single picture now
            f.avcodec_send_packet(vdec, &format->streams[vi]->attached_pic);
            f.avcodec_send_packet(vdec, nullptr);
            if (f.avcodec_receive_frame(vdec, last) == 0) {
                haveArt = true;
                Present();
            }
            vEof = true;
        }
        if (!vdec || (still && !haveArt)) Placeholder();
        wallStart = Now();
        return true;
    }

    // ---- Video

    void Publish(std::shared_ptr<Picture> picture)
    {
        {
            Lock lock(cs);
            if (picture) latest = std::move(picture);
            if (!posted) posted = PostMessageW(window, kMediaFrame, 0, 0) != FALSE;
        }
        SetEvent(ready);
    }

    void Placeholder() // for audio without cover art
    {
        auto picture = std::make_shared<Picture>();
        if (!picture->full.Allocate(kAudioSize.cx, kAudioSize.cy)) return;
        std::fill(picture->full.pixels.begin(), picture->full.pixels.end(), (BYTE)40);
        picture->source = kAudioSize;
        {
            Lock lock(cs);
            hasVideo = false;
        }
        Publish(std::move(picture));
    }

    // A frame buffer that neither the window nor 'latest' is holding.
    std::shared_ptr<Picture> Recycle()
    {
        for (auto& p : pool) {
            if (!p) p = std::make_shared<Picture>();
            if (p.use_count() == 1) {
                std::atomic_thread_fence(std::memory_order_acquire);
                p->revision = NextRevision();
                return p;
            }
        }
        return std::make_shared<Picture>();
    }

    // Converts the frame in 'last' to BGRA at its own size. The GPU scales and rotates.
    void Present()
    {
        const Ffmpeg& f = GetFfmpeg();
        const int fw = last->width, fh = last->height;
        if (fw <= 0 || fh <= 0) return;
        SIZE source = { fw, fh };
        const AVRational sar =
            f.av_guess_sample_aspect_ratio(format, format->streams[vi], last);
        if (sar.num > 0 && sar.den > 0)
            source.cx = std::max(1L, (LONG)((long long)fw * sar.num / sar.den));
        if (rotation == 90 || rotation == 270) std::swap(source.cx, source.cy);

        std::shared_ptr<Picture> picture = Recycle();
        Image& img = picture->full;
        if (!img.Allocate(fw, fh)) return;
        sws = f.sws_getCachedContext(sws, fw, fh, (AVPixelFormat)last->format,
                                     fw, fh, AV_PIX_FMT_BGRA,
                                     SWS_POINT, nullptr, nullptr, nullptr);
        if (!sws) return;
        int space = SWS_CS_DEFAULT;
        if (last->colorspace == AVCOL_SPC_BT2020_NCL) space = SWS_CS_BT2020;
        else if (last->colorspace == AVCOL_SPC_BT709 ||
                 (last->colorspace == AVCOL_SPC_UNSPECIFIED && fh >= 720))
            space = SWS_CS_ITU709;
        f.sws_setColorspaceDetails(sws, f.sws_getCoefficients(space),
                                   last->color_range == AVCOL_RANGE_JPEG,
                                   f.sws_getCoefficients(SWS_CS_DEFAULT), 1,
                                   0, 1 << 16, 1 << 16);
        uint8_t* data[4] = { img.pixels.data(), nullptr, nullptr, nullptr };
        int stride[4] = { fw * 4, 0, 0, 0 };
        f.sws_scale(sws, last->data, last->linesize, 0, fh, data, stride);
        picture->source = source;
        picture->rotation = rotation;
        picture->video = true;
        Publish(std::move(picture));
    }

    double FrameTime(const AVFrame* frame, int index, double fallback) const
    {
        if (frame->best_effort_timestamp == AV_NOPTS_VALUE) return fallback;
        return frame->best_effort_timestamp * av_q2d(format->streams[index]->time_base) -
               start;
    }

    // ---- Decoding

    // 1 = frame, 0 = needs more data, -1 = finished
    int Receive(AVCodecContext* dec, std::deque<AVPacket*>& queue)
    {
        const Ffmpeg& f = GetFfmpeg();
        for (;;) {
            if (stop) return 0;
            const int result = f.avcodec_receive_frame(dec, work);
            if (result == 0) return 1;
            if (result == AVERROR_EOF) return -1;
            if (queue.empty()) {
                if (!fileEof) return 0;
                f.avcodec_send_packet(dec, nullptr);
                return f.avcodec_receive_frame(dec, work) == 0 ? 1 : -1;
            }
            AVPacket* packet = queue.front();
            queue.pop_front();
            queuedBytes -= packet->size;
            f.avcodec_send_packet(dec, packet); // damaged packets are skipped
            f.av_packet_free(&packet);
        }
    }

    bool ReadPacket()
    {
        const Ffmpeg& f = GetFfmpeg();
        AVPacket* packet = f.av_packet_alloc();
        if (!packet) return false;
        if (f.av_read_frame(format, packet) < 0) {
            fileEof = true;
        } else if (vdec && !still && packet->stream_index == vi) {
            queuedBytes += packet->size;
            vq.push_back(packet);
            return true;
        } else if (adec && packet->stream_index == ai) {
            queuedBytes += packet->size;
            aq.push_back(packet);
            return true;
        }
        f.av_packet_free(&packet);
        return true;
    }

    // ---- Audio

    void Reclaim()
    {
        while (!sounds.empty() && (sounds.front()->header.dwFlags & WHDR_DONE)) {
            waveOutUnprepareHeader(out, &sounds.front()->header, sizeof(WAVEHDR));
            sounds.pop_front();
        }
    }

    long long Played() const
    {
        MMTIME time = {};
        time.wType = TIME_SAMPLES;
        if (!out || waveOutGetPosition(out, &time, sizeof(time)) != MMSYSERR_NOERROR)
            return 0;
        return time.wType == TIME_SAMPLES ? time.u.sample : time.u.cb / 4;
    }

    void PlayAudio() // resamples the frame in 'work' and queues it
    {
        const Ffmpeg& f = GetFfmpeg();
        const double time = FrameTime(work, ai, skip);
        if (work->sample_rate <= 0 ||
            time + (double)work->nb_samples / work->sample_rate < skip)
            return;

        const int channels = work->ch_layout.nb_channels;
        if (!swr || inRate != work->sample_rate || inFormat != work->format ||
            inChannels != channels) {
            f.swr_free(&swr);
            AVChannelLayout stereo = {}, input = {};
            f.av_channel_layout_default(&stereo, 2);
            f.av_channel_layout_default(&input, channels);
            const AVChannelLayout* source =
                work->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC ? &input
                                                                 : &work->ch_layout;
            const bool ok = f.swr_alloc_set_opts2(
                &swr, &stereo, AV_SAMPLE_FMT_S16, kRate, source,
                (AVSampleFormat)work->format, work->sample_rate, 0, nullptr) >= 0 &&
                f.swr_init(swr) >= 0;
            f.av_channel_layout_uninit(&stereo);
            f.av_channel_layout_uninit(&input);
            if (!ok) {
                f.swr_free(&swr);
                return;
            }
            inRate = work->sample_rate;
            inFormat = work->format;
            inChannels = channels;
        }

        const int most = f.swr_get_out_samples(swr, work->nb_samples);
        if (most <= 0) return;
        auto sound = std::make_unique<Sound>();
        sound->data.resize((size_t)most * 2);
        uint8_t* target = reinterpret_cast<uint8_t*>(sound->data.data());
        const int got = f.swr_convert(swr, &target, most, work->extended_data,
                                      work->nb_samples);
        if (got <= 0) return;
        const int gain = g_muted ? 0 : (int)g_volume;
        for (int i = 0; i < got * 2; ++i)
            sound->data[i] = (int16_t)(sound->data[i] * gain / 100);

        sound->header.lpData = reinterpret_cast<LPSTR>(sound->data.data());
        sound->header.dwBufferLength = (DWORD)got * 4;
        if (waveOutPrepareHeader(out, &sound->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
            return;
        if (waveOutWrite(out, &sound->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            waveOutUnprepareHeader(out, &sound->header, sizeof(WAVEHDR));
            return;
        }
        if (!audioStarted) {
            audioStarted = true;
            audioBase = time;
        }
        written += got;
        sounds.push_back(std::move(sound));
    }

    // ---- Clock and control

    double Clock()
    {
        const bool audio = adec && !(aEof && sounds.empty());
        if (audio) {
            if (audioStarted) wallBase = audioBase + (double)Played() / kRate;
            wallStart = Now();
            return wallBase;
        }
        return running ? wallBase + (Now() - wallStart) : wallBase;
    }

    void SetRunning(bool run)
    {
        if (run == running) return;
        wallBase = Clock();
        wallStart = Now();
        running = run;
        if (out) {
            if (run) waveOutRestart(out);
            else waveOutPause(out);
        }
    }

    void ClearAudio()
    {
        if (!out) return;
        waveOutReset(out);
        for (auto& s : sounds) waveOutUnprepareHeader(out, &s->header, sizeof(WAVEHDR));
        sounds.clear();
        written = 0;
    }

    void ClearQueues()
    {
        for (auto* queue : { &vq, &aq }) {
            for (AVPacket* packet : *queue) GetFfmpeg().av_packet_free(&packet);
            queue->clear();
        }
        queuedBytes = 0;
    }

    void Seek(double target)
    {
        const Ffmpeg& f = GetFfmpeg();
        if (f.av_seek_frame(format, -1, (int64_t)((target + start) * AV_TIME_BASE),
                            AVSEEK_FLAG_BACKWARD) < 0)
            return;
        ClearQueues();
        ClearAudio();
        if (out && !running) waveOutPause(out);
        if (vdec && !still) f.avcodec_flush_buffers(vdec);
        if (adec) f.avcodec_flush_buffers(adec);
        f.swr_free(&swr);
        f.av_frame_unref(pending);
        havePending = fileEof = aEof = audioStarted = false;
        vEof = still;
        showNext = true;
        skip = wallBase = target;
        wallStart = Now();
    }

    void Play()
    {
        const Ffmpeg& f = GetFfmpeg();
        const bool video = vdec && !still;
        double reported = -1;
        bool reportedPause = false;
        int dropped = 0;

        while (!stop) {
            double target;
            bool pause;
            {
                Lock lock(cs);
                target = seekTo;
                seekTo = -1;
                pause = paused;
            }
            SetRunning(!pause);
            if (target >= 0) Seek(target);
            Reclaim();
            bool busy = false;

            const bool hungry = adec && !aEof && written - Played() < kRate / 4;
            const bool needVideo = video && !vEof && !havePending && vq.empty();
            if (!fileEof && queuedBytes < kMaxPacketBytes &&
                (needVideo || (hungry && aq.empty())))
                busy = ReadPacket();

            if (hungry) {
                const int result = Receive(adec, aq);
                if (result == 1) {
                    PlayAudio();
                    f.av_frame_unref(work);
                    busy = true;
                } else if (result < 0) {
                    aEof = true;
                }
            }

            if (video && !vEof && !havePending) {
                const int result = Receive(vdec, vq);
                if (result == 1) {
                    pendingTime = FrameTime(work, vi, Clock());
                    if (pendingTime >= skip - 0.01) {
                        f.av_frame_move_ref(pending, work);
                        havePending = true;
                    } else {
                        f.av_frame_unref(work);
                    }
                    busy = true;
                } else if (result < 0) {
                    vEof = true;
                }
            }

            double clock = Clock();
            if (havePending && (showNext || (!pause && pendingTime <= clock + 0.005))) {
                f.av_frame_unref(last);
                f.av_frame_move_ref(last, pending);
                havePending = false;
                // Skip conversion of late frames, but never of all of them.
                if (showNext || pendingTime > clock - 0.1 || ++dropped > 4) {
                    Present();
                    dropped = 0;
                }
                showNext = false;
                busy = true;
            }

            const bool finished = (!video || (vEof && !havePending)) &&
                                  (!adec || (aEof && sounds.empty()));
            bool report;
            {
                Lock lock(cs);
                if (finished && !ended && seekTo < 0) {
                    if (g_loop && !paused) seekTo = 0; // start over
                    else ended = paused = true;
                }
                if (seekTo < 0)
                    position = ended && duration > 0 ? duration
                                                     : std::max(0.0, clock);
                report = fabs(position - reported) >= 0.25 || paused != reportedPause;
                if (report) {
                    reported = position;
                    reportedPause = paused;
                }
            }
            if (report) Publish(nullptr);

            if (!busy) {
                DWORD wait = 10;
                if (havePending && !pause)
                    wait = (DWORD)std::clamp((pendingTime - clock) * 1000, 1.0, 10.0);
                else if (pause)
                    wait = 100;
                WaitForSingleObject(wake, wait);
            }
        }
    }

    void Free()
    {
        const Ffmpeg& f = GetFfmpeg();
        if (out) {
            ClearAudio();
            waveOutClose(out);
            out = nullptr;
        }
        if (f.ok) {
            ClearQueues();
            f.av_frame_free(&work);
            f.av_frame_free(&pending);
            f.av_frame_free(&last);
            f.swr_free(&swr);
            f.sws_freeContext(sws);
            sws = nullptr;
            f.avcodec_free_context(&vdec);
            f.avcodec_free_context(&adec);
            f.avformat_close_input(&format);
            if (io) {
                f.av_freep(&io->buffer);
                f.avio_context_free(&io);
            }
        }
        for (auto& p : pool) p.reset();
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file); // deletes a temporary file
        file = INVALID_HANDLE_VALUE;
    }

    static DWORD WINAPI Run(void* p)
    {
        Media* m = static_cast<Media*>(p);
        timeBeginPeriod(1);
        bool ok = false;
        try {
            ok = m->Prepare();
            if (ok) m->Play();
        } catch (...) {
            ok = false;
        }
        if (!ok) {
            {
                Lock lock(m->cs);
                m->failed = true;
                m->posted = false;
            }
            m->Publish(nullptr); // tells the window, also after a slow extraction
        }
        SetEvent(m->ready);
        m->Free(); // release the file and the audio device at once
        timeEndPeriod(1);
        return 0;
    }
};

// ================================================================ Viewer

// One line of the layers panel.
struct PanelRow {
    int layer; // -1 for the header
    int depth;
    bool group, open;
    bool shown; // the layer's own setting
    bool locked; // inside a hidden group, so it cannot be toggled
};

// The media bar buttons, left to right.
enum MediaAction { kPause, kLoop, kMute, kActions };

struct Viewer {
    std::shared_ptr<Session> session; // the current file
    std::shared_ptr<Session> inner; // the PDF or PSD open inside the current ZIP
    std::vector<std::shared_ptr<Session>> retired; // cancelled, threads finishing
    std::shared_ptr<Media> media; // the current audio or video
    std::vector<std::shared_ptr<Media>> retiredMedia;
    std::shared_ptr<Picture> shown;
    SIZE size = {}, told = {}; // current image size; last size sent to Opus
    size_t page = 0; // page of the file, or entry of the ZIP
    size_t sub = 0; // page of the PDF inside a ZIP
    bool pending = false; // a step is posted but not yet handled
    bool presented = false; // the file (or its error message) has reached the screen
    std::wstring message;
    int wheel = 0;
    bool counter = false; // the page index or media bar is up
    bool layers = false; // the layers panel is up (mouse only)
    POINT last = {};
    HHOOK keys = nullptr; // keyboard interception
    HHOOK closing = nullptr; // sees the frame being closed or hidden

    // Rendering
    D2dPtr factory; // used by this window's thread only
    bool rendering = false; // guards against re-entry from window messages
    D2dSurface main; // the viewer window, also used for zoom
    HDC uiDc = nullptr; // offscreen UI bitmap, present only while UI is visible
    HBITMAP uiDib = nullptr;
    HGDIOBJ uiOld = nullptr;
    BYTE* uiBits = nullptr;
    SIZE uiSize = {};
    std::vector<RECT> boxes; // areas of the UI bitmap in use
    bool uiDirty = true;
    std::wstring barKey; // media bar contents last drawn

    // The Opus frame while it covers the screen, and how to restore it
    HWND root = nullptr;
    LONG_PTR style = 0, exStyle = 0;
    WINDOWPLACEMENT placement = {};
    bool fitting = false;

    uint32_t played = 0; // completed animation loops
    ULONGLONG due = 0; // when the current frame should end

    RECT view = {}; // the fitted image, client coordinates
    std::wstring toast; // short centered text
    bool zooming = false; // true while the button is held
    bool zoomSettled = false; // at rest: draw the zoomed image in high quality
    bool unclipped = false; // the window region was lifted for zoom
    int panX = 0, panY = 0; // zoomed image offset in the window (never > 0)

    // Media bar
    RECT bar = {}, track = {}; // empty while hidden
    RECT buttons[kActions] = {};
    bool seeking = false; // dragging on the bar

    // Layers panel
    std::vector<char> visible, collapsed; // per PSD layer
    std::vector<PanelRow> rows; // as last painted
    bool panelOpen = true;
    RECT panel = {}; // empty while the panel is hidden
    int scroll = 0, rowHeight = 0, iconWidth = 0;
    int leading = 0; // blank space the font leaves above its text

    bool pressing = false, dragged = false; // left button went down on the panel
    POINT press = {};
    int pressScroll = 0;
};

// The session that produces the picture on screen.
static Session* Doc(const Viewer* v) { return v->inner ? v->inner.get() : v->session.get(); }

static Viewer* ViewerData(HWND hwnd)
{
    return hwnd ? reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)) : nullptr;
}

// Repaint of the media only; the UI texture is kept.
static void Repaint(HWND hwnd) { InvalidateRect(hwnd, nullptr, FALSE); }
static void RepaintNow(HWND hwnd)
{
    Repaint(hwnd);
    UpdateWindow(hwnd);
}

// Repaint after the UI state or layout has changed.
static void Redraw(HWND hwnd)
{
    if (Viewer* v = ViewerData(hwnd)) v->uiDirty = true;
    Repaint(hwnd);
}
static void RedrawNow(HWND hwnd)
{
    Redraw(hwnd);
    UpdateWindow(hwnd);
}

static POINT ClientCursor(HWND hwnd)
{
    POINT p = {};
    GetCursorPos(&p);
    ScreenToClient(hwnd, &p);
    return p;
}

// The whole monitor, including the area under the taskbar.
static RECT MonitorRect(HWND hwnd)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcMonitor;
}

static SIZE ScreenSize(HWND hwnd)
{
    const RECT m = MonitorRect(hwnd);
    return { Width(m), Height(m) };
}

// The standalone Opus viewer window holding this one, or null (e.g. the viewer pane).
static HWND ViewerFrame(HWND hwnd)
{
    const HWND root = GetAncestor(hwnd, GA_ROOT);
    wchar_t cls[64] = {};
    GetClassNameW(root, cls, 64);
    return SameName(cls, L"dopus.viewpicframe") ? root : nullptr;
}

// ---- Closing without a transition

static void DwmSet(HWND window, DWORD attribute, BOOL value)
{
    typedef HRESULT(WINAPI* SetFn)(HWND, DWORD, LPCVOID, DWORD);
    static const SetFn set = [] {
        SetFn fn;
        Bind(LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
             fn, "DwmSetWindowAttribute");
        return fn;
    }();
    if (set) set(window, attribute, &value, sizeof(value));
}

// Runs once the close has been processed. A frame that survived becomes visible again.
static void CALLBACK RevealFrame(HWND frame, UINT, UINT_PTR id, DWORD)
{
    KillTimer(frame, id);
    DwmSet(frame, kDwmCloak, FALSE);
    if (!FindWindowExW(frame, nullptr, kClass, nullptr)) // the plugin has left
        DwmSet(frame, kDwmNoTransitions, FALSE);
}

// Makes the frame invisible at once, so nothing that happens next is seen.
static void CloakFrame(HWND frame)
{
    DwmSet(frame, kDwmCloak, TRUE);
    SetTimer(frame, kRevealTimer, kRevealMs, RevealFrame);
}

static LRESULT CALLBACK CloseHook(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        const CWPSTRUCT* m = reinterpret_cast<const CWPSTRUCT*>(lp);
        const bool hiding = m->message == WM_WINDOWPOSCHANGING &&
            (reinterpret_cast<const WINDOWPOS*>(m->lParam)->flags & SWP_HIDEWINDOW);
        if ((hiding || m->message == WM_CLOSE || m->message == WM_DESTROY) &&
            ViewerFrame(m->hwnd) == m->hwnd)
            CloakFrame(m->hwnd);
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// The size reported to Opus.
static SIZE ReportSize(HWND hwnd, SIZE image)
{
    if (!image.cx) return image;
    const SIZE screen = ScreenSize(hwnd);
    if (ViewerFrame(hwnd)) return screen;
    return FitSize(image, screen);
}

// Places a window so that its client area is exactly 'target' (parent coordinates,
// or screen coordinates for the frame). Any border falls outside and is clipped.
static void Cover(HWND window, HWND order, RECT target, UINT flags)
{
    AdjustWindowRectEx(&target, (DWORD)GetWindowLongPtrW(window, GWL_STYLE), FALSE,
                       (DWORD)GetWindowLongPtrW(window, GWL_EXSTYLE));
    SetWindowPos(window, order, target.left, target.top, Width(target), Height(target),
                 flags | SWP_NOACTIVATE);
}

// Makes the standalone viewer borderless and topmost over the whole monitor, then
// stretches this window (and any containers) over the frame, toolbar included.
static void FillScreen(HWND hwnd, Viewer* v)
{
    const HWND root = ViewerFrame(hwnd);
    if (!root || IsIconic(root) || v->fitting) return;
    v->fitting = true;

    DwmSet(root, kDwmNoTransitions, TRUE);
    const LONG_PTR style = GetWindowLongPtrW(root, GWL_STYLE);
    if (!v->root) {
        v->root = root;
        v->style = style;
        v->exStyle = GetWindowLongPtrW(root, GWL_EXSTYLE);
        v->placement.length = sizeof(v->placement);
        GetWindowPlacement(root, &v->placement);
    }
    const LONG_PTR bare = style & ~(LONG_PTR)(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE);
    if (bare != style) SetWindowLongPtrW(root, GWL_STYLE, bare);
    Cover(root, HWND_TOPMOST, MonitorRect(root), bare != style ? SWP_FRAMECHANGED : 0);

    std::vector<HWND> chain;
    for (HWND w = hwnd; w && w != root; w = GetAncestor(w, GA_PARENT)) chain.push_back(w);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        RECT client = {};
        GetClientRect(GetAncestor(*it, GA_PARENT), &client);
        Cover(*it, HWND_TOP, client, 0);
    }
    v->fitting = false;
}

// Gives the Opus frame back its shape, border, position and Z order, unseen.
static void RestoreFrame(Viewer* v)
{
    if (!v->root || !IsWindow(v->root)) return;
    CloakFrame(v->root); // before anything changes
    SetWindowRgn(v->root, nullptr, FALSE);
    const LONG_PTR mask = WS_CAPTION | WS_THICKFRAME;
    const LONG_PTR style = GetWindowLongPtrW(v->root, GWL_STYLE);
    SetWindowLongPtrW(v->root, GWL_STYLE, (style & ~mask) | (v->style & mask));
    if (!IsWindowVisible(v->root)) v->placement.showCmd = SW_HIDE; // closing
    SetWindowPlacement(v->root, &v->placement);
    SetWindowPos(v->root, (v->exStyle & WS_EX_TOPMOST) ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    v->root = nullptr;
}

// ================================================================ Layout

// The visible part of the window, which also holds the overlays: the media itself,
// or a small strip for a message without media.
static RECT OverlayArea(HWND hwnd, const Viewer* v)
{
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    if (!IsRectEmpty(&v->view)) return v->view;
    if (v->message.empty()) return rc;
    const LONG w = std::min(800, Width(rc));
    const LONG h = std::min(GetSystemMetrics(SM_CYCAPTION), Height(rc));
    const LONG x = (Width(rc) - w) / 2;
    return { x, rc.bottom - h, x + w, rc.bottom };
}

// Cuts the window down to the visible area, so there are no margins around the media.
// Applies to the frame of the standalone viewer, or to this window in the pane.
static void ClipFrame(HWND hwnd, const Viewer* v)
{
    const bool docked = !ViewerFrame(hwnd);
    const HWND target = docked ? hwnd : v->root;
    if (!target) return;

    RECT area = {};
    if (v->zooming) GetClientRect(hwnd, &area); // zoom uses the whole window
    else if (!IsRectEmpty(&v->view) || !v->message.empty()) area = OverlayArea(hwnd, v);
    if (!docked) {
        if (IsRectEmpty(&area)) return;
        MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&area), 2);
        RECT window = {};
        GetWindowRect(target, &window);
        OffsetRect(&area, -window.left, -window.top);
    } else if (IsRectEmpty(&area)) {
        SetRectEmpty(&area);
    }

    RECT current = {};
    if (GetWindowRgnBox(target, &current) != ERROR && EqualRect(&current, &area))
        return; // unchanged; avoids flicker during video playback
    HRGN region = CreateRectRgnIndirect(&area);
    if (region && !SetWindowRgn(target, region, TRUE))
        DeleteObject(region); // on success Windows owns it
}

// Recalculates the fitted image box.
static void LockView(HWND hwnd, Viewer* v)
{
    SetRectEmpty(&v->view);
    v->uiDirty = true;
    RECT area = {};
    GetClientRect(hwnd, &area);
    if (v->shown && !IsRectEmpty(&area)) {
        const SIZE box = { Width(area), Height(area) };
        const SIZE s = FitSize(v->shown->source, box);
        const LONG x = (box.cx - s.cx) / 2;
        const LONG y = (box.cy - s.cy) / 2;
        v->view = { x, y, x + s.cx, y + s.cy };
    }
    ClipFrame(hwnd, v);
}

// ================================================================ UI overlays
// GDI only rasterizes text into an offscreen bitmap; Direct2D draws it on screen.

// The system message font, shared by all overlays.
struct UiText {
    HDC dc;
    int saved;
    HFONT font = nullptr;
    TEXTMETRICW tm = {};

    explicit UiText(HDC target) : dc(target), saved(SaveDC(target))
    {
        NONCLIENTMETRICSW metrics = {};
        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
            metrics.lfMessageFont.lfQuality = ANTIALIASED_QUALITY; // no color fringes
            font = CreateFontIndirectW(&metrics.lfMessageFont);
        }
        SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
        GetTextMetricsW(dc, &tm);
    }
    ~UiText()
    {
        RestoreDC(dc, saved);
        if (font) DeleteObject(font);
    }
    UiText(const UiText&) = delete;
    UiText& operator=(const UiText&) = delete;

    // Registers the box (it becomes a shaded backdrop) and clips drawing to it.
    void Backdrop(Viewer* v, const RECT& box) const
    {
        v->boxes.push_back(box);
        IntersectClipRect(dc, box.left, box.top, box.right, box.bottom);
        SetBkMode(dc, TRANSPARENT);
    }
};

// Shows error messages for any file, and the page number for ZIP and PDF files.
// The background wraps the text. Sits above the media bar when that is up.
static void DrawCounter(HDC dc, const RECT& area, Viewer* v)
{
    RECT rc = area;
    if (!IsRectEmpty(&v->bar)) rc.bottom = v->bar.top;
    std::wstring text = v->message;
    auto position = [](size_t page, const Session& s) {
        return std::to_wstring(page + 1) + L" / " + std::to_wstring(s.pages);
    };
    if (text.empty() && v->counter && v->session && v->session->Paged()) {
        text = position(v->page, *v->session);
        if (v->inner && v->inner->pdf) // the page within a PDF inside a ZIP
            text += L" (" + position(v->sub, *v->inner) + L")";
    }
    if (text.empty()) return;

    const UiText ui(dc);
    SIZE extent = {};
    GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &extent);

    // The line, without the font's blank top margin.
    const int top = ui.tm.tmAscent - std::max(0L, ui.tm.tmInternalLeading);
    const int bottom = -ui.tm.tmDescent;

    // Centered, flush with the bottom edge, and never larger than the area.
    const int w = std::min((int)extent.cx, Width(rc));
    const int h = std::min(top - bottom, Height(rc));
    const LONG left = rc.left + (Width(rc) - w) / 2;
    const RECT box = { left, rc.bottom - h, left + w, rc.bottom };

    ui.Backdrop(v, box);
    SetTextColor(dc, RGB(255, 255, 255));
    const int baseline = box.bottom + bottom;
    if (extent.cx <= w) {
        SetTextAlign(dc, TA_LEFT | TA_BASELINE);
        TextOutW(dc, box.left, baseline, text.c_str(), (int)text.size());
    } else { // too long for the window: shorten with an ellipsis
        RECT line = { box.left, baseline - ui.tm.tmAscent,
                      box.right, baseline + ui.tm.tmDescent };
        DrawTextW(dc, text.c_str(), -1, &line, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
}

// Playback, loop, volume or mute state in the center, wrapped tightly.
static void DrawToast(HDC dc, const RECT& area, Viewer* v)
{
    if (v->toast.empty()) return;
    const UiText ui(dc);
    const int length = (int)v->toast.size();
    SIZE extent = {};
    GetTextExtentPoint32W(dc, v->toast.c_str(), length, &extent);
    const LONG x = area.left + (Width(area) - extent.cx) / 2;
    const LONG y = area.top + (Height(area) - ui.tm.tmHeight) / 2;
    const RECT box = { x, y, x + extent.cx, y + ui.tm.tmHeight };
    ui.Backdrop(v, box);
    SetTextColor(dc, RGB(255, 255, 255));
    SetTextAlign(dc, TA_LEFT | TA_BASELINE);
    TextOutW(dc, x, y + ui.tm.tmAscent, v->toast.c_str(), length);
}

static std::wstring TimeText(double seconds)
{
    const int total = (int)std::max(0.0, seconds);
    wchar_t text[32];
    if (total >= 3600)
        wsprintfW(text, L"%d:%02d:%02d", total / 3600, total / 60 % 60, total % 60);
    else
        wsprintfW(text, L"%02d:%02d", total / 60, total % 60);
    return text;
}

// Buttons bottom-left, time and volume bottom-right, seek track between them, all
// on one shared background. Flush with the edges and exactly as tall as the text.
static void DrawBar(HDC dc, const RECT& area, Viewer* v)
{
    SetRectEmpty(&v->bar);
    SetRectEmpty(&v->track);
    for (RECT& button : v->buttons) button = {};
    if (!v->media || !v->shown || !v->counter) return;
    const MediaStatus status = v->media->Status();
    const std::wstring text =
        TimeText(status.position) + L" / " + TimeText(status.duration);
    const std::wstring volume = std::to_wstring((int)g_volume) + L"%";
    const wchar_t* labels[kActions] =
        { status.paused ? L"RESUME" : L"PAUSE", L"LOOP", L"MUTE" };
    const bool dimmed[kActions] = { false, !g_loop, !g_muted };

    const UiText ui(dc);
    const int h = std::min((int)ui.tm.tmHeight, Height(area));
    v->bar = { area.left, area.bottom - h, area.right, area.bottom };
    if (IsRectEmpty(&v->bar)) {
        SetRectEmpty(&v->bar);
        return;
    }
    ui.Backdrop(v, v->bar);
    const int baseline = v->bar.bottom - ui.tm.tmDescent;
    SetTextAlign(dc, TA_LEFT | TA_BASELINE);
    auto put = [&](LONG x, const wchar_t* s, bool dim) {
        SetTextColor(dc, dim ? RGB(128, 128, 128) : RGB(255, 255, 255));
        TextOutW(dc, x, baseline, s, lstrlenW(s));
    };

    LONG x = v->bar.left;
    for (int i = 0; i < kActions; ++i) {
        SIZE label = {};
        GetTextExtentPoint32W(dc, labels[i], lstrlenW(labels[i]), &label);
        v->buttons[i] = { x, v->bar.top, x + label.cx, v->bar.bottom };
        put(x, labels[i], dimmed[i]);
        x = v->buttons[i].right + kButtonGap;
    }

    // Volume percentage, flush with the right edge.
    SIZE extent = {};
    GetTextExtentPoint32W(dc, volume.c_str(), (int)volume.size(), &extent);
    const LONG volumeLeft = v->bar.right - extent.cx;
    put(volumeLeft, volume.c_str(), false);

    // Timestamp, one button gap to the left of the percentage.
    GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &extent);
    const LONG timeLeft = volumeLeft - kButtonGap - extent.cx;
    put(timeLeft, text.c_str(), false);

    v->track = { x, v->bar.top, timeLeft, v->bar.bottom };
    if (Width(v->track) <= 0) {
        SetRectEmpty(&v->track);
        return;
    }
    const int middle = v->bar.top + h / 2;
    const int half = std::max(1L, ui.tm.tmHeight / 8);
    RECT line = { v->track.left, middle - half, v->track.right, middle + half };
    FillRect(dc, &line, (HBRUSH)GetStockObject(GRAY_BRUSH));
    if (status.duration > 0) {
        line.right = line.left + (LONG)(Width(v->track) *
                     std::clamp(status.position / status.duration, 0.0, 1.0));
        FillRect(dc, &line, (HBRUSH)GetStockObject(WHITE_BRUSH));
    }
}

static void SeekToCursor(HWND hwnd, Viewer* v, int x)
{
    if (!v->media || IsRectEmpty(&v->track)) return;
    const double at = std::clamp((double)(x - v->track.left) / Width(v->track), 0.0, 1.0);
    v->media->SeekTo(at * v->media->Status().duration);
    Redraw(hwnd);
}

// Lists the layers of a group, topmost first.
static void AddRows(Viewer* v, const PsdDocument& psd, int parent, int depth, bool locked)
{
    const std::vector<int>& list = psd.children[(size_t)(parent + 1)];
    for (auto it = list.rbegin(); it != list.rend(); ++it) {
        const int i = *it;
        const bool group = psd.layers[i].Group();
        const bool open = group && !v->collapsed[i];
        const bool visible = v->visible[i] != 0;
        v->rows.push_back({ i, depth, group, open, visible, locked });
        if (open) AddRows(v, psd, i, depth + 1, locked || !visible);
    }
}

// Flush with the top right corner of the area, exactly as large as its rows,
// and growing to the left to fit the longest name. Shown by the mouse only.
static void DrawPanel(HDC dc, const RECT& area, Viewer* v)
{
    v->rows.clear();
    SetRectEmpty(&v->panel);
    if (!v->layers || !v->shown || !v->session || !Doc(v)->psd || v->visible.empty())
        return;
    const PsdDocument& psd = *Doc(v)->psd;
    v->rows.push_back({ -1, 0, true, v->panelOpen, true, false });
    if (v->panelOpen) AddRows(v, psd, -1, 0, false);

    const UiText ui(dc);
    v->rowHeight = std::max(1L, ui.tm.tmHeight);
    v->leading = std::max(0L, ui.tm.tmInternalLeading);
    v->iconWidth = ui.tm.tmHeight;

    auto label = [&](const PanelRow& row) -> const wchar_t* {
        if (row.layer < 0) return L"Layers";
        const std::wstring& name = psd.layers[row.layer].name;
        return name.empty() ? L"(unnamed)" : name.c_str(); // no blank rows
    };
    int width = 0;
    for (const PanelRow& row : v->rows) {
        SIZE text = {};
        const wchar_t* s = label(row);
        GetTextExtentPoint32W(dc, s, lstrlenW(s), &text);
        width = std::max(width, (row.depth + 1) * v->iconWidth + (int)text.cx);
    }
    width = std::min(width, Width(area));

    // The first row is raised by the font's blank top margin.
    const int content = (int)v->rows.size() * v->rowHeight - v->leading;
    const int height = std::min(content, Height(area));
    v->scroll = std::clamp(v->scroll, 0, std::max(0, content - height));
    v->panel = { area.right - width, area.top, area.right, area.top + height };

    ui.Backdrop(v, v->panel);
    const UINT format = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
    const int origin = v->panel.top - v->leading - v->scroll;
    // Only rows that intersect the panel are visited.
    for (int n = std::max(0, (int)(v->panel.top - origin) / v->rowHeight);
         n < (int)v->rows.size(); ++n) {
        const PanelRow& row = v->rows[n];
        const int top = origin + n * v->rowHeight;
        if (top >= v->panel.bottom) break;
        const int left = v->panel.left + row.depth * v->iconWidth;
        SetTextColor(dc, row.shown ? RGB(255, 255, 255) : RGB(135, 135, 135));
        if (row.group) {
            RECT icon = { left, top, left + v->iconWidth, top + v->rowHeight };
            DrawTextW(dc, row.open ? L"-" : L"+", -1, &icon, format | DT_CENTER);
        }
        RECT text = { left + v->iconWidth, top, v->panel.right, top + v->rowHeight };
        DrawTextW(dc, label(row), -1, &text, format | DT_END_ELLIPSIS);
    }
}

// ================================================================ UI texture

static void FreeUiBitmap(Viewer* v)
{
    if (v->uiDc) {
        if (v->uiOld) SelectObject(v->uiDc, v->uiOld);
        DeleteDC(v->uiDc);
    }
    if (v->uiDib) DeleteObject(v->uiDib);
    v->uiDc = nullptr;
    v->uiDib = nullptr;
    v->uiOld = nullptr;
    v->uiBits = nullptr;
    v->uiSize = {};
    v->boxes.clear();
}

static bool CreateUiBitmap(Viewer* v, SIZE size)
{
    FreeUiBitmap(v);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size.cx;
    bi.bmiHeader.biHeight = -size.cy; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    v->uiDc = CreateCompatibleDC(nullptr);
    v->uiDib = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!v->uiDc || !v->uiDib || !bits) {
        FreeUiBitmap(v);
        return false;
    }
    v->uiOld = SelectObject(v->uiDc, v->uiDib);
    v->uiBits = static_cast<BYTE*>(bits);
    v->uiSize = size;
    memset(bits, 0, (size_t)size.cx * size.cy * 4);
    return true;
}

// Redraws the UI bitmap and uploads only the area that changed.
static void UpdateOverlay(HWND hwnd, Viewer* v)
{
    v->uiDirty = false;
    const bool wanted = !v->message.empty() || !v->toast.empty() ||
        (v->counter && (v->media || (v->session && v->session->Paged()))) ||
        (v->layers && v->session && Doc(v)->psd);
    const SIZE size = v->main.size;
    const bool same = v->uiDc && v->uiSize.cx == size.cx && v->uiSize.cy == size.cy;
    if (!wanted || (!same && !CreateUiBitmap(v, size))) {
        SetRectEmpty(&v->panel);
        SetRectEmpty(&v->bar);
        SetRectEmpty(&v->track);
        for (RECT& button : v->buttons) button = {};
        v->rows.clear();
        v->main.DropUi();
        FreeUiBitmap(v);
        return;
    }

    const RECT all = { 0, 0, size.cx, size.cy };
    RECT changed = {};
    GdiFlush();
    for (const RECT& box : v->boxes) { // erase the previous UI
        RECT r;
        if (!IntersectRect(&r, &box, &all)) continue;
        for (int y = r.top; y < r.bottom; ++y)
            memset(v->uiBits + ((size_t)y * size.cx + r.left) * 4, 0, (size_t)Width(r) * 4);
        UnionRect(&changed, &changed, &r);
    }
    v->boxes.clear();

    const RECT area = OverlayArea(hwnd, v);
    DrawPanel(v->uiDc, area, v);
    DrawBar(v->uiDc, area, v);
    DrawCounter(v->uiDc, area, v);
    DrawToast(v->uiDc, area, v);
    GdiFlush();

    // The text is gray on black with no alpha. Turn it into a 50% black backdrop
    // under opaque text. Converted pixels have alpha set, so overlaps are done once.
    for (const RECT& box : v->boxes) {
        RECT r;
        if (!IntersectRect(&r, &box, &all)) continue;
        for (int y = r.top; y < r.bottom; ++y) {
            BYTE* p = v->uiBits + ((size_t)y * size.cx + r.left) * 4;
            for (int x = r.left; x < r.right; ++x, p += 4) {
                if (p[3]) continue;
                const unsigned level = std::max({ p[0], p[1], p[2] });
                const unsigned alpha = std::min(255u, 128u + (level + 1) / 2);
                p[0] = p[1] = p[2] = (BYTE)level; // premultiplied
                p[3] = (BYTE)alpha;
            }
        }
        UnionRect(&changed, &changed, &r);
    }

    v->main.UploadUi(v->uiBits, size, changed);
}

// ================================================================ Rendering

static void ReleaseTurn(HWND hwnd); // defined with the input gate

// Draws the viewer window: the media, then the UI texture.
static void Render(HWND hwnd, Viewer* v)
{
    if (!v->factory || v->rendering) return;
    const bool picture = v->shown && !IsRectEmpty(&v->view);
    if (!picture && v->message.empty()) return; // nothing is painted behind the media
    v->rendering = true;
    bool changed = false, onScreen = false;
    D2dSurface& s = v->main;
    if (s.Prepare(v->factory.get(), hwnd, changed)) {
        if (changed) v->uiDirty = true;
        const bool zooming = v->zooming && v->shown &&
                             v->shown->source.cx > 0 && v->shown->source.cy > 0;
        // The UI is hidden while zooming; it stays dirty until the zoom ends.
        if (v->uiDirty && !zooming) UpdateOverlay(hwnd, v);
        s.Begin();
        bool drawn = false;
        if (picture && s.frame.Upload(s.target.get(), s.limit, *v->shown)) {
            RECT dst = v->view;
            if (zooming) {
                RECT client = {};
                GetClientRect(hwnd, &client);
                const SIZE zoomSize = ZoomSize(v->shown->source, client);
                dst = { v->panX, v->panY, v->panX + zoomSize.cx, v->panY + zoomSize.cy };
            }
            s.frame.Draw(s.target.get(), s.context.get(), dst, v->shown->rotation,
                         s.size, zooming && !v->zoomSettled);
            drawn = true;
        }
        if (!zooming && s.ui && !v->boxes.empty()) s.DrawUi();
        if (!s.End()) {
            v->uiDirty = true;
        } else {
            onScreen = drawn;
            if (!v->zooming && v->unclipped) { // the fitted picture is up again
                v->unclipped = false;
                ClipFrame(hwnd, v);
            }
        }
    }
    v->rendering = false;
    if (onScreen) {
        v->presented = true;
        ReleaseTurn(hwnd); // last: v is not used after this
    }
}

// ================================================================ Fullscreen zoom

// Switches to the fast pass and restarts the wait for the high quality one.
static void UnsettleZoom(HWND hwnd, Viewer* v)
{
    v->zoomSettled = false;
    // If no timer can be created, stay in high quality rather than stay soft.
    if (!SetTimer(hwnd, kZoomSettleTimer, kZoomSettleMs, nullptr))
        v->zoomSettled = true;
}

// Maps the cursor position in the window to the zoomed image offset.
// force repaints even if the offset is unchanged (new zoom or new page).
static void UpdateZoom(HWND hwnd, Viewer* v, POINT cursorClient, bool force = false)
{
    if (!v->zooming || !v->shown) return;
    RECT screen = {};
    GetClientRect(hwnd, &screen);
    const SIZE source = v->shown->source;
    if (IsRectEmpty(&screen) || source.cx <= 0 || source.cy <= 0) return;

    const SIZE s = ZoomSize(source, screen);
    auto pan = [](int position, int span, int size) {
        const double t = std::clamp((double)position / std::max(1, span - 1), 0.0, 1.0);
        return -(int)(t * std::max(0, size - span) + 0.5);
    };
    const int px = pan(cursorClient.x, Width(screen), s.cx);
    const int py = pan(cursorClient.y, Height(screen), s.cy);

    const bool moved = px != v->panX || py != v->panY;
    if (force || moved) {
        if (moved) UnsettleZoom(hwnd, v);
        v->panX = px;
        v->panY = py;
        Repaint(hwnd); // mouse moves coalesce into one paint
    }
}

static void EndZoom(HWND hwnd, Viewer* v)
{
    // Cleared first: ReleaseCapture sends WM_CAPTURECHANGED straight back to us.
    v->zooming = false;
    v->zoomSettled = false;
    KillTimer(hwnd, kZoomSettleTimer);
    v->panX = v->panY = 0;
    GetCursorPos(&v->last);
    if (GetCapture() == hwnd) ReleaseCapture();
    Repaint(hwnd); // Render restores the window region afterwards
}

// True only if the click and the cursor are both on the visible media of this window.
static bool OnMedia(HWND hwnd, const Viewer* v, POINT click)
{
    POINT cursor = {};
    if (!PtInRect(&v->view, click) || !GetCursorPos(&cursor) ||
        WindowFromPoint(cursor) != hwnd) // respects the window region and overlaps
        return false;
    ScreenToClient(hwnd, &cursor);
    return PtInRect(&v->view, cursor) != FALSE;
}

static void BeginZoom(HWND hwnd, Viewer* v, POINT click)
{
    if (v->zooming || !v->shown || !OnMedia(hwnd, v, click)) return;
    if (v->media && !v->media->Status().video) return; // audio without a picture

    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (GetForegroundWindow() != root) SetForegroundWindow(root);

    v->zooming = true;
    v->unclipped = true;
    SetCapture(hwnd);
    UnsettleZoom(hwnd, v); // also covers a click that does not move the offset
    UpdateZoom(hwnd, v, ClientCursor(hwnd), true);
    ClipFrame(hwnd, v); // lifts the region
    UpdateWindow(hwnd);
}

// ================================================================ Animation

// Schedules against a running deadline, so decode time does not slow playback.
static void ScheduleFrame(HWND hwnd, Viewer* v, UINT delay)
{
    const ULONGLONG now = GetTickCount64();
    v->due += delay;
    if (v->due + 500 < now) v->due = now; // do not race to catch up after a stall
    SetTimer(hwnd, kAnimTimer, v->due > now ? (UINT)(v->due - now) : 0, nullptr);
}

static void StartAnimation(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    v->played = 0;
    if (!v->shown || !v->shown->anim) return;
    v->due = GetTickCount64();
    ScheduleFrame(hwnd, v, v->shown->anim->delay);
}

// Presents the frame decoded ahead, then decodes the one after it.
static void NextFrame(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    if (!v->shown || !v->shown->anim) return;

    Picture& pic = *v->shown;
    AnimPlayer& anim = *pic.anim;
    size_t index = 0;
    const int state = anim.Peek(index);
    if (state == 0) SetTimer(hwnd, kAnimTimer, 5, nullptr); // check again shortly
    if (state <= 0) return;
    if (index == 0 && pic.loops && ++v->played >= pic.loops)
        return; // stay on the last frame

    UINT duration = 100;
    anim.Take(pic.full, duration); // the old buffer is reused
    pic.revision = NextRevision();
    ScheduleFrame(hwnd, v, duration);
    RepaintNow(hwnd); // fitted or zoomed, according to v->zooming
}

// ================================================================ Input gate

// Kept per thread rather than per viewer, so it survives a new viewer window.
struct InputGate {
    WPARAM heldKey = 0; // the step key held down, 0 for none
    DWORD turnStart = 0; // when the next file was requested from Opus
    int turning = 0; // direction of that request: -1, +1, or 0 for none
    DWORD limit = kTurnTimeoutMs; // how long 'turning' may stay set after turnStart
    bool flushing = false; // FlushStepKeys is removing messages
};
static thread_local InputGate t_gate;

// True while Opus has not yet loaded the file requested in this direction.
static bool Turning(int dir)
{
    return t_gate.turning == dir && GetTickCount() - t_gate.turnStart < t_gate.limit;
}

static bool IsBackKey(WPARAM key)
{
    return key == VK_LEFT || key == VK_UP || key == VK_PRIOR || key == VK_BACK;
}

static bool IsStepKey(WPARAM key)
{
    return IsBackKey(key) || key == VK_RIGHT || key == VK_DOWN || key == VK_NEXT;
}

static bool AnyTurn() { return Turning(-1) || Turning(1); }

// True if an auto-repeat must be ignored.
static bool StaleRepeat(WPARAM key)
{
    return AnyTurn() || !(GetAsyncKeyState((int)key) & 0x8000);
}

static void ResetGate()
{
    t_gate.heldKey = 0;
    t_gate.turning = 0;
}

static bool IsKeyPress(UINT message)
{
    return message == WM_KEYDOWN || message == WM_KEYUP ||
           message == WM_SYSKEYDOWN || message == WM_SYSKEYUP;
}

// Discards step keys that piled up while the thread was busy decoding.
static void FlushStepKeys()
{
    if (t_gate.flushing) return;
    t_gate.flushing = true;
    MSG msg;
    // Stops at any other keyboard message, which keeps its place in the queue.
    while (PeekMessageW(&msg, nullptr, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) &&
           IsKeyPress(msg.message) && IsStepKey(msg.wParam)) {
        const bool up = msg.message == WM_KEYUP || msg.message == WM_SYSKEYUP;
        if (up && msg.wParam == t_gate.heldKey) t_gate.heldKey = 0;
        MSG removed;
        if (!PeekMessageW(&removed, nullptr, msg.message, msg.message, PM_REMOVE)) break;
    }
    t_gate.flushing = false;
}

// The requested file is on screen: accept the next step.
static void ReleaseTurn(HWND hwnd)
{
    if (!t_gate.turning) return;
    t_gate.turning = 0;
    KillTimer(hwnd, kTurnTimer);
    FlushStepKeys();
}

// ================================================================ Pages

// Shows the page index or media bar, or keeps it up. Repaints only when it was hidden.
static void ShowCounter(HWND hwnd, Viewer* v)
{
    SetTimer(hwnd, kCounterTimer, kCounterMs, nullptr);
    if (!v->counter) {
        v->counter = true;
        Redraw(hwnd);
    }
}

// Shows a short text in the center.
static void ShowToast(HWND hwnd, Viewer* v, const std::wstring& text)
{
    v->toast = text;
    SetTimer(hwnd, kToastTimer, kToastMs, nullptr);
    RedrawNow(hwnd); // paint now, as the display time is short
}

// Pause, loop or mute, from a button or its key.
static void MediaCommand(HWND hwnd, Viewer* v, int action)
{
    if (!v->media) return;
    const wchar_t* text;
    if (action == kPause) {
        text = v->media->TogglePause() ? L"Paused" : L"Resumed";
    } else if (action == kLoop) {
        g_loop = !g_loop;
        text = g_loop ? L"Loop On" : L"Loop Off";
    } else {
        g_muted = !g_muted;
        text = g_muted ? L"Muted" : L"Unmuted";
    }
    ShowCounter(hwnd, v);
    ShowToast(hwnd, v, text);
}

// For mouse input: shows the layers panel as well as the page index.
static void ShowPanel(HWND hwnd, Viewer* v)
{
    if (!v->layers) {
        v->layers = true;
        Redraw(hwnd);
    }
    ShowCounter(hwnd, v);
}

// Tells Opus the image size changed, so it can resize the viewer window.
static void NotifySize(HWND hwnd, Viewer* v)
{
    if (v->size.cx == v->told.cx && v->size.cy == v->told.cy) return;
    v->told = v->size;
    DVPNMSIZECHANGE nm = {};
    nm.hdr.hwndFrom = hwnd;
    nm.hdr.idFrom = static_cast<UINT_PTR>(GetDlgCtrlID(hwnd));
    nm.hdr.code = static_cast<UINT>(DVPN_SIZECHANGE);
    nm.szSize = ReportSize(hwnd, v->size);
    SendMessageW(GetParent(hwnd), WM_NOTIFY, nm.hdr.idFrom, reinterpret_cast<LPARAM>(&nm));
    PostMessageW(hwnd, kFit, 0, 0); // after Opus has finished resizing
}

// Paints the picture before returning.
static void Display(HWND hwnd, Viewer* v, std::shared_ptr<Picture> picture)
{
    v->panX = v->panY = 0;
    v->shown = std::move(picture);
    v->size = v->shown->source;
    v->message.clear();
    StartAnimation(hwnd, v);
    LockView(hwnd, v);
    NotifySize(hwnd, v); // before painting; a resize arrives as WM_SIZE
    UpdateZoom(hwnd, v, ClientCursor(hwnd), true);
    RedrawNow(hwnd);
}

// Stops audio or video and releases its mouse state.
static void StopMedia(HWND hwnd, Viewer* v)
{
    if (!v->media) return;
    v->media->Cancel(); // stops the sound
    v->retiredMedia.push_back(std::move(v->media));
    v->media.reset();
    const bool captured = v->seeking;
    v->seeking = false;
    if (captured && GetCapture() == hwnd) ReleaseCapture();
    v->barKey.clear();
    SetRectEmpty(&v->bar);
    SetRectEmpty(&v->track);
    for (RECT& button : v->buttons) button = {};
}

// Replaces the picture with an error message.
static void ShowFailure(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    StopMedia(hwnd, v);
    v->shown.reset();
    v->size = {};
    SetRectEmpty(&v->view);
    v->message = L"Cannot display ";
    v->message += v->session ? v->session->Name(v->page) : std::wstring(L"this file");
    if (v->session && Doc(v)->pdf)
        v->message += L" (page " +
                      std::to_wstring((v->inner ? v->sub : v->page) + 1) + L")";
    EndZoom(hwnd, v);
    ClipFrame(hwnd, v);
    v->presented = true; // a broken file must never block stepping away
    RedrawNow(hwnd);
    ReleaseTurn(hwnd);
}

static void Retire(Viewer* v, std::shared_ptr<Session> s)
{
    s->Cancel();
    v->retired.push_back(std::move(s));
}

// Frees cancelled sessions without blocking.
static void Reap(Viewer* v)
{
    auto& r = v->retired;
    r.erase(std::remove_if(r.begin(), r.end(),
                           [](const std::shared_ptr<Session>& s) { return s->Done(); }),
            r.end());
    auto& m = v->retiredMedia;
    m.erase(std::remove_if(m.begin(), m.end(),
                           [](const std::shared_ptr<Media>& s) { return s->Done(); }),
            m.end());
}

// Closes whatever was opened from inside a ZIP, and forgets all layer panel state.
static void DropInner(HWND hwnd, Viewer* v)
{
    StopMedia(hwnd, v);
    const bool captured = v->pressing;
    v->pressing = v->dragged = false;
    if (captured && GetCapture() == hwnd) ReleaseCapture();
    v->visible.clear();
    v->collapsed.clear();
    v->rows.clear();
    SetRectEmpty(&v->panel);
    v->scroll = 0;
    if (v->inner) {
        Retire(v, std::move(v->inner));
        v->inner.reset();
    }
    v->sub = 0;
}

// The layer list is complete once a picture exists.
static void SetupLayers(Viewer* v)
{
    const std::shared_ptr<PsdDocument> psd = Doc(v)->psd;
    if (!psd) return;
    v->visible = psd->Defaults();
    v->collapsed.clear();
    for (const PsdLayer& layer : psd->layers)
        v->collapsed.push_back(layer.info.type == 2);
}

// Shows entry v->page. An embedded PDF or PSD is opened from memory, at page 'start'
// (clamped). Returns false after a failure.
static bool ShowEntry(HWND hwnd, Viewer* v, long long start)
{
    DropInner(hwnd, v);
    KillTimer(hwnd, kAnimTimer);
    Session& outer = *v->session;
    const bool zipped = !outer.archive.pages.empty();
    const wchar_t* name = outer.Name(v->page).c_str();

    if (zipped && IsMedia(name)) { // audio or video inside a ZIP
        EndZoom(hwnd, v);
        v->shown.reset();
        v->size = {};
        SetRectEmpty(&v->view);
        auto media = std::make_shared<Media>();
        media->entry = outer.archive.pages[v->page].index;
        if (!GetFfmpeg().ok || !media->Start(hwnd, outer.path.c_str())) {
            ShowFailure(hwnd, v);
            return false;
        }
        v->media = media;
        v->message = L"Loading " + outer.Name(v->page);
        ClipFrame(hwnd, v);
        RedrawNow(hwnd);
        return true; // the first frame or a failure arrives as kMediaFrame
    }

    if (zipped && IsEmbeddedDocument(name)) {
        const Bytes bytes = outer.Read(v->page);
        auto doc = std::make_shared<Session>();
        if (!bytes || !doc->OpenEmbedded(outer.Name(v->page), bytes, ScreenSize(hwnd))) {
            ShowFailure(hwnd, v);
            return false;
        }
        // Kept even if this page fails, so the other pages can still be reached.
        v->inner = doc;
        v->sub = (size_t)std::clamp(start, 0LL, (long long)doc->pages - 1);
    }
    std::shared_ptr<Picture> picture = Doc(v)->LoadPage(v->inner ? v->sub : v->page);
    if (!picture) {
        ShowFailure(hwnd, v);
        return false;
    }
    SetupLayers(v); // standalone or embedded PSD
    Display(hwnd, v, std::move(picture));
    return true;
}

// 'page' is the page of the file or the ZIP entry; 'sub' is the page of an
// embedded PDF. Both are clamped.
static void ShowPage(HWND hwnd, Viewer* v, long long page, long long sub)
{
    page = std::clamp(page, 0LL, (long long)v->session->pages - 1);

    if (page == (long long)v->page) {
        Session* doc = Doc(v);
        if (!doc->pdf) return;
        const long long want = v->inner ? sub : page;
        if (!v->inner) return;
        const size_t next = (size_t)std::clamp(want, 0LL, (long long)doc->pages - 1);
        if (next == v->sub) return;
        v->sub = next;
        v->shown.reset(); // free the old page before decoding the new one
        if (auto picture = doc->LoadPage(v->sub)) Display(hwnd, v, std::move(picture));
        else ShowFailure(hwnd, v);
    } else {
        v->page = (size_t)page;
        v->shown.reset();
        ShowEntry(hwnd, v, sub);
        Reap(v);
    }
}

// Posted, so that nothing heavy runs inside the keyboard hook.
// Only one step can be waiting at a time, so steps never pile up.
static void StepPage(HWND hwnd, Viewer* v, int direction, bool jump = false)
{
    if ((!v->session && !v->media) || v->pending) return;
    v->pending = PostMessageW(hwnd, kStep, jump, direction) != FALSE;
}

// Steps now. Extra taps are ignored while a step is in flight.
static void QueueSteps(HWND hwnd, Viewer* v, int dir)
{
    if (!v->pending && !AnyTurn()) StepPage(hwnd, v, dir < 0 ? -1 : 1);
}

// ================================================================ Input

// True while the panel or bar is being dragged or the cursor rests inside one.
static bool PanelInUse(HWND hwnd, const Viewer* v)
{
    if (v->pressing || v->seeking) return true;
    POINT p;
    if (v->zooming || !GetCursorPos(&p) || WindowFromPoint(p) != hwnd) return false;
    ScreenToClient(hwnd, &p);
    return PtInRect(&v->panel, p) || PtInRect(&v->bar, p);
}

// A click on the panel: + and - expand or collapse, a name shows or hides its layer.
static void ClickPanel(HWND hwnd, Viewer* v, POINT p)
{
    if (!v->session || !Doc(v)->psd || v->rowHeight <= 0) return;
    const int index = (p.y - v->panel.top + v->scroll + v->leading) / v->rowHeight;
    if (index < 0 || index >= (int)v->rows.size()) return;
    const PanelRow row = v->rows[index];

    if (row.layer < 0) {
        v->panelOpen = !v->panelOpen;
        v->scroll = 0;
    } else if (row.group && p.x < v->panel.left + (row.depth + 1) * v->iconWidth) {
        v->collapsed[row.layer] ^= 1;
    } else if (!row.locked) {
        v->visible[row.layer] ^= 1;
        Doc(v)->SetVisibility(hwnd, v->visible);
    }
    RedrawNow(hwnd);
}

// Scrolls the layers panel if the cursor is over it.
static bool ScrollPanel(HWND hwnd, Viewer* v, WPARAM wp)
{
    if (v->zooming || IsRectEmpty(&v->panel) || !PtInRect(&v->panel, ClientCursor(hwnd)))
        return false;
    v->scroll -= GET_WHEEL_DELTA_WPARAM(wp) * v->rowHeight * 3 / WHEEL_DELTA;
    Redraw(hwnd); // drawing clamps the offset
    return true;
}

// Returns false only when nothing is open, so Opus can handle the wheel.
// Notches that arrive while a step is in flight collapse into one following step.
static bool HandleWheel(HWND hwnd, Viewer* v, WPARAM wp)
{
    if (v->session || v->media) ShowPanel(hwnd, v);
    if (ScrollPanel(hwnd, v, wp)) return true;
    const int delta = GET_WHEEL_DELTA_WPARAM(wp);
    if (v->media && !v->zooming && PtInRect(&v->bar, ClientCursor(hwnd))) {
        v->media->SeekBy(delta > 0 ? -kSeekStep : kSeekStep);
        return true;
    }
    if (!v->session && !v->media && !AnyTurn()) return false;
    v->wheel += delta;
    const int notches = v->wheel / WHEEL_DELTA;
    v->wheel %= WHEEL_DELTA;
    if (notches) {
        t_gate.heldKey = 0;
        QueueSteps(hwnd, v, -notches);
    }
    return true;
}

static bool HandleMediaKey(HWND hwnd, Viewer* v, WPARAM key)
{
    if (!v->media || GetKeyState(VK_MENU) < 0) return false;
    const bool control = GetKeyState(VK_CONTROL) < 0;
    int step = 0;
    if (key == (control ? VK_UP : VK_OEM_PLUS)) step = kVolumeStep;
    else if (key == (control ? VK_DOWN : VK_OEM_MINUS)) step = -kVolumeStep;

    if (step) {
        g_volume = std::clamp((int)g_volume + step, 0, 100);
        ShowToast(hwnd, v, std::to_wstring((int)g_volume) +
                           (g_muted ? L"% (Muted)" : L"%"));
    } else if (control) {
        if (key != VK_LEFT && key != VK_RIGHT) return false;
        v->media->SeekBy(key == VK_LEFT ? -kSeekStep : kSeekStep);
        ShowCounter(hwnd, v);
    } else if (key == 'P' || key == 'L' || key == 'M') {
        MediaCommand(hwnd, v, key == 'P' ? kPause : key == 'L' ? kLoop : kMute);
    } else {
        if (key == VK_HOME) v->media->SeekTo(0);
        else if (key == VK_END) v->media->SeekTo(v->media->Status().duration);
        else return false;
        ShowCounter(hwnd, v);
        Redraw(hwnd);
    }
    return true;
}

// False leaves the key (Space included) to Opus / QuickShow.
static bool HandleKey(HWND hwnd, Viewer* v, WPARAM key, LPARAM flags)
{
    if (HandleMediaKey(hwnd, v, key)) return true;
    if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0) return false;
    // Swallowed even with no file open, so Opus cannot act on a stale repeat.
    const bool step = IsStepKey(key);
    const bool repeat = (flags & (1L << 30)) != 0;
    if (step && repeat && (key != t_gate.heldKey || v->pending || StaleRepeat(key)))
        return true;
    const bool fresh = step && !repeat;
    if (fresh) t_gate.heldKey = key;
    if (!v->session && !v->media && !(fresh && AnyTurn())) return false;

    if (key == VK_ESCAPE) {
        if (!v->zooming) return false; // let Opus close the viewer as usual
        EndZoom(hwnd, v);
        return true;
    }
    if (step) {
        const int dir = IsBackKey(key) ? -1 : 1;
        if (repeat) StepPage(hwnd, v, dir);
        else QueueSteps(hwnd, v, dir);
        return true;
    }
    if (!v->session || (key != VK_HOME && key != VK_END)) return false;

    // Jumps stay inside the current archive or PDF.
    const bool home = key == VK_HOME;
    bool there = v->page == (home ? 0 : v->session->pages - 1);
    if (there && v->inner && v->inner->pdf)
        there = v->sub == (home ? 0 : v->inner->pages - 1);
    if (there) return v->zooming;
    StepPage(hwnd, v, home ? -1 : 1, true);
    return true;
}

// ================================================================ Keyboard hook

// Finds the plugin viewer that a key message belongs to.
static HWND ViewerFor(HWND target)
{
    if (!target) return nullptr;
    wchar_t cls[64] = {};
    GetClassNameW(target, cls, 64);
    if (lstrcmpW(cls, kClass) == 0) return target;
    if (SameName(cls, L"Edit")) return nullptr;

    HWND root = GetAncestor(target, GA_ROOT);
    GetClassNameW(root, cls, 64);
    if (!SameName(cls, L"dopus.viewpicframe")) return nullptr;
    return FindWindowExW(root, nullptr, kClass, nullptr);
}

// Sees key presses before Opus turns them into its own shortcuts.
static LRESULT CALLBACK KeyHook(int code, WPARAM wp, LPARAM lp)
{
    MSG* m = reinterpret_cast<MSG*>(lp);
    if (code == HC_ACTION && wp == PM_REMOVE && t_gate.flushing &&
        IsKeyPress(m->message) && IsStepKey(m->wParam)) {
        m->message = WM_NULL; // being discarded by FlushStepKeys
    } else if (code == HC_ACTION && wp == PM_REMOVE &&
        (m->message == WM_KEYUP || m->message == WM_SYSKEYUP)) {
        if (IsStepKey(m->wParam) && m->wParam == t_gate.heldKey) t_gate.heldKey = 0;
    } else if (code == HC_ACTION && wp == PM_REMOVE && m->message == WM_KEYDOWN) {
        const HWND viewer = ViewerFor(m->hwnd);
        if (Viewer* v = ViewerData(viewer)) {
            if (m->wParam != VK_SPACE && HandleKey(viewer, v, m->wParam, m->lParam))
                m->message = WM_NULL; // consumed
        } else if (IsStepKey(m->wParam) &&
                   (AnyTurn() ||
                    ((m->lParam & (1L << 30)) && StaleRepeat(m->wParam)))) {
            // heldKey is not required here: the file list keeps its own key repeat.
            m->message = WM_NULL; // duplicate tap or stale repeat during a transition
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

// ================================================================ Loading

// Detaches the current file and releases everything it used.
static void Unload(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kAnimTimer);
    KillTimer(hwnd, kToastTimer);
    KillTimer(hwnd, kZoomSettleTimer);
    v->toast.clear();
    v->seeking = false;
    EndZoom(hwnd, v); // also releases the mouse
    DropInner(hwnd, v); // also stops audio and video
    if (v->session) {
        Retire(v, std::move(v->session));
        v->session.reset();
    }
    v->page = 0;
    v->played = 0;
    v->wheel = 0;
    v->message.clear();
    v->size = v->told = {};
    v->uiDirty = true;
    v->presented = false;
}

// Unloads and releases all pixel memory. Nothing is repainted.
static void Clear(HWND hwnd, Viewer* v)
{
    KillTimer(hwnd, kCounterTimer);
    Unload(hwnd, v);
    ResetGate(); // also covers WM_DESTROY, which calls Clear
    v->shown.reset();
    SetRectEmpty(&v->view);
    v->counter = v->layers = false;
    v->main.frame.Reset();
    v->main.DropUi();
    FreeUiBitmap(v);
    Reap(v);
}

// Returns once the image is on screen.
static BOOL Load(HWND hwnd, Viewer* v, const wchar_t* path)
{
    // True if this file was reached by going past the previous or next end.
    const bool turned = Turning(-1) || Turning(1);

    // On every way out: if the file is already on screen, open the gate and drop the
    // keys typed meanwhile. Otherwise Render() does that when it draws the file.
    struct Finished {
        HWND hwnd;
        const Viewer* v;
        ~Finished()
        {
            if (v->presented) {
                t_gate.turning = 0;
                KillTimer(hwnd, kTurnTimer);
                FlushStepKeys();
            } else if (t_gate.turning) {
                t_gate.turnStart = GetTickCount();
                t_gate.limit = kPresentTimeoutMs;
                SetTimer(hwnd, kTurnTimer, kPresentTimeoutMs, nullptr);
            }
        }
    } finished{ hwnd, v };

    Unload(hwnd, v);
    Reap(v);
    auto fail = [&]() -> BOOL {
        Clear(hwnd, v);
        v->presented = true; // nothing will be drawn, so do not hold the gate
        return FALSE;
    };
    if (!path) return fail();
    try {
        FillScreen(hwnd, v); // first, so everything is sized for the full screen
        // Free the old pixels before decoding. The screen keeps the last presented frame.
        v->shown.reset();
        if (IsMedia(path)) {
            auto media = std::make_shared<Media>();
            if (!GetFfmpeg().ok || !media->Start(hwnd, path)) return fail();
            v->media = media;
            SetRectEmpty(&v->view);
            Redraw(hwnd); // the first frame arrives as kMediaFrame
            return TRUE;
        }
        auto session = std::make_shared<Session>();
        if (!session->Open(path, ScreenSize(hwnd))) return fail();
        v->session = std::move(session);
        if (turned) v->counter = true; // painted together with the first page
        const bool shown = ShowEntry(hwnd, v, 0);
        // A ZIP with more to show stays open when its first page fails.
        const bool browsable = IsZip(path) &&
            (v->session->pages > 1 || (v->inner && v->inner->pages > 1));
        if (!shown && !browsable) return fail();
        if (turned) ShowCounter(hwnd, v);
    } catch (...) {
        return fail();
    }
    return TRUE;
}

// ================================================================ Viewer window

// Fits everything again after the window size changed. The render target is resized
// by the next paint if needed.
static void Relayout(HWND hwnd, Viewer* v)
{
    LockView(hwnd, v);
    UpdateZoom(hwnd, v, ClientCursor(hwnd));
    Redraw(hwnd);
}

// True if what the visible media bar shows has changed since the last call.
static bool BarChanged(Viewer* v, const MediaStatus& status)
{
    if (!v->counter) return false;
    const int filled = status.duration > 0
        ? (int)(Width(v->track) *
                std::clamp(status.position / status.duration, 0.0, 1.0))
        : 0;
    std::wstring key = TimeText(status.position) + L"/" + TimeText(status.duration) +
                       (status.paused ? L"P" : L"R") + std::to_wstring(filled);
    if (key == v->barKey) return false;
    v->barKey = std::move(key);
    return true;
}

static void OnMediaFrame(HWND hwnd, Viewer* v)
{
    if (!v->media) return;
    const MediaStatus status = v->media->Status();
    if (status.failed) {
        ShowFailure(hwnd, v);
        return;
    }
    bool repaint = false;
    std::shared_ptr<Picture> picture = v->media->Take();
    if (picture && picture != v->shown) {
        const bool first = !v->shown;
        // Lay out only when needed, so ordinary frames leave the UI texture alone.
        const bool layout = first || !v->message.empty() ||
                            picture->source.cx != v->size.cx ||
                            picture->source.cy != v->size.cy;
        v->shown = std::move(picture);
        if (layout) {
            v->size = v->shown->source;
            v->message.clear();
            LockView(hwnd, v);
            if (first) NotifySize(hwnd, v);
        }
        UpdateZoom(hwnd, v, ClientCursor(hwnd), true);
        if (first) {
            ShowCounter(hwnd, v); // the idle time starts with the picture
        }
        repaint = true;
    }
    if (BarChanged(v, status)) {
        v->uiDirty = true;
        repaint = true;
    }
    if (repaint && !v->zooming) Repaint(hwnd); // UpdateZoom repaints while zoomed
}

static LRESULT CALLBACK ViewerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Viewer* v = ViewerData(hwnd);
    if (msg == WM_NCCREATE) {
        try {
            v = new Viewer;
        } catch (...) {
            return FALSE;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(v));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!v) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_CREATE:
        GetCursorPos(&v->last);
        v->factory = CreateD2dFactory();
        v->keys = SetWindowsHookExW(WH_GETMESSAGE, KeyHook, nullptr, GetCurrentThreadId());
        v->closing = SetWindowsHookExW(WH_CALLWNDPROC, CloseHook, nullptr,
                                       GetCurrentThreadId());
        return 0;

    case DVPLUGINMSG_LOADW:
        if (!v->factory) return FALSE; // no Direct2D: let Opus use its own viewer
        return Load(hwnd, v, reinterpret_cast<const wchar_t*>(lp));

    case kStep: {
        v->pending = false;
        if (!v->session && !v->media) return 0;
        const int dir = lp < 0 ? -1 : 1;
        const size_t count = v->session ? v->session->pages : 1;
        long long page = (long long)v->page, sub = (long long)v->sub;

        if (wp) { // Home or End
            page = dir < 0 ? 0 : (long long)count - 1;
            sub = dir < 0 ? 0 : kLastPage;
        } else if (v->inner && v->inner->pdf &&
                   (dir < 0 ? v->sub > 0 : v->sub + 1 < v->inner->pages)) {
            sub += dir; // within an embedded PDF
        } else if (dir < 0 ? v->page == 0 : v->page + 1 >= count) {
            // Past either end: ask Opus for the neighbouring file, once.
            if (Turning(dir)) return 0;
            t_gate.turning = dir;
            t_gate.turnStart = GetTickCount();
            t_gate.limit = kTurnTimeoutMs;
            v->wheel = 0;
            SetTimer(hwnd, kTurnTimer, kTurnTimeoutMs, nullptr);
            // Opus may load the file or destroy this window during the call,
            // so v must not be used afterwards.
            const UINT_PTR action = dir < 0 ? DVIEWERACTION_PREV : DVIEWERACTION_NEXT;
            NMHDR nmh = { hwnd, action, static_cast<UINT>(DVPN_BUTTONACTION) };
            SendMessageW(GetParent(hwnd), WM_NOTIFY, nmh.idFrom,
                         reinterpret_cast<LPARAM>(&nmh));
            return 0;
        } else {
            page += dir;
            sub = dir < 0 ? kLastPage : 0;
        }
        if (!v->session) return 0;
        ShowCounter(hwnd, v); // first, so the new page is painted with its index
        try { ShowPage(hwnd, v, page, sub); } catch (...) { ShowFailure(hwnd, v); }
        Redraw(hwnd); // the inner page count may be new
        ShowCounter(hwnd, v); // the idle time starts once the page is on screen
        FlushStepKeys(); // last: v is not used after this
        return 0;
    }

    case kFit:
        FillScreen(hwnd, v);
        ClipFrame(hwnd, v);
        return 0;

    case kMediaFrame:
        try { OnMediaFrame(hwnd, v); } catch (...) {}
        return 0;

    case kLayersReady: {
        if (!v->session || !Doc(v)->psd) return 0;
        std::shared_ptr<Picture> picture = Doc(v)->Take();
        if (picture) {
            v->shown = std::move(picture);
            v->message.clear();
            LockView(hwnd, v);
            UpdateZoom(hwnd, v, ClientCursor(hwnd), true);
            Redraw(hwnd);
        }
        return 0;
    }

    case DVPLUGINMSG_GETIMAGEINFOW: {
        VIEWERPLUGINFILEINFOW* info = reinterpret_cast<VIEWERPLUGINFILEINFOW*>(lp);
        if (!info || !v->size.cx) return FALSE;
        info->dwFlags |= DVPFIF_CanReturnViewer;
        info->wMajorType = DVPMajorType_Image;
        info->wMinorType = 0;
        info->szImageSize = v->size;
        info->iNumBits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETPICSIZE:
    case DVPLUGINMSG_GETORIGINALPICSIZE:
    case DVPLUGINMSG_GETEFFECTIVEPICSIZE: {
        if (!v->size.cx) return FALSE;
        if (SIZE* size = reinterpret_cast<SIZE*>(lp))
            *size = msg == DVPLUGINMSG_GETORIGINALPICSIZE ? v->size
                                                          : ReportSize(hwnd, v->size);
        if (int* bits = reinterpret_cast<int*>(wp)) *bits = 24;
        return TRUE;
    }

    case DVPLUGINMSG_GETCAPABILITIES:
        return VPCAPABILITY_WANTFOCUS | VPCAPABILITY_WANTMOUSEWHEEL |
               VPCAPABILITY_HASACCELERATORS;

    case DVPLUGINMSG_TRANSLATEACCEL: {
        MSG* m = reinterpret_cast<MSG*>(lp);
        if (!m || m->message != WM_KEYDOWN) return FALSE;
        return HandleKey(hwnd, v, m->wParam, m->lParam);
    }

    case DVPLUGINMSG_CLEAR:
    case DVPLUGINMSG_CLEARFORDELETE:
        Clear(hwnd, v); // no repaint: clearing must not flash anything
        if (msg == DVPLUGINMSG_CLEARFORDELETE) { // wait until every file is released
            v->retired.clear();
            v->retiredMedia.clear();
        }
        return TRUE;

    case DVPLUGINMSG_MOUSEWHEEL:
        return HandleWheel(hwnd, v, wp) ? TRUE : FALSE;

    case WM_MOUSEWHEEL:
        if (HandleWheel(hwnd, v, wp)) return 0;
        break;

    case WM_LBUTTONDOWN: {
        const POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        const bool onBar = v->media && PtInRect(&v->bar, p);
        const bool onPanel = PtInRect(&v->panel, p) != FALSE;
        // A click beside the media does nothing and must not take focus back.
        if (!onBar && !onPanel && !OnMedia(hwnd, v, p)) return 0;
        SetFocus(hwnd);
        GetCursorPos(&v->last);
        if (onBar) {
            for (int i = 0; i < kActions; ++i) {
                if (PtInRect(&v->buttons[i], p)) {
                    MediaCommand(hwnd, v, i);
                    return 0;
                }
            }
            if (PtInRect(&v->track, p)) {
                v->seeking = true;
                SetCapture(hwnd);
                SeekToCursor(hwnd, v, p.x);
            }
        } else if (onPanel) { // a click or the start of a drag
            v->pressing = true;
            v->dragged = false;
            v->press = p;
            v->pressScroll = v->scroll;
            SetCapture(hwnd);
        } else {
            BeginZoom(hwnd, v, p);
        }
        return 0;
    }

    case WM_LBUTTONUP:
        if (v->seeking) {
            v->seeking = false;
            ReleaseCapture();
            ShowCounter(hwnd, v);
            return 0;
        }
        if (v->pressing) {
            const bool click = !v->dragged;
            v->pressing = false; // before ReleaseCapture, which sends a message
            ReleaseCapture();
            if (click) ClickPanel(hwnd, v, v->press);
            return 0;
        }
        EndZoom(hwnd, v);
        UpdateWindow(hwnd);
        return 0;

    case WM_CAPTURECHANGED:
        v->pressing = v->seeking = false;
        if (v->zooming) EndZoom(hwnd, v);
        return 0;

    case WM_MOUSEMOVE: {
        if (v->seeking) {
            SeekToCursor(hwnd, v, GET_X_LPARAM(lp));
            return 0;
        }
        if (v->pressing) {
            const int moved = GET_Y_LPARAM(lp) - v->press.y;
            if (abs(moved) > GetSystemMetrics(SM_CYDRAG)) v->dragged = true;
            if (v->dragged) {
                v->scroll = v->pressScroll - moved;
                RedrawNow(hwnd);
            }
            return 0;
        }
        if (v->zooming) {
            UpdateZoom(hwnd, v, { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) });
            return 0;
        }
        POINT now;
        GetCursorPos(&now);
        if (now.x == v->last.x && now.y == v->last.y) return 0;
        v->last = now;
        ShowPanel(hwnd, v);
        UpdateWindow(hwnd); // the panel must exist before the next click
        return 0;
    }

    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;

    case WM_KEYDOWN:
        if (HandleKey(hwnd, v, wp, lp)) return 0;
        break;

    case WM_TIMER:
        if (wp == kCounterTimer) {
            // While the panel is in use, the timer runs on and checks again.
            if (PanelInUse(hwnd, v)) return 0;
            KillTimer(hwnd, kCounterTimer);
            v->counter = v->layers = false;
            Redraw(hwnd);
        } else if (wp == kToastTimer) {
            KillTimer(hwnd, kToastTimer);
            v->toast.clear();
            Redraw(hwnd);
        } else if (wp == kZoomSettleTimer) {
            KillTimer(hwnd, kZoomSettleTimer);
            if (v->zooming) {
                v->zoomSettled = true;
                Repaint(hwnd);
            }
        } else if (wp == kAnimTimer) {
            NextFrame(hwnd, v);
        } else if (wp == kTurnTimer) {
            KillTimer(hwnd, kTurnTimer);
            t_gate.turning = 0; // nothing was loaded
        }
        return 0;

    case DVPLUGINMSG_RESIZE:
    case DVPLUGINMSG_REDRAW:
    case WM_SIZE:
        Relayout(hwnd, v);
        if (!v->fitting) PostMessageW(hwnd, kFit, 0, 0); // after Opus has laid out
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        try {
            Render(hwnd, v);
        } catch (...) {
            v->rendering = false;
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY:
        if (v->keys) UnhookWindowsHookEx(v->keys);
        if (v->closing) UnhookWindowsHookEx(v->closing);
        v->keys = v->closing = nullptr;
        v->fitting = true; // restoring must not fill the screen again
        RestoreFrame(v); // cloaks first, so the teardown below is never seen
        Clear(hwnd, v);
        v->retired.clear(); // waits for the threads before the DLL can unload
        v->retiredMedia.clear();
        v->main.Reset();
        v->factory.reset();
        return 0;

    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete v;
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ================================================================ Plugin exports

static void Copy(LPWSTR dst, UINT cch, const wchar_t* src)
{
    if (dst && cch) lstrcpynW(dst, src, cch);
}

PLUGIN_EXPORT BOOL DVP_IdentifyW(LPVIEWERPLUGININFOW info)
{
    if (!info) return FALSE;
    info->dwFlags = DVPFIF_ExtensionsOnly | DVPFIF_NoThumbnails |
                    DVPFIF_OverrideInternal | DVPFIF_NoFileInformation;
    info->dwVersionHigh = MAKELONG(0, 1);
    info->dwVersionLow = 0;
    // Longer than the 260-character buffer Opus supplies, so hand it our own.
    static wchar_t extensions[] =
        L".zip;.pdf;.psd;.psb;.jpg;.jpeg;.jpe;.jfif;.png;.webp;.jxl;.gif;"
        L".mp4;.m4v;.mkv;.webm;.mov;.avi;.wmv;.flv;.mpg;.mpeg;.ts;.m2ts;"
        L".mp3;.m4a;.aac;.flac;.wav;.ogg;.opus;.wma;"
        L".3gp;.3g2;.mj2;.f4v;.f4a;.mka;.mk3d;.divx;.asf;.mpe;.vob;.m1v;.m2v;"
        L".m2t;.mts;.mp1;.mp2;.mpa;.m4b;.m4r;.ac3;.eac3;.w64;.aif;.aiff;.aifc;"
        L".caf;.au;.snd;.oga;.ogv;.ogm;.spx;.amr;.awb;.ape;.wv;.tta;.tak;.mpc;"
        L".dts;.dtshd;.thd;.mlp;.ra;.rm;.rmvb;.mxf;.gxf;.nut;.nsv;.dv;.y4m;"
        L".ivf;.h261;.h263;.h264;.264;.h265;.265;.hevc;.vvc;.266;.obu;.mjpg;"
        L".mjpeg;.vc1;.dsf;.dff;.voc;.swf;.wtv;.dvr-ms;.roq;.bik;.bk2;.smk;"
        L".str;.pva;.amv";
    info->lpszHandleExts = extensions;
    Copy(info->lpszName, info->cchNameMax, L"Viewer");
    info->uiMajorFileType = DVPMajorType_Image;
    info->idPlugin = kPluginGuid;
    return TRUE;
}

PLUGIN_EXPORT BOOL DVP_IdentifyFileW(HWND hwnd, LPWSTR name, LPVIEWERPLUGINFILEINFOW info,
                                     HANDLE)
{
    if (!name || !info) return FALSE;
    SIZE size = {};
    try {
        if (IsMedia(name)) {
            // Not opened here: OnMediaFrame reports the size with the first frame.
            if (!GetFfmpeg().ok) return FALSE;
            info->dwFlags |= DVPFIF_CanReturnViewer;
            info->wMajorType = DVPMajorType_Image;
            info->wMinorType = 0;
            info->szImageSize = {};
            info->iNumBits = 0;
            return TRUE;
        } else if (IsZip(name)) {
            Archive archive;
            if (!archive.Open(name)) return FALSE;
            if (!ProbeDimensions(archive, ScreenSize(hwnd), size)) size = {};
        } else if (IsPdf(name)) {
            PdfDocument pdf;
            if (!pdf.Open(name)) return FALSE;
            size = pdf.PageSize(0, ScreenSize(hwnd), false);
        } else if (IsPsd(name)) {
            std::vector<BYTE> header;
            const long long total = ReadStart(name, header, 64);
            if (!GetPsd().ok || total <= 0 || !ProbeData(header, size))
                return FALSE;
        } else if (!IsSupportedImage(name) || !ProbeFile(name, size)) {
            return FALSE; // Opus can still try its own viewer
        }
    } catch (...) {
        return FALSE;
    }
    info->dwFlags |= DVPFIF_CanReturnViewer;
    info->wMajorType = DVPMajorType_Image;
    info->wMinorType = 0;
    info->szImageSize = size;
    info->iNumBits = size.cx ? 24 : 0;
    return TRUE;
}

// The border flag is ignored: a border would be padding around the image.
PLUGIN_EXPORT HWND DVP_CreateViewer(HWND parent, LPRECT rc, DWORD)
{
    // The reveal timer may fire after the viewer is gone, so the DLL must stay loaded.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&g_module), &pinned);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = ViewerProc;
    wc.hInstance = g_module;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);

    // Clips siblings, so a covered toolbar area is not painted over by the viewer's peers.
    return CreateWindowExW(0, kClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                           rc->left, rc->top, Width(*rc), Height(*rc),
                           parent, nullptr, g_module, nullptr);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
    } else if (reason == DLL_PROCESS_DETACH && !reserved) {
        UnregisterClassW(kClass, instance);
    }
    return TRUE;
}