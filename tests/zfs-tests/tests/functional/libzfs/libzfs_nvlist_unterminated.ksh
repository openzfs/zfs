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
# Copyright 2026 Oxide Computer Company
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# A native-encoded nvlist whose string or string array value has no
# terminating NUL, or whose string pair has no room for a value, is
# rejected without reading past the end of the pair.
#
# STRATEGY:
# 1. Run nvlist_unterminated, which unpacks such lists with an
#    unmapped page right after every buffer.
#

verify_runnable "global"

log_assert "unterminated nvlist strings are rejected"

log_must nvlist_unterminated

log_pass "unterminated nvlist strings are rejected"
