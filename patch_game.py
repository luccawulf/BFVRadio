#!/usr/bin/env python3
"""
Patch BF1942.exe or BfVietnam.exe so it loads one or more mod DLLs on startup,
via a code cave. Both are 32-bit Refractor builds at ImageBase 0x00400000 and
both import LoadLibraryA, so one patcher serves both.

Every executable leaves file-backed padding between .text's VirtualSize and its
SizeOfRawData. That region is mapped, executable and unused -- a textbook code
cave. How much there is varies a lot:

    BF1942.exe     1216 bytes at VA 0x008C2B40
    BfVietnam.exe   117 bytes

117 is tight but ample: the stub is 20 bytes for one DLL and a name is about a
dozen more. Nothing here assumes a size -- the cave is measured, the layout is
computed, and install refuses rather than overruns if it genuinely will not fit.

The patch is deliberately non-destructive: not one byte of existing code is
touched. We only

  1. write a loader stub + the DLL names into the padding, and
  2. repoint the PE header's AddressOfEntryPoint at the stub.

The stub preserves all registers and flags, calls the already-imported
LoadLibraryA once per DLL, and jumps to the original entry point:

    pushad
    pushfd
    push  offset "BF42Gauges.dll"
    call  dword ptr [LoadLibraryA IAT slot]
    push  offset "BF42Radio.dll"
    call  dword ptr [LoadLibraryA IAT slot]
    popfd
    popad
    jmp   original_entry_point

This is the same cave BF42Gauges uses, which is exactly why this script reads
the installed stub back before rewriting it: --add keeps whatever is already
listed and appends to it, so installing the radio does not evict the gauges.

Usually invoked through one of the per-game wrappers, which only set the
default executable and DLL:

    python patch_bf1942.py                          # BF1942.exe    <- BF42Radio.dll
    python patch_bfvietnam.py                       # BfVietnam.exe <- BFVRadio.dll

Both take the same options:

    --add BF42Radio.dll      keep whatever is already installed, add this
    --set A.dll B.dll        replace the whole list
    --list                   show what is installed
    --restore                back to the original entry point
    --exe PATH               point at an install elsewhere
"""

import argparse
import os
import shutil
import struct
import sys

CAVE_STRING_OFFSET = 0x40      # where the DLL names go inside the cave
BACKUP_SUFFIX = ".preradio.bak"


# ---------------------------------------------------------------- PE plumbing

class PE(object):
    def __init__(self, path):
        self.path = path
        self.data = bytearray(open(path, "rb").read())
        d = self.data
        if d[:2] != b"MZ":
            raise RuntimeError("not a PE file")
        self.e_lfanew = struct.unpack_from("<I", d, 0x3C)[0]
        if d[self.e_lfanew:self.e_lfanew + 4] != b"PE\0\0":
            raise RuntimeError("not a PE file")

        coff = self.e_lfanew + 4
        self.machine = struct.unpack_from("<H", d, coff)[0]
        nsec = struct.unpack_from("<H", d, coff + 2)[0]
        opt_size = struct.unpack_from("<H", d, coff + 16)[0]
        self.opt = coff + 20
        self.image_base = struct.unpack_from("<I", d, self.opt + 28)[0]
        self.ep_field = self.opt + 16
        self.sum_field = self.opt + 64
        self.dd = self.opt + 96

        self.sections = []
        for i in range(nsec):
            o = self.opt + opt_size + i * 40
            name = d[o:o + 8].rstrip(b"\0").decode("latin1")
            vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", d, o + 8)
            self.sections.append((name, vaddr, vsize, rawptr, rawsize))

    @property
    def entry_rva(self):
        return struct.unpack_from("<I", self.data, self.ep_field)[0]

    def set_entry_rva(self, rva):
        struct.pack_into("<I", self.data, self.ep_field, rva)

    def rva_to_off(self, rva):
        for name, vaddr, vsize, rawptr, rawsize in self.sections:
            if vaddr <= rva < vaddr + max(vsize, rawsize):
                return rawptr + (rva - vaddr)
        return None

    def cstr(self, off):
        end = self.data.index(b"\0", off)
        return self.data[off:end].decode("latin1")

    def find_cave(self):
        for name, vaddr, vsize, rawptr, rawsize in self.sections:
            if name != ".text":
                continue
            slack = rawsize - vsize if rawsize > vsize else 0
            if slack <= 0:
                raise RuntimeError(".text has no tail slack; no cave available")
            return {
                "rva": vaddr + vsize,
                "va": self.image_base + vaddr + vsize,
                "file_off": rawptr + vsize,
                "size": slack,
            }
        raise RuntimeError(".text section not found")

    def find_iat_slot(self, dll_name, func_name):
        imp_rva = struct.unpack_from("<I", self.data, self.dd + 8)[0]
        o = self.rva_to_off(imp_rva)
        while True:
            oft, _ts, _fw, name_rva, first_thunk = struct.unpack_from("<IIIII", self.data, o)
            if name_rva == 0:
                break
            dll = self.cstr(self.rva_to_off(name_rva))
            if dll.lower() == dll_name.lower():
                thunk = self.rva_to_off(oft or first_thunk)
                iat_rva = first_thunk
                while True:
                    val = struct.unpack_from("<I", self.data, thunk)[0]
                    if val == 0:
                        break
                    if not (val & 0x80000000):
                        if self.cstr(self.rva_to_off(val) + 2) == func_name:
                            return self.image_base + iat_rva
                    thunk += 4
                    iat_rva += 4
            o += 20
        raise RuntimeError("%s!%s not found in the import table" % (dll_name, func_name))

    def checksum(self):
        d = bytearray(self.data)
        struct.pack_into("<I", d, self.sum_field, 0)
        total = 0
        n = len(d) - (len(d) % 2)
        for i in range(0, n, 2):
            total += d[i] | (d[i + 1] << 8)
            total = (total & 0xFFFF) + (total >> 16)
        if len(d) % 2:
            total += d[-1]
            total = (total & 0xFFFF) + (total >> 16)
        total = (total & 0xFFFF) + (total >> 16)
        return (total + len(d)) & 0xFFFFFFFF

    def save(self):
        struct.pack_into("<I", self.data, self.sum_field, self.checksum())
        open(self.path, "wb").write(bytes(self.data))


# ---------------------------------------------------------------- the stub

def build_stub(cave_va, name_vas, loadlibrary_iat_va, original_ep_va):
    """pushad/pushfd, one LoadLibraryA per name, popfd/popad, jmp to the real EP."""
    stub = bytearray()
    stub += b"\x60"                                   # pushad
    stub += b"\x9C"                                   # pushfd
    for va in name_vas:
        stub += b"\x68" + struct.pack("<I", va)                       # push offset <name>
        stub += b"\xFF\x15" + struct.pack("<I", loadlibrary_iat_va)   # call [LoadLibraryA]
    stub += b"\x9D"                                   # popfd
    stub += b"\x61"                                   # popad

    next_va = cave_va + len(stub) + 5                 # jmp rel32 is relative to its end
    stub += b"\xE9" + struct.pack("<I", (original_ep_va - next_va) & 0xFFFFFFFF)
    return bytes(stub)


def read_stub(pe, cave):
    """Parse an installed stub. Returns (dll_names, original_ep_va) or None.

    Parsed rather than assumed: we must recover the *original* entry point from
    the existing jmp, or re-patching would point the game at our own stub and
    loop forever.
    """
    if pe.entry_rva != cave["rva"]:
        return None

    blob = bytes(pe.data[cave["file_off"]:cave["file_off"] + cave["size"]])
    if blob[:2] != b"\x60\x9C":
        raise RuntimeError("entry point is the cave but the stub is unrecognised")

    i = 2
    name_vas = []
    while blob[i] == 0x68:                            # push imm32
        name_vas.append(struct.unpack_from("<I", blob, i + 1)[0])
        i += 5
        if blob[i:i + 2] != b"\xFF\x15":              # call dword ptr [imm32]
            raise RuntimeError("stub: push at +%d is not followed by a call" % i)
        i += 6

    if blob[i:i + 2] != b"\x9D\x61":
        raise RuntimeError("stub: expected popfd/popad at +%d" % i)
    i += 2
    if blob[i] != 0xE9:
        raise RuntimeError("stub: expected jmp rel32 at +%d" % i)

    rel = struct.unpack_from("<i", blob, i + 1)[0]
    original_ep_va = cave["va"] + i + 5 + rel

    names = []
    for va in name_vas:
        off = pe.rva_to_off(va - pe.image_base)
        names.append(pe.cstr(off))
    return names, original_ep_va


# ---------------------------------------------------------------- operations

def install(exe_path, names, replace):
    pe = PE(exe_path)
    if pe.machine != 0x014C:
        raise RuntimeError("not a 32-bit x86 PE")

    cave = pe.find_cave()
    existing = read_stub(pe, cave)

    if existing is None:
        current, original_ep_va = [], pe.image_base + pe.entry_rva
    else:
        current, original_ep_va = existing

    if replace:
        final = list(names)
    else:
        final = list(current)
        for n in names:
            if not any(n.lower() == c.lower() for c in final):
                final.append(n)

    if not final:
        raise RuntimeError("nothing to load")

    # The stub is a fixed size once the DLL count is known: pushad+pushfd (2),
    # 11 per push/call pair, popfd+popad (2), jmp rel32 (5).
    stub_len = 2 + 11 * len(final) + 2 + 5
    names_len = sum(len(n) + 1 for n in final)

    # Names normally start at 0x40. That is not a requirement of the format --
    # it is so this patcher and BF42Gauges recognise each other's stubs in
    # BF1942's shared cave. Where the cave is too tight for that, pack the names
    # in directly behind the stub instead: BfVietnam.exe has 117 bytes of .text
    # slack against BF1942's 1216. read_stub recovers the addresses from the
    # push operands either way, so nothing downstream depends on the choice.
    string_offset = CAVE_STRING_OFFSET
    if string_offset + names_len > cave["size"]:
        string_offset = (stub_len + 7) & ~7
        print("  layout      : cave is tight (%d bytes), packing names at +0x%02X"
              % (cave["size"], string_offset))

    if string_offset < stub_len:
        raise RuntimeError("stub is %d bytes and would overlap the names at 0x%02X"
                           % (stub_len, string_offset))
    if string_offset + names_len > cave["size"]:
        raise RuntimeError("need %d bytes for %d DLL(s) but the cave is only %d"
                           % (string_offset + names_len, len(final), cave["size"]))

    blob = bytearray()
    name_vas = []
    for n in final:
        name_vas.append(cave["va"] + string_offset + len(blob))
        blob += n.encode("ascii") + b"\x00"

    stub = build_stub(cave["va"], name_vas, pe.find_iat_slot("KERNEL32.dll", "LoadLibraryA"),
                      original_ep_va)
    assert len(stub) == stub_len, (len(stub), stub_len)

    backup = exe_path + BACKUP_SUFFIX
    if not os.path.exists(backup):
        shutil.copy2(exe_path, backup)
        print("  backup      : %s" % backup)
    else:
        print("  backup      : %s (already exists, kept)" % backup)

    off = cave["file_off"]
    used = string_offset + len(blob)
    pe.data[off:off + used] = b"\x00" * used
    pe.data[off:off + len(stub)] = stub
    pe.data[off + string_offset:off + string_offset + len(blob)] = blob
    pe.set_entry_rva(cave["rva"])
    pe.save()

    print("  cave        : VA 0x%08X  file 0x%06X  %d bytes free, %d used"
          % (cave["va"], cave["file_off"], cave["size"], used))
    print("  entry point : 0x%08X -> 0x%08X" % (original_ep_va, cave["va"]))
    print("  loads       : %s" % ", ".join(final))
    print("  stub        : %d bytes -- %s" % (len(stub), stub.hex(" ")))
    print("\nPATCHED OK")


def show(exe_path):
    pe = PE(exe_path)
    cave = pe.find_cave()
    print("  entry point : 0x%08X" % (pe.image_base + pe.entry_rva))
    print("  cave        : 0x%08X" % cave["va"])
    parsed = read_stub(pe, cave)
    if parsed is None:
        print("\n-> NOT PATCHED")
        return
    names, ep = parsed
    print("  original EP : 0x%08X" % ep)
    print("  loads       : %s" % ", ".join(names))
    print("\n-> PATCHED")


def restore(exe_path):
    """Put the entry point back without needing a backup file."""
    pe = PE(exe_path)
    cave = pe.find_cave()
    parsed = read_stub(pe, cave)
    if parsed is None:
        print("not patched, nothing to do")
        return
    _names, original_ep_va = parsed
    pe.set_entry_rva(original_ep_va - pe.image_base)
    pe.data[cave["file_off"]:cave["file_off"] + cave["size"]] = b"\x00" * cave["size"]
    pe.save()
    print("entry point restored to 0x%08X; cave stub cleared" % original_ep_va)


# Which DLL each game's patcher installs by default, keyed on the executable.
GAMES = {
    "bf1942":     ("BF1942.exe",     "BF42Radio.dll"),
    "bfvietnam":  ("BfVietnam.exe",  "BFVRadio.dll"),
}


def main(game="bf1942"):
    here = os.path.dirname(os.path.abspath(__file__))
    default_exe, default_dll = GAMES[game]
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", default=os.path.join(here, default_exe))
    ap.add_argument("--add", nargs="+", metavar="DLL")
    ap.add_argument("--set", nargs="+", metavar="DLL", dest="set_")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--restore", action="store_true")
    args = ap.parse_args()

    if not os.path.exists(args.exe):
        print("ERROR: %s not found (use --exe)" % args.exe)
        return 1

    print("target: %s\n" % args.exe)
    try:
        if args.restore:
            restore(args.exe)
        elif args.list:
            show(args.exe)
        elif args.set_:
            install(args.exe, args.set_, replace=True)
        elif args.add:
            install(args.exe, args.add, replace=False)
        else:
            install(args.exe, [default_dll], replace=False)
    except Exception as e:
        print("ERROR: %s" % e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
