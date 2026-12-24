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

#
# Copyright (c) 2026 by Will Rouesnel. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# Removing a ZAP entry succeeds even if the leaf that it leaves empty can't
# be collapsed into its sibling, because the sibling can't be read.  If a
# rename, unlink or rmdir fails, the name is still there.
#
# STRATEGY:
# For each of rename to another directory, rename over an existing file,
# unlink and rmdir:
# 1. Create a directory with enough entries for a fat ZAP with several
#    leaves.  The last leaf was made by the last split, so it and the leaf it
#    was split from are siblings.
# 2. Export and import the pool, so that no leaf is cached, and make the last
#    leaf unreadable.
# 3. Do the operation on every entry.  It fails for the names in the last
#    leaf.  All others are removed, which empties the sibling of that leaf.
# 4. Clear the error, and export and import the pool.  The names that are
#    left must be exactly those for which the operation failed, and all files
#    must have the right contents.
# 5. Remove the names that are left.  Now that the last leaf can be read, the
#    ZAP must shrink to a single leaf.
# 6. Remove the directory.  No object may be left behind without a name.
#

verify_runnable "global"

NR=600
FS=$TESTPOOL/$TESTFS/shrink003
FAILED=$TEST_BASE_DIR/zap_shrink_003.failed
FOUND=$TEST_BASE_DIR/zap_shrink_003.found

function cleanup
{
	zinject -c all >/dev/null 2>&1
	log_must restore_tunable ZAP_MICRO_MAX_SIZE
	datasetexists $FS && destroy_dataset $FS -r
	rm -f $FAILED $FOUND
}

function reimport
{
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
}

function count_objects
{
	zfs get -Hpo value userobjused@0 $FS
}

# Create $DIR with NR files or directories, and make its last leaf unreadable.
function setup_dir
{
	typeset kind=$1 stats obj last
	typeset -i i

	log_must mkdir $DIR
	for ((i = 1; i <= NR; i++)); do
		if [[ $kind == dir ]]; then
			mkdir $DIR/f$i
		else
			echo f$i >$DIR/f$i
		fi || log_fail "creating $DIR/f$i"
	done
	sync_pool $TESTPOOL

	obj=$(get_objnum $DIR)
	stats=$(zdb -v -O $FS ${DIR##*/})
	# With the pointer table in the header, all other blocks are leaves.
	[[ "$stats" == *"zt_numblks: 0"* ]] ||
	    log_fail "not a fat ZAP with an embedded pointer table: $stats"
	last=$(echo "$stats" | awk '/Total blocks:/ { print $NF - 1; exit }')
	log_note "object $obj, the last leaf is block $last"
	log_must test $last -gt 2

	reimport
	log_must zinject -b $(printf "%x:%x:0:%x" \
	    $(get_prop objsetid $FS) $obj $last) -e io $TESTPOOL
}

# Do $1 on all entries, and write the names of those that failed to $FAILED.
function remove_all
{
	typeset op=$1
	typeset -i i

	: >$FAILED
	for ((i = 1; i <= NR; i++)); do
		case $op in
		rename)
			mv $DIR/f$i $DST/f$i
			;;
		over)
			# Only a removal can empty the leaf, so remove the new
			# file after it has replaced the old one.
			echo new$i >$DST/f$i && mv -f $DST/f$i $DIR/f$i &&
			    rm -f $DIR/f$i
			;;
		unlink)
			rm -f $DIR/f$i
			;;
		rmdir)
			rmdir $DIR/f$i
			;;
		esac 2>/dev/null || echo f$i >>$FAILED
	done
}

# Every file in directory $1 contains its own name, with the prefix f
# replaced by $2.
function check_contents
{
	typeset f line

	for f in $1/*; do
		[[ -f $f ]] || continue
		line=
		read line <$f
		[[ "$line" == "$2${f##*/f}" ]] ||
		    log_fail "$f contains '$line'"
	done
}

function test_op
{
	typeset op=$1 kind=file leaves
	typeset -i objs nfailed

	log_note "=== $op"
	[[ $op == rmdir ]] && kind=dir
	reimport
	objs=$(count_objects)
	log_must mkdir $DST
	setup_dir $kind
	remove_all $op
	log_must test $(zinject | awk -v p=$TESTPOOL \
	    '$2 == p { print $NF }') -gt 0
	log_must zinject -c all
	reimport

	ls $DIR | sort >$FOUND
	sort -o $FAILED $FAILED
	nfailed=$(wc -l <$FAILED)
	log_note "$op: $nfailed of $NR failed, $(wc -l <$FOUND) names left"
	log_must test $nfailed -gt 0
	log_must test $nfailed -lt $NR
	log_must diff $FAILED $FOUND
	check_contents $DIR f
	case $op in
	rename)
		log_must test $(ls $DST | wc -l) -eq $((NR - nfailed))
		check_contents $DST f
		;;
	over)
		check_contents $DST new
		;;
	esac

	if [[ $op == rmdir ]]; then
		log_must eval "(cd $DIR && xargs rmdir) <$FAILED"
	else
		log_must eval "(cd $DIR && xargs rm) <$FAILED"
	fi
	sync_pool $TESTPOOL
	leaves=$(zdb -v -O $FS ${DIR##*/} |
	    awk '/Leaf blocks:/ { print $NF; exit }')
	log_must test "$leaves" == 1

	log_must rmdir $DIR
	log_must rm -r $DST
	reimport
	log_must test $(count_objects) -eq $objs
}

log_onexit cleanup

log_assert "Removing a ZAP entry succeeds if the ZAP can't be shrunk"

# Use a fat ZAP for more than 63 entries
log_must save_tunable ZAP_MICRO_MAX_SIZE
log_must set_tunable32 ZAP_MICRO_MAX_SIZE 4096

log_must zfs create $FS
MNT=$(get_prop mountpoint $FS)
DIR=$MNT/dir
DST=$MNT/dst

for op in rename over unlink rmdir; do
	test_op $op
done

log_pass "Removing a ZAP entry succeeds if the ZAP can't be shrunk"
