#include "rtti.h"

#include <cstdint>
#include <cstring>
#include <string>

namespace atdd::rtti {
namespace {

struct Image {
    const std::uint8_t* base = nullptr;
    std::size_t size = 0;
    std::uintptr_t textBegin = 0;
    std::uintptr_t textEnd = 0;
};

bool Describe(const HMODULE module, Image& image) {
    const auto* base = reinterpret_cast<const std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (base == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    image.base = base;
    image.size = nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned int index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (std::memcmp(section[index].Name, ".text", 5) == 0) {
            image.textBegin = reinterpret_cast<std::uintptr_t>(base) +
                              section[index].VirtualAddress;
            image.textEnd = image.textBegin + section[index].Misc.VirtualSize;
        }
    }
    return image.textBegin != 0;
}

// Calls fn(begin, end) for each committed, readable region of the image.
template <typename Fn>
void ForEachReadableRegion(const Image& image, Fn&& fn) {
    std::size_t offset = 0;
    while (offset < image.size) {
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(image.base + offset, &memory, sizeof(memory)) != sizeof(memory)) {
            return;
        }
        const auto regionBegin = static_cast<std::size_t>(
            static_cast<const std::uint8_t*>(memory.BaseAddress) - image.base);
        std::size_t regionEnd = regionBegin + memory.RegionSize;
        if (regionEnd > image.size) regionEnd = image.size;
        if (memory.State == MEM_COMMIT &&
            (memory.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
            fn(offset, regionEnd);
        }
        offset = regionEnd;
    }
}

// Calls fn(offset) for every 4-byte-aligned dword of the image equal to value.
template <typename Fn>
void ForEachDword(const Image& image, const std::uint32_t value, Fn&& fn) {
    ForEachReadableRegion(image, [&](const std::size_t begin, const std::size_t end) {
        for (std::size_t at = (begin + 3U) & ~std::size_t{3}; at + 4 <= end; at += 4) {
            std::uint32_t current = 0;
            std::memcpy(&current, image.base + at, 4);
            if (current == value) {
                fn(at);
            }
        }
    });
}

} // namespace

void* const* FindVtable(const HMODULE module, const char* className, std::wstring& error,
                        const std::uint32_t subobjectOffset) {
    Image image{};
    if (!Describe(module, image)) {
        error = L"RTTI: invalid module";
        return nullptr;
    }
    const std::string decorated = std::string(".?AV") + className + "@@";

    // TypeDescriptor: vfptr, spare, then the decorated name (byte-aligned search).
    std::size_t nameOffset = 0;
    unsigned int names = 0;
    const std::size_t needle = decorated.size() + 1; // with the terminator
    ForEachReadableRegion(image, [&](const std::size_t begin, const std::size_t end) {
        for (std::size_t at = begin < 8 ? 8 : begin; at + needle <= end; ++at) {
            if (image.base[at] == '.' &&
                std::memcmp(image.base + at, decorated.c_str(), needle) == 0) {
                nameOffset = at;
                ++names;
            }
        }
    });
    if (names != 1) {
        error = L"RTTI: expected one type descriptor, found " + std::to_wstring(names);
        return nullptr;
    }
    const auto typeDescriptor =
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(image.base) + nameOffset - 8);

    // CompleteObjectLocator: signature 0, offset, cdOffset, pTypeDescriptor, ...
    std::uint32_t locator = 0;
    unsigned int locators = 0;
    ForEachDword(image, typeDescriptor, [&](const std::size_t at) {
        if (at < 12) return;
        std::uint32_t header[3]{};
        std::memcpy(header, image.base + at - 12, sizeof(header));
        if (header[0] == 0 && header[1] == subobjectOffset) {
            locator = static_cast<std::uint32_t>(
                reinterpret_cast<std::uintptr_t>(image.base) + at - 12);
            ++locators;
        }
    });
    if (locators != 1) {
        error = L"RTTI: expected one object locator at offset " +
                std::to_wstring(subobjectOffset) + L", found " +
                std::to_wstring(locators);
        return nullptr;
    }

    void* const* vtable = nullptr;
    unsigned int vtables = 0;
    ForEachDword(image, locator, [&](const std::size_t at) {
        if (at + 8 > image.size) return;
        std::uint32_t first = 0;
        std::memcpy(&first, image.base + at + 4, 4);
        // The first slot may already be redirected to a plugin thunk.
        MEMORY_BASIC_INFORMATION target{};
        const bool executable =
            (first >= image.textBegin && first < image.textEnd) ||
            (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(first)),
                          &target, sizeof(target)) == sizeof(target) &&
             target.State == MEM_COMMIT &&
             (target.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                PAGE_EXECUTE_WRITECOPY)) != 0);
        if (executable) {
            vtable = reinterpret_cast<void* const*>(image.base + at + 4);
            ++vtables;
        }
    });
    if (vtables != 1) {
        error = L"RTTI: expected one vftable, found " + std::to_wstring(vtables);
        return nullptr;
    }
    return vtable;
}

} // namespace atdd::rtti
