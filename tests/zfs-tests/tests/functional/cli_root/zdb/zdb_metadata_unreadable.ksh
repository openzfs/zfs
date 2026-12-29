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
#	The block statistics of zdb -b must not pass for complete when an
#	indirect, dnode or objset block can't be read, because all blocks
#	below it are missing from them.
#
# STRATEGY:
#	1. Create a pool on a file with a dataset and a file in it, and
#	   export it.
#	2. zdb -bb and zdb -Lbb must succeed and report nothing.
#	3. Overwrite every copy of the indirect block of the file, then of
#	   a dnode block, then of the objset block of the dataset, one at
#	   a time.
#	4. zdb -bb and zdb -Lbb must still print the statistics, which now
#	   have fewer blocks, say that one block couldn't be read, and
#	   exit non-zero. With -L nothing else shows that the totals are
#	   wrong. zdb -Lbbc must count the error once.
#

verify_runnable "global"

typeset VDEV_DIR=$TEST_BASE_DIR/zdb_metadata_unreadable
typeset VDEV=$VDEV_DIR/vdev
typeset SAVE=$TEST_BASE_DIR/zdb_metadata_unreadable.save
typeset OUT=$TEST_BASE_DIR/zdb_metadata_unreadable.out
typeset ERR=$TEST_BASE_DIR/zdb_metadata_unreadable.err
typeset MSG="metadata blocks that could not be read:"
typeset FS=$TESTPOOL1/fs

function cleanup
{
	poolexists $TESTPOOL1 && destroy_pool $TESTPOOL1
	log_must rm -rf $VDEV_DIR
	log_must rm -f $OUT $ERR $SAVE.*
}

log_assert "zdb -b reports metadata blocks that can't be read"
log_onexit cleanup

# Run zdb on the exported pool; the exit status is left in $ret.
typeset -i ret
function run_zdb # <option>
{
	zdb -e -p $VDEV_DIR $1 $TESTPOOL1 >$OUT 2>$ERR
	ret=$?
	cat $OUT $ERR
	log_note "zdb $1 exited $ret"
}

function bp_count
{
	awk '/bp count:/ {print $3}' $OUT
}

# Print the DVAs of the first block of a level in an object.
function object_dvas # <object> <level>
{
	zdb -dddddd $FS $1 | awk -v level=$2 '
	    $2 == level {
		for (i = 3; i <= NF; i++)
			if ($i ~ /^0:[0-9a-f]+:[0-9a-f]+$/)
				print $i
		exit
	    }'
}

function objset_dvas
{
	zdb -dddd $FS | awk '
	    /^Dataset / {
		while (match($0, /DVA\[[0-2]\]=<0:[0-9a-f]+:[0-9a-f]+>/)) {
			print substr($0, RSTART + 8, RLENGTH - 9)
			$0 = substr($0, RSTART + RLENGTH)
		}
		exit
	    }'
}

# Save and overwrite, or restore, the blocks at the DVAs. DVA offsets
# start after the 4M of front labels.
function change_blocks # <overwrite|restore> <dva>...
{
	typeset how=$1 dva
	typeset -i i=0 seek count
	shift

	for dva in "$@"; do
		seek=$(((16#$(echo $dva | cut -d: -f2) + 4194304) / 512))
		count=$((16#$(echo $dva | cut -d: -f3) / 512))
		if [[ $how == "restore" ]]; then
			log_must dd if=$SAVE.$i of=$VDEV bs=512 \
			    conv=notrunc seek=$seek
		else
			log_must dd if=$VDEV of=$SAVE.$i bs=512 \
			    skip=$seek count=$count
			log_must dd if=/dev/urandom of=$VDEV bs=512 \
			    conv=notrunc seek=$seek count=$count
		fi
		((i += 1))
	done
}

log_must mkdir -p $VDEV_DIR
log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create -O compression=off $TESTPOOL1 $VDEV
log_must zfs create -o recordsize=8k $FS
log_must dd if=/dev/urandom of=$(get_prop mountpoint $FS)/file bs=8k count=64
sync_pool $TESTPOOL1

typeset obj=$(get_objnum $(get_prop mountpoint $FS)/file)
typeset indirect=$(object_dvas $obj L1)
typeset dnode=$(object_dvas 0 L0)
typeset objset=$(objset_dvas)
log_must zpool export $TESTPOOL1

typeset -i good
for opt in -bb -Lbb -Lbbc; do
	run_zdb $opt
	log_must test $ret -eq 0
	log_mustnot grep -q "$MSG" $ERR
	good=$(bp_count)
done

for kind in indirect dnode objset; do
	eval "typeset dvas=\$$kind"
	log_note "$kind block: $dvas"
	[[ -n "$dvas" ]] || log_fail "no $kind block found"
	change_blocks overwrite $dvas

	for opt in -bb -Lbb -Lbbc; do
		run_zdb $opt
		# Killed by a signal, or nothing said
		(( ret > 0 && ret < 128 )) || \
		    log_fail "zdb $opt exited $ret, unreadable $kind block"
		log_must grep -q "$MSG 1 " $ERR
		log_must test "$(bp_count)" -lt $good
		# With -L there are no leaks to report, only the errors
		[[ $opt == "-bb" ]] || log_must test $ret -eq 3
	done
	log_must test "$(awk '/errno/ {getline; print $2}' $OUT)" -eq 1

	change_blocks restore $dvas
done

run_zdb -bb
log_must test $ret -eq 0
log_must test "$(bp_count)" -eq $good

log_pass "zdb -b reports metadata blocks that can't be read"
