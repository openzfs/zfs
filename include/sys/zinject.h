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
 * Injection points: named places in the code where a test can make ZFS
 * fail, wait or pause on purpose, with "zinject -n POINT POOL".
 *
 * The name: zinject is ZFS's fault injection framework, after the zinject(8)
 * command that drives it.  It began as fault injection into zios, which is
 * why its implementation is module/zfs/zio_inject.c and its older interfaces
 * keep the zio_ prefix (zio_injection_enabled, zio_handle_*()).  Injection
 * points are not tied to zios: any code that has the pool's spa_t can have
 * one.  This header is the interface for adding them; the handlers, the
 * matching against "zinject -n" records and the pause are in zio_inject.c,
 * and zinject(8) documents the command side.
 */

#ifndef _SYS_ZINJECT_H
#define	_SYS_ZINJECT_H

#include <sys/zfs_context.h>
#include <sys/spa.h>

#ifdef	__cplusplus
extern "C" {
#endif

/*
 * Number of zinject handlers of any kind, which every injection hook tests
 * first.
 */
extern uint32_t zio_injection_enabled;

/*
 * An injection point as zio_handle_point_injection() takes it.  Most points
 * use ZINJECT_POINT() or ZINJECT_POINT_STOP() below, which build one.
 */
typedef struct zio_inject_point {
	const char	*zp_name;	/* the point's name */
	/*
	 * If not NULL, a pause at the point ends as soon as zp_stop()
	 * returns B_TRUE, for instance when the thread is cancelled, and
	 * zp_stopped is then set.
	 */
	boolean_t	(*zp_stop)(void *);
	void		*zp_stop_arg;
	boolean_t	zp_stopped;
	/* If not NULL, the point is a ZINJECT_POINT_HOLD() for this zio. */
	struct zio	*zp_zio;
} zio_inject_point_t;

/*
 * Injection points for tests ("zinject -n name"), each one statement, so
 * that "git grep ZINJECT_POINT" finds every point in the code.
 *
 * ZINJECT_POINT(spa, name, fmt, ...) returns the error a handler injected
 * there, or 0; a delay or a pause happens before it returns.
 *
 * ZINJECT_POINT_STOP(spa, name, stop, arg, fmt, ...) is for a point where a
 * pause must end early once stop(arg) returns B_TRUE, for instance when the
 * thread is cancelled.  It returns B_TRUE if a pause there was ended that
 * way.  An error injected there has no effect.
 *
 * ZINJECT_POINT_NAME(dsname, name, fmt, ...) is ZINJECT_POINT() for code
 * that holds no pool: dsname is the name of the pool or of a dataset in
 * it, and handlers for that pool match.  It may be NULL (no match).  name,
 * the point's name, may be built at the call site: it is evaluated only
 * while a handler exists, and may be NULL for no point.
 *
 * ZINJECT_POINT_HOLD(zio, name, fmt, ...) sits at the start of a zio
 * pipeline stage, and returns B_TRUE if a device hold handler
 * ("zinject -d DEV -A pause [-n name] [-T type] [-Q priority]") took the
 * zio; the stage then returns NULL at once.  The zio is held, without
 * blocking the thread, until the handler is removed, and the stage then
 * runs again from the start.  Point handlers ("-n" alone) only count a
 * match there.
 *
 * When a handler for the point and pool exists, the point logs
 * "zinject: NAME in POOL", or the dataset name, followed by ": " and fmt
 * formatted if fmt isn't NULL; fmt and what follows say what the point was
 * reached on, such as a vdev.  While no handler exists at all, none of the
 * arguments are evaluated.  Without ZFS_INJECT_POINTS (see sys/zfs_debug.h)
 * no handler can exist, and the points compile away.
 */
extern int zinject_point(spa_t *spa, const char *name, const char *fmt,
    ...) __attribute__((format(__printf__, 3, 4)));
extern boolean_t zinject_point_stop(spa_t *spa, const char *name,
    boolean_t (*stop)(void *), void *arg, const char *fmt, ...)
    __attribute__((format(__printf__, 5, 6)));
extern int zinject_point_name(const char *dsname, const char *name,
    const char *fmt, ...) __attribute__((format(__printf__, 3, 4)));
extern boolean_t zinject_point_hold(struct zio *zio, const char *name,
    const char *fmt, ...) __attribute__((format(__printf__, 3, 4)));
#ifdef ZFS_INJECT_POINTS
extern int zio_handle_point_injection(spa_t *spa, zio_inject_point_t *zp,
    int *error);
extern int zio_handle_point_injection_name(const char *dsname,
    zio_inject_point_t *zp, int *error);

#define	ZINJECT_POINT(spa, name, ...)					\
	(unlikely(zio_injection_enabled) ?				\
	    zinject_point((spa), (name), __VA_ARGS__) : 0)
#define	ZINJECT_POINT_STOP(spa, name, stop, arg, ...)			\
	(unlikely(zio_injection_enabled) ?				\
	    zinject_point_stop((spa), (name), (stop), (arg),		\
	    __VA_ARGS__) : B_FALSE)
#define	ZINJECT_POINT_NAME(dsname, name, ...)				\
	(unlikely(zio_injection_enabled) ?				\
	    zinject_point_name((dsname), (name), __VA_ARGS__) : 0)
#define	ZINJECT_POINT_HOLD(zio, name, ...)				\
	(unlikely(zio_injection_enabled) ?				\
	    zinject_point_hold((zio), (name), __VA_ARGS__) : B_FALSE)
#else
static inline int
zio_handle_point_injection(spa_t *spa, zio_inject_point_t *zp, int *error)
{
	(void) spa, (void) zp, (void) error;
	return (0);
}

static inline int
zio_handle_point_injection_name(const char *dsname, zio_inject_point_t *zp,
    int *error)
{
	(void) dsname, (void) zp, (void) error;
	return (0);
}

/*
 * The call sits in sizeof, so it is never made or linked, but the arguments
 * still count as used.  stop is also named outside it, since clang doesn't
 * count a static function used only in sizeof.
 */
#define	ZINJECT_POINT(spa, name, ...)					\
	((void) sizeof (zinject_point((spa), (name), __VA_ARGS__)), 0)
#define	ZINJECT_POINT_STOP(spa, name, stop, arg, ...)			\
	((void) (stop), (void) sizeof (zinject_point_stop((spa),	\
	    (name), (stop), (arg), __VA_ARGS__)), B_FALSE)
#define	ZINJECT_POINT_NAME(dsname, name, ...)				\
	((void) sizeof (zinject_point_name((dsname), (name),		\
	    __VA_ARGS__)), 0)
#define	ZINJECT_POINT_HOLD(zio, name, ...)				\
	((void) sizeof (zinject_point_hold((zio), (name),		\
	    __VA_ARGS__)), B_FALSE)
#endif

#ifdef	__cplusplus
}
#endif

#endif	/* _SYS_ZINJECT_H */
