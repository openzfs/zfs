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
#	Under concurrent writes, truncations, hole punches and stores through
#	mappings, a value of a file, read while its content stays the same,
#	never goes with two different contents of the file.
#
# STRATEGY:
#	1. Sync txgs every second.
#	2. Run "content_generation stress" for 60 seconds on eight files:
#	   writers write, truncate, punch and store through mappings in
#	   alternating 1.5 second slots, each change leaving content never
#	   seen before, while readers read the content, the value, the content
#	   and the value again, and tie each value to a content that did not
#	   change around it.
#	3. No file's value goes with two of its contents, and enough values
#	   were recorded: at least 100 pairs and 10 different values.
#

verify_runnable "global"

typeset dir=$TESTDIR/cgen_stress

function cleanup
{
	restore_tunable TXG_TIMEOUT
	rm -rf $dir
}
log_onexit cleanup

log_assert "A content generation never goes with two contents"

log_must save_tunable TXG_TIMEOUT
log_must set_tunable64 TXG_TIMEOUT 1
log_must mkdir $dir
log_must content_generation stress $dir 60

log_pass "A content generation never goes with two contents"
