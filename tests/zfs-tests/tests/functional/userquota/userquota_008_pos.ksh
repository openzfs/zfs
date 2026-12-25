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
# Copyright 2009 Sun Microsystems, Inc.  All rights reserved.
# Use is subject to license terms.
#

#
# Copyright (c) 2013, 2016 by Delphix. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/userquota/userquota_common.kshlib

#
# DESCRIPTION:
#
#      zfs get all <fs> does not print out userquota/groupquota
#
# STRATEGY:
#       1. set userquota and groupquota to a fs
#       2. check zfs get all fs
#

PROPS=$TEST_BASE_DIR/props.$$

function cleanup
{
	rm -f $PROPS
	log_must cleanup_quota
}

log_onexit cleanup

log_assert "Check zfs get all will not print out user|group quota"

log_must zfs set userquota@$QUSER1=50m $QFS
log_must zfs set groupquota@$QGROUP=100m $QFS

# 'zfs get all' does print defaultuserquota and defaultgroupquota.
log_must eval "zfs get all $QFS >$PROPS"
log_mustnot grep userquota@ $PROPS
log_mustnot grep groupquota@ $PROPS

log_pass "zfs get all will not print out user|group quota"
