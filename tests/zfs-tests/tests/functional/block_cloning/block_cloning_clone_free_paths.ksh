#!/bin/ksh -p
# SPDX-License-Identifier: CDDL-1.0
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# https://opensource.org/license/CDDL-1.0.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/block_cloning/block_cloning.kshlib

#
# DESCRIPTION:
#	A block cloned into and then freed in the same txg, while the
#	previous txg still syncs a buffered write of that block, must
#	behave like any freed block on the ZIL, mmap and copy paths: a
#	ZIL commit of a write logged for the block (immediate and
#	indirect, logged before and after the clone and free), an mmap
#	page-in and an mmap store, and copy_file_range's plain-copy
#	fallback into and out of the block.
#
#	Without the fix the dbuf stays DB_NOFILL without its clone record
#	and reads of the block fail with EIO; zfs_get_data() then fails
#	VERIFY(error == 0 || error == ENOENT) in debug builds.
#
# STRATEGY:
#	1. Create a pool on one file vdev; one fdatasync first so the
#	   dataset's ZIL exists (its creation waits for a txg sync).
#	2. Per variant, on block B = block 1 (offset 128K) of a 2-block
#	   file: in txg N-1 write 8K into B, delay the vdev's I/O with
#	   zinject and sync in the background until N-1 is syncing. In txg
#	   N clone a block into B, free B, and run the variant's operation.
#	   A run counts only if N-1 still synced after the operation and
#	   everything went to N; others are repeated on a new file.
#	3. Every operation must succeed (no EIO, SIGBUS, hang) and every
#	   file must hold the expected content, also after export/import.
#	4. zdb -b and a scrub find no errors.
#

verify_runnable "global"

claim="A cloned block freed in the same txg works on ZIL, mmap and copy paths"

typeset -i BS=131072
typeset -i WSIZE=8192
typeset -i ISIZE=65536
typeset WORK=$TEST_BASE_DIR/bclone_free_paths
typeset VDEV=$WORK/vdev
typeset PY=$WORK/op.py
typeset SYNC_PID=

function cleanup
{
	zinject -c all >/dev/null 2>&1
	[[ -n $SYNC_PID ]] && wait $SYNC_PID
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
	restore_tunable TXG_HISTORY
	rm -rf $WORK
}

function txg_state
{
	kstat_pool $TESTPOOL txgs | awk -v t=$1 '$1 == t { print $3 }'
}

function open_txg
{
	kstat_pool $TESTPOOL txgs | awk '$3 == "O" { t = $1 } END { print t }'
}

function wait_syncing
{
	typeset txg=$1
	typeset -i i

	for i in {1..300}; do
		case $(txg_state $txg) in
		S) return 0 ;;
		C) return 1 ;;
		esac
		sleep 0.1
	done
	return 1
}

function write_at # SRC FILE OFF COUNT
{
	dd if=$1 of=$2 bs=$4 count=1 seek=$(($3 / $4)) conv=notrunc \
	    2>&1 >/dev/null
}

# Clone the donor's block into B. FICLONERANGE on Linux (fails rather
# than copying); copy_file_range on FreeBSD, which clones a whole
# aligned block (checked once in setup).
function clone_into_b # FILE
{
	if is_linux; then
		clonefile -r /$TESTPOOL/donor $1 0 $BS $BS
	else
		clonefile -f /$TESTPOOL/donor $1 0 $BS $BS
	fi
}

function start_slow_sync # TXG
{
	log_must zinject -d $VDEV -D 1000:4 -T write $TESTPOOL
	zpool sync $TESTPOOL &
	SYNC_PID=$!
	log_must wait_syncing $1
}

function stop_slow_sync
{
	log_must zinject -c all
	log_must wait $SYNC_PID
	SYNC_PID=
}

# Run op.py (fdatasync, mmap_read, mmap_store); a hang fails the test.
function op
{
	timeout 120 python3 $PY "$@"
}

function zeros # BYTES
{
	dd if=/dev/zero bs=$1 count=1 2>/dev/null
}

function expected # VARIANT
{
	case $1 in
	zil_copy|zil_indirect|mmap_read|cfr_from)
		zeros $((2 * BS)) ;;
	zil_after)
		dd if=$WORK/old bs=$BS count=1 2>/dev/null
		cat $WORK/cc ;;
	zil_after_ind)
		dd if=$WORK/old bs=$BS count=1 2>/dev/null
		cat $WORK/ee ;;
	mmap_store)
		zeros $BS
		cat $WORK/cc
		zeros $((BS - WSIZE)) ;;
	mmap_store_t128)
		dd if=$WORK/old bs=$BS count=1 2>/dev/null
		cat $WORK/cc
		zeros $((BS - WSIZE)) ;;
	cfr_into)
		dd if=$WORK/old bs=$BS count=1 2>/dev/null
		dd if=/$TESTPOOL/donor bs=$WSIZE count=1 2>/dev/null ;;
	esac
}

function run_variant # VARIANT FILE
{
	typeset variant=$1 file=$2
	typeset prev txg

	log_note "variant $variant on $file"
	log_must cp $WORK/old $file
	log_must sync_pool $TESTPOOL
	prev=$(open_txg)
	log_must write_at $WORK/cc $file $BS $WSIZE
	if [[ $(open_txg) != $prev ]]; then
		log_note "txg $prev closed during the write, repeating"
		log_must rm -f $file
		return 1
	fi
	start_slow_sync $prev

	txg=$(open_txg)
	case $variant in
	zil_copy)
		# a write logged for B (WR_NEED_COPY), then the clone and
		# free; the commit's zfs_get_data() reads B
		log_must write_at $WORK/cc $file $BS $WSIZE
		log_must clone_into_b $file
		log_must truncate -s 0 $file
		log_must truncate -s $((2 * BS)) $file
		log_must op fdatasync $file ;;
	zil_indirect)
		# the same with a WR_INDIRECT record: dmu_sync() of B
		log_must write_at $WORK/ee $file $BS $ISIZE
		log_must clone_into_b $file
		log_must truncate -s 0 $file
		log_must truncate -s $((2 * BS)) $file
		log_must op fdatasync $file ;;
	zil_after)
		log_must clone_into_b $file
		log_must truncate -s $BS $file
		log_must write_at $WORK/cc $file $BS $WSIZE
		log_must op fdatasync $file ;;
	zil_after_ind)
		log_must clone_into_b $file
		log_must truncate -s $BS $file
		log_must write_at $WORK/ee $file $BS $ISIZE
		log_must op fdatasync $file ;;
	mmap_read)
		log_must clone_into_b $file
		log_must truncate -s 0 $file
		log_must truncate -s $((2 * BS)) $file
		log_must eval "op mmap_read $file $BS $BS > $WORK/got"
		log_must cmp $WORK/got $WORK/zero ;;
	mmap_store)
		log_must clone_into_b $file
		log_must truncate -s 0 $file
		log_must truncate -s $((2 * BS)) $file
		log_must op mmap_store $file $BS $WORK/cc ;;
	mmap_store_t128)
		log_must clone_into_b $file
		log_must truncate -s $BS $file
		log_must truncate -s $((2 * BS)) $file
		log_must op mmap_store $file $BS $WORK/cc ;;
	cfr_into)
		# 8K is not a whole block: copy_file_range falls back to a
		# plain copy, a partial write into B
		log_must clone_into_b $file
		log_must truncate -s $BS $file
		log_must clonefile -f /$TESTPOOL/donor $file 0 $BS $WSIZE ;;
	cfr_from)
		log_must clone_into_b $file
		log_must truncate -s 0 $file
		log_must truncate -s $((2 * BS)) $file
		log_must rm -f /$TESTPOOL/got
		log_must clonefile -f $file /$TESTPOOL/got $BS 0 $WSIZE
		log_must eval "zeros $WSIZE | cmp -s - /$TESTPOOL/got" ;;
	esac
	typeset done_state=$(txg_state $prev) done_txg=$(open_txg)
	stop_slow_sync

	expected $variant > $WORK/expect.$variant
	log_must cmp $file $WORK/expect.$variant
	if [[ $done_state != S || $done_txg != $txg ]]; then
		log_note "txg $prev $done_state, open txg $txg -> $done_txg" \
		    "after the operation, repeating"
		return 1
	fi
	return 0
}

log_assert $claim
log_onexit cleanup

log_must rm -rf $WORK
log_must mkdir -p $WORK
cat > $PY <<'EOF'
import mmap, os, sys
op = sys.argv[1]
if op == "fdatasync":
    fd = os.open(sys.argv[2], os.O_RDWR)
    (getattr(os, "fdatasync", None) or os.fsync)(fd)
    os.close(fd)
elif op == "mmap_read":
    off, n = int(sys.argv[3]), int(sys.argv[4])
    fd = os.open(sys.argv[2], os.O_RDONLY)
    m = mmap.mmap(fd, 0, mmap.MAP_SHARED, mmap.PROT_READ)
    sys.stdout.buffer.write(m[off:off + n])
    m.close(); os.close(fd)
elif op == "mmap_store":
    off = int(sys.argv[3])
    data = open(sys.argv[4], "rb").read()
    fd = os.open(sys.argv[2], os.O_RDWR)
    m = mmap.mmap(fd, 0, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    m[off:off + len(data)] = data
    m.flush()
    m.close(); os.close(fd)
else:
    sys.exit("bad op " + op)
EOF
log_must save_tunable TXG_HISTORY
log_must set_tunable32 TXG_HISTORY 100
log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create -o feature@block_cloning=enabled \
    -O recordsize=128K -O compression=off $TESTPOOL $VDEV
log_must eval "kstat_pool $TESTPOOL txgs | grep -q ."

log_must dd if=/dev/urandom of=/$TESTPOOL/donor bs=$BS count=1
log_must dd if=/dev/urandom of=$WORK/old bs=$BS count=2
log_must dd if=/dev/zero of=$WORK/zero bs=$BS count=1
log_must eval "dd if=/dev/zero bs=$WSIZE count=1 2>/dev/null |
    tr '\\0' '\\314' > $WORK/cc"
log_must eval "dd if=/dev/zero bs=$ISIZE count=1 2>/dev/null |
    tr '\\0' '\\356' > $WORK/ee"
log_must sync_pool $TESTPOOL
# The aligned copy_file_range clones on this platform.
log_must clonefile -f /$TESTPOOL/donor /$TESTPOOL/probe 0 0 $BS
log_must sync_pool $TESTPOOL
log_must test "$(get_same_blocks $TESTPOOL donor $TESTPOOL probe)" = "0"
log_must rm -f /$TESTPOOL/probe
# Create the ZIL now; its first commit waits for a txg sync.
log_must cp $WORK/old /$TESTPOOL/prewarm
log_must op fdatasync /$TESTPOOL/prewarm
log_must sync_pool $TESTPOOL
typeset -i used0=$(get_pool_prop bcloneused $TESTPOOL)

typeset variants="zil_copy zil_indirect zil_after zil_after_ind mmap_read \
    mmap_store mmap_store_t128 cfr_into cfr_from"
typeset tries=
for v in $variants; do
	typeset -i n=0 try=0
	while (( n < 2 )); do
		(( ++try <= 6 )) || log_fail "variant $v: only $n of $try" \
		    "runs exercised the sequence"
		run_variant $v /$TESTPOOL/file.$v.$try && (( ++n ))
	done
	tries="$tries $v:$try"
done

log_must zpool export $TESTPOOL
log_must zpool import -d $WORK $TESTPOOL
for f in /$TESTPOOL/file.*; do
	v=${f#/$TESTPOOL/file.}
	log_must cmp $f $WORK/expect.${v%.*}
done

log_must rm -f /$TESTPOOL/file.* /$TESTPOOL/prewarm /$TESTPOOL/got
log_must sync_pool $TESTPOOL
log_must test $(get_pool_prop bcloneused $TESTPOOL) -eq $used0
log_must zdb -b $TESTPOOL
log_must zpool scrub -w $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "No known data errors"

log_note "runs for 2 that exercised the sequence:$tries"
log_pass $claim
