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
# Copyright (c) 2026, iXsystems, Inc.
#

. $STF_SUITE/tests/functional/content_generation/content_generation.kshlib

#
# DESCRIPTION:
#	The content generation is the SHA-256 of its documented inputs, as
#	little-endian 64-bit words: the tag ZFSCGN02, the pool's GUID, the
#	object number of the dataset's dsl_dir, the object number, the size,
#	and the birth of each top-level block pointer, 0 for a hole that was
#	never written.  The birth is the logical one, also for a cloned block,
#	whose physical birth is older, except for a block that zfs rewrite -P
#	wrote, whose physical birth counts.
#
# STRATEGY:
#	1. Write a one-block file in a dataset with system attributes, whose
#	   only top-level pointer is its data block.
#	2. Write blocks 0 and 2 of a file with three top-level pointers, a ZPL
#	   version 4 file in 1K dnodes, leaving block 1 a hole never written.
#	3. Clone the one-block file, and rewrite another one-block file with
#	   zfs rewrite -P.
#	4. For each, take the inputs from zpool, zfs, stat and zdb, compute the
#	   hash and compare it with the value.
#

verify_runnable "global"

typeset sa=$TESTPOOL/cgen_fmt_sa legacy=$TESTPOOL/cgen_fmt_legacy

function cleanup
{
	for ds in $sa $legacy; do
		datasetexists $ds && destroy_dataset $ds -r
	done
}
log_onexit cleanup

#
# The object number of a dataset's dsl_dir, from its dsl_dataset object.
#
function dir_obj # dataset
{
	zdb -dddd $TESTPOOL $(get_prop objsetid $1) | \
	    awk '$1 == "dir_obj" { print $3; exit }'
}

#
# Compute the expected value of a file whose top-level pointers are its
# level 0 blocks, nblkptr of them, from zdb: births are "B=logical/physical"
# and a never-written hole is not listed.  With "physical", the physical
# births count, as for blocks that zfs rewrite -P wrote.
#
function expected # dataset file nblkptr recordsize [physical]
{
	typeset obj=$(stat -c %i $2)

	zdb -ddddd $1 $obj | python3 -c '
import hashlib, re, struct, sys
pool, ds, obj, n, rs = (int(a) for a in sys.argv[1:6])
physical = len(sys.argv) > 6
size = None
births = [0] * n
for line in sys.stdin:
    m = re.match(r"\s+size\s+(\d+)$", line)
    if m:
        size = int(m.group(1))
        continue
    m = re.match(r"\s+([0-9a-f]+)\s+L0\s.*\sB=(\d+)(?:/(\d+))?", line)
    if m:
        b = m.group(3) if physical and m.group(3) else m.group(2)
        births[int(m.group(1), 16) // rs] = int(b)
words = [int.from_bytes(b"ZFSCGN02", "little"), pool, ds, obj, size] + births
print(hashlib.sha256(b"".join(struct.pack("<Q", w)
    for w in words)).hexdigest())' $(get_pool_prop guid $TESTPOOL) \
	    $(dir_obj $1) $obj $3 $4 $5
}

log_assert "The content generation is the hash of its documented inputs"

# 1. One top-level pointer.
log_must zfs create -o atime=off -o recordsize=128k $sa
typeset f=$(get_prop mountpoint $sa)/one
log_must dd if=/dev/urandom of=$f bs=64k count=1 status=none
cgen_synced $f
typeset want=$(expected $sa $f 1 131072)
[[ $CGEN == $want ]] || log_fail "$f: value $CGEN, expected $want"

# 2. Three top-level pointers, the middle one a hole never written.
log_must zfs create -o atime=off -o recordsize=128k -o version=4 \
    -o dnodesize=1k $legacy
f=$(get_prop mountpoint $legacy)/three
log_must dd if=/dev/urandom of=$f bs=128k count=1 status=none
log_must dd if=/dev/urandom of=$f bs=128k count=1 seek=2 conv=notrunc \
    status=none
cgen_synced $f
want=$(expected $legacy $f 3 131072)
[[ $CGEN == $want ]] || log_fail "$f: value $CGEN, expected $want"

# 3. A clone of the one-block file, whose logical birth is the clone's txg
# and whose physical birth is the source's, and a physical rewrite.
typeset sdir=$(get_prop mountpoint $sa)
log_must clonefile -f $sdir/one $sdir/clone
cgen_synced $sdir/clone
typeset b=$(cgen_births $sa $sdir/clone)
b=${b#B=}
[[ $b == +([0-9])/+([0-9]) && ${b%/*} != ${b#*/} ]] || \
    log_fail "the clone has no separate physical birth: $b"
want=$(expected $sa $sdir/clone 1 131072)
[[ $CGEN == $want ]] || log_fail "clone: value $CGEN, expected $want"
log_must dd if=/dev/urandom of=$sdir/rewritten bs=64k count=1 status=none
log_must zpool sync $TESTPOOL
log_must zfs rewrite -P $sdir/rewritten
cgen_synced $sdir/rewritten
want=$(expected $sa $sdir/rewritten 1 131072 physical)
[[ $CGEN == $want ]] || log_fail "rewrite -P: value $CGEN, expected $want"

log_pass "The content generation is the hash of its documented inputs"
