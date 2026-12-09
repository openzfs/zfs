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
#	The content generation works for every block tree shape and for
#	dataset properties that change how blocks are stored.
#
# STRATEGY:
#	For datasets with the default properties, no compression, dedup
#	and encryption, create files that are empty, embedded, one block,
#	sparse with holes at several levels, and many blocks deep.  Check
#	with zdb that the small file is embedded wherever compression is on
#	and the dataset is not encrypted.  For each file check that the
#	value is stable, survives a metadata change and changes with the
#	content.
#

verify_runnable "global"

typeset props=(
    ""
    "-o compression=off"
    "-o checksum=sha256 -o dedup=on"
    "-o encryption=on -o keyformat=passphrase -o keylocation=prompt"
)

function cleanup
{
	for i in {0..3}; do
		datasetexists $TESTPOOL/cgen$i && \
		    destroy_dataset $TESTPOOL/cgen$i
	done
}
log_onexit cleanup

log_assert "The content generation works for every block layout"

typeset -i i=0
for p in "${props[@]}"; do
	typeset ds=$TESTPOOL/cgen$i
	if [[ $p == *encryption* ]]; then
		log_must eval "echo password | zfs create $p $ds"
	else
		log_must zfs create $p $ds
	fi
	log_must zfs set atime=off $ds
	typeset dir=$(get_prop mountpoint $ds)

	log_must touch $dir/empty
	log_must eval "printf abc > $dir/embedded"
	log_must dd if=/dev/urandom of=$dir/oneblock bs=4k count=1 status=none
	log_must truncate -s 1G $dir/sparse
	# A nonzero byte: a zero block would be stored as a hole.
	log_must eval "printf 'Z' | dd of=$dir/sparse bs=1 seek=500000000 \
	    conv=notrunc status=none"
	log_must dd if=/dev/urandom of=$dir/deep bs=1M count=3 status=none
	log_must zpool sync $TESTPOOL
	if [[ $p != *compression=off* && $p != *encryption* ]]; then
		typeset obj=$(stat -c %i $dir/embedded)
		zdb -ddddd $ds $obj | grep -q EMBEDDED || \
		    log_fail "$p: the small file is not embedded"
	fi

	for f in empty embedded oneblock sparse deep; do
		typeset path=$dir/$f
		cgen_synced $path
		typeset v0=$CGEN
		[[ $(cgen $path) == $v0 ]] || log_fail "$p $f: unstable"
		log_must chmod 600 $path
		cgen_synced $path
		[[ $CGEN == $v0 ]] || log_fail "$p $f: chmod changed it"
		case $f in
		empty)		log_must eval "printf x > $path" ;;
		embedded)	log_must cgen_flip $path 1 ;;
		oneblock)	log_must cgen_flip $path 4000 ;;
		sparse)		log_must cgen_flip $path 900000000 ;;
		deep)		log_must cgen_flip $path 2500000 ;;
		esac
		cgen_synced $path
		[[ $CGEN != $v0 ]] || log_fail "$p $f: content change kept it"
	done
	((i++))
done

log_pass "The content generation works for every block layout"
