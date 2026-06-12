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
# Copyright (c) 2026 Klara Inc.
#
# This software was developed by Mariusz Zaborski <oshogbo@FreeBSD.org>
# under sponsorship from Wasabi Technology, Inc. and Klara Inc.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zpool_scrub/zpool_scrub.cfg

#
# DESCRIPTION:
#	Verify that `zpool scrub -R` scrubs only recent data and
#	does not report errors in older data.
#
# STRATEGY:
#	 1. Adjust the scrub_recent_time to a small value to make the test quick
#	    and concise.
#	 2. Create the first file.
#	 3. Export, wait, and re-import the pool to record entries in the TXG
#	    database and to add some time margin between the files.
#	 4. Create the second file.
#	 5. Inject errors into the first file.
#	 6. Run a scrub to detect the errors in the pool.
#	 7. Verify that errors in the first file are detected and that
#	    the second file is not corrupted.
#	 8. Inject errors into the second file.
#	 9. Clear errors and run `zpool scrub -R`.
#	10. Confirm that only new errors corresponding to recent data
#	    (the second file) are detected, and errors from the first
#	    file are not found by the recent scrub.
#

verify_runnable "global"

function cleanup
{
	log_must zinject -c all
	rm -f $TESTDIR/*_file
	log_must restore_tunable SCRUB_RECENT_TIME
}

log_onexit cleanup

log_assert "Verify that 'zpool scrub -R' scrubs only recent data."

log_must save_tunable SCRUB_RECENT_TIME
log_must set_tunable64 SCRUB_RECENT_TIME 30

log_must file_write -o create -f"$TESTDIR/0_file" \
    -b 512 -c 2048 -dR
log_must zpool export $TESTPOOL
log_must sleep 60
log_must zpool import $TESTPOOL
log_must file_write -o create -f"$TESTDIR/1_file" \
    -b 512 -c 2048 -dR

log_must zinject -t data -e checksum -f 100 $TESTDIR/0_file
log_must zpool scrub $TESTPOOL
log_must wait_scrubbed $TESTPOOL
log_must eval "zpool status -v $TESTPOOL | grep '0_file'"
log_mustnot eval "zpool status -v $TESTPOOL | grep '1_file'"

log_must zinject -t data -e checksum -f 100 $TESTDIR/1_file
log_must zpool clear $TESTPOOL
log_must zpool scrub -R $TESTPOOL
log_must wait_scrubbed $TESTPOOL
log_mustnot eval "zpool status -v $TESTPOOL | grep '0_file'"
log_must eval "zpool status -v $TESTPOOL | grep '1_file'"

log_pass "Verified that 'zpool scrub -R' scrubs only recent data."
