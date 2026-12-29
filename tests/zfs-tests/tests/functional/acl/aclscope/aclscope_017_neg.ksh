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
#	Where aclscope=directory is not implemented, it cannot be set, and
#	the aclscope feature does not become active.
#
# STRATEGY:
#	1. Verify that setting aclscope=directory fails, on an existing
#	   file system and on a new one, and leaves the value and the
#	   feature as they were.
#	2. Verify that aclscope=file can still be set.
#

verify_runnable "global"

if is_freebsd; then
	log_unsupported "aclscope=directory is implemented on FreeBSD"
fi

function cleanup
{
	datasetexists $TESTPOOL/aclscope_neg && \
	    destroy_dataset $TESTPOOL/aclscope_neg
	log_must zfs inherit aclscope $TESTPOOL/$TESTFS
}

log_assert "aclscope=directory cannot be set where it is not implemented"
log_onexit cleanup

log_mustnot zfs set aclscope=directory $TESTPOOL/$TESTFS
log_must test "$(get_prop aclscope $TESTPOOL/$TESTFS)" = "file"
log_mustnot zfs create -o aclscope=directory $TESTPOOL/aclscope_neg
log_mustnot datasetexists $TESTPOOL/aclscope_neg
log_must test "$(get_pool_prop feature@aclscope $TESTPOOL)" = "enabled"
log_must zfs set aclscope=file $TESTPOOL/$TESTFS

log_pass "aclscope=directory cannot be set where it is not implemented"
