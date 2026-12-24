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
 * Copyright (c) 2011, Lawrence Livermore National Security, LLC.
 * Copyright (c) 2015 by Chunwei Chen. All rights reserved.
 * Copyright (c) 2025, Klara, Inc.
 * Copyright (c) 2025, Rob Norris <robn@despairlabs.com>
 */


#ifdef CONFIG_COMPAT
#include <linux/compat.h>
#endif
#include <linux/fs.h>
#include <linux/migrate.h>
#include <sys/file.h>
#include <sys/dmu_objset.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_vfsops.h>
#include <sys/zfs_vnops.h>
#include <sys/zfs_project.h>
#include <linux/mm_compat.h>
#include <linux/pagemap_compat.h>
#include <linux/fadvise.h>
#ifdef HAVE_VFS_FILEMAP_DIRTY_FOLIO
#include <linux/writeback.h>
#endif
#ifdef HAVE_FILELOCK_HEADER
#include <linux/filelock.h>
#endif

/*
 * Per-open-file state, hung off file->private_data.  zpl_file_data_get()
 * allocates it the first time one of the flags below is set, and a flag
 * stays set until the handle is released.
 *
 * zfd_dio_read_declined: a Direct I/O read on this handle hit a benign
 * checksum verify failure, a recycled O_DIRECT buffer whose buffered re-read
 * then succeeded.  zpl_iter_read sends later reads through the uncached
 * buffered path.  That stops the verify-failure and re-read storm without
 * disabling the verify itself, so mirror and raidz self-heal for genuine
 * corruption still runs.
 *
 * zfd_dio_write_bounce: a Direct I/O write on this handle failed its
 * checksum verify because the caller changed the buffer while the write was
 * in flight.  zpl_iter_write has later Direct I/O writes issued from a
 * private copy of the data, so the checksum covers the bytes written.
 */
typedef struct zpl_file_data {
	boolean_t	zfd_dio_read_declined;
	boolean_t	zfd_dio_write_bounce;
} zpl_file_data_t;

static zpl_file_data_t *
zpl_file_data_get(struct file *filp)
{
	zpl_file_data_t *zfd = atomic_load_ptr(&filp->private_data);
	if (zfd != NULL)
		return (zfd);

	zfd = kmem_zalloc(sizeof (*zfd), KM_SLEEP);
	zpl_file_data_t *old = atomic_cas_ptr(&filp->private_data, NULL, zfd);
	if (old == NULL)
		return (zfd);

	kmem_free(zfd, sizeof (*zfd));
	return (old);
}

static void
zpl_dio_read_decline(struct file *filp)
{
	zpl_file_data_t *zfd = zpl_file_data_get(filp);
	atomic_store_32(&zfd->zfd_dio_read_declined, B_TRUE);
}

static void
zpl_dio_write_bounce(struct file *filp)
{
	zpl_file_data_t *zfd = zpl_file_data_get(filp);
	atomic_store_32(&zfd->zfd_dio_write_bounce, B_TRUE);
}

/*
 * When using fallocate(2) to preallocate space, inflate the requested
 * capacity check by 10% to account for the required metadata blocks.
 */
static unsigned int zfs_fallocate_reserve_percent = 110;

static int
zpl_open(struct inode *ip, struct file *filp)
{
	cred_t *cr = CRED();
	int error;
	fstrans_cookie_t cookie;

	error = generic_file_open(ip, filp);
	if (error)
		return (error);

	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_open(ip, filp->f_mode, filp->f_flags, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	ASSERT3S(error, <=, 0);

	return (error);
}

static int
zpl_release(struct inode *ip, struct file *filp)
{
	cred_t *cr = CRED();
	int error;
	fstrans_cookie_t cookie;

	cookie = spl_fstrans_mark();
	if (ITOZ(ip)->z_atime_dirty)
		zfs_mark_inode_dirty(ip);

	crhold(cr);
	error = -zfs_close(ip, filp->f_flags, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	ASSERT3S(error, <=, 0);

	zpl_file_data_t *zfd = filp->private_data;
	if (zfd != NULL) {
		filp->private_data = NULL;
		kmem_free(zfd, sizeof (*zfd));
	}

	return (error);
}

static int
zpl_iterate(struct file *filp, struct dir_context *ctx)
{
	cred_t *cr = CRED();
	int error;
	fstrans_cookie_t cookie;

	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_readdir(file_inode(filp), ctx, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	ASSERT3S(error, <=, 0);

	return (error);
}

/*
 * How zpl_putpage() is to write out a page, passed through
 * zpl_write_cache_pages().
 */
typedef struct zpl_putpage_arg {
	boolean_t	zpa_for_sync;	/* see zfs_putpage() */
	boolean_t	zpa_keep_going;	/* note an error, don't return it */
	int		zpa_error;	/* the first error noted */
} zpl_putpage_arg_t;

static inline int
zpl_write_cache_pages(struct address_space *mapping,
    struct writeback_control *wbc, zpl_putpage_arg_t *zpa);

static int
zpl_fsync(struct file *filp, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = filp->f_mapping->host;
	znode_t *zp = ITOZ(inode);
	cred_t *cr = CRED();
	int error;
	fstrans_cookie_t cookie;

	/*
	 * Force dirty pages in the range out to the DMU and the log, ready
	 * for zil_commit() to write down.
	 *
	 * We call write_cache_pages() directly to ensure that zpl_putpage() is
	 * called with the flags we need. We need WB_SYNC_NONE to avoid a call
	 * to zil_commit() (since we're doing this as a kind of pre-sync); but
	 * we do need for_sync so that the pages remain in writeback until
	 * they're on disk, and so that we get an error if the DMU write fails.
	 */
	if (filemap_range_has_page(inode->i_mapping, start, end)) {
		zpl_putpage_arg_t zpa = { .zpa_for_sync = B_TRUE };
		struct writeback_control wbc = {
			.sync_mode = WB_SYNC_NONE,
			.nr_to_write = LONG_MAX,
			.range_start = start,
			.range_end = end,
		};
		error =
		    zpl_write_cache_pages(inode->i_mapping, &wbc, &zpa);
		if (error != 0) {
			/*
			 * Unclear what state things are in. zfs_putpage() will
			 * ensure the pages remain dirty if they haven't been
			 * written down to the DMU, but because there may be
			 * nothing logged, we can't assume that zfs_sync() ->
			 * zil_commit() will give us a useful error. It's
			 * safest if we just error out here.
			 */
			return (error);
		}
	}

	crhold(cr);
	cookie = spl_fstrans_mark();
	error = -zfs_fsync(zp, datasync, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);
	ASSERT3S(error, <=, 0);

	return (error);
}

static inline int
zfs_io_flags(struct kiocb *kiocb)
{
	int flags = 0;

#if defined(IOCB_DSYNC)
	if (kiocb->ki_flags & IOCB_DSYNC)
		flags |= O_DSYNC;
#endif
#if defined(IOCB_SYNC)
	if (kiocb->ki_flags & IOCB_SYNC)
		flags |= O_SYNC;
#endif
#if defined(IOCB_APPEND)
	if (kiocb->ki_flags & IOCB_APPEND)
		flags |= O_APPEND;
#endif
#if defined(IOCB_DIRECT)
	if (kiocb->ki_flags & IOCB_DIRECT)
		flags |= O_DIRECT;
#endif
	return (flags);
}

static inline uint16_t
zfs_uio_flags(struct kiocb *kiocb)
{
	uint16_t flags = 0;

	/*
	 * Both RWF_DONTCACHE and POSIX_FADV_NOREUSE say the caller does not
	 * intend to read the data after this.
	 */
#if defined(IOCB_DONTCACHE)
	if (kiocb->ki_flags & IOCB_DONTCACHE)
		flags |= UIO_UNCACHED;
#endif
#if defined(FMODE_NOREUSE)
	if (kiocb->ki_filp->f_mode & FMODE_NOREUSE)
		flags |= UIO_UNCACHED;
#endif
	return (flags);
}

/*
 * If relatime is enabled, call file_accessed() if zfs_relatime_need_update()
 * is true.  This is needed since datasets with inherited "relatime" property
 * aren't necessarily mounted with the MNT_RELATIME flag (e.g. after
 * `zfs set relatime=...`), which is what relatime test in VFS by
 * relatime_need_update() is based on.
 */
static inline void
zpl_file_accessed(struct file *filp)
{
	struct inode *ip = filp->f_mapping->host;

	if (!IS_NOATIME(ip) && ITOZSB(ip)->z_relatime) {
		if (zfs_relatime_need_update(ip))
			file_accessed(filp);
	} else {
		file_accessed(filp);
	}
}

static ssize_t
zpl_iter_read(struct kiocb *kiocb, struct iov_iter *to)
{
	cred_t *cr = CRED();
	fstrans_cookie_t cookie;
	struct file *filp = kiocb->ki_filp;
	ssize_t count = iov_iter_count(to);
	zfs_uio_t uio;

	zfs_uio_iov_iter_init(&uio, to, kiocb->ki_pos, count);
	uio.uio_extflg |= zfs_uio_flags(kiocb);

	/*
	 * This handle previously declined Direct I/O after a benign read
	 * verify failure; keep taking the uncached buffered path.
	 */
	zpl_file_data_t *zfd = atomic_load_ptr(&filp->private_data);
	if (zfd != NULL && atomic_load_32(&zfd->zfd_dio_read_declined))
		uio.uio_extflg |= UIO_DIO_DENY;

	crhold(cr);
	cookie = spl_fstrans_mark();

	ssize_t ret = -zfs_read(ITOZ(filp->f_mapping->host), &uio,
	    filp->f_flags | zfs_io_flags(kiocb), cr);

	spl_fstrans_unmark(cookie);
	crfree(cr);

	/*
	 * A Direct I/O read verify failed benignly (recycled O_DIRECT buffer)
	 * and the buffered re-read succeeded; decline Direct I/O reads on this
	 * handle from here on.
	 */
	if (uio.uio_extflg & UIO_DIO_CKSUM_RETRIED)
		zpl_dio_read_decline(filp);

	if (ret < 0)
		return (ret);

	ssize_t read = count - uio.uio_resid;
	kiocb->ki_pos += read;

	zpl_file_accessed(filp);

	return (read);
}

static inline ssize_t
zpl_generic_write_checks(struct kiocb *kiocb, struct iov_iter *from,
    size_t *countp)
{
	ssize_t ret = generic_write_checks(kiocb, from);
	if (ret <= 0)
		return (ret);

	*countp = ret;

	return (0);
}

static ssize_t
zpl_iter_write(struct kiocb *kiocb, struct iov_iter *from)
{
	cred_t *cr = CRED();
	fstrans_cookie_t cookie;
	struct file *filp = kiocb->ki_filp;
	struct inode *ip = filp->f_mapping->host;
	zfs_uio_t uio;
	size_t count = 0;
	ssize_t ret;

	ret = zpl_generic_write_checks(kiocb, from, &count);
	if (ret)
		return (ret);

	zfs_uio_iov_iter_init(&uio, from, kiocb->ki_pos, count);
	uio.uio_extflg |= zfs_uio_flags(kiocb);

	/*
	 * A Direct I/O write on this handle already failed its checksum
	 * verify; keep writing from a private copy of the data.
	 */
	zpl_file_data_t *zfd = atomic_load_ptr(&filp->private_data);
	if (zfd != NULL && atomic_load_32(&zfd->zfd_dio_write_bounce))
		uio.uio_extflg |= UIO_DIO_BOUNCE;

	crhold(cr);
	cookie = spl_fstrans_mark();

	ret = -zfs_write(ITOZ(ip), &uio,
	    filp->f_flags | zfs_io_flags(kiocb), cr);

	spl_fstrans_unmark(cookie);
	crfree(cr);

	/*
	 * A Direct I/O write failed its checksum verify because the caller
	 * changed the buffer in flight.  Copy the data for every later
	 * Direct I/O write on this handle.
	 */
	if (uio.uio_extflg & UIO_DIO_CKSUM_RETRIED)
		zpl_dio_write_bounce(filp);

	if (ret < 0)
		return (ret);

	ssize_t wrote = count - uio.uio_resid;
	kiocb->ki_pos += wrote;

	return (wrote);
}

static ssize_t
zpl_direct_IO(struct kiocb *kiocb, struct iov_iter *iter)
{
	/*
	 * All O_DIRECT requests should be handled by
	 * zpl_iter_write/read}(). There is no way kernel generic code should
	 * call the direct_IO address_space_operations function. We set this
	 * code path to be fatal if it is executed.
	 */
	PANIC(0);
	return (0);
}

static loff_t
zpl_llseek(struct file *filp, loff_t offset, int whence)
{
#if defined(SEEK_HOLE) && defined(SEEK_DATA)
	fstrans_cookie_t cookie;

	if (whence == SEEK_DATA || whence == SEEK_HOLE) {
		struct inode *ip = filp->f_mapping->host;
		loff_t maxbytes = ip->i_sb->s_maxbytes;
		loff_t error;

		spl_inode_lock_shared(ip);
		cookie = spl_fstrans_mark();
		error = -zfs_holey(ITOZ(ip), whence, &offset);
		spl_fstrans_unmark(cookie);
		if (error == 0)
			error = lseek_execute(filp, ip, offset, maxbytes);
		spl_inode_unlock_shared(ip);

		return (error);
	}
#endif /* SEEK_HOLE && SEEK_DATA */

	return (generic_file_llseek(filp, offset, whence));
}

/*
 * It's worth taking a moment to describe how mmap is implemented
 * for zfs because it differs considerably from other Linux filesystems.
 * However, this issue is handled the same way under OpenSolaris.
 *
 * The issue is that by design zfs bypasses the Linux page cache and
 * leaves all caching up to the ARC.  This has been shown to work
 * well for the common read(2)/write(2) case.  However, mmap(2)
 * is problem because it relies on being tightly integrated with the
 * page cache.  To handle this we cache mmap'ed files twice, once in
 * the ARC and a second time in the page cache.  The code is careful
 * to keep both copies synchronized.
 *
 * When a file with an mmap'ed region is written to using write(2)
 * both the data in the ARC and existing pages in the page cache
 * are updated.  For a read(2) data will be read first from the page
 * cache then the ARC if needed.  Neither a write(2) or read(2) will
 * will ever result in new pages being added to the page cache.
 *
 * New pages are added to the page cache only via .readpage() which
 * is called when the vfs needs to read a page off disk to back the
 * virtual memory region.  These pages may be modified without
 * notifying the ARC and will be written out periodically via
 * .writepage().  This will occur due to either a sync or the usual
 * page aging behavior.  Note because a read(2) of a mmap'ed file
 * will always check the page cache first even when the ARC is out
 * of date correct data will still be returned.
 *
 * While this implementation ensures correct behavior it does have
 * have some drawbacks.  The most obvious of which is that it
 * increases the required memory footprint when access mmap'ed
 * files.  It also adds additional complexity to the code keeping
 * both caches synchronized.
 *
 * Longer term it may be possible to cleanly resolve this wart by
 * mapping page cache pages directly on to the ARC buffers.  The
 * Linux address space operations are flexible enough to allow
 * selection of which pages back a particular index.  The trick
 * would be working out the details of which subsystem is in
 * charge, the ARC, the page cache, or both.  It may also prove
 * helpful to move the ARC buffers to a scatter-gather lists
 * rather than a vmalloc'ed region.
 */
/*
 * Bump z_seq when a clean page first transitions to dirty via an mmap store.
 * The default generic_file_vm_ops.page_mkwrite (filemap_page_mkwrite) updates
 * mtime/ctime via file_update_time -> __mark_inode_dirty, but never tells the
 * filesystem that the change cookie should advance. Without this hook NFSv4
 * GETATTR between an mmap store and writeback returns a stale change_cookie
 * alongside the newer mtime, violating monotonicity. zfs_dirty_inode persists
 * the new value on the same dirty path.
 */
static vm_fault_t
zpl_page_mkwrite(struct vm_fault *vmf)
{
	znode_t *zp = ITOZ(file_inode(vmf->vma->vm_file));

	atomic_inc_64(&zp->z_seq);

	return (filemap_page_mkwrite(vmf));
}

static const struct vm_operations_struct zpl_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= zpl_page_mkwrite,
};

static int
zpl_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct inode *ip = filp->f_mapping->host;
	int error;
	fstrans_cookie_t cookie;

	cookie = spl_fstrans_mark();
	error = -zfs_map(ip, vma->vm_pgoff, (caddr_t *)vma->vm_start,
	    (size_t)(vma->vm_end - vma->vm_start), vma->vm_flags);
	spl_fstrans_unmark(cookie);

	if (error)
		return (error);

	error = generic_file_mmap(filp, vma);
	if (error)
		return (error);

	vma->vm_ops = &zpl_vm_ops;
	return (error);
}

/*
 * Populate a page with data for the Linux page cache.  This function is
 * only used to support mmap(2).  There will be an identical copy of the
 * data in the ARC which is kept up to date via .write() and .writepage().
 */
static inline int
zpl_readpage_common(struct page *pp)
{
	fstrans_cookie_t cookie;

	ASSERT(PageLocked(pp));

	cookie = spl_fstrans_mark();
	int error = -zfs_getpage(pp->mapping->host, pp);
	spl_fstrans_unmark(cookie);

	unlock_page(pp);

	return (error);
}

#ifdef HAVE_VFS_READ_FOLIO
static int
zpl_read_folio(struct file *filp, struct folio *folio)
{
	return (zpl_readpage_common(&folio->page));
}
#else
static int
zpl_readpage(struct file *filp, struct page *pp)
{
	return (zpl_readpage_common(pp));
}
#endif

#ifdef HAVE_VFS_READPAGES
static int
zpl_readpage_filler(void *data, struct page *pp)
{
	return (zpl_readpage_common(pp));
}

/*
 * Populate a set of pages with data for the Linux page cache.  This
 * function will only be called for read ahead and never for demand
 * paging.  For simplicity, the code relies on read_cache_pages() to
 * correctly lock each page for IO and call zpl_readpage().
 */
static int
zpl_readpages(struct file *filp, struct address_space *mapping,
    struct list_head *pages, unsigned nr_pages)
{
	return (read_cache_pages(mapping, pages, zpl_readpage_filler, NULL));
}
#else
static void
zpl_readahead(struct readahead_control *ractl)
{
	fstrans_cookie_t cookie = spl_fstrans_mark();
	zfs_getpages(ractl->mapping->host, ractl);
	spl_fstrans_unmark(cookie);
}
#endif

static int
zpl_putpage(struct page *pp, struct writeback_control *wbc, void *data)
{
	zpl_putpage_arg_t *zpa = data;
	fstrans_cookie_t cookie;
	int ret;

	ASSERT(PageLocked(pp));
	ASSERT(!PageWriteback(pp));

	cookie = spl_fstrans_mark();
	ret = -zfs_putpage(pp->mapping->host, pp, wbc, zpa->zpa_for_sync);
	spl_fstrans_unmark(cookie);
	ASSERT3S(ret, <=, 0);

	if (ret != 0 && zpa->zpa_keep_going) {
		if (zpa->zpa_error == 0)
			zpa->zpa_error = ret;
		ret = 0;
	}

	return (ret);
}

#ifdef HAVE_WRITE_CACHE_PAGES
#ifdef HAVE_WRITEPAGE_T_FOLIO
static int
zpl_putfolio(struct folio *pp, struct writeback_control *wbc, void *data)
{
	return (zpl_putpage(&pp->page, wbc, data));
}
#endif

static inline int
zpl_write_cache_pages(struct address_space *mapping,
    struct writeback_control *wbc, zpl_putpage_arg_t *zpa)
{
	int result;

#ifdef HAVE_WRITEPAGE_T_FOLIO
	result = write_cache_pages(mapping, wbc, zpl_putfolio, zpa);
#else
	result = write_cache_pages(mapping, wbc, zpl_putpage, zpa);
#endif
	return (result);
}
#else
static inline int
zpl_write_cache_pages(struct address_space *mapping,
    struct writeback_control *wbc, zpl_putpage_arg_t *zpa)
{
	pgoff_t start = wbc->range_start >> PAGE_SHIFT;
	pgoff_t end = wbc->range_end >> PAGE_SHIFT;

	struct folio_batch fbatch;
	folio_batch_init(&fbatch);

	/*
	 * This atomically (-ish) tags all DIRTY pages in the range with
	 * TOWRITE, allowing users to continue dirtying or undirtying pages
	 * while we get on with writeback, without us treading on each other.
	 */
	tag_pages_for_writeback(mapping, start, end);

	int err = 0;
	unsigned int npages;

	/*
	 * Grab references to the TOWRITE pages just flagged. This may not get
	 * all of them, so we do it in a loop until there are none left.
	 */
	while ((npages = filemap_get_folios_tag(mapping, &start, end,
	    PAGECACHE_TAG_TOWRITE, &fbatch)) != 0) {

		/* Loop over each page and write it out. */
		struct folio *folio;
		while ((folio = folio_batch_next(&fbatch)) != NULL) {
			folio_lock(folio);

			/*
			 * If writeback is already in progress, wait for it to
			 * finish, but with the folio unlocked. A syncing
			 * writeback only ends when zil_commit() has written
			 * its log record, and that commit may first need the
			 * range lock for an earlier write to this file (in
			 * zfs_get_data()). zfs_write() holds that range lock,
			 * and an assigned tx, while update_pages() takes the
			 * folio lock, so waiting here with the folio locked
			 * deadlocks the file and stops the txg from
			 * quiescing. Our reference keeps the folio while it
			 * is unlocked; recheck it once it's locked again.
			 */
			while (folio->mapping == mapping &&
			    folio_test_dirty(folio) &&
			    folio_test_writeback(folio)) {
				folio_unlock(folio);
				folio_wait_bit(folio, PG_writeback);
				folio_lock(folio);
			}

			/*
			 * If the folio has been remapped, or is no longer
			 * dirty, then there's nothing to do.
			 */
			if (folio->mapping != mapping ||
			    !folio_test_dirty(folio)) {
				folio_unlock(folio);
				continue;
			}

			/*
			 * Write it out and collect any error. zfs_putpage()
			 * will clear the TOWRITE and DIRTY flags, and return
			 * with the page unlocked.
			 */
			int ferr = zpl_putpage(&folio->page, wbc, zpa);
			if (err == 0 && ferr != 0)
				err = ferr;

			/* Housekeeping for the caller. */
			wbc->nr_to_write -= folio_nr_pages(folio);
		}

		/* Release any remaining references on the batch. */
		folio_batch_release(&fbatch);
	}

	return (err);
}
#endif

/*
 * Wait for the writeback under way in the range that wbc asks for, with no
 * page locked. Any AS_EIO and AS_ENOSPC stay set for the caller's own wait.
 */
static void
zpl_writepages_wait(struct address_space *mapping,
    struct writeback_control *wbc)
{
#ifdef HAVE_FILEMAP_FDATAWAIT_RANGE_KEEP_ERRORS
	if (!wbc->range_cyclic) {
		(void) filemap_fdatawait_range_keep_errors(mapping,
		    wbc->range_start, wbc->range_end);
		return;
	}
#endif
	(void) filemap_fdatawait_keep_errors(mapping);
}

/*
 * Commit what zpl_writepages() logged, so its syncing writebacks can end.
 */
static int
zpl_writepages_commit(zfsvfs_t *zfsvfs, znode_t *zp)
{
	int error;

	if ((error = zpl_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		return (error);

	if (zfsvfs->z_log != NULL) {
		/*
		 * We don't want to block here if the pool suspends, because
		 * this is not a syncing op by itself, but might be part of one
		 * that the caller will coordinate.
		 */
		error = -zil_commit_flags(zfsvfs->z_log, zp->z_id,
		    ZIL_COMMIT_NOW);
	}

	zpl_exit(zfsvfs, FTAG);
	return (error);
}

static int
zpl_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	znode_t		*zp = ITOZ(mapping->host);
	zfsvfs_t	*zfsvfs = ITOZSB(mapping->host);
	enum writeback_sync_modes sync_mode;
	int result;

	if ((result = zpl_enter(zfsvfs, FTAG)) != 0)
		return (result);
	if (zfsvfs->z_os->os_sync == ZFS_SYNC_ALWAYS)
		wbc->sync_mode = WB_SYNC_ALL;
	zpl_exit(zfsvfs, FTAG);
	sync_mode = wbc->sync_mode;

	/*
	 * We don't want to run write_cache_pages() in SYNC mode here, because
	 * that would make putpage() wait for a single page to be committed to
	 * disk every single time, resulting in atrocious performance. Instead
	 * we run it once in non-SYNC mode so that the ZIL gets all the data,
	 * and then we commit it all in one go.
	 */
	zpl_putpage_arg_t zpa = {
		.zpa_for_sync = (sync_mode == WB_SYNC_ALL),
	};
	wbc->sync_mode = WB_SYNC_NONE;
	result = zpl_write_cache_pages(mapping, wbc, &zpa);
	if (sync_mode != wbc->sync_mode) {
		/*
		 * If zil_commit_flags() failed, it's unclear what state things
		 * are currently in. putpage() has written back out what it can
		 * to the DMU, but it may not be on disk. We have little choice
		 * but to escape.
		 */
		if ((result = zpl_writepages_commit(zfsvfs, zp)) != 0) {
			wbc->sync_mode = sync_mode;
			return (result);
		}

		/*
		 * We need a second pass (we can't just return after the
		 * commit) because the first, in non-SYNC mode, skips pages
		 * already under writeback and may stop early (see the
		 * implementation of write_cache_pages() for details). That
		 * being said, this is a no-op in most cases.
		 *
		 * The second pass doesn't run in SYNC mode either: there,
		 * write_cache_pages() waits for a page's writeback with the
		 * page locked. A syncing writeback ends only once zil_commit()
		 * has run, and that may need the range lock for an earlier
		 * write, in zfs_get_data(). zfs_write() holds that range lock,
		 * and an assigned tx, while update_pages() locks the page, so
		 * that wait deadlocks the file and stops the txg from
		 * quiescing (#20227). Instead, wait for writeback already
		 * under way with no page locked, write out in non-SYNC mode
		 * what is still dirty, and commit that too. A page that goes
		 * under writeback again after our wait was taken by another
		 * writeback, with its current contents; our caller waits for
		 * that, as after any WB_SYNC_ALL writepages.
		 *
		 * Apart from that wait, this pass has to do what SYNC mode
		 * does in write_cache_pages():
		 *
		 * - Go on after a page that can't be written, and return the
		 *   first error at the end. Non-SYNC mode stops there, and
		 *   nobody would write the pages after it: on unmount, they
		 *   would be lost.
		 * - Write the pages that are dirty now, not those dirtied
		 *   while the pass runs: tagged_writepages.
		 * - Ignore the page budget in nr_to_write. But with
		 *   sync=always our caller may be the flusher in WB_SYNC_NONE
		 *   mode, which works out from nr_to_write how many pages we
		 *   wrote. So hand its own budget back, less the pages this
		 *   pass wrote. That may be negative, as after any WB_SYNC_ALL
		 *   pass.
		 *
		 * Commit whatever was written, also after an error: our caller
		 * waits for those pages, and without a commit that takes until
		 * the txg syncs.
		 */
		long nr_to_write = wbc->nr_to_write, written;
		unsigned int tagged_writepages = wbc->tagged_writepages;

		zpl_writepages_wait(mapping, wbc);
		zpa.zpa_keep_going = B_TRUE;
		wbc->nr_to_write = LONG_MAX;
		wbc->tagged_writepages = 1;
		result = zpl_write_cache_pages(mapping, wbc, &zpa);
		if (result == 0)
			result = zpa.zpa_error;
		written = LONG_MAX - wbc->nr_to_write;
		wbc->nr_to_write = nr_to_write - written;
		wbc->tagged_writepages = tagged_writepages;
		wbc->sync_mode = sync_mode;

		if (written != 0) {
			int error = zpl_writepages_commit(zfsvfs, zp);
			if (result == 0)
				result = error;
		}
	}
	return (result);
}

#ifdef HAVE_VFS_WRITEPAGE
/*
 * Write out dirty pages to the ARC, this function is only required to
 * support mmap(2).  Mapped pages may be dirtied by memory operations
 * which never call .write().  These dirty pages are kept in sync with
 * the ARC buffers via this hook.
 */
static int
zpl_writepage(struct page *pp, struct writeback_control *wbc)
{
	if (ITOZSB(pp->mapping->host)->z_os->os_sync == ZFS_SYNC_ALWAYS)
		wbc->sync_mode = WB_SYNC_ALL;

	zpl_putpage_arg_t zpa = {
		.zpa_for_sync = (wbc->sync_mode == WB_SYNC_ALL),
	};

	return (zpl_putpage(pp, wbc, &zpa));
}
#endif

/*
 * The flag combination which matches the behavior of zfs_space() is
 * FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE.  The FALLOC_FL_PUNCH_HOLE
 * flag was introduced in the 2.6.38 kernel.
 *
 * The original mode=0 (allocate space) behavior can be reasonably emulated
 * by checking if enough space exists and creating a sparse file, as real
 * persistent space reservation is not possible due to COW, snapshots, etc.
 */
static long
zpl_fallocate_common(struct inode *ip, int mode, loff_t offset, loff_t len)
{
	cred_t *cr = CRED();
	znode_t *zp = ITOZ(ip);
	zfsvfs_t *zfsvfs = ITOZSB(ip);
	loff_t olen;
	fstrans_cookie_t cookie;
	int error = 0;

	int test_mode = FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE;

	if ((mode & ~(FALLOC_FL_KEEP_SIZE | test_mode)) != 0)
		return (-EOPNOTSUPP);

	if (offset < 0 || len <= 0)
		return (-EINVAL);

	spl_inode_lock(ip);
	olen = i_size_read(ip);

	crhold(cr);
	cookie = spl_fstrans_mark();
	if (mode & (test_mode)) {
		flock64_t bf;

		if (mode & FALLOC_FL_KEEP_SIZE) {
			/*
			 * At EOF the clamp below makes len zero,
			 * which zfs_space() treats as a truncate
			 * to offset. That would discard a
			 * concurrent extending write that grew
			 * the file after olen was read.
			 */
			if (offset >= olen)
				goto out_unmark;

			if (offset + len > olen)
				len = olen - offset;
		}
		bf.l_type = F_WRLCK;
		bf.l_whence = SEEK_SET;
		bf.l_start = offset;
		bf.l_len = len;
		bf.l_pid = 0;

		error = -zfs_space(zp, F_FREESP, &bf, O_RDWR, offset, cr);
	} else if ((mode & ~FALLOC_FL_KEEP_SIZE) == 0) {
		unsigned int percent = zfs_fallocate_reserve_percent;
		struct kstatfs statfs;

		/* Legacy mode, disable fallocate compatibility. */
		if (percent == 0) {
			error = -EOPNOTSUPP;
			goto out_unmark;
		}

		/*
		 * Use zfs_statvfs() instead of dmu_objset_space() since it
		 * also checks project quota limits, which are relevant here.
		 */
		error = -zfs_statvfs(ip, &statfs);
		if (error)
			goto out_unmark;

		/*
		 * Shrink available space a bit to account for overhead/races.
		 * We know the product previously fit into availbytes from
		 * dmu_objset_space(), so the smaller product will also fit.
		 */
		if (len > statfs.f_bavail * (statfs.f_bsize * 100 / percent)) {
			error = -ENOSPC;
			goto out_unmark;
		}
		if (!(mode & FALLOC_FL_KEEP_SIZE) && offset + len > olen) {
			error = zpl_enter_verify_zp(zfsvfs, zp, FTAG);
			if (error)
				goto out_unmark;

			/*
			 * zfs_extend() never shrinks the file, so it
			 * keeps a concurrent extending write that
			 * already grew the file past offset + len.
			 */
			error = -zfs_extend(zp, offset + len, B_TRUE);
			zfs_exit(zfsvfs, FTAG);
		}
	}
out_unmark:
	spl_fstrans_unmark(cookie);
	spl_inode_unlock(ip);

	crfree(cr);

	return (error);
}

static long
zpl_fallocate(struct file *filp, int mode, loff_t offset, loff_t len)
{
	return zpl_fallocate_common(file_inode(filp),
	    mode, offset, len);
}

static int
zpl_ioctl_getversion(struct file *filp, void __user *arg)
{
	uint32_t generation = file_inode(filp)->i_generation;

	return (copy_to_user(arg, &generation, sizeof (generation)));
}

static int
zpl_fadvise(struct file *filp, loff_t offset, loff_t len, int advice)
{
	struct inode *ip = file_inode(filp);
	znode_t *zp = ITOZ(ip);
	zfsvfs_t *zfsvfs = ITOZSB(ip);
	objset_t *os;
	int error = 0;

	if (S_ISFIFO(ip->i_mode))
		return (-ESPIPE);

	if (offset < 0 || len < 0)
		return (-EINVAL);

	if ((error = zpl_enter_verify_zp(zfsvfs, zp, FTAG)) != 0)
		return (error);

	os = zfsvfs->z_os;

	if (advice == POSIX_FADV_WILLNEED) {
		loff_t rlen = len ? len : i_size_read(ip) - offset;
		dmu_prefetch_user(os, zp->z_id, 0, offset, rlen,
		    ZIO_PRIORITY_ASYNC_READ);
		if (!zn_has_cached_data(zp, offset, offset + rlen - 1)) {
			zfs_exit(zfsvfs, FTAG);
			return (error);
		}
	}

#ifdef HAVE_GENERIC_FADVISE
	error = generic_fadvise(filp, offset, len, advice);
#endif

	if (error == 0 && advice == POSIX_FADV_DONTNEED) {
		loff_t rlen = len ? len : i_size_read(ip) - offset;
		dmu_evict_range(os, zp->z_id, offset, rlen);
	}

	zfs_exit(zfsvfs, FTAG);

	return (error);
}

#define	ZFS_FL_USER_VISIBLE	(FS_FL_USER_VISIBLE | FS_PROJINHERIT_FL)
#define	ZFS_FL_USER_MODIFIABLE	(FS_FL_USER_MODIFIABLE | FS_PROJINHERIT_FL)


static struct {
	uint64_t zfs_flag;
	uint32_t fs_flag;
	uint32_t xflag;
} flags_lookup[] = {
	{ZFS_IMMUTABLE, FS_IMMUTABLE_FL, FS_XFLAG_IMMUTABLE},
	{ZFS_APPENDONLY, FS_APPEND_FL, FS_XFLAG_APPEND},
	{ZFS_NODUMP, FS_NODUMP_FL, FS_XFLAG_NODUMP},
	{ZFS_PROJINHERIT, FS_PROJINHERIT_FL, FS_XFLAG_PROJINHERIT}
};

static uint32_t
__zpl_ioctl_getflags(struct inode *ip)
{
	uint64_t zfs_flags = ITOZ(ip)->z_pflags;
	uint32_t ioctl_flags = 0;
	for (int i = 0; i < ARRAY_SIZE(flags_lookup); i++)
		if (zfs_flags & flags_lookup[i].zfs_flag)
			ioctl_flags |= flags_lookup[i].fs_flag;

	return (ioctl_flags);
}

static uint32_t
__zpl_ioctl_getxflags(struct inode *ip)
{
	uint64_t zfs_flags = ITOZ(ip)->z_pflags;
	uint32_t ioctl_flags = 0;

	for (int i = 0; i < ARRAY_SIZE(flags_lookup); i++)
		if (zfs_flags & flags_lookup[i].zfs_flag)
			ioctl_flags |= flags_lookup[i].xflag;

	return (ioctl_flags);
}

/*
 * Map zfs file z_pflags (xvattr_t) to linux file attributes. Only file
 * attributes common to both Linux and Solaris are mapped.
 */
static int
zpl_ioctl_getflags(struct file *filp, void __user *arg)
{
	uint32_t flags;
	int err;

	flags = __zpl_ioctl_getflags(file_inode(filp));
	flags = flags & ZFS_FL_USER_VISIBLE;
	err = copy_to_user(arg, &flags, sizeof (flags));

	return (err);
}

/*
 * fchange() is a helper macro to detect if we have been asked to change a
 * flag. This is ugly, but the requirement that we do this is a consequence of
 * how the Linux file attribute interface was designed. Another consequence is
 * that concurrent modification of files suffers from a TOCTOU race. Neither
 * are things we can fix without modifying the kernel-userland interface, which
 * is outside of our jurisdiction.
 */

#define	fchange(f0, f1, b0, b1) (!((f0) & (b0)) != !((f1) & (b1)))

static int
__zpl_ioctl_setflags(struct inode *ip, uint32_t ioctl_flags, xvattr_t *xva)
{
	uint64_t zfs_flags = ITOZ(ip)->z_pflags;
	xoptattr_t *xoap;

	if (ioctl_flags & ~(FS_IMMUTABLE_FL | FS_APPEND_FL | FS_NODUMP_FL |
	    FS_PROJINHERIT_FL))
		return (-EOPNOTSUPP);

	if (ioctl_flags & ~ZFS_FL_USER_MODIFIABLE)
		return (-EACCES);

	if ((fchange(ioctl_flags, zfs_flags, FS_IMMUTABLE_FL, ZFS_IMMUTABLE) ||
	    fchange(ioctl_flags, zfs_flags, FS_APPEND_FL, ZFS_APPENDONLY)) &&
	    !capable(CAP_LINUX_IMMUTABLE))
		return (-EPERM);

	if (!zpl_inode_owner_or_capable(zfs_init_idmap, ip))
		return (-EACCES);

	xva_init(xva);
	xoap = xva_getxoptattr(xva);

#define	FLAG_CHANGE(iflag, zflag, xflag, xfield)	do {	\
	if (((ioctl_flags & (iflag)) && !(zfs_flags & (zflag))) ||	\
	    ((zfs_flags & (zflag)) && !(ioctl_flags & (iflag)))) {	\
		XVA_SET_REQ(xva, (xflag));	\
		(xfield) = ((ioctl_flags & (iflag)) != 0);	\
	}	\
} while (0)

	FLAG_CHANGE(FS_IMMUTABLE_FL, ZFS_IMMUTABLE, XAT_IMMUTABLE,
	    xoap->xoa_immutable);
	FLAG_CHANGE(FS_APPEND_FL, ZFS_APPENDONLY, XAT_APPENDONLY,
	    xoap->xoa_appendonly);
	FLAG_CHANGE(FS_NODUMP_FL, ZFS_NODUMP, XAT_NODUMP,
	    xoap->xoa_nodump);
	FLAG_CHANGE(FS_PROJINHERIT_FL, ZFS_PROJINHERIT, XAT_PROJINHERIT,
	    xoap->xoa_projinherit);

#undef	FLAG_CHANGE

	return (0);
}

static int
__zpl_ioctl_setxflags(struct inode *ip, uint32_t ioctl_flags, xvattr_t *xva)
{
	uint64_t zfs_flags = ITOZ(ip)->z_pflags;
	xoptattr_t *xoap;

	if (ioctl_flags & ~(FS_XFLAG_IMMUTABLE | FS_XFLAG_APPEND |
	    FS_XFLAG_NODUMP | FS_XFLAG_PROJINHERIT))
		return (-EOPNOTSUPP);

	if ((fchange(ioctl_flags, zfs_flags, FS_XFLAG_IMMUTABLE,
	    ZFS_IMMUTABLE) ||
	    fchange(ioctl_flags, zfs_flags, FS_XFLAG_APPEND, ZFS_APPENDONLY)) &&
	    !capable(CAP_LINUX_IMMUTABLE))
		return (-EPERM);

	if (!zpl_inode_owner_or_capable(zfs_init_idmap, ip))
		return (-EACCES);

	xva_init(xva);
	xoap = xva_getxoptattr(xva);

#define	FLAG_CHANGE(iflag, zflag, xflag, xfield)	do {	\
	if (((ioctl_flags & (iflag)) && !(zfs_flags & (zflag))) ||	\
	    ((zfs_flags & (zflag)) && !(ioctl_flags & (iflag)))) {	\
		XVA_SET_REQ(xva, (xflag));	\
		(xfield) = ((ioctl_flags & (iflag)) != 0);	\
	}	\
} while (0)

	FLAG_CHANGE(FS_XFLAG_IMMUTABLE, ZFS_IMMUTABLE, XAT_IMMUTABLE,
	    xoap->xoa_immutable);
	FLAG_CHANGE(FS_XFLAG_APPEND, ZFS_APPENDONLY, XAT_APPENDONLY,
	    xoap->xoa_appendonly);
	FLAG_CHANGE(FS_XFLAG_NODUMP, ZFS_NODUMP, XAT_NODUMP,
	    xoap->xoa_nodump);
	FLAG_CHANGE(FS_XFLAG_PROJINHERIT, ZFS_PROJINHERIT, XAT_PROJINHERIT,
	    xoap->xoa_projinherit);

#undef	FLAG_CHANGE

	return (0);
}

static int
zpl_ioctl_setflags(struct file *filp, void __user *arg)
{
	struct inode *ip = file_inode(filp);
	uint32_t flags;
	cred_t *cr = CRED();
	xvattr_t xva;
	int err;
	fstrans_cookie_t cookie;

	if (copy_from_user(&flags, arg, sizeof (flags)))
		return (-EFAULT);

	err = __zpl_ioctl_setflags(ip, flags, &xva);
	if (err)
		return (err);

	crhold(cr);
	cookie = spl_fstrans_mark();
	err = -zfs_setattr(ITOZ(ip), (vattr_t *)&xva, 0, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);

	return (err);
}

static int
zpl_ioctl_getxattr(struct file *filp, void __user *arg)
{
	zfsxattr_t fsx = { 0 };
	struct inode *ip = file_inode(filp);
	int err;

	fsx.fsx_xflags = __zpl_ioctl_getxflags(ip);
	fsx.fsx_projid = ITOZ(ip)->z_projid;
	err = copy_to_user(arg, &fsx, sizeof (fsx));

	return (err);
}

static int
zpl_ioctl_setxattr(struct file *filp, void __user *arg)
{
	struct inode *ip = file_inode(filp);
	zfsxattr_t fsx;
	cred_t *cr = CRED();
	xvattr_t xva;
	xoptattr_t *xoap;
	int err;
	fstrans_cookie_t cookie;

	if (copy_from_user(&fsx, arg, sizeof (fsx)))
		return (-EFAULT);

	if (!zpl_is_valid_projid(fsx.fsx_projid))
		return (-EINVAL);

	err = __zpl_ioctl_setxflags(ip, fsx.fsx_xflags, &xva);
	if (err)
		return (err);

	xoap = xva_getxoptattr(&xva);
	XVA_SET_REQ(&xva, XAT_PROJID);
	xoap->xoa_projid = fsx.fsx_projid;

	crhold(cr);
	cookie = spl_fstrans_mark();
	err = -zfs_setattr(ITOZ(ip), (vattr_t *)&xva, 0, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);

	return (err);
}

/*
 * Expose Additional File Level Attributes of ZFS.
 */
static int
zpl_ioctl_getdosflags(struct file *filp, void __user *arg)
{
	struct inode *ip = file_inode(filp);
	uint64_t dosflags = ITOZ(ip)->z_pflags;
	dosflags &= ZFS_DOS_FL_USER_VISIBLE;
	int err = copy_to_user(arg, &dosflags, sizeof (dosflags));

	return (err);
}

static int
__zpl_ioctl_setdosflags(struct inode *ip, uint64_t ioctl_flags, xvattr_t *xva)
{
	uint64_t zfs_flags = ITOZ(ip)->z_pflags;
	xoptattr_t *xoap;

	if (ioctl_flags & (~ZFS_DOS_FL_USER_VISIBLE))
		return (-EOPNOTSUPP);

	if ((fchange(ioctl_flags, zfs_flags, ZFS_IMMUTABLE, ZFS_IMMUTABLE) ||
	    fchange(ioctl_flags, zfs_flags, ZFS_APPENDONLY, ZFS_APPENDONLY)) &&
	    !capable(CAP_LINUX_IMMUTABLE))
		return (-EPERM);

	if (!zpl_inode_owner_or_capable(zfs_init_idmap, ip))
		return (-EACCES);

	xva_init(xva);
	xoap = xva_getxoptattr(xva);

#define	FLAG_CHANGE(iflag, xflag, xfield)	do {	\
	if (((ioctl_flags & (iflag)) && !(zfs_flags & (iflag))) ||	\
	    ((zfs_flags & (iflag)) && !(ioctl_flags & (iflag)))) {	\
		XVA_SET_REQ(xva, (xflag));	\
		(xfield) = ((ioctl_flags & (iflag)) != 0);	\
	}	\
} while (0)

	FLAG_CHANGE(ZFS_IMMUTABLE, XAT_IMMUTABLE, xoap->xoa_immutable);
	FLAG_CHANGE(ZFS_APPENDONLY, XAT_APPENDONLY, xoap->xoa_appendonly);
	FLAG_CHANGE(ZFS_NODUMP, XAT_NODUMP, xoap->xoa_nodump);
	FLAG_CHANGE(ZFS_READONLY, XAT_READONLY, xoap->xoa_readonly);
	FLAG_CHANGE(ZFS_HIDDEN, XAT_HIDDEN, xoap->xoa_hidden);
	FLAG_CHANGE(ZFS_SYSTEM, XAT_SYSTEM, xoap->xoa_system);
	FLAG_CHANGE(ZFS_ARCHIVE, XAT_ARCHIVE, xoap->xoa_archive);
	FLAG_CHANGE(ZFS_NOUNLINK, XAT_NOUNLINK, xoap->xoa_nounlink);
	FLAG_CHANGE(ZFS_REPARSE, XAT_REPARSE, xoap->xoa_reparse);
	FLAG_CHANGE(ZFS_OFFLINE, XAT_OFFLINE, xoap->xoa_offline);
	FLAG_CHANGE(ZFS_SPARSE, XAT_SPARSE, xoap->xoa_sparse);

#undef	FLAG_CHANGE

	return (0);
}

/*
 * Set Additional File Level Attributes of ZFS.
 */
static int
zpl_ioctl_setdosflags(struct file *filp, void __user *arg)
{
	struct inode *ip = file_inode(filp);
	uint64_t dosflags;
	cred_t *cr = CRED();
	xvattr_t xva;
	int err;
	fstrans_cookie_t cookie;

	if (copy_from_user(&dosflags, arg, sizeof (dosflags)))
		return (-EFAULT);

	err = __zpl_ioctl_setdosflags(ip, dosflags, &xva);
	if (err)
		return (err);

	crhold(cr);
	cookie = spl_fstrans_mark();
	err = -zfs_setattr(ITOZ(ip), (vattr_t *)&xva, 0, cr);
	spl_fstrans_unmark(cookie);
	crfree(cr);

	return (err);
}

static int
zpl_ioctl_rewrite(struct file *filp, void __user *arg)
{
	struct inode *ip = file_inode(filp);
	zfs_rewrite_args_t args;
	fstrans_cookie_t cookie;
	int err;

	if (copy_from_user(&args, arg, sizeof (args)))
		return (-EFAULT);

	if (unlikely(!(filp->f_mode & FMODE_WRITE)))
		return (-EBADF);

	cookie = spl_fstrans_mark();
	err = -zfs_rewrite(ITOZ(ip), args.off, args.len, args.flags, args.arg);
	spl_fstrans_unmark(cookie);

	return (err);
}

/*
 * Linux 6.9 added FS_IOC_GETFSUUID, together with super_set_uuid(), and
 * serves the ioctl in the VFS, from sb->s_uuid, before it calls the
 * ioctl handler of the filesystem.  On older kernels ZFS must serve the
 * ioctl itself, from the same field, which zfs_domount() sets, unless
 * the field is null (zfs_sb_uuid=0).  The headers of those kernels do
 * not have the definitions, so supply them here.
 *
 * super_set_uuid() alone does not mean the VFS serves the ioctl: stable
 * kernels (6.6.y, and Ubuntu 24.04's 6.8.0-150 and later) backported
 * super_set_uuid() without the VFS handler.  So keep the handler on all
 * kernels.  Where the VFS serves the ioctl, it is never called.
 *
 * The handler covers the files and directories of the filesystem.  The
 * .zfs control directory has its own file operations without an ioctl
 * handler, so the ioctl fails with ENOTTY there, where the VFS of newer
 * kernels serves it.
 */
#ifndef FS_IOC_GETFSUUID
struct fsuuid2 {
	__u8	len;
	__u8	uuid[16];
};

#define	FS_IOC_GETFSUUID	_IOR(0x15, 0, struct fsuuid2)
#endif

static int
zpl_ioctl_getfsuuid(struct file *filp, void __user *arg)
{
	struct super_block *sb = file_inode(filp)->i_sb;
	struct fsuuid2 fu = { .len = sizeof (sb->s_uuid) };

	/* No UUID (zfs_sb_uuid=0): fail like the VFS of newer kernels. */
	if (uuid_is_null(&sb->s_uuid))
		return (-ENOTTY);

	memcpy(fu.uuid, &sb->s_uuid, sizeof (sb->s_uuid));

	if (copy_to_user(arg, &fu, sizeof (fu)))
		return (-EFAULT);

	return (0);
}

static long
zpl_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case FS_IOC_GETVERSION:
		return (zpl_ioctl_getversion(filp, (void *)arg));
	case FS_IOC_GETFSUUID:
		return (zpl_ioctl_getfsuuid(filp, (void *)arg));
	case FS_IOC_GETFLAGS:
		return (zpl_ioctl_getflags(filp, (void *)arg));
	case FS_IOC_SETFLAGS:
		return (zpl_ioctl_setflags(filp, (void *)arg));
	case ZFS_IOC_FSGETXATTR:
		return (zpl_ioctl_getxattr(filp, (void *)arg));
	case ZFS_IOC_FSSETXATTR:
		return (zpl_ioctl_setxattr(filp, (void *)arg));
	case ZFS_IOC_GETDOSFLAGS:
		return (zpl_ioctl_getdosflags(filp, (void *)arg));
	case ZFS_IOC_SETDOSFLAGS:
		return (zpl_ioctl_setdosflags(filp, (void *)arg));
	case ZFS_IOC_REWRITE:
		return (zpl_ioctl_rewrite(filp, (void *)arg));
	default:
		return (-ENOTTY);
	}
}

#ifdef CONFIG_COMPAT
static long
zpl_compat_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case FS_IOC32_GETVERSION:
		cmd = FS_IOC_GETVERSION;
		break;
	case FS_IOC32_GETFLAGS:
		cmd = FS_IOC_GETFLAGS;
		break;
	case FS_IOC32_SETFLAGS:
		cmd = FS_IOC_SETFLAGS;
		break;
	/*
	 * Since Linux 5.13 the compat ioctl system call turns
	 * FS_IOC32_[GS]ETFLAGS into FS_IOC_[GS]ETFLAGS itself, before it
	 * calls this handler.  The handlers copy 32 bits either way.
	 */
	case FS_IOC_GETFLAGS:
	case FS_IOC_SETFLAGS:
	/* struct fsxattr has the same layout in 32-bit and 64-bit mode. */
	case ZFS_IOC_FSGETXATTR:
	case ZFS_IOC_FSSETXATTR:
	case FS_IOC_GETFSUUID:
		/* The ioctl is the same in 32-bit and 64-bit mode. */
		break;
	default:
		return (-ENOTTY);
	}
	return (zpl_ioctl(filp, cmd, (unsigned long)compat_ptr(arg)));
}
#endif /* CONFIG_COMPAT */

const struct address_space_operations zpl_address_space_operations = {
#ifdef HAVE_VFS_READPAGES
	.readpages	= zpl_readpages,
#else
	.readahead	= zpl_readahead,
#endif
#ifdef HAVE_VFS_READ_FOLIO
	.read_folio	= zpl_read_folio,
#else
	.readpage	= zpl_readpage,
#endif
#ifdef HAVE_VFS_WRITEPAGE
	.writepage	= zpl_writepage,
#endif
	.writepages	= zpl_writepages,
	.direct_IO	= zpl_direct_IO,
#ifdef HAVE_VFS_SET_PAGE_DIRTY_NOBUFFERS
	.set_page_dirty = __set_page_dirty_nobuffers,
#endif
#ifdef HAVE_VFS_FILEMAP_DIRTY_FOLIO
	.dirty_folio	= filemap_dirty_folio,
#endif
#ifdef HAVE_VFS_MIGRATE_FOLIO
	.migrate_folio	= migrate_folio,
#elif defined(HAVE_VFS_MIGRATEPAGE)
	.migratepage	= migrate_page,
#endif
};

const struct file_operations zpl_file_operations = {
	.open		= zpl_open,
	.release	= zpl_release,
	.llseek		= zpl_llseek,
	.read_iter	= zpl_iter_read,
	.write_iter	= zpl_iter_write,
#ifdef HAVE_COPY_SPLICE_READ
	.splice_read	= copy_splice_read,
#else
	.splice_read	= generic_file_splice_read,
#endif
	.splice_write	= iter_file_splice_write,
	.mmap		= zpl_mmap,
	.fsync		= zpl_fsync,
	.fallocate	= zpl_fallocate,
	.setlease	= generic_setlease,
	.copy_file_range	= zpl_copy_file_range,
#ifdef HAVE_VFS_CLONE_FILE_RANGE
	.clone_file_range	= zpl_clone_file_range,
#endif
#ifdef HAVE_VFS_REMAP_FILE_RANGE
	.remap_file_range	= zpl_remap_file_range,
#endif
#ifdef HAVE_VFS_DEDUPE_FILE_RANGE
	.dedupe_file_range	= zpl_dedupe_file_range,
#endif
	.fadvise	= zpl_fadvise,
#ifdef HAVE_VFS_FOP_FLAGS
	.fop_flags	=
#ifdef FOP_DIO_PARALLEL_WRITE
	/*
	 * Writes are serialized by the znode's own per-range lock rather
	 * than by i_rwsem, so non-overlapping O_DIRECT writes need no
	 * further serialization from the VFS or from io_uring.
	 */
	    FOP_DIO_PARALLEL_WRITE |
#endif
#ifdef FOP_DONTCACHE
	    FOP_DONTCACHE |
#endif
	    0,
#endif
	.unlocked_ioctl	= zpl_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= zpl_compat_ioctl,
#endif
};

const struct file_operations zpl_dir_file_operations = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= zpl_iterate,
	.fsync		= zpl_fsync,
	.setlease	= generic_setlease,
	.unlocked_ioctl = zpl_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl   = zpl_compat_ioctl,
#endif
};

module_param(zfs_fallocate_reserve_percent, uint, 0644);
MODULE_PARM_DESC(zfs_fallocate_reserve_percent,
	"Percentage of length to use for the available capacity check");
