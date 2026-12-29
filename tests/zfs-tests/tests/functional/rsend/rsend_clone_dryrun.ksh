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

. $STF_SUITE/tests/functional/rsend/rsend.kshlib

verify_runnable "both"

src=$POOL3/clone-src
dst=$POOL2/clone-existing
fresh=$POOL2/clone-fresh
stream=$BACKDIR/clone-dryrun.zsend

function pool_state
{
	zfs list -H -r -t all -o name,guid,origin $POOL2
}

function cleanup
{
	typeset ds

	for ds in $fresh $dst $src; do
		datasetexists $ds && log_must zfs destroy -R $ds
	done
	log_must rm -f "$stream"
}

log_assert "Dry-run checks a clone destination even with an in-stream origin"
for ds in $src $dst $fresh; do
	log_mustnot datasetexists $ds
done
log_onexit cleanup

log_must zfs create $src
log_must zfs snapshot $src@base
log_must zfs clone $src@base $src/child
log_must zfs snapshot -r $src@final
log_must eval "zfs send -R $src@final > '$stream'"

log_must zfs create -p $dst/child
log_must zfs snapshot $dst/child@keep
before=$(pool_state) || log_fail "Cannot inspect destination pool"
for flags in -nuF -uF; do
	log_mustnot_expect "destination has snapshots" \
	    eval "zfs receive $flags $dst < '$stream'"
	log_must datasetexists $dst/child@keep
	if [[ $flags == -nuF ]]; then
		[[ $(pool_state) == "$before" ]] || \
		    log_fail "Dry-run changed the destination pool"
	fi
done

# The failed receive left the same parent snapshot GUID under $dst.
# A dry-run into $fresh must use its simulated parent instead.
log_must datasetexists $dst@base
before=$(pool_state) || log_fail "Cannot inspect destination pool"
log_must eval "zfs receive -nuF $fresh < '$stream'"
[[ $(pool_state) == "$before" ]] || \
    log_fail "Dry-run changed the destination pool"
log_mustnot datasetexists $fresh
log_must eval "zfs receive -uF $fresh < '$stream'"
[[ $(get_prop origin $fresh/child) == "$fresh@base" ]] || \
    log_fail "Received clone has the wrong origin"

log_pass "Dry-run and receive agree on both clone destinations"
