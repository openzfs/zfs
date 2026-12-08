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
#	Clean pages of a file in the page cache, mapped or not, leave its
#	content generation available.  A store through a mapping makes it
#	EAGAIN until the page is written back and its txg is written out, and
#	then changes it.
#
# STRATEGY:
#	1. Map the file writable, lock a page in memory and read every page:
#	   the value is the original while the file is mapped.
#	2. Unmap it: the value is still the original, and a page is still
#	   cached after the read.  Repeat if reclaim took the pages.
#	3. Store into every page through a writable mapping, then write out
#	   the txg of the time update that the stores made and hold txgs: the
#	   pages are dirty and the dnode is clean, and the read fails.  If the
#	   kernel already wrote every page back, it returns the final value.
#	4. Unmap it: the same result.
#	5. With a page locked in memory again, write the pages back and write
#	   out the txg: a new value for the new content.
#

verify_runnable "global"

typeset file=$TESTDIR/mapped

function cleanup
{
	cgen_unhold
	cgen_release_txgs
	rm -rf "${TESTDIR:?}"/*
}
log_onexit cleanup

#
# Succeed if a page of the file is cached.  Nothing reads the file in
# between, so a page cached after a read of the value was cached during it.
#
function cached
{
	(($(content_generation resident $file) > 0))
}

#
# EAGAIN while the stores are pending.  If the kernel wrote every page back
# before cgen_hold_txgs synced, the value is the final one instead; step 5
# compares it with the settled value.  The value from before the stores is
# never correct.
#
typeset early=""
function pending
{
	typeset v=$(cgen $file)

	[[ $v == EAGAIN ]] && return
	cgen_valid $v && [[ $v != $f0 ]] || \
	    log_fail "$file: expected EAGAIN, got $v"
	[[ -z $early || $v == $early ]] || log_fail "read $early, then $v"
	early=$v
}

log_assert "Only dirty pages make the content generation EAGAIN"

log_must dd if=/dev/urandom of=$file bs=128k count=8 status=none
cgen_synced $file
typeset f0=$CGEN
typeset s0=$(xxh128digest $file)
log_note "value before mapping: $f0"

# 1. Clean pages that a process keeps mapped, one of them locked in memory.
cgen_hold $file r
cgen_expect $f0 $file

# 2. Clean pages left after unmapping.  Nothing keeps them cached now.
typeset -i try=0
while :; do
	cgen_unhold
	cgen_expect $f0 $file
	cached && break
	((++try < 5)) || log_fail "the pages were reclaimed in every try"
	log_note "the pages were reclaimed; repeating"
	cgen_hold $file r
done

# 3. Stores through a mapping.  The first store into each page updates the
# file's times, which dirties the dnode, so cgen_hold_txgs must come after the
# stores: it writes that update out and then keeps txgs open.  The dnode then
# stays clean unless the kernel writes a page back.  Either way the read fails,
# but only with a clean dnode does it test the page check.
cgen_hold $file w
cgen_hold_txgs $TESTPOOL
pending

# 4. Unmapping writes nothing back.
cgen_unhold
pending
cgen_release_txgs

# 5. Written back and synced, with a page locked in memory.
cgen_hold $file r
log_must sync $file
cgen_synced $file
[[ $CGEN != $f0 ]] || log_fail "mapped stores kept the generation"
[[ -z $early || $early == $CGEN ]] || \
    log_fail "read $early before the stores settled, then $CGEN"
[[ $(xxh128digest $file) != $s0 ]] || log_fail "the stores were lost"
cgen_unhold

log_pass "Only dirty pages make the content generation EAGAIN"
