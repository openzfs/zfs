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

#
# DESCRIPTION:
# 'zfs list' and 'zfs get' keep their columns aligned when a value has
# multibyte characters.
#
# STRATEGY:
# 1. Give one dataset a user property with an ASCII value, and another
#    one a value of the same width with multibyte characters.
# 2. In a UTF-8 locale, verify that the column after that value starts at
#    the same position on every line of 'zfs list' and 'zfs get'.
#

verify_runnable "both"

ASCII_DS="$TESTPOOL/$TESTFS/ascii"
MB_DS="$TESTPOOL/$TESTFS/multibyte"
PROP="org.openzfs:value"
OUT="$TEST_BASE_DIR/zfs_list_multibyte.out"
# Seven columns wide like "Unicode", but eleven bytes in UTF-8
MB_VALUE="$(printf '\303\234n\303\257c\303\266d\303\251')"

function cleanup
{
	datasetexists $ASCII_DS && destroy_dataset $ASCII_DS
	datasetexists $MB_DS && destroy_dataset $MB_DS
	rm -f $OUT
}

#
# Fail unless the last column of every line in the file, the header
# included, starts at the same position.  The multibyte value is replaced
# with ASCII of the same width first, so that bytes count as columns.
#
function check_aligned # <command>
{
	typeset starts

	log_must eval "LC_ALL=$UTF8_LOCALE $1 > $OUT"
	log_note "$1:"$'\n'"$(<$OUT)"
	starts=$(sed "s/$MB_VALUE/Unicode/" $OUT | \
	    awk '{ match($0, /[^ ]+$/); print RSTART }' | sort -u | wc -l)
	[[ $starts -eq 1 ]] || log_fail "'$1' does not align its columns"
}

log_assert "'zfs list' and 'zfs get' align values with multibyte characters"
log_onexit cleanup

# ksh counts the characters of a string, not its bytes, in a UTF-8 locale
UTF8_LOCALE="C.UTF-8"
[[ $(LC_ALL=$UTF8_LOCALE ksh -c 'print ${#1}' _ "$MB_VALUE") == 7 ]] || \
    log_unsupported "no $UTF8_LOCALE locale"

log_must zfs create -o $PROP=Unicode $ASCII_DS
log_must zfs create -o $PROP=$MB_VALUE $MB_DS
[[ "$(zfs get -Ho value $PROP $MB_DS)" == "$MB_VALUE" ]] || \
    log_fail "$PROP of $MB_DS is not '$MB_VALUE'"

check_aligned "zfs list -o $PROP,name $ASCII_DS $MB_DS"
check_aligned "zfs get -o name,value,source $PROP $ASCII_DS $MB_DS"

log_pass "'zfs list' and 'zfs get' align values with multibyte characters"
