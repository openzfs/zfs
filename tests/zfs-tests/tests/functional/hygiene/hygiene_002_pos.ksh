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
# Copyright 2026 by Lawrence Livermore National Security, LLC
#

#
# DESCRIPTION:
#	Show the state after the leak check undid what hygiene_001_pos left:
#	the check runs between the tests of a group.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

log_must zpool status
log_must zpool get all $TESTPOOL
log_must zfs get -s local all $TESTPOOL
log_note "Importable pools:"
zpool import

log_pass "Showed the state after the leak check"
