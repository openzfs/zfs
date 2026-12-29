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
# Copyright (c) 2026 by Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/acl/acl_common.kshlib

#
# DESCRIPTION:
#	The mode requested at creation limits what the inherited ACL
#	allows, except where aclinherit=passthrough, passthrough-x or
#	aclmode=restricted say that the inherited entries set the mode.
#
# STRATEGY:
#	1. Give a directory inheritable owner@, group@, everyone@ and
#	   named user entries.
#	2. For each aclinherit and aclmode, create a file and a directory
#	   under umask 022 and 077 and check their modes.
#	3. Check that the named entry is inherited, and reduced to the
#	   group bits with aclmode=groupmask only.
#	4. Create a file and a directory in the new directory, and check
#	   that the entries were passed on: they set the mode again once
#	   aclinherit is passthrough.  With aclmode=groupmask they are
#	   passed on reduced to the group bits.
#	5. With aclinherit=restricted and noallow, check that an inherited
#	   deny entry stays in effect and is passed on, so that the mode
#	   comes out narrower than requested, and that an allow entry
#	   placed before a deny entry still comes first.
#	6. Check that inherited entries which name the owning group are left
#	   as they are.
#	7. With aclinherit=passthrough, check that the entries inherited
#	   by a FIFO set its mode.
#

verify_runnable "both"

fs=$TESTPOOL/$TESTFS
top=$TESTDIR/top

function cleanup
{
	rm -rf $top
	log_must zfs inherit aclinherit $fs
	log_must zfs set aclmode=discard $fs
}

function check_mode # <object> <mode> <what>
{
	typeset mode=$(stat -f %Lp $1)

	if [[ $mode != $2 ]]; then
		getfacl $1
		log_fail "$3: mode is $mode, expected $2"
	fi
	log_note "$3: mode $mode"
}

function check_entry # <object> <entry> <what>
{
	if ! getfacl -qn $1 | tr -d ' ' | grep -qx -- "$2"; then
		getfacl $1
		log_fail "$3: no entry $2"
	fi
}

log_assert "The mode requested at creation is applied to the inherited ACL"
log_onexit cleanup

for inherit in discard noallow restricted passthrough passthrough-x; do
	for aclmode in discard groupmask passthrough restricted; do
		log_must zfs set aclinherit=$inherit $fs
		log_must zfs set aclmode=$aclmode $fs
		rm -rf $top
		log_must mkdir $top
		log_must setfacl -a 0 owner@:full_set:fd:allow $top
		log_must setfacl -a 1 group@:rwxpaRcs:fd:allow $top
		log_must setfacl -a 2 everyone@:rxaRcs:fd:allow $top
		log_must setfacl -a 3 user:2999:rwxpaRcs:fd:allow $top

		for mask in 022 077; do
			what="aclinherit=$inherit aclmode=$aclmode umask $mask"
			file=$top/file.$mask
			dir=$top/dir.$mask

			case $mask in
			022) fmode=644; dmode=755 ;;
			077) fmode=600; dmode=700 ;;
			esac
			case $inherit/$aclmode in
			passthrough/*) fmode=775; dmode=775 ;;
			passthrough-x/*) fmode=664; dmode=775 ;;
			restricted/restricted) fmode=775; dmode=775 ;;
			esac

			log_must eval "(umask $mask; touch $file; mkdir $dir)"
			check_mode $file $fmode "$what, file"
			check_mode $dir $dmode "$what, directory"
		done

		[[ $inherit == discard || $inherit == noallow ]] && continue

		perm=rwxp--a-R-c--s
		[[ $inherit == passthrough-x ]] && perm=rw-p--a-R-c--s
		[[ $inherit/$aclmode == restricted/groupmask ]] &&
		    perm=------a-R-c--s
		check_entry $top/file.077 "user:2999:$perm:------I:allow" \
		    "$what, file"

		dir=$top/dir.077
		log_must eval "(umask 022; touch $dir/file; mkdir $dir/dir)"
		down=775
		if [[ $inherit == restricted && $aclmode != restricted ]]; then
			perm=rwxp--a-R-c--s
			if [[ $aclmode == groupmask ]]; then
				perm=------a-R-c--s
				down=0
			fi
			check_entry $dir "group@:$perm:fdi---I:allow" \
			    "$what, directory"
			check_mode $dir/file 644 "$what, file one level down"
			check_mode $dir/dir 755 \
			    "$what, directory one level down"
		fi
		log_must zfs set aclinherit=passthrough $fs
		log_must eval "(umask 077; touch $dir/dir/file)"
		check_mode $dir/dir/file $down \
		    "$what, then passthrough, file two levels down"
	done
done

log_must zfs set aclmode=discard $fs
for inherit in restricted noallow; do
	log_must zfs set aclinherit=$inherit $fs
	rm -rf $top
	log_must mkdir $top
	log_must setfacl -a 0 everyone@:wpDd:fd:deny $top
	log_must eval "(umask 022; touch $top/file; mkdir $top/dir)"
	check_mode $top/file 444 "aclinherit=$inherit, write denied, file"
	check_mode $top/dir 555 "aclinherit=$inherit, write denied, directory"
	check_entry $top/file "everyone@:-w-pDd--------:------I:deny" \
	    "aclinherit=$inherit, file"
	check_entry $top/dir "everyone@:-w-pDd--------:fd----I:deny" \
	    "aclinherit=$inherit, directory"
	log_must eval "(umask 022; touch $top/dir/file)"
	check_mode $top/dir/file 444 \
	    "aclinherit=$inherit, write denied, file one level down"
	check_entry $top/dir/file "everyone@:-w-pDd--------:------I:deny" \
	    "aclinherit=$inherit, file one level down"

	rm -rf $top
	log_must mkdir $top
	log_must setfacl -a 0 group@:rwxpaRcs:fd:allow $top
	log_must setfacl -a 0 group@:wp:fd:deny $top
	log_must eval "(umask 002; touch $top/file)"
	check_mode $top/file 644 "aclinherit=$inherit, group write denied"
done

log_must zfs set aclinherit=restricted $fs
rm -rf $top
log_must mkdir $top
log_must setfacl -a 0 owner@:rwxp:fd:allow $top
log_must setfacl -a 1 everyone@:r:fd:deny $top
log_must eval "(umask 022; touch $top/file; mkdir $top/dir)"
check_mode $top/file 600 "allow owner@ then deny everyone@, file"
check_mode $top/dir 711 "allow owner@ then deny everyone@, directory"
check_entry $top/file "owner@:rw-p----------:------I:allow" \
    "allow owner@ then deny everyone@, file"

rm -rf $top
log_must mkdir $top
gid=$(stat -f %g $top)
log_must setfacl -a 0 group:$gid:wp:fd:deny $top
log_must eval "(umask 002; touch $top/file; mkdir $top/dir)"
check_mode $top/file 644 "write denied to the owning group by name, file"
check_mode $top/dir 755 "write denied to the owning group by name, directory"
check_entry $top/file "group:$gid:-w-p----------:------I:deny" \
    "write denied to the owning group by name, file"
check_entry $top/dir "group:$gid:-w-p----------:fd----I:deny" \
    "write denied to the owning group by name, directory"

rm -rf $top
log_must mkdir $top
log_must setfacl -a 0 group:$gid:rwxp:fd:allow $top
log_must eval "(umask 022; touch $top/file; mkdir $top/dir)"
check_entry $top/file "group:$gid:rwxp----------:------I:allow" \
    "the owning group allowed by name, file"
check_entry $top/dir "group:$gid:rwxp----------:fd----I:allow" \
    "the owning group allowed by name, directory"

log_must zfs set aclinherit=passthrough $fs
rm -rf $top
log_must mkdir $top
log_must setfacl -a 0 group@:rwpaRcs:fd:allow $top
log_must eval "(umask 077; mkfifo $top/fifo)"
check_mode $top/fifo 660 "aclinherit=passthrough, FIFO"

log_pass "The mode requested at creation limits the inherited ACL"
