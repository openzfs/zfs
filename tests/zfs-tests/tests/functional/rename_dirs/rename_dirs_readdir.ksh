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

verify_runnable "both"

function cleanup
{
	log_must rm -rf $TESTDIR/readdir
}

log_assert "Readdir sees a new entry after the old end of the directory."
log_onexit cleanup
log_must mkdir -p $TESTDIR/readdir/dir

log_must python3 - $TESTDIR/readdir <<'EOF'
import os
import sys

os.chdir(sys.argv[1])
os.mkdir("dir/a")
os.mkdir("dir/b")

# ZAP order depends on the directory salt. Remove the last name so we
# know which name will sort after the saved cookie when added back.
first, last = os.listdir("dir")
os.rmdir("dir/" + last)
fd = os.open("dir", os.O_RDONLY | os.O_DIRECTORY)

def check(offset, expected):
    os.lseek(fd, offset, os.SEEK_SET)
    with os.scandir(fd) as entries:
        names = [e.name for e in entries]
    if names != expected:
        sys.exit(f"At {offset} got {names}, expected {expected}")

# Capture the cookie before closing the iterator rewinds the descriptor.
with os.scandir(fd) as entries:
    if next(entries).name != first:
        sys.exit("Unexpected first entry")
    end = os.lseek(fd, 0, os.SEEK_CUR)
    if end <= 3 or list(entries):
        sys.exit("Expected the end of a one-entry directory")

check(end, [])
os.mkdir("dir/" + last)
check(end, [last])
os.rename("dir/" + last, "outside")
check(end, [])
os.rename("outside", "dir/" + last)
check(end, [last])
check(0, [first, last])
os.close(fd)
EOF

log_pass "New and renamed entries are visible at the old end cookie."
