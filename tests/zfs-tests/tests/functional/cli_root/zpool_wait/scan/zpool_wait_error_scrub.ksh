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
. $STF_SUITE/tests/functional/cli_root/zpool_wait/zpool_wait.kshlib

#
# DESCRIPTION:
# 'zpool scrub -e -w' and 'zpool wait -t scrub' wait while an error scrub
# is in progress, and return when it finishes, is paused or is canceled.
#
# STRATEGY:
# 1. Put errors in the error log of the pool.
# 2. With scan progress suspended, start an error scrub with -w, and a
#    'zpool wait -t scrub'.  Check that both are still waiting after a few
#    seconds.
# 3. Let the error scrub run.  Both must return, and the error scrub must
#    have finished by then.
# 4. Repeat 2 and pause the error scrub; both must return, with the error
#    scrub paused.  Resume it with -w, then cancel it; the waiter must
#    return, with the error scrub canceled.
#

function cleanup
{
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	kill_if_running $pid1
	kill_if_running $pid2
	zinject -c all >/dev/null 2>&1
	zpool scrub -s $TESTPOOL >/dev/null 2>&1
	# Two scrubs clear the error log this test created.
	zpool scrub -w $TESTPOOL >/dev/null 2>&1
	zpool scrub -w $TESTPOOL >/dev/null 2>&1
}

typeset pid1 pid2

log_onexit cleanup

function start_waiters
{
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	log_bkgrnd zpool scrub -e -w $TESTPOOL
	pid1=$!
	# 'zpool wait' started before the error scrub returns at once.
	typeset -i i
	for ((i = 0; i < 50; i++)); do
		is_pool_error_scrubbing $TESTPOOL && break
		sleep 0.2
	done
	log_must is_pool_error_scrubbing $TESTPOOL
	log_bkgrnd zpool wait -t scrub $TESTPOOL
	pid2=$!
	log_must sleep 3
	proc_must_exist $pid1
	proc_must_exist $pid2
	log_must is_pool_error_scrubbing $TESTPOOL
}

# Errors in the error log, for an error scrub to work on.
log_must zinject -t data -e checksum -f 100 -am /$TESTPOOL/testfile
dd if=/$TESTPOOL/testfile of=/dev/null bs=128k count=64 conv=noerror \
    >/dev/null 2>&1
log_must zinject -c all
log_must zpool sync $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "Permanent errors"

# Finish.
start_waiters
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
check_while_waiting $pid1 "is_pool_error_scrubbing $TESTPOOL" $TESTPOOL
bkgrnd_proc_succeeded $pid2
log_must eval "zpool status $TESTPOOL | grep -q 'scrubbed .* error blocks'"

# Put errors back, then pause.
log_must zinject -t data -e checksum -f 100 -am /$TESTPOOL/testfile
dd if=/$TESTPOOL/testfile of=/dev/null bs=128k count=64 conv=noerror \
    >/dev/null 2>&1
log_must zinject -c all
log_must zpool sync $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "Permanent errors"
start_waiters
log_must zpool scrub -p $TESTPOOL
bkgrnd_proc_succeeded $pid1
bkgrnd_proc_succeeded $pid2
log_must is_pool_error_scrub_paused $TESTPOOL

# Resume with -w (suspended still), then cancel.
log_bkgrnd zpool scrub -e -w $TESTPOOL
pid1=$!
log_must sleep 3
proc_must_exist $pid1
log_must zpool scrub -s $TESTPOOL
bkgrnd_proc_succeeded $pid1
log_must is_pool_error_scrub_stopped $TESTPOOL

#
# The wait also covers the txg that ends the error scrub: when
# 'zpool scrub -e -w' returns, the pool on disk already records the error
# scrub as finished.  Slow writes make that txg take seconds.
#
log_must zinject -t data -e checksum -f 100 -am /$TESTPOOL/testfile
dd if=/$TESTPOOL/testfile of=/dev/null bs=128k count=64 conv=noerror \
    >/dev/null 2>&1
log_must zinject -c all
log_must zpool sync $TESTPOOL
log_must check_pool_status $TESTPOOL "errors" "Permanent errors"
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
log_bkgrnd zpool scrub -e -w $TESTPOOL
pid1=$!
log_must sleep 2
log_must zinject -d $DISK1 -D 2000:1 -T write $TESTPOOL
log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
log_must wait $pid1
# dsl_errorscrub_phys_t: dep_func, dep_state, ...; DSS_FINISHED is 2.
typeset state=$(zdb -dddd $TESTPOOL 1 | \
    awk '$1 == "error_scrub" && $2 == "=" { print $4; exit }')
log_must zinject -c all
log_note "on-disk error scrub state when the wait returned: $state"
[[ "$state" == "2" ]] || \
    log_fail "'zpool scrub -e -w' returned before the txg that ended" \
    "the error scrub had synced (on-disk state $state)"

log_pass "'zpool scrub -e -w' and 'zpool wait -t scrub' wait for an error scrub."
