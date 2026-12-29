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

. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# DESCRIPTION:
#	'zfs receive -n' of a stream that brings a clone must succeed if and
#	only if the real receive does, with the same error, also when the
#	clone's destination exists already.
#
# STRATEGY:
#	For each kind of stream (full -R, incremental -R, one clone) and
#	each kind of dataset at the clone's destination:
#	1. Create the stream and the destination.
#	2. Run 'zfs receive -n' and check that it changed nothing.
#	3. Run the real receive, check that it does what the case says, and
#	   that the dry run had the same exit status and error.
#

verify_runnable "both"

src=$POOL3/rdry
dst=$POOL2/rdry
other=$POOL2/rdry-other
stream=$BACKDIR/rdry.zsend
first=$BACKDIR/rdry.first
key=$TEST_BASE_DIR/rdry.key.$$

function clean # dataset...
{
	typeset ds

	for ds in "$@"; do
		datasetexists $ds && destroy_dataset $ds -R
	done
	return 0
}

function cleanup
{
	clean $src $dst $other
	rm -f $stream $first $key $BACKDIR/rdry.dry $BACKDIR/rdry.real
}

# The names, guids and origins of everything in the destination pool
function dst_state
{
	zfs list -H -r -t all -o name,guid,origin $POOL2
}

function make_existing # dataset kind
{
	typeset ds=$1

	case $2 in
	none)	;;
	fs)	log_must zfs create $ds ;;
	snap)	log_must zfs create $ds
		log_must zfs snapshot $ds@old ;;
	clone)	log_must zfs create $other
		log_must zfs snapshot $other@x
		log_must zfs clone $other@x $ds ;;
	crypt)	log_must zfs create -o encryption=on -o keyformat=hex \
		    -o keylocation=file://$key $ds ;;
	vol)	log_must zfs create -s -V 16m $ds
		block_device_wait ;;
	*)	log_fail "unknown kind $2" ;;
	esac
}

# Receive $stream with -n and without it.  EXPECT is ok, or a part of the
# error that both must give.
function dry_and_real # expect flags... destination
{
	typeset expect=$1 before
	typeset -i dry real
	shift

	before=$(dst_state)
	zfs receive -n "$@" <$stream >$BACKDIR/rdry.dry 2>&1
	dry=$?
	[[ "$before" == "$(dst_state)" ]] || \
	    log_fail "zfs receive -n $* changed the destination"
	zfs receive -u "$@" <$stream >$BACKDIR/rdry.real 2>&1
	real=$?
	log_note "zfs receive $*: -n $dry ($(cat $BACKDIR/rdry.dry))," \
	    "real $real ($(cat $BACKDIR/rdry.real))"

	(( dry == real )) || \
	    log_fail "zfs receive -n $* exited $dry, the receive $real"
	if [[ $expect == ok ]]; then
		(( real == 0 )) || log_fail "zfs receive $* failed"
	else
		(( real == 1 )) || log_fail "zfs receive $* exited $real"
		log_must grep -qF "$expect" $BACKDIR/rdry.real
	fi
	log_must diff $BACKDIR/rdry.dry $BACKDIR/rdry.real
}

function make_source # fs|vol
{
	clean $src
	log_must zfs create $src
	if [[ $1 == vol ]]; then
		log_must zfs create -s -V 16m $src/base
		block_device_wait
	else
		log_must zfs create $src/base
	fi
	log_must zfs snapshot $src/base@a
	log_must zfs clone $src/base@a $src/clone
	log_must zfs snapshot -r $src@final
}

log_assert "'zfs receive -n' of a clone fails when the receive does"
log_onexit cleanup

log_must eval "openssl rand -hex 32 >$key"

# The kernel receives a clone only as a new dataset.
nofs="must destroy it to receive a clone"

# A full replication stream, received over an existing root without
# snapshots.
for type in vol fs; do
	make_source $type
	log_must eval "zfs send -R $src@final >$stream"
	for kind in none fs snap clone crypt vol; do
		case $kind in
		none)	expect=ok ;;
		fs|vol)	expect=$nofs ;;
		snap)	expect="must destroy them to overwrite it" ;;
		clone)	expect="is a clone" ;;
		crypt)	expect="cannot be used to destroy an encrypted" ;;
		esac
		[[ $type == vol && $kind == @(snap|clone|crypt) ]] && continue
		clean $dst $other
		log_must zfs create $dst
		make_existing $dst/clone $kind
		dry_and_real "$expect" -F $dst
	done
done

# The same stream without -F, and with the destination's name taken from it
clean $dst $other
dry_and_real ok $dst
for opt in -d -e; do
	clean $dst
	log_must zfs create -p $dst/rdry/clone
	dry_and_real "$nofs" $opt -F $dst
done

# One clone, whose origin has been received before
log_must eval "zfs send $src/base@a >$first"
for opt in "" "-p"; do
	log_must eval "zfs send $opt -i $src/base@a $src/clone@final >$stream"
	for kind in none fs snap clone; do
		case $kind in
		none)	expect=ok ;;
		fs)	expect=$nofs ;;
		snap)	expect="must destroy them to overwrite it" ;;
		clone)	expect="is a clone" ;;
		esac
		[[ -n $opt && $kind != fs ]] && continue
		clean $dst $other
		log_must zfs create $dst
		log_must eval "zfs receive -u $dst/base <$first"
		make_existing $dst/clone $kind
		dry_and_real "$expect" -F $dst/clone
	done
done

# A full stream received as a clone
log_must eval "zfs send $src/clone@final >$stream"
clean $dst $other
log_must zfs create $dst
log_must eval "zfs receive -u $dst/base <$first"
log_must zfs create $dst/clone
dry_and_real "$nofs" -F -o origin=$dst/base@a $dst/clone

# An incremental replication stream that brings a new clone, of a snapshot
# in the stream or of one received before.  With -F the receive first
# destroys a dataset that isn't in the stream, so nothing is in the way;
# but the clone itself, received before, is.
for from in next final; do
	make_source fs
	log_must eval "zfs send -R $src@final >$first"
	log_must zfs snapshot -r $src@next
	log_must zfs clone $src/base@$from $src/new
	log_must zfs snapshot $src/new@next
	log_must eval "zfs send -R -I @final $src@next >$stream"
	for kind in none fs snap clone crypt received; do
		for force in "" "-F"; do
			if [[ $kind == none ]]; then
				expect=ok
			elif [[ -z $force ]]; then
				[[ $kind == @(fs|received) ]] || continue
				expect="must specify -F to overwrite it"
			elif [[ $kind == received ]]; then
				expect="must destroy them to overwrite it"
			else
				expect=ok
			fi
			clean $dst $other
			log_must eval "zfs receive -u $dst <$first"
			if [[ $kind == received ]]; then
				log_must eval "zfs receive -u $dst <$stream"
			else
				make_existing $dst/new $kind
			fi
			dry_and_real "$expect" $force $dst
		done
	done
done

log_pass "'zfs receive -n' of a clone fails when the receive does"
