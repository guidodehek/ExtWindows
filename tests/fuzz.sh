#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
: "${CC:=clang}"
"$CC" -g -O1 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -Isrc tests/fuzz_ext.c src/ext.c -o fuzz-ext
./fuzz-ext -max_len=1048576 -max_total_time="${FUZZ_SECONDS:-60}"
