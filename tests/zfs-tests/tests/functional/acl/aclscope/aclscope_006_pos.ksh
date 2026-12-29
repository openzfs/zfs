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
# Copyright (c) 2026 by Showta Ishizaki
#

. $STF_SUITE/tests/functional/acl/aclscope/aclscope.kshlib

#
# DESCRIPTION:
#	zfs_aclscope_links lists the files with names in more than one
#	directory, made before aclscope=directory was set, and names the
#	directory that decides for them.
#
# STRATEGY:
#	1. With aclscope=file, link one file into a second directory and
#	   another twice within one directory.
#	2. Verify the tool exits 1 and lists only the first, decided by
#	   the directory it was linked into last.
#	3. Verify names with a newline, and directories named alike but
#	   for a tab and a "?", come out apart.
#	4. Remove the second name and verify the tool exits 0.
#

verify_runnable "both"

log_assert "zfs_aclscope_links lists files linked across directories"
log_onexit aclscope_cleanup

d=$TESTDIR/d
e=$TESTDIR/e
log_must mkdir $d $e
log_must eval "echo one > $d/f"
log_must eval "echo two > $d/h"
log_must ln $d/f $e/g
log_must ln $d/h $d/h2
ino=$(ls -i $d/f | awk '{print $1}')

out=$(zfs_aclscope_links $TESTDIR)
rc=$?
log_note "$out"
log_must test $rc -eq 1
echo "$out" | grep -q "^inode $ino: 2 links, 2 found in 2 directories" || \
    aclscope_soft_fail "the cross-directory link is not listed"
echo "$out" | grep -q "$d/h" && \
    aclscope_soft_fail "a same-directory link is listed"
echo "$out" | grep -q "decided by the directory $e\$" || \
    aclscope_soft_fail "the deciding directory is not $e"

# A fifo, and names with a space and a newline, linked across.
log_must mkfifo $d/p
log_must ln $d/p $e/q
log_must eval "echo three > '$d/a b'"
log_must ln "$d/a b" "$e/c
d"
out=$(zfs_aclscope_links $TESTDIR)
log_note "$out"
echo "$out" | grep -q "^	$e/q\$" || \
    aclscope_soft_fail "the linked fifo is not listed"
echo "$out" | grep -q "^	$d/a b\$" || \
    aclscope_soft_fail "a name with a space is lost"
echo "$out" | grep -qF "	$e/c\\nd" || \
    aclscope_soft_fail "a name with a newline is lost"
log_must rm $e/q "$e/c
d"

# Directories whose names differ only in a tab and a "?" are told apart.
t=$(printf 'x\ty')
log_must mkdir "$TESTDIR/$t" "$TESTDIR/x?y"
log_must eval "echo four > '$TESTDIR/$t/m'"
log_must ln "$TESTDIR/$t/m" "$TESTDIR/x?y/m"
out=$(zfs_aclscope_links $TESTDIR)
log_note "$out"
echo "$out" | grep -qF "	$TESTDIR/x\\ty/m" || \
    aclscope_soft_fail "a link across x<tab>y and x?y is not listed"
log_must rm -r "$TESTDIR/$t" "$TESTDIR/x?y"

# Removing the other name leaves the file judged by the other directory.
log_must rm $e/g
out=$(zfs_aclscope_links $TESTDIR)
rc=$?
log_note "$out"
[[ $rc -eq 1 ]] || \
    aclscope_soft_fail "exit $rc, not 1, after the other name went"
echo "$out" | grep -q "^inode $ino: 1 links, 1 found in 1 directories" || \
    aclscope_soft_fail "a file left judged by another directory is not listed"
echo "$out" | grep -q "decided by a directory it has no name in" || \
    aclscope_soft_fail "the directory with no name for it is not said so"

# Linking them back in their own directory sets the parent again.
for n in f p "a b"; do
	log_must ln "$d/$n" "$d/$n.2"
	log_must rm "$d/$n.2"
done
log_must zfs_aclscope_links $TESTDIR

aclscope_soft_done
log_pass "zfs_aclscope_links lists files linked across directories"
