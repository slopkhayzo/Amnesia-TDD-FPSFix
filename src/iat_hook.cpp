#include "iat_hook.h"

#include <cstdint>
#include <cstring>

namespace atdd::iat {

void** FindSlot(const HMODULE module, const char* importName, std::wstring& error) {
    const auto* base = reinterpret_cast<const std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (base == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        error = L"IAT: invalid module";
        return nullptr;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    const std::size_t imageSize = nt->OptionalHeader.SizeOfImage;
    if (directory.VirtualAddress == 0 || directory.VirtualAddress >= imageSize) {
        error = L"IAT: no import directory";
        return nullptr;
    }

    void** match = nullptr;
    unsigned int matches = 0;
    for (const auto* descriptor =
             reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         descriptor->Name != 0; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0 || descriptor->FirstThunk == 0 ||
            descriptor->OriginalFirstThunk >= imageSize || descriptor->FirstThunk >= imageSize) {
            continue;
        }
        const auto* names =
            reinterpret_cast<const IMAGE_THUNK_DATA32*>(base + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA32*>(
            const_cast<std::uint8_t*>(base) + descriptor->FirstThunk);
        for (std::size_t index = 0; names[index].u1.AddressOfData != 0; ++index) {
            if (IMAGE_SNAP_BY_ORDINAL32(names[index].u1.Ordinal) ||
                names[index].u1.AddressOfData >= imageSize) {
                continue;
            }
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                base + names[index].u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(byName->Name), importName) == 0) {
                match = reinterpret_cast<void**>(&slots[index].u1.Function);
                ++matches;
            }
        }
    }
    if (matches != 1) {
        error = L"IAT: expected one import slot, found " + std::to_wstring(matches);
        return nullptr;
    }
    return match;
}

bool Patch(void** const slot, void* const replacement, void** const original,
           std::wstring& error) {
    if (slot == nullptr || replacement == nullptr) {
        error = L"IAT: nothing to patch";
        return false;
    }
    DWORD oldProtect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        error = L"IAT: VirtualProtect failed with " + std::to_wstring(GetLastError());
        return false;
    }
    void* previous = InterlockedExchangePointer(slot, replacement);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
    if (original != nullptr) {
        *original = previous;
    }
    return true;
}

} // namespace atdd::iat
