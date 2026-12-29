#!/usr/bin/env python3
"""
为单架构 Mach-O dylib 生成 Apple 规范的 ad-hoc 代码签名（等价于 ldid -S / codesign -s -）。

算法与 Darwin 链接器 / Go cmd/internal/codesign 完全一致：
  - SuperBlob 仅含 1 个 CSSLOT_CODEDIRECTORY Blob；
  - CodeDirectory 所有整数字段均为大端（big-endian）；
  - nSpecialSlots = 0，逐 4096 字节页计算 SHA-256；
  - 不依赖 macOS / Xcode / Apple SDK / 开发者证书。

实现依据：apple-oss-distributions/xnu osfmk/kern/cs_blobs.h、golang/go cmd/internal/codesign

用法： python3 sign_adhoc.py <macho.dylib> [--identifier sky_cage.dylib] [--subtype N]
"""
import argparse
import hashlib
import struct
import sys
from pathlib import Path

MH_MAGIC_64 = 0xFEEDFACF
LC_CODE_SIGNATURE = 0x1D
LC_SEGMENT_64 = 0x19

CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSSLOT_CODEDIRECTORY = 0
CS_ADHOC = 0x00000002
CS_LINKER_SIGNED = 0x00020000
CS_HASHTYPE_SHA256 = 2
PAGE_SIZE_BITS = 12
PAGE_SIZE = 1 << PAGE_SIZE_BITS


def align(n, a):
    return (n + a - 1) // a * a


def sha256(data: bytes) -> bytes:
    return hashlib.sha256(data).digest()


def sign_file(path: Path, identifier: str, subtype: int = None):
    data = bytearray(path.read_bytes())
    if len(data) < 32 or struct.unpack_from("<I", data, 0)[0] != MH_MAGIC_64:
        raise RuntimeError(f"{path}: 不是 Mach-O 64 单架构文件")
    if subtype is not None:
        struct.pack_into("<I", data, 8, subtype)   # 在哈希前修正 cpusubtype

    _, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack_from("<IIIIIIII", data, 0)
    cmds_end = 32 + sizeofcmds
    text_off = text_filesize = 0
    off = 32
    while off < cmds_end:
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > cmds_end:
            raise RuntimeError("非法 load command size")
        if cmd == LC_SEGMENT_64:
            segname = bytes(data[off + 8:off + 24]).split(b"\x00", 1)[0].decode()
            if segname == "__TEXT":
                # segment_command_64: vmaddr@24, vmsize@32, fileoff@40, filesize@48
                text_off = struct.unpack_from("<Q", data, off + 40)[0]
                text_filesize = struct.unpack_from("<Q", data, off + 48)[0]
        elif cmd == LC_CODE_SIGNATURE:
            raise RuntimeError(f"{path}: 已经签名，请先重新编译未签名切片")
        off += cmdsize

    assert cmds_end + 16 <= 0x4000, "load command 空间不足"

    sig_off = align(len(data), PAGE_SIZE)
    data.extend(b"\x00" * (sig_off - len(data)))
    code_size = sig_off
    n_code_slots = (code_size + PAGE_SIZE - 1) // PAGE_SIZE

    ident = identifier.encode("utf-8") + b"\x00"
    cd_header_size = 88                 # version 0x20400 固定头长度
    ident_off = cd_header_size
    hash_off = ident_off + len(ident)
    cd_len = hash_off + n_code_slots * 32
    sb_header_size = 12 + 8             # SuperBlob(12) + 1 个 BlobIndex(8)
    sb_len = sb_header_size + cd_len

    # 完整写入 LC_CODE_SIGNATURE（含 dataoff/datasize）后再计算页哈希，保证第 0 页哈希自洽
    struct.pack_into("<IIII", data, cmds_end, LC_CODE_SIGNATURE, 16, sig_off, sb_len)
    struct.pack_into("<II", data, 16, ncmds + 1, sizeofcmds + 16)

    # ---- CodeDirectory v20400（全部大端） ----
    cd = bytearray(cd_len)
    struct.pack_into(">IIIIIIIII", cd, 0,
                     CSMAGIC_CODEDIRECTORY, cd_len, 0x00020400,
                     CS_ADHOC | CS_LINKER_SIGNED,
                     hash_off, ident_off, 0, n_code_slots, code_size)
    struct.pack_into(">BBBB", cd, 36, 32, CS_HASHTYPE_SHA256, 0, PAGE_SIZE_BITS)
    struct.pack_into(">II", cd, 40, 0, 0)       # spare2, scatterOffset
    struct.pack_into(">II", cd, 48, 0, 0)       # teamOffset, spare3
    struct.pack_into(">Q", cd, 56, 0)                    # codeLimit64
    struct.pack_into(">QQQ", cd, 64, text_off, text_filesize, 0)  # execSegBase/Limit/Flags
    cd[ident_off:hash_off] = ident

    for slot in range(n_code_slots):
        page = bytes(data[slot * PAGE_SIZE:(slot + 1) * PAGE_SIZE])
        if len(page) < PAGE_SIZE:
            page += b"\x00" * (PAGE_SIZE - len(page))
        pos = hash_off + slot * 32
        cd[pos:pos + 32] = sha256(page)

    # ---- SuperBlob（仅 1 个 CodeDirectory Blob，大端） ----
    sb = bytearray(sb_len)
    struct.pack_into(">III", sb, 0, CSMAGIC_EMBEDDED_SIGNATURE, sb_len, 1)
    struct.pack_into(">II", sb, 12, CSSLOT_CODEDIRECTORY, sb_header_size)
    sb[sb_header_size:] = cd

    data.extend(sb)
    path.write_bytes(bytes(data))
    print(f"signed (ad-hoc): {path.name} identifier={identifier} codeLimit={code_size} "
          f"codeSlots={n_code_slots} signature={sb_len}B total={len(data)}B")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("macho")
    ap.add_argument("--identifier", default="sky_cage.dylib")
    ap.add_argument("--subtype", type=int, default=None)
    args = ap.parse_args()
    sign_file(Path(args.macho), args.identifier, args.subtype)
    return 0


if __name__ == "__main__":
    sys.exit(main())
