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

. $STF_SUITE/tests/functional/channel_program/channel_common.kshlib

#
# DESCRIPTION:
#	zfs.check.destroy and zfs.sync.destroy return ENOENT for a
#	filesystem, snapshot or bookmark that does not exist, and still
#	destroy the ones that do.
#

verify_runnable "global"

fs=$TESTPOOL/$TESTFS/testchild

function cleanup
{
	destroy_dataset $fs "-R"
}

log_onexit cleanup

log_must zfs create $fs
log_must zfs snapshot $fs@snap
log_must zfs bookmark $fs@snap $fs#book

log_must_program_sync $TESTPOOL - $fs <<-EOF
	arg = ...
	fs = arg["argv"][1]

	for _, name in ipairs({fs .. "/nochild", fs .. "/nochild@snap",
	    fs .. "@nosnap", fs .. "/nochild#book", fs .. "#nobook"}) do
		err = zfs.check.destroy(name)
		assert(err == ENOENT, "check.destroy " .. name .. " err=" .. err)
		err = zfs.sync.destroy(name)
		assert(err == ENOENT, "sync.destroy " .. name .. " err=" .. err)
	end
	err = zfs.sync.destroy{fs .. "@nosnap", defer=true}
	assert(err == ENOENT, "deferred destroy err=" .. err)

	assert(zfs.check.destroy(fs .. "@snap") == 0)
	assert(zfs.sync.destroy(fs .. "@snap") == 0)
	assert(zfs.sync.destroy(fs .. "@snap") == ENOENT)
	assert(zfs.check.destroy(fs .. "#book") == 0)
	assert(zfs.sync.destroy(fs .. "#book") == 0)
	assert(zfs.sync.destroy(fs .. "#book") == ENOENT)
EOF

log_mustnot snapexists $fs@snap
log_mustnot bkmarkexists $fs#book

log_pass "zfs.sync.destroy returns ENOENT for what does not exist"
