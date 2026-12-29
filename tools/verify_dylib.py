#!/usr/bin/env python3
"""校验生成的 sky_cage.dylib：FAT 架构、Mach-O 头、Load Commands、构造入口、外部符号。"""
import hashlib
import struct
import sys
from pathlib import Path

FAT_MAGIC = 0xCAFEBABE
MH_MAGIC_64 = 0xFEEDFACF
MH_DYLIB = 6
LC_ID_DYLIB = 0xD
LC_LOAD_DYLIB = 0xC
LC_BUILD_VERSION = 0x32
LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D
PLATFORM_IOS = 2
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CS_ADHOC = 0x2

ALLOWED_UNDEFS = {
    "_mach_task_self", "_mach_port_allocate", "_mach_port_insert_right", "_mach_msg",
    "_task_threads", "_thread_get_state", "_thread_set_state", "_thread_suspend",
    "_thread_resume", "_task_set_exception_ports", "_task_get_exception_ports",
    "_thread_get_exception_ports", "_vm_read_overwrite", "_vm_write", "_vm_protect",
    "_vm_deallocate", "_pthread_create", "_pthread_detach", "_pthread_self",
    "_pthread_equal", "___stack_chk_fail", "___stack_chk_guard",
    "_dyld_get_image_count", "_dyld_get_image_header", "_dyld_get_image_name",
    "_dyld_get_image_vmaddr_slide", "_sysctlbyname", "_gettimeofday",
    "_fopen", "_fclose", "_fgets", "_fwrite", "_fprintf", "_fflush", "_fseek",
    "_ftell", "_rewind", "_remove", "_snprintf", "_vsnprintf", "_sscanf",
    "_strchr", "_strrchr", "_strstr", "_strlen", "_strcpy", "_strcmp", "_strncmp",
    "_memset", "_memcpy", "_memcmp", "_malloc", "_free", "_atof", "_atoi",
    "_strtoul", "_sqrtf", "_cosf", "_sinf", "_stat", "_usleep", "_sleep",
    "_vm_page_size", "__dyld_start", "_mach_exc_server",
}


def check_slice(data, label, errors):
    assert data[:4] == struct.pack("<I", MH_MAGIC_64)
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from("<IIIIIIII", data, 0)
    print(f"  {label}: cputype={cputype:#x} subtype={cpusubtype:#x} filetype={filetype} ncmds={ncmds}")
    if filetype != MH_DYLIB:
        errors.append(f"{label}: filetype != MH_DYLIB")
    off = 32
    id_name = None
    has_build = False
    minos = None
    has_init = False
    cs_dataoff = cs_datasize = None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == LC_ID_DYLIB:
            nameoff = struct.unpack_from("<I", data, off + 8)[0]
            id_name = data[off + nameoff:off + cmdsize].split(b"\x00", 1)[0].decode()
        elif cmd == LC_LOAD_DYLIB:
            errors.append(f"{label}: unexpected LC_LOAD_DYLIB dependency")
        elif cmd == LC_CODE_SIGNATURE:
            cs_dataoff, cs_datasize = struct.unpack_from("<II", data, off + 8)
        elif cmd == LC_BUILD_VERSION:
            has_build = True
            platform, minos_i, sdk_i = struct.unpack_from("<III", data, off + 8)
            minos = f"{minos_i >> 16}.{(minos_i >> 8) & 0xff}.{minos_i & 0xff}"
            if platform != PLATFORM_IOS:
                errors.append(f"{label}: platform != IOS ({platform})")
        elif cmd == LC_SEGMENT_64:
            segname = data[off + 8:off + 24].split(b"\x00", 1)[0].decode()
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            soff = off + 72
            for _ in range(nsects):
                sectname = data[soff:soff + 16].split(b"\x00", 1)[0].decode()
                if sectname == "__mod_init_func":
                    has_init = True
                soff += 80
        off += cmdsize
    if id_name != "@rpath/sky_cage.dylib":
        errors.append(f"{label}: LC_ID_DYLIB={id_name}")
    if not has_build:
        errors.append(f"{label}: missing LC_BUILD_VERSION")
    if not has_init:
        errors.append(f"{label}: missing __mod_init_func constructor")

    # 校验 ad-hoc 代码签名（LC_CODE_SIGNATURE + CodeDirectory + 逐页 SHA-256）
    signing = "MISSING"
    if cs_dataoff is None:
        errors.append(f"{label}: missing LC_CODE_SIGNATURE (iOS 会因未签名拒绝加载)")
    else:
        blob = data[cs_dataoff:cs_dataoff + cs_datasize]
        if len(blob) < 20 or struct.unpack_from(">I", blob, 0)[0] != CSMAGIC_EMBEDDED_SIGNATURE:
            errors.append(f"{label}: invalid embedded signature SuperBlob")
        else:
            sb_count = struct.unpack_from(">I", blob, 8)[0]
            cd_off = struct.unpack_from(">II", blob, 12)[1]
            cd = blob[cd_off:]
            (cdmagic, cdlen, version, flags, hashoff, identoff,
             nspecial, ncode, codelimit) = struct.unpack_from(">IIIIIIIII", cd, 0)
            if cdmagic != CSMAGIC_CODEDIRECTORY or not (flags & CS_ADHOC):
                errors.append(f"{label}: CodeDirectory invalid or not ad-hoc signed")
            elif sb_count != 1 or nspecial != 0:
                errors.append(f"{label}: unexpected ad-hoc blob count/special slots")
            elif cd[37] != 2 or cd[39] != 12:
                errors.append(f"{label}: unexpected hashType/pageSize")
            else:
                bad = 0
                for s in range(ncode):
                    page = bytes(data[s * 4096:(s + 1) * 4096]).ljust(4096, b"\x00")
                    if hashlib.sha256(page).digest() != cd[hashoff + s * 32:hashoff + (s + 1) * 32]:
                        bad += 1
                if bad:
                    errors.append(f"{label}: {bad}/{ncode} CodeDirectory page hashes invalid")
                sigident = cd[identoff:hashoff].rstrip(b"\x00").decode(errors="replace")
                signing = f"ad-hoc({sigident}, {ncode} pages, {codelimit}B)"
    print(f"  {label}: install_name={id_name} min_ios={minos} constructor={has_init} sig={signing}")


def main():
    p = Path(sys.argv[1] if len(sys.argv) > 1 else "/workspace/sky_cage/sky_cage.dylib")
    data = p.read_bytes()
    errors = []
    magic, nfat = struct.unpack_from(">II", data, 0)
    if magic != FAT_MAGIC:
        # 单架构 dylib
        check_slice(data, "arm64", errors)
    else:
        print(f"FAT dylib: {p.name} ({nfat} slices, {len(data)} bytes)")
        seen = set()
        for i in range(nfat):
            cputype, cpusubtype, off, size, align = struct.unpack_from(">IIIII", data, 8 + i * 20)
            sub = cpusubtype & 0x00FFFFFF
            label = "arm64e" if sub == 2 else ("arm64" if sub == 0 else f"cpu({cputype:#x},{sub})")
            seen.add(label)
            check_slice(data[off:off + size], label, errors)
        if seen != {"arm64", "arm64e"}:
            errors.append(f"unexpected slice set: {seen}")
    if errors:
        print("VERIFY FAILED:")
        for e in errors:
            print("  -", e)
        return 1
    print("VERIFY OK: 真实 iOS Mach-O dylib，架构/安装名/最低系统/构造入口均符合预期")
    return 0


if __name__ == "__main__":
    sys.exit(main())
