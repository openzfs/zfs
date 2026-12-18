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
# Copyright (c) 2026 the OpenZFS authors. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#   zfs receive -F --allow-encryption-change can replace an unencrypted
#   pool root dataset with an encrypted one from a raw send stream
#   (openzfs/zfs#17724)
#
# STRATEGY:
# 1. Create an encrypted source dataset with a file and snapshot it
# 2. Create a scratch pool with an unencrypted root and a child
# 3. Verify a plain 'zfs receive -F' of the raw stream is still refused
# 4. Verify the receive is refused while the destination or any dataset
#    below it is mounted, and succeeds once they are unmounted
# 5. Verify the received data is readable after loading the key
# 6. Verify the receive is refused when the target has a child that
#    inherits its encryption from the target
# 7. Verify the receive is refused with EBUSY while the target's key
#    is loaded, and succeeds after the key is unloaded
# 8. Verify --allow-encryption-change without a raw stream is rejected
#

verify_runnable "both"

typeset passphrase="password"
typeset encroot="$TESTPOOL/encroot"
# dedicated pools: srcpool has an ENCRYPTED ROOT dataset (this is the
# only way to produce the openzfs/zfs#17724 situation), dstpool an
# unencrypted root
typeset srcpool="encrootsrc"
typeset dstpool="encrootdst"
typeset srcpoolfile="$TEST_BASE_DIR/$srcpool.$$"
typeset dstfile="$TEST_BASE_DIR/$dstpool.$$"
typeset rawstream="$TEST_BASE_DIR/rawstream.$$"
typeset plasstream="$TEST_BASE_DIR/plainstream.$$"

function cleanup
{
    datasetexists "$encroot" && destroy_dataset "$encroot" -r
    datasetexists "$TESTPOOL/ebusytgt" && \
        destroy_dataset "$TESTPOOL/ebusytgt" -r
    zpool destroy -f "$srcpool" 2>/dev/null
    zpool destroy -f "$dstpool" 2>/dev/null
    [[ -f $srcpoolfile ]] && log_must rm -f $srcpoolfile
    [[ -f $rawstream ]] && log_must rm -f $rawstream
    [[ -f $plasstream ]] && log_must rm -f $plasstream
    [[ -f $dstfile ]] && log_must rm -f $dstfile
}

log_onexit cleanup

log_assert "zfs receive -F --allow-encryption-change replaces a pool root" \
    "across the encryption boundary"

log_note "Create an encrypted source dataset with some data"
log_must truncate -s 256M $srcpoolfile
log_must eval "echo $passphrase | zpool create -O encryption=on" \
    "-O keyformat=passphrase -O keylocation=prompt $srcpool $srcpoolfile"
log_must mkfile 1M /$srcpool/$TESTFILE0
log_must zfs snapshot "$srcpool@snap"
# single-dataset raw send; the pool root IS the encrypted dataset
log_must eval "zfs send -w $srcpool@snap > $rawstream"

log_note "Create a scratch pool with an unencrypted root and a child"
truncate -s 256M $dstfile
log_must zpool create -o feature@encryption=enabled $dstpool $dstfile
log_must zfs create $dstpool/child    # unrelated child: must SURVIVE

log_note "Plain 'zfs receive -F' of the raw stream is still refused"
log_mustnot eval "zfs receive -F $dstpool < $rawstream"
# assert it failed for the RIGHT reason, not an incidental one:
log_must eval "zfs receive -F $dstpool < $rawstream 2>&1 |" \
    "grep -q 'cannot be used to destroy'"

log_note "Refused while the destination is mounted"
log_mustnot eval "zfs receive -F --allow-encryption-change $dstpool" \
    "< $rawstream"
log_must eval "zfs receive -F --allow-encryption-change $dstpool" \
    "< $rawstream 2>&1 | grep -q \"destination '$dstpool' is mounted\""

log_note "Refused while a child of the destination is mounted"
# a mount below the parent makes the parent unmountable (EBUSY),
# so unmount the child first, then the parent, then remount the
# child: the destination is unmounted, a child is mounted
log_must zfs unmount $dstpool/child
log_must zfs unmount $dstpool
log_must zfs mount $dstpool/child
log_mustnot eval "zfs receive -F --allow-encryption-change $dstpool" \
    "< $rawstream"
log_must eval "zfs receive -F --allow-encryption-change $dstpool" \
    "< $rawstream 2>&1 | grep -q \"below '$dstpool' is mounted\""
log_must zfs unmount $dstpool/child

log_note "zfs receive -F --allow-encryption-change replaces the root"
log_must eval "zfs receive -F --allow-encryption-change $dstpool < $rawstream"

crypt=$(get_prop encryption $dstpool)
[[ "$crypt" != "off" ]] || log_fail "received root is not encrypted ($crypt)"

datasetexists $dstpool/child || \
    log_fail "unencrypted child did not survive the root replacement"

log_must eval "echo $passphrase | zfs mount -l $dstpool"
log_must cmp /$srcpool/$TESTFILE0 /$dstpool/$TESTFILE0

log_note "Refused when a child inherits the target's key"
log_must eval "echo $passphrase | zfs create -o encryption=on" \
    "-o keyformat=passphrase -o keylocation=prompt $encroot"
log_must zfs create $encroot/inherit
# unmount both, so the INHERITS refusal is tested, not the mounted one
log_must zfs unmount $encroot/inherit
log_must zfs unmount $encroot
log_mustnot eval "zfs receive -F --allow-encryption-change $encroot" \
    "< $rawstream"
log_must eval "zfs receive -F --allow-encryption-change $encroot" \
    "< $rawstream 2>&1 | grep -q 'inherits its encryption'"

log_note "Refused with the target's key loaded (EBUSY)"
log_must eval "echo $passphrase | zfs create -o encryption=on" \
    "-o keyformat=passphrase -o keylocation=prompt $TESTPOOL/ebusytgt"
# creating with keylocation=prompt already loads the key; the key stays
# loaded after unmounting, which is exactly what this case needs
log_must zfs unmount $TESTPOOL/ebusytgt
log_must test "$(zfs get -H -o value keystatus $TESTPOOL/ebusytgt)" \
    = "available"
log_mustnot eval "zfs receive -F --allow-encryption-change" \
    "$TESTPOOL/ebusytgt < $rawstream"
# grep for exactly what it prints
log_must eval "zfs receive -F --allow-encryption-change" \
    "$TESTPOOL/ebusytgt < $rawstream 2>&1 | grep -q 'busy'"
log_must zfs unload-key $TESTPOOL/ebusytgt
log_must eval "zfs receive -F --allow-encryption-change" \
    "$TESTPOOL/ebusytgt < $rawstream"

log_note "--allow-encryption-change without a raw stream is rejected"
log_must zfs snapshot "$dstpool/child@plain"
log_must zfs send "$dstpool/child@plain" > $plasstream
log_must zfs create $dstpool/plain
log_mustnot eval "zfs receive -F --allow-encryption-change $dstpool/plain" \
    "< $plasstream"

log_pass "zfs receive -F --allow-encryption-change works as expected"
