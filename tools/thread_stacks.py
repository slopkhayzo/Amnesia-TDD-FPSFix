"""Where the threads of a hung 32-bit process are: instruction pointer and the
return addresses found on each stack, mapped to modules (module+offset).

Usage: thread_stacks.py <pid> [--words 400]   (run from 64-bit Python)
"""
import ctypes
import ctypes.wintypes as wt
import sys

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)

TH32CS_SNAPTHREAD = 0x4
THREAD_ALL = 0x001F03FF
PROCESS_ALL = 0x001F0FFF
WOW64_CONTEXT_CONTROL = 0x00010001
WOW64_CONTEXT_INTEGER = 0x00010002


class THREADENTRY32(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ThreadID", wt.DWORD),
                ("th32OwnerProcessID", wt.DWORD), ("tpBasePri", wt.LONG),
                ("tpDeltaPri", wt.LONG), ("dwFlags", wt.DWORD)]


class WOW64_CONTEXT(ctypes.Structure):
    _fields_ = [("ContextFlags", wt.DWORD), ("Dr", wt.DWORD * 6), ("FloatSave", ctypes.c_byte * 112),
                ("SegGs", wt.DWORD), ("SegFs", wt.DWORD), ("SegEs", wt.DWORD), ("SegDs", wt.DWORD),
                ("Edi", wt.DWORD), ("Esi", wt.DWORD), ("Ebx", wt.DWORD), ("Edx", wt.DWORD),
                ("Ecx", wt.DWORD), ("Eax", wt.DWORD), ("Ebp", wt.DWORD), ("Eip", wt.DWORD),
                ("SegCs", wt.DWORD), ("EFlags", wt.DWORD), ("Esp", wt.DWORD), ("SegSs", wt.DWORD),
                ("ExtendedRegisters", ctypes.c_byte * 512)]


def modules(process):
    handles = (wt.HMODULE * 1024)()
    needed = wt.DWORD()
    psapi.EnumProcessModulesEx(process, handles, ctypes.sizeof(handles), ctypes.byref(needed), 1)  # 32-bit
    result = []
    for handle in handles[: needed.value // ctypes.sizeof(wt.HMODULE)]:
        name = ctypes.create_unicode_buffer(260)
        psapi.GetModuleBaseNameW(process, handle, name, 260)

        class INFO(ctypes.Structure):
            _fields_ = [("base", ctypes.c_void_p), ("size", wt.DWORD), ("entry", ctypes.c_void_p)]
        info = INFO()
        psapi.GetModuleInformation(process, handle, ctypes.byref(info), ctypes.sizeof(info))
        result.append((info.base or 0, info.size, name.value))
    return result


def describe(address, mods):
    for base, size, name in mods:
        if base <= address < base + size:
            return f"{name}+0x{address - base:X}"
    return None


def main(argv):
    pid = int(argv[1])
    words = int(argv[argv.index("--words") + 1]) if "--words" in argv else 400
    process = k32.OpenProcess(PROCESS_ALL, False, pid)
    mods = modules(process)
    snapshot = k32.CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)
    entry = THREADENTRY32()
    entry.dwSize = ctypes.sizeof(entry)
    ok = k32.Thread32First(snapshot, ctypes.byref(entry))
    while ok:
        if entry.th32OwnerProcessID == pid:
            thread = k32.OpenThread(THREAD_ALL, False, entry.th32ThreadID)
            k32.Wow64SuspendThread(thread)
            context = WOW64_CONTEXT()
            context.ContextFlags = WOW64_CONTEXT_CONTROL | WOW64_CONTEXT_INTEGER
            if k32.Wow64GetThreadContext(thread, ctypes.byref(context)):
                print(f"\n== thread {entry.th32ThreadID}: eip {describe(context.Eip, mods) or hex(context.Eip)}")
                stack = (wt.DWORD * words)()
                read = ctypes.c_size_t()
                k32.ReadProcessMemory(process, ctypes.c_void_p(context.Esp), stack,
                                      ctypes.sizeof(stack), ctypes.byref(read))
                shown = 0
                for value in stack[: read.value // 4]:
                    where = describe(value, mods)
                    if where and not where.startswith(("ntdll", "KERNELBASE", "kernel32", "wow64")):
                        print("   ", where)
                        shown += 1
                        if shown >= 14:
                            break
            k32.ResumeThread(thread)
            k32.CloseHandle(thread)
        ok = k32.Thread32Next(snapshot, ctypes.byref(entry))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
