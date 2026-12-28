#!/bin/sh
# Needs gcc, e2fsprogs, and a native libext2fs build: E2=/path/to/build sh test/run.sh
cd "$(dirname "$0")/.." && W=$(mktemp -d) && fail=0
E2=${E2:?set E2 to a native e2fsprogs 1.47 build directory}; SRC=${E2SRC:-$E2/../e2fsprogs}
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib test/rw_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/t || exit 1
export ASAN_OPTIONS=detect_leaks=0
clean() { e2fsck -fn $1 > $W/fsck 2>&1; }
run() { # label image seed ops
  rm -rf $W/m $W/m.out; mkdir $W/m
  r=$(timeout 300 $W/t stress $2 $3 $4 $W/m 2>&1); rc=$?
  if [ $rc = 0 ] && clean $2 && diff -r -x lost+found $W/m $W/m.out > $W/diff 2>&1
  then echo "PASS $1 ($(echo "$r" | tail -1))"
  else echo "FAIL $1 rc=$rc"; echo "$r" | head -8; head -12 $W/fsck; head -3 $W/diff; fail=1; fi
}
if [ "$1" != safety ]; then
for t in 2 3 4; do
  rm -f $W/i; truncate -s 300M $W/i
  $W/t format $W/i $t >/dev/null && clean $W/i && echo "PASS format ext$t" || { echo "FAIL format ext$t"; head $W/fsck; fail=1; }
  for seed in 1 2 3; do rm -f $W/j; truncate -s 300M $W/j; $W/t format $W/j $t >/dev/null; run "ext$t formatted by us, seed $seed" $W/j $seed 3000; done
  rm -f $W/k; truncate -s 300M $W/k; mke2fs -q -F -t ext$t $W/k; run "ext$t formatted by mke2fs" $W/k 7 3000
done
rm -f $W/k; truncate -s 40M $W/k; mke2fs -q -F -t ext4 -b 1024 -O ^has_journal $W/k; run "ext4 1k blocks, nearly full" $W/k 11 3000
rm -f $W/k; truncate -s 2G $W/k; $W/t format $W/k 4 >/dev/null && clean $W/k && echo "PASS format 2 GiB" || { echo FAIL 2G; fail=1; }
fi
if [ "$1" != stress ]; then
# indexed directories and symlink rules
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib test/safety_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/s || exit 1
mkdir -p $W/src/big $W/src/real/sub
for i in $(seq 1 4000); do echo $i > $W/src/big/f$i; done
echo keep > $W/src/real/inside; echo keep > $W/src/target; echo h > $W/src/hard1; ln $W/src/hard1 $W/src/hard2
ln -s real $W/src/dirlink; ln -s target $W/src/filelink
for t in "ext4" "ext3" "ext4 -O ^metadata_csum" "ext4 -b 1024"; do
  rm -f $W/k; truncate -s 200M $W/k; mke2fs -q -F -t $t -N 40000 -d $W/src $W/k; e2fsck -fyD $W/k >/dev/null 2>&1
  n=$(debugfs -R 'stat big' $W/k 2>/dev/null | grep -c 'Flags: 0x[0-9]*1[0-9a-f]\{3\}')
  if timeout 300 $W/s $W/k >$W/log 2>&1 && clean $W/k; then echo "PASS safety, $t (indexed=$n)"
  else echo "FAIL safety, $t"; head -8 $W/log; head -15 $W/fsck; fail=1; fi
done
fi
rm -rf $W; exit $fail
