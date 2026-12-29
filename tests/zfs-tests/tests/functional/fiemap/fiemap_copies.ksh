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
# Copyright (c) 2026 by the OpenZFS project.  All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/fiemap/fiemap.kshlib

#
# DESCRIPTION:
#	By default FIEMAP reports the first DVA of each block.  With
#	FIEMAP_FLAG_COPIES it reports every DVA, each at its own
#	physical offset, and no copy's extent spans a hole.  A map
#	that does not fit in the array ends at a block boundary, and
#	continuing from there misses no copy.
#
# STRATEGY:
#	1. One record on a copies=2 dataset maps one extent by default
#	   and two with -C, at different physical offsets.
#	2. Write every other record of a 4 MiB copies=2 file with no
#	   sync between, so the second copies of neighbouring records
#	   are likely adjacent on disk.  With -C every extent is one
#	   written record, each record appears twice, and a count
#	   request agrees.  An extent spanning a hole would claim the
#	   hole holds data.
#	3. Map a copies=2 file of 8 records with -C -N and an array of
#	   7, each time from the end of the last extent.  The calls
#	   return 6, 6 and 4 extents.  Together they report both
#	   copies of each record once, at the offsets one large map
#	   gives, and LAST only on the final extent.
#

verify_runnable "global"

claim="FIEMAP_FLAG_COPIES reports every copy of a block."
log_assert $claim

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
}
log_onexit cleanup

# Logical and physical offset of each extent in the output $1, sorted.
function offsets
{
	echo "$1" | awk '/^ext / { print $2, $3 }' | sort
}

log_must zpool create -O recordsize=128k -O compression=off \
    $TESTPOOL $DISKS
log_must zfs create -o copies=2 $TESTPOOL/c2

typeset f=/$TESTPOOL/c2/f
log_must file_write -o create -f $f -b 131072 -c 1 -d R
log_must sync_pool $TESTPOOL

log_must test "$(fiemap_nr_extents $f)" -eq 1
log_must test "$(fiemap_nr_extents -C $f)" -eq 2
typeset phys=$(fiemap_physical -C $f)
log_mustnot test "${phys% *}" = "${phys#* }"

typeset g=/$TESTPOOL/c2/gaps
typeset -i i=0
while (( i < 32 )); do
	log_must file_write -o overwrite -f $g -b 131072 \
	    -s $((i * 131072)) -c 1 -d R
	(( i += 2 ))
done
log_must sync_pool $TESTPOOL

log_must test "$(fiemap_nr_extents -C $g)" -eq 32
log_must eval "fiemap -C $g | awk '
    \$1 == \"ext\" && (\$2 % 262144 != 0 || \$4 != 131072) { bad = 1 }
    \$1 == \"error\" { bad = 1 }
    END { exit bad }'"
log_must test "$(fiemap_mapped -C -c 0 $g)" -eq 32

typeset h=/$TESTPOOL/c2/pages
log_must file_write -o create -f $h -b 131072 -c 8 -d R
log_must sync_pool $TESTPOOL

typeset whole=$(fiemap -C -N $h)
fiemap_check_output "$whole" -C -N $h
log_must test "$(echo "$whole" | grep -c '^ext ')" -eq 16
log_must eval "offsets \"\$whole\" | uniq | awk '
    { n[\$1]++ }
    END { for (l in n) if (n[l] == 2) ok++; exit (ok != 8) }'"

typeset out pages
typeset -i start=0 from=0 n
for n in 6 6 4; do
	from=$start
	out=$(fiemap -C -N -c 7 -s $from $h)
	fiemap_check_output "$out" -C -N -c 7 -s $from $h
	log_must test "$(echo "$out" | grep -c '^ext ')" -eq $n
	pages+="$out"$'\n'
	start=$(echo "$out" | awk '/^ext / { e = $2 + $4 } END { print e }')
done
log_must test "$(echo $(offsets "$pages"))" = "$(echo $(offsets "$whole"))"
log_must test "$(echo "$pages" | grep -cw last)" -eq 1
log_must fiemap_ends_last -C -N -c 7 -s $from $h

log_pass $claim
