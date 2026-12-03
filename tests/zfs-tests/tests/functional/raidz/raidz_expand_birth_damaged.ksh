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
#	An expanded RAID-Z reads a block with the logical width that its
#	block pointer's physical birth selects.  A block written before
#	the expansion whose recorded birth is after it, with its sectors
#	intact, must still read back: the read is retried with the
#	widths the vdev has had whose allocation size matches the DVA.
#
# STRATEGY:
#	1. Import the stored pool and check that block 3 of fs/file has
#	   a pre-expansion DVA (ASIZE 0x30000) and a physical birth after
#	   the expansion.
#	2. Read the file, send a snapshot of it, scrub, and re-import:
#	   the contents must be right throughout, with no errors on any
#	   device and none in the pool.
#	3. With a checksum error injected into the file, the read must
#	   still fail with EIO and be reported; once the injection is
#	   cleared, the file must read back again.
#
# The pool birth_damaged_rz was created by
# "zpool create -o ashift=12 -O compression=off -O recordsize=128k fz
# raidz1 d0 d1 d2" on 64 MiB files.  fs/file was written as eight 128K
# blocks of "raidz_birth_damaged block N"; the pool was expanded to four
# disks; the first 64K of block 5 was rewritten as "... block 5 v2" and,
# as its parent was written, block 3's physical birth was set to that
# txg (49) by a test-only hook, with the parent checksum valid.  The
# pool was then imported as birth_damaged_rz.
#

verify_runnable "global"

typeset -r pool=birth_damaged_rz
typeset -r blockfiles=$STF_SUITE/tests/functional/raidz/blockfiles

function cleanup
{
	zinject -c all >/dev/null 2>&1
	poolexists $pool && destroy_pool $pool
	rm -rf $workdir
}

# 128K (or $2 bytes) of the line $1, repeated
function lines
{
	awk -v s="$1" 'BEGIN { for (i = 0; i < 6000; i++) print s }' |
	    head -c ${2:-131072}
}

function expected_file
{
	typeset -i b
	for ((b = 0; b < 8; b++)); do
		if ((b == 5)); then
			lines "raidz_birth_damaged block 5 v2" 65536
			lines "raidz_birth_damaged block 5" | tail -c 65536
		else
			lines "raidz_birth_damaged block $b"
		fi
	done
}

# No read, write or checksum errors on any vdev of the pool.
function check_no_errors # pool
{
	typeset p=$1

	zpool status -p $p > $workdir/status
	awk -v p=$p '
	    $1 == p || $1 ~ /^raidz/ || index($1, "/") == 1 {
		n++; if ($3 != 0 || $4 != 0 || $5 != 0) bad = 1 }
	    END { exit (bad || n != 6) }' $workdir/status ||
	    log_fail "errors on $p: $(cat $workdir/status)"
	log_must check_pool_status $p "errors" "No known data errors"
}

log_assert "An expanded RAID-Z reads a block whose birth names another width"
workdir=$(mktemp -d $TEST_BASE_DIR/raidz_expand_birth_damaged.XXXXXX) ||
    log_fail "cannot create test directory"
log_onexit cleanup

log_must eval "bzcat $blockfiles/raidz_birth_damaged.dat.bz2 |" \
    "tar xf - -C $workdir"
expected_file > $workdir/expected
[[ $(wc -c < $workdir/expected) -eq 1048576 ]] ||
    log_fail "expected contents: $(wc -c < $workdir/expected) bytes"
typeset -r file=$workdir/root/fz/fs/file

# 1. Block 3 (offset 0x60000): pre-expansion ASIZE, post-expansion birth.
log_must eval "zdb -e -p $workdir -ddddd $pool/fs |" \
    "grep -E '^ *60000 +L0 0:150000:30000 .* B=10/49 '"

# 2. Read, send, scrub, re-import.
log_must zpool import -d $workdir -o cachefile=none -R $workdir/root $pool
log_must cmp $workdir/expected $file
check_no_errors $pool
log_must zfs snapshot $pool/fs@snap
log_must eval "zfs send $pool/fs@snap > $workdir/stream"
log_must zpool scrub -w $pool
log_must eval "zpool status $pool | grep -q 'scrub repaired 0B .* with 0 errors'"
check_no_errors $pool
log_must zpool export $pool
log_must zpool import -d $workdir -o cachefile=none -R $workdir/root $pool
log_must cmp $workdir/expected $file
log_must cmp $workdir/expected $workdir/root/fz/fs/.zfs/snapshot/snap/file
check_no_errors $pool

# 3. A block that fails at every width still fails, and is reported.
# Re-import first, so that the read comes from the disks.
log_must zpool export $pool
log_must zpool import -d $workdir -o cachefile=none -R $workdir/root $pool
log_must zinject -t data -e checksum -f 100 $file
log_mustnot dd if=$file of=/dev/null bs=128k skip=3 count=1
log_must zinject -c all
log_must zpool status -v $pool
log_must eval "zpool status -v $pool | grep -q 'Permanent errors'"
log_must zpool clear $pool
log_must zpool export $pool
log_must zpool import -d $workdir -o cachefile=none -R $workdir/root $pool
log_must cmp $workdir/expected $file
log_must zpool scrub -w $pool
check_no_errors $pool
log_must zpool export $pool

log_pass "An expanded RAID-Z reads a block whose birth names another width"
