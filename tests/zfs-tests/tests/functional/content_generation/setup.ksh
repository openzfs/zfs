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

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

default_setup_noexit "${DISKS%% *}"
# The tests clone blocks and write with Direct I/O.
log_must save_tunable BCLONE_ENABLED
log_must set_tunable32 BCLONE_ENABLED 1
if tunable_exists DIO_ENABLED ; then
	log_must save_tunable DIO_ENABLED
	log_must set_tunable32 DIO_ENABLED 1
fi
# Reads must not dirty the files that the tests compare.
log_must zfs set atime=off $TESTPOOL/$TESTFS
log_pass
