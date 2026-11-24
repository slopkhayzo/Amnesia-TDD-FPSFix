#pragma once

// Import-address-table redirection for the game executable only. Unlike an
// inline hook on SDL2.dll, this leaves SDL's internal calls and other modules
// untouched.

#include <Windows.h>

#include <string>

namespace atdd::iat {

// The IAT slot of a named import, which must occur exactly once.
[[nodiscard]] void** FindSlot(HMODULE module, const char* importName, std::wstring& error);

// Swaps the slot's target; stores the previous target in original.
[[nodiscard]] bool Patch(void** slot, void* replacement, void** original, std::wstring& error);

} // namespace atdd::iat
