#!/usr/bin/env python3
"""把 arm64 / arm64e 两个 Mach-O 切片打包成 universal (FAT) dylib。"""
import struct
import sys
from pathlib import Path

FAT_MAGIC = 0xCAFEBABE
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64_ALL = 0
CPU_SUBTYPE_ARM64E = 2
ALIGN = 14  # 2^14 = 16 KiB


def main():
    if len(sys.argv) < 4:
        print("usage: make_fat.py <output.dylib> <arm64.dylib> [arm64e.dylib ...]")
        return 1
    out = Path(sys.argv[1])
    slices = []
    for arg in sys.argv[2:]:
        data = bytearray(Path(arg).read_bytes())
        if data[:4] != b"\xcf\xfa\xed\xfe":  # MH_MAGIC_64 little endian
            raise RuntimeError(f"{arg} is not a little-endian Mach-O 64 slice")
        cputype, cpusubtype = struct.unpack_from("<II", data, 4)
        # lld 对 arm64e 目标默认写 subtype=0；按 Apple ABI 补 CPU_SUBTYPE_ARM64E|PTRAUTH_ABI
        if "arm64e" in arg:
            cpusubtype = 0x80000002
            struct.pack_into("<I", data, 4, cpusubtype)
        slices.append((cputype, cpusubtype, bytes(data)))

    header_size = 8 + 20 * len(slices)
    offset = 1 << ALIGN
    archs = []
    for cputype, cpusubtype, data in slices:
        archs.append((cputype, cpusubtype, offset, len(data), ALIGN))
        offset = (offset + len(data) + (1 << ALIGN) - 1) >> ALIGN << ALIGN

    with out.open("wb") as f:
        f.write(struct.pack(">II", FAT_MAGIC, len(slices)))
        for a in archs:
            f.write(struct.pack(">IIIII", *a))
        for (_, _, data), (_, _, off, _, _) in zip(slices, archs):
            f.write(b"\x00" * (off - f.tell()))
            f.write(data)
    print(f"FAT dylib: {out} ({len(slices)} slices, {out.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
