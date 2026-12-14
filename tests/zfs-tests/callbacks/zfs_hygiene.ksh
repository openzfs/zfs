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
# Copyright 2026 Oxide Computer Company
#

#
# Keep state that one test, or an earlier aborted run, leaves behind from
# failing the tests that come after it.
#
# zfs_hygiene preflight [-n]
#	Run once before the suite starts.  Look for state that the suite
#	left behind and a clean machine would not have: pools on $DISKS or
#	on test files, ZFS labels on $DISKS and test pools' labels on files
#	under $TEST_BASE_DIR, tunables that an aborted test saved and did
#	not restore, zinject handlers, test users and groups, mounts, loop,
#	lofi and md devices, swap on test devices, scsi_debug and files
#	under $TEST_BASE_DIR.  Clean up what is clearly the suite's own
#	(-n: only report it).  Exit 1 if anything is left that would make
#	tests fail, or that the run would destroy without owning it.
#
# zfs_hygiene record <statefile>
#	Run by the test runner before a group's setup script and before its
#	first test.  Save the state that a test must leave as it found it in
#	<statefile>, for check to compare with.
#
# zfs_hygiene check [-n] <statefile> <label> [<pgid> <groupstatefile>]
#	Run by the test runner after every test and after a group's cleanup
#	script.
#	Print one "<label>: ..." line for each difference from the state in
#	<statefile>.  Undo what is safe to undo without knowing the test
#	(tunables, the ARC's limits, zinject handlers, the properties of the
#	suite's pools, vdevs and datasets, and pools, datasets, labels of
#	exported pools, devices, mounts, users, saved tunables and mount
#	points that the suite owns), so that one leak does not fail the
#	rest of the run.
#	Other files in $TEST_BASE_DIR are only reported, as other programs
#	keep files there too, but a test pool's label on one is cleared.
#	Save the state in <statefile> for the next check.  With <pgid>, also
#	report and kill the processes the test left running in its process
#	group; <groupstatefile> is the statefile of the test's group.  With -n,
#	only report: undo nothing and kill nothing.
#
# zfs_hygiene state
#	Print the state that check records.
#
# Runs as root, on FreeBSD, Linux or illumos.  Reads DISKS, FILES, KEEP,
# STF_SUITE, STF_PATH, PATHDIR, PATH, SUDO_UID and TEST_BASE_DIR (or
# FILEDIR) from the environment.
#
# This script does not source libtest.shlib: it must not exit on the first
# failure, and it runs outside a test, before the suite's PATH is set up.
#

#
# Words are split only where the script asks for it, and never globbed.
# A glob matches dot files too, as os.listdir() and find(1) do.
#
set -o noglob
FIGNORE='@(.|..)'
NL=$'\n'
TAB=$'\t'

#
# Settings, and the names of what the suite creates.
#

UNAME=$(uname)

# Set the variable named by $1 to the path $2 with ".", ".." and extra
# slashes taken out, without looking at the file system, as Python's
# os.path.normpath() does.
function normpath_to
{
	typeset -n _np_out=$1
	typeset _np_path=$2 _np_comp _np_joined= IFS=/
	typeset -i _np_slashes=0 _np_n=0
	typeset -a _np_comps

	if [[ -z $_np_path ]]; then
		_np_out=.
		return
	fi
	if [[ $_np_path == /* ]]; then
		_np_slashes=1
		[[ $_np_path == //* && $_np_path != ///* ]] && _np_slashes=2
	fi
	for _np_comp in $_np_path; do
		[[ -z $_np_comp || $_np_comp == . ]] && continue
		if [[ $_np_comp != .. ]] ||
		    ((_np_slashes == 0 && _np_n == 0)) ||
		    { ((_np_n > 0)) && [[ ${_np_comps[_np_n - 1]} == .. ]]; }
		then
			_np_comps[_np_n++]=$_np_comp
		elif ((_np_n > 0)); then
			((_np_n--))
		fi
	done
	((_np_n > 0)) && _np_joined="${_np_comps[*]:0:_np_n}"
	case $_np_slashes in
	0)	_np_out=${_np_joined:-.} ;;
	1)	_np_out=/$_np_joined ;;
	2)	_np_out=//$_np_joined ;;
	esac
}

function normpath
{
	typeset p

	normpath_to p "$1"
	print -r -- "$p"
}

# The test directory: TEST_BASE_DIR or FILEDIR, normalized.
normpath_to BASEDIR "${TEST_BASE_DIR:-${FILEDIR:-/var/tmp}}"
[[ $BASEDIR == //* ]] && BASEDIR=${BASEDIR#/}
SUDO_UID=${SUDO_UID:-0}
# The run's own PATH directories: STF_PATH (zfs-tests.sh) or PATHDIR
# (zfstest), and PATH as it was before the script sets it.
typeset -a RUN_PATH
function set_run_path
{
	typeset d IFS=:

	for d in "$STF_PATH" "$PATHDIR" $PATH; do
		[[ -n $d ]] && RUN_PATH+=("$d")
	done
}
set_run_path

HYGIENE_DIR=/var/tmp/zfs_hygiene
# Names and sizes of the kernel variables that are tunables (illumos),
# found once per run.
TUNABLE_LIST=$HYGIENE_DIR/tunables.list

# KEEP is a list of pool names, or an egrep expression of them.
typeset -A KEEP_POOLS
function set_keep_pools
{
	typeset pool

	for pool in $(print -r -- "$KEEP" | tr '][^$|()' '        '); do
		KEEP_POOLS[$pool]=1
	done
}
set_keep_pools

# ... or in these directories in $TESTDIR (pam_recursive and
# pam_mount_recursively).
PAM_HOMES="rec mrec"
# Users the tests create and delete (see add_user() callers and acl.cfg).
TEST_USERS="everyone huser other1 other2 pamtestuser pamtestusermrec
    pamtestuserrec puser quser1 quser2 staff1 staff2 zfsgrp zfsrbac zfstest
    zsuser zxtr"
# Groups the suite creates (see add_group() callers).
TEST_GROUPS="everyone hgroup othergrp pamtestgroup pgroup qgroup qgroup1
    qgroup2 zfsgrp"

#
# The patterns below are extended regular expressions that must match a
# whole name.  "$NOT_NL" is "any character but a newline", for the names
# whose pattern must not match across one.
#
NOT_NL="[^$NL]"
# The vdev files of zfs-tests.sh (FILES).
VDEV_FILES='file-vdev[0-9]+'
# Files in the test directory that are not the tests': the scratch files of
# log_must(), and the runner's results, configuration and vdev files.
NOT_TEST_FILES="err|out|test_results|constrained_path\\.$NOT_NL*|zts-$NOT_NL*|"
NOT_TEST_FILES+="$VDEV_FILES|systemd-private-$NOT_NL*|cloud-init$NOT_NL*|"
NOT_TEST_FILES+='zfs_hygiene'
# The smallest vdev (SPA_MINDEVSIZE): a smaller file has no ZFS label.
MIN_VDEV_SIZE=$((64 << 20))
# The state in the label of an exported pool.
POOL_STATE_EXPORTED=1
# The defaults of the dataset properties that zfs inherit cannot reset, as
# zfs get -p shows them.  Set to its default, such a property is the same
# as one not set.
typeset -A NOT_INHERITED=([canmount]=on [volthreading]=on)
for p in quota refquota reservation refreservation defaultuserquota \
    defaultgroupquota defaultprojectquota defaultuserobjquota \
    defaultgroupobjquota defaultprojectobjquota; do
	NOT_INHERITED[$p]=0
done
for p in filesystem_limit snapshot_limit keylocation context fscontext \
    defcontext rootcontext; do
	NOT_INHERITED[$p]=none
done
unset p
# How much of an undo's error and a leaked process's command line a report
# keeps, in bytes: enough for a zfs error, not for a usage message.
ERROR_BYTES=160
ARGS_BYTES=100
# The file of a tunable that save_tunable() saved: tunable-<NAME>, with the
# NAME from tunables.cfg.
SAVED_TUNABLE='tunable-[A-Z0-9_]+'
# The mount points of the test file systems: $TESTDIR, $TESTDIR0-2, and
# $TESTDIR<n> for tests that make more.
TESTDIRS='testdir[0-9]*'
# Those and the other mount points that tests make there, which setup does
# not recreate: $TESTDIR.<n> (mount, clone), testdir_tgt (mv_files),
# testdir_notexisting<pid> (zfs_set) and those of pam.
TEST_MOUNT_DIRS='testdir([0-9]*|\.[0-9]+|_tgt|_notexisting[0-9]+|'
TEST_MOUNT_DIRS+='-multi-home[0-9]*|_run)'
# The files in the test directory, relative to it, that show that a pool
# with another name than testpool* is the suite's: the vdev files of
# zfs-tests.sh, and files in a test file system's mount point.
POOL_FILES="$VDEV_FILES|($TESTDIRS)/.+"
# The files there that the suite makes loop, lofi or md devices on: those,
# the files that tests make (zpool_add, zpool_expand, zpool_create_errinfo,
# zhack, migration), and the files in a test's directory of vdev files
# (slog, zstream).  Another file there may be anyone's.
DEVICE_FILES="$POOL_FILES|vdev([0-9]+|_lo|_errinfo)|disk|mirrordisk|"
DEVICE_FILES+='migration_ufs|(disk2?-slog|backdir-[a-z]+)/.+'
# What the pre-flight removes from the test directory: those, the temporary
# files that default.cfg names (tempfile<pid>), the test zed's directory and
# the results of zfs-tests.sh.
LEFTOVER_FILES="$TESTDIRS|tempfile[0-9]+|zed|"
LEFTOVER_FILES+="zts-(results|leakcheck)\\.$NOT_NL*"
# The mount points that tests make in the test directory.
TEST_MOUNTS="$TESTDIRS|mnt(\\..*)?|null-source"
# zed raises zfs_zevent_len_max when it misses events.
UNSTABLE_TUNABLES='zfs/zfs_dbgmsg_enable zfs/zfs_zevent_len_max'
# illumos prints disks as cXtYdZsN, also with zpool list -P.
CTD_DISK='^c[0-9]+(t[0-9A-Fa-f]+)?d[0-9]+([sp][0-9]+)?$'
# Undo in an order that works: the ARC's limits before their tunables,
# handlers, mounts, swap and dump before the datasets and pools they hold
# busy, pools and labels before the devices and files they are on.
UNDO_ORDER='arc tunable zinject mount swap dump property pool-property
    vdev-property dataset pool label loop lofi md user group module file'
# The devices that the suite makes on its files.
FILE_DEVICES='/dev/loop*|/dev/lofi/*|/dev/md*'

# Does a name match one of the patterns above as a whole?
function fullmatch
{
	typeset re="^($2)\$"

	[[ $1 =~ $re ]]
}

# Is a word in a blank-separated list?
function in_list
{
	[[ -n $1 && " ${2//[[:space:]]/ } " == *" $1 "* ]]
}

function is_kept
{
	[[ -n $1 && -n ${KEEP_POOLS[$1]} ]]
}

#
# Text, files and commands.
#

# The words of a line, split at blanks and tabs as awk does, in the array
# named by $1; missing words are empty.
function words
{
	typeset -n _w=$1
	typeset IFS=" $TAB"

	set -A _w -- $2
}

#
# Read a line into the variable named by $1, as IFS= read -r would.  Not
# IFS= read itself: after one that fails in a function, ksh93u+m 1.0.8 to
# 1.0.10 can leave the next one in a function it calls with an empty
# variable of the same name.
#
function getline
{
	typeset -n _gl=$1
	typeset IFS=

	read -r _gl
}

# Split a line at tabs into the variables named by $2 to $4.
function tab3
{
	typeset -n _t3_a=$2 _t3_b=$3 _t3_c=$4
	typeset _t3_r=$1

	_t3_a=${_t3_r%%$TAB*}
	_t3_r=${_t3_r#"$_t3_a"}
	_t3_r=${_t3_r#$TAB}
	_t3_b=${_t3_r%%$TAB*}
	_t3_r=${_t3_r#"$_t3_b"}
	_t3_c=${_t3_r#$TAB}
}

# The contents of a file, nothing if it can't be read.  Unlike $(<file),
# keep the newlines at the end.
function read_file
{
	[[ -r $1 && ! -d $1 ]] || return
	cat -- "$1" 2>/dev/null
}

# A command's output, nothing if it can't run.
function out
{
	"$@" 2>/dev/null </dev/null
}

function ok
{
	"$@" >/dev/null 2>&1 </dev/null
}

# Is there a command of this name?  If not, set FAILED to say so.
function have
{
	whence -p "$1" >/dev/null && return 0
	FAILED="$1: No such file or directory"
	return 1
}

#
# Run a command for a cleanup.  If it fails, set FAILED to what it said.
#
function must
{
	have "$1" || return 1
	FAILED=$("$@" 2>&1 >/dev/null </dev/null) && return 0
	return 1
}

# The same, with this text on its standard input.
function must_input
{
	typeset text=$1
	shift

	have "$1" || return 1
	FAILED=$(print -rn -- "$text" | "$@" 2>&1 >/dev/null) && return 0
	return 1
}

#
# The same, but kill the command if it takes longer than the given number
# of seconds; then FAILED is empty.  A command stuck in the kernel does not
# die: wait 10 more seconds for it, then leave it.
#
function must_timeout
{
	typeset -i limit=$(($1 * 10)) ticks=0 rc
	shift

	have "$1" || return 1
	"$@" >/dev/null 2>"$TMPD/err" </dev/null &
	typeset pid=$!
	while kill -0 $pid 2>/dev/null; do
		if ((ticks++ >= limit)); then
			kill -9 $pid 2>/dev/null
			ticks=0
			while ((ticks++ < 100)) && kill -0 $pid 2>/dev/null; do
				sleep 0.1
			done
			FAILED=
			return 1
		fi
		sleep 0.1
	done
	wait $pid
	rc=$?
	FAILED=$(<"$TMPD/err")
	return $rc
}

function msg
{
	print -r -- "zfs_hygiene: $*"
}

#
# What the suite owns.
#

#
# zfs-tests.sh runs the pre-flight before it sets its default KEEP (every
# imported pool), so that a pool an earlier run left is not kept.  Keep
# every imported pool that the suite did not make.  Being on $DISKS is not
# enough to show that: DISKS may name the wrong disks.  Not a pool with a
# test pool's name, which would be in the tests' way: the pre-flight
# refuses to run if it is not the suite's.
#
function default_keep
{
	typeset pool

	[[ -n $KEEP ]] && return
	for pool in $(imported_pools); do
		[[ $pool == testpool* ]] && continue
		is_test_pool "$pool" false || KEEP_POOLS[$pool]=1
	done
}

function imported_pools
{
	out zpool list -H -o name
}

function is_zvol
{
	[[ $1 == /dev/zvol/* || $1 == /dev/zd* ]]
}

# The pool of a dataset, snapshot or bookmark.
function pool_of
{
	print -r -- "${1%%[/@#]*}"
}

# The pool of a zvol device (/dev/zvol/[r]dsk/pool/vol or /dev/zdN).
function zvol_pool
{
	typeset path=$1 link found=

	if [[ $path == /dev/zd* ]]; then
		find_paths /dev/zvol l | while getline link; do
			if [[ $(realpath "$link") == "$path" ]]; then
				found=$link
				break
			fi
		done
		path=$found
	fi
	[[ $path == /dev/zvol/* ]] || return
	path=${path#/dev/zvol/}
	path=${path#@(dsk|rdsk)/}
	pool_of "$path"
}

#
# The paths under top of the given type (find -type), sorted, one per
# line.  Not for paths that may have a newline in them.
#
function find_paths
{
	find -H "$1" -type "$2" -print 2>/dev/null | sort
}

#
# The regular files under directory $1, at any depth, sorted, in the array
# named by $2.  Unlike find_paths, any name will do.
#
function files_under
{
	typeset -n _fu_found=$2
	typeset -a _fu_dirs _fu_paths
	typeset _fu_path
	integer _fu_i=0

	set -A _fu_found
	_fu_dirs=("$1")
	while ((_fu_i < ${#_fu_dirs[@]})); do
		set +o noglob
		_fu_paths=("${_fu_dirs[_fu_i]}"/* "${_fu_dirs[_fu_i]}"/.[!.]* \
		    "${_fu_dirs[_fu_i]}"/..?*)
		set -o noglob
		((_fu_i++))
		for _fu_path in "${_fu_paths[@]}"; do
			if [[ -L $_fu_path ]]; then
				continue
			elif [[ -d $_fu_path ]]; then
				_fu_dirs+=("$_fu_path")
			elif [[ -f $_fu_path ]]; then
				_fu_found+=("$_fu_path")
			fi
		done
	done
	((${#_fu_found[@]} > 0)) || return 0
	set -s -- "${_fu_found[@]}"
	_fu_found=("$@")
}

function under_basedir
{
	typeset path

	normpath_to path "$1"
	[[ $path == "$BASEDIR"/* ]]
}

#
# Is this one of the suite's files in the test directory: $2 is a pattern
# of their paths relative to it (POOL_FILES or DEVICE_FILES).
#
function is_suite_file
{
	typeset path=$1

	[[ -n $path ]] && normpath_to path "$path"
	under_basedir "$path" && fullmatch "${path:${#BASEDIR} + 1}" "$2"
}

#
# A name for a state line, which holds one mount: a newline and a
# backslash as /proc/self/mounts and mount -p write them.
#
function escape
{
	typeset s=$1

	s=${s//\\/\\134}
	print -r -- "${s//$NL/\\012}"
}

#
# Mounted file systems, one "special<TAB>mountpoint<TAB>fstype" line each,
# with a tab, a newline and a backslash in a name escaped (\011, \012 and
# \134).  Undo that with mount_field.
#
function mounts
{
	case $UNAME in
	SunOS)
		# The fields are separated by tabs, and names are not escaped.
		awk -F'\t' '{
			for (i = 1; i <= 3; i++) {
				f[i] = $i
				gsub(/\\/, "\\134", f[i])
			}
			print f[1] "\t" f[2] "\t" f[3]
		}' /etc/mnttab 2>/dev/null
		;;
	Linux|FreeBSD)
		if [[ $UNAME == Linux ]]; then
			read_file /proc/self/mounts
		else
			out mount -p
		fi | awk '
		    function unescape(s,   r, c, n) {
			r = ""
			while (match(s, /\\[0-7][0-7][0-7]/)) {
				n = (substr(s, RSTART + 1, 1) * 64) + \
				    (substr(s, RSTART + 2, 1) * 8) + \
				    substr(s, RSTART + 3, 1)
				c = sprintf("%c", n)
				if (c == "\\")
					c = "\\134"
				else if (c == "\t")
					c = "\\011"
				else if (c == "\n")
					c = "\\012"
				r = r substr(s, 1, RSTART - 1) c
				s = substr(s, RSTART + 4)
			}
			return r s
		    }
		    {
			print unescape($1) "\t" unescape($2) "\t" \
			    unescape($3)
		    }'
		;;
	esac
}

# Undo the escapes of mounts.
function mount_field
{
	typeset -n _mf=$1
	typeset _mf_s=$2

	_mf_s=${_mf_s//\\011/$TAB}
	_mf_s=${_mf_s//\\012/$NL}
	_mf=${_mf_s//\\134/\\}
}

#
# Is a file system mounted on or under this path?  The mount table may give
# the path that the symbolic links in it lead to.
#
function mounted_under
{
	typeset path=$1 real dev mnt fstype line

	real=$(realpath "$path")
	mounts | while getline line; do
		tab3 "$line" dev mnt fstype
		mount_field mnt "$mnt"
		[[ $mnt == "$path" || $mnt == "$path"/* ||
		    $mnt == "$real" || $mnt == "$real"/* ]] && return 0
	done
	return 1
}

# The vdev files that zfs-tests.sh makes (FILES), if DISKS is empty.
function run_files
{
	typeset f

	[[ -n $DISKS ]] && return
	for f in $FILES; do
		normpath "$f"
	done
}

#
# The first of the files in use (files_in_use(), the array named by $2)
# that is this path or under it, or nothing.
#
function in_use_under
{
	typeset _iu_path=$1 _iu_f _iu_first=
	typeset -n _iu_used=$2

	for _iu_f in "${!_iu_used[@]}"; do
		[[ $_iu_f == "$_iu_path" || $_iu_f == "$_iu_path"/* ]] ||
		    continue
		[[ -z $_iu_first || $_iu_f < $_iu_first ]] && _iu_first=$_iu_f
	done
	print -r -- "$_iu_first"
}

#
# The name, GUID and state (POOL_STATE_*) of the pool whose ZFS label is on
# a device or file, in LABEL_NAME, LABEL_GUID and LABEL_STATE; empty for
# what it does not have.
#
function label
{
	typeset text

	text=$(out zdb -l "$1")
	LABEL_NAME=$(print -r -- "$text" | awk '
	    /^ *name: \047.*\047$/ {
		sub(/^ *name: \047/, ""); sub(/\047$/, ""); print; exit }')
	LABEL_GUID=$(print -r -- "$text" | awk '
	    /^ *pool_guid: [0-9]+$/ { print $2; exit }')
	LABEL_STATE=$(print -r -- "$text" | awk '
	    /^ *state: [0-9]+$/ { print $2; exit }')
}

# The paths in a directory, sorted, in the array named by $2.
function listdir
{
	typeset -n _l=$2

	set -A _l
	[[ -d $1 && -r $1 ]] || return
	set +o noglob
	_l=("$1"/*)
	set -o noglob
	[[ ${#_l[@]} == 1 && ! -e ${_l[0]} && ! -L ${_l[0]} ]] && set -A _l
}

# Is this a regular file big enough to be a vdev?
function is_vdev_sized
{
	[[ -f $1 && ! -L $1 ]] && [[ -n $(find "$1" -prune -type f \
	    -size +$((MIN_VDEV_SIZE - 1))c -print 2>/dev/null) ]]
}

#
# Regular files big enough to be vdevs, among the paths in the array named
# by $1 and in the ones that are directories, in the array named by $2
# (which may be the same array).
#
function vdev_sized_files
{
	typeset -n _vs_top=$1 _vs_found=$2
	typeset -a _vs_files _vs_sub
	typeset _vs_path

	for _vs_path in "${_vs_top[@]}"; do
		if [[ -d $_vs_path && ! -L $_vs_path ]]; then
			if ! mounted_under "$_vs_path"; then
				listdir "$_vs_path" _vs_sub
				_vs_files+=("${_vs_sub[@]}")
			fi
		else
			_vs_files+=("$_vs_path")
		fi
	done
	set -A _vs_found
	for _vs_path in "${_vs_files[@]}"; do
		is_vdev_sized "$_vs_path" && _vs_found+=("$_vs_path")
	done
}

#
# The files that an imported pool or a loop, lofi or md device uses, as
# the keys of the (new, empty) associative array named by $1.
#
function files_in_use
{
	typeset -n _fu_used=$1
	typeset _fu_line _fu_f
	typeset -a _fu_w

	{
		out zpool list -vHP | awk '{ print $1 }'
		state_devices
	} | while getline _fu_line; do
		words _fu_w "$_fu_line"
		for _fu_f in "${_fu_w[@]}"; do
			# A path is as the test gave it, which may be
			# /var/tmp//testdir/vdev.
			[[ $_fu_f == /* ]] && normpath_to _fu_f "$_fu_f"
			_fu_used[$_fu_f]=1
		done
	done
}

#
# The files among the paths in the array named by $1 that have the label
# of a test pool that is not imported, and that are not in the array of
# files in use named by $2: "path<TAB>pool" in the array named by $3.  An
# exported pool may have the name of one that is imported: tell them apart
# by GUID.
#
function stale_test_labels
{
	typeset -n _sl_paths=$1 _sl_used=$2 _sl_stale=$3
	typeset _sl_path _sl_imported

	set -A _sl_stale
	_sl_imported=" $(print -r -- $(out zpool get -H -o value guid)) "
	for _sl_path in "${_sl_paths[@]}"; do
		LABEL_NAME= LABEL_GUID=
		[[ -n ${_sl_used[$_sl_path]} ]] || label "$_sl_path"
		if [[ $LABEL_NAME == testpool* ]] &&
		    ! is_kept "$LABEL_NAME" && [[ -z $LABEL_GUID ||
		    $_sl_imported != *" $LABEL_GUID "* ]]; then
			_sl_stale+=("$_sl_path$TAB$LABEL_NAME")
		fi
	done
}

#
# The labels of exported pools that are not in use: any pool's on $DISKS,
# a test pool's on a vdev-sized file in the test directory, as "<pool>
# <path>" lines.  "zpool import" finds them.  Not those of destroyed
# pools, which every "zpool destroy" leaves.
#
function exported_labels
{
	typeset imported disk path
	typeset -a disks paths files
	typeset -A used on_disks

	imported=" $(print -r -- $(out zpool get -H -o value guid)) "
	files_in_use used
	for disk in $(test_disks); do
		for path in $(disk_paths "$disk"); do
			disks+=("$path")
		done
	done
	for path in $DISKS; do
		[[ -f $path ]] && disks+=("$path")
	done
	for path in "${disks[@]}"; do
		on_disks[$path]=1
	done
	listdir "$BASEDIR" paths
	for path in "${paths[@]}"; do
		fullmatch "${path##*/}" "$NOT_TEST_FILES" || files+=("$path")
	done
	vdev_sized_files files files
	for path in "${disks[@]}" "${files[@]}"; do
		[[ -n ${used[$path]} ]] && continue
		LABEL_NAME= LABEL_GUID= LABEL_STATE=
		label "$path"
		[[ $LABEL_STATE == "$POOL_STATE_EXPORTED" && -n $LABEL_NAME &&
		    $LABEL_NAME != *[[:space:]]* ]] || continue
		[[ -z $LABEL_GUID || $imported != *" $LABEL_GUID "* ]] ||
		    continue
		is_kept "$LABEL_NAME" && continue
		[[ -n ${on_disks[$path]} || $LABEL_NAME == testpool* ]] &&
		    print -r -- "$LABEL_NAME $path"
	done
}

# The names of a vdev's device and of the devices under it, one per line.
function devices_under
{
	typeset path

	if [[ $UNAME == Linux ]]; then
		path=$(realpath "$1")
		print -r -- "${path##*/}"
		print -r -- $(out lsblk -snlo NAME "$path") | tr ' ' '\n'
	else
		print -r -- "${1##*/}"
		disks_of "$1"
	fi
}

#
# Unmount a file system by force, or without force if it cannot be
# forced: illumos cannot force tmpfs or lofs.
#
function unmount
{
	ok umount -f "$1" || must umount "$1"
}

# Delete a user or a group: del_account user|group <name>.
function del_account
{
	if [[ $UNAME == FreeBSD ]]; then
		must pw "$1"del "$2"
	else
		must "$1"del "$2"
	fi
}

#
# The disk of a disk or partition: on illumos, the device name without
# /dev/dsk/ or the partition or slice suffix.
#
function disk_of
{
	typeset name=${1##*/}

	if [[ $UNAME == @(FreeBSD|Linux) ]]; then
		disks_of "$1" | tail -1
	else
		print -r -- "$name" | sed -E 's/[sp][0-9]+$//'
	fi
}

#
# FreeBSD: the disks and md devices under each GEOM provider (a partition,
# a label such as gpt/rootfs, an eli or mirror device), from the GEOM tree
# that kern.geom.conftxt prints depth first: "provider disk..." lines.
#
GEOM_DISKS=
function geom_disks
{
	[[ -n $GEOM_DISKS ]] && return
	GEOM_DISKS=$(out sysctl -n kern.geom.conftxt | awk '
	    $3 != "" && $1 ~ /^[0-9]+$/ {
		depth = $1 + 0
		n = depth
		kind[n] = $2
		name[n] = $3
		for (i = 0; i <= n; i++)
			if (kind[i] == "DISK" || kind[i] == "MD")
				has[$3 SUBSEP name[i]] = 1
		providers[$3] = 1
	    }
	    END {
		for (p in providers) {
			line = p
			for (k in has) {
				split(k, f, SUBSEP)
				if (f[1] == p)
					line = line " " f[2]
			}
			print line
		}
	    }')
	[[ -n $GEOM_DISKS ]] || GEOM_DISKS=$NL
}

# FreeBSD: the GEOM providers that are partitions or on one, one per line.
GEOM_PARTS=
function geom_partitions
{
	[[ -n $GEOM_PARTS ]] && return
	GEOM_PARTS=$(out sysctl -n kern.geom.conftxt | awk '
	    $3 != "" && $1 ~ /^[0-9]+$/ {
		n = $1 + 0
		kind[n] = $2
		for (i = 0; i <= n; i++)
			if (kind[i] == "PART") {
				print $3
				break
			}
	    }')
	[[ -n $GEOM_PARTS ]] || GEOM_PARTS=$NL
}

#
# The disks under a disk, partition, dm, md or GEOM device, one per line:
# more than one for a device on several disks.  A loop device counts as a
# disk.
#
function disks_of
{
	typeset dev=$1 name path line
	typeset -a w

	case $UNAME in
	FreeBSD)
		name=${dev#/dev/}
		geom_disks
		print -r -- "$GEOM_DISKS" | while getline line; do
			words w "$line"
			[[ ${w[0]} == "$name" ]] || continue
			print -r -- "${w[@]:1}" | tr ' ' '\n' | sort -u
			return
		done
		print -r -- "${name##*/}" | sed -E 's/[ps][0-9]+[a-h]?$//'
		;;
	Linux)
		path=$dev
		[[ $path == /* ]] || path=/dev/$path
		path=$(realpath "$path")
		out lsblk -snlo NAME,TYPE "$path" |
		    awk '$2 == "disk" || $2 == "loop" { print $1; n++ }
		    END { exit n == 0 }' || print -r -- "${path##*/}"
		;;
	*)
		disk_of "$dev"
		;;
	esac
}

#
# The disks of $DISKS, and the ones under a DISKS entry that is a device on
# disks (a FreeBSD gpt/ label, an eli or mirror device), one per line.
#
TEST_DISKS=
function test_disks
{
	typeset disk

	if [[ -z $TEST_DISKS ]]; then
		TEST_DISKS=$(for disk in $DISKS; do
			disks_of "$disk"
		done | sort -u)
		[[ -n $TEST_DISKS ]] || TEST_DISKS=$NL
	fi
	[[ $TEST_DISKS == "$NL" ]] || print -r -- "$TEST_DISKS"
}

# The disks of $DISKS that a device is on, one per line.
function test_disks_of
{
	typeset disk tests

	tests=" $(print -r -- $(test_disks)) "
	disks_of "$1" | while getline disk; do
		[[ $tests == *" $disk "* ]] && print -r -- "$disk"
	done
}

# Is this one of $DISKS, or on one?
function is_test_disk
{
	[[ -n $(test_disks_of "$1") ]]
}

# The file behind a loop, lofi or md device, if any.
function backing_file
{
	typeset file

	case $UNAME in
	Linux)
		file=$(out losetup -nO BACK-FILE "$1")
		print -r -- "${file%" (deleted)"}"
		;;
	SunOS)
		out lofiadm "$1"
		;;
	FreeBSD)
		out mdconfig -lv -u "${1##*/}" | awk 'NR == 1 { print $4 }'
		;;
	esac
}

function is_scsi_debug
{
	[[ $(read_file "/sys/block/$1/device/model") == scsi_debug* ]]
}

# The disks that scsi_debug provides, one per line.
function scsi_debug_disks
{
	typeset path
	typeset -a paths

	listdir /sys/block paths
	for path in "${paths[@]}"; do
		is_scsi_debug "${path##*/}" && print -r -- "${path##*/}"
	done
}

#
# Is this vdev path something the suite creates its pools on: one of
# $DISKS, a file under the test directory, a loop, lofi or md device on
# one of the suite's files, a zvol, or a scsi_debug disk?
#
function is_test_vdev
{
	typeset path=$1 pool disk tests

	under_basedir "$path" && return 0
	if is_zvol "$path"; then
		pool=$(zvol_pool "$path")
		[[ -n $pool ]] && ! is_kept "$pool"
		return
	fi
	if [[ $path == @($FILE_DEVICES) ]] &&
	    is_suite_file "$(backing_file "$path")" "$DEVICE_FILES"; then
		return 0
	fi
	# All of the disks under it: a device on DISKS and another disk is
	# not the suite's.
	tests=" $(print -r -- $(test_disks)) "
	disks_of "$path" | while getline disk; do
		[[ -n $disk && $tests == *" $disk "* ]] && continue
		[[ $UNAME == Linux ]] && is_scsi_debug "$disk" && continue
		return 1
	done
	return 0
}

#
# Is this swap device one that a test added: a zvol of a pool that is not
# kept?  Tests add swap only on zvols; other swap, also in the test
# directory, may be the host's.
#
function is_test_swap
{
	is_zvol "$1" && is_test_vdev "$1"
}

# The leaf vdevs of a pool, one per line.
function pool_vdevs
{
	typeset name

	out zpool list -vHP "$1" | awk '{ print $1 }' |
	    while getline name; do
		if [[ $name == /* ]]; then
			print -r -- "$name"
		elif [[ $name =~ $CTD_DISK ]]; then
			print -r -- "/dev/dsk/$name"
		fi
	done
}

#
# A pool the suite made and left behind: all its vdevs are test vdevs, and
# it has a test pool's name or is on the suite's vdev files, on a loop,
# lofi or md device on one of them, on scsi_debug, or (unless $2 is false)
# on $DISKS.
#
function is_test_pool
{
	typeset pool=$1 disks_suffice=${2:-true} vdev any=false strong=false

	[[ $pool == testpool* ]] && strong=true
	for vdev in $(pool_vdevs "$pool"); do
		any=true
		is_test_vdev "$vdev" || return 1
		if is_suite_file "$vdev" "$POOL_FILES"; then
			strong=true
		elif [[ $vdev == @($FILE_DEVICES) ]]; then
			if is_suite_file "$(backing_file "$vdev")" \
			    "$POOL_FILES" || { $disks_suffice &&
			    is_test_disk "$vdev"; }; then
				strong=true
			fi
		elif [[ $vdev == /dev/* ]] && ! is_zvol "$vdev" &&
		    { $disks_suffice || ! is_test_disk "$vdev"; }; then
			strong=true
		fi
	done
	$any && $strong
}

# Is this a test user, with the home directory that add_user() gives it?
function is_test_home
{
	typeset user=$1 home=$2 homes

	in_list "$user" "$TEST_USERS" || return 1
	# add_user() puts it in one of these.
	for homes in "$BASEDIR" /var/tmp; do
		[[ $home == "$homes/$user" ]] && return 0
	done
	for homes in $PAM_HOMES; do
		[[ $home == "$BASEDIR/testdir/$homes/$user" ]] && return 0
	done
	return 1
}

# How pgrep and pkill find a zed that zed_start() started.
function test_zed_pattern
{
	typeset basedir

	basedir=$(print -r -- "$BASEDIR" | sed 's/[]^$*+?(){}|.[\\]/\\&/g')
	print -r -- "zed .*-d $basedir/zed( |\$)"
}

#
# Could only root, or the user who runs the suite, have made path lead
# where it does: is each directory above it a real directory that one of
# them owns, which no one else can write in, or only with the sticky bit?
#
function trusted_path
{
	typeset parent=$1 owners groups o g ids

	[[ $parent == /* ]] || return 1
	owners="-user 0 -o -user $(id -u)"
	groups="-group 0 -o -group $(id -g)"
	# The uid and gid of SUDO_USER, "uid gid".
	[[ -n $SUDO_USER ]] && ids=$(out getent passwd "$SUDO_USER" |
	    awk -F: 'NR == 1 { print $3, $4 }')
	if [[ -n $ids ]]; then
		owners+=" -o -user ${ids% *}"
		groups+=" -o -group ${ids#* }"
	fi
	while [[ $parent != / ]]; do
		parent=${parent%/*}
		[[ -n $parent ]] || parent=/
		# Split the -user and -group lists into words.
		set -A o -- $owners
		set -A g -- $groups
		[[ -n $(find "$parent" -prune -type d \( "${o[@]}" \) \
		    \( -perm -1000 -o ! \( -perm -002 -o -perm -020 \
		    ! \( "${g[@]}" \) \) \) -print 2>/dev/null) ]] || return 1
	done
	return 0
}

#
# Is this a mount that a test made: on one of the test mount points in the
# test directory, or of a test vdev?  Not a FUSE mount, which any user can
# make, nor one on a path that another user could change.
#
function is_test_mount
{
	typeset mnt=$1 fstype=$2 dev=$3 top

	[[ $fstype == fuse* ]] && return 1
	trusted_path "$mnt" || return 1
	if under_basedir "$mnt"; then
		top=${mnt:${#BASEDIR} + 1}
		top=${top%%/*}
		fullmatch "$top" "$TEST_MOUNTS" && return 0
	fi
	[[ $dev == /dev/* ]] && is_test_vdev "$dev"
}

# Whether a pool is suspended.  Its health does not say so on illumos.
function pool_suspended
{
	out zpool status "$1" |
	    grep -Eq 'faulted in response to IO failures|pool is suspended'
}

function pool_health
{
	typeset health

	health=$(out zpool list -H -o health "$1")
	print -r -- $health
}

#
# Destroy a pool the suite left behind.  Destroying a suspended pool can
# hang, but zpool clear resumes it if what made its I/O fail is gone, e.g.
# a tunable that the check has undone.  Not if it is faulted: that needs a
# reboot.
#
function destroy_pool
{
	typeset pool=$1 health

	if pool_suspended "$pool"; then
		# zpool clear sleeps in the kernel if the pool suspends again.
		must_timeout 60 zpool clear "$pool"
		if pool_suspended "$pool"; then
			FAILED="pool $pool is suspended"
			return 1
		fi
	fi
	health=$(pool_health "$pool")
	if [[ $health != @(ONLINE|DEGRADED) ]]; then
		FAILED="pool $pool is $health"
		return 1
	fi
	must_timeout 300 zpool destroy -f "$pool"
}

#
# The state a test must leave as it found it, one "<type> <name> [value]"
# line per item.
#

#
# The names and IDs of a dataset, snapshot or bookmark, and (unless $2 is
# false) of all under it: "name<TAB>id" lines.  An ID
# ("<guid>:<createtxg>") does not change when a dataset is renamed or a
# clone promoted, and tells a received snapshot from its source, which has
# the same GUID.  A bookmark has its snapshot's GUID and createtxg; it
# cannot be renamed, but moves with its file system: its ID is its file
# system's and its own name.
#
function dataset_ids
{
	typeset target=$1 recurse=${2:-true} row guid txg name fs fs_id
	typeset -A ids
	typeset -a order r

	$recurse && r=(-r)
	out zfs list -H -t all -o guid,createtxg,name "${r[@]}" "$target" |
	    while getline row || [[ -n $row ]]; do
		guid=${row%%$TAB*}
		txg= name=
		if [[ $row == *$TAB* ]]; then
			row=${row#*$TAB}
			txg=${row%%$TAB*}
			[[ $row == *$TAB* ]] && name=${row#*$TAB}
		fi
		[[ -n ${ids[$name]+set} ]] || order+=("$name")
		ids[$name]="$guid:$txg"
	done
	for name in "${order[@]}"; do
		if [[ $name == *#* ]]; then
			fs=${name%%#*}
			fs_id=${ids[$fs]}
			if [[ -z $fs_id ]]; then
				fs_id=$(dataset_ids "$fs" false |
				    while getline row; do
					[[ ${row%$TAB*} == "$fs" ]] &&
					    print -r -- "${row##*$TAB}"
				done | tail -1)
			fi
			ids[$name]="$fs_id#${name#*#}"
		fi
		print -r -- "$name$TAB${ids[$name]}"
	done
}

#
# The datasets, snapshots and bookmarks in the suite's pools that are not
# suspended, and their IDs ("dsid <pool> <id>", see dataset_ids).
#
function state_datasets
{
	typeset pool row

	for pool in "$@"; do
		dataset_ids "$pool" | while getline row; do
			[[ ${row%$TAB*} == *[/@#]* ]] || continue
			print -r -- "dataset ${row%$TAB*}"
			print -r -- "dsid $pool ${row##*$TAB}"
		done
	done
}

#
# The rows of "zfs get" or "zpool get" with -H -p -o
# name,property,value,source, as "<source> <name> <property> <value>"
# lines, but not the properties of a name with blanks in it.  A value may
# have tabs.
#
function properties
{
	typeset cmd=$1 sub=$2

	shift 2
	out "$cmd" "$sub" -H -p -o name,property,value,source "$@" |
	    awk -F"$TAB" 'NF >= 4 && ($1 $2) !~ /[[:space:]]/ {
		v = $3
		for (i = 4; i < NF; i++)
			v = v "\t" $i
		print $NF " " $1 " " $2 " " v
	    }'
}

#
# The properties of the suite's pools that are not suspended, their vdevs
# and datasets (not snapshots):
#	property <dataset> <property> <value>
#	pool-property <pool> <property> <value>
#	vdev-property <pool> <vdev> <property> <value>
# Of a dataset, the properties set on it, which zfs inherit resets, but
# not one that zfs inherit cannot reset set to its default.  Of a pool or
# vdev, all that can be set, as only a value sets one back; but not the
# version or features, which go only up.
#
function state_properties
{
	typeset pool p defaults=

	for p in "${!NOT_INHERITED[@]}"; do
		defaults+=" $p=${NOT_INHERITED[$p]}"
	done
	for pool in "$@"; do
		properties zfs get -r -t filesystem,volume -s local all \
		    "$pool" | HYG_DEFAULTS=$defaults awk '
		    BEGIN {
			n = split(ENVIRON["HYG_DEFAULTS"], d, " ")
			for (i = 1; i <= n; i++)
				unset[d[i]] = 1
		    }
		    !(NF == 4 && (($3 "=" $4) in unset)) {
			sub(/^[^ ]* /, "property ")
			print
		    }'
		properties zpool get all "$pool" | HYG_POOL=$pool awk '
		    ($1 == "local" || $1 == "default") &&
		    $3 != "version" && $3 !~ /^feature@/ {
			sub(/^[^ ]* [^ ]* /, "")
			print "pool-property " ENVIRON["HYG_POOL"] " " $0
		    }'
		properties zpool get all "$pool" all-vdevs |
		    HYG_POOL=$pool awk '$1 == "local" || $1 == "default" {
			sub(/^[^ ]* /, "")
			print "vdev-property " ENVIRON["HYG_POOL"] " " $0
		    }'
	done
}

# Where Linux has a module's tunables.
function parameters
{
	print -r -- "/sys/module/$1/parameters"
}

# awk: the chosen value of "cycle [fastest] original", or the value.
AWK_CHOICE='
    function choice(v,   i, j) {
	for (i = length(v); i > 0; i--) {
		if (substr(v, i, 1) != "[")
			continue
		j = index(substr(v, i + 1), "]")
		if (j > 0)
			return substr(v, i + 1, j - 1)
	}
	return v
    }'

#
# The state of the Linux tunables (module/parameter) that root can write,
# from the files named on standard input.  For a choice like
# "cycle [fastest] original", keep the choice.
#
function linux_tunables
{
	awk -v module="$1" -v unstable=" $UNSTABLE_TUNABLES " "$AWK_CHOICE"'
	    {
		path = $0
		name = path
		sub(/.*\//, "", name)
		name = module "/" name
		if (index(unstable, " " name " "))
			next
		while ((getline v < path) > 0)
			if (v != "")
				print "tunable " name " " choice(v)
		close(path)
	    }'
}

#
# The lines of the tunable list: the name and size (in hex) of each of the
# named kernel variables (in the file $1) in the output of mdb's ::nm.
#
function sunos_tunable_sizes
{
	HYG_NAMES=$1 awk -F'|' '
	    BEGIN {
		names = ENVIRON["HYG_NAMES"]
		while ((getline n < names) > 0)
			want[n] = 1
	    }
	    NF >= 7 && index($3, "OBJT") {
		name = $7
		gsub(/ /, "", name)
		size = $2
		sub(/^0x0*/, "", size)
		if (name in want)
			print name, size
	    }'
}

#
# Is HYGIENE_DIR a directory that only root can write, not a symbolic link
# that someone else made?
#
function hygiene_dir_trusted
{
	[[ -n $(find "$HYGIENE_DIR" -prune -type d -user "$(id -u)" \
	    ! -perm -020 ! -perm -002 -print 2>/dev/null) ]]
}

#
# The size of each tunable, found once per run, in the associative array
# TUNABLE_SIZE.
#
typeset -A TUNABLE_SIZE
function sunos_tunable_list
{
	typeset trusted=false sizes names name size

	mkdir -m 755 "$HYGIENE_DIR" 2>/dev/null
	hygiene_dir_trusted && trusted=true
	if $trusted && [[ -s $TUNABLE_LIST ]]; then
		sizes=$(read_file "$TUNABLE_LIST")
	else
		names=$TMPD/names
		# The kernel variables the tests change.  kmem_mtb_move is
		# set with mdb -kw by tests on some branches.
		{
			print kmem_mtb_move
			find -H "$STF_SUITE/tests" "$STF_SUITE/include" \
			    -type f -exec awk '{
				s = $0
				while (match(s, "(set|get|save|restore)" \
				    "_tunable(32|64)? +\"?[a-z_0-9]+")) {
					m = substr(s, RSTART, RLENGTH)
					s = substr(s, RSTART + RLENGTH)
					sub(/^[^ ]* +"?/, "", m)
					print m
				}
			    }' {} + 2>/dev/null
		} | sort -u >"$names"
		sizes=$(print '::nm' | mdb -k 2>/dev/null |
		    sunos_tunable_sizes "$names")
		if $trusted; then
			if [[ -n $sizes ]]; then
				print -r -- "$sizes" >"$TUNABLE_LIST"
			else
				: >"$TUNABLE_LIST"
			fi
		fi
	fi
	# Only names go to mdb, where a line starting with ! runs a command.
	print -r -- "$sizes" | while read -r name size _; do
		[[ $name == +([a-z_0-9]) ]] && TUNABLE_SIZE[$name]=$size
	done
}

#
# The state of the tunables that mdb printed with name/X or name/J, from
# standard input.
#
function sunos_tunables
{
	awk -F: 'NF == 2 && $2 ~ /[^ ]/ {
		v = $2
		gsub("[ \t\r\f\v\034\035\036\037]", "", v)
		print "tunable " $1 " 0x" v
	}'
}

function state_tunables
{
	typeset module name prints=

	case $UNAME in
	Linux)
		for module in zfs spl; do
			find -H "$(parameters $module)" -type f -perm -200 \
			    -print 2>/dev/null | sort | linux_tunables $module
		done
		;;
	FreeBSD)
		# -W leaves out the read-only ones, such as counters, which no
		# test can set.  For a choice like "cycle [fastest] original",
		# keep the choice.
		out sysctl -W -e vfs.zfs | awk "$AWK_CHOICE"'{
			name = $0
			value = ""
			i = index($0, "=")
			if (i) {
				name = substr($0, 1, i - 1)
				value = substr($0, i + 1)
			}
			print "tunable " name " " choice(value)
		}'
		;;
	SunOS)
		sunos_tunable_list
		for name in "${!TUNABLE_SIZE[@]}"; do
			case ${TUNABLE_SIZE[$name]} in
			4)	prints+="$name/X$NL" ;;
			8)	prints+="$name/J$NL" ;;
			esac
		done
		print -rn -- "$prints" | mdb -k 2>/dev/null | sunos_tunables
		;;
	esac
}

function set_tunable
{
	typeset name=$1 value=$2 path fmt

	case $UNAME in
	Linux)
		path="$(parameters "${name%%/*}")/${name#*/}"
		[[ $name == */* ]] || path="$(parameters "$name")/"
		if ! FAILED=$( { print -r -- "$value" >"$path"; } 2>&1); then
			FAILED=${FAILED:-"cannot write $path"}
			return 1
		fi
		FAILED=
		;;
	FreeBSD)
		must sysctl "$name=$value"
		;;
	SunOS)
		sunos_tunable_list
		case ${TUNABLE_SIZE[$name]} in
		4)	fmt=W ;;
		8)	fmt=Z ;;
		*)	FAILED=; return 1 ;;
		esac
		must_input "$name/$fmt $value$NL" mdb -kw
		;;
	esac
}

# The start of the names of the ARC's min and max tunables.
function arc_tunable
{
	case $UNAME in
	Linux)		print zfs/zfs_arc_ ;;
	FreeBSD)	print vfs.zfs.arc. ;;
	esac
}

# The ARC's limit $1 (c_min or c_max).
function arc_limit
{
	state_arc | awk -v n="$1" '$2 == n { print $3 }'
}

#
# Set the ARC's limits as set_arc_limits() in libtest.shlib does.  The ARC
# rejects or ignores a maximum at or below its current minimum, so lower the
# minimum out of its way first if needed.
#
function set_arc_limits
{
	typeset c_min=$1 c_max=$2 tunable now

	tunable=$(arc_tunable)
	now=$(arc_limit c_min)
	[[ -n $now ]] || now=0
	if ((c_max <= now)); then
		# The smallest minimum the ARC accepts (2 << SPA_MAXBLOCKSHIFT)
		set_tunable "${tunable}min" $((32 << 20)) || return
	fi
	set_tunable "${tunable}max" "$c_max" &&
	    set_tunable "${tunable}min" "$c_min"
}

#
# The zinject handlers: the words of each line that starts with a handler
# id (its id, its pool, ...; the last ones count the I/O it matched).
#
function zinject_handlers
{
	out zinject | awk '$1 ~ /^[0-9]+$/'
}

#
# Mounts that are not ZFS datasets: on disks, loop devices, zvols, or in
# the test directory, as "mountpoint<TAB>fstype<TAB>special" lines,
# escaped as mounts escapes them.
#
function other_mounts
{
	typeset dev mnt fstype line m

	mounts | while getline line; do
		tab3 "$line" dev mnt fstype
		[[ $fstype == zfs ]] && continue
		mount_field m "$mnt"
		if [[ $dev == /dev/* ]] || under_basedir "$m"; then
			print -r -- "$mnt$TAB$fstype$TAB$dev"
		fi
	done
}

# The state line of an other_mounts line.
function mount_line
{
	typeset mnt fstype dev

	tab3 "$1" mnt fstype dev
	mount_field mnt "$mnt"
	mount_field fstype "$fstype"
	mount_field dev "$dev"
	print -r -- "$(escape "$mnt") $(escape "$fstype") $(escape "$dev")"
}

#
# "<device> <backing file>" for each loop device.  losetup pads the device
# names to the same width.
#
function loop_devices
{
	typeset line dev backing

	out losetup -nO NAME,BACK-FILE -l | while getline line; do
		line=${line##+( )}
		line=${line%%+( )}
		dev=${line%% *}
		backing=
		[[ $line == *" "* ]] && backing=${line#* }
		backing=${backing##+( )}
		backing=${backing%%+( )}
		line="$dev ${backing%" (deleted)"}"
		print -r -- "${line%%+( )}"
	done
}

function swap_devices
{
	case $UNAME in
	Linux)	read_file /proc/swaps ;;
	SunOS)	out swap -l ;;
	FreeBSD) out swapctl -l ;;
	esac | awk 'NR > 1 { print $1 }'
}

# The dump device (illumos).
function dump_devices
{
	[[ $UNAME == SunOS ]] || return
	out dumpadm | awk '$1 == "Dump" && $2 == "device:" { print $3 }'
}

#
# "<device> <backing file>" for each lofi device.  The file is between the
# device and the options, and may have blanks in it.
#
function lofi_devices
{
	typeset line dev rest

	out lofiadm | awk 'NR > 1' | while getline line; do
		line=${line##+([ $TAB])}
		line=${line%%+([ $TAB])}
		dev=${line%% *}
		rest=
		[[ $line == *" "* ]] && rest=${line#* }
		rest=${rest##+([ $TAB])}
		rest=${rest%%+([[:space:]])}
		[[ ${rest##+([[:space:]])} == *[[:space:]]* ]] || continue
		rest=${rest%[[:space:]]*}
		rest=${rest%%+([[:space:]])}
		[[ -n $dev ]] && print -r -- "$dev $rest"
	done
}

#
# "<device> <backing file>" for each md device ("-" if it has none).  The
# fields are separated by tabs; the file may have blanks in it.
#
function md_devices
{
	out mdconfig -lv | awk -F'\t' 'NF >= 4 {
		d = $1; f = $4
		gsub(/^ +| +$/, "", d)
		gsub(/^ +| +$/, "", f)
		print d " " f
	}'
}

function state_devices
{
	swap_devices | sed 's/^/swap /'
	dump_devices | sed 's/^/dump /'
	case $UNAME in
	Linux)
		loop_devices | sed 's/^/loop /'
		out dmsetup ls | awk '$1 != "No" { print "dm " $1 }'
		[[ -d /sys/module/scsi_debug ]] && print "module scsi_debug"
		# A write to /dev/zvol/... before udev makes the link leaves a
		# regular file there that udev never replaces.
		find_paths /dev/zvol f | sed 's/^/zvolfile /'
		;;
	SunOS)
		lofi_devices | sed 's/^/lofi /'
		;;
	FreeBSD)
		md_devices | sed 's/^/md /'
		;;
	esac
}

# The files and directories the tests made in the test directory.
function test_files
{
	typeset path name
	typeset -a paths

	listdir "$BASEDIR" paths
	for path in "${paths[@]}"; do
		# Not this script's own, if the test directory is /tmp.
		[[ ${path##*/} == "${TMPD##*/}" ]] || print -r -- "${path##*/}"
	done | while getline name; do
		fullmatch "$name" "$NOT_TEST_FILES" || print -r -- "$name"
	done
}

function state_misc
{
	typeset f

	print -r -- "hostid $(out hostid)"
	awk -F: '{ print "user " $1 " " $6 }' /etc/passwd 2>/dev/null
	awk -F: '{ print "group " $1 }' /etc/group 2>/dev/null
	if [[ $UNAME == SunOS ]]; then
		out share | awk '{ print "share " $2 }'
	else
		for f in /etc/exports.d/zfs.exports /etc/zfs/exports; do
			read_file "$f" | awk '!/^#/ && NF { print "share " $1 }'
		done
	fi
	# An in-tree build runs zed as lt-zed.
	if ok pgrep -x zed || ok pgrep -x lt-zed; then
		print "process zed"
	fi
	test_files | sed 's/^/file /'
}

#
# The ARC's size limits.  Writing 0 to zfs_arc_max or zfs_arc_min does not
# undo an earlier non-zero value, so the limits can stay changed while the
# tunables read as before.
#
function state_arc
{
	if [[ $UNAME == Linux ]]; then
		read_file /proc/spl/kstat/zfs/arcstats | awk '
		    $1 == "c_max" || $1 == "c_min" { print "arc " $1 " " $3 }'
		return
	fi
	case $UNAME in
	SunOS)
		out kstat -p zfs:0:arcstats:c_max zfs:0:arcstats:c_min
		;;
	FreeBSD)
		out sysctl kstat.zfs.misc.arcstats.c_max \
		    kstat.zfs.misc.arcstats.c_min
		;;
	esac | awk '{
		n = $1
		sub(/:+$/, "", n)
		sub(/.*[:.]/, "", n)
		print "arc " n " " $2
	}'
}

# The state, sorted as sort does in the C locale.
function state
{
	typeset pool line
	typeset -a pools tests live

	set -A pools -- $(imported_pools)
	for pool in "${pools[@]}"; do
		is_test_pool "$pool" && tests+=("$pool")
	done
	{
		for pool in "${pools[@]}"; do
			print -r -- "pool $pool"
		done
		for pool in "${tests[@]}"; do
			if pool_suspended "$pool"; then
				print -r -- "suspended $pool"
			else
				live+=("$pool")
			fi
		done
		state_datasets "${live[@]}"
		state_properties "${live[@]}"
		exported_labels | sed 's/^/label /'
		state_tunables
		state_arc
		zinject_handlers | awk '{ print "zinject " $1 " " $2 }'
		other_mounts | while getline line; do
			print -r -- "mount $(mount_line "$line")"
		done
		state_devices
		state_misc
	} | sort -u
}

#
# The leak check: what changed since the last check, which changes to
# report, and how to undo them.
#

# What identifies a state line; the rest of the line is its value.
function key
{
	typeset -a f

	words f "$1"
	case ${f[0]} in
	hostid|dump)	print -r -- "${f[0]}" ;;
	tunable|arc)	print -r -- "${f[0]} ${f[1]}" ;;
	property|pool-property)
			print -r -- "${f[0]} ${f[1]} ${f[2]}" ;;
	vdev-property)	print -r -- "${f[0]} ${f[1]} ${f[2]} ${f[3]}" ;;
	*)		print -r -- "$1" ;;
	esac
}

function value
{
	typeset k

	k=$(key "$1")
	print -r -- "${1:${#k} + 1}"
}

# The awk functions key() and value(), as above.
AWK_KEY='
    function key(line,   f) {
	split(line, f)
	if (f[1] == "hostid" || f[1] == "dump")
		return f[1]
	if (f[1] == "tunable" || f[1] == "arc")
		return f[1] " " f[2]
	if (f[1] == "property" || f[1] == "pool-property")
		return f[1] " " f[2] " " f[3]
	if (f[1] == "vdev-property")
		return f[1] " " f[2] " " f[3] " " f[4]
	return line
    }
    function value(line) {
	return substr(line, length(key(line)) + 2)
    }
    function strip(s) {
	sub(/^[ \t]+/, "", s)
	sub(/[ \t]+$/, "", s)
	return s
    }
'

#
# The reports in the file $2 that still describe the state in the file $1:
# a leak that is gone, e.g. removed by a cleanup, may come back from a
# later test, which is then to blame for it.  Exit 1 if some are gone.
#
function still_true
{
	# Not awk -v, which would take a backslash as an escape.
	HYG_STATE=$1 awk "$AWK_KEY"'
	    BEGIN {
		state = ENVIRON["HYG_STATE"]
		while ((getline line < state) > 0) {
			s = strip(line)
			now[s] = 1
			k[++n] = key(s)
			v[n] = value(s)
		}
	    }
	    {
		text = $0
		what = text
		rest = ""
		i = index(text, " ")
		if (i) {
			what = substr(text, 1, i - 1)
			rest = substr(text, i + 1)
		}
		keep = 1
		if (what == "leaked")
			keep = (rest in now)
		else if (what == "removed")
			keep = !(rest in now)
		else if (what == "changed") {
			keep = 0
			for (j = 1; j <= n && !keep; j++) {
				p = k[j] " "
				q = " -> " v[j]
				if (substr(rest, 1, length(p)) == p &&
				    length(rest) >= length(q) &&
				    substr(rest, length(rest) - length(q) + 1) \
				    == q)
					keep = 1
			}
		}
		if (keep)
			print
		else
			gone = 1
	    }
	    END { exit gone }' "$2"
}

# The file in which check keeps what it reported and did not undo.
function reported_file
{
	typeset dir=${1%/*}

	[[ $1 == */* ]] || dir=.
	[[ -n $dir ]] || dir=/
	print -r -- "$dir/.leakcheck-reported"
}

#
# The changes reported before that the state now (the file $2) still
# shows, in the file $3.  Forget the others (unless $4 is false): a leak
# that is gone, e.g. removed by a cleanup or by a group's setup, is a new
# leak if it comes back.
#
function still_reported
{
	typeset statefile=$1 now=$2 still=$3 update=${4:-true} reported

	reported=$(reported_file "$statefile")
	if [[ -f $reported ]]; then
		if ! still_true "$now" "$reported" >"$still" && $update; then
			cp "$still" "$reported"
		fi
	else
		: >"$still"
	fi
}

#
# The changes from the state in the file $1 to the state in the file $2
# that are the leak of the script that just ran, six lines each: what
# ("leaked", "removed" or "changed"), the line, the line it was, the text
# of the report, and the place of its kind in UNDO_ORDER and its depth,
# which order the undo.  The
# files $3 and $4 hold the states before the first script of this
# statefile and of the group, the file $5 what was reported before, and $6
# is "test" if the script is a test, not a setup or cleanup.
#
function changes
{
	# Not awk -v, which would take a backslash as an escape.
	HYG_OLD=$1 HYG_NEW=$2 HYG_BASE=$3 HYG_GBASE=$4 HYG_REPORTED=$5 \
	    HYG_IS_TEST=$6 HYG_DIRS="^($TEST_MOUNT_DIRS)\$" \
	    HYG_UNDO_ORDER=$UNDO_ORDER awk "$AWK_KEY"'
	    BEGIN {
		old = ENVIRON["HYG_OLD"]
		new = ENVIRON["HYG_NEW"]
		basefile = ENVIRON["HYG_BASE"]
		gbasefile = ENVIRON["HYG_GBASE"]
		reportedfile = ENVIRON["HYG_REPORTED"]
		is_test = ENVIRON["HYG_IS_TEST"]
		dirs = ENVIRON["HYG_DIRS"]
		nkinds = split(ENVIRON["HYG_UNDO_ORDER"], kinds)
		while ((getline line < old) > 0) {
			k = key(line)
			was[k] = line
			if (!(k in seen)) {
				seen[k] = 1
				wk[++nw] = k
			}
		}
		while ((getline line < new) > 0) {
			nl[++nn] = line
			now[key(line)] = 1
		}
		# Closed: gbasefile may be basefile.
		while ((getline line < basefile) > 0)
			base[line] = 1
		close(basefile)
		while ((getline line < gbasefile) > 0)
			gbase[line] = 1
		close(gbasefile)
		while ((getline line < reportedfile) > 0)
			reported[line] = 1
		close(reportedfile)
		changes()
	    }
	    function add(what, line, old,   f, kind, name, rest, text) {
		split(line, f)
		kind = f[1]
		name = f[2]
		rest = substr(line, length(kind) + 2)
		text = what " " line
		if (what == "changed")
			text = "changed " key(line) " " value(old) " -> " \
			    value(line)
		n++
		W[n] = what; L[n] = line; O[n] = old
		K[n] = kind; N[n] = name; R[n] = rest; X[n] = text
		T[n] = strip(text)
		if (kind == "pool")
			gone[name] = 1
		if (kind == "dataset")
			made[rest] = 1
	    }
	    # Is this the property of a dataset, pool or vdev made or
	    # destroyed?  A pool or vdev has every property that can be set
	    # but a user property: another one comes or goes with it.
	    function went_with_its_holder(i,   f) {
		if (K[i] == "property")
			return (N[i] in made) || (pool_of(N[i]) in gone)
		split(L[i], f)
		return (N[i] in gone) || (W[i] != "changed" &&
		    index(f[K[i] == "vdev-property" ? 4 : 3], ":") == 0)
	    }
	    function place(kind,   i) {
		for (i = 1; i <= nkinds; i++)
			if (kinds[i] == kind)
				return i - 1
		return nkinds
	    }
	    function depth(kind, rest) {
		if (kind == "mount") {	# Unmount the deepest first.
			sub(/ [^ ]*$/, "", rest)
			sub(/ [^ ]*$/, "", rest)
			return -gsub(/\//, "", rest)
		}
		if (kind == "dataset" && rest ~ /[@#]/)
			return 1	# Snapshots after file systems.
		return 0
	    }
	    function pool_of(ds) {
		if (match(ds, /[\/@#]/))
			return substr(ds, 1, RSTART - 1)
		return ds
	    }
	    function changes(   i, k, line, what, kind) {
		for (i = 1; i <= nn; i++) {
			line = nl[i]
			k = key(line)
			if (!(k in was))
				add("leaked", line, "")
			else if (was[k] != line)
				add("changed", line, was[k])
		}
		for (i = 1; i <= nw; i++)
			if (!(wk[i] in now))
				add("removed", was[wk[i]], "")
		for (i = 1; i <= n; i++) {
			what = W[i]; line = L[i]; kind = K[i]
			# The tests of a group may set the hostid, which its
			# setup saves and its cleanup restores (mmp): check it
			# for the whole group.
			if (is_test == "test" && what == "changed" &&
			    kind == "hostid")
				continue
			# What the group setup made is the group to manage (a
			# test that destroys it is left to the tests after
			# it), and what an earlier test made was a leak by
			# that test.  A property unset is changed, not
			# destroyed.
			if (what == "removed" && !(line in gbase) &&
			    kind !~ /^(pool-|vdev-)?property$/)
				continue
			# Something there before the first test is not a
			# leak.
			if (what == "leaked" && (line in base))
				continue
			# Setup recreates the testdir* mount points.
			if (what == "removed" && kind == "file" && R[i] ~ dirs)
				continue
			# The IDs only tell renamed datasets from leaked ones.
			if (kind == "dsid")
				continue
			# Reported before and not undone: do not blame the
			# group cleanup.
			if (T[i] in reported)
				continue
			# The datasets of a pool made or destroyed went with
			# it.
			if (kind == "dataset" && (pool_of(N[i]) in gone))
				continue
			if (kind ~ /^(pool-|vdev-)?property$/ &&
			    went_with_its_holder(i))
				continue
			# A leaked pool that is suspended is reported as a
			# pool.
			if (kind == "suspended" && (N[i] in gone))
				continue
			# A label that a test removed, or that a pool imported
			# before left when it was exported, which is reported
			# as the pool.
			if (kind == "label" && (what != "leaked" ||
			    (N[i] in gone)))
				continue
			print what
			print line
			print O[i]
			print X[i]
			print place(kind)
			print depth(kind, R[i])
		}
	    }' </dev/null
}

# What follows "<kind> " in the lines of a state file of that kind.
function of_kind
{
	typeset line

	[[ -f $1 ]] || return
	while getline line || [[ -n $line ]]; do
		[[ $line == "$2 "* ]] && print -r -- "${line#"$2 "}"
	done <"$1"
}

#
# Undo one change, if it is safe without knowing the test: put tunables
# back, and remove what the test added and the suite owns.  $1 to $3 are
# what, the line and the line it was; KNOWN is the "<pool> <ID>" of each
# dataset that was there before (see dataset_ids).  Return 1 if it was not
# undone, with FAILED set to what went wrong, or empty if this script does
# not undo it.  If it was partly undone, set NOTE to what to report.
#
function undo
{
	typeset what=$1 line=$2 was=$3 kind name rest op path dataset
	typeset busy ids id pool found mnt fstype dev m n
	typeset -a w files stale
	typeset -A used pools

	FAILED=
	NOTE=
	words w "$line"
	kind=${w[0]}
	name=${w[1]}
	rest=${line:${#kind} + 1}
	op="$what $kind"
	case $op in
	"changed arc")
		restore_arc
		;;
	"changed tunable")
		set_tunable "$name" "$(value "$was")"
		;;
	"leaked zinject")	# zinject <id> <pool>
		words w "$rest"
		is_kept "${w[1]}" && return 1
		must zinject -c "$name"
		;;
	"leaked mount")		# mount <mountpoint> <fstype> <special>
		# Its fields may have blanks in them: find the mount it is.
		n=0
		while getline m; do
			[[ $(mount_line "$m") == "$rest" ]] || continue
			((n++))
			found=$m
		done <<<"$(other_mounts)"
		((n == 1)) || return 1
		tab3 "$found" mnt fstype dev
		mount_field mnt "$mnt"
		mount_field fstype "$fstype"
		mount_field dev "$dev"
		is_test_mount "$mnt" "$fstype" "$dev" || return 1
		unmount "$mnt"
		;;
	"leaked dataset")
		# Names may have spaces.  Its descendants and clones are leaks
		# too, and may be gone already.
		dataset=$rest
		ok zfs list -t all "$dataset" || return 0
		# A dataset that was there before, renamed (or a snapshot
		# moved by "zfs promote"), may be it or under it: leave it.
		typeset recurse=true
		[[ $dataset == *[@#]* ]] && recurse=false
		pool=$(pool_of "$dataset")
		ids=$(dataset_ids "$dataset" $recurse)
		while getline id; do
			[[ -n $id ]] || continue
			if [[ -n ${KNOWN["$pool ${id##*$TAB}"]} ]]; then
				NOTE='left: it holds a dataset that was there before'
				return 1
			fi
		done <<<"$ids"
		# Not -R: a dataset that was there before may be a clone of
		# it (after "zfs promote"), and must be left.
		if $recurse; then
			must zfs destroy -rf "$dataset"
		else
			must zfs destroy "$dataset"
		fi
		;;
	"leaked pool")
		# After the tunables, which may have suspended it.
		! is_kept "$name" && is_test_pool "$name" || return 1
		destroy_pool "$name"
		;;
	*" property")		# property <dataset> <property> <value>
		is_kept "$(pool_of "$name")" && return 1
		if [[ $what != leaked ]]; then
			must zfs set "${w[2]}=$(value "${was:-$line}")" "$name"
		elif [[ -n ${NOT_INHERITED[${w[2]}]} ]]; then
			m=${NOT_INHERITED[${w[2]}]}
			# Not quota=0, which zfs set refuses.
			[[ $m == 0 ]] && m=none
			must zfs set "${w[2]}=$m" "$name"
		else
			must zfs inherit "${w[2]}" "$name"
		fi
		;;
	*" pool-property"|*" vdev-property")
		# <kind> <pool> [<vdev>] <property> <value>
		is_kept "$name" && return 1
		if [[ $kind == pool-property ]]; then
			n=${w[2]}
			set -A w -- "$name"
		else
			n=${w[3]}
			set -A w -- "$name" "${w[2]}"
		fi
		m=
		[[ $what == leaked ]] || m=$(value "${was:-$line}")
		# Setting nothing removes a user property and unsets a string
		# that was not set ("-"); "none" unsets a number.
		[[ $m == - ]] && ok zpool set "$n=" "${w[@]}" && return 0
		[[ $m == - ]] && m=none
		must zpool set "$n=$m" "${w[@]}"
		;;
	"leaked label")		# label <pool> <path>
		path=${rest#"$name "}
		[[ $NL$(exported_labels)$NL == *"$NL$name $path$NL"* ]] ||
		    return 1
		must zpool labelclear -f "$path"
		;;
	"changed dump")
		typeset to=$(value "$was")
		to=${to##+([[:space:]])}
		must dumpadm -d "${to%%+([[:space:]])}"
		;;
	"leaked process")
		# A test zed (zed_start()) left running, not some other zed.
		[[ $name == zed ]] && ok pgrep -f "$(test_zed_pattern)" ||
		    return 1
		must pkill -f "$(test_zed_pattern)"
		;;
	"leaked loop"|"leaked lofi"|"leaked md")	# <dev> <file>
		is_suite_file "${rest:${#name} + 1}" "$DEVICE_FILES" ||
		    return 1
		case $kind in
		loop)	must losetup -d "$name" ;;
		lofi)	must lofiadm -d "$name" ;;
		md)	must mdconfig -d -u "$name" ;;
		esac
		;;
	"leaked swap")
		is_test_swap "$name" || return 1
		if [[ $UNAME == SunOS ]]; then
			must swap -d "$name"
		else
			must swapoff "$name"
		fi
		;;
	"leaked user")		# user <name> <home>
		typeset home=${w[2]}
		is_test_home "$name" "$home" || return 1
		del_account user "$name" && must rm -rf "$home"
		;;
	"leaked group")
		in_list "$name" "$TEST_GROUPS" || return 1
		del_account group "$name"
		;;
	"leaked zvolfile")
		[[ $name == /dev/zvol/* ]] || return 1
		must rm -f "$name"
		;;
	"leaked module")
		must modprobe -r "$name"
		;;
	"leaked file")
		#
		# Package managers, editors and builds also keep files in the
		# test directory (/var/tmp by default), which come and go
		# while a test runs.  Remove only a saved tunable, which fails
		# the next test that saves it, and a test file system's mount
		# point, which fails the next setup that makes it.
		#
		path="$BASEDIR/$rest"
		if fullmatch "$rest" "$SAVED_TUNABLE"; then
			[[ -f $path && ! -L $path ]] && [[ -n $(find "$path" \
			    -prune -user root -print 2>/dev/null) ]] ||
			    return 1
			must rm -f "$path"
			return
		fi
		if fullmatch "$rest" "$TESTDIRS"; then
			mounted_under "$path" && return 1
			# A leaked pool that could not be destroyed may be on
			# it.
			files_in_use used
			busy=$(in_use_under "$path" used)
			if [[ -n $busy ]]; then
				FAILED="a pool or device uses $busy"
				return 1
			fi
			must rm -rf "$path"
			return
		fi
		# Of another file, clear a test pool's label, which a later
		# test's "zpool import -d $TEST_BASE_DIR" would find, and
		# leave the file.
		files=("$path")
		vdev_sized_files files files
		((${#files[@]} > 0)) || return 1
		files_in_use used
		stale_test_labels files used stale
		((${#stale[@]} > 0)) || return 1
		for m in "${stale[@]}"; do
			must zpool labelclear -f "${m%$TAB*}" || return 1
			pools[${m##*$TAB}]=1
		done
		NOTE="cleared the label of pool $(print -r -- $(printf \
		    '%s\n' "${!pools[@]}" | sort))"
		NOTE+="; left the file"
		return 1
		;;
	*)
		return 1
		;;
	esac
}

#
# Set the ARC's limits, then their tunables, back as RECORDED holds them,
# as restore_arc_limits() in libtest.shlib does: writing a tunable's 0
# back alone leaves the limits as the test set them.
#
function restore_arc
{
	typeset c_min=${RECORDED["arc c_min"]} c_max=${RECORDED["arc c_max"]}
	typeset tunable n now

	tunable=$(arc_tunable)
	[[ -n $tunable && -n $c_min && -n $c_max ]] || return 1
	now="$(arc_limit c_min) $(arc_limit c_max)"
	if [[ $now != "$c_min $c_max" ]]; then
		set_arc_limits "$c_min" "$c_max" || return 1
	fi
	for n in max min; do
		[[ -n ${RECORDED["tunable $tunable$n"]} ]] || continue
		set_tunable "$tunable$n" "${RECORDED["tunable $tunable$n"]}" ||
		    return 1
	done
	now="$(arc_limit c_min) $(arc_limit c_max)"
	if [[ $now != "$c_min $c_max" ]]; then
		FAILED="ARC limits are ${now% *} and ${now#* }"
		return 1
	fi
}

UNDONE=' (undone)'

# Undo a change, and set RESULT to what to add to its report.
function undo_result
{
	typeset error

	if undo "$@"; then
		RESULT=$UNDONE
	elif [[ -n $NOTE ]]; then
		RESULT=" ($NOTE)"
	else
		error=$(print -rn -- "$FAILED" |
		    tr '\t\n\v\f\r\034\035\036\037' '         ')
		error=$(print -r -- $error)
		RESULT=
		[[ -n $error ]] &&
		    RESULT=" (undo failed: ${error:0:ERROR_BYTES})"
	fi
}

#
# A column of ps for one process; nothing if it is gone, or if this ps
# cannot print it.
#
function ps_column
{
	out ps -o "$2=" -p "$1"
}

# The state of a process, as ps prints it: D, R, S, Z and so on.
function process_state
{
	if [[ $UNAME == FreeBSD ]]; then
		ps_column "$1" state
	else
		ps_column "$1" s
	fi
}

#
# Report and kill the processes a test left running, e.g. background jobs.
# The runner starts each test in a process group of its own.
#
function check_processes
{
	typeset statefile=$1 label=$2 pgid=$3 report_only=$4
	typeset zed_was_running=false pid state args command leak
	typeset -i i

	[[ -f $statefile ]] && grep -qx 'process zed' "$statefile" &&
	    zed_was_running=true
	for pid in $(out pgrep -g "$pgid"); do
		# Skip a zombie: it holds nothing, and init reaps it, e.g. a
		# subshell that the test's shell left when it exited.
		state=$(process_state $pid)
		[[ $state == Z* ]] && continue
		# Nothing from ps: the process exited since pgrep, or ps
		# cannot describe it (busybox ps has no -p).  Report it unless
		# it exited.
		args=$(ps_column $pid args)
		if [[ -z $state || -z $args ]] && ! kill -0 $pid 2>/dev/null
		then
			continue
		fi
		# A test may restart the zed that was running before it
		# (zed_stop, then zed_start).
		command=$(ps_column $pid comm)
		[[ $command == @(zed|lt-zed) ]] && $zed_was_running && continue
		args=${args:-?}
		leak="$label: leaked process $pid ${args:0:ARGS_BYTES}"
		if $report_only; then
			print -r -- "$leak"
			continue
		fi
		kill -9 $pid 2>/dev/null
		# A process stuck in the kernel does not die.
		for ((i = 0; i < 10; i++)); do
			kill -0 $pid 2>/dev/null || break
			sleep 0.5
		done
		if kill -0 $pid 2>/dev/null; then
			state=$(process_state $pid)
			print -r -- "$leak (undo failed: still running, state" \
			    "${state:-?})"
		else
			print -r -- "$leak$UNDONE"
		fi
	done
}

#
# Setup recreates the testdir* mount points, so an empty one left behind
# does no harm.  Remove it (rmdir removes only an empty directory), without
# a report.  $1 and $2 are what and the line; $3 is false to only check.
#
function is_empty_testdir
{
	typeset what=$1 line=$2 remove=$3 rest path
	typeset -a entries

	[[ $what == leaked && $line == "file "* ]] || return 1
	rest=${line#file }
	fullmatch "$rest" "$TEST_MOUNT_DIRS" || return 1
	path="$BASEDIR/$rest"
	if $remove; then
		rmdir -- "$path" 2>/dev/null
		return
	fi
	[[ -d $path && ! -L $path && -r $path ]] || return 1
	listdir "$path" entries
	((${#entries[@]} == 0))
}

#
# Save the state that check compares with, before a test or a group
# starts.  <statefile>.base keeps it for the whole test or group.
#
function record
{
	typeset statefile=$1

	# Remove the last group's statefiles first, so that if this record
	# fails, the next check records instead of comparing with them.
	rm -f -- "$statefile" "$statefile.base"
	state >"$TMPD/now" || exit 1
	still_reported "$statefile" "$TMPD/now" "$TMPD/still"
	cp "$TMPD/now" "$statefile.base" || exit 1
	cp "$TMPD/now" "$statefile" || exit 1
}

#
# The state, with the datasets and properties of the pools that are
# suspended as they were (in the file $1): they can't be listed, and when
# the pool resumes, the ones that differ are the changes.
#
function state_held
{
	typeset was=$1 held line kind

	state >"$TMPD/held"
	held=" $(print -r -- $(of_kind "$TMPD/held" suspended)) "
	if [[ $held == "  " ]]; then
		cat "$TMPD/held"
		return
	fi
	{
		cat "$TMPD/held"
		of_kind "$was" dataset | while getline line; do
			[[ $held == *" $(pool_of "$line") "* ]] &&
			    print -r -- "dataset $line"
		done
		of_kind "$was" dsid | while getline line; do
			[[ $held == *" ${line%% *} "* ]] &&
			    print -r -- "dsid $line"
		done
		for kind in property pool-property vdev-property; do
			of_kind "$was" $kind | while getline line; do
				[[ $held == *" $(pool_of "${line%% *}") "* ]] &&
				    print -r -- "$kind $line"
			done
		done
	} | sort -u
}


# Print a report, and remember it unless it was undone.
function report
{
	typeset label=$1 text=$2 result=$3 reported=$4

	text=${text##+([ $TAB])}
	text=${text%%+([ $TAB])}
	print -r -- "$label: $text$result"
	[[ $result == "$UNDONE" ]] || print -r -- "$text" >>"$reported"
}

#
# The changes of check: CW (what), CL (the line), CO (the line it was) and
# CT (the text of the report); CK and CD (the place of their kind in
# UNDO_ORDER and the depth) order the undo, then CT.  ORDER is the order
# of the undo, NCHANGES how many there are.  RECORDED has the value of
# each ARC limit and tunable in the statefile, by key.
#
typeset -a CW CL CO CT CK CD ORDER
typeset -i NCHANGES
typeset -A KNOWN RECORDED

# Does the change $1 come after the change $2 in the undo?
function undo_after
{
	typeset -i a=$1 b=$2

	((CK[a] != CK[b])) && return $((CK[a] < CK[b]))
	((CD[a] != CD[b])) && return $((CD[a] < CD[b]))
	[[ ${CT[a]} > ${CT[b]} ]]
}

#
# Load the changes from the statefile $1 to the state in $TMPD/now, and
# the ones reported before that are still true in $TMPD/still.  $2 is the
# group's statefile, $3 "test" if the script is a test.
#
function load_changes
{
	typeset statefile=$1 group=$2 is_test=$3 base group_base line name
	typeset -i n=0 j

	base="$statefile.base"
	group_base="$group.base"
	[[ -f $group_base ]] || group_base=$base
	[[ -f $base ]] || base=/dev/null
	[[ -f $group_base ]] || group_base=/dev/null
	changes "$statefile" "$TMPD/now" "$base" "$group_base" \
	    "$TMPD/still" "$is_test" >"$TMPD/changes"
	unset CW CL CO CT CK CD ORDER
	while getline "CW[$n]" && getline "CL[$n]" && getline "CO[$n]" &&
	    getline "CT[$n]" && getline "CK[$n]" && getline "CD[$n]"; do
		# Insert it in the order.
		for ((j = n; j > 0; j--)); do
			undo_after ${ORDER[j - 1]} $n || break
			ORDER[j]=${ORDER[j - 1]}
		done
		ORDER[j]=$n
		((n++))
	done <"$TMPD/changes"
	unset "CW[$n]" "CL[$n]" "CO[$n]" "CT[$n]" "CK[$n]" "CD[$n]"
	NCHANGES=n

	of_kind "$statefile" dsid | while getline line; do
		KNOWN[$line]=1
	done
	awk -v t="$(arc_tunable)" '$1 == "arc" ||
	    $1 == "tunable" && ($2 == t "min" || $2 == t "max") {
		print $1 " " $2
		print $3
	    }' "$statefile" | while getline name && getline line; do
		RECORDED[$name]=$line
	done
}

#
# Undo the changes in ORDER (unless $3 is true, to only report), and
# report the ones not undone with the label $1 and in the file $2.
#
function undo_changes
{
	typeset label=$1 reported=$2 report_only=$3 rm_empty=true destroys
	typeset kind
	typeset -i i destroyed=0
	typeset -a w failed again left
	typeset -A result

	$report_only && rm_empty=false
	for i in "${ORDER[@]}"; do
		is_empty_testdir "${CW[i]}" "${CL[i]}" $rm_empty && continue
		words w "${CL[i]}"
		kind=${w[0]}
		RESULT=
		$report_only || undo_result "${CW[i]}" "${CL[i]}" "${CO[i]}"
		destroys=false
		if [[ $kind == dataset ]] ||
		    [[ $kind == pool && ${CW[i]} == leaked ]]; then
			destroys=true
		fi
		if $destroys && [[ $RESULT != "$UNDONE" ]] && ! $report_only
		then
			# Reported after the retries below.
			failed+=($i)
			result[$i]=$RESULT
			continue
		fi
		$destroys && [[ $RESULT == "$UNDONE" ]] && destroyed=1
		report "$label" "${CT[i]}" "$RESULT" "$reported"
	done
	#
	# A leaked file system cannot be destroyed while a clone of it is
	# left, nor a pool while a pool on its zvol is, which may come after
	# it: try again while that helps.
	#
	((destroyed)) && again=("${failed[@]}")
	while ((${#again[@]} > 0)); do
		for i in "${again[@]}"; do
			undo_result "${CW[i]}" "${CL[i]}" "${CO[i]}"
			result[$i]=$RESULT
		done
		set -A left
		for i in "${again[@]}"; do
			[[ ${result[$i]} == "$UNDONE" ]] || left+=($i)
		done
		if ((${#left[@]} < ${#again[@]})); then
			again=("${left[@]}")
		else
			set -A again
		fi
	done
	for i in "${failed[@]}"; do
		report "$label" "${CT[i]}" "${result[$i]}" "$reported"
	done
}

function check
{
	typeset statefile=$1 label=$2 pgid=$3 group=$4 report_only=$5
	typeset update=true is_test=

	if [[ -n $pgid ]]; then
		check_processes "$statefile" "$label" "$pgid" $report_only
	fi

	if [[ ! -f $statefile ]]; then
		# There is nothing to compare with: say so, so that a caller
		# that did not record first finds out.
		print -r -- "$label: no state was recorded before it;" \
		    "recording it now"
		record "$statefile"
		return
	fi

	state_held "$statefile" >"$TMPD/now" || exit 1
	$report_only && update=false
	still_reported "$statefile" "$TMPD/now" "$TMPD/still" $update
	[[ -n $pgid ]] && is_test=test	# Only a test's check has a pgid.
	load_changes "$statefile" "$group" "$is_test"
	undo_changes "$label" "$(reported_file "$statefile")" $report_only
	# With no changes, nothing was undone or removed: the state is as
	# found.
	if ((NCHANGES > 0)) && ! $report_only; then
		state_held "$statefile" >"$TMPD/after" || exit 1
		cp "$TMPD/after" "$statefile" || exit 1
	else
		cp "$TMPD/now" "$statefile" || exit 1
	fi
}

#
# The pre-flight check.
#

#
# Is a DISKS entry a whole disk (or a file, loop or multipath device), not
# a partition or a device on top of one?
#
function is_whole_disk
{
	typeset dev=$1 path kind name

	[[ $dev == /* && -f $dev ]] && return 0
	case $UNAME in
	Linux)
		path=$dev
		[[ $path == /* ]] || path=/dev/$path
		path=$(realpath "$path")
		kind=$(print -r -- $(out lsblk -dno TYPE "$path"))
		[[ -z $kind || $kind == @(disk|loop|mpath) ]]
		;;
	FreeBSD)
		name=${dev#/dev/}
		geom_disks
		geom_partitions
		if [[ $NL$GEOM_DISKS$NL == *"$NL$name "* ||
		    $NL$GEOM_DISKS$NL == *"$NL$name$NL"* ]]; then
			[[ $NL$GEOM_PARTS$NL != *"$NL$name$NL"* ]]
			return
		fi
		name=${name##*/}
		[[ $(print -r -- "$name" | sed -E 's/[ps][0-9]+[a-h]?$//') == \
		    "$name" ]]
		;;
	*)
		[[ $(disk_of "$dev") == "${dev##*/}" ]]
		;;
	esac
}

function uses_test_disk
{
	typeset vdev

	pool_vdevs "$1" | while getline vdev; do
		is_test_disk "$vdev" && return 0
	done
	return 1
}

# The device paths of a disk and its partitions or slices, one per line.
function disk_paths
{
	typeset disk=$1 s path
	typeset -a paths

	case $UNAME in
	Linux)
		print -r -- $(out lsblk -lnpo NAME "/dev/$disk") | tr ' ' '\n' |
		    grep .
		;;
	SunOS)
		print -r -- "/dev/rdsk/${disk}p0"
		for s in 0 1 2 3 4 5 6 8; do
			[[ -e /dev/rdsk/${disk}s$s ]] &&
			    print -r -- "/dev/rdsk/${disk}s$s"
		done
		;;
	FreeBSD)
		set +o noglob
		paths=(/dev/"$disk"*)
		set -o noglob
		for path in "${paths[@]}"; do
			[[ -e $path || -L $path ]] || continue
			[[ $(disk_of "$path") == "$disk" ]] &&
			    print -r -- "$path"
		done
		;;
	esac
}

typeset -i problems=0 cleaned=0
dryrun=false

# Something is wrong that we leave alone: the run must not start.
function problem
{
	msg "PROBLEM: $*"
	((problems += 1))
}

#
# Run a cleanup command, or only say what it would be with -n.  Return
# whether it is done.  If it fails and is not the last try (-t), it is not
# a problem yet.
#
function fix
{
	typeset last=true what shown

	if [[ $1 == -t ]]; then
		last=false
		shift
	fi
	what=$1
	shift
	shown="$*"
	if $dryrun; then
		problem "$what (would run: $shown)"
		return 0
	fi
	case $1 in
	destroy_pool|del_account|set_tunable|set_arc_limits|unmount)
		"$@"
		;;
	*)
		must "$@"
		;;
	esac
	if (($? != 0)); then
		$last && problem "$what (failed: $shown)"
		return 1
	fi
	msg "cleaned: $what ($shown)"
	((cleaned += 1))
	return 0
}

function check_env
{
	typeset runner disks dups dev mnt fstype avail running line
	typeset -a df

	runner='^[^ ]*python[0-9.]* [^ ]*(test-runner\.py|/bin/run)( |$)'
	if ok pgrep -f "$runner"; then
		running=$(out pgrep -fl "$runner" | head -1)
		problem "another test runner is running: $running"
	fi
	disks=$(for dev in $DISKS; do disks_of "$dev"; done)
	dups=$(print -r -- "$disks" | grep . | sort | uniq -d)
	if [[ -n $dups ]]; then
		problem "DISKS lists $(print -r -- $dups) more than once"
	fi
	# The suite takes the whole disk of each entry as its own.
	for dev in $DISKS; do
		if ! is_whole_disk "$dev"; then
			problem "DISKS includes $dev, which is not a whole" \
			    "disk; the suite would take all of" \
			    "$(print -r -- $(disks_of "$dev"))"
		fi
	done
	if in_list "$SUDO_USER" "$TEST_USERS"; then
		problem "the tests create and delete user $SUDO_USER; run the" \
		    "suite as another user"
	fi
	words df "$(out df -k "$BASEDIR" | tail -1)"
	((${#df[@]} > 2)) && avail=${df[${#df[@]} - 3]}
	if [[ $avail == +([0-9]) ]] && ((avail < 2 * 1024 * 1024)); then
		problem "only $((avail / 1024)) MB free in $BASEDIR"
	fi

	#
	# A disk in $DISKS that holds a file system mounted outside the test
	# directory, swap or dump is not the suite's: DISKS is wrong, e.g.
	# because device names changed at boot.
	#
	mounts | while getline line; do
		tab3 "$line" dev mnt fstype
		mount_field dev "$dev"
		mount_field mnt "$mnt"
		[[ $dev == /dev/* && $fstype != zfs ]] || continue
		under_basedir "$mnt" && continue
		is_test_disk "$dev" || continue
		problem "DISKS includes $(print -r -- $(test_disks_of \
		    "$dev")), which has $mnt mounted; check DISKS"
	done
	{ swap_devices; dump_devices; } | while getline dev; do
		is_zvol "$dev" && continue
		is_test_disk "$dev" || continue
		problem "DISKS includes $(print -r -- $(test_disks_of \
		    "$dev")), which holds swap or dump; check DISKS"
	done
}

# Imported pools that are not the suite's but are in its way.
function check_foreign_pools
{
	typeset pool guids disk path

	for pool in $(imported_pools); do
		if is_kept "$pool"; then
			if uses_test_disk "$pool"; then
				if [[ -n $KEEP ]]; then
					problem "kept pool $pool uses DISKS"
				else
					problem "pool $pool uses DISKS, but" \
					    "is not a test pool; check DISKS"
				fi
			fi
		elif is_test_pool "$pool"; then
			:
		elif [[ $pool == testpool* ]] || uses_test_disk "$pool"; then
			problem "pool $pool uses devices outside DISKS and" \
			    "the test directory:" $(pool_vdevs "$pool")
		elif [[ $UNAME == SunOS ]]; then
			# default_cleanup destroys every pool not in KEEP.
			problem "pool $pool is not in KEEP; the suite would" \
			    "destroy it"
		fi
	done
	#
	# clean_disks clears the labels on DISKS, also an exported pool's.
	# An exported pool may have the name of one that is imported: tell
	# them apart by GUID.
	#
	guids=" $(print -r -- $(out zpool get -H -o value guid)) "
	for disk in $(test_disks); do
		for path in $(disk_paths "$disk"); do
			label "$path"
			if is_kept "$LABEL_NAME" &&
			    [[ -z $LABEL_GUID || $guids != *" $LABEL_GUID "* ]]
			then
				problem "$path has a label of kept pool" \
				    "$LABEL_NAME; check DISKS and KEEP"
			fi
		done
	done
	# clean_files removes the run's vdev files.
	for path in $(run_files); do
		LABEL_NAME= LABEL_GUID=
		[[ -f $path ]] && label "$path"
		if is_kept "$LABEL_NAME" &&
		    [[ -z $LABEL_GUID || $guids != *" $LABEL_GUID "* ]]; then
			problem "$path has a label of kept pool $LABEL_NAME;" \
			    "check FILES and KEEP"
		fi
	done
}

function clean_zinject
{
	typeset id pool rest

	zinject_handlers | while read -r id pool rest; do
		if is_kept "$pool"; then
			msg "note: zinject handler $id on kept pool $pool"
		else
			fix "zinject handler $id on $pool" zinject -c "$id"
		fi
	done
}

function clean_mounts
{
	typeset line mnt fstype dev d
	typeset -i depth max=0 i n=0
	typeset -a lines depths

	other_mounts | while getline line; do
		tab3 "$line" mnt fstype dev
		mount_field d "$mnt"
		d=${d//[!\/]/}
		lines[n]=$line
		depths[n++]=${#d}
		((${#d} > max)) && max=${#d}
	done
	# The deepest first: a file system mounted in another keeps it busy.
	for ((depth = max; depth >= 0; depth--)); do
		for ((i = 0; i < n; i++)); do
			((depths[i] == depth)) || continue
			tab3 "${lines[i]}" mnt fstype dev
			mount_field mnt "$mnt"
			mount_field fstype "$fstype"
			mount_field dev "$dev"
			if is_test_mount "$mnt" "$fstype" "$dev"; then
				fix "$fstype mount of $dev on $mnt" unmount \
				    "$mnt"
			elif under_basedir "$mnt" || is_test_vdev "$dev"; then
				msg "note: $fstype mount of $dev on $mnt is" \
				    "not the suite's; left alone"
			fi
		done
	done
}

# Swap and dump devices on test pools' zvols keep the pools busy.
function clean_swap
{
	typeset dev path kept
	typeset -a swapoff paths

	swapoff=(swapoff)
	[[ $UNAME == SunOS ]] && swapoff=(swap -d)
	swap_devices | while getline dev; do
		is_test_swap "$dev" && fix "swap on $dev" "${swapoff[@]}" "$dev"
	done
	dump_devices | while getline dev; do
		is_test_vdev "$dev" || continue
		# Move it to the dump zvol of a pool that stays.
		kept=
		set +o noglob
		paths=(/dev/zvol/dsk/*/dump)
		set -o noglob
		for path in "${paths[@]}"; do
			[[ -e $path || -L $path ]] || continue
			if is_kept "$(zvol_pool "$path")"; then
				kept=$path
				break
			fi
		done
		if [[ -n $kept ]]; then
			fix "dump device on $dev" dumpadm -d "$kept"
		else
			problem "dump device is $dev; move it with dumpadm -d"
		fi
	done
}

#
# Destroy the pools the suite created and left behind; more than one pass
# for pools on other test pools' zvols.
#
function clean_pools
{
	typeset pool health destroyed=" "
	typeset -i pass
	typeset -a try

	for pass in 1 2 3; do
		# Failing is a problem only on the last pass.
		set -A try -- -t
		((pass == 3)) && set -A try
		for pool in $(imported_pools); do
			is_kept "$pool" && continue
			[[ $destroyed == *" $pool "* ]] && continue
			is_test_pool "$pool" || continue
			health=$(pool_health "$pool")
			pool_suspended "$pool" && health=SUSPENDED
			if [[ $health == @(ONLINE|DEGRADED) ]]; then
				fix "${try[@]}" "destroy leftover pool $pool" \
				    destroy_pool "$pool" && destroyed+="$pool "
			elif ((pass == 3)); then
				problem "leftover pool $pool is $health; clear" \
				    "it or reboot"
			fi
		done
	done
}

#
# Is a loop, lofi or md device on one of the suite's files ($2), and not
# one of the devices in use (the keys of the array named by $3)?
#
function device_is_ours
{
	typeset _do_dev=$1 _do_backing=$2
	typeset -n _do_used=$3

	if ! is_suite_file "$_do_backing" "$DEVICE_FILES"; then
		if under_basedir "$_do_backing"; then
			msg "note: $_do_dev on $_do_backing is not the suite's;" \
			    "left alone"
		fi
		return 1
	fi
	if [[ -n ${_do_used[${_do_dev##*/}]} ||
	    -n ${_do_used[$(disk_of "$_do_dev")]} ]]; then
		msg "note: $_do_dev on $_do_backing is in DISKS, a pool or" \
		    "swap; left alone"
		return 1
	fi
	return 0
}

#
# Loop, lofi and md devices on the suite's files in the test directory,
# and scsi_debug.  Not those in DISKS, in swap, or under a pool that is
# left: a kept pool, or one that could not be destroyed.
#
function clean_devices
{
	typeset pool vdev dev backing dm line held path
	typeset -A used

	for dev in $(test_disks); do
		used[$dev]=1
	done
	for pool in $(imported_pools); do
		pool_vdevs "$pool" | while getline vdev; do
			for dev in $(devices_under "$vdev"); do
				used[$dev]=1
			done
		done
	done
	swap_devices | while getline dev; do
		[[ $dev == /dev/* ]] || continue
		for path in $(devices_under "$dev"); do
			used[$path]=1
		done
	done

	case $UNAME in
	Linux)
		loop_devices | while getline line; do
			dev=${line%% *}
			backing=
			[[ $line == *" "* ]] && backing=${line#* }
			device_is_ours "$dev" "$backing" used || continue
			for dm in $(out dmsetup ls | awk '{ print $1 }'); do
				out dmsetup deps -o devname "$dm" |
				    grep -qF "(${dev##*/})" || continue
				fix "dm device $dm on $dev" dmsetup remove "$dm"
			done
			fix "loop device $dev on $backing" losetup -d "$dev"
		done
		if [[ -d /sys/module/scsi_debug ]]; then
			held=
			for dev in $(scsi_debug_disks | sort); do
				[[ -n ${used[$dev]} ]] && held+=" $dev"
			done
			if [[ -n $held ]]; then
				msg "note: scsi_debug has ${held# }, in" \
				    "DISKS, a pool or swap; left loaded"
			else
				fix 'scsi_debug module loaded' \
				    modprobe -r scsi_debug
			fi
		fi
		find_paths /dev/zvol f | while getline path; do
			fix "regular file $path in /dev/zvol" rm -f "$path"
		done
		;;
	SunOS)
		lofi_devices | while getline line; do
			dev=${line%% *}
			backing=${line#* }
			device_is_ours "$dev" "$backing" used &&
			    fix "lofi device $dev on $backing" lofiadm -d "$dev"
		done
		;;
	FreeBSD)
		md_devices | while getline line; do
			dev=${line%% *}
			backing=${line#* }
			device_is_ours "$dev" "$backing" used &&
			    fix "md device $dev on $backing" mdconfig -d -u \
			    "$dev"
		done
		;;
	esac
}

#
# Labels of exported or destroyed pools make "zpool import" find more than
# the test expects.
#
function clean_disks
{
	typeset disk path

	for disk in $(test_disks); do
		for path in $(disk_paths "$disk"); do
			ok zdb -l "$path" &&
			    fix "ZFS label on $path" zpool labelclear -f "$path"
		done
	done
}

#
# Pools in the cache file that are not imported come back at the next
# boot.
#
function check_cachefile
{
	typeset cache=/etc/zfs/zpool.cache line pool imported

	[[ -f $cache ]] || return
	imported=" $(print -r -- $(imported_pools)) "
	out zdb -C -U "$cache" | while getline line; do
		[[ $line == [!\ $TAB]*: ]] || continue
		pool=${line%:}
		pool=${pool##+([[:space:]])}
		pool=${pool%%+([[:space:]])}
		[[ $imported == *" $pool "* ]] && continue
		msg "note: pool $pool is in $cache but not imported; the" \
		    "next boot will try to import it"
	done
}

function clean_tunables
{
	typeset column path name tunable old new line saved arc_done
	typeset -A names
	typeset -a paths w

	# Find the tunables again: the kernel may have changed since the
	# last run.
	if ! $dryrun && hygiene_dir_trusted &&
	    [[ -e $TUNABLE_LIST || -L $TUNABLE_LIST ]]; then
		rm -f "$TUNABLE_LIST"
	fi

	#
	# Tunables that save_tunable() saved and an aborted test did not
	# restore.  Only Linux and FreeBSD have save_tunable(): illumos tests
	# keep the old value in a variable, and an aborted test's change
	# shows up in the leak check instead.
	#
	[[ $UNAME == SunOS ]] && return
	column=2
	[[ $UNAME == FreeBSD ]] && column=1
	while getline line; do
		words w "$line"
		names[${w[0]}]=${w[column]}
	done <<<"$(read_file "$STF_SUITE/include/tunables.cfg")"
	# save_arc_limits() saves the ARC's limits too, which
	# restore_arc_limits() sets back before the tunables.
	arc_done=true
	clean_arc_limits "$BASEDIR/tunable-arc_c_min" \
	    "$BASEDIR/tunable-arc_c_max" || arc_done=false
	set +o noglob
	paths=("$BASEDIR"/tunable-*)
	set -o noglob
	for path in "${paths[@]}"; do
		[[ ${path##*/} == tunable-arc_c_@(min|max) ]] && continue
		saved_file_ours "$path" || continue
		saved=${path##*/tunable-}
		if [[ $saved == ARC_@(MAX|MIN) ]] && ! $arc_done; then
			continue	# restore_arc_limits() needs it.
		fi
		name=${names[$saved]}
		if [[ -z $name || $name == UNSUPPORTED ]]; then
			problem "$path saves a tunable that this script" \
			    "cannot restore; restore it and remove the file"
			continue
		fi
		if [[ $UNAME == Linux ]]; then
			tunable="zfs/$name"
			new=$(read_file "$(parameters zfs)/$name"; print .)
		else
			tunable="vfs.zfs.$name"
			new=$(out sysctl -n "$tunable"; print .)
		fi
		new=${new%.}
		old=$(read_file "$path"; print .)
		old=${old%.}
		while [[ $old == *$NL ]]; do old=${old%$NL}; done
		while [[ $new == *$NL ]]; do new=${new%$NL}; done
		if [[ $new != "$old" ]] && ! fix \
		    "tunable $tunable is $new, saved $old" \
		    set_tunable "$tunable" "$old"; then
			continue	# Keep what it should be.
		fi
		fix "saved tunable file $path" rm -f "$path"
	done
}

#
# Is a file that a test saved one that only root can have written?  Anyone
# can make a file in /var/tmp: trust only ours.
#
function saved_file_ours
{
	[[ -e $1 || -L $1 ]] || return 1
	if [[ -z $(find "$1" -prune -type f -user "$(id -u)" -links 1 \
	    ! -perm -020 ! -perm -002 -print 2>/dev/null) ]]; then
		problem "$1 is not a regular file that only root can write;" \
		    "check it and remove it"
		return 1
	fi
}

#
# Set back the ARC limits that save_arc_limits() saved in $1 (c_min) and
# $2 (c_max), as restore_arc_limits() does, and remove the files.  Return
# whether that is done.
#
function clean_arc_limits
{
	typeset path ours=true now_min now_max what
	typeset -a found saved

	for path in "$@"; do
		[[ -e $path || -L $path ]] || continue
		found+=("$path")
		saved_file_ours "$path" || ours=false
	done
	$ours || return 1
	for path in "${found[@]}"; do
		saved+=("$(print -r -- $(read_file "$path"))")
	done
	if ((${#found[@]} == 2)) && [[ -n ${saved[0]} && -n ${saved[1]} ]]
	then
		if [[ ${saved[0]} != +([0-9]) || ${saved[1]} != +([0-9]) ]]
		then
			problem "${found[0]} and ${found[1]} do not save ARC" \
			    "sizes; check them and remove them"
			return 1
		fi
		now_min=$(arc_limit c_min)
		now_max=$(arc_limit c_max)
		what="ARC limits are $now_min and $now_max, saved"
		what+=" ${saved[0]} and ${saved[1]}"
		if [[ "$now_min $now_max" != "${saved[0]} ${saved[1]}" ]] &&
		    ! fix "$what" set_arc_limits "${saved[0]}" "${saved[1]}"
		then
			return 1	# Keep what they should be.
		fi
	fi
	for path in "${found[@]}"; do
		fix "saved ARC limit file $path" rm -f "$path"
	done
	return 0
}

function clean_users
{
	typeset user home group existing line

	awk -F: '{ print $1 ":" $6 }' /etc/passwd 2>/dev/null |
	    while getline line; do
		user=${line%%:*}
		home=${line#*:}
		[[ $user != "$SUDO_USER" ]] || continue
		is_test_home "$user" "$home" || continue
		fix "test user $user" del_account user "$user"
		[[ -d $home ]] && fix "home of test user $user" rm -rf "$home"
	done
	existing=" $(awk -F: '{ print $1 }' /etc/group 2>/dev/null |
	    tr '\n' ' ') "
	for group in $TEST_GROUPS; do
		[[ $existing == *" $group "* ]] &&
		    fix "test group $group" del_account group "$group"
	done
}

function clean_files
{
	typeset path busy f pool d
	typeset -a paths found kept vdevs others files stale
	typeset -A used real_used current

	# A test zed (zed_start()) that an aborted run left running.
	if ok pgrep -f "$(test_zed_pattern)"; then
		fix 'test zed' pkill -f "$(test_zed_pattern)"
	fi
	# A pool or a loop, lofi or md device may still use files in them.
	files_in_use used
	listdir "$BASEDIR" paths
	for path in "${paths[@]}"; do
		fullmatch "${path##*/}" "$LEFTOVER_FILES" && [[ -e $path ]] ||
		    continue
		busy=$(in_use_under "$path" used)
		if mounted_under "$path"; then
			problem "leftover $path has a file system mounted in it"
			continue
		fi
		files_under "$path" files
		((${#files[@]} > 0)) || files=("$path")
		vdev_sized_files files found
		set -A kept
		for f in "${found[@]}"; do
			label "$f"
			pool=$LABEL_NAME
			is_kept "$pool" && kept+=("$f$TAB$pool")
		done
		if [[ -n $busy ]]; then
			problem "leftover $path has $busy in it, which a pool" \
			    "or device uses"
		elif ((${#kept[@]} > 0)); then
			problem "leftover $path has ${kept[0]%%$TAB*} in it," \
			    "which has a label of kept pool ${kept[0]#*$TAB}"
		else
			fix "leftover $path" rm -rf "$path"
		fi
	done
	#
	# zfs-tests.sh refuses to start if its vdev files exist; remove them
	# unless a pool or a loop device still uses them, or they are not the
	# user's.
	#
	for f in "${!used[@]}"; do
		[[ $f == /* ]] && real_used[$(realpath "$f")]=1
	done
	for path in $(run_files); do
		[[ -f $path && ! -L $path ]] || continue
		[[ -n ${real_used[$(realpath "$path")]} ]] && continue
		if [[ -z $(find "$path" -prune -user "$SUDO_UID" -print \
		    2>/dev/null) ]]; then
			problem "$path in FILES is not yours; check FILES"
		else
			fix "leftover vdev file $path" rm -f "$path"
		fi
	done
	#
	# A run that crashed leaves its tests' vdev files, and the next run's
	# tests that use the same files find them "part of exported pool".
	# So may another run's vdev files.  Clear only a test pool's label:
	# other files may be anyone's.
	#
	set -A vdevs
	set -A others
	listdir "$BASEDIR" paths
	for path in "${paths[@]}"; do
		if fullmatch "${path##*/}" "$VDEV_FILES"; then
			vdevs+=("$path")
		elif ! fullmatch "${path##*/}" "$NOT_TEST_FILES"; then
			others+=("$path")
		fi
	done
	vdev_sized_files others found
	files=("${found[@]}")
	vdev_sized_files vdevs found
	files+=("${found[@]}")
	stale_test_labels files used stale
	for f in "${stale[@]}"; do
		fix "ZFS label of pool ${f##*$TAB} on ${f%$TAB*}" \
		    zpool labelclear -f "${f%$TAB*}"
	done
	# The run removes its PATH directory when it exits, but not when it
	# is killed or the system crashes.
	for d in "${RUN_PATH[@]}"; do
		current[$(realpath "$d")]=1
	done
	set +o noglob
	paths=("$BASEDIR"/constrained_path.*)
	set -o noglob
	for path in "${paths[@]}"; do
		[[ -d $path ]] || continue
		[[ -n ${current[$(realpath "$path")]} ]] && continue
		fix "leftover $path" rm -rf "$path"
	done
}

function preflight
{
	# Clean up nothing if DISKS looks wrong, a pool that is not ours is
	# in the way, or another run is going on.
	check_env
	check_foreign_pools
	if ((problems > 0)); then
		msg "$problems problem(s); fix them before running the ZFS" \
		    "test suite"
		return 1
	fi
	clean_zinject
	clean_mounts
	clean_swap
	clean_pools
	clean_devices
	clean_disks
	check_cachefile
	clean_tunables
	clean_users
	clean_files

	if ((problems > 0)); then
		msg "$problems problem(s) left; fix them before running the" \
		    "ZFS test suite"
		return 1
	fi
	((cleaned > 0)) &&
	    msg "cleaned up $cleaned item(s) left by an earlier run"
	return 0
}

#
# The path that a path leads to, with every symbolic link in it followed,
# as Python's os.path.realpath() finds it: a part that is not there, or a
# link that loops, is left as it is.
#
function realpath
{
	typeset filename=$1 path name newpath target IFS=/
	typeset -a rest parts
	typeset -A seen
	typeset -i n=0 i
	typeset mark=$'\001\002'

	if [[ $filename == /* ]]; then
		path=/
	else
		path=$(pwd -P)
	fi
	# A stack of the parts still to do: the last is next.
	set -A parts -- $filename
	[[ $filename == */ ]] && parts+=('')
	for ((i = ${#parts[@]} - 1; i >= 0; i--)); do
		rest[n++]=${parts[i]}
	done
	while ((n > 0)); do
		name=${rest[--n]}
		if [[ $name == "$mark" ]]; then
			seen[${rest[--n]}]=$path
			continue
		fi
		[[ -z $name || $name == . ]] && continue
		if [[ $name == .. ]]; then
			path=${path%/*}
			[[ -n $path ]] || path=/
			continue
		fi
		if [[ $path == / ]]; then
			newpath=/$name
		else
			newpath=$path/$name
		fi
		if [[ ! -L $newpath ]]; then
			path=$newpath
			continue
		fi
		if [[ -n ${seen[$newpath]+set} ]]; then
			if [[ -n ${seen[$newpath]} ]]; then
				path=${seen[$newpath]}
			else
				path=$newpath	# A loop.
			fi
			continue
		fi
		if ! target=$(readlink -- "$newpath" 2>/dev/null); then
			path=$newpath
			continue
		fi
		[[ $target == /* ]] && path=/
		seen[$newpath]=
		rest[n++]=$newpath
		rest[n++]=$mark
		set -A parts -- $target
		[[ $target == */ ]] && parts+=('')
		for ((i = ${#parts[@]} - 1; i >= 0; i--)); do
			rest[n++]=${parts[i]}
		done
	done
	print -r -- "$path"
}

#
# The command line.
#

function usage
{
	print -u2 -r -- "usage: zfs_hygiene preflight [-n] | record <statefile> |"
	print -u2 -r -- "    check [-n] <statefile> <label> [<pgid>" \
	    "<groupstatefile>] | state"
	[[ -n $1 ]] && print -u2 -r -- "zfs_hygiene: error: $1"
	exit 2
}

function help
{
	sed -n '/^# Keep state/,/^# FILEDIR) from/s/^#[	 ]\{0,1\}//p' "$0"
	exit 0
}

command=$1
(($# > 0)) || usage 'a command is required'
[[ $command == @(-h|--help) ]] && help
shift
report_only=false
typeset -a args
while (($# > 0)); do
	case $1 in
	-h|--help)
		help
		;;
	-n)
		[[ $command == @(preflight|check) ]] || usage "unknown option $1"
		report_only=true
		;;
	--)
		shift
		args+=("$@")
		break
		;;
	-?*)
		usage "unknown option $1"
		;;
	*)
		args+=("$1")
		;;
	esac
	shift
done
case $command in
preflight|state)
	((${#args[@]} == 0)) || usage "unexpected argument ${args[0]}"
	;;
record)
	((${#args[@]} == 1)) || usage 'record needs a statefile'
	;;
check)
	((${#args[@]} >= 2 && ${#args[@]} <= 4)) ||
	    usage 'check needs a statefile and a label'
	;;
*)
	usage "unknown command $command"
	;;
esac

if [[ $UNAME != @(FreeBSD|Linux|SunOS) ]]; then
	print -u2 -r -- "zfs_hygiene: $UNAME is not supported"
	exit 2
fi
export LC_ALL=C
export PATH="${STF_PATH:+$STF_PATH:}/usr/sbin:/usr/bin:/sbin:/bin"
if [[ $(id -u) != 0 ]]; then
	print -u2 -r -- "zfs_hygiene: must run as root"
	exit 2
fi

if [[ $command == preflight ]]; then
	# See every pool, also the ones the run will exclude.
	unset __ZFS_POOL_EXCLUDE __ZFS_POOL_RESTRICT
fi
# Fill the caches here: functions that run in $(...) cannot.
[[ $UNAME == FreeBSD ]] && { geom_disks; geom_partitions; }
test_disks >/dev/null
default_keep

# A private directory for temporary files: in /tmp, not TMPDIR, which is
# often the test directory, where a killed run would leave it.  (A trap
# set in a function would run when the function returns.)
TMPD=$(mktemp -d /tmp/zfs_hygiene.XXXXXX) || exit 1
trap 'rm -rf "$TMPD"' EXIT
status=0
case $command in
preflight)
	dryrun=$report_only
	preflight
	status=$?
	;;
record)
	record "${args[0]}"
	;;
check)
	check "${args[0]}" "${args[1]}" "${args[2]}" "${args[3]}" $report_only
	;;
state)
	state
	;;
esac
exit $status
