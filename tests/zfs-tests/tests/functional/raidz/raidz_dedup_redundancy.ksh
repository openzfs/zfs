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
#	A copy that a fast dedup entry gained after a RAID-Z expansion,
#	under the entry's pre-expansion birth, was written at the new
#	width.  It must be read at that width: scrubs must not report
#	errors for it, and it must still protect the block when the
#	other copy fails.
#
# STRATEGY:
#	1. Import the raidz_dedup_overrun pool (see raidz_dedup_overrun)
#	   and check that target-2's dedup block pointer has a copy at
#	   the old width (0x30000) and one at the new width (0x2c000).
#	2. Scrub, re-import and scrub again: no read, write or checksum
#	   errors on any vdev, nothing repaired, and every file reads
#	   back as written.
#	3. Re-import, so that reads come from the disks, and inject
#	   checksum errors into target-2's first copy.  target-2 must
#	   read back from its second copy, with the injected errors
#	   counted on the disks and none on the RAID-Z vdev.
#	4. Clear the injection, re-import, scrub: no errors.
#

verify_runnable "global"

typeset -r pool=dedup_overrun
typeset -r blockfiles=$STF_SUITE/tests/functional/raidz/blockfiles

function cleanup
{
	zinject -c all >/dev/null 2>&1
	poolexists $pool && destroy_pool $pool
	rm -rf $workdir
}

function expected_victim
{
	typeset -i b
	for ((b = 0; b < 16; b++)); do
		printf 'victim %02d' $b
		head -c 131063 /dev/zero | tr '\0' V
	done
}

function import_pool
{
	log_must zpool import -d $workdir $pool
}

# The vdev counters of "zpool status -p": pool, raidz1-0, four disks.
function vdev_counts
{
	zpool status -p $pool > $workdir/status
	cat $workdir/status
	awk -v p=$pool '$1 == p || $1 ~ /^raidz/ || index($1, "/") == 1 {
	    print $1, $3, $4, $5 }' $workdir/status > $workdir/counts
}

# No read, write or checksum errors on any vdev of the pool.
function check_no_errors
{
	vdev_counts
	awk '{ n++; if ($2 != 0 || $3 != 0 || $4 != 0) bad = 1 }
	    END { exit (bad || n != 6) }' $workdir/counts ||
	    log_fail "errors on $pool: $(cat $workdir/status)"
	log_must check_pool_status $pool "errors" "No known data errors"
}

function check_files
{
	log_must cmp $workdir/target /$pool/target-1
	log_must cmp $workdir/target /$pool/target-2
	log_must cmp $workdir/victim /$pool/victim/file
}

log_assert "A mixed-width dedup copy on an expanded RAID-Z is read" \
    "at its own width"
workdir=$(mktemp -d $TEST_BASE_DIR/raidz_dedup_redundancy.XXXXXX) ||
    log_fail "cannot create test directory"
log_onexit cleanup

for i in 0 1 2 3; do
	log_must eval "bzcat $blockfiles/raidz_dedup_overrun-$i.dat.bz2" \
	    "> $workdir/dedup_overrun-$i.dat"
done
head -c 131072 /dev/zero | tr '\0' T > $workdir/target
expected_victim > $workdir/victim

# 1. target-2's copies: the old width's ASIZE, then the new width's.
import_pool
log_must eval "zdb -ddddddbbbbbb $pool/ $(get_objnum /$pool/target-2) |
    grep -q 'L0 DVA\[0\]=<0:[0-9a-f]*:30000> DVA\[1\]=<0:[0-9a-f]*:2c000>'"

# 2. Scrubs read both copies and must find nothing wrong.
log_must zpool scrub -w $pool
check_no_errors
log_must zpool export $pool
import_pool
log_must zpool scrub -w $pool
log_must eval "zpool status $pool |" \
    "grep -q 'scrub repaired 0B .* with 0 errors'"
check_no_errors
check_files

# 3. The first copy fails: target-2 must come from the second one.
log_must zpool export $pool
import_pool
log_must zinject -t data -C 0 -e checksum -f 100 \
    /$pool/target-2
log_must cmp $workdir/target /$pool/target-2
log_must zinject -c all
vdev_counts
awk -v p=$pool '
    $1 == p || $1 ~ /^raidz/ { if ($2 != 0 || $3 != 0) bad = 1 }
    index($1, "/") == 1 { if ($2 != 0 || $3 != 0) bad = 1; ck += $4 }
    END { exit (bad || ck == 0) }' $workdir/counts ||
    log_fail "expected checksum errors on the disks only:" \
    "$(cat $workdir/status)"
log_must check_pool_status $pool "errors" "No known data errors"

# 4. With the injection gone, the pool is clean.
log_must zpool clear $pool
log_must zpool export $pool
import_pool
check_files
log_must zpool scrub -w $pool
check_no_errors
log_must zpool export $pool

log_pass "A mixed-width dedup copy on an expanded RAID-Z is read" \
    "at its own width"
