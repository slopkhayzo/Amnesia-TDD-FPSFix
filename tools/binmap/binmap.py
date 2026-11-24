"""Offline helpers for mapping Amnesia.exe (PE32, x86) without Ghidra.

Usage:
  binmap.py strings  <exe> <needle> [...]       string xrefs and their functions
  binmap.py vtable   <exe> <class> [count]      RTTI vftable of an MSVC class
  binmap.py disasm   <exe> <rva> [count]        disassemble from an RVA
  binmap.py func     <exe> <rva>                function start containing an RVA
  binmap.py count    <exe> <hex bytes with ??>  matches of a signature in .text
  binmap.py calls    <exe> <rva> [count]        direct call targets of a function

RVAs are hexadecimal. Reads the file only; nothing is executed.
"""
from __future__ import annotations

import re
import struct
import sys

import capstone
import pefile


class Image:
    def __init__(self, path: str) -> None:
        self.pe = pefile.PE(path, fast_load=False)
        self.base = self.pe.OPTIONAL_HEADER.ImageBase
        self.data = self.pe.get_memory_mapped_image()
        self.text = next(s for s in self.pe.sections if s.Name.rstrip(b"\0") == b".text")
        self.text_start = self.text.VirtualAddress
        self.text_end = self.text.VirtualAddress + self.text.Misc_VirtualSize
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = False

    def u32(self, rva: int) -> int:
        return struct.unpack_from("<I", self.data, rva)[0]

    def va(self, rva: int) -> int:
        return self.base + rva

    def rva(self, va: int) -> int:
        return va - self.base

    def in_text(self, rva: int) -> bool:
        return self.text_start <= rva < self.text_end

    def find_all(self, needle: bytes, start: int = 0, end: int | None = None):
        end = len(self.data) if end is None else end
        pos = self.data.find(needle, start, end)
        while pos != -1:
            yield pos
            pos = self.data.find(needle, pos + 1, end)

    def xrefs_to(self, rva: int):
        """Code locations holding the absolute VA of rva as an imm32/disp32."""
        needle = struct.pack("<I", self.va(rva))
        for pos in self.find_all(needle, self.text_start, self.text_end):
            yield pos

    def function_start(self, rva: int) -> int:
        """Nearest plausible MSVC function start at or before rva."""
        pos = rva
        while pos > self.text_start:
            if self._after_boundary(pos) and (
                    bytes(self.data[pos:pos + 3]) == b"\x55\x8B\xEC" or
                    (pos % 16 == 0 and self.data[pos - 1] == 0xCC and self.data[pos] != 0xCC)):
                return pos
            pos -= 1
        return pos

    def _after_boundary(self, pos: int) -> bool:
        prev = self.data[pos - 1]
        return prev in (0xCC, 0xC3, 0x90) or (self.data[pos - 3] == 0xC2 and self.data[pos - 1] == 0x00)

    def disasm(self, rva: int, count: int = 40):
        code = bytes(self.data[rva:rva + count * 15])
        out = []
        for ins in self.md.disasm(code, self.va(rva)):
            out.append(ins)
            if len(out) >= count:
                break
        return out

    def function_end(self, start: int, limit: int = 0x4000) -> int:
        """End of the function: the next function start after start."""
        pos = start + 1
        while pos < min(start + limit, self.text_end):
            if self._after_boundary(pos) and (
                    bytes(self.data[pos:pos + 3]) == b"\x55\x8B\xEC" or
                    (pos % 16 == 0 and self.data[pos - 1] == 0xCC and self.data[pos] != 0xCC)):
                return pos
            pos += 1
        return pos

    def count_pattern(self, pattern: str):
        tokens = pattern.split()
        regex = b"".join(b"." if t == "??" else re.escape(bytes([int(t, 16)])) for t in tokens)
        text = bytes(self.data[self.text_start:self.text_end])
        return [self.text_start + m.start() for m in re.finditer(regex, text, re.DOTALL)]

    def rtti_vtable(self, class_name: str):
        name = f".?AV{class_name}@@".encode()
        results = []
        for pos in self.find_all(name):
            td = pos - 8  # TypeDescriptor: vfptr, spare, name
            td_va = struct.pack("<I", self.va(td))
            for col_ref in self.find_all(td_va):
                col = col_ref - 12  # CompleteObjectLocator: sig, offset, cdOffset, pTD, pCHD
                if self.u32(col) != 0:
                    continue
                offset = self.u32(col + 4)
                col_va = struct.pack("<I", self.va(col))
                for meta in self.find_all(col_va):
                    vtable = meta + 4
                    if self.in_text(self.rva(self.u32(vtable)) if self.u32(vtable) > self.base else 0):
                        results.append((offset, vtable))
        return results


def describe(img: Image, rva: int) -> str:
    return f"rva {rva:#08x} va {img.va(rva):#010x}"


def cmd_strings(img: Image, needles):
    for needle in needles:
        for encoding, raw in (("ascii", needle.encode()), ("utf16", needle.encode("utf-16-le"))):
            for pos in img.find_all(raw):
                print(f'STRING {encoding} "{needle}" at {describe(img, pos)}')
                for ref in img.xrefs_to(pos):
                    start = img.function_start(ref)
                    print(f"  xref {describe(img, ref)} in function {describe(img, start)}")


def cmd_vtable(img: Image, class_name: str, count: int):
    for offset, vtable in img.rtti_vtable(class_name):
        print(f"vftable {class_name} (offset {offset}) at {describe(img, vtable)}")
        for slot in range(count):
            target = img.u32(vtable + 4 * slot)
            if not (img.base <= target < img.base + len(img.data)) or not img.in_text(img.rva(target)):
                break
            print(f"  slot {slot:2d} (+{slot * 4:#04x}) -> {describe(img, img.rva(target))}")


def cmd_disasm(img: Image, rva: int, count: int):
    for ins in img.disasm(rva, count):
        raw = " ".join(f"{b:02X}" for b in ins.bytes)
        print(f"{ins.address - img.base:#08x}  {raw:<30} {ins.mnemonic} {ins.op_str}")


def cmd_calls(img: Image, rva: int, count: int):
    end = img.function_end(rva)
    code = bytes(img.data[rva:end])
    for ins in img.md.disasm(code, img.va(rva)):
        if ins.mnemonic == "call" and ins.op_str.startswith("0x"):
            print(f"{ins.address - img.base:#08x} call {int(ins.op_str, 16) - img.base:#08x}")
        if count and ins.address - img.base > rva + count:
            break


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    command, path = argv[1], argv[2]
    img = Image(path)
    if command == "strings":
        cmd_strings(img, argv[3:])
    elif command == "vtable":
        cmd_vtable(img, argv[3], int(argv[4]) if len(argv) > 4 else 32)
    elif command == "disasm":
        cmd_disasm(img, int(argv[3], 16), int(argv[4]) if len(argv) > 4 else 40)
    elif command == "func":
        rva = int(argv[3], 16)
        print(describe(img, img.function_start(rva)))
    elif command == "count":
        hits = img.count_pattern(argv[3])
        print(f"{len(hits)} match(es): " + ", ".join(f"{h:#08x}" for h in hits[:10]))
    elif command == "calls":
        cmd_calls(img, int(argv[3], 16), int(argv[4], 16) if len(argv) > 4 else 0)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
