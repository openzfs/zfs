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

#
# DESCRIPTION:
#	The block statistics of zdb -b must not pass for complete when
#	entries of the dedup table can't be read.
#
# STRATEGY:
#	For a legacy and a fast dedup table:
#	1. Create a pool on a file with three copies of a file, so that
#	   their blocks have entries in the DDT ZAP of the duplicate class,
#	   and export it.
#	2. zdb -bb and zdb -Lbb must succeed and count two of the three
#	   references of each block as deduplicated.
#	3. Overwrite every copy of the ZAP leaf that holds the entries.
#	4. zdb -bb and zdb -Lbb must still print the statistics, say how
#	   many block pointers had no readable entry, and exit non-zero.
#	   With -L nothing else shows that the totals are wrong.
#

verify_runnable "global"

typeset VDEV_DIR=$TEST_BASE_DIR/zdb_ddt_unreadable
typeset VDEV=$VDEV_DIR/vdev
typeset SEED=$TEST_BASE_DIR/zdb_ddt_unreadable.seed
typeset OUT=$TEST_BASE_DIR/zdb_ddt_unreadable.out
typeset ERR=$TEST_BASE_DIR/zdb_ddt_unreadable.err
typeset -i BLOCKS=16

function cleanup
{
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	log_must rm -rf $VDEV_DIR
	log_must rm -f $SEED $OUT $ERR
	log_must restore_tunable DEDUP_LOG_TXG_MAX
	log_must restore_tunable DEDUP_LOG_FLUSH_ENTRIES_MIN
}

log_assert "zdb -b reports dedup table entries that can't be read"

# Flush the DDT log every txg, so the entries land in the ZAP.
log_must save_tunable DEDUP_LOG_TXG_MAX
log_must save_tunable DEDUP_LOG_FLUSH_ENTRIES_MIN
log_onexit cleanup
log_must set_tunable32 DEDUP_LOG_TXG_MAX 1
log_must set_tunable32 DEDUP_LOG_FLUSH_ENTRIES_MIN 100000

# Run zdb on the exported pool; the exit status is left in $ret.
typeset -i ret
function run_zdb # <option>
{
	zdb -e -p $VDEV_DIR $1 $TESTPOOL1 >$OUT 2>$ERR
	ret=$?
	cat $OUT $ERR
	log_note "zdb $1 exited $ret"
}

function deduped_blocks
{
	awk '/bp deduped:/ { for (i = 1; i < NF; i++)
	    if ($i == "ref>1:") print $(i + 1) }' $OUT
}

function test_unreadable # <fast_dedup feature state>
{
	typeset dir=1 obj dvas dva opt
	typeset -i i

	log_note "feature@fast_dedup=$1"
	log_must truncate -s $MINVDEVSIZE $VDEV
	log_must zpool create -o feature@fast_dedup=$1 -O dedup=on \
	    -O compression=off -O recordsize=128k $TESTPOOL1 $VDEV
	typeset mnt=$(get_prop mountpoint $TESTPOOL1)

	# dd rather than cp, so that the copies are written and not cloned
	for i in 1 2 3; do
		log_must dd if=$SEED of=$mnt/f$i bs=128k
		sync_pool $TESTPOOL1
	done
	sync_pool $TESTPOOL1
	log_must eval "zdb -D $TESTPOOL1 | \
	    grep -q 'DDT-sha256-zap-duplicate:.*entries=$BLOCKS'"

	if [[ $(get_pool_prop feature@fast_dedup $TESTPOOL1) == "active" ]]
	then
		dir=$(zdb -dddd $TESTPOOL1 1 | \
		    awk '/DDT-sha256 / {print $NF}')
	fi
	obj=$(zdb -dddd $TESTPOOL1 $dir | \
	    awk '/DDT-sha256-zap-duplicate/ {print $NF}')
	[[ -n "$obj" ]] || log_fail "no DDT ZAP for the duplicate class"
	log_must zpool export $TESTPOOL1

	for opt in -bb -Lbb; do
		run_zdb $opt
		log_must test $ret -eq 0
		log_must test "$(deduped_blocks)" -eq $((2 * BLOCKS))
	done

	# Block 0 is the ZAP header, the next one its only leaf. Overwrite
	# every copy (DVA offsets start after the 4M of front labels).
	dvas=$(zdb -e -p $VDEV_DIR -dddddd $TESTPOOL1 $obj | awk '
	    $2 == "L0" && $1 != "0" {
		for (i = 3; i <= NF; i++)
			if ($i ~ /^0:[0-9a-f]+:[0-9a-f]+$/)
				print $i
		exit
	    }')
	log_note "leaf of DDT ZAP $obj: $dvas"
	[[ -n "$dvas" ]] || log_fail "no leaf found in DDT ZAP $obj"
	for dva in $dvas; do
		typeset off=$(echo $dva | cut -d: -f2)
		typeset asize=$(echo $dva | cut -d: -f3)
		log_must dd if=/dev/urandom of=$VDEV bs=512 conv=notrunc \
		    seek=$(((16#$off + 4194304) / 512)) \
		    count=$((16#$asize / 512))
	done

	for opt in -bb -Lbb; do
		run_zdb $opt
		# Killed by a signal, or nothing said
		(( ret > 0 && ret < 128 )) || \
		    log_fail "zdb $opt exited $ret with an unreadable DDT leaf"
		log_must grep -q "bp count:" $OUT
		log_must grep -q "could not be read for $((3 * BLOCKS)) block" \
		    $ERR
	done
	# Nothing but the unreadable entries is wrong here
	log_must test $ret -eq 3

	log_must zpool import -d $VDEV_DIR $TESTPOOL1
	destroy_pool $TESTPOOL1
	log_must rm -f $VDEV
}

log_must mkdir -p $VDEV_DIR
log_must dd if=/dev/urandom of=$SEED bs=128k count=$BLOCKS

for fast_dedup in disabled enabled; do
	test_unreadable $fast_dedup
done

log_pass "zdb -b reports dedup table entries that can't be read"
