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
# Copyright (c) 2026 by Will Rouesnel. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/cli_root/zfs_mount/zfs_mount.kshlib

#
# DESCRIPTION:
#	"zfs rollback" and "zfs receive -F" of a mounted file system don't
#	change how it is mounted: neither a property that was set since, nor
#	a temporary mount option.
#
# STRATEGY:
#	For readonly, exec, setuid, atime, xattr and relatime, with both
#	values, check what the file system does (not only what "zfs get"
#	says) after a rollback and after a forced receive:
#	1. The property was changed while it was mounted.
#	2. The same, with a rollback or receive between the two values, as for
#	   a replica that is read-only until it takes over.
#	3. A temporary mount option is in force.
#	4. The property was changed after a temporary option.
#	Properties that don't disturb each other's check go together.
#
#	The rest doesn't depend on the operation, so do it with a rollback:
#	5. The property was changed on the parent (only those that the
#	   module applies to a mounted child).
#	6. A temporary option that changes how xattrs are stored.
#	7. For readonly, a legacy mount: the property, a remount, mount(2)
#	   with only a flag, and a remount that doesn't mention read-only.
#	8. In a read-only pool, a file system is read-only, whatever was asked.
#

verify_runnable "global"

PARENT=$TESTPOOL/options
DIR=$TEST_BASE_DIR/options.$$
STREAM=$TEST_BASE_DIR/options.stream.$$
PROGRAM=$TEST_BASE_DIR/options.zcp.$$
# On FreeBSD ZFS has these two names.  "zfs set setuid=on" doesn't replace the
# kernel's own nosuid there.
is_freebsd && SUID=setuid || SUID=suid

function cleanup
{
	if [[ $(get_pool_prop readonly $TESTPOOL) == on ]]; then
		log_must_busy zpool export $TESTPOOL
		log_must zpool import $TESTPOOL
	fi
	datasetexists $PARENT && destroy_dataset $PARENT -r
	rm -rf $DIR $STREAM $PROGRAM
}

# Prints the time $1 hours ago for touch -t.
function hours_ago
{
	if is_freebsd; then
		date -v-$1H +%Y%m%d%H%M.%S
	else
		date -d "$1 hours ago" +%Y%m%d%H%M.%S
	fi
}

function atime_of
{
	if is_freebsd; then stat -f %Fa $1; else stat -c %x $1; fi
}

# The options of the mount, as the system reports them
function mount_options
{
	if is_freebsd; then
		mount -p | awk -v dir=$DIR '$2 == dir {print $4}'
	else
		awk -v dir=$DIR '$5 == dir {print $6}' /proc/self/mountinfo
	fi
}

# What is in force in the file system?
function in_force # property
{
	typeset file=$DIR/file ret=off before
	case $1 in
	readonly)
		touch $DIR/other 2> /dev/null || ret=on
		;;
	exec)
		$DIR/script 2> /dev/null && ret=on
		;;
	setuid)
		before=$(mount_options)
		[[ -n $before && ,$before, != *,nosuid,* ]] && ret=on
		;;
	atime)
		touch -a -t $(hours_ago 48) $file || log_fail "can't set atime"
		before=$(atime_of $file)
		cat $file > /dev/null
		[[ $(atime_of $file) != $before ]] && ret=on
		;;
	relatime)
		# After the first read the access time is newer than the last
		# change, so with relatime a second one doesn't move it.
		cat $file > /dev/null
		before=$(atime_of $file)
		sleep 0.1
		cat $file > /dev/null
		[[ $(atime_of $file) == $before ]] && ret=on
		;;
	xattr)
		set_xattr test 1 $file > /dev/null 2>&1 && ret=on
		;;
	esac
	echo $ret
}

function option_for # property value
{
	case $1=$2 in
	readonly=on)	echo ro ;;
	readonly=off)	echo rw ;;
	exec=on)	echo exec ;;
	exec=off)	echo noexec ;;
	setuid=on)	echo $SUID ;;
	setuid=off)	echo no$SUID ;;
	atime=on)	echo atime ;;
	atime=off)	echo noatime ;;
	relatime=on)	echo relatime ;;
	relatime=off)	echo strictatime ;;
	xattr=on)	echo xattr ;;
	xattr=off)	echo noxattr ;;
	esac
}

# Set all of $PROPS to one value.
function set_props # value dataset
{
	typeset p args=
	for p in $PROPS; do
		args="$args $p=$1"
	done
	log_must zfs set $args $2
}

# Make file system $FS for operation $1, with a file that is older than two days
function prepare # rollback|receive
{
	datasetexists $PARENT && log_must destroy_dataset $PARENT -r
	log_must zfs create -o mountpoint=none $PARENT
	log_must zfs create -o mountpoint=$DIR $PARENT/fs
	log_must eval "echo contents > $DIR/file"
	log_must touch -m -t $(hours_ago 72) $DIR/file
	log_must eval "printf '#!/bin/sh\nexit 0\n' > $DIR/script"
	log_must chmod 755 $DIR/script
	log_must zfs snapshot $PARENT/fs@1
	FS=$PARENT/fs
	if [[ $1 == receive ]]; then
		log_must zfs unmount $PARENT/fs
		log_must zfs set mountpoint=none $PARENT/fs
		log_must zfs snapshot $PARENT/fs@2
		log_must eval "zfs send -i @1 $PARENT/fs@2 > $STREAM"
		FS=$PARENT/copy
		log_must eval "zfs send $PARENT/fs@1 | \
		    zfs receive -o mountpoint=$DIR $FS"
	fi
	log_must mounted $FS
}

# Replace the contents of the file system while it is mounted.
function replace # rollback|receive
{
	if [[ $1 == rollback ]]; then
		log_must zfs rollback $FS@1
	else
		snapexists $FS@2 && log_must zfs destroy $FS@2
		log_must eval "zfs receive -F $FS < $STREAM"
	fi
}

function expect # property value description
{
	typeset value
	# The module's own record of the option.  On FreeBSD zfs.get_prop()
	# doesn't show temporary options.
	if is_linux; then
		value=$(zfs program -n $TESTPOOL $PROGRAM $FS $1 | \
		    awk '$1 == "return:" {gsub("\047", ""); print $2}')
		[[ $1 == xattr && $value == @(sa|dir) ]] && value=on
		[[ $value == $2 ]] || \
		    log_fail "$3: get_prop says $1 is $value, not $2"
	fi
	value=$(in_force $1)
	[[ $value == $2 ]] || log_fail "$3: $1 is $value, not $2"
	log_note "$3: $1 is $value"
}

function expect_props # value description
{
	typeset p
	for p in $PROPS; do
		expect $p $1 "$2"
	done
}

# Where does a new xattr go?
function xattr_mode
{
	typeset file=$DIR/xattr.$RANDOM$RANDOM
	touch $file && set_xattr test 1 $file > /dev/null || return
	sync_pool $TESTPOOL > /dev/null
	if zdb -dddd $FS $(get_objnum $file) | grep -q "SA xattrs"; then
		echo sa
	else
		echo dir
	fi
}

log_assert "A rollback or a receive doesn't change how a file system is mounted"
log_onexit cleanup

cat > $PROGRAM << EOF
args = ...
argv = args["argv"]
value = zfs.get_prop(argv[1], argv[2])
return value
EOF

for op in rollback receive; do
	prepare $op
	for PROPS in "atime xattr" relatime "readonly exec setuid"; do
		for new in on off; do
			[[ $new == on ]] && old=off || old=on
			what="$op, $old to $new"

			ismounted $FS && log_must zfs unmount $FS
			set_props $old $FS
			[[ $PROPS == relatime ]] && log_must zfs set atime=on $FS
			log_must zfs mount $FS
			set_props $new $FS
			replace $op
			expect_props $new "$what"

			# Both directions, so once is enough.
			if [[ $new == on ]]; then
				set_props off $FS
				expect_props off "$op, on, $op, off, before"
				replace $op
				expect_props off "$op, on, $op, off"
				set_props on $FS
				expect_props on "$op, off, $op, on, before"
				replace $op
				expect_props on "$op, off, $op, on"
			fi

			log_must zfs unmount $FS
			options=
			for prop in $PROPS; do
				options=$options,$(option_for $prop $old)
			done
			# FreeBSD has no option for relatime.
			if is_freebsd && [[ $PROPS == relatime ]]; then
				log_note "no option relatime $old"
				continue
			fi
			log_must zfs mount -o ${options#,} $FS
			expect_props $old "$what, temporary $old, before"
			replace $op
			expect_props $old "$what, temporary $old"
			if [[ $op == rollback ]]; then
				replace $op
				expect_props $old "$what, temporary $old, twice"
			fi
			set_props $new $FS
			expect_props $new "$what, set after temporary, before"
			replace $op
			expect_props $new "$what, set after temporary"
		done

		[[ $op == receive || $PROPS == relatime ]] && continue
		# On Linux, a change on the parent doesn't reach the flags of
		# a child's mount, where these are.
		is_linux && PROPS=${PROPS% exec setuid}
		ismounted $FS || log_must zfs mount $FS
		for prop in $PROPS; do
			log_must zfs inherit $prop $FS
		done
		set_props on $PARENT
		replace $op
		expect_props on "$op, inherited on"
		set_props off $PARENT
		replace $op
		expect_props off "$op, inherited off"
	done
done

# Everything from here on with a rollback, and a new file system
op=rollback
prepare $op

# A temporary option that changes how xattrs are stored
if is_freebsd; then
	set -A modes "dir saxattr sa" "sa dirxattr dir"
else
	set -A modes "dir xattr sa"	# zfs mount has no other options
fi
for mode in "${modes[@]}"; do
	echo "$mode" | read old option new
	log_must zfs unmount $FS
	log_must zfs set xattr=$old $FS
	log_must zfs mount -o $option $FS
	value=$(xattr_mode)
	[[ $value == $new ]] || log_fail "xattr=$old, $option: $value"
	replace $op
	value=$(xattr_mode)
	[[ $value == $new ]] || log_fail "xattr=$old, $option, $op: $value"
done

# readonly with a legacy mount
log_must zfs set mountpoint=legacy $FS
log_must mkdir -p $DIR
for new in off on off; do
	log_must zfs set readonly=$new $FS
	ismounted $FS || log_must mount_default $FS $DIR
	expect readonly $new "$op, legacy, before"
	replace $op
	expect readonly $new "$op, legacy"
done
log_must remount_ro $FS $DIR
replace $op
expect readonly on "$op, legacy, remounted ro"
log_must remount_rw $FS $DIR
expect readonly off "$op, legacy, remounted rw, before"
replace $op
expect readonly off "$op, legacy, remounted rw"
log_must umount $DIR

if is_linux; then
	# The flag of mount(2), without an option
	log_must mount_flags ro $FS $DIR
	expect readonly on "$op, MS_RDONLY, before"
	replace $op
	expect readonly on "$op, MS_RDONLY"

	# A remount that doesn't say ro or rw, on a file system that is
	# mounted differently from its property
	for new in on off; do
		if [[ $new == off ]]; then
			log_must umount $DIR
			log_must zfs set readonly=on $FS
			log_must mount_rw $FS $DIR
		fi
		mount_flags reconfigure $DIR
		ret=$?
		if ((ret == 4)); then
			log_note "no fspick(2), a remount always says ro or rw"
			break
		fi
		((ret == 0)) || log_fail "reconfigure failed: $ret"
		expect readonly $new "$op, remounted without ro or rw, before"
		replace $op
		expect readonly $new "$op, remounted without ro or rw"
	done
	log_must umount $DIR
fi

# A read-only pool, and a mount that doesn't ask for read-only
log_must zfs set readonly=off $FS
log_must_busy zpool export $TESTPOOL
log_must zpool import -o readonly=on $TESTPOOL
if is_linux; then
	log_must mount_flags none $FS $DIR
else
	log_must mount_default $FS $DIR
fi
# Look at the option first: a write that gets through would hang here.
mount_has_ro_option $DIR
mount_is_ro $DIR
log_must umount $DIR

log_pass "A rollback or a receive doesn't change how a file system is mounted"
