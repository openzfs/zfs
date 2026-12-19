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
. $STF_SUITE/tests/functional/userquota/userquota_common.kshlib

#
# DESCRIPTION:
# Concurrent 'zfs userspace' calls that fail during sa_setup() must not
# trigger a NULL pointer dereference, use-after-free, or leaked SA state,
# and subsequent queries must succeed once the error condition clears.
#
# STRATEGY:
# 1. Create a disposable pool with an encrypted filesystem and an unencrypted
#    filesystem, each containing a file.
# 2. Export and re-import the pool with -N so both filesystems are unmounted
#    with os->os_sa uninitialized and the encrypted key unloaded.
# 3. Run concurrent 'zfs userspace' against the locked encrypted filesystem
#    and verify all calls fail cleanly, then load the key and verify success.
# 4. Inject a read delay and EIO on the unencrypted filesystem's SA master
#    node and SA layouts object in turn, run concurrent 'zfs userspace'
#    calls to force concurrent sa_setup() failure paths, and verify all fail
#    cleanly.
# 5. Clear fault injection and verify concurrent 'zfs userspace' calls
#    succeed.
#

verify_runnable "global"

function cleanup
{
	zinject -c all >/dev/null 2>&1
	destroy_pool "$POOLNAME"
	rm -rf "$FILEDIR"
}

function run_concurrent_userspace
{
	typeset fs=$1
	typeset expect=$2
	typeset workers=${3:-16}
	typeset pids=""
	typeset fail_msg=""
	typeset i=0
	typeset pid rc

	while ((i < workers)); do
		zfs userspace -H "$fs" >/dev/null 2>&1 &
		pids="$pids $!"
		((i += 1))
	done

	for pid in $pids; do
		wait "$pid"
		rc=$?
		if [[ -n "$fail_msg" ]]; then
			continue
		fi
		if [[ "$expect" == "fail" ]] &&
		    ((rc != 1 && rc != 255)); then
			fail_msg="zfs userspace returned unexpected rc=$rc on $fs"
		elif [[ "$expect" == "pass" ]] && ((rc != 0)); then
			fail_msg="zfs userspace failed (rc=$rc) on $fs"
		fi
	done

	if [[ -n "$fail_msg" ]]; then
		log_fail "$fail_msg"
	fi
}

log_onexit cleanup

FILEDIR="$TEST_BASE_DIR/userspace_sa_setup_race"
POOLNAME="testpool$$"
ENC_FS="$POOLNAME/encfs"
PLAIN_FS="$POOLNAME/plainfs"

log_assert "Concurrent zfs userspace failures in sa_setup() are handled safely"

# 1. Create disposable pool and datasets with SA metadata and user accounting.
log_must mkdir -p "$FILEDIR"
log_must truncate -s "$SPA_MINDEVSIZE" "$FILEDIR/dev"
log_must zpool create -o feature@embedded_data=disabled "$POOLNAME" "$FILEDIR/dev"

log_must eval "echo 'password' | zfs create -o encryption=on" \
	"-o keyformat=passphrase -o keylocation=prompt $ENC_FS"
log_must mkfile 1m "$(get_prop mountpoint "$ENC_FS")/file"

log_must zfs create "$PLAIN_FS"
log_must mkfile 1m "$(get_prop mountpoint "$PLAIN_FS")/file"

# 2. Export and re-import unmounted so os->os_sa is NULL and ARC is cold.
log_must zpool export "$POOLNAME"
log_must zpool import -N -d "$FILEDIR" "$POOLNAME"
log_must eval "[[ $(get_prop mounted "$ENC_FS") == no ]]"
log_must eval "[[ $(get_prop mounted "$PLAIN_FS") == no ]]"

# 3. Concurrent userspace on locked encrypted dataset, then load key and verify.
typeset round=0
while ((round < 5)); do
	run_concurrent_userspace "$ENC_FS" fail 16
	((round += 1))
done

log_must eval "echo 'password' | zfs load-key $ENC_FS"
log_must eval "zfs userspace -H $ENC_FS | grep -q root"

# 4. Inject delay + EIO on SA_ATTRS and LAYOUTS to race sa_setup() fail paths.
objset_id=$(get_prop objsetid "$PLAIN_FS")
sa_obj=$(zdb -dddd "$PLAIN_FS" 1 | awk '/SA_ATTRS =/{print $3}')
layouts_obj=$(zdb -dddd "$PLAIN_FS" "$sa_obj" | awk '/LAYOUTS =/{print $3}')
log_must test -n "$objset_id"
log_must test -n "$sa_obj"
log_must test -n "$layouts_obj"

sa_bmk=$(printf '%x:%x:0:0' "$objset_id" "$sa_obj")
layouts_bmk=$(printf '%x:%x:0:0' "$objset_id" "$layouts_obj")

# Phase A: fail zap_lookup(SA_LAYOUTS) on SA master node.
log_must zinject -d "$FILEDIR/dev" -D 50:1 -T read "$POOLNAME"
log_must zinject -b "$sa_bmk" -e io -a "$POOLNAME"
round=0
while ((round < 3)); do
	run_concurrent_userspace "$PLAIN_FS" fail 16
	((round += 1))
done
log_must zinject -c all

# Phase B: fail zap_count(SA_LAYOUTS) after sa_attr_table_setup() succeeds.
log_must zinject -d "$FILEDIR/dev" -D 50:1 -T read "$POOLNAME"
log_must zinject -b "$layouts_bmk" -e io -a "$POOLNAME"
round=0
while ((round < 3)); do
	run_concurrent_userspace "$PLAIN_FS" fail 16
	((round += 1))
done
log_must zinject -c all

# 5. Verify concurrent userspace recovers cleanly once faults are cleared.
run_concurrent_userspace "$PLAIN_FS" pass 16
log_must eval "zfs userspace -H $PLAIN_FS | grep -q root"

log_pass "Concurrent zfs userspace failures in sa_setup() are handled safely"
