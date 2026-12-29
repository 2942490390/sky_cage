#!/usr/bin/env bash
# sky_cage iOS dylib 一键交叉构建（Linux / macOS 均可）
# 依赖：clang >= 15、lld、python3（无需 Apple SDK）
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="$ROOT/build"
mkdir -p "$BUILD"

CC="${CC:-clang}"
MIN_IOS="${MIN_IOS:-14.0}"
SRC=("$ROOT/src/sky_config.c" "$ROOT/src/sky_matrix.c" "$ROOT/src/sky_hwbrk.c"
     "$ROOT/src/sky_rebind.c" "$ROOT/src/sky_ui.c"
     "$ROOT/src/sky_entry.c")

build_slice() {
    local arch="$1" out="$2"
    echo "[*] 编译 $arch -> $out"
    local resdir="$("$CC" -print-resource-dir)"
    "$CC" -target "${arch}-apple-ios${MIN_IOS}" \
        -fuse-ld=lld -shared -undefined dynamic_lookup -nostdlib -nostdinc \
        -isystem "$resdir/include" \
        -fPIC -O2 -std=c11 -Wall -Wextra -Wno-unused-parameter \
        -DSKY_CROSS_IOS -I"$ROOT/include" \
        -Wl,-platform_version,ios,${MIN_IOS},${MIN_IOS} \
        -Wl,-install_name,@rpath/sky_cage.dylib \
        -o "$out" "${SRC[@]}"
}

# 交叉编译期 ABI 断言：结构尺寸/偏移/Mach 常量错误会在真机直接崩溃，构建前强制校验
RESDIR="$("$CC" -print-resource-dir)"
"$CC" -target "arm64-apple-ios${MIN_IOS}" -DSKY_CROSS_IOS -nostdinc \
    -isystem "$RESDIR/include" -I"$ROOT/include" -fsyntax-only "$ROOT/tests/abi_check.c"

mkdir -p "$BUILD/arm64" "$BUILD/arm64e"
build_slice arm64  "$BUILD/arm64/sky_cage.dylib"
python3 "$ROOT/tools/sign_adhoc.py" "$BUILD/arm64/sky_cage.dylib" --identifier sky_cage.dylib
if build_slice arm64e "$BUILD/arm64e/sky_cage.dylib" 2>"$BUILD/arm64e.err"; then
    python3 "$ROOT/tools/sign_adhoc.py" "$BUILD/arm64e/sky_cage.dylib" \
        --identifier sky_cage.dylib --subtype 2
    python3 "$ROOT/tools/make_fat.py" "$ROOT/sky_cage.dylib" \
        "$BUILD/arm64/sky_cage.dylib" "$BUILD/arm64e/sky_cage.dylib"
else
    echo "[!] arm64e 编译不可用，回退 arm64 单架构：$(head -3 "$BUILD/arm64e.err")"
    cp "$BUILD/arm64/sky_cage.dylib" "$ROOT/sky_cage.dylib"
fi

echo "[*] 产物：$ROOT/sky_cage.dylib"
file "$ROOT/sky_cage.dylib"
python3 "$ROOT/tools/verify_dylib.py" "$ROOT/sky_cage.dylib"
