#!/usr/bin/env bash
set -e
cd "$(dirname "$0")"
# windres 预处理 .rc 时需要能在 PATH 里找到 cpp/gcc
export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
CXX=/c/msys64/ucrt64/bin/g++.exe
WINDRES=/c/msys64/ucrt64/bin/windres.exe
mkdir -p build dist
# app.ico 未入库时退化为只嵌 manifest，保证克隆仓库能直接构建
if [ -f app.ico ]; then
  RC_FILE=resource.rc
else
  echo '1 24 "app.manifest"' > build/resource-noicon.rc
  RC_FILE=build/resource-noicon.rc
fi
"$WINDRES" -i "$RC_FILE" -O coff -o build/res.o
"$CXX" -std=c++20 -Os -s -fno-exceptions -fno-rtti -fno-unwind-tables -fno-asynchronous-unwind-tables -municode -mwindows \
  -finput-charset=UTF-8 -fexec-charset=UTF-8 -DUNICODE -D_UNICODE \
  -fuse-ld=lld native_client.cpp build/res.o \
  -o "dist/轻量聊天室.exe" \
  -lopus -lrnnoise -lwinhttp -lwinmm -lcomctl32 -lcomdlg32 -lshell32 -lbcrypt -lgdi32 -luser32 -ladvapi32 -lole32 \
  -static -static-libgcc -static-libstdc++ \
  -ffunction-sections -fdata-sections -Wl,--gc-sections
# 可选 UPX 压缩: UPX=/path/to/upx.exe 指定, 未指定则尝试 PATH 中的 upx
UPX_BIN="${UPX:-upx}"
if [ -x "$UPX_BIN" ] || command -v "$UPX_BIN" >/dev/null 2>&1; then
  cp "dist/轻量聊天室.exe" build/upx_try.exe
  if PATH="/c/msys64/usr/bin:$PATH" "$UPX_BIN" --ultra-brute -q build/upx_try.exe >/dev/null 2>&1; then
    if [ "$(stat -c %s build/upx_try.exe)" -lt "$(stat -c %s "dist/轻量聊天室.exe")" ]; then
      mv build/upx_try.exe "dist/轻量聊天室.exe"
    else
      rm -f build/upx_try.exe
    fi
  else
    rm -f build/upx_try.exe
  fi
fi
ls -lh "dist/轻量聊天室.exe"
