#!/usr/bin/env bash
# SPDX-License-Identifier: CDDL-1.0
# shellcheck disable=SC2154
# shellcheck disable=SC2292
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
# Copyright 2020 OmniOS Community Edition (OmniOSce) Association.
#

SCRIPT_COMMON=${SCRIPT_COMMON:-${0%/*}/common.sh}
. "${SCRIPT_COMMON}" || exit

PROG=zfs-tests.sh
VERBOSE="no"
QUIET=""
DEBUG=""
CLEANUP="yes"
CLEANUPALL="no"
KMSG=""
TIMEOUT_DEBUG=""
WEBSERVER=""
LOOPBACK="yes"
STACK_TRACER="no"
FILESIZE="4G"
DEFAULT_RUNFILES="common.run,$(uname | tr '[:upper:]' '[:lower:]').run"
RUNFILES=${RUNFILES:-$DEFAULT_RUNFILES}
FILEDIR=${FILEDIR:-/var/tmp}
DISKS=${DISKS:-""}
SINGLETEST=""
SINGLETESTUSER="root"
TAGS=""
ITERATIONS=1
ZFS_DBGMSG="$STF_SUITE/callbacks/zfs_dbgmsg.ksh"
ZFS_DMESG="$STF_SUITE/callbacks/zfs_dmesg.ksh"
UNAME=$(uname)
RERUN=""
KMEMLEAK=""

# Override some defaults if on FreeBSD
if [ "$UNAME" = "FreeBSD" ] ; then
	TESTFAIL_CALLBACKS=${TESTFAIL_CALLBACKS:-"$ZFS_DMESG"}
	LOSETUP=/sbin/mdconfig
	DMSETUP=/sbin/gpart
else
	ZFS_MMP="$STF_SUITE/callbacks/zfs_mmp.ksh"
	TESTFAIL_CALLBACKS=${TESTFAIL_CALLBACKS:-"$ZFS_DBGMSG:$ZFS_DMESG:$ZFS_MMP"}
	LOSETUP=${LOSETUP:-/sbin/losetup}
	DMSETUP=${DMSETUP:-/sbin/dmsetup}
fi

#
# Log an informational message when additional verbosity is enabled.
#
msg() {
	if [ "$VERBOSE" = "yes" ]; then
		echo "$@"
	fi
}

#
# Log a failure message, cleanup, and return an error.
#
fail() {
	echo "$PROG: $1" >&2
	cleanup
	exit 1
}

cleanup_freebsd_loopback() {
	for TEST_LOOPBACK in ${LOOPBACKS}; do
		if [ -c "/dev/${TEST_LOOPBACK}" ]; then
			sudo "${LOSETUP}" -d -u "${TEST_LOOPBACK}" ||
			    echo "Failed to destroy: ${TEST_LOOPBACK}"
		fi
	done
}

cleanup_linux_loopback() {
	for TEST_LOOPBACK in ${LOOPBACKS}; do
		LOOP_DEV="${TEST_LOOPBACK##*/}"
		DM_DEV=$(sudo "${DMSETUP}" ls 2>/dev/null | \
		    awk -v l="${LOOP_DEV}" '$0 ~ l {print $1}')

		if [ -n "$DM_DEV" ]; then
			sudo "${DMSETUP}" remove "${DM_DEV}" ||
			    echo "Failed to remove: ${DM_DEV}"
		fi

		if [ -n "${TEST_LOOPBACK}" ]; then
			sudo "${LOSETUP}" -d "${TEST_LOOPBACK}" ||
			    echo "Failed to remove: ${TEST_LOOPBACK}"
		fi
	done
}

#
# Attempt to remove loopback devices and files which where created earlier
# by this script to run the test framework.  The '-k' option may be passed
# to the script to suppress cleanup for debugging purposes.
#
cleanup() {
	if [ "$CLEANUP" = "no" ]; then
		return 0
	fi


	if [ "$LOOPBACK" = "yes" ]; then
		if [ "$UNAME" = "FreeBSD" ] ; then
			cleanup_freebsd_loopback
		else
			cleanup_linux_loopback
		fi
	fi

	# Only the files this run made: the pre-flight check leaves one that
	# a pool or another user's run may use.
	# shellcheck disable=SC2086
	rm -f ${MADE_FILES} >/dev/null 2>&1

	if [ "$STF_PATH_REMOVE" = "yes" ] && [ -d "$STF_PATH" ]; then
		rm -Rf "$STF_PATH"
	fi
}
trap cleanup EXIT

#
# Attempt to remove all testpools (testpool.XXX), unopened dm devices,
# loopback devices, and files.  This is a useful way to cleanup a previous
# test run failure which has left the system in an unknown state.  This can
# be dangerous and should only be used in a dedicated test environment.
#
cleanup_all() {
	TEST_POOLS=$(ASAN_OPTIONS=detect_leaks=false "$ZPOOL" list -Ho name | grep testpool)
	if [ "$UNAME" = "FreeBSD" ] ; then
		TEST_LOOPBACKS=$(sudo "${LOSETUP}" -l)
	else
		TEST_LOOPBACKS=$("${LOSETUP}" -a | awk -F: '/file-vdev/ {print $1}')
	fi
	TEST_FILES=$(ls "${FILEDIR}"/file-vdev* 2>/dev/null)

	msg
	msg "--- Cleanup ---"
	# shellcheck disable=2116,2086
	msg "Removing pool(s):     $(echo ${TEST_POOLS})"
	for TEST_POOL in $TEST_POOLS; do
		sudo env ASAN_OPTIONS=detect_leaks=false "$ZPOOL" destroy "${TEST_POOL}"
	done

	if [ "$UNAME" != "FreeBSD" ] ; then
		msg "Removing all dm(s):   $(sudo "${DMSETUP}" ls |
		    grep loop | tr '\n' ' ')"
		sudo "${DMSETUP}" remove_all
	fi

	# shellcheck disable=2116,2086
	msg "Removing loopback(s): $(echo ${TEST_LOOPBACKS})"
	for TEST_LOOPBACK in $TEST_LOOPBACKS; do
		if [ "$UNAME" = "FreeBSD" ] ; then
			sudo "${LOSETUP}" -d -u "${TEST_LOOPBACK}"
		else
			sudo "${LOSETUP}" -d "${TEST_LOOPBACK}"
		fi
	done

	# shellcheck disable=2116,2086
	msg "Removing files(s):    $(echo ${TEST_FILES})"
	# shellcheck disable=2086
	sudo rm -f ${TEST_FILES}
}

#
# Takes a name as the only arguments and looks for the following variations
# on that name.  If one is found it is returned.
#
# $RUNFILE_DIR/<name>
# $RUNFILE_DIR/<name>.run
# <name>
# <name>.run
#
find_runfile() {
	NAME=$1

	if [ -f "$RUNFILE_DIR/$NAME" ]; then
		echo "$RUNFILE_DIR/$NAME"
	elif [ -f "$RUNFILE_DIR/$NAME.run" ]; then
		echo "$RUNFILE_DIR/$NAME.run"
	elif [ -f "$NAME" ]; then
		echo "$NAME"
	elif [ -f "$NAME.run" ]; then
		echo "$NAME.run"
	else
		return 1
	fi
}

# testdb[] is generated by scripts/make-testdb.sh
#
# It contains a database of test group run times in seconds.  Is used by
# split_tags() to divide up tests evenly (by total completion time) when
# called by the CI.  It will periodically need to be updated as new
# tests are added, but everything will still work even if a test is not in
# the database.
declare -A testdb=(["mmp"]=1226 ["fault"]=908 ["events"]=774 ["raidz"]=712
["l2arc"]=471 ["slog"]=450 ["zpool_scrub"]=436 ["zpool_import"]=429
["bclone"]=413 ["redundancy"]=355 ["replacement"]=320 ["rsend"]=305
["trim"]=290 ["compression"]=270 ["direct"]=259 ["zpool_wait"]=254
["zpool_create"]=251 ["pool_checkpoint"]=246 ["procfs"]=211 ["removal"]=210
["mmap"]=184 ["btree"]=180 ["zvol_misc"]=173 ["zpool_upgrade"]=155
["zpool_expand"]=149 ["zpool_export"]=149 ["zpool_reopen"]=128
["zpool_initialize"]=126 ["anyraid"]=120 ["mv_files"]=118 ["zpool_add"]=113
["cache"]=109 ["zfs_get"]=109 ["alloc_class"]=84 ["no_space"]=83
["block_cloning"]=82 ["zfs_clone"]=75 ["zpool_replace"]=75 ["dedup"]=71
["io"]=70 ["zfs_set"]=68 ["redacted_send"]=67 ["zpool_status"]=66
["delegate"]=62 ["checksum"]=59 ["zfs_rename"]=56 ["deadman"]=55
["zpool_trim"]=55 ["atime"]=52 ["ctime"]=48 ["zfs_rollback"]=47
["zfs_destroy"]=44 ["pyzfs"]=42 ["cp_files"]=41 ["zdb"]=41 ["zvol_stress"]=38
["zfs_list"]=37 ["inheritance"]=36 ["zfs_receive"]=36 ["zfs_unmount"]=36
["quota"]=35 ["snapdir"]=33 ["zpool_events"]=33 ["zpool_iostat"]=33
["zstream"]=32 ["failmode"]=30 ["zfs"]=30 ["zfs_share"]=30 ["nopwrite"]=29
["zpool_prefetch"]=27 ["largest_pool"]=25 ["mount"]=25 ["zpool_resilver"]=25
["misc"]=24 ["gang_blocks"]=23 ["pool_names"]=22 ["zpool_split"]=22
["history"]=21 ["projectquota"]=20 ["write_dirs"]=20 ["zfs_send"]=19
["zhack"]=19 ["zfs_upgrade"]=18 ["zfs_copies"]=17 ["zfs_snapshot"]=17
["fadvise"]=15 ["pam"]=15 ["refreserv"]=15 ["synctask_core"]=15
["async_destroy"]=13 ["upgrade"]=13 ["luks"]=12 ["reservation"]=12
["zfs_diff"]=12 ["zfs_rewrite"]=12 ["link_count"]=11 ["online_offline"]=11
["inuse"]=10 ["large_dnode"]=10 ["rename_dirs"]=10 ["userquota"]=10
["zap_shrink"]=10 ["zpool_condense"]=10 ["zfs_create"]=9 ["zpool_get"]=9
["zfs_mount"]=8 ["fallocate"]=7 ["log_spacemap"]=7 ["syncfs"]=7 ["refquota"]=6
["snapshot"]=6 ["truncate"]=6 ["user_namespace"]=6 ["zpool_clear"]=6
["bootfs"]=5 ["casenorm"]=5 ["limits"]=5 ["snapused"]=5 ["zpool_set"]=5
["zvol_swap"]=5 ["clean_mirror"]=4 ["grow"]=4 ["zfs_inherit"]=4 ["zinject"]=4
["idmap_mount"]=3 ["scrub_mirror"]=3 ["vdev_zaps"]=3 ["zfs_load-key"]=3
["zfs_property"]=3 ["zfs_wait"]=3 ["zpool_offline"]=3 ["crtime"]=2
["zfs_change-key"]=2 ["zpool_online"]=2 ["acl"]=1 ["arc"]=1 ["cachefile"]=1
["device_access"]=1 ["migration"]=1 ["sparse"]=1 ["test_runner"]=1 ["xattr"]=1
["zfs_bookmark"]=1 ["zpool"]=1 ["zpool_attach"]=1 ["zpool_destroy"]=1
["zpool_labelclear"]=1 ["zpool_remove"]=1 ["zpool_sync"]=1 ["append"]=0
["chattr"]=0 ["crypto"]=0 ["devices"]=0 ["dos_attributes"]=0 ["exec"]=0
["getfsuuid"]=0 ["hkdf"]=0 ["json"]=0 ["large_files"]=0 ["lease"]=0
["libtest"]=0 ["libzfs"]=0 ["longname"]=0 ["lua_core"]=0 ["nestedfs"]=0
["poolversion"]=0 ["posix"]=0 ["posix-sa"]=0 ["renameat2"]=0 ["rootpool"]=0
["send_xdr_encoding"]=0 ["simd"]=0 ["stat"]=0 ["suid"]=0 ["tmpfile"]=0
["uncached"]=0 ["unlink"]=0 ["vdev_disk"]=0 ["zfs_ids_to_path"]=0
["zfs_jail"]=0 ["zfs_program"]=0 ["zfs_promote"]=0 ["zfs_reservation"]=0
["zfs_sysfs"]=0 ["zfs_unload-key"]=0 ["zfs_unshare"]=0 ["zoned_uid"]=0
["zpool_detach"]=0 ["zpool_history"]=0 ["zpool_influxdb"]=0 ["zpool_list"]=0
["zpool_reguid"]=0 ["zvol_ENOSPC"]=0 ["zvol_cli"]=0)

# Given a TAGS with a format like "1/3" or "2/3" then divide up the test list
# into portions and print that portion.  So "1/3" for "the first third of the
# test tags".  The portion of tests is determined by estimated total test run
# time, not total test count.  For example, the tests in "1/2" should have
# about the same total run time run as "2/2".
#
# The function finishes by printing comma-separated test groups, like:
#
# "acl,alloc_class,append,async_destroy,atime,block_cloning,bootfs, ..."
#
# USAGE:
# 	split_tags [option]
#
# option:
# 	"runtime": Return runtime ordered list instead of alphabetically sorted.
#
split_tags() {
	# Get numerator and denominator
	NUM=$(echo "$TAGS" | cut -d/ -f1)
	DEN=$(echo "$TAGS" | cut -d/ -f2)

	option=""
	if [ $# == 1 ] ; then
		option="$1"
	fi

	# At the point this is called, RUNFILES will contain a comma separated
	# list of full paths to the runfiles, like:
	#
	# "/home/hutter/qemu/tests/runfiles/common.run,/home/hutter/qemu/tests/runfiles/linux.run"
	#
	# So to get tags for our selected tests we do:
	#
	# 1. Remove unneeded chars: [],\
	# 2. Print out the last field of each tag line.  This will be the tag
	#    for the test (like 'zpool_add').
	# 3. Remove duplicates between the runfiles.  If the same tag is defined
	#    in multiple runfiles, then when you do '-T <tag>' ZTS is smart
	#    enough to know to run the tag in each runfile.  So '-T zpool_add'
	#    will run the zpool_add from common.run and linux.run.
	# 4. Ignore the 'functional' tag since we only want individual tests
	#
	# When this is done, all_groups will contain a list of all the tests.

	# Change the comma to a space for easy processing
	_RUNFILES=${RUNFILES//","/" "}
	# shellcheck disable=SC2002,SC2086
	all_groups="$(cat $_RUNFILES | tr -d "[],\'" | \
		awk '/tags = /{print $NF}' | sort | \
		uniq | grep -v functional)"

	# Figure out the average time a test group takes to run
	total=0
	for value in "${testdb[@]}"; do
		total=$((total + value))
	done
	average=$((total / ${#testdb[@]}))

	# Create a new associative array for the actual tests in this workspace.
	# There may or may not be testdb entries for them, depending on how
	# stale testdb is.
	declare -A this_testdb
	for i in $all_groups ; do
		if ! [[ -v testdb[$i] ]]; then
			# This test is not in testdb, so we don't know how
			# long it will take to run.  Use the average as
			# a best guess.
			this_testdb[$i]=$average
		else
			# There was a testdb entry for it
			this_testdb[$i]=${testdb[$i]}
		fi
	done

	# Sort this_testdb[] in descending order by value
	out="$(for key in "${!this_testdb[@]}"; do
		echo """$key ${this_testdb[$key]}"""
	done | sort -r -n -k 2)"
	this_testdb=()
	while read -r key value ; do
		this_testdb[$key]=$value
	done <<< "$out"

	# this_testdb[] now contains runtimes for all the tests we want to
	# run.  Use these runtimes to divide up the test as evenly as possible.
	declare -a total_time
	for ((i=1; i <=DEN; i++)) ; do
		# Initialize
		total_time[i]=0
		tests[i]=""
	done


	# Sort this_testdb[] in descending order by value.  Then iterate over
	# the key/value pairs.
	out="$(for key in "${!this_testdb[@]}"; do
		echo """$key ${this_testdb[$key]}"""
	done | sort -r -n -k 2)"
	while read -r key val ; do
		# Figure out which bucket to put the test in
		min=999999999
		min_index=1
		for ((i=1; i <=DEN; i++)) ; do
			if [[ ${total_time[$i]} -le $min ]] ; then
				min=${total_time[$i]}
				min_index=$i
			fi
		done

		# Special case: we don't want all the 0-second tests to fall in
		# the same bucket, so decide the bucket by hashing the key
		# length.
		if [[ $val == 0 ]] ; then
			strlen=${#key}
			min_index=$(((strlen % DEN) + 1))
		fi
		#echo "Putting $key into $min_index, ${total_time[$min_index]}"

		# Put the test into the bucket
		tests[min_index]=${tests[$min_index]}" "$key
		total_time[min_index]=$((total_time[min_index] + this_testdb[$key]))

	done <<< "$out"

	# All the buckets have their test lists now.  The lists are sorted
	# from longest to shortest and look like:
	#
	# tests[1] = "mmp bclone replacement rsend fault slog ..."
	#
	# Sort the list alphabetically and make it comma separated.  Remove
	# the trailing comma.
	#
	# The user can pass $option="descending" to get the list in descending
	# order.
	if [ "$option" == "descending" ] ; then
		echo "${tests[$NUM]}" | sed 's/ /\n/g' | \
			xargs printf "%s," | sed -E 's/,$//'
	else
		echo "${tests[$NUM]}" | sed 's/ /\n/g' | \
			sort | xargs printf "%s," | sed -E 's/,$//'
	fi
}

#
# Symlink file if it appears under any of the given paths.
#
create_links() {
	dir_list="$1"
	file_list="$2"

	[ -n "$STF_PATH" ] || fail "STF_PATH wasn't correctly set"

	for i in $file_list; do
		for j in $dir_list; do
			[ ! -e "$STF_PATH/$i" ] || continue

			if [ ! -d "$j/$i" ] && [ -e "$j/$i" ]; then
				ln -sf "$j/$i" "$STF_PATH/$i" || \
				    fail "Couldn't link $i"
				break
			fi
		done

		[ ! -e "$STF_PATH/$i" ] && \
		    STF_MISSING_BIN="$STF_MISSING_BIN $i"
	done
	STF_MISSING_BIN=${STF_MISSING_BIN# }
}

#
# Constrain the path to limit the available binaries to a known set.
# When running in-tree a top level ./bin/ directory is created for
# convenience, otherwise a temporary directory is used.
#
constrain_path() {
	. "$STF_SUITE/include/commands.cfg"

	# On FreeBSD, base system zfs utils are in /sbin and OpenZFS utils
	# install to /usr/local/sbin. To avoid testing the wrong utils we
	# need /usr/local to come before / in the path search order.
	SYSTEM_DIRS="/usr/local/bin /usr/local/sbin"
	SYSTEM_DIRS="$SYSTEM_DIRS /usr/bin /usr/sbin /bin /sbin $LIBEXEC_DIR"

	SYSTEM_FILES="$SYSTEM_FILES_COMMON"
	ZFSTEST_FILES="$ZFSTEST_FILES_COMMON"
	if [ "$UNAME" = "FreeBSD" ] ; then
		SYSTEM_FILES="$SYSTEM_FILES $SYSTEM_FILES_FREEBSD"
		ZFSTEST_FILES="$ZFSTEST_FILES $ZFSTEST_FILES_FREEBSD"
	else
		SYSTEM_FILES="$SYSTEM_FILES $SYSTEM_FILES_LINUX"
		ZFSTEST_FILES="$ZFSTEST_FILES $ZFSTEST_FILES_LINUX"
	fi

	if [ "$INTREE" = "yes" ]; then
		# Constrained path set to $(top_builddir)/tests/zfs-tests/bin
		STF_PATH="$BIN_DIR"
		STF_PATH_REMOVE="no"
		STF_MISSING_BIN=""
		if [ ! -d "$STF_PATH" ]; then
			mkdir "$STF_PATH"
			chmod 755 "$STF_PATH" || fail "Couldn't chmod $STF_PATH"
		fi

		# Special case links for standard zfs utilities
		create_links "$CMD_DIR" "$ZFS_FILES"

		# Special case links for zfs test suite utilities
		create_links "$CMD_DIR/tests/zfs-tests/cmd" "$ZFSTEST_FILES"
	else
		# Constrained path set to $FILEDIR/constrained_path.*
		SYSTEMDIR=${SYSTEMDIR:-$FILEDIR/constrained_path.XXXXXX}
		STF_PATH=$(mktemp -d "$SYSTEMDIR")
		STF_PATH_REMOVE="yes"
		STF_MISSING_BIN=""

		chmod 755 "$STF_PATH" || fail "Couldn't chmod $STF_PATH"

		# Special case links for standard zfs utilities
		create_links "$SYSTEM_DIRS" "$ZFS_FILES"

		# Special case links for zfs test suite utilities
		create_links "$STF_SUITE/bin" "$ZFSTEST_FILES"
	fi

	# Standard system utilities
	create_links "$SYSTEM_DIRS" "$SYSTEM_FILES"

	# Exceptions
	if [ "$UNAME" = "Linux" ] ; then
		ln -fs /sbin/fsck.ext4 "$STF_PATH/fsck"
		ln -fs /sbin/mkfs.ext4 "$STF_PATH/newfs"
		ln -fs "$STF_PATH/gzip" "$STF_PATH/compress"
		ln -fs "$STF_PATH/gunzip" "$STF_PATH/uncompress"
	elif [ "$UNAME" = "FreeBSD" ] ; then
		ln -fs /usr/local/bin/ksh93 "$STF_PATH/ksh"
	fi
}

# Startup a lightweight webserver and serve up the test group names.
# Each HTTP GET will return a single plaintext string with the next test group
# name (like "zpool_list").  This function returns once all the
# test group names have been served up.
do_webserver() {
	if [ -n "$TAGS" ] ; then
		TAGS="1/1"
	fi
	csvtags=$(split_tags "descending")
	# csvtags looks like:
	#
	# mmp,fault,events,raidz,l2arc,slog,zpool_scrub,zpool_import ...
	#
	# First, replace commas with spaces
	groups=${csvtags//,/ }

	# It seems wrong to call python from a bash script, yet it's also the
	# easiest and least error-prone way to get a cross-platform webserver
	# going.  Serve the test group names and shutdown the server once the
	# last test group is passed.
	echo "$groups" | python3 -c '
#!/usr/bin/env python3
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
import sys
groups = sys.stdin.read().split()
class SimpleHandler(BaseHTTPRequestHandler):

  def do_GET(self):
    self.send_response(200)
    self.send_header("Content-type", "text/plain; charset=utf-8")
    self.end_headers()
    self.wfile.write(groups.pop(0).encode())

    # If we do not have any more test groups then shutdown the server
    if not groups:
        threading.Thread(target=self.server.shutdown, daemon=True).start()

if __name__ == "__main__":
  server = HTTPServer(("0.0.0.0", 8080), SimpleHandler)
try:
    server.serve_forever()
except KeyboardInterrupt:
    server.server_close()
finally:
    server.server_close()
'
}

#
# Output a useful usage message.
#
usage() {
cat << EOF
USAGE:
$0 [-hvqxkfSW] [-s SIZE] [-r RUNFILES] [-t PATH] [-u USER]

DESCRIPTION:
	ZFS Test Suite launch script

OPTIONS:
	-h          Show this message
	-v          Verbose zfs-tests.sh output
	-q          Quiet test-runner output
	-D          Debug; show all test output immediately (noisy)
	-x          Remove all testpools, dm, lo, and files (unsafe)
	-p          Skip the pre-flight check and the per-test leak check
	-k          Disable cleanup after test failure
	-K          Log test names to /dev/kmsg
	-f          Use files only, disables block device tests
	-O          Dump debugging info to /dev/kmsg on test timeout
	-S          Enable stack tracer (negative performance impact)
	-W          Serve up test group names as a webserver at port 8080
	-c          Only create and populate constrained path
	-R          Automatically rerun failing tests
	-m          Enable kmemleak reporting (Linux only)
	-n NFSFILE  Use the nfsfile to determine the NFS configuration
	-I NUM      Number of iterations
	-d DIR      Use world-writable DIR for files and loopback devices
	-s SIZE     Use vdevs of SIZE (default: 4G)
	-r RUNFILES Run tests in RUNFILES (default: ${DEFAULT_RUNFILES})
	-t PATH|NAME  Run single test at PATH relative to test suite,
	                or search for test by NAME
	-T TAGS     Comma separated list of tags (default: 'functional')
	            Alternately, specify a fraction like "1/3" or "2/3" to
		     run the first third of tests or 2nd third of the tests.  This
		     is useful for splitting up the test amongst different
		     runners.
	-u USER     Run single test as USER (default: root)

EXAMPLES:
# Run the default ${DEFAULT_RUNFILES//\.run/} suite of tests and output the configuration used.
$0 -v

# Run a smaller suite of tests designed to run more quickly.
$0 -r linux-fast

# Run a single test
$0 -t tests/functional/cli_root/zfs_bookmark/zfs_bookmark_cliargs.ksh

# Run a single test by name
$0 -t zfs_bookmark_cliargs

# Cleanup a previous run of the test suite prior to testing, run the
# default ${DEFAULT_RUNFILES//\.run//} suite of tests and perform no cleanup on exit.
$0 -x

EOF
}

while getopts 'hPvqxkKfScRmOWn:d:Ds:r:?t:T:u:I:p' OPTION; do
	case $OPTION in
	h)
		usage
		exit 1
		;;
	v)
		VERBOSE="yes"
		;;
	q)
		QUIET="yes"
		;;
	x)
		CLEANUPALL="yes"
		;;
	p)
		HYGIENE="no"
		;;
	k)
		CLEANUP="no"
		;;
	K)
		KMSG="yes"
		;;
	f)
		LOOPBACK="no"
		;;
	S)
		STACK_TRACER="yes"
		;;
	c)
		constrain_path
		exit
		;;
	R)
		RERUN="yes"
		;;
	m)
		KMEMLEAK="yes"
		;;
	n)
		nfsfile=$OPTARG
		[ -f "$nfsfile" ] || fail "Cannot read file: $nfsfile"
		export NFS=1
		. "$nfsfile"
		;;
	O)
		TIMEOUT_DEBUG="yes"
		;;
	W)
		WEBSERVER="yes"
		;;
	d)
		FILEDIR="$OPTARG"
		;;
	D)
		DEBUG="yes"
		;;
	I)
		ITERATIONS="$OPTARG"
		if [ "$ITERATIONS" -le 0 ]; then
			fail "Iterations must be greater than 0."
		fi
		;;
	s)
		FILESIZE="$OPTARG"
		;;
	r)
		RUNFILES="$OPTARG"
		;;
	t)
		if [ -n "$SINGLETEST" ]; then
			fail "-t can only be provided once."
		fi
		SINGLETEST="$OPTARG"
		;;
	T)
		TAGS="$OPTARG"
		;;
	u)
		SINGLETESTUSER="$OPTARG"
		;;
	?)
		usage
		exit
		;;
	*)
		;;
	esac
done

shift $((OPTIND-1))

FILES=${FILES:-"$FILEDIR/file-vdev0 $FILEDIR/file-vdev1 $FILEDIR/file-vdev2"}
LOOPBACKS=${LOOPBACKS:-""}
MADE_FILES=""

if [ -n "$SINGLETEST" ]; then
	if [ -n "$TAGS" ]; then
		fail "-t and -T are mutually exclusive."
	fi
	RUNFILE_DIR="$FILEDIR"
	RUNFILES="zfs-tests.$$.run"
	[ -n "$QUIET" ] && SINGLEQUIET="True" || SINGLEQUIET="False"

	cat >"${RUNFILE_DIR}/${RUNFILES}" << EOF
[DEFAULT]
pre =
quiet = $SINGLEQUIET
pre_user = root
user = $SINGLETESTUSER
timeout = 600
post_user = root
post =
EOF
	if [ "$SINGLETEST" = "${SINGLETEST%/*}" ] ; then
		# Search only tests/, for the exact name first: a helper, data
		# file, directory or other test can start with a test's name.
		# Some tests are programs, which libtool also keeps in .libs.
		NEWSINGLETEST=$(find "$STF_SUITE/tests" -name .libs -prune \
		    -o -type f \( -name "$SINGLETEST" -o \
		    -name "$SINGLETEST.ksh" \) -print -quit)
		[ -n "$NEWSINGLETEST" ] || NEWSINGLETEST=$(find \
		    "$STF_SUITE/tests" -type f -name "$SINGLETEST*.ksh" \
		    -print -quit)
		if [ -z "$NEWSINGLETEST" ] ; then
			fail "couldn't find test matching '$SINGLETEST'"
		fi
		SINGLETEST=$NEWSINGLETEST
	fi

	SINGLETESTDIR="${SINGLETEST%/*}"
	SETUPDIR="$SINGLETESTDIR"
	[ "${SETUPDIR#/}" = "$SETUPDIR" ] && SETUPDIR="$STF_SUITE/$SINGLETESTDIR"
	[ -x "$SETUPDIR/setup.ksh"   ] && SETUPSCRIPT="setup"     || SETUPSCRIPT=
	[ -x "$SETUPDIR/cleanup.ksh" ] && CLEANUPSCRIPT="cleanup" || CLEANUPSCRIPT=

	SINGLETESTFILE="${SINGLETEST##*/}"
	cat >>"${RUNFILE_DIR}/${RUNFILES}" << EOF

[$SINGLETESTDIR]
tests = ['$SINGLETESTFILE']
pre = $SETUPSCRIPT
post = $CLEANUPSCRIPT
tags = ['functional']
EOF
fi

#
# Use default tag if none was specified
#
TAGS=${TAGS:='functional'}



#
# Attempt to locate the runfiles describing the test workload.
#
R=""
IFS=,
for RUNFILE in $RUNFILES; do
	if [ -n "$RUNFILE" ]; then
		SAVED_RUNFILE="$RUNFILE"
		RUNFILE=$(find_runfile "$RUNFILE") ||
			fail "Cannot find runfile: $SAVED_RUNFILE"
		R="$R,$RUNFILE"
	fi

	if [ ! -r "$RUNFILE" ]; then
		fail "Cannot read runfile: $RUNFILE"
	fi
done
unset IFS
RUNFILES=${R#,}

if [ "$WEBSERVER" == "yes" ] ; then
	do_webserver
	exit
fi

# The tag can be a fraction to indicate which portion of ZTS to run, Like
#
# 	"1/3": Run first one third of all tests in runfiles
#	"2/3": Run second one third of all test in runfiles
#	"6/10": Run 6th tenth of all tests in runfiles
#
# This is useful for splitting up the test across multiple runners.
#
# After this code block, TAGS will be transformed from something like
# "1/3" to a comma separate taglist, like:
#
# "append,atime,bootfs,cachefile,checksum,cp_files,deadman,dos_attributes, ..."
#
if echo "$TAGS" | grep -Eq '^[0-9]+/[0-9]+$' ; then
	TAGS=$(split_tags)
fi

#
# This script should not be run as root.  Instead the test user, which may
# be a normal user account, needs to be configured such that it can
# run commands via sudo without a password, or with a password that sudo
# remembers for as long as the tests run.
#
if [ "$(id -u)" = "0" ]; then
	fail "This script must not be run as root."
fi

if [ "$(sudo id -un)" != "root" ]; then
	fail "Passwordless sudo, or a remembered sudo password, required."
fi

#
# Constrain the available binaries to a known set.
#
constrain_path

#
# Check if ksh exists
#
if [ "$UNAME" = "FreeBSD" ]; then
	sudo ln -fs /usr/local/bin/ksh93 /bin/ksh
fi
[ -e "$STF_PATH/ksh" ] || fail "This test suite requires ksh."
[ -e "$STF_SUITE/include/default.cfg" ] || fail \
    "Missing $STF_SUITE/include/default.cfg file."

#
# Verify the ZFS module stack is loaded.
#
if [ "$STACK_TRACER" = "yes" ]; then
	sudo "${ZFS_SH}" -S >/dev/null 2>&1
else
	sudo "${ZFS_SH}" >/dev/null 2>&1
fi

#
# Attempt to cleanup all previous state for a new test run.
#
if [ "$CLEANUPALL" = "yes" ]; then
	cleanup_all
fi

#
# Clean up what an earlier run left behind (pools on DISKS or test files,
# disk labels, tunables, zinject handlers, test users, ...), and refuse to
# run if something is left that the suite does not own.
#
HYGIENE_SCRIPT="$STF_SUITE/callbacks/zfs_hygiene.py"
if [ "$HYGIENE" != "no" ]; then
	sudo -E env DISKS="$DISKS" KEEP="$KEEP" FILEDIR="$FILEDIR" \
	    TEST_BASE_DIR="$FILEDIR" FILES="$FILES" STF_SUITE="$STF_SUITE" \
	    STF_PATH="$STF_PATH" "$HYGIENE_SCRIPT" preflight ||
	    fail "Pre-flight check failed; run with -p to skip it."
fi

#
# By default preserve any existing pools
#
if [ -z "${KEEP}" ]; then
	KEEP="$(ASAN_OPTIONS=detect_leaks=false "$ZPOOL" list -Ho name | tr -s '[:space:]' ' ')"
	if [ -z "${KEEP}" ]; then
		KEEP="rpool"
	fi
else
	KEEP="$(echo "$KEEP" | tr -s '[:space:]' ' ')"
fi

#
# NOTE: The following environment variables are undocumented
# and should be used for testing purposes only:
#
# __ZFS_POOL_EXCLUDE - don't iterate over the pools it lists
# __ZFS_POOL_RESTRICT - iterate only over the pools it lists
#
# See libzfs/libzfs_config.c for more information.
#
__ZFS_POOL_EXCLUDE="$KEEP"

. "$STF_SUITE/include/default.cfg"

#
# No DISKS have been provided so a basic file or loopback based devices
# must be created for the test suite to use.
#
if [ -z "${DISKS}" ]; then
	#
	# If this is a performance run, prevent accidental use of
	# loopback devices.
	#
	[ "$TAGS" = "perf" ] && fail "Running perf tests without disks."

	#
	# Create sparse files for the test suite.  These may be used
	# directory or have loopback devices layered on them.
	#
	for TEST_FILE in ${FILES}; do
		[ -f "$TEST_FILE" ] && fail "Failed file exists: ${TEST_FILE}"
		truncate -s "${FILESIZE}" "${TEST_FILE}" ||
		    fail "Failed creating: ${TEST_FILE} ($?)"
		MADE_FILES="$MADE_FILES $TEST_FILE"
	done

	#
	# If requested setup loopback devices backed by the sparse files.
	#
	if [ "$LOOPBACK" = "yes" ]; then
		test -x "$LOSETUP" || fail "$LOSETUP utility must be installed"

		for TEST_FILE in ${FILES}; do
			if [ "$UNAME" = "FreeBSD" ] ; then
				MDDEVICE=$(sudo "${LOSETUP}" -a -t vnode -f "${TEST_FILE}")
				if [ -z "$MDDEVICE" ] ; then
					fail "Failed: ${TEST_FILE} -> loopback"
				fi
				DISKS="$DISKS $MDDEVICE"
				LOOPBACKS="$LOOPBACKS $MDDEVICE"
			else
				TEST_LOOPBACK=$(sudo "${LOSETUP}" --show -f "${TEST_FILE}") ||
				    fail "Failed: ${TEST_FILE} -> ${TEST_LOOPBACK}"
				BASELOOPBACK="${TEST_LOOPBACK##*/}"
				DISKS="$DISKS $BASELOOPBACK"
				LOOPBACKS="$LOOPBACKS $TEST_LOOPBACK"
			fi
		done
		DISKS=${DISKS# }
		LOOPBACKS=${LOOPBACKS# }
	else
		DISKS="$FILES"
	fi
fi

#
# It may be desirable to test with fewer disks than the default when running
# the performance tests, but the functional tests require at least three.
#
NUM_DISKS=$(echo "${DISKS}" | awk '{print NF}')
if [ "$TAGS" != "perf" ]; then
	[ "$NUM_DISKS" -lt 3 ] && fail "Not enough disks ($NUM_DISKS/3 minimum)"
fi

#
# Disable SELinux until the ZFS Test Suite has been updated accordingly.
#
if command -v setenforce >/dev/null; then
	sudo setenforce permissive >/dev/null 2>&1
fi

#
# Enable internal ZFS debug log and clear it.
#
if [ -e /sys/module/zfs/parameters/zfs_dbgmsg_enable ]; then
	sudo sh -c "echo 1 >/sys/module/zfs/parameters/zfs_dbgmsg_enable"
	sudo sh -c "echo 0 >/proc/spl/kstat/zfs/dbgmsg"
fi

#
# Set TMPDIR. Some tests run mktemp, and we want those files contained to
# the work dir the same as any other.
#
export TMPDIR="$FILEDIR"

msg
msg "--- Configuration ---"
msg "Runfiles:        $RUNFILES"
msg "STF_TOOLS:       $STF_TOOLS"
msg "STF_SUITE:       $STF_SUITE"
msg "STF_PATH:        $STF_PATH"
msg "FILEDIR:         $FILEDIR"
msg "TMPDIR:          $TMPDIR"
msg "FILES:           $FILES"
msg "LOOPBACKS:       $LOOPBACKS"
msg "DISKS:           $DISKS"
msg "NUM_DISKS:       $NUM_DISKS"
msg "FILESIZE:        $FILESIZE"
msg "ITERATIONS:      $ITERATIONS"
msg "TAGS:            $TAGS"
msg "STACK_TRACER:    $STACK_TRACER"
msg "Keep pool(s):    $KEEP"
msg "Missing util(s): $STF_MISSING_BIN"
msg ""

export STF_TOOLS
export STF_SUITE
export STF_PATH
export DISKS
export FILEDIR
export KEEP
export __ZFS_POOL_EXCLUDE
export TESTFAIL_CALLBACKS

mktemp_file() {
	if [ "$UNAME" = "FreeBSD" ]; then
		mktemp -u "${FILEDIR}/$1.XXXXXX"
	else
		mktemp -ut "$1.XXXXXX" -p "$FILEDIR"
	fi
}
mkdir -p "$FILEDIR" || :
RESULTS_FILE=$(mktemp_file zts-results)
HYGIENE_LEAKS=""
[ "$HYGIENE" != "no" ] && HYGIENE_LEAKS="$HYGIENE_SCRIPT"

REPORT_FILE=$(mktemp_file zts-report)

#
# Run all the tests as specified.
#
msg "${TEST_RUNNER}" \
    "${QUIET:+-q}" \
    "${HYGIENE_LEAKS:+-L $HYGIENE_LEAKS}" \
    "${DEBUG:+-D}" \
    "${KMEMLEAK:+-m}" \
    "${KMSG:+-K}" \
    "${TIMEOUT_DEBUG:+-O}" \
    "-c \"${RUNFILES}\"" \
    "-T \"${TAGS}\"" \
    "-i \"${STF_SUITE}\"" \
    "-I \"${ITERATIONS}\""
{ PATH=$STF_PATH \
    ${TEST_RUNNER} \
    ${QUIET:+-q} \
    ${HYGIENE_LEAKS:+-L "$HYGIENE_LEAKS"} \
    ${DEBUG:+-D} \
    ${KMEMLEAK:+-m} \
    ${KMSG:+-K} \
    ${TIMEOUT_DEBUG:+-O} \
    -c "${RUNFILES}" \
    -T "${TAGS}" \
    -i "${STF_SUITE}" \
    -I "${ITERATIONS}" \
    2>&1; echo $? >"$REPORT_FILE"; } | tee "$RESULTS_FILE"
read -r RUNRESULT <"$REPORT_FILE"

if [[ "$RUNRESULT" -eq "255" ]] ; then
    fail "$TEST_RUNNER failed, test aborted."
fi 

#
# Analyze the results.
#
${ZTS_REPORT} ${RERUN:+--no-maybes} "$RESULTS_FILE" >"$REPORT_FILE"
RESULT=$?

if [ "$RESULT" -eq "2" ] && [ -n "$RERUN" ]; then
	MAYBES="$($ZTS_REPORT --list-maybes)"
	TEST_LIST=$(mktemp_file test-list)
	for test_name in $MAYBES; do
		grep -F "$test_name " "$RESULTS_FILE" >>"$TEST_LIST"
	done
	{ PATH=$STF_PATH \
	    ${TEST_RUNNER} \
	        ${QUIET:+-q} \
	        ${HYGIENE_LEAKS:+-L "$HYGIENE_LEAKS"} \
	        ${DEBUG:+-D} \
	        ${KMEMLEAK:+-m} \
	    -c "${RUNFILES}" \
	    -T "${TAGS}" \
	    -i "${STF_SUITE}" \
	    -I "${ITERATIONS}" \
	    -l "${TEST_LIST}" \
	    2>&1; echo $? >"$REPORT_FILE"; } | tee "$RESULTS_FILE"
	read -r RUNRESULT <"$REPORT_FILE"
	#
	# Analyze the results.
	#
	${ZTS_REPORT} --no-maybes "$RESULTS_FILE" >"$REPORT_FILE"
	RESULT=$?
fi


cat "$REPORT_FILE"

RESULTS_DIR=$(awk '/^Log directory/ { print $3 }' "$RESULTS_FILE")
if [ -d "$RESULTS_DIR" ]; then
	cat "$RESULTS_FILE" "$REPORT_FILE" >"$RESULTS_DIR/results"
fi

rm -f "$RESULTS_FILE" "$REPORT_FILE" "$TEST_LIST"

if [ -n "$SINGLETEST" ]; then
	rm -f "$RUNFILES" >/dev/null 2>&1
fi

[ "$RUNRESULT" -eq 2 ] && exit 1
[ "$RUNRESULT" -gt 3 ] && exit "$RUNRESULT" || exit "$RESULT"
