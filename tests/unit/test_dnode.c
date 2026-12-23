// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

#include <sys/zfs_context.h>
#include <sys/dnode.h>

#include "unit.h"

/* ========== */

/* dnode_phys_is_valid() */

/* a file with a system attribute bonus buffer, as dnode_allocate() makes it */
static dnode_phys_t
make_dnode(int slots)
{
	dnode_phys_t dn = { 0 };

	dn.dn_type = DMU_OT_PLAIN_FILE_CONTENTS;
	dn.dn_indblkshift = DN_MAX_INDBLKSHIFT;
	dn.dn_nlevels = 1;
	dn.dn_nblkptr = 1;
	dn.dn_bonustype = DMU_OT_SA;
	dn.dn_bonuslen = 168;
	dn.dn_datablkszsec = 1;
	dn.dn_extra_slots = slots - 1;
	return (dn);
}

/* Check that "max" is the highest valid value of "field". */
#define	CHECK_MAX(dn, slots, field, max)	do {			\
	dnode_phys_t _dn = (dn);					\
	_dn.field = 0;							\
	unit_true(dnode_phys_is_valid(&_dn, slots));			\
	_dn.field = (max);						\
	unit_true(dnode_phys_is_valid(&_dn, slots));			\
	_dn.field = (max) + 1;						\
	unit_false(dnode_phys_is_valid(&_dn, slots));			\
	_dn.field = -1;							\
	unit_false(dnode_phys_is_valid(&_dn, slots));			\
} while (0)

static MunitResult
test_phys_nlevels(const MunitParameter params[], void *data)
{
	(void) params, (void) data;
	CHECK_MAX(make_dnode(1), 1, dn_nlevels, DN_MAX_LEVELS);
	return (MUNIT_OK);
}

/* The dnode has to fit in the rest of its block. */
static MunitResult
test_phys_slots(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	for (int slots = 1; slots <= DNODES_PER_BLOCK; slots++)
		CHECK_MAX(make_dnode(1), slots, dn_extra_slots, slots - 1);

	return (MUNIT_OK);
}

/* The bonus buffer starts after the block pointers, and has to fit. */
static MunitResult
test_phys_bonuslen(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	for (int slots = 1; slots <= DNODES_PER_BLOCK; slots++) {
		for (int nblkptr = 1; nblkptr <= DN_MAX_NBLKPTR; nblkptr++) {
			dnode_phys_t dn = make_dnode(slots);
			int max = (slots << DNODE_SHIFT) -
			    offsetof(dnode_phys_t, dn_blkptr[nblkptr]);

			dn.dn_nblkptr = nblkptr;
			CHECK_MAX(dn, slots, dn_bonuslen, max);

			/* it may overlap the spill block pointer */
			dn.dn_flags |= DNODE_FLAG_SPILL_BLKPTR;
			CHECK_MAX(dn, slots, dn_bonuslen, max);
		}
	}

	return (MUNIT_OK);
}

/* ========== */

static const MunitTest dnode_tests[] = {
	UNIT_TEST("phys_nlevels", test_phys_nlevels),
	UNIT_TEST("phys_slots", test_phys_slots),
	UNIT_TEST("phys_bonuslen", test_phys_bonuslen),
	{ 0 },
};

static const MunitSuite dnode_test_suite = {
	"dnode.",
	dnode_tests,
	NULL,
	1,
	MUNIT_SUITE_OPTION_NONE,
};

int
main(int argc, char **argv)
{
	return (munit_suite_main(&dnode_test_suite, NULL, argc, argv));
}
