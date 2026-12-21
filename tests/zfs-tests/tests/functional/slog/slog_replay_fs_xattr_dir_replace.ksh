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

. $STF_SUITE/tests/functional/slog/slog.kshlib

#
# DESCRIPTION:
#	Verify that replay never gives an xattr=dir xattr a value it never
#	had, when the xattr is replaced while a commit for another file is
#	made.
#
# STRATEGY:
#	1. Create a pool and a file system with xattr=dir, and give a file
#	   a user xattr.
#	2. Freeze the pool and replace the xattr.  Delay the pool's I/O,
#	   start an fsync(2) of another file and, while its commit is made,
#	   replace the xattr with a longer value.  A log record that took its
#	   data when the commit wrote it would hold the first value's length
#	   and the second value's bytes.
#	3. Copy the device, as a crash would leave it, and replay the log
#	   from the copy: the xattr must hold one of the values it had.
#	4. Without freezing the pool, replace the xattr with values of
#	   changing lengths in a loop, while another file is written and
#	   fsync(2)ed in a loop, for a few tens of milliseconds.  Copy and
#	   replay as above, and repeat.  A commit for another file that wrote
#	   the truncate of a value without its write would leave it empty.
#	   So would a txg synced between the truncate and the write, which is
#	   the older gap of a sync(2): a round in which a txg synced is not
#	   counted, an empty value in it is not a failure, and another round
#	   is run in its place.
#

verify_runnable "global"

typeset -r ROUNDS=20
typeset -r MAX_ROUNDS=$((2 * ROUNDS))
typeset -r DEV=$VDIR/x
typeset -r FS=/$TESTPOOL/$TESTFS
typeset -r VALUES=$TEST_BASE_DIR/xattr_values
typeset got

function cleanup_replace
{
	zinject -c all >/dev/null 2>&1
	restore_tunable TXG_TIMEOUT
	rm -f $VALUES
	cleanup
}

# A pool on $DEV with a file system with xattr=dir and a ZIL header, a file
# with the user xattr v set to $1, and another file.
function create_pool # value
{
	log_must zpool create -f $TESTPOOL $DEV
	log_must zfs create -o xattr=dir -o compression=off $TESTPOOL/$TESTFS
	log_must dd if=/dev/zero of=$FS/sync conv=fdatasync,fsync bs=1 count=1
	log_must touch $FS/file $FS/other
	log_must set_xattr v "$1" $FS/file
	sync_pool $TESTPOOL
}

# Copy the device as a crash would leave it, once nothing writes to it any
# more, replay its log, and set got to the value of the xattr.
function crash_and_replay
{
	typeset -i tries=0

	log_must cp $DEV $VDIR2/x
	log_must cp $DEV $VDIR2/y
	while ! cmp -s $VDIR2/x $VDIR2/y; do
		((++tries < 5)) || log_fail "$DEV is still being written"
		sleep 1
		log_must cp $DEV $VDIR2/x
		log_must cp $DEV $VDIR2/y
	done
	log_must rm $VDIR2/y
	log_must zpool export $TESTPOOL
	log_must zpool import -f -d $VDIR2 $TESTPOOL
	got=$(get_xattr v $FS/file) || got="(no value)"
	log_must zpool destroy $TESTPOOL
}

# The pool's open txg, the newest in its txgs kstat.
function open_txg
{
	kstat_pool $TESTPOOL txgs |
	    awk '$1 ~ /^[0-9]+$/ { t = $1 } END { print t }'
}

log_assert "Replay never gives an xattr=dir xattr a value it never had."
log_onexit cleanup_replace
log_must setup
# On a smaller pool, a transaction refused for space waits for a txg to
# sync, and one synced between the truncate of a value and its write is
# the older gap of a sync(2), which this test does not look for.
log_must truncate -s 256M $DEV

typeset -i failed=0
typeset v0 v1 v2
v0=$(printf '%064d' 0 | tr 0 A)
v1=$(printf '%064d' 0 | tr 0 B)
v2=$(printf '%096d' 0 | tr 0 C)

# Step 2: the frozen pool.  The fsync(2) must still be running when the
# xattr is replaced, or nothing is tested.
typeset -i tested=0 tries=0
while ((tested == 0 && tries++ < 3)); do
	create_pool $v0
	log_must zpool freeze $TESTPOOL
	log_must set_xattr v $v1 $FS/file
	log_must zinject -d $DEV -D 100:16 $TESTPOOL
	dd if=/dev/zero of=$FS/other conv=notrunc,fsync bs=1 count=1 \
	    2>/dev/null &
	typeset pid=$!
	sleep 0.05
	if kill -0 $pid 2>/dev/null; then
		log_must set_xattr v $v2 $FS/file
		tested=1
	fi
	log_must wait $pid
	log_must zinject -c all
	crash_and_replay
	((tested == 0)) && continue
	case $got in
	"$v0"|"$v1"|"$v2")
		log_note "Frozen pool: the replayed value has ${#got} bytes"
		;;
	*)
		log_note "Frozen pool: replayed a value it never had: $got"
		((failed++))
		;;
	esac
done
((tested == 1)) || log_fail "The fsync(2) returned before the xattr was set"

# Step 4: values replaced in a loop while another file is fsync(2)ed.  The
# txg must not sync while they run: replay is what is tested.  A txg can
# still sync, so read the open txg before and after the loops, and do not
# count a round in which it moved.
log_must save_tunable TXG_TIMEOUT
log_must set_tunable64 TXG_TIMEOUT 3600
typeset -i round counted=0 skipped=0
typeset txg0 txg1
for ((round = 1; counted < ROUNDS && round <= MAX_ROUNDS; round++)); do
	create_pool $v0
	echo $v0 >$VALUES
	txg0=$(open_txg)
	python3 - $FS/other $FS/file $VALUES <<'EOF' || log_fail "The loops failed"
import os
import random
import sys
import threading
import time

other, path, out = sys.argv[1:4]
if sys.platform.startswith('freebsd'):
    import ctypes
    import ctypes.util
    libc = ctypes.CDLL(ctypes.util.find_library('c'), use_errno=True)
    libc.extattr_set_file.argtypes = (ctypes.c_char_p, ctypes.c_int,
                                      ctypes.c_char_p, ctypes.c_char_p,
                                      ctypes.c_size_t)
    libc.extattr_set_file.restype = ctypes.c_ssize_t

    def setx(val):
        # EXTATTR_NAMESPACE_USER
        if libc.extattr_set_file(path.encode(), 1, b'v', val, len(val)) < 0:
            err = ctypes.get_errno()
            raise OSError(err, os.strerror(err))
else:
    def setx(val):
        os.setxattr(path, 'user.v', val)

stop = threading.Event()
values = []
errors = []
lengths = (48, 64, 96, 128, 80, 32)


def setter():
    i = 0
    try:
        while not stop.is_set():
            i += 1
            val = bytes([66 + i % 24]) * lengths[i % len(lengths)]
            # Recorded before it is set: it may be replayed either way.
            values.append(val)
            setx(val)
    except OSError as e:
        errors.append(e)


def syncer():
    fd = os.open(other, os.O_WRONLY)
    n = 0
    try:
        while not stop.is_set():
            n += 1
            os.pwrite(fd, b'%d' % n, 0)
            os.fsync(fd)
    except OSError as e:
        errors.append(e)
    os.close(fd)


threads = [threading.Thread(target=setter), threading.Thread(target=syncer)]
for t in threads:
    t.start()
time.sleep(random.uniform(0.02, 0.06))
stop.set()
for t in threads:
    t.join()
with open(out, 'a') as f:
    f.write(''.join(v.decode() + '\n' for v in values))
if errors:
    print(errors[0], file=sys.stderr)
    sys.exit(1)
EOF
	txg1=$(open_txg)
	[[ -n $txg0 && -n $txg1 ]] || \
	    log_fail "No txg in the txgs kstat of $TESTPOOL"
	crash_and_replay
	if [[ $txg0 == "$txg1" ]]; then
		((counted++))
	else
		log_note "Round $round: not counted, a txg synced during the" \
		    "loops (open txg $txg0 -> $txg1)"
		((skipped++))
	fi
	grep -qxF -- "$got" $VALUES && continue
	if [[ $txg0 != "$txg1" && -z $got ]]; then
		log_note "Round $round: replayed an empty value, which a txg" \
		    "synced between a truncate and its write leaves"
		continue
	fi
	log_note "Round $round: replayed a value it never had" \
	    "(${#got} bytes, of $(wc -l <$VALUES) values set): $got"
	((failed++))
done

((failed == 0)) || log_fail "$failed values the xattr never had"
((counted == ROUNDS)) || log_fail "A txg synced in $skipped of" \
    "$((round - 1)) rounds, so only $counted of $ROUNDS rounds counted"

log_pass "Replay never gives an xattr=dir xattr a value it never had."
