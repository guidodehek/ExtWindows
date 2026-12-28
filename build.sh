#!/bin/sh
# Cross-build with mingw-w64. Needs e2fsprogs 1.47.2: E2SRC=<source> sh build.sh
set -e
cd "$(dirname "$0")"
: "${E2SRC:?set E2SRC to an e2fsprogs 1.47.2 source tree}"
W=${E2WIN:-$PWD/build-e2fs}
if [ ! -f "$W/lib/libext2fs.a" ]; then
  mkdir -p "$W"
  (cd "$W" && "$E2SRC/configure" --host=x86_64-w64-mingw32 --disable-nls --disable-fuse2fs --disable-defrag >/dev/null \
    && make -C util >/dev/null 2>&1; make -C lib/et >/dev/null && make -C lib/ext2fs libext2fs.a >/dev/null)
fi
mkdir -p dist
${CC:-x86_64-w64-mingw32-gcc} -O2 -Wall -municode -static -s -D__USE_MINGW_ANSI_STDIO=0 -D_FILE_OFFSET_BITS=64 \
  -Ithird_party -Isrc -I"$W/lib" -I"$E2SRC/lib" -o dist/ExtWindows.exe src/main.c src/efs.c src/jnl.c src/ext.c \
  "$W/lib/libext2fs.a" "$W/lib/libcom_err.a" -ladvapi32 -lshell32 -lole32 -luuid -luser32 -lws2_32 -lpthread
cp install.cmd uninstall.cmd dist/
