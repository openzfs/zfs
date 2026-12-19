#!/bin/ksh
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
# Copyright (c) 2017 by Lawrence Livermore National Security, LLC.
# Copyright (c) 2023 by Findity AB
#

. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# Description:
# Verify that receiving a raw encrypted stream, with a FREEOBJECTS
# removing all existing objects in a block followed by an OBJECT write
# to the same block, does not result in a panic.
#
# Strategy:
# 1. Create a new encrypted filesystem
# 2. Create file f1 as the first object in a dnode block
# 3. Take snapshot A
# 4. Create file f2 as the second object in the same block
# 5. Delete f1
# 6. Take snapshot B
# 7. Receive a full raw encrypted send of A
# 8. Receive an incremental raw send of B
#
verify_runnable "both"

# Reuse one CPU's dnode allocation chunk across the snapshot.
if is_linux || is_freebsd; then
	log_must pin_to_single_cpu $$
fi

function create_object_with_offset
{
	typeset listing

	file=$1
	offset=$2

	# A dnode block holds 32 legacy-sized objects.
	tries=100
	for ((i=0; i<$tries; i++)); do
		log_must touch "$file"
		listing=$(ls -di "$file") || log_fail "Cannot stat $file"
		read -r onum _ <<< "$listing"
		[[ $onum == [1-9]*([0-9]) ]] ||
		    log_fail "Invalid object number for $file"

		if [[ $((onum % 32)) -ne $offset ]] ; then
			log_must rm -f "$file"
		else
			break
		fi
	done
	if [[ $i -eq $tries ]]; then
		log_fail "Failed to create object with block offset $offset"
	fi
}

log_assert "FREEOBJECTS followed by OBJECT in encrypted stream does not crash"

sendds=sendencfods
recvds=recvencfods
keyfile=/$POOL/keyencfods
f1=/$POOL/$sendds/f1
f2=/$POOL/$sendds/f2

function cleanup
{
	datasetexists $POOL/$recvds && destroy_dataset $POOL/$recvds -r
	datasetexists $POOL/$sendds && destroy_dataset $POOL/$sendds -r
	rm -f $keyfile
}

log_onexit cleanup

log_must eval "echo 'password' > $keyfile"

#
# xattr=sa and dnodesize=legacy for sequential object numbers, see
# note in send_freeobjects.ksh.
#
log_must zfs create -o xattr=sa -o dnodesize=legacy -o encryption=on \
	-o keyformat=passphrase -o keylocation=file://$keyfile $POOL/$sendds

create_object_with_offset $f1 0
first_object=$onum
log_must zfs snap $POOL/$sendds@A
create_object_with_offset $f2 1
log_must test $onum -eq $((first_object + 1))
log_note "Using objects $first_object and $onum"
log_must rm $f1
log_must zfs snap $POOL/$sendds@B

log_must eval "zfs send -w $POOL/$sendds@A | zfs recv $POOL/$recvds"
log_must eval "zfs send -w -i $POOL/$sendds@A $POOL/$sendds@B |" \
	"zfs recv $POOL/$recvds"

log_pass "FREEOBJECTS followed by OBJECT in encrypted stream did not crash"
