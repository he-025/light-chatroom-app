#!/usr/bin/env bash
# 构建离线微型 Win32 安装向导 (纯 C / Win32 API / MinGW-w64 GCC / -Os)
#   - 客户端先用 UPX --ultra-brute 压缩(约 695KB -> 309KB), 再原样内嵌为 RCDATA 载荷
#   - 安装时完全离线: 直接校验 SHA-256 后原样写出(UPX 可执行文件启动时自解压, 无需解压代码)
#   - 纯 C, 不链接 CRT(-nostdlib, 自定义入口), 只使用系统 DLL; 无任何网络调用
#   - 安装向导本体再用 UPX 压缩(仅当体积变小才采用); UPX 通过环境变量 UPX=/path/to/upx.exe 指定
# 用法: LIGHTCHAT_SERVER=<你的服务器域名> bash build_installer_native.sh [--test]
# 客户端 exe 默认取 ../client/dist/轻量聊天室.exe, 可用 CLIENT_EXE 指定
set -e
cd "$(dirname "$0")"
ROOT="$(pwd -W 2>/dev/null || pwd)"
CC=/c/msys64/ucrt64/bin/gcc.exe
WINDRES=/c/msys64/ucrt64/bin/windres.exe
UPX_BIN="${UPX:-upx}"
BUILD="$ROOT/build_native"
rm -rf "$BUILD" && mkdir -p "$BUILD" "$ROOT/dist"

# 1) 客户端: 先用 UPX --ultra-brute 压到最小(若 UPX 可用且更小; 否则用原始文件)
cp "${CLIENT_EXE:-$ROOT/../client/dist/轻量聊天室.exe}" "$BUILD/client.bin"
if [ -x "$UPX_BIN" ] || command -v "$UPX_BIN" >/dev/null 2>&1; then
  cp "$BUILD/client.bin" "$BUILD/client_upx.exe"
  if PATH="/c/msys64/usr/bin:$PATH" "$UPX_BIN" --ultra-brute -q "$BUILD/client_upx.exe" >/dev/null 2>&1; then
    if [ "$(stat -c %s "$BUILD/client_upx.exe")" -lt "$(stat -c %s "$BUILD/client.bin")" ]; then
      mv "$BUILD/client_upx.exe" "$BUILD/client.bin"
    else
      rm -f "$BUILD/client_upx.exe"
    fi
  else
    rm -f "$BUILD/client_upx.exe"
  fi
fi
mv "$BUILD/client.bin" "$BUILD/payload.bin"

# 2) 生成元数据(客户端大小 + SHA-256 + 版本/服务器)
python - "$ROOT" "$BUILD" <<'PYEOF'
import hashlib, os, sys
root, build = sys.argv[1], sys.argv[2]
raw = open(os.path.join(build, 'payload.bin'), 'rb').read()
server = os.environ.get('LIGHTCHAT_SERVER', 'example.com')
digest = hashlib.sha256(raw).digest()
with open(os.path.join(build, 'meta_gen.h'), 'w', encoding='utf-8', newline='\n') as f:
    f.write('#define CLIENT_VERSION L"1.7.2"\n')
    f.write('#define INSTALLER_VERSION L"1.7.2"\n')
    f.write('#define APP_NAME L"轻量聊天室"\n')
    f.write('#define EXE_NAME L"轻量聊天室.exe"\n')
    f.write('#define CFG_NAME L"native_client_config.json"\n')
    f.write('#define DEFAULT_SERVER "%s"\n' % server)
    f.write('#define CLIENT_SIZE %dUL\n' % len(raw))
    f.write('static const unsigned char CLIENT_SHA256[32] = {\n')
    for i in range(0, 32, 8):
        f.write('  ' + ', '.join('0x%02x' % b for b in digest[i:i+8]) + ',\n')
    f.write('};\n')
print('client=%d sha256=%s' % (len(raw), digest.hex()[:16]))
PYEOF

cat > "$BUILD/payload.rc" <<'RC'
#include <windows.h>
101 RCDATA "payload.bin"
RC
(cd "$BUILD" && "$WINDRES" --use-temp-file --codepage=65001 -i payload.rc -O coff -o payload_res.o)

# 3) 主程序: 纯 C / 无 CRT / 自定义入口(无 LZMA 解码器, 只需 BCrypt SHA-256 + 文件写出)
FLAGS="-std=c11 -Os -s -flto -fno-ident -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-stack-protector -fno-builtin -mwindows -DUNICODE -D_UNICODE -finput-charset=UTF-8 -fexec-charset=UTF-8 -I$BUILD -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,--entry,entry -nostdlib -nodefaultlibs"
LIBS="-lbcrypt -lole32 -lshell32 -luser32 -lgdi32 -lkernel32"

$CC $FLAGS native_setup.c build_native/payload_res.o -o build_native/setup_raw.exe $LIBS
echo "raw: $(stat -c %s build_native/setup_raw.exe) bytes"

# 3.5) 清零 PE 时间戳, 保证可复现构建(否则每次构建 sha 都会因时间戳变化)
zero_ts() {
  python - "$1" <<'PYEOF'
import struct, sys
p = sys.argv[1]
b = bytearray(open(p, 'rb').read())
e = struct.unpack_from('<I', b, 0x3C)[0]
struct.pack_into('<I', b, e + 8, 0)
open(p, 'wb').write(b)
PYEOF
}
zero_ts build_native/setup_raw.exe

# 4) 可选 UPX(--ultra-brute): 仅当压缩后更小时采用(内嵌 UPX 载荷本身不可再压, UPX 只压 stub)
pack_exe() {
  local src="$1" out="$2"
  cp "$src" "$out"
  if [ -x "$UPX_BIN" ] || command -v "$UPX_BIN" >/dev/null 2>&1; then
    cp "$src" build_native/upx_try.exe
    if PATH="/c/msys64/usr/bin:$PATH" "$UPX_BIN" --ultra-brute -q build_native/upx_try.exe >/dev/null 2>&1; then
      if [ "$(stat -c %s build_native/upx_try.exe)" -lt "$(stat -c %s "$out")" ]; then
        cp build_native/upx_try.exe "$out"
      fi
    fi
    rm -f build_native/upx_try.exe build_native/upx_try.exe.~
  fi
  zero_ts "$out"
}
pack_exe build_native/setup_raw.exe "dist/轻量聊天室安装向导.exe"
echo "final: $(stat -c %s "dist/轻量聊天室安装向导.exe") bytes"

if [ "$1" = "--test" ]; then
  pack_exe build_native/setup_raw.exe build_native/test_setup.exe
  echo "test build: build_native/test_setup.exe ($(stat -c %s build_native/test_setup.exe) bytes)"
fi
