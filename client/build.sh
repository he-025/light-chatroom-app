#!/usr/bin/env bash
set -e
cd "$(dirname "$0")"
# windres 预处理 .rc 时需要能在 PATH 里找到 cpp/gcc, 否则报 "preprocessing failed"
export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
CXX=/c/msys64/ucrt64/bin/g++.exe
WINDRES=/c/msys64/ucrt64/bin/windres.exe
mkdir -p build dist
"$WINDRES" -i resource.rc -O coff -o build/res.o
"$CXX" -std=c++20 -O2 -municode -mwindows \
  -finput-charset=UTF-8 -fexec-charset=UTF-8 -DUNICODE -D_UNICODE \
  -fuse-ld=lld native_client.cpp build/res.o \
  -o "dist/轻量聊天室.exe" \
  -lopus -lrnnoise -lwinhttp -lwinmm -lcomctl32 -lcomdlg32 -lshell32 -lbcrypt -lgdi32 -luser32 -ladvapi32 -lole32 \
  -static -static-libgcc -static-libstdc++ \
  -ffunction-sections -fdata-sections -Wl,--gc-sections
ls -lh "dist/轻量聊天室.exe"
