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
. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# Description:
# The output of a "zfs send -n" dry run is the same whether stdout is a
# pipe, a regular file, or a file opened for appending.
#
# Strategy:
# 1. Create a filesystem with many long-named snapshots, so that an
#    incremental -nvP dry run prints far more than one stdio buffer.
# 2. Run several dry runs with stdout redirected to a file on a dataset
#    with a small recordsize (stdio sizes its buffer by st_blksize), and
#    compare each with the same command piped through cat.
# 3. Run a dry run with stdout opened for appending.
# 4. Run a dry run with stdout on /dev/null.
#

verify_runnable "both"

typeset fs=$POOL/dryrun
typeset outfs=$POOL/dryrun_out
typeset out ref
typeset -i nsnaps=64

function cleanup
{
	destroy_dataset $fs -r
	destroy_dataset $outfs
}

#
# Run "zfs send $*" with stdout redirected to a file and with stdout a
# pipe, and fail unless both print the same.
#
function compare_dryrun
{
	log_must eval "zfs send $* | cat >$ref"
	log_must eval "zfs send $* >$out"
	if ! cmp -s $ref $out; then
		log_note "piped: $(wc -lc <$ref), redirected: $(wc -lc <$out)"
		log_note "redirected output starts with: $(head -c 200 $out)"
		log_fail "zfs send $* printed something else to a file"
	fi
}

log_assert "zfs send -n prints the same whatever stdout is"
log_onexit cleanup

log_must zfs create -o recordsize=4k $outfs
out=$(get_prop mountpoint $outfs)/out
ref=$(get_prop mountpoint $outfs)/ref
log_must zfs create $fs
log_must mkfile 128k /$fs/file

# Long snapshot names make each line of -v output long.
typeset pad=$(printf "%0200d" 0)
for i in $(seq -w 1 $nsnaps); do
	log_must zfs snapshot $fs@$pad$i
done
typeset first=$pad$(seq -w 1 $nsnaps | head -1)
typeset last=$pad$(seq -w 1 $nsnaps | tail -1)

# One dry run per send entry point: zfs_send_one(), then zfs_send().
compare_dryrun -nP $fs@$last
compare_dryrun -nvP $fs@$last
compare_dryrun -nvP -I @$first $fs@$last
compare_dryrun -nv -I @$first $fs@$last
compare_dryrun -nvP -R $fs@$last

typeset -i lines=$(wc -l <$out)
(( lines > nsnaps )) || log_fail "-nvP -R printed only $lines lines"

# Appending: the output lands after what is already in the file.
log_must eval "echo first >$out"
log_must eval "zfs send -nvP -I @$first $fs@$last >>$out"
log_must eval "echo first >$ref"
log_must eval "zfs send -nvP -I @$first $fs@$last | cat >>$ref"
log_must cmp -s $ref $out

log_must eval "zfs send -nvP -I @$first $fs@$last >/dev/null"

log_pass "zfs send -n prints the same whatever stdout is"
