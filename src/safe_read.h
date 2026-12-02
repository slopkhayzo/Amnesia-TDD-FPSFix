#pragma once

// Cheap readability probe for game memory the plugin reads every tick.
// VirtualQuery costs a system call and takes the process's address-space lock
// (contended by the render thread's driver allocations); with a few hundred
// checks per tick that was 0.4-1.5 ms of every tick. The probe touches each
// page of the range under SEH instead: free when the memory is readable, and
// the same answer (unmapped, decommitted or no-access memory fails). Neither
// detects freed heap blocks that are still committed.

#include <cstddef>

namespace atdd::safe_read {

// True when every byte of [address, address + bytes) can be read now.
[[nodiscard]] bool IsReadable(const void* address, std::size_t bytes) noexcept;
// True while the calling thread is inside a probe (the crash reporter ignores
// the access violations a probe catches).
[[nodiscard]] bool Probing() noexcept;

} // namespace atdd::safe_read
