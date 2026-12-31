#!/bin/sh
# Fuzzing. Needs clang, e2fsprogs tools and two libext2fs builds:
#   E2=<native build>        used to make a seed image with an unfinished journal
#   E2FUZZ=<build made with CC=clang CFLAGS="-g -O1 -fsanitize=fuzzer-no-link,address"
#           LDFLAGS="-fsanitize=fuzzer-no-link,address">
#   E2SRC=<e2fsprogs source> FUZZ_SECONDS=<per fuzzer>
set -eu
cd "$(dirname "$0")/.."
: "${CC:=clang}" "${E2:?}" "${E2FUZZ:?}" "${E2SRC:?}" "${FUZZ_SECONDS:=60}"
W=$(mktemp -d)
mkdir "$W/seeds" "$W/corpus" "$W/src" "$W/src/dir"
echo hello > "$W/src/file"; echo a > "$W/src/dir/a"; ln -s dir "$W/src/link"
head -c 200000 /dev/urandom > "$W/src/big"

# the two parsers: the small reader used to recognise ext, and the one the worker runs
"$CC" -g -O1 -fsanitize=fuzzer,address,undefined -Isrc tests/fuzz_ext.c src/ext.c -o "$W/fuzz-ext"
"$CC" -g -O1 -fsanitize=fuzzer,address -D_FILE_OFFSET_BITS=64 -Isrc -I"$E2FUZZ/lib" -I"$E2SRC/lib" \
  tests/fuzz_efs.c src/efs.c src/jnl.c "$E2FUZZ/lib/libext2fs.a" "$E2FUZZ/lib/libcom_err.a" -lpthread -o "$W/fuzz-efs"

i=0
for opts in "-t ext4 -b 1024" "-t ext4 -b 1024 -O ^metadata_csum" "-t ext3 -b 1024" "-t ext2 -b 1024" "-t ext4 -b 4096"; do
  truncate -s 8M "$W/seeds/seed$i"
  mke2fs -q -F $opts -d "$W/src" "$W/seeds/seed$i"
  i=$((i + 1))
done
# one with our own journal left unfinished, so that replay is fuzzed too
cc -g -O1 -D_FILE_OFFSET_BITS=64 -I"$E2/lib" -I"$E2SRC/lib" tests/crash_test.c src/efs.c src/jnl.c \
  "$E2/lib/libext2fs.a" "$E2/lib/libcom_err.a" -lpthread -o "$W/crash"
truncate -s 16M "$W/dirty"; mke2fs -q -F -t ext4 -b 1024 -J size=2 "$W/dirty"
for at in 40 80 120 200 300 500; do
  cp "$W/dirty" "$W/seeds/seed$i"
  "$W/crash" run "$W/seeds/seed$i" 1 $at >/dev/null 2>&1 || true
  dumpe2fs -h "$W/seeds/seed$i" 2>/dev/null | grep -q needs_recovery && break
done

"$W/fuzz-ext" -max_len=1048576 -max_total_time="$FUZZ_SECONDS" "$W/corpus"
mkdir "$W/corpus2"
# start with one unpatched copy of every seed
for n in 0 1 2 3 4 5; do printf "\\00$n" > "$W/corpus2/s$n"; done
FUZZ_SEEDS="$W/seeds" ASAN_OPTIONS=detect_leaks=0 "$W/fuzz-efs" -max_len=4096 -timeout=30 -rss_limit_mb=4096 \
  -max_total_time="$FUZZ_SECONDS" -artifact_prefix="$PWD/fuzz-" -fork="${FUZZ_JOBS:-$(nproc)}" "$W/corpus2"
