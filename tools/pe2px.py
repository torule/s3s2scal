#!/usr/bin/env python3
"""
Convert a Win32 native PE DLL into a Jemm/JLoad PX JLM binary and verify structure.

Why this post-link step is required for JLOAD.EXE:
  1. JLOAD expects Jemm's 'PX\\0\\0' signature in place of 'PE\\0\\0' so Windows/DOS
     stub loaders cannot confuse a Ring-0 JLM with a user-mode Win32 DLL, while
     still requiring a valid PE32 header (`--subsystem,native`), base relocations
     (`.reloc`), and an exported `ddb` symbol.
  2. Even with `-nostdlib`, MinGW `ld` emits a 20-byte all-zero `.idata` import
     directory terminator and sets a non-zero Import Directory RVA in the PE header.
     JLOAD rejects any JLM whose Import Directory RVA is non-zero, so we verify the
     import table contains only zero bytes and clear the data-directory entry.
"""
import struct
import sys


def main():
    if len(sys.argv) not in (2, 4):
        print("Usage: pe2px.py <dll_path> [major minor]", file=sys.stderr)
        sys.exit(2)

    path = sys.argv[1]
    major = minor = None
    if len(sys.argv) == 4:
        major = int(sys.argv[2], 0)
        minor = int(sys.argv[3], 0)
        if not (0 <= major <= 65535 and 0 <= minor <= 65535):
            raise RuntimeError(f"Version out of 16-bit range: {major}.{minor}")
    with open(path, "rb") as f:
        data = bytearray(f.read())

    if data[:2] != b"MZ":
        raise RuntimeError("Missing MZ header")
    lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    sig = bytes(data[lfanew:lfanew + 4])
    if sig not in (b"PE\x00\x00", b"PX\x00\x00"):
        raise RuntimeError(f"Unexpected PE signature: {sig!r}")

    chars = struct.unpack_from("<H", data, lfanew + 22)[0]
    opt_magic = struct.unpack_from("<H", data, lfanew + 24)[0]
    if opt_magic != 0x010B:
        raise RuntimeError(f"Expected PE32 optional header (0x010B), got {hex(opt_magic)}")
    subsys = struct.unpack_from("<H", data, lfanew + 24 + 68)[0]
    exp_rva = struct.unpack_from("<I", data, lfanew + 24 + 96 + 0)[0]
    imp_rva, imp_sz = struct.unpack_from("<II", data, lfanew + 24 + 96 + 8)
    reloc_rva = struct.unpack_from("<I", data, lfanew + 24 + 96 + 5 * 8)[0]

    if not (chars & 0x2000):
        raise RuntimeError(f"Not a DLL (Characteristics={hex(chars)})")
    if subsys != 1:
        raise RuntimeError(f"Subsystem is {subsys}, expected 1 (native)")
    if exp_rva == 0:
        raise RuntimeError("Missing export directory (ddb must be exported)")
    if reloc_rva == 0:
        raise RuntimeError("Missing base relocation directory (.reloc)")

    # MinGW ld emits an empty 20-byte all-zero .idata terminator even with -nostdlib;
    # JLoad rejects any non-zero Import Directory RVA, so verify it's empty and clear it.
    if imp_rva != 0:
        nsec = struct.unpack_from("<H", data, lfanew + 6)[0]
        opt_sz = struct.unpack_from("<H", data, lfanew + 20)[0]
        imp_bytes = None
        for i in range(nsec):
            off = lfanew + 24 + opt_sz + i * 40
            # IMAGE_SECTION_HEADER: VirtualSize@+8, VirtualAddress@+12, SizeOfRawData@+16, PtrToRawData@+20
            va, rsz, ra = struct.unpack_from("<III", data, off + 12)
            if va <= imp_rva < va + rsz:
                foff = ra + (imp_rva - va)
                imp_bytes = bytes(data[foff:foff + imp_sz])
                break
        if imp_bytes is None or any(imp_bytes):
            raise RuntimeError(f"Non-empty import directory (rva={hex(imp_rva)}, sz={hex(imp_sz)})")
        struct.pack_into("<II", data, lfanew + 24 + 96 + 8, 0, 0)

    if major is not None and minor is not None:
        # IMAGE_OPTIONAL_HEADER32: MajorImageVersion@+44, MinorImageVersion@+46
        struct.pack_into("<HH", data, lfanew + 24 + 44, major, minor)

    data[lfanew:lfanew + 4] = b"PX\x00\x00"
    with open(path, "wb") as f:
        f.write(data)
    ver_msg = f", ver={major}.{minor}" if major is not None else ""
    print(f"Patched {path} -> PX (exp={hex(exp_rva)}, reloc={hex(reloc_rva)}, size={len(data)}{ver_msg})")


if __name__ == "__main__":
    main()
