#!/usr/bin/env bash
set -e
cd "$(dirname "$0")"
CXX=/c/msys64/ucrt64/bin/g++.exe
WINDRES=/c/msys64/ucrt64/bin/windres.exe
mkdir -p build dist
"$WINDRES" -i resource.rc -O coff -o build/res.o
"$CXX" -std=c++20 -Os -s -fno-exceptions -fno-rtti -fno-unwind-tables -fno-asynchronous-unwind-tables -municode -mwindows \
  -finput-charset=UTF-8 -fexec-charset=UTF-8 -DUNICODE -D_UNICODE \
  -fuse-ld=lld native_client.cpp build/res.o \
  -o "dist/轻量聊天室.exe" \
  -lopus -lwinhttp -lwinmm -lcomctl32 -lcomdlg32 -lshell32 -lbcrypt -lgdi32 -lgdiplus -luxtheme -luser32 -ladvapi32 -lole32 \
  -static -static-libgcc -static-libstdc++ \
  -ffunction-sections -fdata-sections -Wl,--gc-sections
# 可选 UPX 压缩(--lzma): 约 695KB -> 309KB, 显著减小客户端与安装向导体积;
# UPX 通过环境变量 UPX=/path/to/upx.exe 指定, 未指定则尝试 PATH 中的 upx, 找不到就保留原始大小。
UPX_BIN="${UPX:-upx}"
if [ -x "$UPX_BIN" ] || command -v "$UPX_BIN" >/dev/null 2>&1; then
  cp "dist/轻量聊天室.exe" build/upx_try.exe
  if env -u UPX PATH="/c/msys64/usr/bin:/c/Windows/System32:/c/Windows" "$UPX_BIN" --lzma -q build/upx_try.exe >/dev/null 2>&1; then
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
