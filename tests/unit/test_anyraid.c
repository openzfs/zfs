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

/*
 * Copyright (c) 2026, Christos Longros.
 */

#include <string.h>
#include <sys/types.h>
#include <sys/spa.h>
#include <sys/zio.h>
#include <sys/vdev_anyraid.h>

#include "unit.h"

/* ========== */

/* Location entries are stored on disk, so their encoding is fixed. */
static MunitResult
test_anyraid_location_entry(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	anyraid_map_entry_t ame = { 0 };
	anyraid_map_loc_entry_t *amle = &ame.ame_u.ame_amle;

	amle_set_type(amle);
	amle_set_disk(amle, 0xab);
	amle_set_offset(amle, 0x1234);

	unit_eq(*amle, 0x1234ab01);
	unit_eq(ame_get_type(&ame), AMET_LOC);
	unit_eq(amle_get_disk(amle), 0xab);
	unit_eq(amle_get_offset(amle), 0x1234);

	return (MUNIT_OK);
}

/* Skip entries are stored on disk, so their encoding is fixed. */
static MunitResult
test_anyraid_skip_entry(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	anyraid_map_entry_t ame;
	anyraid_map_skip_entry_t *amse = &ame.ame_u.ame_amse;

	/* AMET_SKIP is 0, so start with all bits set. */
	memset(&ame, 0xff, sizeof (ame));

	amse_set_type(amse);
	amse_set_skip_count(amse, 0x123456);

	unit_eq(*amse, 0x12345600);
	unit_eq(ame_get_type(&ame), AMET_SKIP);
	unit_eq(amse_get_skip_count(amse), 0x123456);

	return (MUNIT_OK);
}

/* Setting a field to its limits does not change the other fields. */
static MunitResult
test_anyraid_location_entry_max(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	anyraid_map_entry_t ame = { 0 };
	anyraid_map_loc_entry_t *amle = &ame.ame_u.ame_amle;

	amle_set_type(amle);
	amle_set_disk(amle, UINT8_MAX);
	unit_eq(ame_get_type(&ame), AMET_LOC);
	unit_eq(amle_get_disk(amle), UINT8_MAX);
	unit_eq(amle_get_offset(amle), 0);

	amle_set_offset(amle, UINT16_MAX);
	amle_set_disk(amle, 0);
	unit_eq(ame_get_type(&ame), AMET_LOC);
	unit_eq(amle_get_disk(amle), 0);
	unit_eq(amle_get_offset(amle), UINT16_MAX);

	return (MUNIT_OK);
}

/* The map header takes 8K, or one sector if that is larger. */
static MunitResult
test_anyraid_header_size(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	unit_eq(VDEV_ANYRAID_MAP_HEADER_SIZE(9), 8192);
	unit_eq(VDEV_ANYRAID_MAP_HEADER_SIZE(12), 8192);
	unit_eq(VDEV_ANYRAID_MAP_HEADER_SIZE(13), 8192);
	unit_eq(VDEV_ANYRAID_MAP_HEADER_SIZE(14), 16384);
	unit_eq(VDEV_ANYRAID_MAP_HEADER_SIZE(16), 65536);

	/* The nvlist shares it with the map checksums and the header's own. */
	unit_eq(VDEV_ANYRAID_NVL_BYTES(12), 8192 - 5 * sizeof (zio_eck_t));

	return (MUNIT_OK);
}

/* ========== */

static const MunitTest anyraid_tests[] = {
	UNIT_TEST("location_entry",	test_anyraid_location_entry),
	UNIT_TEST("skip_entry",		test_anyraid_skip_entry),
	UNIT_TEST("location_entry_max",	test_anyraid_location_entry_max),
	UNIT_TEST("header_size",	test_anyraid_header_size),
	{ 0 },
};

static const MunitSuite anyraid_test_suite = {
	"anyraid.",
	anyraid_tests,
	NULL,
	1,
	MUNIT_SUITE_OPTION_NONE,
};

int
main(int argc, char **argv)
{
	return (munit_suite_main(&anyraid_test_suite, NULL, argc, argv));
}
