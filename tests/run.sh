#!/bin/sh
# Needs gcc, e2fsprogs, and a native libext2fs build: E2=/path/to/build sh tests/run.sh
cd "$(dirname "$0")/.." && W=$(mktemp -d) && fail=0
E2=${E2:?set E2 to a native e2fsprogs 1.47 build directory}; SRC=${E2SRC:-$E2/../e2fsprogs}
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib tests/rw_test.c src/efs.c src/jnl.c \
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
  for d in / /lost+found; do debugfs -R "stat $d" $W/i 2>/dev/null | grep -q 'Mode: *0777' || { echo "FAIL mode $d ext$t"; fail=1; }; done
  for seed in 1 2 3; do rm -f $W/j; truncate -s 300M $W/j; $W/t format $W/j $t >/dev/null; run "ext$t formatted by us, seed $seed" $W/j $seed 3000; done
  rm -f $W/k; truncate -s 300M $W/k; mke2fs -q -F -t ext$t $W/k; run "ext$t formatted by mke2fs" $W/k 7 3000
done
rm -f $W/k; truncate -s 40M $W/k; mke2fs -q -F -t ext4 -b 1024 -O ^has_journal $W/k; run "ext4 1k blocks, nearly full" $W/k 11 3000
rm -f $W/k; truncate -s 2G $W/k; $W/t format $W/k 4 >/dev/null && clean $W/k && echo "PASS format 2 GiB" || { echo FAIL 2G; fail=1; }
fi
if [ "$1" != stress ]; then
# reading in runs: scattered pieces, holes and never-written space
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib tests/read_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/rt || exit 1
mkdir $W/rd
head -c 3000000 /dev/urandom > $W/rd/data
for at in 0 5 6 40 700; do head -c 9000 /dev/urandom | dd of=$W/rd/holes bs=4096 seek=$at conv=notrunc 2>/dev/null; done
truncate -s 3000000 $W/rd/holes
head -c 2000000 /dev/zero > $W/rd/uninit
for t in "ext4 -b 4096" "ext4 -b 1024" "ext3 -b 4096" "ext2 -b 1024"; do
  rm -f $W/ri; truncate -s 100M $W/ri
  mke2fs -q -F -t $t -d $W/rd $W/ri >/dev/null 2>&1
  case $t in ext4*)   # the same zeros, as space that is allocated but was never written
    debugfs -w -R "rm /uninit" $W/ri >/dev/null 2>&1
    debugfs -w -R "write /dev/null uninit" $W/ri >/dev/null 2>&1
    debugfs -w -R "fallocate /uninit 0 $((2000000 / ${t##* }))" $W/ri >/dev/null 2>&1
    debugfs -w -R "sif /uninit size 2000000" $W/ri >/dev/null 2>&1 ;;
  esac
  if timeout 300 $W/rt $W/ri $W/rd >$W/log 2>&1; then echo "PASS scattered reads, $t"
  else echo "FAIL scattered reads, $t"; head -8 $W/log; fail=1; fi
done
# formatting a disk that holds junk
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib tests/format_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/ft || exit 1
for t in 2 3 4; do
  head -c 600M /dev/urandom > $W/fi
  if timeout 600 $W/ft $W/fi $t >$W/log 2>&1 && clean $W/fi; then echo "PASS format over junk, ext$t"
  else echo "FAIL format over junk, ext$t"; head -8 $W/log; head -15 $W/fsck; fail=1; fi
done
rm -f $W/fi
# naming the ext version in "list"
gcc -Wall -Werror tests/version_test.c -o $W/ver || exit 1
for t in ext2 ext3 ext4; do
  for b in 1024 4096; do
    rm -f $W/vi; truncate -s 64M $W/vi; mke2fs -q -F -t $t -b $b $W/vi >/dev/null 2>&1
    got=$($W/ver $W/vi)
    if [ "$got" = $t ]; then echo "PASS named $t, $b byte blocks"; else echo "FAIL $t named $got"; fail=1; fi
  done
done

# the partition table written when Windows will not
gcc -Wall -Werror tests/mbr_test.c -o $W/mbr || exit 1
rm -f $W/pt; truncate -s 100M $W/pt
if $W/mbr $W/pt make && sfdisk -d $W/pt 2>/dev/null | grep -q 'start= *2048, size= *202752, type=83' \
   && $W/mbr $W/pt type 07 && sfdisk -d $W/pt 2>/dev/null | grep -q 'size= *202752, type=7'; then
  echo "PASS partition table"
else echo "FAIL partition table"; sfdisk -d $W/pt; fail=1; fi

# naming a drive when formatting
gcc -Wall -Werror tests/pick_test.c -o $W/pick && $W/pick || fail=1

# space promised to grown files
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib tests/reserve_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/r || exit 1
rm -f $W/k; truncate -s 100M $W/k
if timeout 300 $W/r $W/k >$W/log 2>&1 && clean $W/k; then echo "PASS space reservation"
else echo "FAIL space reservation"; head -8 $W/log; head -15 $W/fsck; fail=1; fi
# indexed directories and symlink rules
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib tests/safety_test.c src/efs.c src/jnl.c \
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
# symlinks: relative, absolute, chains, loops, and a length on disk that is a lie
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib tests/link_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/l || exit 1
long=$(printf './%.0s' $(seq 1 60))target
rm -rf $W/links $W/k; mkdir -p $W/links/dir; echo hello > $W/links/target
ln -s target $W/links/rel; ln -s /target $W/links/abs; ln -s rel $W/links/chain; ln -s $long $W/links/long
ln -s loop $W/links/loop; ln -s ../target $W/links/dir/up; ln -s $long $W/links/liar
for t in ext4 ext3 ext2; do
  rm -f $W/k; truncate -s 100M $W/k; mke2fs -q -F -t $t -d $W/links $W/k
  debugfs -w -R 'set_inode_field liar size 100000' $W/k >/dev/null 2>&1
  if $W/l $W/k > $W/log 2>&1; then echo "PASS symlinks, $t"; else echo "FAIL symlinks, $t"; head -15 $W/log; fail=1; fi
done
# new files and folders are readable and writable by every Linux user
gcc -g -Wall -D_FILE_OFFSET_BITS=64 -fsanitize=address,undefined -I$E2/lib -I$SRC/lib tests/modes_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/p || exit 1
for t in ext4 ext3 ext2; do
  rm -f $W/k; truncate -s 100M $W/k; mke2fs -q -F -t $t $W/k; debugfs -w -R 'mkdir d' $W/k >/dev/null 2>&1
  ok=1; $W/p $W/k || ok=0
  for w in d/f:0666 d/sub:0777; do debugfs -R "stat ${w%:*}" $W/k 2>/dev/null | grep -q "Mode: *${w#*:}" || ok=0; done
  if [ $ok = 1 ] && clean $W/k; then echo "PASS new file modes, $t"; else echo "FAIL new file modes, $t"; fail=1; fi
done
# impossible geometry is refused before libext2fs copies bitmaps past its buffers
for bad in "first_data_block 94" "first_data_block 1"; do
  rm -f $W/k; truncate -s 100M $W/k; mke2fs -q -F -t ext4 $W/k
  debugfs -w -R "set_super_value $bad" $W/k >/dev/null 2>&1
  r=$($W/t read $W/k 2>&1); rc=$?
  if [ $rc = 1 ] && echo "$r" | grep -q "open failed"; then echo "PASS refused, $bad"
  else echo "FAIL $bad rc=$rc"; echo "$r" | head -8; fail=1; fi
done
# a file stored in its inode that claims to be longer than that must not be read
rm -rf $W/il; mkdir $W/il; echo small > $W/il/f
rm -f $W/k; truncate -s 100M $W/k; mke2fs -q -F -t ext4 -I 256 -O inline_data -d $W/il $W/k
debugfs -w -R 'set_inode_field f size 30000' $W/k >/dev/null 2>&1
r=$($W/l $W/k inline 2>&1); rc=$?
if [ $rc = 0 ]; then echo "PASS inline file with a false length"; else echo "FAIL inline length rc=$rc"; echo "$r" | head -12; fail=1; fi
rm -rf $W; exit $fail
