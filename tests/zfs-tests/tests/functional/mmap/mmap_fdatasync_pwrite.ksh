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
# pwrite(2), stores through a shared mapping and fdatasync(2) or
# sync_file_range(2) on one file don't deadlock (openzfs/zfs#20227).
#
# One fdatasync() pushes the mapped page into syncing writeback, which ends
# only when its zil_commit() has written the log. That commit needs the
# range lock for an earlier pwrite() of the page (zfs_get_data()). Another
# sync found the page dirty again (through the mapping) and waited for its
# writeback with the page locked, while a pwrite() held the range lock and
# an assigned tx and waited for the page lock (update_pages()). None of
# them could go on, and the open txg never quiesced, so every writer to
# the pool hung until a reboot. On Linux 6.18 and later the waiting sync is
# a second fdatasync(); before 6.18 the kernel's write_cache_pages() waits
# that way in WB_SYNC_ALL mode, which syncfs() uses, and sync_file_range()
# with WAIT_BEFORE|WRITE|WAIT_AFTER since Linux 5.2.
#
# STRATEGY:
# 1. As an unprivileged user, run mmap_fdatasync_pwrite (S stores through
#    the mapping, C and F fdatasync, P pwrites the page) on a one-page file
#    for $SECS seconds.
# 2. On Linux, run it again with F calling sync_file_range() (-r), and
#    again with F calling syncfs() (-s).
# 3. Each run must exit on time with every thread having made progress,
#    and the pool must still sync.
#
# A failing run leaves threads in D state and the pool unable to sync or
# export: the test reports the failure, and the machine needs a reboot.
#

verify_runnable "global"

typeset SECS=30
typeset GROUP=mmfp_grp
typeset USER=mmfp_user
typeset DIR=$TESTDIR/mmfp
typeset OUT=$TEST_BASE_DIR/mmap_fdatasync_pwrite.out
typeset hung=0

function cleanup
{
	if ((hung)); then
		log_note "deadlocked: not cleaning up; the pool can't sync"
		return
	fi
	del_user $USER
	del_group $GROUP
	rm -rf $DIR $OUT
}

# Stacks of the helper's threads and the pool's txg state, for the log.
function dump_state
{
	typeset t
	if is_freebsd; then
		log_note "$(procstat -kk $(pgrep -x mmap_fdatasync_pwrite))"
	else
		for t in /proc/[0-9]*/task/[0-9]*; do
			[[ $(cat $t/comm 2>/dev/null) == mmap_fdatasync* ]] ||
			    continue
			log_note "== $t ($(awk '{print $3}' $t/stat))" \
			    "$(cat $t/stack 2>/dev/null)"
		done
	fi
	log_note "txgs: $(kstat_pool $TESTPOOL txgs)"
}

log_onexit cleanup
log_assert "pwrite, mapped stores and syncs on one file don't deadlock"

log_must add_group $GROUP
log_must add_user $GROUP $USER
log_must mkdir $DIR
log_must chown $USER $DIR

# Run mmap_fdatasync_pwrite [-r] as $USER; fail if it doesn't finish.
function run_one
{
	typeset pid rc
	typeset -i waited=0

	log_note "mmap_fdatasync_pwrite $* for $SECS s"
	sudo -u $USER env PATH="$PATH" \
	    mmap_fdatasync_pwrite "$@" $DIR/file $SECS > $OUT 2>&1 &
	pid=$!

	# It prints a line a second for $SECS seconds; allow a minute more.
	while kill -0 $pid 2>/dev/null && ((waited < SECS + 60)); do
		sleep 1
		((waited += 1))
	done

	if kill -0 $pid 2>/dev/null; then
		hung=1
		log_note "last progress: $(tail -n 2 $OUT)"
		dump_state
		log_fail "mmap_fdatasync_pwrite $* still running after" \
		    "$waited s: deadlocked"
	fi

	wait $pid
	rc=$?
	log_note "$(tail -n 1 $OUT)"
	log_must test $rc -eq 0
	log_must zpool sync $TESTPOOL
}

run_one
if is_linux; then
	run_one -r
	run_one -s
fi

log_pass "pwrite, mapped stores and syncs on one file don't deadlock"
