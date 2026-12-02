#include "safe_read.h"

#include <Windows.h>

#include <cstdint>

namespace atdd::safe_read {
namespace {

thread_local int g_probing = 0;

// No C++ objects here: __try needs a frame without unwinding.
bool Touch(const volatile std::uint8_t* begin, const std::size_t bytes) noexcept {
    __try {
        std::uint8_t sink = 0;
        for (std::size_t offset = 0; offset < bytes; offset += 4096) sink ^= begin[offset];
        sink ^= begin[bytes - 1];
        (void)sink;
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                        GetExceptionCode() == EXCEPTION_GUARD_PAGE ||
                        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

} // namespace

bool IsReadable(const void* address, const std::size_t bytes) noexcept {
    if (address == nullptr || bytes == 0) return false;
    const auto begin = reinterpret_cast<std::uintptr_t>(address);
    if (begin + bytes < begin) return false; // wraps
    ++g_probing;
    const bool readable = Touch(static_cast<const volatile std::uint8_t*>(address), bytes);
    --g_probing;
    return readable;
}

bool Probing() noexcept {
    return g_probing != 0;
}

} // namespace atdd::safe_read
