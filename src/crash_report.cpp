#include "crash_report.h"
#include "safe_read.h"

#include <TlHelp32.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace atdd::crash_report {
namespace {

HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_threads[2] = {nullptr, nullptr};
DWORD g_threadIds[2] = {0, 0};
std::atomic<bool> g_reported{false};
char g_line[512];
char g_entry[160];
void (*g_extra)(char*, unsigned int) noexcept = nullptr;
wchar_t g_moduleName[MAX_PATH];

void Write(const char* text) noexcept {
    if (g_file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(g_file, text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
}

bool IsExecutable(const std::uintptr_t address) noexcept {
    MEMORY_BASIC_INFORMATION memory{};
    return VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) ==
               sizeof(memory) &&
           memory.State == MEM_COMMIT &&
           (memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                              PAGE_EXECUTE_WRITECOPY)) != 0;
}

// " module+0xOFFSET" into g_entry; false when the address is not code.
bool Describe(const std::uintptr_t address) noexcept {
    if (!IsExecutable(address)) return false;
    HMODULE owner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &owner) ||
        GetModuleFileNameW(owner, g_moduleName, MAX_PATH) == 0) {
        std::snprintf(g_entry, sizeof(g_entry), " ?0x%08IX", address);
        return true;
    }
    const wchar_t* leaf = wcsrchr(g_moduleName, L'\\');
    leaf = leaf != nullptr ? leaf + 1 : g_moduleName;
    std::snprintf(g_entry, sizeof(g_entry), " %ls+0x%IX", leaf,
                  address - reinterpret_cast<std::uintptr_t>(owner));
    return true;
}

void WriteStack(const char* title, const CONTEXT& context) noexcept {
    std::snprintf(g_line, sizeof(g_line), "== %s\r\neip", title);
    Write(g_line);
    if (Describe(context.Eip)) Write(g_entry);
    Write("\r\nstack:");
    unsigned int found = 0;
    for (std::uintptr_t at = context.Esp; found < 64 && at < context.Esp + 0x10000; at += 4) {
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<const void*>(at), &memory, sizeof(memory)) !=
                sizeof(memory) ||
            memory.State != MEM_COMMIT) {
            break;
        }
        if (Describe(*reinterpret_cast<const std::uintptr_t*>(at))) {
            Write(g_entry);
            ++found;
        }
    }
    Write("\r\n");
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code != 0xC0000374 && code != 0xC0000005 && code != 0xC0000409 && code != 0xC000041D) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // A readability probe catches its own faults (safe_read.h).
    if (code == 0xC0000005 && safe_read::Probing()) return EXCEPTION_CONTINUE_SEARCH;
    if (g_reported.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD self = GetCurrentThreadId();
    int selfIndex = -1;
    for (int index = 0; index < 2; ++index) {
        if (g_threadIds[index] == self) selfIndex = index;
    }
    std::snprintf(g_line, sizeof(g_line),
                  "exception 0x%08lX at 0x%p on thread %lu (%s); info %IX %IX\r\n", code,
                  info->ExceptionRecord->ExceptionAddress, self,
                  selfIndex == 0 ? "main" : selfIndex == 1 ? "render" : "other",
                  info->ExceptionRecord->NumberParameters > 0
                      ? info->ExceptionRecord->ExceptionInformation[0]
                      : 0,
                  info->ExceptionRecord->NumberParameters > 1
                      ? info->ExceptionRecord->ExceptionInformation[1]
                      : 0);
    Write(g_line);
    if (g_extra != nullptr) {
        g_line[0] = 0;
        g_extra(g_line, sizeof(g_line));
        Write(g_line);
        Write("\r\n");
    }
    WriteStack("faulting thread", *info->ContextRecord);
    for (int index = 0; index < 2; ++index) {
        if (index == selfIndex || g_threads[index] == nullptr) continue;
        if (SuspendThread(g_threads[index]) == static_cast<DWORD>(-1)) continue;
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_threads[index], &context)) {
            WriteStack(index == 0 ? "main thread" : "render thread", context);
        }
        ResumeThread(g_threads[index]);
    }
    FlushFileBuffers(g_file);
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void ReportAllThreads(const char* reason) noexcept {
    if (g_file == INVALID_HANDLE_VALUE) return;
    const DWORD self = GetCurrentThreadId();
    std::snprintf(g_line, sizeof(g_line), "== all threads: %s (from thread %lu)\r\n", reason,
                  self);
    Write(g_line);
    if (g_extra != nullptr) {
        g_line[0] = 0;
        g_extra(g_line, sizeof(g_line));
        Write(g_line);
        Write("\r\n");
    }
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot, &entry); more;
         more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == self) {
            continue;
        }
        const HANDLE thread =
            OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, entry.th32ThreadID);
        if (thread == nullptr) continue;
        if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(thread, &context)) {
                const char* role = entry.th32ThreadID == g_threadIds[0]   ? " (main)"
                                   : entry.th32ThreadID == g_threadIds[1] ? " (render)"
                                                                          : "";
                char title[64];
                std::snprintf(title, sizeof(title), "thread %lu%s", entry.th32ThreadID, role);
                WriteStack(title, context);
            }
            ResumeThread(thread);
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    FlushFileBuffers(g_file);
}

void ReportNow(const char* reason) noexcept {
    if (g_reported.exchange(true)) return;
    const DWORD self = GetCurrentThreadId();
    int selfIndex = -1;
    for (int index = 0; index < 2; ++index) {
        if (g_threadIds[index] == self) selfIndex = index;
    }
    // Stop the other thread first, so its stack still shows where it is.
    int other = -1;
    for (int index = 0; index < 2; ++index) {
        if (index != selfIndex && g_threads[index] != nullptr &&
            SuspendThread(g_threads[index]) != static_cast<DWORD>(-1)) {
            other = index;
        }
    }
    CONTEXT context{};
    RtlCaptureContext(&context);
    std::snprintf(g_line, sizeof(g_line), "report: %s on thread %lu (%s)\r\n", reason, self,
                  selfIndex == 0 ? "main" : selfIndex == 1 ? "render" : "other");
    Write(g_line);
    if (g_extra != nullptr) {
        g_line[0] = 0;
        g_extra(g_line, sizeof(g_line));
        Write(g_line);
        Write("\r\n");
    }
    WriteStack("reporting thread", context);
    if (other >= 0) {
        CONTEXT otherContext{};
        otherContext.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_threads[other], &otherContext)) {
            WriteStack(other == 0 ? "main thread" : "render thread", otherContext);
        }
        ResumeThread(g_threads[other]);
    }
    FlushFileBuffers(g_file);
}

void Install(const std::wstring& path) noexcept {
    if (g_file != INVALID_HANDLE_VALUE) return;
    g_file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) return;
    AddVectoredExceptionHandler(1, &Handler);
}

namespace {
std::atomic<std::uint32_t> g_heartbeats{0};

// A hang anywhere (not only in the render-thread wait): no frame for 12 s
// (longer than a load) writes every thread's stack, up to three times.
DWORD WINAPI WatchdogLoop(void*) {
    std::uint32_t last = 0;
    unsigned int quietSeconds = 0;
    unsigned int reports = 0;
    for (;;) {
        Sleep(1000);
        const std::uint32_t now = g_heartbeats.load(std::memory_order_relaxed);
        if (now == 0 || now != last) {
            last = now;
            quietSeconds = 0;
            continue;
        }
        if (++quietSeconds == 12 && reports < 3) {
            ++reports;
            ReportAllThreads("no frame drawn for 12 s");
        }
    }
}
} // namespace

void Heartbeat() noexcept {
    static bool started = false;
    if (!started && g_file != INVALID_HANDLE_VALUE) {
        started = true;
        if (HANDLE thread = CreateThread(nullptr, 0, &WatchdogLoop, nullptr, 0, nullptr)) {
            SetThreadDescription(thread, L"AmnesiaTDD.FPSFix watchdog");
            CloseHandle(thread);
        }
    }
    g_heartbeats.fetch_add(1, std::memory_order_relaxed);
}

void SetThread(const int index, const HANDLE thread) noexcept {
    if (index < 0 || index > 1 || thread == nullptr) return;
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &copy,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                         FALSE, 0)) {
        return;
    }
    g_threadIds[index] = GetThreadId(copy);
    g_threads[index] = copy;
}

void SetExtra(void (*fn)(char* buffer, unsigned int size) noexcept) noexcept {
    g_extra = fn;
}

void SetCurrentThread(const int index) noexcept {
    SetThread(index, GetCurrentThread());
}

} // namespace atdd::crash_report
