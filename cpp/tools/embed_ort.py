#!/usr/bin/env python3
"""Append an ONNX Runtime library to an executable as an overlay.

Usage: embed_ort.py <executable> <ort-library>

Appends: [library bytes][8-byte little-endian size][16-byte magic]
The GalileoX1 transcriber (GALILEO_HAVE_ONNX_DYNAMIC) finds this
footer at extraction time, writes the library into the GalileoX1
home cache, and loads it from there — keeping the shipped
GalileoX1.exe a single self-contained file. Appending trailing data
to a PE/ELF/Mach-O executable is ignored by the OS loader.
"""
import struct
import sys

MAGIC = b"GALILEOORTv1\x00\x00\x00\x00"  # exactly 16 bytes


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: embed_ort.py <executable> <ort-library>", file=sys.stderr)
        return 2
    exe_path, lib_path = sys.argv[1], sys.argv[2]
    with open(lib_path, "rb") as f:
        lib = f.read()
    if not lib:
        print(f"error: {lib_path} is empty", file=sys.stderr)
        return 1
    if len(MAGIC) != 16:
        print("internal error: bad magic length", file=sys.stderr)
        return 1
    with open(exe_path, "ab") as f:
        f.write(lib)
        f.write(struct.pack("<Q", len(lib)))
        f.write(MAGIC)
    print(f"embedded {len(lib)} bytes from {lib_path} into {exe_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
