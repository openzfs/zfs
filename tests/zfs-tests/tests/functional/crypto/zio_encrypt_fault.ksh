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
# DESCRIPTION:
# A write that fails to encrypt suspends the pool instead of panicking,
# and the pool resumes once the cause is gone.
#
# STRATEGY:
# 1. Create a pool with an aes-256-gcm dataset and write a file.
# 2. Inject an encryption fault (zinject -e encrypt) on the file's data.
# 3. Overwrite the file and sync: the pool must suspend, and the
#    write must have failed at its encryption (handler and dbgmsg)
#    and posted a data ereport.
# 4. Clear the handler and run zpool clear: the sync must return and
#    the pool be ONLINE with no errors.
# 5. Export and import the pool: the file holds the new data.
#

. $STF_SUITE/include/libtest.shlib

verify_runnable "global"

POOL=encfault_pool
VDEV=$TEST_BASE_DIR/zio_encrypt_fault.vdev
FS=$POOL/enc
MNT=$TEST_BASE_DIR/zio_encrypt_fault.mnt
id=""
syncpid=""

function pool_health
{
	zpool list -Ho health $POOL 2>/dev/null
}

function wait_health # state seconds
{
	typeset -i i=0
	while (( i < $2 * 10 )); do
		[[ $(pool_health) == $1 ]] && return 0
		sleep 0.1
		(( i += 1 ))
	done
	log_note "pool health is $(pool_health), not $1"
	return 1
}

function cleanup
{
	# A suspended pool cannot be exported: resume it first.
	[[ -n $id ]] && zinject -c $id
	if [[ $(pool_health) == SUSPENDED ]]; then
		zpool clear $POOL
	fi
	[[ -n $syncpid ]] && wait $syncpid
	poolexists $POOL && destroy_pool $POOL
	rm -f $VDEV $TEST_BASE_DIR/zio_encrypt_fault.{old,new}
	[[ -d $MNT ]] && rmdir $MNT
}

log_assert "A write that fails to encrypt suspends the pool, which" \
	"resumes once the fault is gone"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $VDEV
log_must zpool create -O mountpoint=none $POOL $VDEV
log_must eval "echo password | zfs create -o encryption=aes-256-gcm" \
	"-o keyformat=passphrase -o recordsize=128k -o mountpoint=$MNT $FS"

typeset old=$TEST_BASE_DIR/zio_encrypt_fault.old
typeset new=$TEST_BASE_DIR/zio_encrypt_fault.new
log_must dd if=/dev/urandom of=$old bs=128k count=1
log_must dd if=/dev/urandom of=$new bs=128k count=1
log_must cp $old $MNT/file
log_must zpool sync $POOL

log_must zpool events -c
id=$(zinject -q -t data -e encrypt $MNT/file)
log_must test -n "$id"

log_must dd if=$new of=$MNT/file bs=128k count=1 conv=notrunc
zpool sync $POOL &
syncpid=$!
log_must wait_health SUSPENDED 60

# The write failed at its encryption, by the injected fault.
typeset -i injected=$(zinject | awk -v id=$id '$1 == id { print $NF }')
log_must test $injected -gt 0
log_must eval "kstat dbgmsg | grep -q 'zio_encrypt failed: error 5'"
# A write that suspends the pool still posts its data ereport.
log_must eval "zpool events -H $POOL | grep -q ereport.fs.zfs.data"
log_must kill -0 $syncpid

# Once the fault is gone, the pool resumes and the sync returns.
log_must zinject -c $id
id=""
log_must zpool clear $POOL
wait $syncpid
log_must test $? -eq 0
syncpid=""
log_must wait_health ONLINE 10
log_must check_pool_status $POOL "errors" "No known data errors"

log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
log_must eval "echo password | zfs load-key $FS"
log_must zfs mount $FS
log_must cmp $new $MNT/file

log_pass "A write that fails to encrypt suspends the pool, which" \
	"resumes once the fault is gone"
