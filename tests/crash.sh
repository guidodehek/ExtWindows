#!/bin/sh
# Power-cut tests for the journal. E2=<native e2fsprogs build> sh tests/crash.sh [runs]
cd "$(dirname "$0")/.." && W=$(mktemp -d) && fail=0; RUNS=${1:-60}
E2=${E2:?}; SRC=${E2SRC:-$E2/../e2fsprogs}
gcc -g -O1 -Wall -D_FILE_OFFSET_BITS=64 -I$E2/lib -I$SRC/lib tests/crash_test.c src/efs.c src/jnl.c \
  $E2/lib/libext2fs.a $E2/lib/libcom_err.a -lpthread -o $W/t || exit 1
export E2FSCK_CONFIG=/dev/null
test_one() { # label mke2fs-args journal-setup
  rm -f $W/base; truncate -s 64M $W/base; mke2fs -q -F $2 $W/base || { echo "mke2fs failed"; fail=1; return; }
  [ -n "$3" ] && { printf 'journal_open %s\njournal_close\n' "$3" > $W/cmd; debugfs -w -f $W/cmd $W/base >/dev/null 2>&1; }
  cp $W/base $W/c; total=$($W/t run $W/c 1 999999999 | awk '{print $4}')
  ok=0; bad=0; replays=0; i=0
  while [ $i -lt $RUNS ]; do
    i=$((i+1)); seed=$((i % 7 + 1)); at=$(( (i * 7919 + i * i * 31) % total + 2 ))
    cp $W/base $W/c; set -- "$1" "$2" "$3" $($W/t run $W/c $seed $at)
    a=$4; b=$5; [ "$6" = 1 ] || { ok=$((ok+1)); continue; }
    cp $W/c $W/linux; cp $W/c $W/ours
    e2fsck -y -E journal_only $W/linux >$W/l1 2>&1; e2fsck -fn $W/linux >$W/l2 2>&1; r1=$?
    r=$($W/t recover $W/ours 2>&1); r2=$?; e2fsck -fn $W/ours >$W/o2 2>&1; r3=$?
    case "$r" in *replayed=1*) replays=$((replays+1));; esac
    h1=$($W/t hash $W/linux); h2=$($W/t hash $W/ours)
    if [ $r1 = 0 ] && [ $r2 = 0 ] && [ $r3 = 0 ] && [ "$h1" = "$h2" ] && { [ "$h1" = "$a" ] || [ "$h1" = "$b" ]; }
    then ok=$((ok+1))
    else bad=$((bad+1)); [ $bad = 1 ] && { echo "seed $seed write $at: e2fsck=$r1 ours=$r2/$r3 '$r' linux=$h1 ours=$h2 allowed=$a,$b"; head -8 $W/l2; head -8 $W/o2; }; fi
  done
  if [ $bad = 0 ]; then echo "PASS $1: $ok crashes, $replays needed our replay, $total writes per run"
  else echo "FAIL $1: $bad of $i"; fail=1; fi
}
test_one "ext4, fresh journal"   "-t ext4" ""
test_one "ext4, journal csum v3" "-t ext4" "-c -v 3"
test_one "ext4, journal csum v2" "-t ext4" "-c -v 2"
test_one "ext3"                  "-t ext3" ""
test_one "ext4 1k blocks"        "-t ext4 -b 1024 -J size=4" ""
test_one "ext4 no metadata_csum" "-t ext4 -O ^metadata_csum" ""
rm -rf $W; exit $fail
