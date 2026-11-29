#pragma once

// MSVC x86 RTTI lookup in the game executable: class name -> primary vftable.

#include <Windows.h>

#include <cstdint>
#include <string>

namespace atdd::rtti {

// The vftable of ".?AV<className>@@" for the base subobject at subobjectOffset
// (0: the primary vftable; with multiple inheritance a secondary base's
// virtuals live in the vftable at that base's offset).
// Fails unless exactly one exists and its first slots point into executable code.
[[nodiscard]] void* const* FindVtable(HMODULE module, const char* className,
                                      std::wstring& error, std::uint32_t subobjectOffset = 0);

} // namespace atdd::rtti
