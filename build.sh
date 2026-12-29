#!/bin/sh
# Cross-build with mingw-w64. Needs e2fsprogs 1.47.4: E2SRC=<source> sh build.sh
#
# Notes:
#   - Builds only util/subst, not the whole util directory: under MSYS2,
#     configure treats host == build, so `make -C util` would also try to
#     build util/symlinks (POSIX readlink/symlink), which cannot compile
#     with mingw-w64 headers. The library build only needs subst.
#   - Tool output is streamed, not thrown away.
#   - Temp dirs pinned to /tmp: MSYS2 binutils >= 2.47 ar.exe has been seen
#     dying with "ar.exe: stdout: Invalid argument" when its temporary files
#     land on the CI workspace mount.
#   - _WIN32_WINNT is raised to 0x0A00 (Windows 10): RRF_SUBKEY_WOW6432KEY in
#     winreg.h is guarded by _WIN32_WINNT >= _WIN32_WINNT_WINTHRESHOLD (0x0A00),
#     not 0x0600. The flag itself is only honored on Windows 10+; older
#     versions ignore it.
#   - Pass V=1 for full command lines when debugging.
set -eu
cd "$(dirname "$0")"
: "${E2SRC:?set E2SRC to an e2fsprogs 1.47.4 source tree}"

TMP=/tmp TEMP=/tmp TMPDIR=/tmp
export TMP TEMP TMPDIR

W=${E2WIN:-$PWD/build-e2fs}

if [ ! -f "$W/lib/libext2fs.a" ] || [ ! -f "$W/lib/libcom_err.a" ]; then
  mkdir -p "$W"
  (
    set -eu
    cd "$W"
    echo "+ $E2SRC/configure --host=x86_64-w64-mingw32 --disable-nls --disable-fuse2fs --disable-defrag"
    # e2fsprogs uses #warning in a host-side type probe when generic types are expected
    # during cross-compilation. Do not emit those informational probe warnings.
    BUILD_CC="${BUILD_CC:-gcc} -Wno-cpp" PKG_CONFIG=false \
      CFLAGS="-g -O2 -fstack-protector-strong" \
      "$E2SRC/configure" --host=x86_64-w64-mingw32 --disable-nls --disable-fuse2fs --disable-defrag
    echo "+ make -C util subst"
    make -C util subst ${V:+V=$V}
    echo "+ make -C lib/et"
    make -C lib/et ${V:+V=$V}
    echo "+ make -C lib/ext2fs libext2fs.a"
    make -C lib/ext2fs libext2fs.a ${V:+V=$V}
  )
fi

test -f "$W/lib/libext2fs.a"
test -f "$W/lib/libcom_err.a"

mkdir -p dist
echo "+ windres src/version.rc -> $W/extwindows-version.o"
${WINDRES:-windres} src/version.rc -O coff -o "$W/extwindows-version.o"
echo "+ ${CC:-x86_64-w64-mingw32-gcc} -> dist/ExtWindows.exe"
${CC:-x86_64-w64-mingw32-gcc} -O2 -Wall -Werror -fstack-protector-strong -D_FORTIFY_SOURCE=2 -municode -static -s -D__USE_MINGW_ANSI_STDIO=0 -D_FILE_OFFSET_BITS=64 \
  -D_WIN32_WINNT=0x0A00 \
  -isystem third_party -Isrc -I"$W/lib" -I"$E2SRC/lib" -o dist/ExtWindows.exe src/main.c src/efs_worker.c src/efs.c src/jnl.c src/ext.c \
  "$W/extwindows-version.o" "$W/lib/libext2fs.a" "$W/lib/libcom_err.a" -ladvapi32 -lshell32 -lole32 -luuid -luser32 -lws2_32 -lpthread

cp install.cmd uninstall.cmd dist/
