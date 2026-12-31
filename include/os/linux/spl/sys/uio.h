// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Copyright (C) 2007-2010 Lawrence Livermore National Security, LLC.
 *  Copyright (C) 2007 The Regents of the University of California.
 *  Copyright (c) 2015 by Chunwei Chen. All rights reserved.
 *  Produced at Lawrence Livermore National Laboratory (cf, DISCLAIMER).
 *  Written by Brian Behlendorf <behlendorf1@llnl.gov>.
 *  UCRL-CODE-235197
 *
 *  This file is part of the SPL, Solaris Porting Layer.
 *
 *  The SPL is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the
 *  Free Software Foundation; either version 2 of the License, or (at your
 *  option) any later version.
 *
 *  The SPL is distributed in the hope that it will be useful, but WITHOUT
 *  ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 *  FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 *  for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with the SPL.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _SPL_UIO_H
#define	_SPL_UIO_H

#include <sys/debug.h>
#include <linux/uio.h>
#include <linux/blkdev.h>
#include <linux/blkdev_compat.h>
#include <linux/mm.h>
#include <linux/bio.h>
#include <asm/uaccess.h>
#include <sys/types.h>
#include <sys/string.h>

/*
 * uio_extflg: extended flags
 */
#define	UIO_DIRECT	0x0001 /* Direct I/O request */
#define	UIO_UNCACHED	0x0002 /* Caller will not reuse the data */
/*
 * UIO_DIO_DENY: the zpl caller declines Direct I/O for this request (e.g. a
 * file handle that already hit a benign DIO read verify failure).
 * UIO_DIO_CKSUM_RETRIED: set by zfs_read when a DIO read verify failed but the
 * buffered re-read succeeded -- a recycled O_DIRECT buffer, not an on-disk
 * error.  dmu_write_uio_direct sets it when a DIO write verify failed and it
 * writes the range again from a private copy.
 * UIO_DIO_BOUNCE: issue DIO writes from a private copy of the data instead of
 * the user pages.  The zpl caller sets it for a file handle that already
 * failed a DIO write verify; dmu_write_uio_direct sets it for the rest of the
 * request after a failure.
 */
#define	UIO_DIO_DENY		0x0004
#define	UIO_DIO_CKSUM_RETRIED	0x0008
#define	UIO_DIO_BOUNCE		0x0010
/*
 * UIO_LOG_COPIED: put the data of a write into its log records when they
 * are made (WR_COPIED), whatever the size of the write and the dataset's
 * logbias.  A record otherwise takes its data when a commit writes it, and
 * takes what the file holds by then.  For a caller that replaces a whole
 * file, with other writers kept out, while a record of its earlier
 * contents may still wait for a commit.  If the data cannot be copied,
 * zfs_write() commits before it returns.
 */
#define	UIO_LOG_COPIED		0x0020

#if defined(HAVE_FAULT_IN_IOV_ITER_READABLE)
#define	iov_iter_fault_in_readable(a, b)	fault_in_iov_iter_readable(a, b)
#endif

typedef struct iovec iovec_t;

typedef enum zfs_uio_rw {
	UIO_READ =		0,
	UIO_WRITE =		1,
} zfs_uio_rw_t;

typedef enum zfs_uio_seg {
	UIO_SYSSPACE =		0,
	UIO_BVEC =		1,
	UIO_ITER =		2,
} zfs_uio_seg_t;

/*
 * This structures is used when doing Direct I/O.
 */
typedef struct {
	struct page	**pages;	/* Mapped pages */
	long 		npages;		/* Number of mapped pages */
	boolean_t	pinned;		/* Whether FOLL_PIN was used */
} zfs_uio_dio_t;

typedef struct zfs_uio {
	union {
		struct iovec		*uio_iov;
		struct bio_vec		*uio_bvec;
		struct iov_iter		*uio_iter;
	};
	int		uio_iovcnt;	/* Number of iovecs */
	offset_t	uio_soffset;	/* Starting logical offset */
	offset_t	uio_loffset;	/* Current logical offset */
	zfs_uio_seg_t	uio_segflg;	/* Segment type */
	boolean_t	uio_fault_disable;
	uint16_t	uio_fmode;	/* Access mode (unused) */
	uint16_t	uio_extflg;	/* Extra flags (UIO_DIRECT) */
	ssize_t		uio_resid;	/* Residual unprocessed bytes */
	size_t		uio_skip;	/* Skipped bytes in current iovec */
	zfs_uio_dio_t	uio_dio;	/* Direct I/O user pages */

	struct request	*rq;
} zfs_uio_t;


#define	zfs_uio_segflg(u)		(u)->uio_segflg
#define	zfs_uio_offset(u)		(u)->uio_loffset
#define	zfs_uio_resid(u)		(u)->uio_resid
#define	zfs_uio_iov(u)			(u)->uio_iov
#define	zfs_uio_iovcnt(u)		(u)->uio_iovcnt
#define	zfs_uio_iovlen(u, idx)		(u)->uio_iov[(idx)].iov_len
#define	zfs_uio_iovbase(u, idx)		(u)->uio_iov[(idx)].iov_base
#define	zfs_uio_fault_disable(u, set)	(u)->uio_fault_disable = set
#define	zfs_uio_soffset(u)		(u)->uio_soffset
#define	zfs_uio_rlimit_fsize(z, u)	(0)
#define	zfs_uio_fault_move(p, n, rw, u)	zfs_uiomove((p), (n), (rw), (u))

extern int zfs_uio_prefaultpages(ssize_t, zfs_uio_t *);

static inline void
zfs_uio_setoffset(zfs_uio_t *uio, offset_t off)
{
	uio->uio_loffset = off;
}

static inline void
zfs_uio_setsoffset(zfs_uio_t *uio, offset_t off)
{
	ASSERT3U(zfs_uio_offset(uio), ==, off);
	zfs_uio_soffset(uio) = off;
}

static inline void
zfs_uio_advance(zfs_uio_t *uio, ssize_t size)
{
	uio->uio_resid -= size;
	uio->uio_loffset += size;
}

static inline void
zfs_uio_iovec_init(zfs_uio_t *uio, struct iovec *iov,
    unsigned long nr_segs, offset_t offset, zfs_uio_seg_t seg, ssize_t resid,
    size_t skip)
{
	ASSERT(seg == UIO_SYSSPACE);

	uio->uio_iov = iov;
	uio->uio_iovcnt = nr_segs;
	uio->uio_loffset = offset;
	uio->uio_segflg = seg;
	uio->uio_fault_disable = B_FALSE;
	uio->uio_fmode = 0;
	uio->uio_extflg = 0;
	uio->uio_resid = resid;
	uio->uio_skip = skip;
	uio->uio_soffset = uio->uio_loffset;
	memset(&uio->uio_dio, 0, sizeof (zfs_uio_dio_t));
}

static inline void
zfs_uio_bvec_init(zfs_uio_t *uio, struct bio *bio, struct request *rq)
{
	/* Either bio or rq will be set, but not both */
	ASSERT3P(uio, !=, bio);

	if (bio) {
		uio->uio_iovcnt = bio->bi_vcnt - BIO_BI_IDX(bio);
		uio->uio_bvec = &bio->bi_io_vec[BIO_BI_IDX(bio)];
	} else {
		uio->uio_bvec = NULL;
		uio->uio_iovcnt = 0;
	}

	uio->uio_loffset = io_offset(bio, rq);
	uio->uio_segflg = UIO_BVEC;
	uio->uio_fault_disable = B_FALSE;
	uio->uio_fmode = 0;
	uio->uio_extflg = 0;
	uio->uio_resid = io_size(bio, rq);
	if (bio) {
		uio->uio_skip = BIO_BI_SKIP(bio);
	} else {
		uio->uio_skip = 0;
	}

	uio->rq = rq;
	uio->uio_soffset = uio->uio_loffset;
	memset(&uio->uio_dio, 0, sizeof (zfs_uio_dio_t));
}

static inline void
zfs_uio_iov_iter_init(zfs_uio_t *uio, struct iov_iter *iter, offset_t offset,
    ssize_t resid)
{
	uio->uio_iter = iter;
	uio->uio_iovcnt = iter->nr_segs;
	uio->uio_loffset = offset;
	uio->uio_segflg = UIO_ITER;
	uio->uio_fault_disable = B_FALSE;
	uio->uio_fmode = 0;
	uio->uio_extflg = 0;
	uio->uio_resid = resid;
	uio->uio_skip = 0;
	uio->uio_soffset = uio->uio_loffset;
	memset(&uio->uio_dio, 0, sizeof (zfs_uio_dio_t));
}

#if defined(HAVE_ITER_IOV)
#define	zfs_uio_iter_iov(iter)	iter_iov((iter))
#else
#define	zfs_uio_iter_iov(iter)	(iter)->iov
#endif

#if defined(HAVE_IOV_ITER_TYPE)
#define	zfs_uio_iov_iter_type(iter)	iov_iter_type((iter))
#else
#define	zfs_uio_iov_iter_type(iter)	(iter)->type
#endif

#if defined(HAVE_ITER_IS_UBUF)
#define	zfs_user_backed_iov_iter(iter)	\
	(iter_is_ubuf((iter)) || \
	(zfs_uio_iov_iter_type((iter)) == ITER_IOVEC))
#else
#define	zfs_user_backed_iov_iter(iter) \
	(zfs_uio_iov_iter_type((iter)) == ITER_IOVEC)
#endif

/* Before iov_iter_type() the type field also held the data direction. */
#if defined(HAVE_IOV_ITER_TYPE)
#define	zfs_kvec_iov_iter(iter)	(iov_iter_type((iter)) == ITER_KVEC)
#else
#define	zfs_kvec_iov_iter(iter)	(((iter)->type & ITER_KVEC) != 0)
#endif

#endif /* SPL_UIO_H */
