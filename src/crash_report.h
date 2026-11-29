#pragma once

// Diagnostic: on a fatal exception (heap corruption, access violation, fast
// fail) writes the stacks of the main and render threads as module+offset
// return-address candidates into a file, without touching the heap (it may be
// the thing that is broken). Symbolize offline with the PDBs.

#include <Windows.h>

#include <string>

namespace atdd::crash_report {

// Opens the report file and registers a first vectored exception handler.
void Install(const std::wstring& path) noexcept;
// Thread handles to report (0 = main, 1 = render); the handle is duplicated.
void SetThread(int index, HANDLE thread) noexcept;
// Registers the calling thread under index.
void SetCurrentThread(int index) noexcept;
// Main thread, once per frame: starts and feeds the hang watchdog.
void Heartbeat() noexcept;
// Writes a report now (no exception): the calling thread's stack and the
// other registered thread's. Only the first report (of any kind) is written.
void ReportNow(const char* reason) noexcept;
// Appends every thread's stack of this process (except the caller's); for stalls.
void ReportAllThreads(const char* reason) noexcept;
// Extra state written into the report (must not allocate).
void SetExtra(void (*fn)(char* buffer, unsigned int size) noexcept) noexcept;

} // namespace atdd::crash_report
