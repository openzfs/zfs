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
# Copyright (C) 2019 Aleksa Sarai <cyphar@cyphar.com>
# Copyright (C) 2019 SUSE LLC
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "both"

function cleanup
{
	log_must rm -rf $TESTDIR/*
}

function stat_nlink #<path>
{
	typeset path=$1

	case "$UNAME" in
	FreeBSD)
		stat -f %l "$path"
		;;
	*)
		stat -c %h "$path"
		;;
	esac
}

log_assert "ZFS supports RENAME_EXCHANGE."
log_onexit cleanup

cd $TESTDIR
echo "foo" > foo
echo "bar" > bar

if is_freebsd; then
	#
	# A FreeBSD kernel that predates AT_RENAME_EXCHANGE (15.1-RELEASE,
	# for one) rejects the flag with EINVAL before it reaches ZFS.
	# Exchanging a file with itself changes nothing on a kernel that has
	# the flag, so that is a safe way to find out.
	#
	typeset out
	out=$(renameat2 -x foo foo 2>&1)
	if (( $? != 0 )); then
		[[ "$out" == *"Invalid argument"* ]] || \
		    log_fail "exchange failed with \"$out\", expected EINVAL"
		log_must grep '^foo$' foo
		log_unsupported "kernel does not support AT_RENAME_EXCHANGE"
	fi
fi

# Self-exchange is a no-op.
log_must renameat2 -x foo foo
log_must grep '^foo$' foo

# Basic exchange.
log_must renameat2 -x foo bar
log_must grep '^bar$' foo
log_must grep '^foo$' bar

# And exchange back.
log_must renameat2 -x foo bar
log_must grep '^foo$' foo
log_must grep '^bar$' bar

# Exchange with a bad path should fail and leave the source alone.
log_mustnot renameat2 -x bar baz
log_must grep '^bar$' bar

# Exchange a directory with a file that has a different parent.
log_must mkdir -p d1/sub d2
echo "sub" > d1/sub/f
echo "file" > d2/f
log_must renameat2 -x d1/sub d2/f
log_must grep '^file$' d1/sub
log_must grep '^sub$' d2/f/f

# The directory took its ".." along, and the parents count it.
log_must test d2/f/.. -ef d2
log_must test "$(stat_nlink d1)" = 2
log_must test "$(stat_nlink d2)" = 3

# And exchange back.
log_must renameat2 -x d1/sub d2/f
log_must grep '^sub$' d1/sub/f
log_must grep '^file$' d2/f
log_must test d1/sub/.. -ef d1
log_must test "$(stat_nlink d1)" = 3
log_must test "$(stat_nlink d2)" = 2

# Exchange two directories that have different parents.
log_must mkdir d2/sub2
echo "sub2" > d2/sub2/f
log_must renameat2 -x d1/sub d2/sub2
log_must grep '^sub2$' d1/sub/f
log_must grep '^sub$' d2/sub2/f
log_must test d1/sub/.. -ef d1
log_must test d2/sub2/.. -ef d2
log_must test "$(stat_nlink d1)" = 3
log_must test "$(stat_nlink d2)" = 3

# A directory cannot trade places with one of its own descendants.
log_must mkdir d1/sub/deep
log_mustnot renameat2 -x d1 d1/sub
log_mustnot renameat2 -x d1/sub d1
log_mustnot renameat2 -x d1 d1/sub/deep
log_mustnot renameat2 -x d1/sub/deep d1
log_must test d1/sub/deep/../.. -ef d1
log_must grep '^sub2$' d1/sub/f

log_pass "ZFS supports RENAME_EXCHANGE as expected."
