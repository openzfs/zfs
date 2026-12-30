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
 * Copyright (c) 2005, 2010, Oracle and/or its affiliates. All rights reserved.
 * Copyright (c) 2012, 2015 by Delphix. All rights reserved.
 * Copyright (c) 2017, Intel Corporation.
 * Copyright (c) 2024-2025, Klara, Inc.
 */

/*
 * ZFS fault injection
 *
 * To handle fault injection, we keep track of a series of zinject_record_t
 * structures which describe which logical block(s) should be injected with a
 * fault.  These are kept in a global list.  Each record corresponds to a given
 * spa_t and maintains a special hold on the spa_t so that it cannot be deleted
 * or exported while the injection record exists.
 *
 * Device level injection is done using the 'zi_guid' field.  If this is set, it
 * means that the error is destined for a particular device, not a piece of
 * data.
 *
 * This is a rather poor data structure and algorithm, but we don't expect more
 * than a few faults at any one time, so it should be sufficient for our needs.
 */

#include <sys/arc.h>
#include <sys/zio.h>
#include <sys/zinject.h>
#include <sys/zfs_ioctl.h>
#include <sys/vdev_impl.h>
#include <sys/dmu_objset.h>
#include <sys/dsl_dataset.h>
#include <sys/fs/zfs.h>

/*
 * Number of zinject handlers registered on the system, incremented and
 * decremented atomically so that it can be read without inject_lock held.
 *
 * Each injection hook below short circuits on this before touching
 * inject_lock, so callers do not need to test it themselves. inject_lock
 * is a single global rwlock and some hooks run for every zio, so taking
 * it even as a reader bounces its cache line between all CPUs.
 */
uint32_t zio_injection_enabled = 0;

/*
 * Data describing each zinject handler registered on the system, and
 * contains the list node linking the handler in the global zinject
 * handler list.
 *
 * The hooks below count matches and injections in zi_record holding
 * inject_lock only as RW_READER, so the counts are updated atomically,
 * except by the delay hook, which inject_delay_mtx already serializes.
 *
 * zi_spa_name is used in ZINJECT_DELAY_IMPORT/EXPORT, and FUNC_FAULT only
 */
typedef struct inject_handler {
	int			zi_id;
	spa_t			*zi_spa;
	char			*zi_spa_name;
	zinject_record_t	zi_record;
	uint64_t		*zi_lanes;
	int			zi_next_lane;
	list_t			zi_held;	/* zio_inject_held_t */
	list_node_t		zi_link;
} inject_handler_t;

/*
 * A zio held by a ZINJECT_DEVICE_HOLD handler at a ZINJECT_POINT_HOLD()
 * point, on the handler's zi_held list, which inject_lock protects.
 */
typedef struct zio_inject_held {
	zio_t		*zh_zio;
	list_node_t	zh_link;
} zio_inject_held_t;

static boolean_t zio_match_iotype(zio_t *zio, uint32_t iotype);

/*
 * Whether zio has the priority a device handler picks ("-Q"): for device
 * handlers, zi_level holds the zio priority plus one, or 0 for any.  An
 * event without a zio, such as a device open, matches only 0.
 */
static boolean_t
zio_match_priority(const zio_t *zio, const zinject_record_t *record)
{
	if (record->zi_level == 0)
		return (B_TRUE);
	return (zio != NULL && zio->io_priority == record->zi_level - 1);
}

/*
 * List of all zinject handlers registered on the system, protected by
 * the inject_lock defined below.
 */
static list_t inject_handlers;

/*
 * This protects insertion into, and traversal of, the inject handler
 * list defined above; as well as the inject_delay_count. Any time a
 * handler is inserted or removed from the list, this lock should be
 * taken as a RW_WRITER; and any time traversal is done over the list
 * (without modification to it) this lock should be taken as a RW_READER.
 */
static krwlock_t inject_lock;

/*
 * Number of registered zinject delay handlers. Modified only under
 * inject_lock as RW_WRITER, but like zio_injection_enabled it may be read
 * without the lock; a read used to then walk the list must still take it.
 */
static uint32_t inject_delay_count = 0;

/*
 * This lock is used only in zio_handle_io_delay(), refer to the comment
 * in that function for more details.
 */
static kmutex_t inject_delay_mtx;

/*
 * Used to assign unique identifying numbers to each new zinject handler.
 */
static int inject_next_id = 1;

/*
 * Lock for inject_event_cv and inject_event_count.
 */
static kmutex_t inject_event_mtx;

/*
 * Number of injection events so far.
 */
static uint64_t inject_event_count;

/*
 * Broadcasts injection events to waiters.
 */
static kcondvar_t inject_event_cv;

static void zio_inject_notify(void);

/*
 * Test if the requested frequency was triggered
 */
static boolean_t
freq_triggered(uint32_t frequency)
{
	/*
	 * zero implies always (100%)
	 */
	if (frequency == 0)
		return (B_TRUE);

	/*
	 * Note: we still handle legacy (unscaled) frequency values
	 */
	uint32_t maximum = (frequency <= 100) ? 100 : ZI_PERCENTAGE_MAX;

	return (random_in_range(maximum) < frequency);
}

/*
 * Returns true if the given record matches the I/O in progress.
 */
static boolean_t
zio_match_handler(const zbookmark_phys_t *zb, uint64_t type, int dva,
    zinject_record_t *record, int error)
{
	boolean_t matched = B_FALSE;
	boolean_t injected = B_FALSE;

	/*
	 * Check for a match against the MOS, which is based on type
	 */
	if (zb->zb_objset == DMU_META_OBJSET &&
	    record->zi_objset == DMU_META_OBJSET &&
	    record->zi_object == DMU_META_DNODE_OBJECT) {
		if (record->zi_type == DMU_OT_NONE ||
		    type == record->zi_type)
			matched = B_TRUE;
		goto done;
	}

	/*
	 * Check for an exact match.
	 */
	if (zb->zb_objset == record->zi_objset &&
	    zb->zb_object == record->zi_object &&
	    zb->zb_level == record->zi_level &&
	    zb->zb_blkid >= record->zi_start &&
	    zb->zb_blkid <= record->zi_end &&
	    (record->zi_dvas == 0 ||
	    (dva != ZI_NO_DVA && (record->zi_dvas & (1ULL << dva)))) &&
	    error == record->zi_error) {
		matched = B_TRUE;
		goto done;
	}

done:
	if (matched) {
		atomic_inc_64(&record->zi_match_count);
		injected = freq_triggered(record->zi_freq);
	}

	if (injected) {
		atomic_inc_64(&record->zi_inject_count);
		zio_inject_notify();
	}

	return (injected);
}

#ifdef ZFS_INJECT_POINTS
static boolean_t
zio_inject_handler_exists(int id)
{
	inject_handler_t *handler;

	rw_enter(&inject_lock, RW_READER);
	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		if (handler->zi_id == id)
			break;
	}
	rw_exit(&inject_lock);

	return (handler != NULL);
}

/*
 * How a pause at an injection point ended.
 */
typedef enum zio_inject_pause_end {
	ZIO_INJECT_PAUSE_CLEARED,	/* the handler was removed */
	ZIO_INJECT_PAUSE_STOPPED,	/* zp_stop() returned B_TRUE */
	ZIO_INJECT_PAUSE_EXPIRED,	/* the handler's bound passed */
} zio_inject_pause_end_t;

/*
 * Block the calling thread until handler id is removed ("zinject -c"),
 * until the point's zp_stop() returns B_TRUE, or, if bound is not zero,
 * until bound nanoseconds have passed, and return which of these ended
 * it.  Removing a handler is an injection event, so wait on the event cv
 * and check again after each event.  zp_stop() is checked at least once
 * a second.
 */
static zio_inject_pause_end_t
zio_inject_pause(int id, const zio_inject_point_t *zp, hrtime_t bound)
{
	hrtime_t deadline = bound == 0 ? 0 : gethrtime() + bound;

	for (;;) {
		mutex_enter(&inject_event_mtx);
		uint64_t seen = inject_event_count;
		mutex_exit(&inject_event_mtx);

		if (!zio_inject_handler_exists(id))
			return (ZIO_INJECT_PAUSE_CLEARED);
		if (zp->zp_stop != NULL && zp->zp_stop(zp->zp_stop_arg))
			return (ZIO_INJECT_PAUSE_STOPPED);

		hrtime_t wakeup = gethrtime() + SEC2NSEC(1);
		if (deadline != 0) {
			if (gethrtime() >= deadline)
				return (ZIO_INJECT_PAUSE_EXPIRED);
			wakeup = MIN(wakeup, deadline);
		}

		mutex_enter(&inject_event_mtx);
		while (inject_event_count == seen) {
			if (cv_timedwait_hires(&inject_event_cv,
			    &inject_event_mtx, wakeup, MSEC2NSEC(1),
			    CALLOUT_FLAG_ABSOLUTE) < 0)
				break;
		}
		mutex_exit(&inject_event_mtx);
	}
}

/*
 * A bounded pause of handler id ended by its bound.  Count that as a
 * further injection, if the handler is still there, so that a test can
 * tell from the handler's INJECT count how its pauses ended.
 */
static void
zio_inject_pause_expired(int id)
{
	inject_handler_t *handler;

	rw_enter(&inject_lock, RW_WRITER);
	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		if (handler->zi_id == id) {
			handler->zi_record.zi_inject_count++;
			break;
		}
	}
	rw_exit(&inject_lock);

	if (handler != NULL)
		zio_inject_notify();
}

/*
 * Return B_TRUE if name is pool, or the name of a dataset in pool.
 */
static boolean_t
zinject_pool_match(const char *name, const char *pool)
{
	size_t len = strcspn(name, "/@#");

	return (strncmp(name, pool, len) == 0 && pool[len] == '\0');
}

/*
 * The injection point zp has been reached in pool spa.  If a
 * ZINJECT_FUNC_FAULT ("zinject -n") handler for the point matches, perform
 * its action:
 *
 * ZINJECT_POINT_ERROR	set *error to the handler's error and return 1.
 *			The handler is then removed, so the next hit
 *			succeeds and a test sees a failure followed by a
 *			success.
 * ZINJECT_POINT_DELAY	sleep for the handler's delay, then return 0.
 * ZINJECT_POINT_PAUSE	block until the handler is removed, until
 *			zp->zp_stop() returns B_TRUE (then set
 *			zp->zp_stopped), or until the handler's bound
 *			(zi_timer, if not zero) has passed, and return 0.
 *			A pause that ends by its bound is counted as a
 *			further injection, and the handler stays.
 *
 * Otherwise return 0.  Callers test zio_injection_enabled first; most
 * points do so through ZINJECT_POINT() and its variants (sys/zinject.h).
 *
 * Each action taken is an injection event, so "zinject -w" returns once a
 * thread has reached the point; for a pause, the thread is then blocked.
 */
int
zio_handle_point_injection(spa_t *spa, zio_inject_point_t *zp, int *error)
{
	return (zio_handle_point_injection_name(spa_name(spa), zp, error));
}

/*
 * As zio_handle_point_injection(), for a point reached without a pool
 * held, where there may be no spa_t: name is the name of the pool, or of
 * a dataset in it.  Handlers are matched by pool name and hold no
 * reference on the pool, so the name is all this needs.
 */
int
zio_handle_point_injection_name(const char *name, zio_inject_point_t *zp,
    int *error)
{
	const char *tag = zp->zp_name;
	inject_handler_t *handler;
	uint64_t action = ZINJECT_POINT_ERROR;
	hrtime_t delay = 0;
	int id = 0;
	int ret = 0;

	rw_enter(&inject_lock, RW_WRITER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		if (handler->zi_record.zi_cmd != ZINJECT_FUNC_FAULT ||
		    handler->zi_spa_name == NULL ||
		    !zinject_pool_match(name, handler->zi_spa_name) ||
		    strcmp(tag, handler->zi_record.zi_func) != 0)
			continue;

		handler->zi_record.zi_match_count++;
		/* At a hold point, device hold handlers act, not these. */
		if (zp->zp_zio != NULL ||
		    !freq_triggered(handler->zi_record.zi_freq))
			continue;

		handler->zi_record.zi_inject_count++;
		action = handler->zi_record.zi_type;
		delay = handler->zi_record.zi_timer;
		id = handler->zi_id;
		break;
	}
	if (handler != NULL && action == ZINJECT_POINT_ERROR) {
		*error = handler->zi_record.zi_error;
		ret = 1;
		list_remove(&inject_handlers, handler);
	}
	rw_exit(&inject_lock);

	if (handler == NULL)
		return (0);

	zio_inject_notify();

	switch (action) {
	case ZINJECT_POINT_ERROR:
		ASSERT3U(zio_injection_enabled, >, 0);
		atomic_dec_32(&zio_injection_enabled);

		ASSERT0P(handler->zi_spa);
		if (handler->zi_spa_name != NULL)
			spa_strfree(handler->zi_spa_name);

		list_destroy(&handler->zi_held);
		kmem_free(handler, sizeof (inject_handler_t));
		break;
	case ZINJECT_POINT_DELAY:
		zfs_sleep_until(gethrtime() + delay);
		break;
	case ZINJECT_POINT_PAUSE: {
		zio_inject_pause_end_t end;

		zfs_dbgmsg("zinject: handler %d paused at %s", id, tag);
		end = zio_inject_pause(id, zp, delay);
		zp->zp_stopped = (end == ZIO_INJECT_PAUSE_STOPPED);
		if (end == ZIO_INJECT_PAUSE_EXPIRED)
			zio_inject_pause_expired(id);
		zfs_dbgmsg("zinject: handler %d %s at %s", id,
		    end == ZIO_INJECT_PAUSE_STOPPED ? "stopped" :
		    end == ZIO_INJECT_PAUSE_EXPIRED ? "expired" : "resumed",
		    tag);
		break;
	}
	}

	return (ret);
}

/*
 * Whether a handler exists for the injection point point in the pool that
 * name (a pool or dataset name) is in.  This takes inject_lock as reader
 * only, so that a point nobody armed costs neither the writer lock nor
 * formatting its message.
 */
static boolean_t
zinject_point_armed(const char *name, const char *point)
{
	inject_handler_t *handler;

	rw_enter(&inject_lock, RW_READER);
	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		if (handler->zi_record.zi_cmd == ZINJECT_FUNC_FAULT &&
		    handler->zi_spa_name != NULL &&
		    zinject_pool_match(name, handler->zi_spa_name) &&
		    strcmp(point, handler->zi_record.zi_func) == 0)
			break;
	}
	rw_exit(&inject_lock);

	return (handler != NULL);
}

/*
 * If a handler for the point zp exists in the pool that name is in, log
 * that the point was reached ("zinject: POINT in NAME", followed by ": "
 * and fmt formatted, if fmt isn't NULL), then handle it as
 * zio_handle_point_injection_name() does.  Returns the injected error, or
 * 0.
 */
static int
zinject_point_va(const char *name, zio_inject_point_t *zp, const char *fmt,
    va_list adx)
{
	int error = 0;

	if (name == NULL || zp->zp_name == NULL ||
	    !zinject_point_armed(name, zp->zp_name))
		return (0);

	if (fmt != NULL) {
		char buf[256];

		(void) vsnprintf(buf, sizeof (buf), fmt, adx);
		zfs_dbgmsg("zinject: %s in %s: %s", zp->zp_name, name, buf);
	} else {
		zfs_dbgmsg("zinject: %s in %s", zp->zp_name, name);
	}
	(void) zio_handle_point_injection_name(name, zp, &error);

	return (error);
}

/* See ZINJECT_POINT(). */
int
zinject_point(spa_t *spa, const char *name, const char *fmt, ...)
{
	zio_inject_point_t zp = { .zp_name = name };
	va_list adx;
	int error;

	va_start(adx, fmt);
	error = zinject_point_va(spa_name(spa), &zp, fmt, adx);
	va_end(adx);

	return (error);
}

/* See ZINJECT_POINT_NAME(). */
int
zinject_point_name(const char *name, const char *point, const char *fmt,
    ...)
{
	zio_inject_point_t zp = { .zp_name = point };
	va_list adx;
	int error;

	va_start(adx, fmt);
	error = zinject_point_va(name, &zp, fmt, adx);
	va_end(adx);

	return (error);
}

/* See ZINJECT_POINT_STOP(). */
boolean_t
zinject_point_stop(spa_t *spa, const char *name,
    boolean_t (*stop)(void *), void *arg, const char *fmt, ...)
{
	zio_inject_point_t zp = {
		.zp_name = name,
		.zp_stop = stop,
		.zp_stop_arg = arg,
	};
	va_list adx;

	va_start(adx, fmt);
	(void) zinject_point_va(spa_name(spa), &zp, fmt, adx);
	va_end(adx);

	return (zp.zp_stopped);
}

/*
 * The ZINJECT_DEVICE_HOLD handler for zio at hold point name, if any.  The
 * caller holds inject_lock.
 */
static inject_handler_t *
zio_hold_handler(zio_t *zio, const char *name)
{
	inject_handler_t *handler;

	if (zio->io_vd == NULL)
		return (NULL);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		if (handler->zi_record.zi_cmd == ZINJECT_DEVICE_HOLD &&
		    handler->zi_spa == zio->io_spa &&
		    handler->zi_record.zi_guid == zio->io_vd->vdev_guid &&
		    strcmp(name, handler->zi_record.zi_func) == 0 &&
		    zio_match_iotype(zio, handler->zi_record.zi_iotype) &&
		    zio_match_priority(zio, &handler->zi_record))
			return (handler);
	}
	return (NULL);
}

/*
 * If a device hold handler matches zio at hold point name, put zio on the
 * handler's held list and return B_TRUE.  zio_clear_fault() lets it go.
 */
static boolean_t
zio_handle_hold_injection(zio_t *zio, const char *name)
{
	inject_handler_t *handler;
	zio_inject_held_t *zh;
	int id = 0;
	/* Once zio is held, zio_clear_fault() may resume and free it. */
	zio_type_t type = zio->io_type;
	zio_priority_t priority = zio->io_priority;
	uint64_t offset = zio->io_offset;
	uint64_t size = zio->io_size;

	rw_enter(&inject_lock, RW_READER);
	handler = zio_hold_handler(zio, name);
	rw_exit(&inject_lock);
	if (handler == NULL)
		return (B_FALSE);

	zh = kmem_alloc(sizeof (*zh), KM_SLEEP);
	zh->zh_zio = zio;

	rw_enter(&inject_lock, RW_WRITER);
	handler = zio_hold_handler(zio, name);
	if (handler != NULL) {
		handler->zi_record.zi_match_count++;
		if (freq_triggered(handler->zi_record.zi_freq)) {
			handler->zi_record.zi_inject_count++;
			list_insert_tail(&handler->zi_held, zh);
			id = handler->zi_id;
			zh = NULL;
		}
	}
	rw_exit(&inject_lock);

	if (handler != NULL)
		zio_inject_notify();
	if (zh != NULL) {
		kmem_free(zh, sizeof (*zh));
		return (B_FALSE);
	}
	zfs_dbgmsg("zinject: handler %d holds zio %p at %s: type %u "
	    "priority %u offset %llu size %llu", id, zio, name, type,
	    priority, (u_longlong_t)offset, (u_longlong_t)size);
	return (B_TRUE);
}

/* See ZINJECT_POINT_HOLD(). */
boolean_t
zinject_point_hold(zio_t *zio, const char *name, const char *fmt, ...)
{
	zio_inject_point_t zp = {
		.zp_name = name,
		.zp_zio = zio,
	};
	va_list adx;

	/*
	 * An I/O the vdev queue has taken comes back to the start of the
	 * stage when the queue issues it.  It already passed the point on
	 * its way in, and now holds a queue slot, so it is neither counted
	 * nor held again.
	 */
	if (zio->io_queue_state != ZIO_QS_NONE)
		return (B_FALSE);

	va_start(adx, fmt);
	(void) zinject_point_va(spa_name(zio->io_spa), &zp, fmt, adx);
	va_end(adx);

	return (zio_handle_hold_injection(zio, name));
}
#endif	/* ZFS_INJECT_POINTS */

/*
 * Panic the system when a config change happens in the function
 * specified by tag.
 */
void
zio_handle_panic_injection(spa_t *spa, const char *tag, uint64_t type)
{
	inject_handler_t *handler;

	if (likely(zio_injection_enabled == 0))
		return;

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {

		/*
		 * A device hold also has a spa and a function name (its hold
		 * point), so match on the command too.
		 */
		if (handler->zi_record.zi_cmd != ZINJECT_PANIC ||
		    spa != handler->zi_spa)
			continue;

		if (handler->zi_record.zi_type == type &&
		    strcmp(tag, handler->zi_record.zi_func) == 0) {
			atomic_inc_64(&handler->zi_record.zi_match_count);
			atomic_inc_64(&handler->zi_record.zi_inject_count);
			zio_inject_notify();
			panic("Panic requested in function %s\n", tag);
		}
	}

	rw_exit(&inject_lock);
}

/*
 * Inject a decryption failure. Decryption failures can occur in
 * both the ARC and the ZIO layers.
 */
int
zio_handle_decrypt_injection(spa_t *spa, const zbookmark_phys_t *zb,
    uint64_t type, int error)
{
	int ret = 0;
	inject_handler_t *handler;

	if (likely(zio_injection_enabled == 0))
		return (0);

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {

		if (spa != handler->zi_spa ||
		    handler->zi_record.zi_cmd != ZINJECT_DECRYPT_FAULT)
			continue;

		if (zio_match_handler(zb, type, ZI_NO_DVA,
		    &handler->zi_record, error)) {
			ret = error;
			break;
		}
	}

	rw_exit(&inject_lock);
	return (ret);
}

/*
 * If this is a physical I/O for a vdev child determine which DVA it is
 * for. We iterate backwards through the DVAs matching on the offset so
 * that we end up with ZI_NO_DVA (-1) if we don't find a match.
 */
static int
zio_match_dva(zio_t *zio)
{
	int i = ZI_NO_DVA;

	if (zio->io_bp != NULL && zio->io_vd != NULL &&
	    zio->io_child_type == ZIO_CHILD_VDEV) {
		for (i = BP_GET_NDVAS(zio->io_bp) - 1; i >= 0; i--) {
			dva_t *dva = &zio->io_bp->blk_dva[i];
			uint64_t off = DVA_GET_OFFSET(dva);
			vdev_t *vd = vdev_lookup_top(zio->io_spa,
			    DVA_GET_VDEV(dva));

			/* Compensate for vdev label added to leaves */
			if (zio->io_vd->vdev_ops->vdev_op_leaf)
				off += VDEV_LABEL_START_SIZE;

			if (zio->io_vd == vd && zio->io_offset == off)
				break;
		}
	}

	return (i);
}


/*
 * Determine if the I/O in question should return failure.  Returns the errno
 * to be returned to the caller.
 */
int
zio_handle_fault_injection(zio_t *zio, int error)
{
	int ret = 0;
	inject_handler_t *handler;

	if (likely(zio_injection_enabled == 0))
		return (0);

	/*
	 * Ignore I/O not associated with any logical data.
	 */
	if (zio->io_logical == NULL)
		return (0);

	/*
	 * Currently, we only support fault injection on reads.
	 */
	if (zio->io_type != ZIO_TYPE_READ)
		return (0);

	/*
	 * A rebuild I/O has no checksum to verify.
	 */
	if (zio->io_priority == ZIO_PRIORITY_REBUILD && error == ECKSUM)
		return (0);

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		if (zio->io_spa != handler->zi_spa ||
		    handler->zi_record.zi_cmd != ZINJECT_DATA_FAULT)
			continue;

		/* If this handler matches, return the specified error */
		if (zio_match_handler(&zio->io_logical->io_bookmark,
		    zio->io_bp ? BP_GET_TYPE(zio->io_bp) : DMU_OT_NONE,
		    zio_match_dva(zio), &handler->zi_record, error)) {
			ret = error;
			break;
		}
	}

	rw_exit(&inject_lock);

	return (ret);
}

/*
 * Determine if the zio is part of a label update and has an injection
 * handler associated with that portion of the label. Currently, we
 * allow error injection in either the nvlist or the uberblock region of
 * of the vdev label.
 */
int
zio_handle_label_injection(zio_t *zio, int error)
{
	inject_handler_t *handler;
	vdev_t *vd = zio->io_vd;
	uint64_t offset = zio->io_offset;
	int label;
	int ret = 0;

	if (likely(zio_injection_enabled == 0))
		return (0);

	if (offset >= VDEV_LABEL_START_SIZE &&
	    offset < vd->vdev_psize - VDEV_LABEL_END_SIZE)
		return (0);

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		uint64_t start = handler->zi_record.zi_start;
		uint64_t end = handler->zi_record.zi_end;

		if (handler->zi_record.zi_cmd != ZINJECT_LABEL_FAULT)
			continue;

		/*
		 * The injection region is the relative offsets within a
		 * vdev label. We must determine the label which is being
		 * updated and adjust our region accordingly.
		 */
		label = vdev_label_number(vd->vdev_psize, offset);
		start = vdev_label_offset(vd->vdev_psize, label, start);
		end = vdev_label_offset(vd->vdev_psize, label, end);

		if (zio->io_vd->vdev_guid == handler->zi_record.zi_guid &&
		    (offset >= start && offset <= end)) {
			atomic_inc_64(&handler->zi_record.zi_match_count);
			atomic_inc_64(&handler->zi_record.zi_inject_count);
			zio_inject_notify();
			ret = error;
			break;
		}
	}
	rw_exit(&inject_lock);
	return (ret);
}

static int
zio_inject_bitflip_cb(void *data, size_t len, void *private)
{
	zio_t *zio = private;
	uint8_t *buffer = data;
	uint_t byte = random_in_range(len);

	ASSERT3U(zio->io_type, ==, ZIO_TYPE_READ);

	/* flip a single random bit in an abd data buffer */
	buffer[byte] ^= 1 << random_in_range(8);

	return (1);	/* stop after first flip */
}

/* Test if this zio matches the iotype from the injection record. */
static boolean_t
zio_match_iotype(zio_t *zio, uint32_t iotype)
{
	ASSERT3P(zio, !=, NULL);

	/* Unknown iotype, maybe from a newer version of zinject. Reject it. */
	if (iotype >= ZINJECT_IOTYPES)
		return (B_FALSE);

	/* Probe IOs only match IOTYPE_PROBE, regardless of their type. */
	if (zio->io_flags & ZIO_FLAG_PROBE)
		return (iotype == ZINJECT_IOTYPE_PROBE);

	/* Standard IO types, match against ZIO type. */
	if (iotype < ZINJECT_IOTYPE_ALL)
		return (iotype == zio->io_type);

	/* Match any standard IO type. */
	if (iotype == ZINJECT_IOTYPE_ALL)
		return (B_TRUE);

	return (B_FALSE);
}

static int
zio_handle_device_injection_impl(vdev_t *vd, zio_t *zio, int err1, int err2)
{
	inject_handler_t *handler;
	int ret = 0;

	if (likely(zio_injection_enabled == 0))
		return (0);

	/*
	 * We skip over faults in the labels unless it's during device open
	 * (i.e. zio == NULL) or a device flush (offset is meaningless). We let
	 * probe IOs through so we can match them to probe inject records.
	 */
	if (zio != NULL && zio->io_type != ZIO_TYPE_FLUSH &&
	    !(zio->io_flags & ZIO_FLAG_PROBE)) {
		uint64_t offset = zio->io_offset;

		if (offset < VDEV_LABEL_START_SIZE ||
		    offset >= vd->vdev_psize - VDEV_LABEL_END_SIZE)
			return (0);
	}

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {

		if (handler->zi_record.zi_cmd != ZINJECT_DEVICE_FAULT)
			continue;

		if (vd->vdev_guid == handler->zi_record.zi_guid) {
			if (handler->zi_record.zi_failfast &&
			    (zio == NULL || (zio->io_flags &
			    (ZIO_FLAG_IO_RETRY | ZIO_FLAG_TRYHARD)))) {
				continue;
			}

			/* Handle type specific I/O failures */
			if (zio != NULL && !zio_match_iotype(zio,
			    handler->zi_record.zi_iotype))
				continue;

			if (!zio_match_priority(zio, &handler->zi_record))
				continue;

			if (handler->zi_record.zi_error == err1 ||
			    handler->zi_record.zi_error == err2) {
				atomic_inc_64(
				    &handler->zi_record.zi_match_count);

				/*
				 * limit error injection if requested
				 */
				if (!freq_triggered(handler->zi_record.zi_freq))
					continue;

				atomic_inc_64(
				    &handler->zi_record.zi_inject_count);
				zio_inject_notify();

				/*
				 * For a failed open, pretend like the device
				 * has gone away.
				 */
				if (err1 == ENXIO)
					vd->vdev_stat.vs_aux =
					    VDEV_AUX_OPEN_FAILED;

				/*
				 * Treat these errors as if they had been
				 * retried so that all the appropriate stats
				 * and FMA events are generated.
				 */
				if (!handler->zi_record.zi_failfast &&
				    zio != NULL)
					zio->io_flags |= ZIO_FLAG_IO_RETRY |
					    ZIO_FLAG_IO_INJECTED;

				/*
				 * EILSEQ means flip a bit after a read
				 */
				if (handler->zi_record.zi_error == EILSEQ) {
					if (zio == NULL)
						break;

					/* locate buffer data and flip a bit */
					(void) abd_iterate_func(zio->io_abd, 0,
					    zio->io_size, zio_inject_bitflip_cb,
					    zio);
					break;
				}

				ret = handler->zi_record.zi_error;
				break;
			}
			if (handler->zi_record.zi_error == ENXIO) {
				atomic_inc_64(
				    &handler->zi_record.zi_match_count);
				atomic_inc_64(
				    &handler->zi_record.zi_inject_count);
				zio_inject_notify();
				ret = SET_ERROR(EIO);
				break;
			}
		}
	}

	rw_exit(&inject_lock);

	return (ret);
}

int
zio_handle_device_injection(vdev_t *vd, zio_t *zio, int error)
{
	return (zio_handle_device_injection_impl(vd, zio, error, INT_MAX));
}

int
zio_handle_device_injections(vdev_t *vd, zio_t *zio, int err1, int err2)
{
	return (zio_handle_device_injection_impl(vd, zio, err1, err2));
}

/*
 * Simulate hardware that ignores cache flushes.  For requested number
 * of seconds nix the actual writing to disk.
 */
void
zio_handle_ignored_writes(zio_t *zio)
{
	inject_handler_t *handler;

	if (likely(zio_injection_enabled == 0))
		return;

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {

		/* Ignore errors not destined for this pool */
		if (zio->io_spa != handler->zi_spa ||
		    handler->zi_record.zi_cmd != ZINJECT_IGNORED_WRITES)
			continue;

		atomic_inc_64(&handler->zi_record.zi_match_count);

		/*
		 * Positive duration implies # of seconds, negative
		 * a number of txgs
		 */
		if (handler->zi_record.zi_timer == 0) {
			if (handler->zi_record.zi_duration > 0)
				handler->zi_record.zi_timer = ddi_get_lbolt64();
			else
				handler->zi_record.zi_timer = zio->io_txg;
		}

		/* Have a "problem" writing 60% of the time */
		if (random_in_range(100) < 60) {
			atomic_inc_64(&handler->zi_record.zi_inject_count);
			zio_inject_notify();
			zio->io_pipeline &= ~ZIO_VDEV_IO_STAGES;
		}
		break;
	}

	rw_exit(&inject_lock);
}

void
spa_handle_ignored_writes(spa_t *spa)
{
	inject_handler_t *handler;

	if (likely(zio_injection_enabled == 0))
		return;

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {

		if (spa != handler->zi_spa ||
		    handler->zi_record.zi_cmd != ZINJECT_IGNORED_WRITES)
			continue;

		atomic_inc_64(&handler->zi_record.zi_match_count);
		atomic_inc_64(&handler->zi_record.zi_inject_count);
		zio_inject_notify();

		if (handler->zi_record.zi_duration > 0) {
			VERIFY(handler->zi_record.zi_timer == 0 ||
			    ddi_time_after64(
			    (int64_t)handler->zi_record.zi_timer +
			    handler->zi_record.zi_duration * hz,
			    ddi_get_lbolt64()));
		} else {
			/* duration is negative so the subtraction here adds */
			VERIFY(handler->zi_record.zi_timer == 0 ||
			    handler->zi_record.zi_timer -
			    handler->zi_record.zi_duration >=
			    spa_syncing_txg(spa));
		}
	}

	rw_exit(&inject_lock);
}

hrtime_t
zio_handle_io_delay(zio_t *zio)
{
	vdev_t *vd = zio->io_vd;
	inject_handler_t *min_handler = NULL;
	hrtime_t min_target = 0;

	/* Zero tells zio_delay_interrupt() not to delay this zio. */
	if (likely(inject_delay_count == 0))
		return (0);

	rw_enter(&inject_lock, RW_READER);

	/*
	 * inject_delay_count is a subset of zio_injection_enabled that
	 * is only incremented for delay handlers. These checks are
	 * mainly added to remind the reader why we're not explicitly
	 * checking zio_injection_enabled like the other functions.
	 */
	IMPLY(inject_delay_count > 0, zio_injection_enabled > 0);
	IMPLY(zio_injection_enabled == 0, inject_delay_count == 0);

	/*
	 * Each inject handler has a number of "lanes" associated with
	 * it. Each lane is able to handle requests independently of one
	 * another, and at a latency defined by the inject handler
	 * record's zi_timer field. Thus if a handler in configured with
	 * a single lane with a 10ms latency, it will delay requests
	 * such that only a single request is completed every 10ms. So,
	 * if more than one request is attempted per each 10ms interval,
	 * the average latency of the requests will be greater than
	 * 10ms; but if only a single request is submitted each 10ms
	 * interval the average latency will be 10ms.
	 *
	 * We need to acquire this mutex to prevent multiple concurrent
	 * threads being assigned to the same lane of a given inject
	 * handler. The mutex allows us to perform the following two
	 * operations atomically:
	 *
	 *	1. determine the minimum handler and minimum target
	 *	   value of all the possible handlers
	 *	2. update that minimum handler's lane array
	 *
	 * Without atomicity, two (or more) threads could pick the same
	 * lane in step (1), and then conflict with each other in step
	 * (2). This could allow a single lane handler to process
	 * multiple requests simultaneously, which shouldn't be possible.
	 */
	mutex_enter(&inject_delay_mtx);

	for (inject_handler_t *handler = list_head(&inject_handlers);
	    handler != NULL; handler = list_next(&inject_handlers, handler)) {
		if (handler->zi_record.zi_cmd != ZINJECT_DELAY_IO)
			continue;

		if (vd->vdev_guid != handler->zi_record.zi_guid)
			continue;

		/* also match on I/O type (e.g., -T read) and priority */
		if (!zio_match_iotype(zio, handler->zi_record.zi_iotype) ||
		    !zio_match_priority(zio, &handler->zi_record))
			continue;

		/*
		 * Defensive; should never happen as the array allocation
		 * occurs prior to inserting this handler on the list.
		 */
		ASSERT3P(handler->zi_lanes, !=, NULL);

		/*
		 * This should never happen, the zinject command should
		 * prevent a user from setting an IO delay with zero lanes.
		 */
		ASSERT3U(handler->zi_record.zi_nlanes, !=, 0);

		ASSERT3U(handler->zi_record.zi_nlanes, >,
		    handler->zi_next_lane);

		handler->zi_record.zi_match_count++;

		/* Limit the use of this handler if requested */
		if (!freq_triggered(handler->zi_record.zi_freq))
			continue;

		/*
		 * We want to issue this IO to the lane that will become
		 * idle the soonest, so we compare the soonest this
		 * specific handler can complete the IO with all other
		 * handlers, to find the lowest value of all possible
		 * lanes. We then use this lane to submit the request.
		 *
		 * Since each handler has a constant value for its
		 * delay, we can just use the "next" lane for that
		 * handler; as it will always be the lane with the
		 * lowest value for that particular handler (i.e. the
		 * lane that will become idle the soonest). This saves a
		 * scan of each handler's lanes array.
		 *
		 * There's two cases to consider when determining when
		 * this specific IO request should complete. If this
		 * lane is idle, we want to "submit" the request now so
		 * it will complete after zi_timer milliseconds. Thus,
		 * we set the target to now + zi_timer.
		 *
		 * If the lane is busy, we want this request to complete
		 * zi_timer milliseconds after the lane becomes idle.
		 * Since the 'zi_lanes' array holds the time at which
		 * each lane will become idle, we use that value to
		 * determine when this request should complete.
		 */
		hrtime_t idle = handler->zi_record.zi_timer + gethrtime();
		hrtime_t busy = handler->zi_record.zi_timer +
		    handler->zi_lanes[handler->zi_next_lane];
		hrtime_t target = MAX(idle, busy);

		if (min_handler == NULL) {
			min_handler = handler;
			min_target = target;
			continue;
		}

		ASSERT3P(min_handler, !=, NULL);
		ASSERT3U(min_target, !=, 0);

		/*
		 * We don't yet increment the "next lane" variable since
		 * we still might find a lower value lane in another
		 * handler during any remaining iterations. Once we're
		 * sure we've selected the absolute minimum, we'll claim
		 * the lane and increment the handler's "next lane"
		 * field below.
		 */

		if (target < min_target) {
			min_handler = handler;
			min_target = target;
		}
	}

	/*
	 * 'min_handler' will be NULL if no IO delays are registered for
	 * this vdev, otherwise it will point to the handler containing
	 * the lane that will become idle the soonest.
	 */
	if (min_handler != NULL) {
		ASSERT3U(min_target, !=, 0);
		min_handler->zi_lanes[min_handler->zi_next_lane] = min_target;

		/*
		 * If we've used all possible lanes for this handler,
		 * loop back and start using the first lane again;
		 * otherwise, just increment the lane index.
		 */
		min_handler->zi_next_lane = (min_handler->zi_next_lane + 1) %
		    min_handler->zi_record.zi_nlanes;

		min_handler->zi_record.zi_inject_count++;
		zio_inject_notify();
	}

	mutex_exit(&inject_delay_mtx);
	rw_exit(&inject_lock);

	return (min_target);
}

static void
zio_handle_pool_delay(spa_t *spa, hrtime_t elapsed, zinject_type_t command)
{
	inject_handler_t *handler;
	hrtime_t delay = 0;
	int id = 0;

	if (likely(zio_injection_enabled == 0))
		return;

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers);
	    handler != NULL && handler->zi_record.zi_cmd == command;
	    handler = list_next(&inject_handlers, handler)) {
		ASSERT3P(handler->zi_spa_name, !=, NULL);
		if (strcmp(spa_name(spa), handler->zi_spa_name) == 0) {
			atomic_inc_64(&handler->zi_record.zi_match_count);
			uint64_t pause =
			    SEC2NSEC(handler->zi_record.zi_duration);
			if (pause > elapsed) {
				atomic_inc_64(
				    &handler->zi_record.zi_inject_count);
				zio_inject_notify();
				delay = pause - elapsed;
			}
			id = handler->zi_id;
			break;
		}
	}

	rw_exit(&inject_lock);

	if (delay) {
		if (command == ZINJECT_DELAY_IMPORT) {
			spa_import_progress_set_notes(spa, "injecting %llu "
			    "sec delay", (u_longlong_t)NSEC2SEC(delay));
		}
		zfs_sleep_until(gethrtime() + delay);
	}
	if (id) {
		/* all done with this one-shot handler */
		zio_clear_fault(id);
	}
}

/*
 * For testing, inject a delay during an import
 */
void
zio_handle_import_delay(spa_t *spa, hrtime_t elapsed)
{
	zio_handle_pool_delay(spa, elapsed, ZINJECT_DELAY_IMPORT);
}

/*
 * For testing, inject a delay during an export
 */
void
zio_handle_export_delay(spa_t *spa, hrtime_t elapsed)
{
	zio_handle_pool_delay(spa, elapsed, ZINJECT_DELAY_EXPORT);
}

/*
 * For testing, inject a delay before ready state.
 */
hrtime_t
zio_handle_ready_delay(zio_t *zio)
{
	inject_handler_t *handler;
	hrtime_t now = gethrtime();
	hrtime_t target = 0;

	if (likely(zio_injection_enabled == 0))
		return (0);

	/*
	 * Ignore I/O not associated with any logical data.
	 */
	if (zio->io_logical == NULL)
		return (0);

	rw_enter(&inject_lock, RW_READER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler)) {
		if (zio->io_spa != handler->zi_spa ||
		    handler->zi_record.zi_cmd != ZINJECT_DELAY_READY)
			continue;

		/* If this handler matches, inject the delay */
		if (zio_match_iotype(zio, handler->zi_record.zi_iotype) &&
		    zio_match_handler(&zio->io_logical->io_bookmark,
		    zio->io_bp ? BP_GET_TYPE(zio->io_bp) : DMU_OT_NONE,
		    zio_match_dva(zio), &handler->zi_record, zio->io_error)) {
			target = now + (hrtime_t)handler->zi_record.zi_timer;
			break;
		}
	}

	rw_exit(&inject_lock);
	return (target);
}

static int
zio_calculate_range(const char *pool, zinject_record_t *record)
{
	dsl_pool_t *dp;
	dsl_dataset_t *ds;
	objset_t *os = NULL;
	dnode_t *dn = NULL;
	int error;

	/*
	 * Obtain the dnode for object using pool, objset, and object
	 */
	error = dsl_pool_hold(pool, FTAG, &dp);
	if (error)
		return (error);

	error = dsl_dataset_hold_obj(dp, record->zi_objset, FTAG, &ds);
	dsl_pool_rele(dp, FTAG);
	if (error)
		return (error);

	error = dmu_objset_from_ds(ds, &os);
	dsl_dataset_rele(ds, FTAG);
	if (error)
		return (error);

	error = dnode_hold(os, record->zi_object, FTAG, &dn);
	if (error)
		return (error);

	/*
	 * Translate the range into block IDs
	 */
	if (record->zi_start != 0 || record->zi_end != -1ULL) {
		record->zi_start >>= dn->dn_datablkshift;
		record->zi_end >>= dn->dn_datablkshift;
	}
	if (record->zi_level > 0) {
		if (record->zi_level >= dn->dn_nlevels) {
			dnode_rele(dn, FTAG);
			return (SET_ERROR(EDOM));
		}

		if (record->zi_start != 0 || record->zi_end != 0) {
			int shift = dn->dn_indblkshift - SPA_BLKPTRSHIFT;

			for (int level = record->zi_level; level > 0; level--) {
				record->zi_start >>= shift;
				record->zi_end >>= shift;
			}
		}
	}

	dnode_rele(dn, FTAG);
	return (0);
}

static boolean_t
zio_pool_handler_exists(const char *name, zinject_type_t command)
{
	boolean_t exists = B_FALSE;

	rw_enter(&inject_lock, RW_READER);
	for (inject_handler_t *handler = list_head(&inject_handlers);
	    handler != NULL; handler = list_next(&inject_handlers, handler)) {
		if (command != handler->zi_record.zi_cmd)
			continue;

		const char *pool = (handler->zi_spa_name != NULL) ?
		    handler->zi_spa_name : spa_name(handler->zi_spa);
		if (strcmp(name, pool) == 0) {
			exists = B_TRUE;
			break;
		}
	}
	rw_exit(&inject_lock);

	return (exists);
}
/*
 * Create a new handler for the given record.  We add it to the list, adding
 * a reference to the spa_t in the process.  We increment zio_injection_enabled,
 * which is the switch to trigger all fault injection.
 */
int
zio_inject_fault(char *name, int flags, int *id, zinject_record_t *record)
{
	inject_handler_t *handler;
	int error;
	spa_t *spa;

	/*
	 * If this is pool-wide metadata, make sure we unload the corresponding
	 * spa_t, so that the next attempt to load it will trigger the fault.
	 * We call spa_reset() to unload the pool appropriately.
	 */
	if (flags & ZINJECT_UNLOAD_SPA)
		if ((error = spa_reset(name)) != 0)
			return (error);

	if (record->zi_cmd == ZINJECT_DELAY_IO) {
		/*
		 * A value of zero for the number of lanes or for the
		 * delay time doesn't make sense.
		 */
		if (record->zi_timer == 0 || record->zi_nlanes == 0)
			return (SET_ERROR(EINVAL));

		/*
		 * The number of lanes is directly mapped to the size of
		 * an array used by the handler. Thus, to ensure the
		 * user doesn't trigger an allocation that's "too large"
		 * we cap the number of lanes here.
		 */
		if (record->zi_nlanes >= UINT16_MAX)
			return (SET_ERROR(EINVAL));
	}

	/*
	 * If the supplied range was in bytes -- calculate the actual blkid
	 */
	if (flags & ZINJECT_CALC_RANGE) {
		error = zio_calculate_range(name, record);
		if (error != 0)
			return (error);
	}

	if (!(flags & ZINJECT_NULL)) {
		/*
		 * Pool delays for import or export don't take an
		 * injection reference on the spa. Instead they
		 * rely on matching by name.
		 */
		if (record->zi_cmd == ZINJECT_DELAY_IMPORT ||
		    record->zi_cmd == ZINJECT_DELAY_EXPORT) {
			if (record->zi_duration <= 0)
				return (SET_ERROR(EINVAL));
			/*
			 * Only one import | export delay handler per pool.
			 */
			if (zio_pool_handler_exists(name, record->zi_cmd))
				return (SET_ERROR(EEXIST));

			spa_namespace_enter(FTAG);
			boolean_t has_spa = spa_lookup(name) != NULL;
			spa_namespace_exit(FTAG);

			if (record->zi_cmd == ZINJECT_DELAY_IMPORT && has_spa)
				return (SET_ERROR(EEXIST));
			if (record->zi_cmd == ZINJECT_DELAY_EXPORT && !has_spa)
				return (SET_ERROR(ENOENT));
			spa = NULL;
		} else if (record->zi_cmd == ZINJECT_FUNC_FAULT) {
#ifndef ZFS_INJECT_POINTS
			/* Injection points are not built into this module. */
			return (SET_ERROR(ENOTSUP));
#else
			if (record->zi_func[0] == '\0' ||
			    record->zi_type > ZINJECT_POINT_PAUSE)
				return (SET_ERROR(EINVAL));
			if (record->zi_type == ZINJECT_POINT_DELAY &&
			    record->zi_timer == 0)
				return (SET_ERROR(EINVAL));
			spa = NULL;
#endif
		} else {
			switch (record->zi_cmd) {
			case ZINJECT_DEVICE_HOLD:
#ifndef ZFS_INJECT_POINTS
				/* No hold points in this module */
				return (SET_ERROR(ENOTSUP));
#endif
				if (record->zi_func[0] == '\0' ||
				    record->zi_guid == 0)
					return (SET_ERROR(EINVAL));
				zfs_fallthrough;
			case ZINJECT_DEVICE_FAULT:
			case ZINJECT_DELAY_IO:
				/* zi_level is a zio priority plus one, or 0 */
				if (record->zi_level > ZIO_PRIORITY_NOW + 1)
					return (SET_ERROR(EINVAL));
				break;
			default:
				break;
			}
			/*
			 * spa_inject_ref() will add an injection reference,
			 * which will prevent the pool from being removed
			 * from the namespace while still allowing it to be
			 * unloaded.
			 */
			if ((spa = spa_inject_addref(name)) == NULL)
				return (SET_ERROR(ENOENT));
		}

		handler = kmem_alloc(sizeof (inject_handler_t), KM_SLEEP);
		handler->zi_spa = spa;	/* note: can be NULL */
		handler->zi_record = *record;
		list_create(&handler->zi_held, sizeof (zio_inject_held_t),
		    offsetof(zio_inject_held_t, zh_link));

		if (handler->zi_record.zi_cmd == ZINJECT_DELAY_IO) {
			handler->zi_lanes = kmem_zalloc(
			    sizeof (*handler->zi_lanes) *
			    handler->zi_record.zi_nlanes, KM_SLEEP);
			handler->zi_next_lane = 0;
		} else {
			handler->zi_lanes = NULL;
			handler->zi_next_lane = 0;
		}

		if (handler->zi_spa == NULL)
			handler->zi_spa_name = spa_strdup(name);
		else
			handler->zi_spa_name = NULL;

		rw_enter(&inject_lock, RW_WRITER);

		/*
		 * We can't move this increment into the conditional
		 * above because we need to hold the RW_WRITER lock of
		 * inject_lock, and we don't want to hold that while
		 * allocating the handler's zi_lanes array.
		 */
		if (handler->zi_record.zi_cmd == ZINJECT_DELAY_IO)
			atomic_inc_32(&inject_delay_count);

		*id = handler->zi_id = inject_next_id++;
		list_insert_tail(&inject_handlers, handler);
		atomic_inc_32(&zio_injection_enabled);

		zio_inject_notify();

		rw_exit(&inject_lock);
	}

	/*
	 * Flush the ARC, so that any attempts to read this data will end up
	 * going to the ZIO layer.  Note that this is a little overkill, but
	 * we don't have the necessary ARC interfaces to do anything else, and
	 * fault injection isn't a performance critical path.
	 */
	if (flags & ZINJECT_FLUSH_ARC)
		/*
		 * We must use FALSE to ensure arc_flush returns, since
		 * we're not preventing concurrent ARC insertions.
		 */
		arc_flush(NULL, FALSE);

	return (0);
}

/*
 * Returns the next record with an ID greater than that supplied to the
 * function.  Used to iterate over all handlers in the system.
 */
int
zio_inject_list_next(int *id, char *name, size_t buflen,
    zinject_record_t *record)
{
	inject_handler_t *handler;
	int ret;

	/*
	 * No spa_namespace_lock, so that the handlers can be listed while
	 * an import is paused at a point that it reaches holding that lock
	 * (spa_load:trusted-config, spa_load:checkpoint, spa_load:uberblock).
	 * It isn't needed for spa_name(): the handler can't be removed while
	 * inject_lock is held, and its injection reference
	 * (spa_inject_addref()) makes spa_export_common() refuse to export
	 * or destroy its spa, except a pool left uninitialized (as by
	 * "zinject -u"), which is exported before that check.  The lock
	 * wouldn't cover that case either, as the handler keeps its pointer.
	 *
	 * As a writer, so that no hook is between counting a match and
	 * counting its injection while the record is copied.
	 */
	rw_enter(&inject_lock, RW_WRITER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler))
		if (handler->zi_id > *id)
			break;

	if (handler) {
		*record = handler->zi_record;
		*id = handler->zi_id;
		ASSERT(handler->zi_spa || handler->zi_spa_name);
		if (handler->zi_spa != NULL)
			(void) strlcpy(name, spa_name(handler->zi_spa), buflen);
		else
			(void) strlcpy(name, handler->zi_spa_name, buflen);
		ret = 0;
	} else {
		ret = SET_ERROR(ENOENT);
	}

	rw_exit(&inject_lock);

	return (ret);
}

/*
 * Waits on injection events (handler added, removed, or event injected).
 * Callers set *state to 0 initially and should pass the updated value back to
 * successive calls to ensure that no events are lost between wait calls.
 * If no event occurred since *state was updated, waits for up to timeout
 * nanoseconds.  A timeout of 0 (or less) doesn't wait, and a timeout too
 * long to add to the current time (such as INT64_MAX) waits until an
 * event occurs or a signal is caught.
 * Returns 0 if an event occurred since *state was updated, EINTR if a signal is
 * caught, or ETIMEDOUT if no event occurred within the timeout.
 */
int
zio_inject_wait(uint64_t *state, hrtime_t timeout)
{
	hrtime_t now = gethrtime();
	hrtime_t deadline = 0;
	int error;
	int rc = 1;

	/*
	 * The cv functions add a relative timeout to the current time, so
	 * wait for an absolute deadline, and without one when that sum
	 * would overflow.
	 */
	if (timeout > 0 && timeout < INT64_MAX - now)
		deadline = now + timeout;

	mutex_enter(&inject_event_mtx);
	while (timeout > 0 && *state > inject_event_count) {
		if (deadline == 0) {
			rc = cv_wait_sig(&inject_event_cv, &inject_event_mtx);
		} else {
			rc = cv_timedwait_sig_hires(&inject_event_cv,
			    &inject_event_mtx, deadline, USEC2NSEC(1),
			    CALLOUT_FLAG_ABSOLUTE);
		}
		if (rc <= 0)
			break;
	}
	if (*state <= inject_event_count)
		rc = 1;
	*state = inject_event_count + 1;
	mutex_exit(&inject_event_mtx);

	if (rc > 0)
		error = 0;
	else if (rc < 0)
		error = ETIMEDOUT;
	else
		error = EINTR;

	return (error);
}

/*
 * Wakes up all calls to zio_inject_wait.
 */
static void
zio_inject_notify(void)
{
	mutex_enter(&inject_event_mtx);
	++inject_event_count;
	cv_broadcast(&inject_event_cv);
	mutex_exit(&inject_event_mtx);
}

/*
 * Clear the fault handler with the given identifier, or return ENOENT if none
 * exists.
 */
int
zio_clear_fault(int id)
{
	inject_handler_t *handler;

	rw_enter(&inject_lock, RW_WRITER);

	for (handler = list_head(&inject_handlers); handler != NULL;
	    handler = list_next(&inject_handlers, handler))
		if (handler->zi_id == id)
			break;

	if (handler == NULL) {
		rw_exit(&inject_lock);
		return (SET_ERROR(ENOENT));
	}

	if (handler->zi_record.zi_cmd == ZINJECT_DELAY_IO) {
		ASSERT3U(inject_delay_count, >, 0);
		atomic_dec_32(&inject_delay_count);
	}

	list_remove(&inject_handlers, handler);
	rw_exit(&inject_lock);

	zio_inject_notify();

	/*
	 * Let go of the zios a device hold handler held at
	 * ZINJECT_POINT_HOLD() points: each one runs its stage again.
	 */
	zio_inject_held_t *zh;
	while ((zh = list_remove_head(&handler->zi_held)) != NULL) {
		zio_inject_resume(zh->zh_zio);
		kmem_free(zh, sizeof (*zh));
	}
	list_destroy(&handler->zi_held);

	if (handler->zi_record.zi_cmd == ZINJECT_DELAY_IO) {
		ASSERT3P(handler->zi_lanes, !=, NULL);
		kmem_free(handler->zi_lanes, sizeof (*handler->zi_lanes) *
		    handler->zi_record.zi_nlanes);
	} else {
		ASSERT0P(handler->zi_lanes);
	}

	if (handler->zi_spa_name != NULL)
		spa_strfree(handler->zi_spa_name);

	if (handler->zi_spa != NULL)
		spa_inject_delref(handler->zi_spa);
	kmem_free(handler, sizeof (inject_handler_t));
	atomic_dec_32(&zio_injection_enabled);

	return (0);
}

void
zio_inject_init(void)
{
	rw_init(&inject_lock, NULL, RW_DEFAULT, NULL);
	mutex_init(&inject_delay_mtx, NULL, MUTEX_DEFAULT, NULL);
	mutex_init(&inject_event_mtx, NULL, MUTEX_DEFAULT, NULL);
	cv_init(&inject_event_cv, NULL, CV_DEFAULT, NULL);
	list_create(&inject_handlers, sizeof (inject_handler_t),
	    offsetof(inject_handler_t, zi_link));
}

void
zio_inject_fini(void)
{
	list_destroy(&inject_handlers);
	mutex_destroy(&inject_delay_mtx);
	rw_destroy(&inject_lock);
	mutex_destroy(&inject_event_mtx);
	cv_destroy(&inject_event_cv);
}

EXPORT_SYMBOL(zio_injection_enabled);
EXPORT_SYMBOL(zio_inject_fault);
EXPORT_SYMBOL(zio_inject_list_next);
EXPORT_SYMBOL(zio_clear_fault);
EXPORT_SYMBOL(zio_handle_fault_injection);
EXPORT_SYMBOL(zio_handle_device_injection);
EXPORT_SYMBOL(zio_handle_label_injection);
