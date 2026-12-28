#!/bin/sh
# Cross-build with mingw-w64. Needs e2fsprogs 1.47.2: E2SRC=<source> sh build.sh
#
# Fixes vs. the previous version:
#   1. Tool output is streamed, not thrown away — the old redirects turned the
#      ar.exe failure into an undiagnosable bare "exit code 2".
#   2. All build steps are chained with && (the old "; make -C lib/et" kept
#      running even after a configure/util failure).
#   3. Temp dirs pinned to /tmp: MSYS2 binutils >= 2.47 ar.exe has been seen
#      dying with "ar.exe: stdout: Invalid argument" when its temporary files
#      land on the CI workspace mount.
#   4. Verifies both libraries exist before linking; pass V=1 for full command
#      lines if you need to debug further.
set -eu
cd "$(dirname "$0")"
: "${E2SRC:?set E2SRC to an e2fsprogs 1.47.2 source tree}"

TMP=/tmp TEMP=/tmp TMPDIR=/tmp
export TMP TEMP TMPDIR

W=${E2WIN:-$PWD/build-e2fs}

if [ ! -f "$W/lib/libext2fs.a" ] || [ ! -f "$W/lib/libcom_err.a" ]; then
  mkdir -p "$W"
  (
    set -eu
    cd "$W"
    echo "+ $E2SRC/configure --host=x86_64-w64-mingw32 --disable-nls --disable-fuse2fs --disable-defrag"
    "$E2SRC/configure" --host=x86_64-w64-mingw32 --disable-nls --disable-fuse2fs --disable-defrag
    echo "+ make -C util"
    make -C util ${V:+V=$V}
    echo "+ make -C lib/et"
    make -C lib/et ${V:+V=$V}
    echo "+ make -C lib/ext2fs libext2fs.a"
    make -C lib/ext2fs libext2fs.a ${V:+V=$V}
  )
fi

test -f "$W/lib/libext2fs.a"
test -f "$W/lib/libcom_err.a"

mkdir -p dist
echo "+ ${CC:-x86_64-w64-mingw32-gcc} -> dist/ExtWindows.exe"
${CC:-x86_64-w64-mingw32-gcc} -O2 -Wall -municode -static -s -D__USE_MINGW_ANSI_STDIO=0 -D_FILE_OFFSET_BITS=64 \
  -Ithird_party -Isrc -I"$W/lib" -I"$E2SRC/lib" -o dist/ExtWindows.exe src/main.c src/efs.c src/jnl.c src/ext.c \
  "$W/lib/libext2fs.a" "$W/lib/libcom_err.a" -ladvapi32 -lshell32 -lole32 -luuid -luser32 -lws2_32 -lpthread

cp install.cmd uninstall.cmd dist/
