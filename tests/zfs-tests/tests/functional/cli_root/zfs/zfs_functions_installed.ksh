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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# zfs_installed() from zfs-functions, which the init scripts use to check
# that zpool and zfs work, does not depend on the files in the current
# directory, and checks both commands.  Packages for systemd may not
# install zfs-functions; the test is skipped then.
#
# STRATEGY:
# 1. Run zfs_installed() in an empty directory, and in one with a file
#    named "-x", which an unquoted -? argument would match.
# 2. Verify that it fails when $ZFS does not exist.
#

verify_runnable "global"

FUNCTIONS="${ZEDLET_ETC_DIR%/zed.d}/zfs-functions"
DIR="$TEST_BASE_DIR/zfs_functions_installed"

function cleanup
{
	rm -rf "$DIR"
}

function zfs_installed # [shell commands to run first]
{
	sh -c "cd '$DIR' && . '$FUNCTIONS' && $1 zfs_installed"
}

log_assert "zfs_installed() checks zpool and zfs, whatever the directory"
log_onexit cleanup

[[ -r $FUNCTIONS ]] || log_unsupported "$FUNCTIONS is not installed"

log_must mkdir "$DIR"
log_must zfs_installed
log_must touch "$DIR/-x"
log_must zfs_installed
log_mustnot zfs_installed "ZFS=$DIR/nonexistent;"

log_pass "zfs_installed() checks zpool and zfs, whatever the directory"
