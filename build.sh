#!/bin/sh
# 一键构建：usbgpsd + HAL + 打包 Magisk 模块
# 依赖：zig（或 pip install ziglang 后用 python -m ziglang）
set -e
cd "$(dirname "$0")"

if command -v zig >/dev/null 2>&1; then
    ZIG="zig"
else
    ZIG="python -m ziglang"
fi

echo ">> 1/3 编译 usbgpsd（aarch64-linux-musl，静态）"
$ZIG cc -target aarch64-linux-musl -Os -static -Wall -o module/usbgpsd src/usbgpsd.c
ls -l module/usbgpsd

echo ">> 2/3 编译 HAL"
sh hal/build_hal.sh
cp -f hal/gps.default.so module/gps.default.so
chmod 0644 module/gps.default.so

echo ">> 3/3 打包模块"
VER=$(sed -n 's/^version=//p' module/module.prop)
OUT="release/usbgps_pl2303_${VER}.zip"
mkdir -p release
rm -f "$OUT"
if command -v zip >/dev/null 2>&1; then
    (cd module && zip -qr "../$OUT" .)
else
    python - "$OUT" module <<'PY'
import os, sys, zipfile
out, src = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for root, _, files in os.walk(src):
        for f in files:
            p = os.path.join(root, f)
            z.write(p, os.path.relpath(p, src))
PY
fi
ls -l "$OUT"
echo ">> 完成：$OUT"