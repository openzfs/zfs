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
# Copyright (c) 2026, TrueNAS.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

log_assert "libzfs mnttab cache works as expected"

fs=$TESTPOOL/$TESTFS/mnttab_cache
log_onexit "destroy_dataset $fs -r"
log_must zfs create -o setuid=off "$fs"
log_must libzfs_mnttab_cache_check "$fs"
log_must zfs set setuid=on "$fs"
log_must libzfs_mnttab_cache_check "$fs"

log_pass "libzfs mnttab cache works as expected"
