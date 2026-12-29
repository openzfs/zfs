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
# Copyright (c) 2026 by Showta Ishizaki
#
. $STF_SUITE/tests/functional/acl/aclscope/aclscope.kshlib

#
# DESCRIPTION:
#	aclscope=directory needs the aclscope pool feature, activates it
#	the first time it is set, and the feature is one an implementation
#	without it must not import, read-only or not.
#
# STRATEGY:
#	1. On a pool with feature@aclscope disabled, setting
#	   aclscope=directory fails and leaves the feature disabled.
#	2. On a new pool the feature is enabled; setting aclscope=directory
#	   on a dataset makes it active, and setting it back leaves it so.
#	3. The feature is listed for read, not only for write, so an
#	   implementation that does not know it refuses the pool.
#

verify_runnable "global"

typeset pool=aclscope_feat
typeset vdev=$TEST_BASE_DIR/aclscope_feat.vdev

function cleanup
{
	poolexists $pool && destroy_pool $pool
	rm -f $vdev
}

log_assert "aclscope=directory activates the aclscope feature"
log_onexit cleanup

log_must mkfile $MINVDEVSIZE $vdev

log_must zpool create -o feature@aclscope=disabled $pool $vdev
log_mustnot zfs set aclscope=directory $pool
log_must test "$(get_pool_prop feature@aclscope $pool)" = "disabled"
log_must test "$(get_prop aclscope $pool)" = "file"
log_must destroy_pool $pool

log_must zpool create $pool $vdev
log_must test "$(get_pool_prop feature@aclscope $pool)" = "enabled"
log_must zfs create $pool/fs
log_must zfs set aclscope=directory $pool/fs
log_must test "$(get_pool_prop feature@aclscope $pool)" = "active"
log_must zfs set aclscope=file $pool/fs
log_must test "$(get_pool_prop feature@aclscope $pool)" = "active"

log_must zpool export $pool
out=$(zhack -d $TEST_BASE_DIR feature stat $pool)
log_note "$out"
echo "$out" | awk '/^for_read_obj:/ { r = 1; next } /_obj:/ { r = 0 }
    r && /org.openzfs:aclscope/ { found = 1 } END { exit !found }' || \
    log_fail "the aclscope feature is not one needed to read the pool"
log_must zpool import -d $TEST_BASE_DIR $pool

log_pass "aclscope=directory activates the aclscope feature"
