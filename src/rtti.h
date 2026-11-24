#pragma once

// MSVC x86 RTTI lookup in the game executable: class name -> primary vftable.

#include <Windows.h>

#include <string>

namespace atdd::rtti {

// The vftable of the complete object (offset 0) of ".?AV<className>@@".
// Fails unless exactly one exists and its first slots point into executable code.
[[nodiscard]] void* const* FindVtable(HMODULE module, const char* className,
                                      std::wstring& error);

} // namespace atdd::rtti
