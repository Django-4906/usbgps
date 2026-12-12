#!/bin/sh
# 编译 legacy GPS HAL（aarch64，不依赖 NDK）
# 依赖：zig（或 pip install ziglang 后用 python -m ziglang）
set -e
cd "$(dirname "$0")/.."

if command -v zig >/dev/null 2>&1; then
    ZIG="zig"
else
    ZIG="python -m ziglang"
fi

CC="$ZIG cc"
CFLAGS="-target aarch64-linux-musl -shared -fPIC -O2 -nostdlib -nostdinc"

echo ">> 1/2 桩 libc.so（只为了 DT_NEEDED）"
$CC $CFLAGS -Wl,-soname,libc.so -o hal/stub/libc.so hal/stub/libc.c

echo ">> 2/2 gps.default.so"
$CC $CFLAGS -isystem hal/shim -I hal/include \
    -Wl,--no-as-needed -Lhal/stub -l:libc.so \
    -o hal/gps.default.so hal/gps_hal.c

ls -l hal/gps.default.so
echo ">> 完成。部署：把 hal/gps.default.so 放进模块根目录，重启即可"