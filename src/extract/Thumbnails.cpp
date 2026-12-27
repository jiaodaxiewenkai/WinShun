#include "Thumbnails.h"

#include "ThumbnailProtocol.h"
#include "Zip.h"

#include <wincodec.h>

#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace ws::thumbnails {

namespace {

constexpr int kWorkers = 3; // thumbnails made at once, as many as WinShun's lists ask for

HANDLE g_pipe = nullptr;
std::mutex g_writing; // one answer at a time
thread_local std::uint32_t t_request = 0; // the request this thread is making: the one a crash is told for

// All of `n` bytes on the pipe (overlapped: reading and writing go on at
// once), as long as that takes: WinShun ends this process when it gives up.
bool transfer(bool write, void* buffer, std::size_t n)
{
    thread_local const HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto* p = static_cast<char*>(buffer);
    while (n > 0) {
        OVERLAPPED overlapped {};
        overlapped.hEvent = event;
        ::ResetEvent(event);
        const auto ask = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 20));
        const BOOL ok = write ? ::WriteFile(g_pipe, p, ask, nullptr, &overlapped) : ::ReadFile(g_pipe, p, ask, nullptr, &overlapped);
        DWORD moved = 0;
        if ((!ok && ::GetLastError() != ERROR_IO_PENDING) || !::GetOverlappedResult(g_pipe, &overlapped, &moved, TRUE)
            || moved == 0)
            return false;
        p += moved;
        n -= moved;
    }
    return true;
}

bool answer(thumbproto::Answer header, const void* payload, std::size_t bytes)
{
    const std::lock_guard lock(g_writing);
    return transfer(true, &header, sizeof header) && (bytes == 0 || transfer(true, const_cast<void*>(payload), bytes));
}

// A handler crashed (or anything else here): told for the request being made
// on this thread, with the module and the place, and the process ends.
LONG WINAPI crashed(EXCEPTION_POINTERS* exception)
{
    const std::uint32_t id = t_request;
    const DWORD code = exception && exception->ExceptionRecord ? exception->ExceptionRecord->ExceptionCode : 0;
    bool locked = false;
    for (int i = 0; id != 0 && i < 100 && !(locked = g_writing.try_lock()); ++i)
        ::Sleep(10); // another thread is writing an answer
    if (locked) {
        thumbproto::Answer header;
        header.id = id;
        header.status = thumbproto::Status::Crashed;
        header.code = code;
        wchar_t path[MAX_PATH] {};
        const wchar_t* name = path;
        HMODULE module = nullptr;
        const auto* at = exception && exception->ExceptionRecord
            ? static_cast<const char*>(exception->ExceptionRecord->ExceptionAddress)
            : nullptr;
        if (at && ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                      reinterpret_cast<LPCWSTR>(at), &module)) {
            header.offset = static_cast<std::uint64_t>(at - reinterpret_cast<const char*>(module));
            const DWORD n = ::GetModuleFileNameW(module, path, MAX_PATH);
            path[std::min<DWORD>(n, MAX_PATH - 1)] = L'\0';
            if (const wchar_t* slash = std::wcsrchr(path, L'\\'))
                name = slash + 1;
        }
        header.moduleChars = static_cast<std::uint32_t>(std::min<std::size_t>(std::wcslen(name), thumbproto::kMaxModuleChars));
        if (transfer(true, &header, sizeof header))
            transfer(true, const_cast<wchar_t*>(name), header.moduleChars * sizeof(wchar_t));
    }
    ::TerminateProcess(::GetCurrentProcess(), code ? code : 1);
    return EXCEPTION_EXECUTE_HANDLER;
}

// For tests only (tst_commandicons): a made-up type whose "handler" crashes,
// or never comes back, named by WinShun's environment.
void testHandler(const std::wstring& path)
{
    const auto named = [](const wchar_t* variable) {
        wchar_t type[32] {};
        const DWORD n = ::GetEnvironmentVariableW(variable, type, static_cast<DWORD>(std::size(type)));
        return n > 0 && n < std::size(type) ? L'.' + std::wstring(type, n) : std::wstring();
    };
    static const std::wstring crash = named(L"WINSHUN_TEST_THUMBNAIL_CRASH");
    static const std::wstring hang = named(L"WINSHUN_TEST_THUMBNAIL_HANG");
    const auto is = [&](const std::wstring& type) {
        return !type.empty() && path.size() > type.size()
            && ::CompareStringOrdinal(path.c_str() + path.size() - type.size(), static_cast<int>(type.size()), type.c_str(),
                   static_cast<int>(type.size()), TRUE)
            == CSTR_EQUAL;
    };
    if (is(crash)) {
        volatile int* nowhere = reinterpret_cast<int*>(0x10);
        *nowhere = 1;
    }
    if (is(hang))
        ::Sleep(INFINITE);
}

// The thumbnail as Explorer shows it: the handler of its type makes it
// (Windows keeps it in its thumbnail cache then), at most `size` pixels on
// its longer side, unless the handler gives a larger one.
bool make(const std::wstring& path, std::uint32_t size, std::vector<std::uint32_t>& pixels, std::uint32_t& width,
    std::uint32_t& height)
{
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(::SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))))
        return false;
    HBITMAP bitmap = nullptr;
    const SIZE wanted {static_cast<LONG>(size), static_cast<LONG>(size)};
    if (FAILED(factory->GetImage(wanted, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT, &bitmap)) || !bitmap)
        return false;
    BITMAP bm {};
    bool ok = ::GetObjectW(bitmap, sizeof bm, &bm) && bm.bmWidth > 0 && bm.bmHeight > 0
        && static_cast<std::uint32_t>(bm.bmWidth) <= thumbproto::kMaxSide
        && static_cast<std::uint32_t>(bm.bmHeight) <= thumbproto::kMaxSide;
    if (ok) {
        width = static_cast<std::uint32_t>(bm.bmWidth);
        height = static_cast<std::uint32_t>(bm.bmHeight);
        pixels.resize(static_cast<std::size_t>(width) * height);
        BITMAPINFO info {};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = bm.bmWidth;
        info.bmiHeader.biHeight = -bm.bmHeight; // top-down
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        const HDC dc = ::GetDC(nullptr);
        ok = ::GetDIBits(dc, bitmap, 0, height, pixels.data(), &info, DIB_RGB_COLORS) == bm.bmHeight;
        ::ReleaseDC(nullptr, dc);
    }
    ::DeleteObject(bitmap);
    if (!ok)
        pixels.clear();
    return ok;
}

// PowerPoint normally saves a JPEG (sometimes PNG) in the OOXML package.
// Use the existing bounded ZIP reader and decode in the isolated thumbnail
// process. Never start Office or extract the archive to disk.
bool embeddedSlide(const std::wstring& path, std::vector<std::uint32_t>& pixels, std::uint32_t& width, std::uint32_t& height)
{
    const wchar_t* ext = std::wcsrchr(path.c_str(), L'.');
    if (!ext || (_wcsicmp(ext, L".pptx") && _wcsicmp(ext, L".pptm") && _wcsicmp(ext, L".ppsx") && _wcsicmp(ext, L".ppsm")))
        return false;
    constexpr std::size_t limit = 4 * 1024 * 1024;
    std::string bytes;
    const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER length {};
    if (::GetFileSizeEx(file, &length) && length.QuadPart > 0 && length.QuadPart <= 512LL * 1024 * 1024) {
        extract::HandleSource source(file, static_cast<std::uint64_t>(length.QuadPart));
        extract::Zip zip(source, limit);
        if (zip.ok()) {
            for (const char* name : {"docProps/thumbnail.jpeg", "docProps/thumbnail.jpg", "docProps/thumbnail.png"}) {
                if (const auto i = zip.find(name); i && !zip.encrypted(*i) && zip.readAll(*i, bytes, limit))
                    break;
                bytes.clear();
            }
        }
    }
    ::CloseHandle(file);
    if (bytes.empty())
        return false;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    UINT w = 0, h = 0;
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))
        || FAILED(factory->CreateStream(&stream))
        || FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size())))
        || FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))
        || FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h))
        || !w || !h || w > 2048 || h > 2048
        || FAILED(factory->CreateFormatConverter(&converter))
        || FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
            nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;
    pixels.resize(static_cast<std::size_t>(w) * h);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, w * h * 4, reinterpret_cast<BYTE*>(pixels.data()))))
        return false;
    width = w;
    height = h;
    return true;
}

struct Job {
    std::uint32_t id = 0;
    std::uint32_t size = 0;
    std::wstring path;
};

std::mutex g_jobsMutex;
std::condition_variable g_jobsReady;
std::deque<Job> g_jobs;

void work()
{
    // As WinShun's own threads that make icons: a single-threaded apartment.
    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        Job job;
        {
            std::unique_lock lock(g_jobsMutex);
            g_jobsReady.wait(lock, [] { return !g_jobs.empty(); });
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        // A handler may have put its own in place (a crash reporter's dialog, in a process no one sees).
        ::SetUnhandledExceptionFilter(crashed);
        t_request = job.id;
        testHandler(job.path);
        std::vector<std::uint32_t> pixels;
        thumbproto::Answer header;
        header.id = job.id;
        if (make(job.path, job.size, pixels, header.width, header.height)
            || embeddedSlide(job.path, pixels, header.width, header.height))
            header.status = thumbproto::Status::Ok;
        t_request = 0;
        if (!answer(header, pixels.data(), header.status == thumbproto::Status::Ok ? pixels.size() * sizeof pixels[0] : 0))
            ::TerminateProcess(::GetCurrentProcess(), 0); // WinShun is gone
    }
}

} // namespace

int serve(HANDLE pipe)
{
    g_pipe = pipe;
    ::SetUnhandledExceptionFilter(crashed);
    for (int i = 0; i < kWorkers; ++i)
        std::thread(work).detach();
    for (;;) {
        thumbproto::Request request;
        if (!transfer(false, &request, sizeof request) || request.magic != thumbproto::kRequestMagic || request.id == 0
            || request.size == 0 || request.size > thumbproto::kLargest || request.pathChars == 0
            || request.pathChars > thumbproto::kMaxPathChars)
            break;
        Job job {request.id, request.size, std::wstring(request.pathChars, L'\0')};
        if (!transfer(false, job.path.data(), job.path.size() * sizeof(wchar_t)))
            break;
        {
            const std::lock_guard lock(g_jobsMutex);
            g_jobs.push_back(std::move(job));
        }
        g_jobsReady.notify_one();
    }
    // WinShun is done with it: nothing waits for a handler still at work.
    ::TerminateProcess(::GetCurrentProcess(), 0);
    return 0;
}

} // namespace ws::thumbnails
