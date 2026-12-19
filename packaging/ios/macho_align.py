#!/usr/bin/env python3
# Fixes 8-byte Mach-O string table alignment required by iOS dyld.
# LLVM tools may misalign the string table when rebuilding __LINKEDIT.
# Usage: macho_align.py <file>... (64-bit little-endian Mach-O; requires re-signing)

import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_CODE_SIGNATURE = 0x1D
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022
# LINKEDIT data commands
LINKEDIT_DATA = {0x1D, 0x1E, 0x26, 0x29, 0x2B, 0x2E, 0x80000033, 0x80000034}
PAGE = 0x4000


def load_commands(data):
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    off = 32

    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        yield off, cmd, size
        off += size


def drop_signature(data):
    """Removes the code signature and returns whether it was found."""
    for off, cmd, size in list(load_commands(data)):
        if cmd != LC_CODE_SIGNATURE:
            continue

        dataoff, datasize = struct.unpack_from("<II", data, off + 8)
        ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
        end = 32 + sizeofcmds
        data[off:end] = data[off + size:end] + bytes(size)
        struct.pack_into("<II", data, 16, ncmds - 1, sizeofcmds - size)

        if dataoff + datasize >= len(data) - 16:
            del data[dataoff:]

        for loff, lcmd, _ in load_commands(data):
            if lcmd == LC_SEGMENT_64 and data[loff + 8:loff + 24].rstrip(b"\0") == b"__LINKEDIT":
                fileoff, filesize = struct.unpack_from("<QQ", data, loff + 40)
                struct.pack_into("<Q", data, loff + 48, len(data) - fileoff)

        return True

    return False


def align(path):
    data = bytearray(open(path, "rb").read())

    if len(data) < 32 or struct.unpack_from("<I", data, 0)[0] != MH_MAGIC_64:
        return f"{path}: not a 64-bit Mach-O, left as it is"

    symtab = next(((off, size) for off, cmd, size in load_commands(data) if cmd == LC_SYMTAB), None)

    if not symtab:
        return f"{path}: no symbol table"

    stroff = struct.unpack_from("<I", data, symtab[0] + 16)[0]
    pad = (-stroff) % 8

    if not pad:
        return None

    signed = drop_signature(data)
    symtab = next(off for off, cmd, _ in load_commands(data) if cmd == LC_SYMTAB)
    stroff = struct.unpack_from("<I", data, symtab + 16)[0]
    data[stroff:stroff] = bytes(pad)

    def shift(off):
        value = struct.unpack_from("<I", data, off)[0]

        if value >= stroff:
            struct.pack_into("<I", data, off, value + pad)

    for off, cmd, size in load_commands(data):
        if cmd == LC_SYMTAB:
            struct.pack_into("<I", data, off + 16, stroff + pad)
        elif cmd == LC_DYSYMTAB:
            # Dynamic symbol table offsets
            for field in (32, 40, 48, 56, 64, 72):
                shift(off + field)
        elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
            for field in (8, 16, 24, 32, 40):
                shift(off + field)
        elif cmd in LINKEDIT_DATA:
            shift(off + 8)
        elif cmd == LC_SEGMENT_64 and data[off + 8:off + 24].rstrip(b"\0") == b"__LINKEDIT":
            vmsize, fileoff, filesize = struct.unpack_from("<QQQ", data, off + 32)
            filesize = len(data) - fileoff
            struct.pack_into("<Q", data, off + 48, filesize)

            if vmsize < filesize:
                struct.pack_into("<Q", data, off + 32, (filesize + PAGE - 1) // PAGE * PAGE)

    open(path, "wb").write(data)
    return f"{path}: string table moved {stroff:#x} -> {stroff + pad:#x}" + (" (old code signature dropped)" if signed else "")


def main():
    for path in sys.argv[1:]:
        note = align(path)

        if note:
            print(note)


if __name__ == "__main__":
    main()