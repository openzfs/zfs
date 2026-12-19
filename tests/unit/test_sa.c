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

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include <sys/zfs_context.h>
#include <sys/arc.h>
#include <sys/avl.h>
#include <sys/dbuf.h>
#include <sys/dmu.h>
#include <sys/dmu_objset.h>
#include <sys/sa.h>
#include <sys/sa_impl.h>
#include <sys/sunddi.h>
#include <sys/zap.h>
#include <sys/zfs_refcount.h>

#include "unit.h"

/* ========== */

/*
 * Normally defined and initialised in arc.c.  We define and initialise it
 * ourselves here so this unit test can link sa.c without arc.c.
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

/* ========== */

/* Mock SA ZAP objects and layout entries. */

#define	TEST_SA_MASTER_OBJ	1ULL
#define	TEST_SA_LAYOUTS_OBJ	2ULL

typedef struct test_layout {
	const char		*tl_name;
	uint64_t		tl_count;
	const sa_attr_type_t	*tl_attrs;
} test_layout_t;

static const sa_attr_reg_t test_reg_attrs[] = {
	{ "TEST_ATTR_0", sizeof (uint64_t), SA_UINT64_ARRAY, 0 },
	{ "TEST_ATTR_1", sizeof (uint64_t), SA_UINT64_ARRAY, 1 },
};

/*
 * Layout numbers 0 and 1 are reserved for legacy/dummy ZPL layouts added by
 * sa_setup() after loading SA_LAYOUTS.  Use distinct attribute lists so
 * layouts 2 and 3 have distinct layout numbers and layout hashes.
 */
static const sa_attr_type_t test_layout2_attrs[] = { 16 };
static const sa_attr_type_t test_layout3_attrs[] = { 16, 17 };

static const test_layout_t test_layouts[] = {
	{ "2", ARRAY_SIZE(test_layout2_attrs), test_layout2_attrs },
	{ "3", ARRAY_SIZE(test_layout3_attrs), test_layout3_attrs },
};

#define	TEST_NLAYOUTS	((int)ARRAY_SIZE(test_layouts))

typedef struct mock_zap_state {
	int	mz_lookup_fail_idx;
	int	mz_lookup_fail_err;
	int	mz_cursor_fail_idx;
	int	mz_cursor_fail_err;
	int	mz_layouts_served;
} mock_zap_state_t;

static mock_zap_state_t mock_zap;

static void
mock_zap_reset(void)
{
	mock_zap.mz_lookup_fail_idx = -1;
	mock_zap.mz_lookup_fail_err = 0;
	mock_zap.mz_cursor_fail_idx = -1;
	mock_zap.mz_cursor_fail_err = 0;
	mock_zap.mz_layouts_served = 0;
}

static objset_t *
test_objset_create(void)
{
	objset_t *os = kmem_zalloc(sizeof (objset_t), KM_SLEEP);
	mutex_init(&os->os_user_ptr_lock, NULL, MUTEX_DEFAULT, NULL);
	cv_init(&os->os_sa_cv, NULL, CV_DEFAULT, NULL);
	return (os);
}

static void
test_objset_destroy(objset_t *os)
{
	unit_false(os->os_sa_initializing);
	unit_null(os->os_sa);
	cv_destroy(&os->os_sa_cv);
	mutex_destroy(&os->os_user_ptr_lock);
	kmem_free(os, sizeof (objset_t));
}

/* ========== */

/*
 * Verify that failing mid-way through SA layout loading (after at least one
 * sa_add_layout_entry() has populated sa_layout_num_tree and
 * sa_layout_hash_tree) cleans up without triggering avl_destroy() assertions
 * or leaking memory, and that a subsequent sa_setup() succeeds cleanly.
 */
static MunitResult
test_sa_setup_partial_layout_fail_and_recover(const MunitParameter params[],
    void *data)
{
	(void) params;
	(void) data;

	objset_t *os = test_objset_create();
	sa_attr_type_t *user_table = NULL;

	/*
	 * Case 1: layout "2" succeeds and is inserted into both layout AVL
	 * trees, then zap_lookup() for layout "3" fails with EIO.
	 */
	mock_zap_reset();
	mock_zap.mz_lookup_fail_idx = 1;
	mock_zap.mz_lookup_fail_err = EIO;

	unit_err(sa_setup(os, TEST_SA_MASTER_OBJ, test_reg_attrs,
	    ARRAY_SIZE(test_reg_attrs), &user_table), EIO);
	unit_eq(mock_zap.mz_layouts_served, 1);
	unit_null(os->os_sa);
	unit_false(os->os_sa_initializing);
	unit_null(user_table);

	/*
	 * Case 2: layout "2" succeeds and is inserted into both layout AVL
	 * trees, then zap_cursor_retrieve() fails with ECKSUM on layout "3"
	 * (which sa_setup() maps to EIO).
	 */
	mock_zap_reset();
	mock_zap.mz_cursor_fail_idx = 1;
	mock_zap.mz_cursor_fail_err = ECKSUM;

	unit_err(sa_setup(os, TEST_SA_MASTER_OBJ, test_reg_attrs,
	    ARRAY_SIZE(test_reg_attrs), &user_table), EIO);
	unit_eq(mock_zap.mz_layouts_served, 1);
	unit_null(os->os_sa);
	unit_false(os->os_sa_initializing);
	unit_null(user_table);

	/*
	 * Recovery: clear faults and verify sa_setup() succeeds with all
	 * layouts (2 custom + 2 ZPL legacy/dummy) and tears down cleanly.
	 */
	mock_zap_reset();
	unit_ok(sa_setup(os, TEST_SA_MASTER_OBJ, test_reg_attrs,
	    ARRAY_SIZE(test_reg_attrs), &user_table));
	unit_eq(mock_zap.mz_layouts_served, TEST_NLAYOUTS);
	unit_notnull(os->os_sa);
	unit_false(os->os_sa_initializing);
	unit_notnull(user_table);
	munit_assert_ptr_equal(user_table, os->os_sa->sa_user_table);
	unit_eq(avl_numnodes(&os->os_sa->sa_layout_num_tree),
	    (ulong_t)(TEST_NLAYOUTS + 2));
	unit_eq(avl_numnodes(&os->os_sa->sa_layout_hash_tree),
	    (ulong_t)(TEST_NLAYOUTS + 2));

	sa_tear_down(os);
	test_objset_destroy(os);
	return (MUNIT_OK);
}

/* ========== */

/* Mock ZAP and DMU stubs needed by sa.c. */

dmu_objset_type_t
dmu_objset_type(objset_t *os)
{
	(void) os;
	return (DMU_OST_ZFS);
}

int
ddi_strtoull(const char *str, char **nptr, int base, u_longlong_t *result)
{
	errno = 0;
	*result = strtoull(str, nptr, base);
	return (errno);
}

void
panic(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;

	va_start(ap, fmt);
	(void) vsnprintf(buf, sizeof (buf), fmt, ap);
	va_end(ap);

	munit_errorf_ex(NULL, 0, "PANIC: %s", buf);
	abort();
}

zap_attribute_t *
zap_attribute_alloc(void)
{
	zap_attribute_t *za =
	    kmem_zalloc(sizeof (zap_attribute_t) + ZAP_MAXNAMELEN, KM_SLEEP);
	za->za_name_len = ZAP_MAXNAMELEN;
	return (za);
}

void
zap_attribute_free(zap_attribute_t *za)
{
	kmem_free(za, sizeof (zap_attribute_t) + ZAP_MAXNAMELEN);
}

int
zap_count(objset_t *os, uint64_t zapobj, uint64_t *count)
{
	(void) os;

	if (zapobj == TEST_SA_LAYOUTS_OBJ) {
		*count = TEST_NLAYOUTS;
		return (0);
	}
	return (ENOENT);
}

int
zap_cursor_init(zap_cursor_t *zc, objset_t *os, uint64_t zapobj)
{
	memset(zc, 0, sizeof (*zc));
	zc->zc_objset = os;
	zc->zc_zapobj = zapobj;
	zc->zc_hash = 0;
	return (0);
}

void
zap_cursor_fini(zap_cursor_t *zc)
{
	(void) zc;
}

void
zap_cursor_advance(zap_cursor_t *zc)
{
	zc->zc_hash++;
}

int
zap_cursor_retrieve(zap_cursor_t *zc, zap_attribute_t *za)
{
	if (zc->zc_zapobj != TEST_SA_LAYOUTS_OBJ)
		return (ENOENT);

	if (zc->zc_hash >= (uint64_t)TEST_NLAYOUTS)
		return (ENOENT);

	int idx = (int)zc->zc_hash;

	if (idx == mock_zap.mz_cursor_fail_idx)
		return (mock_zap.mz_cursor_fail_err);

	const test_layout_t *tl = &test_layouts[idx];
	za->za_integer_length = sizeof (sa_attr_type_t);
	za->za_num_integers = tl->tl_count;
	za->za_first_integer = tl->tl_attrs[0];
	(void) strlcpy(za->za_name, tl->tl_name, za->za_name_len);
	return (0);
}

int
zap_lookup(objset_t *os, uint64_t zapobj, const char *name,
    uint64_t integer_size, uint64_t num_integers, void *buf)
{
	(void) os;

	if (zapobj == TEST_SA_MASTER_OBJ) {
		if (strcmp(name, SA_LAYOUTS) == 0) {
			unit_eq(integer_size, 8ULL);
			unit_eq(num_integers, 1ULL);
			*(uint64_t *)buf = TEST_SA_LAYOUTS_OBJ;
			return (0);
		}
		if (strcmp(name, SA_REGISTRY) == 0)
			return (ENOENT);
		return (ENOENT);
	}

	if (zapobj == TEST_SA_LAYOUTS_OBJ) {
		for (int i = 0; i < TEST_NLAYOUTS; i++) {
			if (strcmp(name, test_layouts[i].tl_name) != 0)
				continue;

			if (i == mock_zap.mz_lookup_fail_idx)
				return (mock_zap.mz_lookup_fail_err);

			unit_eq(integer_size, sizeof (sa_attr_type_t));
			unit_eq(num_integers, test_layouts[i].tl_count);
			memcpy(buf, test_layouts[i].tl_attrs,
			    integer_size * num_integers);
			mock_zap.mz_layouts_served++;
			return (0);
		}
	}

	return (ENOENT);
}

int
zap_update(objset_t *os, uint64_t zapobj, const char *name,
    int integer_size, uint64_t num_integers, const void *val, dmu_tx_t *tx)
{
	(void) os;
	(void) zapobj;
	(void) name;
	(void) integer_size;
	(void) num_integers;
	(void) val;
	(void) tx;
	return (EIO);
}

uint64_t
zap_create_link(objset_t *os, dmu_object_type_t ot, uint64_t parent_obj,
    const char *name, dmu_tx_t *tx)
{
	(void) os;
	(void) ot;
	(void) parent_obj;
	(void) name;
	(void) tx;
	return (0);
}

/*
 * Stubs for calls in sa.c that are not exercised by sa_setup()/sa_tear_down()
 * and are not provided by mock_dmu.c.
 */

void
arc_buf_freeze(arc_buf_t *buf)
{
	(void) buf;
}

void
arc_release(arc_buf_t *buf, const void *tag)
{
	(void) buf;
	(void) tag;
}

void
byteswap_uint8_array(void *buf, size_t size)
{
	(void) buf;
	(void) size;
}

void
byteswap_uint16_array(void *buf, size_t size)
{
	(void) buf;
	(void) size;
}

void
byteswap_uint32_array(void *buf, size_t size)
{
	(void) buf;
	(void) size;
}

int
dbuf_spill_set_blksz(dmu_buf_t *db, uint64_t blksz, boolean_t copy,
    dmu_tx_t *tx)
{
	(void) db;
	(void) blksz;
	(void) copy;
	(void) tx;
	return (EIO);
}

int
dmu_bonus_hold(objset_t *os, uint64_t object, const void *tag,
    dmu_buf_t **dbp)
{
	(void) os;
	(void) object;
	(void) tag;
	(void) dbp;
	return (EIO);
}

void *
dmu_buf_remove_user(dmu_buf_t *db, dmu_buf_user_t *user)
{
	(void) db;
	(void) user;
	return (NULL);
}

void *
dmu_buf_set_user_ie(dmu_buf_t *db, dmu_buf_user_t *user)
{
	(void) db;
	(void) user;
	return (NULL);
}

dmu_object_type_t
dmu_get_bonustype(dmu_buf_t *db)
{
	(void) db;
	return (DMU_OT_NONE);
}

void
dmu_object_dnsize_from_db(dmu_buf_t *db, int *dnsize)
{
	(void) db;
	*dnsize = 0;
}

void
dmu_object_info_from_db(dmu_buf_t *db, dmu_object_info_t *doi)
{
	(void) db;
	memset(doi, 0, sizeof (*doi));
}

void
dmu_object_size_from_db(dmu_buf_t *db, uint32_t *blksize,
    u_longlong_t *nblk512)
{
	(void) db;
	*blksize = 0;
	*nblk512 = 0;
}

int
dmu_rm_spill(objset_t *os, uint64_t object, dmu_tx_t *tx)
{
	(void) os;
	(void) object;
	(void) tx;
	return (EIO);
}

int
dmu_set_bonus(dmu_buf_t *db, int newsize, dmu_tx_t *tx)
{
	(void) db;
	(void) newsize;
	(void) tx;
	return (EIO);
}

int
dmu_spill_hold_by_bonus(dmu_buf_t *bonus, dmu_flags_t flags, const void *tag,
    dmu_buf_t **dbp)
{
	(void) bonus;
	(void) flags;
	(void) tag;
	(void) dbp;
	return (EIO);
}

int
dmu_spill_hold_existing(dmu_buf_t *bonus, const void *tag, dmu_buf_t **dbp)
{
	(void) bonus;
	(void) tag;
	(void) dbp;
	return (EIO);
}

void
zfs_acl_byteswap(void *buf, size_t size)
{
	(void) buf;
	(void) size;
}

#ifdef ZFS_DEBUG
void
zfs_refcount_create(zfs_refcount_t *rc)
{
	memset(rc, 0, sizeof (*rc));
}

void
zfs_refcount_destroy(zfs_refcount_t *rc)
{
	unit_zero(rc->rc_count);
}

int64_t
zfs_refcount_count(zfs_refcount_t *rc)
{
	return ((int64_t)rc->rc_count);
}

int64_t
zfs_refcount_add(zfs_refcount_t *rc, const void *holder)
{
	(void) holder;
	return ((int64_t)++rc->rc_count);
}

int64_t
zfs_refcount_remove(zfs_refcount_t *rc, const void *holder)
{
	(void) holder;
	unit_gt(rc->rc_count, 0ULL);
	return ((int64_t)--rc->rc_count);
}
#endif

/* ========== */

static const MunitTest sa_tests[] = {
	UNIT_TEST("setup_partial_layout_fail_and_recover",
	    test_sa_setup_partial_layout_fail_and_recover),
	{ 0 },
};

static const MunitSuite sa_test_suite = {
	"sa.",
	sa_tests,
	NULL,
	1,
	MUNIT_SUITE_OPTION_NONE,
};

int
main(int argc, char **argv)
{
	mock_crc64_init();
	return (munit_suite_main(&sa_test_suite, NULL, argc, argv));
}
