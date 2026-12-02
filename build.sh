#!/usr/bin/env bash
# Build the plugin DLL (default) or native Linux test binaries.
#   ./build.sh                     -> build/obs-sonora.dll (x86_64-windows-gnu via zig)
#   ./build.sh native [asan|tsan]  -> build/native/test_* binaries
set -euo pipefail
cd "$(dirname "$0")"
ZIG="python3 -m ziglang"
DEFS="-DCJSON_HIDE_SYMBOLS"
WARN="-Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers"
# OBS glue and Windows-only code; everything else is portable and unit-tested.
WINONLY='src/(plugin-main|source|http_win|miniwin)\.c$'
CORE=$(ls src/*.c | grep -vE "$WINONLY")

if [ "${1:-}" = "native" ]; then
  SAN=""
  case "${2:-}" in
    asan) SAN="-fsanitize=address,undefined -fno-omit-frame-pointer" ;;
    tsan) SAN="-fsanitize=thread" ;;
  esac
  mkdir -p build/native
  for t in tests/test_*.c; do
    name=$(basename "$t" .c)
    gcc -std=c11 -D_GNU_SOURCE $DEFS -g -O1 $WARN $SAN -Isrc $CORE "$t" -o "build/native/$name" -lpthread -lm
  done
  echo "native build OK"
  exit 0
fi

if [ "${1:-}" = "wintest" ]; then
  # Windows-only test harness (DPAPI, WinHTTP, Winsock server, mini widget); run with wine64 or on Windows.
  mkdir -p build/win
  $ZIG cc -target x86_64-windows-gnu -O1 -g -std=c11 $DEFS $WARN -Isrc \
    $CORE src/http_win.c src/miniwin.c tests/win/test_win.c -o build/win/test_win.exe \
    -lwinhttp -lws2_32 -lshell32 -lcrypt32 -lbcrypt -lgdiplus -luser32 -lgdi32 -lole32
  echo "built build/win/test_win.exe"
  exit 0
fi

mkdir -p build
$ZIG dlltool -d tools/obs-32.2.2.def -l build/libobs.a -m i386:x86-64
$ZIG cc -target x86_64-windows-gnu -O2 -shared -std=c11 $DEFS $WARN \
  -Ideps/obs-studio/libobs -Isrc/compat -Isrc \
  src/*.c build/libobs.a -o build/obs-sonora.dll \
  -lwinhttp -lws2_32 -lshell32 -lcrypt32 -lbcrypt -lgdiplus -luser32 -lgdi32 -lole32 -ldwmapi
echo "built build/obs-sonora.dll"
