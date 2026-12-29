#!/usr/bin/env python3
"""
为单架构 Mach-O dylib 生成 Apple 规范的 ad-hoc 代码签名（等价于 ldid -S / codesign -s -）。

不依赖 macOS / Xcode / Apple SDK，可在 Linux 交叉构建链中直接签署 iOS dylib。
实现依据：apple-oss-distributions/xnu osfmk/kern/cs_blobs.h

用法： python3 sign_adhoc.py <macho.dylib> [--identifier sky_cage.dylib]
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
CSMAGIC_BLOBWRAPPER = 0xFADE0B01
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSSLOT_CODEDIRECTORY = 0
CSSLOT_SIGNATURESLOT = 0x10000
CS_ADHOC = 0x00000002
CS_HASHTYPE_SHA256 = 2
PAGE_SIZE = 4096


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

    _, _, _, filetype, ncmds, sizeofcmds, _, _ = struct.unpack_from("<IIIIIIII", data, 0)

    # 解析所有 load command，寻找 __TEXT 段与已有 LC_CODE_SIGNATURE
    cmds_end = 32 + sizeofcmds
    text_vmsize = 0
    text_vmaddr = 0
    off = 32
    while off < cmds_end:
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == LC_SEGMENT_64:
            segname = bytes(data[off + 8:off + 24]).split(b"\x00", 1)[0].decode()
            if segname == "__TEXT":
                text_vmaddr = struct.unpack_from("<Q", data, off + 24)[0]
                text_vmsize = struct.unpack_from("<Q", data, off + 32)[0]
        elif cmd == LC_CODE_SIGNATURE:
            raise RuntimeError(f"{path}: 已经签名，请先重新编译未签名切片")
        if cmdsize < 8:
            raise RuntimeError("非法 load command size")
        off += cmdsize

    # 在 header slack 中追加 LC_CODE_SIGNATURE（构建时已保证 __TEXT 起始 0x4000，slack 充足）
    assert cmds_end + 16 <= 0x4000, "load command 空间不足，请调整构建参数"

    sig_off = align(len(data), PAGE_SIZE)
    code_limit = sig_off
    n_code_slots = (code_limit + PAGE_SIZE - 1) // PAGE_SIZE

    # ---- CodeDirectory (version 0x00020400) ----
    ident = identifier.encode("utf-8") + b"\x00"
    cd_header_size = 88
    ident_off = cd_header_size
    hash_off = ident_off + len(ident)
    n_special_slots = 5
    cd_len = hash_off + (n_special_slots + n_code_slots) * 32
    sb_len = (12 + 2 * 8) + cd_len + 8   # SuperBlob + 2 BlobIndex + CD + 空 CMS BlobWrapper

    # 完整写入 LC_CODE_SIGNATURE（含 dataoff/datasize）后再计算页哈希，保证第 0 页哈希自洽
    struct.pack_into("<IIII", data, cmds_end, LC_CODE_SIGNATURE, 16, sig_off, sb_len)
    struct.pack_into("<II", data, 16, ncmds + 1, sizeofcmds + 16)
    data.extend(b"\x00" * (sig_off - len(data)))

    cd = bytearray(cd_len)
    struct.pack_into("<IIIIIIIII", cd, 0,
                     CSMAGIC_CODEDIRECTORY, cd_len, 0x00020400, CS_ADHOC,
                     hash_off, ident_off, n_special_slots, n_code_slots,
                     code_limit)
    cd[36] = 32          # hashSize = SHA-256
    cd[37] = CS_HASHTYPE_SHA256
    cd[38] = 2           # platform = PLATFORM_IOS
    cd[39] = 12          # pageSize = 2^12 = 4096
    # spare2 @40 = 0, scatterOffset @44 = 0, teamOffset @48 = 0, spare3 @52 = 0, codeLimit64 @56 = 0
    struct.pack_into("<QQQ", cd, 64, text_vmaddr, text_vmsize, 0)
    cd[ident_off:hash_off] = ident

    # 5 个特殊槽（requirements/entitlements/resource dir/app specific/reserved）留空 = 全 0
    # 普通槽：逐 4096 字节页计算 SHA-256（不足一页用 0 补齐）
    for slot in range(n_code_slots):
        start = slot * PAGE_SIZE
        page = bytes(data[start:start + PAGE_SIZE])
        if len(page) < PAGE_SIZE:
            page += b"\x00" * (PAGE_SIZE - len(page))
        pos = hash_off + (n_special_slots + slot) * 32
        cd[pos:pos + 32] = sha256(page)

    # ---- BlobWrapper (ad-hoc CMS = 空) ----
    wrapper = struct.pack(">II", CSMAGIC_BLOBWRAPPER, 8)

    # ---- SuperBlob ----
    sb_header_size = 12 + 2 * 8
    cd_off = sb_header_size
    wrapper_off = cd_off + cd_len
    sb_len = wrapper_off + len(wrapper)
    sb = bytearray(sb_len)
    struct.pack_into(">III", sb, 0, CSMAGIC_EMBEDDED_SIGNATURE, sb_len, 2)
    struct.pack_into(">II", sb, 12, CSSLOT_CODEDIRECTORY, cd_off)
    struct.pack_into(">II", sb, 20, CSSLOT_SIGNATURESLOT, wrapper_off)
    sb[cd_off:cd_off + cd_len] = cd
    sb[wrapper_off:wrapper_off + len(wrapper)] = wrapper

    # 写入 LC_CODE_SIGNATURE.dataoff / datasize
    struct.pack_into("<II", data, cmds_end + 8, sig_off, sb_len)
    data.extend(sb)

    path.write_bytes(bytes(data))
    print(f"signed (ad-hoc): {path.name} identifier={identifier} codeLimit={code_limit} "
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
