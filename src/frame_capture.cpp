#include "frame_capture.h"

#include "logger.h"

#include <Windows.h>

#include <cstdio>
#include <string>
#include <vector>

namespace atdd::frame_capture {
namespace {

using GlReadPixels = void(__stdcall*)(int, int, int, int, unsigned int, unsigned int, void*);
using GlReadBuffer = void(__stdcall*)(unsigned int);
using GlGetIntegerv = void(__stdcall*)(unsigned int, int*);
using GlPixelStorei = void(__stdcall*)(unsigned int, int);
using SdlGetWindowSize = void(__cdecl*)(void*, int*, int*);

constexpr unsigned int kGlBack = 0x0405;
constexpr unsigned int kGlReadBuffer = 0x0C02;
constexpr unsigned int kGlPackAlignment = 0x0D05;
constexpr unsigned int kGlBgr = 0x80E0;
constexpr unsigned int kGlUnsignedByte = 0x1401;
constexpr unsigned int kGlPixelPackBufferBinding = 0x88ED;
constexpr unsigned int kGlFramebufferBinding = 0x8CA6;

std::wstring g_directory;
std::uint64_t g_startTick = 0;
unsigned int g_frames = 0;
unsigned int g_captured = 0;
unsigned int g_everyTicks = 0; // 0: consecutive frames
bool g_armed = false;
HANDLE g_index = INVALID_HANDLE_VALUE;
std::vector<std::uint8_t> g_pixels;

GlReadPixels g_glReadPixels = nullptr;
GlReadBuffer g_glReadBuffer = nullptr;
GlGetIntegerv g_glGetIntegerv = nullptr;
GlPixelStorei g_glPixelStorei = nullptr;
SdlGetWindowSize g_sdlGetWindowSize = nullptr;

void WriteAll(const HANDLE file, const void* data, const DWORD size) {
    DWORD written = 0;
    WriteFile(file, data, size, &written, nullptr);
}

bool WriteBmp(const std::wstring& path, const int width, const int height, const int stride) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BITMAPFILEHEADER header{};
    BITMAPINFOHEADER info{};
    info.biSize = sizeof(info);
    info.biWidth = width;
    info.biHeight = height; // bottom-up, as glReadPixels returns it
    info.biPlanes = 1;
    info.biBitCount = 24;
    info.biCompression = BI_RGB;
    info.biSizeImage = static_cast<DWORD>(stride * height);
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(header) + sizeof(info);
    header.bfSize = header.bfOffBits + info.biSizeImage;
    WriteAll(file, &header, sizeof(header));
    WriteAll(file, &info, sizeof(info));
    WriteAll(file, g_pixels.data(), info.biSizeImage);
    CloseHandle(file);
    return true;
}

void Disarm(const wchar_t* why) {
    g_armed = false;
    if (g_index != INVALID_HANDLE_VALUE) {
        CloseHandle(g_index);
        g_index = INVALID_HANDLE_VALUE;
    }
    g_pixels.clear();
    g_pixels.shrink_to_fit();
    log::Write(log::Level::info, L"Frame capture: " + std::to_wstring(g_captured) +
                                     L" frames saved (" + why + L") in " + g_directory);
}

} // namespace

bool Configure(const std::wstring& directory, const std::uint64_t startTick,
               const unsigned int frames, const unsigned int everyTicks,
               std::wstring& error) {
    const HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    const HMODULE sdl = GetModuleHandleW(L"SDL2.dll");
    if (gl == nullptr || sdl == nullptr) {
        error = L"Frame capture: opengl32.dll or SDL2.dll is not loaded";
        return false;
    }
    g_glReadPixels = reinterpret_cast<GlReadPixels>(GetProcAddress(gl, "glReadPixels"));
    g_glReadBuffer = reinterpret_cast<GlReadBuffer>(GetProcAddress(gl, "glReadBuffer"));
    g_glGetIntegerv = reinterpret_cast<GlGetIntegerv>(GetProcAddress(gl, "glGetIntegerv"));
    g_glPixelStorei = reinterpret_cast<GlPixelStorei>(GetProcAddress(gl, "glPixelStorei"));
    g_sdlGetWindowSize =
        reinterpret_cast<SdlGetWindowSize>(GetProcAddress(sdl, "SDL_GetWindowSize"));
    if (g_glReadPixels == nullptr || g_glReadBuffer == nullptr || g_glGetIntegerv == nullptr ||
        g_glPixelStorei == nullptr || g_sdlGetWindowSize == nullptr) {
        error = L"Frame capture: a GL or SDL entry point is missing";
        return false;
    }
    g_directory = directory;
    CreateDirectoryW(directory.c_str(), nullptr);
    g_index = CreateFileW((directory + L"\\captures.csv").c_str(), GENERIC_WRITE,
                          FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                          nullptr);
    if (g_index == INVALID_HANDLE_VALUE) {
        error = L"Frame capture: cannot create captures.csv in " + directory;
        return false;
    }
    const char header[] =
        "index,file,qpc_ms,session_tick,tick_serial,older_serial,newer_serial,alpha,clock_valid\n";
    WriteAll(g_index, header, sizeof(header) - 1);
    g_startTick = startTick;
    g_frames = frames;
    g_everyTicks = everyTicks;
    g_armed = true;
    return true;
}

bool Armed() noexcept {
    return g_armed;
}

void BeforePresent(void* sdlWindow, const FrameInfo& info) noexcept {
    if (!g_armed || sdlWindow == nullptr || info.sessionTick < g_startTick) return;

    int framebuffer = 0;
    int packBuffer = 0;
    g_glGetIntegerv(kGlFramebufferBinding, &framebuffer);
    g_glGetIntegerv(kGlPixelPackBufferBinding, &packBuffer);
    if (framebuffer != 0 || packBuffer != 0) {
        return; // not the default framebuffer at present time; skip this frame
    }
    int width = 0;
    int height = 0;
    g_sdlGetWindowSize(sdlWindow, &width, &height);
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192) {
        Disarm(L"invalid window size");
        return;
    }
    const int stride = (width * 3 + 3) & ~3;
    try {
        g_pixels.resize(static_cast<std::size_t>(stride) * static_cast<std::size_t>(height));
    } catch (...) {
        Disarm(L"out of memory");
        return;
    }

    int readBuffer = 0;
    int packAlignment = 4;
    g_glGetIntegerv(kGlReadBuffer, &readBuffer);
    g_glGetIntegerv(kGlPackAlignment, &packAlignment);
    g_glReadBuffer(kGlBack);
    g_glPixelStorei(kGlPackAlignment, 4);
    g_glReadPixels(0, 0, width, height, kGlBgr, kGlUnsignedByte, g_pixels.data());
    g_glPixelStorei(kGlPackAlignment, packAlignment);
    g_glReadBuffer(static_cast<unsigned int>(readBuffer));

    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    wchar_t name[64]{};
    std::swprintf(name, std::size(name), L"cap_%04u.bmp", g_captured);
    WriteBmp(g_directory + L"\\" + name, width, height, stride);

    char line[256];
    const int length = std::snprintf(
        line, sizeof(line), "%u,cap_%04u.bmp,%.4f,%llu,%llu,%llu,%llu,%.5f,%d\n", g_captured,
        g_captured, static_cast<double>(now.QuadPart) * 1000.0 /
                        static_cast<double>(frequency.QuadPart),
        static_cast<unsigned long long>(info.sessionTick),
        static_cast<unsigned long long>(info.tickSerial),
        static_cast<unsigned long long>(info.olderSerial),
        static_cast<unsigned long long>(info.newerSerial), info.alpha,
        info.clockValid ? 1 : 0);
    if (length > 0) WriteAll(g_index, line, static_cast<DWORD>(length));

    if (++g_captured >= g_frames) {
        Disarm(L"done");
    } else if (g_everyTicks > 0) {
        g_startTick = info.sessionTick + g_everyTicks;
    }
}

} // namespace atdd::frame_capture
