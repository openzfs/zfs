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
# 'zpool list -v -o' accepts a feature or a user property, and shows it
# as '-' on the vdev rows.
#
# STRATEGY:
# 1. List the pool with -v and a feature or a user property, in the
#    default, scripted and JSON formats.
# 2. Verify that every vdev shows '-' for that property.
# 3. Verify that 'zpool list -v -o all', which lists the features, works.
#

verify_runnable "both"

if ! is_global_zone; then
	TESTPOOL=${TESTPOOL%%/*}
fi

log_assert "'zpool list -v -o' shows features and user properties on vdevs"

for prop in feature@async_destroy org.openzfs:zpool_list_003; do
	log_must eval "zpool list -v -o name,size,$prop $TESTPOOL >/dev/null"

	rows=$(zpool list -Hv -o name,$prop $TESTPOOL) || \
	    log_fail "zpool list -Hv -o name,$prop $TESTPOOL failed"
	nvdevs=$(echo "$rows" | awk 'NR > 1' | wc -l)
	(( nvdevs > 0 )) || log_fail "no vdev row in: $rows"
	echo "$rows" | awk -F'\t' 'NR > 1 && $NF != "-" { exit 1 }' || \
	    log_fail "a vdev row does not show '-' for $prop: $rows"

	json=$(zpool list -jv -o name,$prop $TESTPOOL) || \
	    log_fail "zpool list -jv -o name,$prop $TESTPOOL failed"
	echo "$json" | jq -e --arg p "$prop" '[.. | objects |
	    select(has("vdev_type")) | .properties[$p].value] |
	    length > 0 and all(. == "-")' >/dev/null || \
	    log_fail "a vdev does not show '-' for $prop: $json"
done

log_must eval "zpool list -v -o all $TESTPOOL >/dev/null"

log_pass "'zpool list -v -o' shows features and user properties on vdevs"
