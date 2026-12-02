#include "frame_trace.h"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>

namespace atdd::frame_trace {
namespace {

struct Row {
    std::uint64_t frame = 0;
    std::uint64_t sessionTick = 0;
    std::int64_t onDrawBegin = 0;
    std::int64_t onDrawEnd = 0;
    std::int64_t renderBegin = 0;
    std::int64_t renderEnd = 0;
    std::int64_t postRenderEnd = 0;
    std::int64_t swapBegin = 0;
    std::int64_t swapEnd = 0;
    std::uint32_t ticksBefore = 0;     // ticks in this frame's pass, before OnDraw
    std::int64_t tickTime = 0;         // QPC counts spent in those ticks
    std::uint32_t ticksBeforeSwap = 0; // ticks between render end and the swap
    std::int64_t tickTimeBeforeSwap = 0;
    bool earlySwap = false;
    ClockInfo clock{};
    std::int64_t fenceWait = 0;  // render thread, QPC counts
    std::int64_t queryWait = 0;
    std::uint32_t queryReads = 0;
};

constexpr std::size_t kCapacity = 8192; // about 20 s at 400 FPS
std::array<Row, kCapacity> g_ring{};
std::atomic<std::uint64_t> g_head{0}; // written by the main thread
std::atomic<std::uint64_t> g_tail{0}; // written by the writer
std::atomic<std::uint64_t> g_dropped{0};
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_stop{false};
HANDLE g_thread = nullptr;
HANDLE g_file = INVALID_HANDLE_VALUE;
double g_qpcToMs = 0.0;

// Main-thread state.
Row g_pending{};        // the last rendered frame, until its swap
bool g_pendingValid = false;
Row g_next{};           // the frame being built in this pass
std::uint64_t g_frame = 0;
bool g_inTick = false;
std::int64_t g_tickStart = 0;
std::uint64_t g_sessionTick = 0;

std::int64_t Now() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

void Push(const Row& row) noexcept {
    const std::uint64_t head = g_head.load(std::memory_order_relaxed);
    if (head - g_tail.load(std::memory_order_acquire) >= kCapacity) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_ring[head % kCapacity] = row;
    g_head.store(head + 1, std::memory_order_release);
}

void FinishPending() noexcept {
    if (g_pendingValid) {
        Push(g_pending);
        g_pendingValid = false;
    }
}

double Ms(const std::int64_t counts) noexcept {
    return counts == 0 ? 0.0 : static_cast<double>(counts) * g_qpcToMs;
}

void WriteText(const std::string& text) {
    DWORD written = 0;
    WriteFile(g_file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

void Drain() {
    std::string out;
    char line[640];
    std::uint64_t tail = g_tail.load(std::memory_order_relaxed);
    const std::uint64_t head = g_head.load(std::memory_order_acquire);
    while (tail < head) {
        const Row& row = g_ring[tail % kCapacity];
        // Times are QPC milliseconds; durations are milliseconds.
        std::snprintf(line, sizeof(line),
            "%llu,%llu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%u,%.4f,%u,%.4f,%d,%d,%llu,%llu,%llu,"
            "%.5f,%.5f,%.5f,%.4f,%u,%.4f,%.4f,%u\n",
            static_cast<unsigned long long>(row.frame),
            static_cast<unsigned long long>(row.sessionTick),
            Ms(row.onDrawBegin), Ms(row.onDrawEnd), Ms(row.renderBegin), Ms(row.renderEnd),
            Ms(row.postRenderEnd), Ms(row.swapBegin), Ms(row.swapEnd),
            row.ticksBefore, Ms(row.tickTime), row.ticksBeforeSwap, Ms(row.tickTimeBeforeSwap),
            row.earlySwap ? 1 : 0, row.clock.valid ? 1 : 0,
            static_cast<unsigned long long>(row.clock.currentSerial),
            static_cast<unsigned long long>(row.clock.olderSerial),
            static_cast<unsigned long long>(row.clock.newerSerial),
            row.clock.alpha, row.clock.rawAlpha, row.clock.delayTicks,
            row.clock.valid ? row.clock.contentQpcMs : 0.0, row.clock.sampleKind,
            static_cast<double>(row.fenceWait) * g_qpcToMs,
            static_cast<double>(row.queryWait) * g_qpcToMs, row.queryReads);
        out += line;
        ++tail;
        if (out.size() > 60000) {
            g_tail.store(tail, std::memory_order_release);
            WriteText(out);
            out.clear();
        }
    }
    g_tail.store(tail, std::memory_order_release);
    if (!out.empty()) {
        WriteText(out);
    }
}

DWORD WINAPI Writer(void*) {
    while (!g_stop.load(std::memory_order_acquire)) {
        Sleep(250);
        Drain();
    }
    Drain();
    return 0;
}

} // namespace

bool Initialize(const std::wstring& path, const std::int64_t qpcFrequency,
                std::wstring& error) {
    if (qpcFrequency <= 0) {
        error = L"Frame trace: invalid QPC frequency";
        return false;
    }
    g_qpcToMs = 1000.0 / static_cast<double>(qpcFrequency);
    g_file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) {
        error = L"Frame trace: cannot create " + path + L" (Win32 error " +
                std::to_wstring(GetLastError()) + L")";
        return false;
    }
    WriteText("frame,session_tick,ondraw_begin,ondraw_end,render_begin,render_end,"
              "postrender_end,swap_begin,swap_end,ticks_before,tick_ms,ticks_before_swap,"
              "tick_ms_before_swap,early_swap,clock_valid,current_serial,older_serial,"
              "newer_serial,alpha,raw_alpha,delay_ticks,content_ms,sample_kind,fence_ms,"
              "query_ms,query_reads\n");
    g_thread = CreateThread(nullptr, 0, &Writer, nullptr, 0, nullptr);
    if (g_thread == nullptr) {
        error = L"Frame trace: cannot start the writer thread";
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
        return false;
    }
    g_enabled.store(true, std::memory_order_release);
    return true;
}

bool Enabled() noexcept {
    return g_enabled.load(std::memory_order_relaxed);
}

void TickBegin() noexcept {
    if (!Enabled()) return;
    g_inTick = true;
    g_tickStart = Now();
}

void TickEnd() noexcept {
    if (!Enabled() || !g_inTick) return;
    g_inTick = false;
    const std::int64_t duration = Now() - g_tickStart;
    ++g_next.ticksBefore;
    g_next.tickTime += duration;
    if (g_pendingValid && g_pending.swapEnd == 0) {
        ++g_pending.ticksBeforeSwap;
        g_pending.tickTimeBeforeSwap += duration;
    }
}

void OnDrawBegin() noexcept {
    if (!Enabled()) return;
    // A frame whose swap never came (render-once paths) is written as is.
    FinishPending();
    g_next.onDrawBegin = Now();
}

void OnDrawEnd() noexcept {
    if (!Enabled()) return;
    g_next.onDrawEnd = Now();
}

void RenderBegin(const ClockInfo& clock, const std::int64_t entryQpc) noexcept {
    if (!Enabled()) return;
    g_next.renderBegin = entryQpc;
    g_next.clock = clock;
}

void RenderEnd() noexcept {
    if (!Enabled()) return;
    g_next.renderEnd = Now();
}

void PostRenderEnd() noexcept {
    if (!Enabled() || g_next.renderBegin == 0) return;
    g_next.postRenderEnd = Now();
    g_next.frame = ++g_frame;
    g_next.sessionTick = g_sessionTick;
    FinishPending();
    g_pending = g_next;
    g_pendingValid = true;
    g_next = Row{};
}

void SwapBegin() noexcept {
    if (!Enabled() || g_inTick || !g_pendingValid) return;
    g_pending.swapBegin = Now();
}

void SwapEnd(const bool early) noexcept {
    if (!Enabled() || g_inTick || !g_pendingValid || g_pending.swapBegin == 0) return;
    g_pending.swapEnd = Now();
    g_pending.earlySwap = early;
    FinishPending();
}

void SwapAt(const std::int64_t beginQpc, const std::int64_t endQpc, const bool early) noexcept {
    if (!Enabled() || !g_pendingValid) return;
    g_pending.swapBegin = beginQpc;
    g_pending.swapEnd = endQpc;
    g_pending.earlySwap = early;
    FinishPending();
}

void PendingRenderEnd(const std::int64_t endQpc) noexcept {
    if (!Enabled() || !g_pendingValid) return;
    g_pending.renderEnd = endQpc;
}

void PendingRenderWaits(const std::int64_t fenceQpc, const std::int64_t queryQpc,
                        const std::uint32_t queryReads) noexcept {
    if (!Enabled() || !g_pendingValid) return;
    g_pending.fenceWait = fenceQpc;
    g_pending.queryWait = queryQpc;
    g_pending.queryReads = queryReads;
}

void SetSessionTick(const std::uint64_t tick) noexcept {
    g_sessionTick = tick;
}

bool PendingFrameClock(ClockInfo& clock) noexcept {
    if (!Enabled() || !g_pendingValid) return false;
    clock = g_pending.clock;
    return true;
}

void Shutdown() noexcept {
    if (!g_enabled.exchange(false)) return;
    g_stop.store(true, std::memory_order_release);
    if (g_thread != nullptr) {
        WaitForSingleObject(g_thread, 2000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (g_file != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_file);
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
}

} // namespace atdd::frame_trace
