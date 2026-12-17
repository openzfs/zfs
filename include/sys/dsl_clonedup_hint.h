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
 * Copyright (c) 2026, Patrick Domack. All rights reserved.
 */

#ifndef	_SYS_DSL_CLONEDUP_HINT_H
#define	_SYS_DSL_CLONEDUP_HINT_H

#include <sys/dsl_clonedup_table.h>

#ifdef	__cplusplus
extern "C" {
#endif

struct dsl_pool;
struct dsl_dataset;

/* A send's use of the table, see dsl_clonedup_hint.c. */
typedef struct dsl_clonedup_send dsl_clonedup_send_t;

dsl_clonedup_send_t *dsl_clonedup_send_start(struct dsl_pool *dp,
    struct dsl_dataset *ds, uint64_t fromobj);
boolean_t dsl_clonedup_send_hint(dsl_clonedup_send_t *cs,
    const blkptr_t *bp, uint64_t object, uint64_t blkid,
    uint32_t blksz, uint64_t *guidp, uint64_t *objp, uint64_t *offp);
void dsl_clonedup_send_hint_sent(dsl_clonedup_send_t *cs);
void dsl_clonedup_send_end(dsl_clonedup_send_t *cs);

/* A receive's hints, its -K lookups and what it adds to the table. */
typedef struct dsl_clonedup_rctx dsl_clonedup_rctx_t;

dsl_clonedup_rctx_t *dsl_clonedup_rctx_create(struct dsl_pool *dp,
    boolean_t match);
void dsl_clonedup_rctx_destroy(struct dsl_pool *dp,
    dsl_clonedup_rctx_t *rc);
void dsl_clonedup_rctx_hint(dsl_clonedup_rctx_t *rc, uint64_t object,
    uint64_t blkid, uint64_t refguid, uint64_t refobject,
    uint64_t refblkid);
void dsl_clonedup_rctx_hint_bad(dsl_clonedup_rctx_t *rc);
void dsl_clonedup_rctx_start(dsl_clonedup_rctx_t *rc,
    struct dsl_dataset *ds, uint64_t fromobj);
int dsl_clonedup_rctx_append(struct dsl_pool *dp,
    dsl_clonedup_rctx_t *rc, const char *tofs, const char *tosnap,
    uint64_t toguid);

/* from the receive pass in dsl_clonedup.c */
/*
 * A run's lookups: from a table entry to a source, by -K's steps
 * with head places allowed.
 */
typedef struct dsl_clonedup_tres dsl_clonedup_tres_t;

#define	DCH_RES_SOURCE		0	/* a source */
#define	DCH_RES_STALE		1	/* the place lost the block */
#define	DCH_RES_NONE		2	/* no answer */

dsl_clonedup_tres_t *dsl_clonedup_tres_create(struct dsl_pool *dp);
void dsl_clonedup_tres_destroy(dsl_clonedup_tres_t *tr);
uint64_t dsl_clonedup_tres_bytes(const dsl_clonedup_tres_t *tr);
int dsl_clonedup_tres_find(dsl_clonedup_tres_t *tr,
    const dsl_clonedup_tlin_phys_t *ph, const dsl_clonedup_tent_t *e,
    uint64_t prop, uint64_t cut, dsl_clonedup_src_t *src);
int dsl_clonedup_tres_check(dsl_clonedup_tres_t *tr,
    const dsl_clonedup_src_t *src, uint64_t txg);

uint64_t dsl_clonedup_recv_foreign(dsl_clonedup_t *dcl, objset_t *os);
void dsl_clonedup_recv_group(dsl_clonedup_t *dcl, uint64_t key,
    uint64_t prop, const dsl_clonedup_src_t *src);
void dsl_clonedup_recv_end(dsl_clonedup_t *dcl);

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_DSL_CLONEDUP_HINT_H */
