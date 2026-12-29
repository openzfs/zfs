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
 * Copyright (c) 2026, TrueNAS.
 * Copyright (c) 2026, Hewlett Packard Enterprise Development LP.
 */

#include <stdbool.h>

#include <sys/zap.h>
#include <sys/btree.h>
typedef struct spa spa_t;	/* forward decl for zap_impl.h */
#include <sys/zap_impl.h>
#include <sys/zap_leaf.h>

#include "mock_dmu.h"
#include "unit.h"

/* ========== */

/*
 * Normally defined and initialised in arc.c.  We define and initialise it
 * ourselves here so this mock can be linked without arc.c.
 */
uint64_t zfs_crc64_table[256];

static void
mock_crc64_init(void)
{
	for (int i = 0; i < 256; i++) {
		uint64_t ct = i;
		for (int j = 8; j > 0; j--)
			ct = (ct >> 1) ^ (-(ct & 1) & ZFS_CRC64_POLY);
		zfs_crc64_table[i] = ct;
	}
}

/* Misc utility functions. */

#define	rd64(ptr, off)	(*(uint64_t *)((const char *)(ptr) + (off)))

/* ========== */

/* ZAP-specific mocks and other test helpers. */

/* Create a microzap backed by a mock dnode. */
static dnode_t *
mock_zap_create_norm_microzap(int normflags)
{
	/*
	 * We use DMU_OTN_ZAP_DATA (an OTN type) so that DMU_OT_BYTESWAP()
	 * extracts DMU_BSWAP_ZAP directly from the encoded bits without
	 * consulting dmu_ot[].  MicroZAPs must not promote to TinyZAP, and
	 * DMU_OTN_ZAP_DATA != DMU_OT_DIRECTORY_CONTENTS enforces that.
	 */
	mock_dnode_t *mdn = mock_dnode_create(512, DMU_OTN_ZAP_DATA);
	dnode_t *dn = (dnode_t *)mdn;
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();
	mzap_create_impl(dn, normflags, 0, tx);
	mock_tx_destroy((mock_dmu_tx_t *)tx);
	return (dn);
}

/* Create a tinyzap backed by a mock dnode */
static dnode_t *
mock_zap_create_norm_tinyzap(int normflags)
{
	/*
	 * Use a 4096-byte block: with stride=8 and chunk=128 this gives
	 * (4096-64)/128 = 31 slots, enough for all generic tests (max 26
	 * entries).  A 512-byte block only gives 3 slots.
	 */
	mock_dnode_t *mdn = mock_dnode_create(4096, DMU_OT_DIRECTORY_CONTENTS);
	dnode_t *dn = (dnode_t *)mdn;
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();
	mzap_create_impl(dn, normflags, 0, tx);
	/* Add a key with long-name to trigger the TinyZAP upgrade path */
	static const char longkey[] =
	    "this_is_a_long_key_to_trigger_tiny_zap_upgrade_path";
	uint64_t v = 0;
	zap_add_by_dnode(dn, longkey, sizeof (uint64_t), 1, &v, tx);
	zap_remove_by_dnode(dn, longkey, tx);
	mock_tx_destroy((mock_dmu_tx_t *)tx);
	return (dn);
}

/* Create a fatzap backed by a mock dnode. */
static dnode_t *
mock_zap_create_norm_fatzap(int normflags)
{
	/*
	 * We can only create microzaps directly. They only take u64s as a
	 * value, so we add a u16 to trigger an upgrade to fatzap.
	 */
	dnode_t *dn = mock_zap_create_norm_microzap(normflags);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();
	uint16_t upgrade = 0;
	unit_ok(zap_add_by_dnode(dn, "_upgrade", sizeof (uint16_t), 1,
	    &upgrade, tx));
	unit_ok(zap_remove_by_dnode(dn, "_upgrade", tx));
	mock_tx_destroy((mock_dmu_tx_t *)tx);
	return (dn);
}

/* Shortcuts for ZAPs with no normalization flags set. */
#define	mock_zap_create_microzap()	mock_zap_create_norm_microzap(0)
#define	mock_zap_create_tinyzap()	mock_zap_create_norm_tinyzap(0)
#define	mock_zap_create_fatzap()	mock_zap_create_norm_fatzap(0)

static bool
mock_zap_is_microzap(dnode_t *dn)
{
	/* check block 0 has a microzap header */
	const void *blk = mock_dnode_block_data((mock_dnode_t *)dn, 0);
	return (rd64(blk, 0) == ZBT_MICRO);
}

static bool
mock_zap_is_tinyzap(dnode_t *dn)
{
	/* check block 0 has a microzap header and tinyzap flag set */
	const void *blk = mock_dnode_block_data((mock_dnode_t *)dn, 0);
	return (rd64(blk, 0) == ZBT_MICRO &&
	    MZAP_IS_TINYZAP((const mzap_phys_t *)blk));
}

static bool
mock_zap_is_fatzap(dnode_t *dn)
{
	/* check block 0 has a fatzap header */
	const void *blk = mock_dnode_block_data((mock_dnode_t *)dn, 0);
	return (rd64(blk, 0) == ZBT_HEADER && rd64(blk, 8) == ZAP_MAGIC);
}

static void
mock_zap_destroy(dnode_t *dn)
{
	mock_dnode_t *mdn = (mock_dnode_t *)dn;
	unit_eq(mock_dnode_refcount(mdn), 1);
	mock_dnode_destroy(mdn);
}

/* Create a ZAP of the type named in the given test params. */
static dnode_t *
mock_zap_create_norm_params(const MunitParameter params[], const char *key,
    int normflags)
{
	const char *type = munit_parameters_get(params, key);
	if (type == NULL)
		munit_error("mock_zap_create_params: missing type param");
	else if (strcmp(type, "micro") == 0)
		return (mock_zap_create_norm_microzap(normflags));
	else if (strcmp(type, "tiny") == 0)
		return (mock_zap_create_norm_tinyzap(normflags));
	else if (strcmp(type, "fat") == 0)
		return (mock_zap_create_norm_fatzap(normflags));
	else
		munit_errorf("mock_zap_create_params: invalid type '%s'", type);
	unit_unreachable();
}

/* Shortcuts for ZAPs with no normalization flags set. */
#define	mock_zap_create_params(p, k)	mock_zap_create_norm_params(p, k, 0)

/*
 * Confirm the stored ZAP is of the type named in the given test params. This
 * is useful for sanity checks within tests that a ZAP wasn't unexpectedly
 * upgraded during the test.
 */
static bool
mock_zap_is_params(dnode_t *dn, const MunitParameter params[],
    const char *key)
{
	const char *type = munit_parameters_get(params, key);
	if (type == NULL)
		munit_error("mock_zap_is_params: missing type param");
	else if (strcmp(type, "micro") == 0)
		return (mock_zap_is_microzap(dn));
	else if (strcmp(type, "tiny") == 0)
		return (mock_zap_is_tinyzap(dn));
	else if (strcmp(type, "fat") == 0)
		return (mock_zap_is_fatzap(dn));
	else
		munit_errorf("mock_zap_is_params: invalid type '%s'", type);
	unit_unreachable();
}

/* ========== */

/*
 * Sanity checks for mock ZAPs. Ensures that the mock_zap_create_* functions
 * really do create the right kind of ZAPs, since many of the tests need to
 * run against both kinds to confirm that they all work the same way.
 */
static MunitResult
test_mock_microzap_sanity(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	dnode_t *dn = mock_zap_create_microzap();
	unit_true(mock_zap_is_microzap(dn));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static MunitResult
test_mock_tinyzap_sanity(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	dnode_t *dn = mock_zap_create_tinyzap();
	unit_true(mock_zap_is_tinyzap(dn));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static MunitResult
test_mock_fatzap_sanity(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	dnode_t *dn = mock_zap_create_fatzap();
	unit_true(mock_zap_is_fatzap(dn));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/*
 * A simple add, lookup and remove test. Confirms basic operation. These are
 * tested together simply because all other tests rely on these primitives.
 */
static MunitResult
test_zap_basic(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Insert a few entries. */
	uint64_t val42 = 42;
	uint64_t val99 = 99;
	uint64_t val0  = 0;

	unit_ok(zap_add_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &val42, tx));
	unit_ok(zap_add_by_dnode(dn, "world",
	    sizeof (uint64_t), 1, &val99, tx));
	unit_ok(zap_add_by_dnode(dn, "zero",
	    sizeof (uint64_t), 1, &val0, tx));

	/* Lookup each entry. */
	uint64_t result = 0;
	unit_ok(zap_lookup_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &result));
	unit_eq(result, 42);

	unit_ok(zap_lookup_by_dnode(dn, "world",
	    sizeof (uint64_t), 1, &result));
	unit_eq(result, 99);

	unit_ok(zap_lookup_by_dnode(dn, "zero",
	    sizeof (uint64_t), 1, &result));
	unit_eq(result, 0);

	/* Non-existent key should return ENOENT. */
	unit_err(zap_lookup_by_dnode(dn, "nope",
	    sizeof (uint64_t), 1, &result), ENOENT);

	/* Removing an entry should make it impossible to look up. */
	unit_ok(zap_remove_by_dnode(dn, "world", tx));
	unit_err(zap_lookup_by_dnode(dn, "world",
	    sizeof (uint64_t), 1, &result), ENOENT);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/*
 * "Core" ZAP API tests. Covers the most basic functionality upon which
 * everything else is built.
 *
 * Note that to avoid microzap upgrade here, we only short keys and
 * single-uint64 values.
 */

/* zap_add: add new items. */
static MunitResult
test_zap_add(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* A key added can be found by that name. */
	uint64_t va = 1, var = 0;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &va, tx));
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &var));
	unit_eq(var, 1);

	/* Another key added can be found by that name. */
	uint64_t vb = 2, vbr = 0;
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &vb, tx));
	unit_ok(zap_lookup_by_dnode(dn, "b", sizeof (uint64_t), 1, &vbr));
	unit_eq(vbr, 2);

	/* The first key is still findable with the right value. */
	var = 0;
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &var));
	unit_eq(var, 1);

	/* Adding the key again fails. */
	unit_err(zap_add_by_dnode(dn, "a",
	    sizeof (uint64_t), 1, &va, tx), EEXIST);

	/* Adding the key with a different value still fails. */
	va = 2;
	unit_err(zap_add_by_dnode(dn, "a",
	    sizeof (uint64_t), 1, &va, tx), EEXIST);

	/* And is still findable with the original value. */
	var = 0;
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &var));
	unit_eq(var, 1);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_update: add new or replace existing items. */
static MunitResult
test_zap_update(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Update on a non-existent key inserts it. */
	uint64_t va = 1, var = 0;
	unit_ok(zap_update_by_dnode(dn, "a", sizeof (uint64_t), 1, &va, tx));
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &var));
	unit_eq(var, 1);

	/* Update on an existing key replaces it without error. */
	va = 2;
	unit_ok(zap_update_by_dnode(dn, "a", sizeof (uint64_t), 1, &va, tx));
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &var));
	unit_eq(var, 2);

	/* Count should still be 1 (no duplicate was created). */
	uint64_t count = 0;
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 1);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_remove: remove existing items. */
static MunitResult
test_zap_remove(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Removing a non-existing key fails. */
	unit_err(zap_remove_by_dnode(dn, "a", tx), ENOENT);

	/* Adding two keys. */
	uint64_t va = 1, vb = 2;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &va, tx));
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &vb, tx));

	/* Remove an existing key succeeds. */
	unit_ok(zap_remove_by_dnode(dn, "a", tx));

	/* After removing, looking up removed key fails. */
	uint64_t var = 0;
	unit_err(
	    zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &var), ENOENT);

	/* Looking up the other key succeeds, and has the correct value. */
	uint64_t vbr = 0;
	unit_ok(zap_lookup_by_dnode(dn, "b", sizeof (uint64_t), 1, &vbr));
	unit_eq(vbr, 2);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_count: number of entries, typically without lookup or traversal. */
static MunitResult
test_zap_count(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* A new ZAP has zero entries. */
	uint64_t count = 0;
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 0);

	/* Adding two keys bumps the count to 2. */
	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 2);

	/* Removing a key reduces the count. */
	unit_ok(zap_remove_by_dnode(dn, "a", tx));
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 1);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_contains: existence check without reading the value. */
static MunitResult
test_zap_contains(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_contains_by_dnode(dn, "a"));
	unit_err(zap_contains_by_dnode(dn, "b"), ENOENT);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_length: item metadata without reading the value. */
static MunitResult
test_zap_length(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* uint64: integer_size=8, num_integers=1. */
	uint64_t v = 42;
	unit_ok(zap_add_by_dnode(dn, "u64",
	    sizeof (uint64_t), 1, &v, tx));

	uint64_t isz = 0, nint = 0;
	unit_ok(zap_length_by_dnode(dn, "u64", &isz, &nint));
	unit_eq(isz, 8);
	unit_eq(nint, 1);

	/* Missing key returns ENOENT. */
	unit_err(zap_length_by_dnode(dn, "nope", &isz, &nint), ENOENT);

	/* Either output pointer may be NULL. */
	isz = 0; nint = 0;
	unit_ok(zap_length_by_dnode(dn, "u64", NULL, &nint));
	unit_ok(zap_length_by_dnode(dn, "u64", &isz, NULL));
	unit_eq(isz, 8);
	unit_eq(nint, 1);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_increment: add integer value to existing integer */
static MunitResult
test_zap_increment(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t r = 0;

	/* Increment a missing key creates it with that value. */
	unit_ok(zap_increment_by_dnode(dn, "a", 5, tx));
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &r));
	unit_eq(r, 5);

	/* Further increments accumulate. */
	unit_ok(zap_increment_by_dnode(dn, "a", 3, tx));
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &r));
	unit_eq(r, 8);

	/* Decrement works. */
	unit_ok(zap_increment_by_dnode(dn, "a", -2, tx));
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &r));
	unit_eq(r, 6);

	/* Zero delta leaves it unchanged. */
	r = 0;
	unit_ok(zap_increment_by_dnode(dn, "a", 0, tx));
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &r));
	unit_eq(r, 6);

	/* Decrementing to zero removes the entry. */
	unit_ok(zap_increment_by_dnode(dn, "a", -6, tx));
	unit_err(zap_lookup_by_dnode(dn, "a",
	    sizeof (uint64_t), 1, &r), ENOENT);

	/* Delta of zero is a no-op even for a missing key. */
	unit_ok(zap_increment_by_dnode(dn, "a", 0, tx));
	unit_err(zap_lookup_by_dnode(dn, "a",
	    sizeof (uint64_t), 1, &r), ENOENT);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/*
 * zap_add_int/zap_remove_int/zap_lookup_int: single uint64_t value,
 * stringified to form the key.
 */
static MunitResult
test_zap_int(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Add some ints. */
	unit_ok(zap_add_int_by_dnode(dn, 5, tx));
	unit_ok(zap_add_int_by_dnode(dn, 17, tx));

	/* Confirm they're there. */
	unit_ok(zap_lookup_int_by_dnode(dn, 17));
	unit_ok(zap_lookup_int_by_dnode(dn, 5));

	/* But not something we didn't add. */
	unit_err(zap_lookup_int_by_dnode(dn, 23), ENOENT);

	/* Adding something that already exists fails. */
	unit_err(zap_add_int_by_dnode(dn, 17, tx), EEXIST);

	/* Removing it works, and then it can't be found. */
	unit_ok(zap_remove_int_by_dnode(dn, 17, tx));
	unit_err(zap_lookup_int_by_dnode(dn, 17), ENOENT);

	/* Add it can be added back. */
	unit_ok(zap_add_int_by_dnode(dn, 17, tx));
	unit_ok(zap_lookup_int_by_dnode(dn, 17));

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_*_int_key: like zap_*_int, but with separate value. */
static MunitResult
test_zap_int_keys(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Add some ints. */
	unit_ok(zap_add_int_key_by_dnode(dn, 5, 17, tx));
	unit_ok(zap_add_int_key_by_dnode(dn, 23, 35, tx));

	/* Confirm they're there. */
	uint64_t r = 0;
	unit_ok(zap_lookup_int_key_by_dnode(dn, 5, &r));
	unit_eq(r, 17);
	unit_ok(zap_lookup_int_key_by_dnode(dn, 23, &r));
	unit_eq(r, 35);

	/* But not something we didn't add. */
	unit_err(zap_lookup_int_key_by_dnode(dn, 79, &r), ENOENT);

	/* Adding something that already exists fails. */
	unit_err(zap_add_int_key_by_dnode(dn, 23, 51, tx), EEXIST);

	/* Updating it works though. */
	unit_ok(zap_update_int_key_by_dnode(dn, 23, 51, tx));

	/* Removing it works, and then it can't be found. */
	unit_ok(zap_remove_int_by_dnode(dn, 23, tx));
	unit_err(zap_lookup_int_key_by_dnode(dn, 23, &r), ENOENT);

	/* Add it can be added back. */
	unit_ok(zap_add_int_key_by_dnode(dn, 23, 11, tx));
	unit_ok(zap_lookup_int_key_by_dnode(dn, 23, &r));
	unit_eq(r, 11);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/*
 * Separate stats tests for each ZAP type, since they are about internals and
 * so can and will produce different results.
 */

static MunitResult
test_microzap_stats(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	dnode_t *dn = mock_zap_create_microzap();
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	zap_stats_t zs;
	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_get_stats_by_dnode(dn, &zs));

	/* We added two entries. */
	unit_eq(zs.zs_num_entries, 2);

	/* MicroZAP is always a single block. */
	unit_eq(zs.zs_num_blocks, 1);

	/* Blocksize matches what we passed to mock_dnode_create(). */
	unit_eq(zs.zs_blocksize, 512);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_microzap(dn));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static MunitResult
test_tinyzap_stats(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	dnode_t *dn = mock_zap_create_tinyzap();
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	zap_stats_t zs;
	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_get_stats_by_dnode(dn, &zs));

	/* We added two entries. */
	unit_eq(zs.zs_num_entries, 2);

	/* TinyZAP is always a single block. */
	unit_eq(zs.zs_num_blocks, 1);

	/* Blocksize matches what we passed to mock_dnode_create(). */
	unit_eq(zs.zs_blocksize, 4096);

	/* True, this is TinyZAP. */
	unit_true(zs.zs_is_tinyzap);

	/* 1 x uint64 */
	unit_eq(zs.zs_tinyzap_stride, 8);

	/* smallest chunk for stride=8 */
	unit_eq(zs.zs_tinyzap_chunk, 128);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_tinyzap(dn));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static MunitResult
test_fatzap_stats(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	dnode_t *dn = mock_zap_create_fatzap();
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	zap_stats_t zs;
	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_get_stats_by_dnode(dn, &zs));

	/* We added two entries. */
	unit_eq(zs.zs_num_entries, 2);

	/* One header block, one leaf block. */
	unit_eq(zs.zs_num_blocks, 2);

	/* FatZAP block size set by tuneable. */
	unit_eq(zs.zs_blocksize, 1 << fzap_default_block_shift);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_fatzap(dn));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/* TinyZAP-specific behaviour tests. */

/*
 * Basic test to cover microzap to tinyzap encoding. Promote a non-empty
 * MicroZAP (has short-name entries already) with a longname add.
 */
static MunitResult
test_tinyzap_reencode(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	/* 4096-byte block needed for re-encode headroom */
	mock_dnode_t *mdn = mock_dnode_create(4096, DMU_OT_DIRECTORY_CONTENTS);
	dnode_t *dn = (dnode_t *)mdn;
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();
	mzap_create_impl(dn, 0, 0, tx);

	/* Pre-populate with short-name MicroZAP entries */
	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &v, tx));
	unit_true(mock_zap_is_microzap(dn));

	/* Long-name add triggers tzap_reencode_micro_to_tiny */
	static const char longkey[] =
	    "this_is_a_long_key_to_trigger_tiny_zap_upgrade_path";
	unit_ok(zap_add_by_dnode(dn, longkey, sizeof (uint64_t), 1, &v, tx));

	/* ZAP must now be TinyZAP, all three entries preserved */
	unit_true(mock_zap_is_tinyzap(dn));
	uint64_t r = 0;
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &r));
	unit_ok(zap_lookup_by_dnode(dn, "b", sizeof (uint64_t), 1, &r));
	unit_ok(zap_lookup_by_dnode(dn, longkey, sizeof (uint64_t), 1, &r));

	uint64_t count = 0;
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 3);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	mock_zap_destroy(dn);
	return (MUNIT_OK);
}

/*
 * Test to cover the TinyZAP chunk upgrade path.
 * Start with a small chunk and add a key that doesn't fit, which
 * should trigger an upgrade to a larger chunk size.
 */
static MunitResult
test_tinyzap_chunk_upgrade(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	/* stride=8, chunk=128 */
	dnode_t *dn = mock_zap_create_tinyzap();
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Verify starting geometry */
	zap_stats_t zs;
	unit_ok(zap_get_stats_by_dnode(dn, &zs));
	unit_eq(zs.zs_tinyzap_chunk, 128);

	/*
	 * Key that exceeds TZAP_NAME_LEN(128, 8) = 128-8-4-1 = 115 chars,
	 * but fits TZAP_NAME_LEN(256, 8) = 256-8-4-1 = 243 chars.
	 * Use 120-char key.
	 */
	char longkey[121];
	memset(longkey, 'x', 120);
	longkey[120] = '\0';

	uint64_t v = 42;
	unit_ok(zap_add_by_dnode(dn, longkey, sizeof (uint64_t), 1, &v, tx));

	/* Chunk must have grown to 256 */
	unit_ok(zap_get_stats_by_dnode(dn, &zs));
	unit_eq(zs.zs_tinyzap_chunk, 256);
	unit_true(mock_zap_is_tinyzap(dn));

	/* Value must be readable back */
	uint64_t r = 0;
	unit_ok(zap_lookup_by_dnode(dn, longkey, sizeof (uint64_t), 1, &r));
	unit_eq(r, 42);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	mock_zap_destroy(dn);
	return (MUNIT_OK);
}

/*
 * Test to cover TinyZAP to FatZAP upgrade path by forcing stride mismatch.
 * Check if the entries are preserved and the ZAP is upgraded to FatZAP.
 */
static MunitResult
test_tinyzap_to_fatzap(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	dnode_t *dn = mock_zap_create_tinyzap(); /* stamped stride=8 */
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));

	/*
	 * Adding num_integers=2 (stride=16) mismatches the stamped stride=8,
	 * triggering mzap_upgrade() -> tzap_upgrade_entries() -> FatZAP.
	 */
	uint64_t val2[2] = { 10, 20 };
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 2, val2, tx));

	unit_true(mock_zap_is_fatzap(dn));

	/* Both entries readable via FatZAP */
	uint64_t r = 0;
	unit_ok(zap_lookup_by_dnode(dn, "a", sizeof (uint64_t), 1, &r));
	unit_eq(r, 1);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	mock_zap_destroy(dn);
	return (MUNIT_OK);
}

/* Test to cover TinyZAP lookup errors */
static MunitResult
test_tinyzap_lookup_errors(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	dnode_t *dn = mock_zap_create_tinyzap();
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t v = 99;
	unit_ok(zap_add_by_dnode(dn, "k", sizeof (uint64_t), 1, &v, tx));

	/* Wrong integer_size -> EINVAL */
	uint32_t buf32 = 0;
	unit_err(zap_lookup_by_dnode(dn, "k",
	    sizeof (uint32_t), 1, &buf32), EINVAL);

	/* num_integers too small -> EOVERFLOW */
	/* stride=8 means 1 uint64 stored, requesting 0 */
	uint64_t buf64 = 0;
	unit_err(zap_lookup_by_dnode(dn, "k",
	    sizeof (uint64_t), 0, &buf64), EOVERFLOW);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_tinyzap(dn));
	mock_zap_destroy(dn);
	return (MUNIT_OK);
}

/*
 * TinyZAP cursor with stride=16 (num_integers=2): confirms tzap_cursor_fill
 * sets za_num_integers correctly for multi-integer entries.
 */
static MunitResult
test_tinyzap_cursor_multi_int(const MunitParameter params[], void *data)
{
	(void) params; (void) data;

	mock_dnode_t *mdn = mock_dnode_create(512, DMU_OT_DIRECTORY_CONTENTS);
	dnode_t *dn = (dnode_t *)mdn;
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();
	mzap_create_impl(dn, 0, 0, tx);

	/* stride=16: promotes to TinyZAP with num_integers=2 */
	uint64_t val[2] = { 10, 20 };
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 2, val, tx));
	unit_true(mock_zap_is_tinyzap(dn));

	zap_cursor_t zc;
	zap_attribute_t *za = zap_attribute_alloc();
	unit_ok(zap_cursor_init_by_dnode(&zc, dn));
	unit_ok(zap_cursor_retrieve(&zc, za));

	unit_eq(za->za_integer_length, sizeof (uint64_t));
	unit_eq(za->za_num_integers, 2);
	unit_eq(za->za_first_integer, 10);

	zap_attribute_free(za);
	zap_cursor_fini(&zc);
	mock_tx_destroy((mock_dmu_tx_t *)tx);
	mock_zap_destroy(dn);
	return (MUNIT_OK);
}

/* ========== */

/*
 * Corrupt leaf blocks. A fatzap leaf with out-of-range chunk indices or cyclic
 * chains must be rejected with EIO when it is read from disk.
 */

#define	LEAF_NENTRIES	(8)

/*
 * Copy a fatzap's blocks to a new dnode and destroy the old one. The new blocks
 * have no dbuf user attached, as if they had just been read from disk.
 */
static dnode_t *
mock_zap_reload(dnode_t *dn)
{
	mock_dnode_t *mdn = (mock_dnode_t *)dn;
	size_t nblocks = mock_dnode_block_count(mdn);
	dmu_buf_t *db, *ndb;

	unit_ok(dmu_buf_hold_by_dnode(dn, 0, FTAG, &db, 0));
	size_t blksize = db->db_size;
	dmu_buf_rele(db, FTAG);

	dnode_t *ndn = (dnode_t *)mock_dnode_create(blksize, DMU_OTN_ZAP_DATA);
	for (size_t i = 0; i < nblocks; i++) {
		unit_ok(dmu_buf_hold_by_dnode(dn, i * blksize, FTAG, &db, 0));
		unit_ok(dmu_buf_hold_by_dnode(ndn, i * blksize, FTAG, &ndb, 0));
		memcpy(ndb->db_data, db->db_data, blksize);
		dmu_buf_rele(ndb, FTAG);
		dmu_buf_rele(db, FTAG);
	}

	mock_zap_destroy(dn);
	return (ndn);
}

/* Corrupt the leaf as specified by "how". */
static void
damage_leaf(dmu_buf_t *db, const char *how)
{
	zap_leaf_t l = { .l_bs = highbit64(db->db_size) - 1, .l_dbuf = db };
	zap_leaf_phys_t *lp = zap_leaf_phys(&l);
	uint16_t nchunks = ZAP_LEAF_NUMCHUNKS(&l);

	/* Find a non-empty hash bucket and its first entry. */
	uint_t h = 0;
	while (lp->l_hash[h] == 0xffff)
		h++;
	unit_lt(h, ZAP_LEAF_HASH_NUMENTRIES(&l));
	uint16_t chunk = lp->l_hash[h];
	struct zap_leaf_entry *le = ZAP_LEAF_ENTRY(&l, chunk);
	struct zap_leaf_array *name =
	    &ZAP_LEAF_CHUNK(&l, le->le_name_chunk).l_array;
	struct zap_leaf_free *zlf =
	    &ZAP_LEAF_CHUNK(&l, lp->l_hdr.lh_freelist).l_free;

	if (strcmp(how, "none") == 0)
		return;
	else if (strcmp(how, "leak") == 0) {
		/* An orphaned free chunk is not corruption. */
		lp->l_hdr.lh_freelist = zlf->lf_next;
		lp->l_hdr.lh_nfree--;
	} else if (strcmp(how, "hash_range") == 0)
		lp->l_hash[h] = nchunks;
	else if (strcmp(how, "hash_free") == 0)
		lp->l_hash[h] = lp->l_hdr.lh_freelist;
	else if (strcmp(how, "entry_range") == 0)
		le->le_next = nchunks;
	else if (strcmp(how, "entry_loop") == 0)
		le->le_next = chunk;
	else if (strcmp(how, "entry_unlinked") == 0) {
		/* zap_leaf_split() would still find this entry. */
		lp->l_hash[h] = le->le_next;
		le->le_name_chunk = nchunks;
	} else if (strcmp(how, "name_range") == 0)
		le->le_name_chunk = nchunks;
	else if (strcmp(how, "name_next_range") == 0)
		name->la_next = nchunks;
	else if (strcmp(how, "name_loop") == 0)
		name->la_next = le->le_name_chunk;
	else if (strcmp(how, "name_short") == 0)
		le->le_name_numints += ZAP_LEAF_ARRAY_BYTES;
	else if (strcmp(how, "name_shared") == 0)
		le->le_name_chunk = le->le_value_chunk;
	else if (strcmp(how, "value_range") == 0)
		le->le_value_chunk = nchunks;
	else if (strcmp(how, "value_end") == 0)
		le->le_value_chunk = 0xffff;
	else if (strcmp(how, "value_intlen") == 0)
		le->le_value_intlen = 3;
	else if (strcmp(how, "free_range") == 0)
		zlf->lf_next = nchunks;
	else if (strcmp(how, "free_loop") == 0)
		zlf->lf_next = lp->l_hdr.lh_freelist;
	else if (strcmp(how, "free_short") == 0)
		zlf->lf_next = 0xffff;
	else
		munit_errorf("damage_leaf: unknown damage '%s'", how);
}

static MunitResult
test_fatzap_damaged_leaf(const MunitParameter params[], void *data)
{
	(void) data;
	const char *how = munit_parameters_get(params, "damage");
	boolean_t good = strcmp(how, "none") == 0 || strcmp(how, "leak") == 0;
	int want = good ? 0 : EIO;

	dnode_t *dn = mock_zap_create_fatzap();
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();
	for (uint64_t i = 0; i < LEAF_NENTRIES; i++) {
		char name[8];
		(void) snprintf(name, sizeof (name), "key%d", (int)i);
		unit_ok(zap_add_by_dnode(dn, name, sizeof (uint64_t), 1, &i,
		    tx));
	}

	/* Block 0 is the header, and block 1 the only leaf. */
	dn = mock_zap_reload(dn);
	unit_eq(mock_dnode_block_count((mock_dnode_t *)dn), 2);
	dmu_buf_t *db;
	unit_ok(dmu_buf_hold_by_dnode(dn, 1 << fzap_default_block_shift, FTAG,
	    &db, 0));
	damage_leaf(db, how);
	dmu_buf_rele(db, FTAG);

	/* Every operation needs the leaf, so all of them must fail. */
	uint64_t v = 0, isz, nint;
	unit_err(zap_lookup_by_dnode(dn, "key3", sizeof (uint64_t), 1, &v),
	    want);
	unit_err(zap_length_by_dnode(dn, "key3", &isz, &nint), want);
	unit_err(zap_update_by_dnode(dn, "key3", sizeof (uint64_t), 1, &v, tx),
	    want);
	unit_err(zap_add_by_dnode(dn, "new", sizeof (uint64_t), 1, &v, tx),
	    want);
	unit_err(zap_remove_by_dnode(dn, "key3", tx), want);

	zap_cursor_t zc;
	zap_attribute_t *za = zap_attribute_alloc();
	uint64_t count = 0;
	int err;
	zap_cursor_init_by_dnode(&zc, dn);
	while ((err = zap_cursor_retrieve(&zc, za)) == 0) {
		count++;
		zap_cursor_advance(&zc);
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	unit_err(err, good ? ENOENT : EIO);
	unit_eq(count, good ? LEAF_NENTRIES : 0);

	/* zap_get_stats() skips unreadable leaves. */
	zap_stats_t zs;
	unit_ok(zap_get_stats_by_dnode(dn, &zs));

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static const MunitParameterEnum leaf_damage_params[] = {
	UNIT_PARAM("damage", "none", "leak", "hash_range", "hash_free",
	    "entry_range", "entry_loop", "entry_unlinked", "name_range",
	    "name_next_range", "name_loop", "name_short", "name_shared",
	    "value_range", "value_end", "value_intlen", "free_range",
	    "free_loop", "free_short"),
	{ 0 },
};

/* ========== */

/* Cursor tests. */

/*
 * Basic cursor test. Add a bunch of keys+values to a ZAP, read them back
 * via cursor, confirm they're all there and nothing else is.
 */
static MunitResult
test_cursor(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* For each ASCII letter as key, add a unique value to the ZAP. */
	for (int i = 0; i < 26; i++) {
		char c = (char)i + 'a';
		char k[2] = { c, '\0' };
		uint64_t v = (uint64_t)c * 11;
		unit_ok(zap_add_by_dnode(dn, k, sizeof (uint64_t), 1, &v, tx));
	}

	/* Sanity check; confirm they're all there by count. */
	uint64_t count = 0;
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 26);

	zap_cursor_t zc;
	zap_attribute_t *za = zap_attribute_alloc();

	unit_ok(zap_cursor_init_by_dnode(&zc, dn));

	/*
	 * Cursors don't guarantee an order, so we run over them all,
	 * confirm the key matches the value, and then set a bit for each
	 * one we've seen. By the end, we should have seen them all.
	 */
	uint64_t seen = 0;
	for (int i = 0; i < 26; i++) {
		unit_ok(zap_cursor_retrieve(&zc, za));

		/* Confirm attribute has the right details for the value. */
		unit_eq(za->za_integer_length, sizeof (uint64_t));
		unit_eq(za->za_num_integers, 1);

		/*
		 * And the right key in za_name. Note that we don't check
		 * za_name_len, which is the length of a buffer that can
		 * definitely hold the key, not the key length itself.
		 */
		char c = za->za_name[0];
		unit_true(c >= 'a' && c <= 'z');
		unit_zero(za->za_name[1]);

		/* Check the value in the attribute. */
		uint64_t v = (uint64_t)c * 11;
		unit_eq(za->za_first_integer, v);

		/*
		 * Also do a direct lookup and confirm the value matches
		 * the value from the attribute.
		 */
		char k[2] = { c, '\0' };
		uint64_t result = 0;
		unit_ok(zap_lookup_by_dnode(dn, k,
		    sizeof (uint64_t), 1, &result));
		unit_eq(result, v);

		/* This one is good, set the bit to remember this fact. */
		seen |= 1 << (c-'a');

		zap_cursor_advance(&zc);
	}

	/* There should be no more keys in the ZAP. */
	unit_err(zap_cursor_retrieve(&zc, za), ENOENT);

	/* Bits 0-25 should be set if we've seen them all. */
	unit_eq(seen, (1 << 26) - 1);

	zap_attribute_free(za);
	zap_cursor_fini(&zc);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * Cursor serialize test. Add a bunch of items, use the cursor to read half of
 * them back, then serialize the cursor. Reload the cursor from the serialized
 * state and confirm that we pick up where we left off. Then do it again to
 * ensure it doesn't rely on any internal state.
 */
static MunitResult
test_cursor_serialize(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* For each ASCII letter as key, add a unique value to the ZAP. */
	for (int i = 0; i < 26; i++) {
		char c = (char)i + 'a';
		char k[2] = { c, '\0' };
		uint64_t v = (uint64_t)c * 11;
		unit_ok(zap_add_by_dnode(dn, k, sizeof (uint64_t), 1, &v, tx));
	}

	/* Sanity check; confirm they're all there by count. */
	uint64_t count = 0;
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 26);

	/*
	 * Like test_cursor above, we'll walk over the ZAP and set bits
	 * for each key we see.
	 */
	zap_cursor_t zc;
	zap_attribute_t *za = zap_attribute_alloc();
	uint64_t seen = 0;

	unit_ok(zap_cursor_init_by_dnode(&zc, dn));
	for (int i = 0; i < 13; i++) {
		unit_ok(zap_cursor_retrieve(&zc, za));

		char c = za->za_name[0];
		unit_true(c >= 'a' && c <= 'z');

		/* This one is good, set the bit to remember this fact. */
		seen |= 1 << (c-'a');

		zap_cursor_advance(&zc);
	}

	/* Serialise the and terminate the cursor. */
	uint64_t cookie = zap_cursor_serialize(&zc);
	zap_cursor_fini(&zc);

	/*
	 * Record the bits we saw in the first iteration; we'll use this
	 * when we reload the cursor a second time below.
	 */
	uint64_t orig_seen = seen;

	/* Reinitialise the cursor from the cookie. */
	unit_ok(zap_cursor_init_serialized_by_dnode(&zc, dn, cookie));

	/* Loop over the remaining entries and track them. */
	for (int i = 0; i < 13; i++) {
		unit_ok(zap_cursor_retrieve(&zc, za));

		char c = za->za_name[0];
		unit_true(c >= 'a' && c <= 'z');

		/* This one is good, set the bit to remember this fact. */
		seen |= 1 << (c-'a');

		zap_cursor_advance(&zc);
	}

	/* There should be no more keys in the ZAP. */
	unit_err(zap_cursor_retrieve(&zc, za), ENOENT);

	/* Bits 0-25 should be set if we've seen them all. */
	unit_eq(seen, (1 << 26) - 1);

	/* Cursor done. */
	zap_cursor_fini(&zc);

	/*
	 * Restore the seen state to before when we reinitialised the saved
	 * cursor.
	 */
	seen = orig_seen;

	/*
	 * Do it all again a second time. This is making sure that the saved
	 * cursor is usable even after the its been "used".
	 */
	unit_ok(zap_cursor_init_serialized_by_dnode(&zc, dn, cookie));
	for (int i = 0; i < 13; i++) {
		unit_ok(zap_cursor_retrieve(&zc, za));

		char c = za->za_name[0];
		unit_true(c >= 'a' && c <= 'z');

		seen |= 1 << (c-'a');

		zap_cursor_advance(&zc);
	}

	unit_err(zap_cursor_retrieve(&zc, za), ENOENT);
	unit_eq(seen, (1 << 26) - 1);

	zap_attribute_free(za);
	zap_cursor_fini(&zc);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * The following tests confirm that the cursor is properly cleaning up dnode
 * holds taken (or not) across the lifetime of the cursor. The test is not
 * about how or when it takes holds, only that the dnode refcount is the
 * same before zap_cursor_init() as after zap_cursor_fini().
 */
static MunitResult
test_cursor_release_unused(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");

	uint64_t refcount = mock_dnode_refcount((mock_dnode_t *)dn);

	zap_cursor_t zc;
	unit_ok(zap_cursor_init_by_dnode(&zc, dn));
	zap_cursor_fini(&zc);

	unit_eq(refcount, mock_dnode_refcount((mock_dnode_t *)dn));

	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static MunitResult
test_cursor_release_advance(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");

	uint64_t refcount = mock_dnode_refcount((mock_dnode_t *)dn);

	zap_cursor_t zc;
	unit_ok(zap_cursor_init_by_dnode(&zc, dn));
	zap_cursor_advance(&zc);
	zap_cursor_fini(&zc);

	unit_eq(refcount, mock_dnode_refcount((mock_dnode_t *)dn));

	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static MunitResult
test_cursor_release_empty(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");

	uint64_t refcount = mock_dnode_refcount((mock_dnode_t *)dn);

	zap_cursor_t zc;
	zap_attribute_t *za = zap_attribute_alloc();

	unit_ok(zap_cursor_init_by_dnode(&zc, dn));
	unit_err(zap_cursor_retrieve(&zc, za), ENOENT);

	zap_attribute_free(za);
	zap_cursor_fini(&zc);

	unit_eq(refcount, mock_dnode_refcount((mock_dnode_t *)dn));

	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

static MunitResult
test_cursor_release_one(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "a", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_add_by_dnode(dn, "b", sizeof (uint64_t), 1, &v, tx));

	uint64_t refcount = mock_dnode_refcount((mock_dnode_t *)dn);

	zap_cursor_t zc;
	zap_attribute_t *za = zap_attribute_alloc();

	unit_ok(zap_cursor_init_by_dnode(&zc, dn));
	unit_ok(zap_cursor_retrieve(&zc, za));

	zap_attribute_free(za);
	zap_cursor_fini(&zc);

	unit_eq(refcount, mock_dnode_refcount((mock_dnode_t *)dn));

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/* zap_value_search: find key with given uint64 value. */
static MunitResult
test_zap_value_search(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Add some items. */
	uint64_t v1 = 1, v2 = 2, v3 = 3;
	unit_ok(zap_add_by_dnode(dn, "one", sizeof (uint64_t), 1, &v1, tx));
	unit_ok(zap_add_by_dnode(dn, "two", sizeof (uint64_t), 1, &v2, tx));
	unit_ok(zap_add_by_dnode(dn, "three", sizeof (uint64_t), 1, &v3, tx));

	char name[ZAP_MAXNAMELEN];

	/* Find one of them. */
	unit_ok(zap_value_search_by_dnode(dn, 2, 0, name, sizeof (name)));
	unit_str_eq(name, "two");

	/* Nonexistent value. */
	unit_err(zap_value_search_by_dnode(dn, 10, 0,
	    name, sizeof (name)), ENOENT);

	/* Buffer too small for the key. */
	unit_err(zap_value_search_by_dnode(dn, 3, 0, name, 2), ENAMETOOLONG);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_value_search: value masks */
static MunitResult
test_zap_value_search_mask(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn = mock_zap_create_params(params, "type");
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/*
	 * Add a set of values. These all have the same bottom 16 bits, with
	 * different upper 48 bits, segmented so we can mask them in different
	 * and interesting ways.
	 */
	uint64_t v1 = 0x000000000000f0f0ull;
	uint64_t v2 = 0x00000000fffff0f0ull;
	uint64_t v3 = 0x0000ffff0000f0f0ull;
	uint64_t v4 = 0xffff00000000f0f0ull;

	/*
	 * Generate four random keys. We do this because zap_value_search() is
	 * implemented with a simple cursor walk, so will always return the
	 * first match in hash order, which with fixed keys will always give
	 * exactly the same results. Using random keys ensures the test values
	 * are encountered in different orders between test runs, giving us
	 * better coverage when there are multiple matches.
	 */

	char k1[9], k2[9], k3[9], k4[9];
	unit_rand_str(k1, sizeof (k1));
	unit_rand_str(k2, sizeof (k2));
	unit_rand_str(k3, sizeof (k3));
	unit_rand_str(k4, sizeof (k4));

	unit_ok(zap_add_by_dnode(dn, k1, sizeof (uint64_t), 1, &v1, tx));
	unit_ok(zap_add_by_dnode(dn, k2, sizeof (uint64_t), 1, &v2, tx));
	unit_ok(zap_add_by_dnode(dn, k3, sizeof (uint64_t), 1, &v3, tx));
	unit_ok(zap_add_by_dnode(dn, k4, sizeof (uint64_t), 1, &v4, tx));

	char name[ZAP_MAXNAMELEN];

	/* 0 mask is equivalent to all bits set in mask ie exact match. */
	unit_ok(zap_value_search_by_dnode(dn,
	    0xf0f0, 0, name, sizeof (name)));
	unit_str_eq(name, k1);
	unit_ok(zap_value_search_by_dnode(dn,
	    0xf0f0, 0xffffffffffffffffull, name, sizeof (name)));
	unit_str_eq(name, k1);

	/* Low 16 bits could match any. */
	unit_ok(zap_value_search_by_dnode(dn,
	    0xf0f0, 0xffff, name, sizeof (name)));

	/* Low 32 bits, 3/1 matches. */
	unit_ok(zap_value_search_by_dnode(dn,
	    0x0000f0f0, 0xffffffff, name, sizeof (name)));
	unit_true(strcmp(name, k1) == 0 || strcmp(name, k3) == 0 ||
	    strcmp(name, k4) == 0);
	unit_ok(zap_value_search_by_dnode(dn,
	    0xfffff0f0, 0xffffffff, name, sizeof (name)));
	unit_str_eq(name, k2);

	/* Low 48 bits, 2/1/1 matches */
	unit_ok(zap_value_search_by_dnode(dn,
	    0x00000000f0f0ull, 0xffffffffffffull, name, sizeof (name)));
	unit_true(strcmp(name, k1) == 0 || strcmp(name, k4) == 0);
	unit_ok(zap_value_search_by_dnode(dn,
	    0x0000fffff0f0ull, 0xffffffffffffull, name, sizeof (name)));
	unit_str_eq(name, k2);
	unit_ok(zap_value_search_by_dnode(dn,
	    0xffff0000f0f0ull, 0xffffffffffffull, name, sizeof (name)));
	unit_str_eq(name, k3);

	/* Value doesn't exist directly, but matches when mask applied. */
	unit_ok(zap_value_search_by_dnode(dn,
	    0xffffffff, 0xffff0000, name, sizeof (name)));
	unit_str_eq(name, k2);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/* Key case normalization. */

/*
 * A TOUPPER ZAP hashes and matches keys by their uppercase form, ie a
 * case-insensitive match.
 */
static MunitResult
test_norm_toupper(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_TOUPPER);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t val = 42;
	unit_ok(zap_add_by_dnode(dn, "Hello",
	    sizeof (uint64_t), 1, &val, tx));

	/* MT_NORMALIZE finds any casing. */
	uint64_t result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, "HELLO",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, "HeLlO",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	/* Exact lookup finds the stored form. */
	result = 0;
	unit_ok(zap_lookup_by_dnode(dn, "Hello",
	    sizeof (uint64_t), 1, &result));
	unit_eq(result, 42);

	/* Exact lookup misses other casings. */
	unit_err(zap_lookup_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &result), ENOENT);
	unit_err(zap_lookup_by_dnode(dn, "HeLlO",
	    sizeof (uint64_t), 1, &result), ENOENT);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * MT_MATCH_CASE forces an exact-case match on a normalizing (TOUPPER) ZAP.
 */
static MunitResult
test_norm_match_case(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_TOUPPER);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t val = 42;
	unit_ok(zap_add_by_dnode(dn, "Hello",
	    sizeof (uint64_t), 1, &val, tx));

	/* MT_NORMALIZE alone matches any casing. */
	uint64_t result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	/* Adding MT_MATCH_CASE rejects a case variant name. */
	unit_err(zap_lookup_norm_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE | MT_MATCH_CASE,
	    NULL, 0, NULL), ENOENT);

	/* The exact-case name still matches under MT_MATCH_CASE. */
	result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, "Hello",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE | MT_MATCH_CASE,
	    NULL, 0, NULL));
	unit_eq(result, 42);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * NFC: canonical decomposition + canonical recomposition.
 *
 * NFC-normalized keys are stored in their original encoding but match but
 * match by canonical composed form.
 */
static MunitResult
test_norm_nfc(const MunitParameter params[], void *data)
{
	(void) data;

	/*
	 * "café" in NFC: "caf\xc3\xa9"  (U+00E9, e-acute precomposed)
	 * "café" in NFD: "cafe\xcc\x81" (U+0065 + U+0301, e + combining acute)
	 */
	static const char nfc_key[] = "caf\xc3\xa9";
	static const char nfd_key[] = "cafe\xcc\x81";

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_NFC);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Insert the NFD form. */
	uint64_t val = 42;
	unit_ok(zap_add_by_dnode(dn, nfd_key, sizeof (uint64_t), 1, &val, tx));

	/* Normalized lookup with NFC form finds it. */
	uint64_t result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, nfc_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	/* Normalized lookup with NFD form also finds it. */
	result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, nfd_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * NFD: canonical decomposition without recomposition.
 *
 * NFD and NFC define the same canonical equivalence class, so this test uses
 * the same pair as test_norm_nfc (NFC) and would pass under NFC too. Together
 * the two tests verify the flags are independently wired.
 */
static MunitResult
test_norm_nfd(const MunitParameter params[], void *data)
{
	(void) data;

	/*
	 * "café" in NFC: "caf\xc3\xa9"  (U+00E9, e-acute precomposed)
	 * "café" in NFD: "cafe\xcc\x81" (U+0065 + U+0301, e + combining acute)
	 */
	static const char nfc_key[] = "caf\xc3\xa9";
	static const char nfd_key[] = "cafe\xcc\x81";

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_NFD);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Insert the NFC form. */
	uint64_t val = 42;
	unit_ok(zap_add_by_dnode(dn, nfc_key, sizeof (uint64_t), 1, &val, tx));

	/* Normalized lookup with NFC form finds it. */
	uint64_t result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, nfc_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	/* Normalized lookup with NFD form also finds it. */
	result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, nfd_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * NFKC: compatibility decomposition + canonical recomposition.
 *
 * Compatibility characters (e.g. the fi ligature U+FB01 ~~ "fi") are only
 * recognised as equivalent under the K forms (NFKC/NFKD). They are NOT
 * folded by NFC, NFD, or TOUPPER — so this pair is wrong under all of those.
 */
static MunitResult
test_norm_nfkc(const MunitParameter params[], void *data)
{
	(void) data;

	/*
	 * "ﬁle": fi ligature (U+FB01 = \xef\xac\x81) + "le".
	 * Normalizes to plain "file".
	 */
	static const char ligature_key[] = "\xef\xac\x81le";
	static const char plain_key[] = "file";

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_NFKC);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Insert the ligature. */
	uint64_t val = 42;
	unit_ok(zap_add_by_dnode(dn, ligature_key,
	    sizeof (uint64_t), 1, &val, tx));

	/* NFKC lookup with the plain form finds it. */
	uint64_t result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, plain_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	/* NFKC lookup with the ligature also finds it */
	result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, ligature_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * NFKD: compatibility decomposition without recomposition.
 *
 * NFKC and NFKD define the same compatibility equivalence class, so this test
 * uses the same pair as test_norm_nfkc. Together they verify the flags are
 * independently wired.
 */
static MunitResult
test_norm_nfkd(const MunitParameter params[], void *data)
{
	(void) data;

	/*
	 * "ﬁle": fi ligature (U+FB01 = \xef\xac\x81) + "le".
	 * Normalizes to plain "file".
	 */
	static const char ligature_key[] = "\xef\xac\x81le";
	static const char plain_key[] = "file";

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_NFKD);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Insert the plain form. */
	uint64_t val = 42;
	unit_ok(zap_add_by_dnode(dn, plain_key,
	    sizeof (uint64_t), 1, &val, tx));

	/* NFKD lookup with the ligature finds it. */
	uint64_t result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, ligature_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	/* NFKD lookup with plain form also finds it. */
	result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, plain_key,
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, NULL));
	unit_eq(result, 42);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/*
 * A ZAP does not enforce normalization uniqueness on insert - two keys that
 * normalize to the same form can coexist. A normalized lookup detects the
 * conflict and flags it for the caller on request.
 */
static MunitResult
test_norm_conflict(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_TOUPPER);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Insert two distinct keys that normalize to the same form. */
	uint64_t v1 = 1, v2 = 2;
	unit_ok(zap_add_by_dnode(dn, "Hello", sizeof (uint64_t), 1, &v1, tx));
	unit_ok(zap_add_by_dnode(dn, "hello", sizeof (uint64_t), 1, &v2, tx));

	/* Confirm both stored. */
	uint64_t count = 0;
	unit_ok(zap_count_by_dnode(dn, &count));
	unit_eq(count, 2);

	/*
	 * Three different normalized lookups all return the first match for
	 * the normalized form, but signal that a normalization conflict
	 * occurred.
	 */
	uint64_t result = 0;
	boolean_t conflict = B_FALSE;
	unit_ok(zap_lookup_norm_by_dnode(dn, "Hello",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, &conflict));
	unit_true(conflict);
	unit_eq(result, 1);

	result = 0;
	conflict = B_FALSE;
	unit_ok(zap_lookup_norm_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, &conflict));
	unit_true(conflict);
	unit_eq(result, 1);

	result = 0;
	conflict = B_FALSE;
	unit_ok(zap_lookup_norm_by_dnode(dn, "HELLO",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE, NULL, 0, &conflict));
	unit_true(conflict);
	unit_eq(result, 1);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* A normalized lookup can return the original name form on request. */
static MunitResult
test_norm_realname(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_TOUPPER);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "HeLlO", sizeof (uint64_t), 1, &v, tx));

	char realname[ZAP_MAXNAMELEN];
	uint64_t result = 0;
	unit_ok(zap_lookup_norm_by_dnode(dn, "hello",
	    sizeof (uint64_t), 1, &result, MT_NORMALIZE,
	    realname, sizeof (realname), NULL));
	unit_eq(result, 1);
	unit_str_eq(realname, "HeLlO");

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* zap_remove_norm: remove by normalized name. */
static MunitResult
test_norm_remove(const MunitParameter params[], void *data)
{
	(void) data;

	dnode_t *dn =
	    mock_zap_create_norm_params(params, "type", U8_TEXTPREP_TOUPPER);
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();

	/* Add two items with mixed-case keys. */
	uint64_t v = 1;
	unit_ok(zap_add_by_dnode(dn, "Hello", sizeof (uint64_t), 1, &v, tx));
	unit_ok(zap_add_by_dnode(dn, "World", sizeof (uint64_t), 1, &v, tx));

	/*
	 * Removing with MT_NORMALIZE normalizes both the requested and stored
	 * keys before comparison.
	 */
	unit_ok(zap_remove_norm_by_dnode(dn, "HELLO", MT_NORMALIZE, tx));
	unit_err(zap_lookup_by_dnode(dn, "Hello",
	    sizeof (uint64_t), 1, &v), ENOENT);

	/* Must use exact case to remove without MT_NORMALIZE. */
	unit_eq(zap_remove_norm_by_dnode(dn, "world", 0, tx), ENOENT);
	unit_ok(zap_lookup_by_dnode(dn, "World", sizeof (uint64_t), 1, &v));
	unit_ok(zap_remove_norm_by_dnode(dn, "World", 0, tx));
	unit_eq(zap_lookup_by_dnode(dn, "World",
	    sizeof (uint64_t), 1, &v), ENOENT);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	unit_true(mock_zap_is_params(dn, params, "type"));
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/*
 * Binary uint64-array keys (ZAP_FLAG_UINT64_KEY), as used by the dedup table
 * and the block reference table.  Such a ZAP is always a fatzap.  Covers the
 * uint64-key by-dnode operations: add, lookup, length, lookup_length, update
 * and remove.
 */
static MunitResult
test_zap_uint64_keys(const MunitParameter params[], void *data)
{
	(void) params, (void) data;

	mock_dnode_t *mdn = mock_dnode_create(512, DMU_OTN_ZAP_DATA);
	dnode_t *dn = (dnode_t *)mdn;
	dmu_tx_t *tx = (dmu_tx_t *)mock_tx_create();
	mzap_create_impl(dn, 0, ZAP_FLAG_HASH64 | ZAP_FLAG_UINT64_KEY, tx);
	unit_true(mock_zap_is_fatzap(dn));

	/* A two-word binary key, as used by the dedup and clone tables. */
	uint64_t key[2] = { unit_rand_uint64(), unit_rand_uint64() };
	uint64_t val = 1;

	/* Store a value, then read it back by the same key. */
	unit_ok(zap_add_uint64_by_dnode(dn, key, 2, sizeof (uint64_t), 1,
	    &val, tx));
	uint64_t out = 0;
	unit_ok(zap_lookup_uint64_by_dnode(dn, key, 2, sizeof (uint64_t), 1,
	    &out));
	unit_eq(out, 1);

	/* zap_length reports a value's size without reading it. */
	uint64_t isz = 0, nint = 0;
	unit_ok(zap_length_uint64_by_dnode(dn, key, 2, &isz, &nint));
	unit_eq(isz, sizeof (uint64_t));
	unit_eq(nint, 1);

	/* zap_lookup_length: the value plus its real element count. */
	out = 0;
	uint64_t actual = 0;
	unit_ok(zap_lookup_length_uint64_by_dnode(dn, key, 2,
	    sizeof (uint64_t), 1, &out, &actual));
	unit_eq(out, 1);
	unit_eq(actual, 1);

	/* zap_update replaces the value for an existing key. */
	val = 2;
	unit_ok(zap_update_uint64_by_dnode(dn, key, 2, sizeof (uint64_t), 1,
	    &val, tx));
	unit_ok(zap_lookup_uint64_by_dnode(dn, key, 2, sizeof (uint64_t), 1,
	    &out));
	unit_eq(out, 2);

	/* A key that was never added is not found. */
	uint64_t key2[2] = { unit_rand_uint64(), unit_rand_uint64() };
	unit_err(zap_lookup_uint64_by_dnode(dn, key2, 2, sizeof (uint64_t), 1,
	    &out), ENOENT);

	/* After removal, the key can no longer be looked up. */
	unit_ok(zap_remove_uint64_by_dnode(dn, key, 2, tx));
	unit_err(zap_lookup_uint64_by_dnode(dn, key, 2, sizeof (uint64_t), 1,
	    &out), ENOENT);

	mock_tx_destroy((mock_dmu_tx_t *)tx);
	mock_zap_destroy(dn);

	return (MUNIT_OK);
}

/* ========== */

/* Test suite definition and boilerplate. */

#define	UNIT_PARAM_ZAP_TYPES(p)	\
	UNIT_PARAM((p), "micro", "tiny", "fat")

static const MunitParameterEnum zap_type_params[] = {
	UNIT_PARAM_ZAP_TYPES("type"),
	{ 0 },
};

#define	UNIT_TEST_ZAP_TYPES(name, func)	\
	UNIT_TEST(name, func, zap_type_params)

static const MunitTest zap_tests[] = {
	UNIT_TEST("mock_microzap_sanity",	test_mock_microzap_sanity),
	UNIT_TEST("mock_tinyzap_sanity",	test_mock_tinyzap_sanity),
	UNIT_TEST("mock_fatzap_sanity",		test_mock_fatzap_sanity),

	UNIT_TEST_ZAP_TYPES("zap_basic",	test_zap_basic),

	UNIT_TEST_ZAP_TYPES("zap_add",		test_zap_add),
	UNIT_TEST_ZAP_TYPES("zap_update",	test_zap_update),
	UNIT_TEST_ZAP_TYPES("zap_remove",	test_zap_remove),
	UNIT_TEST_ZAP_TYPES("zap_count",	test_zap_count),
	UNIT_TEST_ZAP_TYPES("zap_contains",	test_zap_contains),
	UNIT_TEST_ZAP_TYPES("zap_length",	test_zap_length),

	UNIT_TEST_ZAP_TYPES("zap_increment",	test_zap_increment),

	UNIT_TEST_ZAP_TYPES("zap_int",		test_zap_int),
	UNIT_TEST_ZAP_TYPES("zap_int_keys",	test_zap_int_keys),

	UNIT_TEST("microzap_stats",		test_microzap_stats),
	UNIT_TEST("tinyzap_stats",		test_tinyzap_stats),
	UNIT_TEST("fatzap_stats",		test_fatzap_stats),

	UNIT_TEST("uint64_keys",		test_zap_uint64_keys),

	UNIT_TEST("tinyzap_reencode",		test_tinyzap_reencode),
	UNIT_TEST("tinyzap_chunk_upgrade",	test_tinyzap_chunk_upgrade),
	UNIT_TEST("tinyzap_to_fatzap",		test_tinyzap_to_fatzap),
	UNIT_TEST("tinyzap_lookup_errors",	test_tinyzap_lookup_errors),
	UNIT_TEST("tinyzap_cursor_multi_int",	test_tinyzap_cursor_multi_int),

	UNIT_TEST("fatzap_damaged_leaf",
	    test_fatzap_damaged_leaf, leaf_damage_params),

	UNIT_TEST_ZAP_TYPES("cursor",		test_cursor),
	UNIT_TEST_ZAP_TYPES("cursor_serialize",	test_cursor_serialize),

	UNIT_TEST_ZAP_TYPES(
	    "cursor_release_unused",	test_cursor_release_unused),
	UNIT_TEST_ZAP_TYPES(
	    "cursor_release_advance",	test_cursor_release_advance),
	UNIT_TEST_ZAP_TYPES(
	    "cursor_release_empty",	test_cursor_release_empty),
	UNIT_TEST_ZAP_TYPES(
	    "cursor_release_one",	test_cursor_release_one),

	UNIT_TEST_ZAP_TYPES(
	    "zap_value_search",		test_zap_value_search),
	UNIT_TEST_ZAP_TYPES(
	    "zap_value_search_mask",	test_zap_value_search_mask),

	UNIT_TEST("norm_toupper",	test_norm_toupper, zap_type_params),
	UNIT_TEST("norm_match_case",	test_norm_match_case, zap_type_params),
	UNIT_TEST("norm_nfc",		test_norm_nfc, zap_type_params),
	UNIT_TEST("norm_nfd",		test_norm_nfd, zap_type_params),
	UNIT_TEST("norm_nfkc",		test_norm_nfkc, zap_type_params),
	UNIT_TEST("norm_nfkd",		test_norm_nfkd, zap_type_params),

	UNIT_TEST("norm_conflict",	test_norm_conflict, zap_type_params),
	UNIT_TEST("norm_realname",	test_norm_realname, zap_type_params),
	UNIT_TEST("norm_remove",	test_norm_remove, zap_type_params),

	{ 0 },
};

static const MunitSuite zap_test_suite = {
	"zap.",
	zap_tests,
	NULL,
	1,
	MUNIT_SUITE_OPTION_NONE,
};

int
main(int argc, char **argv)
{
	mock_crc64_init();

	zap_init();

	int rc = munit_suite_main(&zap_test_suite, NULL, argc, argv);

	zap_fini();

	return (rc);
}
