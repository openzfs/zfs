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
# Copyright 2008 Sun Microsystems, Inc.  All rights reserved.
# Use is subject to license terms.
#

#
# Copyright (c) 2013, 2016 by Delphix. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# Executing 'zpool list' command with bad options fails. So does naming
# a pool that does not exist, alone or beside one that does.
#
# STRATEGY:
# 1. Create an array of badly formed 'zpool list' options.
# 2. Execute each element of the array.
# 3. Verify an error code is returned.
# 4. Verify the pool that does exist is still listed.
#

verify_runnable "both"

if ! is_global_zone; then
	TESTPOOL=${TESTPOOL%%/*}
fi

set -A args "" "-?" "-f" "-o" \
	"-o fakeproperty" "-o name,size,fakeproperty" \
	"nonexistpool" "$TESTPOOL nonexistpool" "nonexistpool $TESTPOOL" \
	"-j $TESTPOOL nonexistpool" "$TESTPOOL nonexistpool 1 2"

log_assert "Executing 'zpool list' with bad options or a missing pool fails"

typeset -i i=1
while [[ $i -lt ${#args[*]} ]]; do
	log_mustnot zpool list ${args[i]}
	((i = i + 1))
done

log_must eval "zpool list -H -o name $TESTPOOL nonexistpool 2>/dev/null | \
    grep -Fqx '$TESTPOOL'"
log_must eval "zpool list -j $TESTPOOL nonexistpool 2>/dev/null | \
    grep -Fq '\"$TESTPOOL\"'"

log_pass "Executing 'zpool list' with bad options or a missing pool fails"
