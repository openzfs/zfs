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
# Verify 'zpool list -o' shows a vdev property on the rows of the vdevs of
# 'zpool list -v', and in the vdev objects of 'zpool list -j', while a name
# that is a pool property keeps its pool meaning.
#
# STRATEGY:
# 1. Create a pool with a mirror, a raidz1, a log, a cache device and a spare.
# 2. Verify 'zpool list -v -H -o name,<vdev properties>' shows "-" on the row
#    of the pool and, on the row of each vdev, the values 'zpool get'
#    reports, with and without -p, and that the columns of the output
#    without -H have the same values, under headers in upper case.
# 3. Verify the vdev property columns show "-" without -v.
# 4. Verify a name that is a pool property as well as a vdev property (ashift)
#    shows the pool's value on the row of the pool and "-" on those of the
#    vdevs, and that the other columns are those of the pool.
# 5. Verify the "properties" objects of the vdevs in 'zpool list -j' are
#    those 'zpool get -j' reports, also with --json-int, and that the object
#    of the pool has the pool properties only.
# 6. Verify an unknown property is refused and 'all' still works.
#

verify_runnable "global"

VDEVS="$TEST_BASE_DIR/zpool-list-vdev-props"
MIRROR="$VDEVS-m1 $VDEVS-m2"
RAIDZ="$VDEVS-r1 $VDEVS-r2 $VDEVS-r3"
LOG=$VDEVS-log
L2C=$VDEVS-l2c
SPARE=$VDEVS-spare
TMP=$TEST_BASE_DIR/zpool-list-vdev-props.tmp
VPROPS="rotational state read_errors path"
COLS="name,${VPROPS// /,}"
HEADER="NAME ROTATIONAL STATE READ_ERRORS PATH"
TAB=$'\t'

function cleanup
{
	destroy_pool $TESTPOOL2
	rm -f $MIRROR $RAIDZ $LOG $L2C $SPARE $TMP.*
}

# Print the guid of every vdev row of the pool, in the order of the rows.
function row_guids
{
	zpool list -v -g -H -o name $TESTPOOL2 | sed -n "s/^$TAB//p"
}

# Print the name of every vdev row of the pool, in the order of the rows.
function row_names
{
	zpool list -v -H -o name $TESTPOOL2 | sed -n "s/^$TAB//p"
}

# Print, for each vdev row, the values of $VPROPS 'zpool get' reports, each
# after a tab and "-" where it reports none.  Pass -p for exact values.
function get_rows
{
	typeset p=$1 guid prop val

	row_guids | while read guid; do
		for prop in $VPROPS; do
			val=$(zpool get -H $p -o value $prop $TESTPOOL2 $guid)
			printf "\t%s" "${val:--}"
		done
		printf "\n"
	done
}

# Print the values of 'zpool list -v -H -o $COLS' for each vdev row, each
# after a tab, the name of the vdev left out.
function list_rows
{
	zpool list -v -H "$@" -o $COLS $TESTPOOL2 | \
	    sed -n "s/^${TAB}[^${TAB}]*//p"
}

log_assert "'zpool list -o' shows vdev properties on the rows of the vdevs"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $MIRROR $RAIDZ $LOG $L2C $SPARE
log_must zpool create -f -o ashift=12 $TESTPOOL2 mirror $MIRROR \
    raidz1 $RAIDZ log $LOG cache $L2C spare $SPARE

# The mirror, the raidz1, their files, the log, the cache device and the spare.
typeset -i nrows
nrows=$(row_guids | wc -l)
(( nrows == 10 )) || log_fail "expected 10 vdev rows, found $nrows"

dashes=""
for prop in $VPROPS; do
	dashes="$dashes$TAB-"
done
for opts in "" "-p"; do
	zpool list -v -H $opts -o $COLS $TESTPOOL2 > $TMP.out
	log_note "zpool list -v -H $opts -o $COLS:" "$(cat $TMP.out)"
	log_must test "$(head -1 $TMP.out)" == "$TESTPOOL2$dashes"

	get_rows $opts > $TMP.exp
	list_rows $opts > $TMP.rows
	log_must diff $TMP.exp $TMP.rows

	# The same values with the columns aligned, under their headers: the
	# fields of each line are those of the scripted output.
	zpool list -v $opts -o $COLS $TESTPOOL2 > $TMP.cols
	log_must test "$(head -1 $TMP.cols | awk '{$1 = $1; print}')" == \
	    "$HEADER"
	sed 1d $TMP.cols | awk '{$1 = $1; print}' > $TMP.out
	zpool list -v -H $opts -o $COLS $TESTPOOL2 | \
	    awk '{$1 = $1; print}' > $TMP.exp
	log_must diff $TMP.exp $TMP.out
done

# Without -v there are no vdev rows, and the row of the pool shows "-".
log_must test "$(zpool list -H -o name,rotational,state $TESTPOOL2)" == \
    "$TESTPOOL2$TAB-$TAB-"

# A name of both kinds is the pool property: the row of the pool is what
# 'zpool get' reports of the pool, and the rows of the vdevs show "-" as they
# always did for it.  The other columns are the pool's.
zpool list -v -H -o name,size,ashift,rotational,health $TESTPOOL2 > $TMP.out
log_note "zpool list -v -H -o name,size,ashift:" "$(cat $TMP.out)"
log_must test "$(head -1 $TMP.out)" == "$TESTPOOL2$TAB$(zpool get -H \
    -o value size $TESTPOOL2)$TAB$(zpool get -H -o value ashift \
    $TESTPOOL2)$TAB-$TAB$(zpool get -H -o value health $TESTPOOL2)"
sed -n "s/^$TAB//p" $TMP.out | cut -f3 > $TMP.ashift
log_must test "$(sort -u $TMP.ashift)" == "-"
log_must test "$(wc -l < $TMP.ashift)" -eq $nrows
sed -n "s/^$TAB//p" $TMP.out | cut -f4 > $TMP.rot
log_must test "$(wc -l < $TMP.rot)" -eq $nrows

# Columns that are all pool properties list the same rows.
zpool list -v -H -o name,size,allocated,free,capacity,health $TESTPOOL2 \
    > $TMP.out
log_must test "$(wc -l < $TMP.out)" -eq \
    "$(zpool list -v -H -o name $TESTPOOL2 | wc -l)"
log_must test "$(head -1 $TMP.out | cut -f2- | tr "$TAB" ' ')" == \
    "$(echo $(zpool get -H -o value size,allocated,free,capacity,health \
    $TESTPOOL2))"

# The vdev objects of -j have the vdev properties as 'zpool get -j' reports
# them, and the pool object has the pool properties only.
set -A guids $(row_guids)
set -A names $(row_names)
(( ${#guids[@]} == nrows && ${#names[@]} == nrows )) || \
    log_fail "expected $nrows vdev guids and names"
typeset -i i
for int in "" "--json-int"; do
	log_must eval "zpool list -v -j $int -o size,rotational,state" \
	    "$TESTPOOL2 > $TMP.json"
	log_must jq -e --arg p $TESTPOOL2 '.pools[$p].properties |
	    has("size") and (has("rotational") | not) and
	    (has("state") | not)' $TMP.json

	log_must eval "zpool list -v -j $int -o name,${VPROPS// /,}" \
	    "$TESTPOOL2 > $TMP.json"
	i=0
	while (( i < nrows )); do
		zpool get -j $int ${VPROPS// /,} $TESTPOOL2 ${guids[i]} | \
		    jq -S '.vdevs[].properties' > $TMP.exp
		jq -S --arg n "${names[i]}" '[.. | objects |
		    select(has("vdev_type")) | select(.name == $n)][0] |
		    .properties' $TMP.json > $TMP.out
		log_note "zpool list -j $int, ${names[i]}:" \
		    "$(jq -c . $TMP.out)"
		log_must diff $TMP.exp $TMP.out
		(( i += 1 ))
	done
done

log_mustnot zpool list -o nosuchprop $TESTPOOL2
log_mustnot zpool list -o rotational,nosuchprop $TESTPOOL2
log_mustnot zpool list -v -j -o rotational,nosuchprop $TESTPOOL2
log_mustnot zpool list -o name,all $TESTPOOL2
log_must zpool list -o all $TESTPOOL2

log_pass "'zpool list -o' shows vdev properties on the rows of the vdevs"
