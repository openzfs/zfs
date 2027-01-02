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
	if datasetexists $TESTPOOL/$TESTFS@readdir; then
		log_must zfs destroy $TESTPOOL/$TESTFS@readdir
	fi
	log_must rm -rf $TESTDIR/readdir
}

log_assert "Readdir sees a new entry after the old end of the directory."
log_onexit cleanup
log_must mkdir -p $TESTDIR/readdir/dir

log_must python3 - $TESTDIR/readdir $TESTPOOL/$TESTFS <<'EOF'
import ctypes
import os
import subprocess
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
    names = os.listdir(fd)
    if names != expected:
        sys.exit(f"At {offset} got {names}, expected {expected}")

# listdir rewinds the descriptor and Python 3.6 scandir only takes
# paths. Read through a duplicate to leave the shared offset at EOF.
libc = ctypes.CDLL(None, use_errno=True)
libc.fdopendir.restype = ctypes.c_void_p
libc.readdir.argtypes = [ctypes.c_void_p]
libc.readdir.restype = ctypes.c_void_p
libc.closedir.argtypes = [ctypes.c_void_p]
stream = libc.fdopendir(os.dup(fd))
if not stream:
    sys.exit(os.strerror(ctypes.get_errno()))
ctypes.set_errno(0)
while libc.readdir(stream):
    pass
err = ctypes.get_errno()
if libc.closedir(stream) or err:
    sys.exit("Failed to read directory")
end = os.lseek(fd, 0, os.SEEK_CUR)
if end <= 3:
    sys.exit("Expected the end of a one-entry directory")

check(end, [])
os.mkdir("dir/" + last)
check(end, [last])
os.rename("dir/" + last, "outside")
check(end, [])
os.rename("outside", "dir/" + last)
check(end, [last])
check(0, [first, last])
# Rollback replaces the directory under the open descriptor. Its old
# EOF cookie must not hide the entry that the snapshot restores.
snap = sys.argv[2] + "@readdir"
subprocess.run(["zfs", "snapshot", snap], check=True)
os.rmdir("dir/" + last)
check(end, [])
subprocess.run(["zfs", "rollback", snap], check=True)
check(end, [last])
os.close(fd)
EOF

log_pass "New, renamed and restored entries are visible at the old end cookie."
