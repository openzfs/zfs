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
 * Copyright (c) 2023-2025, Klara, Inc.
 */

/*
 * ZFS Fault Injector
 *
 * This userland component takes a set of options and uses libzpool to translate
 * from a user-visible object type and name to an internal representation.
 * There are two basic types of faults: device faults and data faults.
 *
 *
 * DEVICE FAULTS
 *
 * Errors can be injected into a particular vdev using the '-d' option.  This
 * option takes a path or vdev GUID to uniquely identify the device within a
 * pool.  There are four types of errors that can be injected, IO, ENXIO,
 * ECHILD, and EILSEQ.  These can be controlled through the '-e' option and the
 * default is ENXIO.  For EIO failures, any attempt to read data from the device
 * will return EIO, but a subsequent attempt to reopen the device will succeed.
 * For ENXIO failures, any attempt to read from the device will return EIO, but
 * any attempt to reopen the device will also return ENXIO.  The EILSEQ failures
 * only apply to read operations (-T read) and will flip a bit after the device
 * has read the original data.
 *
 * For label faults, the -L option must be specified. This allows faults
 * to be injected into either the nvlist, uberblock, pad1, or pad2 region
 * of all the labels for the specified device.
 *
 * This form of the command looks like:
 *
 * 	zinject -d device [-e errno]
 * 		[-L <uber | nvlist | pad1 | pad2>] [-F] pool
 *
 *
 * DATA FAULTS
 *
 * We begin with a tuple of the form:
 *
 * 	<type,level,range,object>
 *
 * 	type	A string describing the type of data to target.  Each type
 * 		implicitly describes how to interpret 'object'. Currently,
 * 		the following values are supported:
 *
 * 		data		User data for a file
 * 		dnode		Dnode for a file or directory
 *
 *		The following MOS objects are special.  Instead of injecting
 *		errors on a particular object or blkid, we inject errors across
 *		all objects of the given type.
 *
 * 		mos		Any data in the MOS
 * 		mosdir		object directory
 * 		config		pool configuration
 * 		bpobj		blkptr list
 * 		spacemap	spacemap
 * 		metaslab	metaslab
 * 		errlog		persistent error log
 *
 * 	level	Object level.  Defaults to '0', not applicable to all types.  If
 * 		a range is given, this corresponds to the indirect block
 * 		corresponding to the specific range.
 *
 *	range	A numerical range [start,end) within the object.  Defaults to
 *		the full size of the file.
 *
 * 	object	A string describing the logical location of the object.  For
 * 		files and directories (currently the only supported types),
 * 		this is the path of the object on disk.
 *
 * This is translated, via libzpool, into the following internal representation:
 *
 * 	<type,objset,object,level,range>
 *
 * These types should be self-explanatory.  This tuple is then passed to the
 * kernel via a special ioctl() to initiate fault injection for the given
 * object.  Note that 'type' is not strictly necessary for fault injection, but
 * is used when translating existing faults into a human-readable string.
 *
 * INJECTION POINTS
 *
 * With the -n option, zinject acts at a named injection point in the code:
 * a ZINJECT_POINT() or ZINJECT_POINT_STOP() in the module (sys/zinject.h),
 * so "git grep ZINJECT_POINT" lists them all.  It can force an error return
 * there, for error paths that would otherwise be difficult to test, or delay
 * or pause the thread that reaches it, to open a race window
 * deterministically.
 *
 * HOLDING I/O
 *
 *      zinject -d <device> -A pause [-n <point>] [-T iotype] [-Q priority]
 *          [-f freq] <pool>
 *
 * holds each I/O to the device that reaches a ZINJECT_POINT_HOLD() point,
 * zio:vdev_io_start unless -n names another, until the handler is cleared
 * with -c: the I/O has its block pointer, and no device has been read or
 * written.  The thread that issued it is not blocked.  -Q, which picks the
 * I/O by priority (sync_read, async_read, scrub, ...), also goes with the
 * other device handlers.
 *
 *      zinject -n <point> [-e errno | -D msecs | -A pause [-D msecs]]
 *          [-f freq] <pool>
 *
 * -e	Fail once with errno (default 'io'), then clear the handler, so a
 *	test sees a failure followed by a success.
 * -D	Sleep msecs milliseconds at each hit.
 * -A pause
 *	Block each thread that reaches the point until the handler is
 *	cleared with -c.  Use -w to wait until a thread has reached it.
 *	With -D, a pause also ends after msecs milliseconds; the handler
 *	stays, and counts that as a further injection.
 *
 * Point handlers are matched by pool name and hold no reference on the
 * pool, so they stay in place while it is exported, imported or destroyed.
 */

/*
 * COMMAND FORMS
 *
 * 	zinject
 * 	zinject -c <id|all>
 * 	zinject -a
 * 	zinject -u <pool>
 * 	zinject -p <function> <pool> [<id>]
 * 	zinject -P <import|export> -s <seconds> <pool>
 * 	zinject -I [-s <seconds> | -g <txgs>] <pool>
 * 	zinject -w <state|0> [-W <delay>]
 * 	zinject -n <point> [-e errno | -D msecs | -A pause [-D msecs]]
 *	    [-f freq] <pool>
 * 	zinject -E <delay> [-a] [-m] [-f freq] [-l level] [-r range]
 *	    [-T iotype] [-t type object | -b bookmark pool]
 * 	zinject -b <objset:object:level:blkid> <pool>
 * 	zinject -d <device> [-e <errno>] [-L <nvlist|uber|pad1|pad2>] [-F]
 *	    [-T <read|write|free|claim|flush|all>] [-f <freq>] <pool>
 * 	zinject -d <device> -A <degrade|fault> <pool>
 * 	zinject -d <device> -A pause [-n <point>] [-T <iotype>]
 *	    [-Q <priority>] [-f <freq>] <pool>
 * 	zinject -d <device> -D <latency_ms:lanes>
 *	    [-T <read|write|all>] [-f <freq>] <pool>
 * 	zinject [-q] -t <type> [-C <dvas>] [-e <errno>] [-l <level>]
 *	    [-r <range>] [-a] [-m] [-u] [-f <freq>] <object>
 *
 * With no arguments, list all registered injection handlers and their IDs.
 *
 * -c	Clear handler <id>, or all handlers if 'all'.
 *
 * -a	Flush the ARC (alone or with another injection).
 * -u	Unload the SPA for <pool> (alone or with another injection).
 * -m	Unmount/remount the dataset after registering a data-fault handler
 *	(helps flush cached data).
 *
 * The '-w' flag waits until an injection event occurs. Wait calls accept a
 * state value to ensure no events are lost. Use '-w 0' initially and then pass
 * the state value printed on stdout to subsequent wait calls. The optional
 * '-W' flag sets a timeout in milliseconds; without it, the wait lasts
 * until an event occurs.
 *
 * -p	Panic injection: trigger a panic in <function> when it calls
 *	spa_vdev_config_exit() or spa_vdev_exit(). Optional numeric <id>
 *	is stored as zi_type.
 *
 * -P / -s
 *	Delay a future pool import or export by at least <seconds>.
 *
 * -I / -s / -g
 *	Ignored-writes injection: stop honoring cache flushes for a
 *	duration (default 30 seconds), then panic. Duration is either
 *	-s <seconds> or -g <txgs> (not both).
 *
 * -E	Inject pipeline ready stage delays for the given object or
 *	bookmark. The delay is specified in milliseconds, and it
 *	supports I/O type (-T) and range (-r) filters.
 *
 * -b	Raw data fault by hexadecimal bookmark
 *	objset:object:level:blkid (single block).
 *
 * -d	Device (or label) fault / delay / vdev action on <device>
 *	(path or vdev GUID) in <pool>.
 *
 *	-e	Device errno name (default nxio). From errstrtable:
 *		io, checksum, decompress, decrypt, nxio, dtl,
 *		corrupt, noop. Device path effectively uses io, nxio,
 *		dtl, corrupt, or noop; corrupt also requires
 *		-T read and -f.
 *	-L	Label region: nvlist, uber, pad1, or pad2.
 *	-F	Failfast: do not mark the injected I/O as a retry;
 *		skip injection on already-retried / TRYHARD I/Os.
 *	-T	I/O type to match (default all). Also: null, trim, probe
 *		are recognized by the parser; usage documents the common set.
 *	-f	Frequency as a percentage in [0.0001, 100] (default 100).
 *	-A	Set vdev state to degrade or fault (immediate action,
 *		not a lasting injection record).
 *	-D	Artificial I/O delay as latency_ms:lanes (minimum service
 *		time and concurrency lanes). Multiple -D invocations add
 *		lanes. For delays, -T must be read, write, or all.
 *
 * -t	Data / MOS fault. <object> is a file/dir path for data|dnode, or
 *	the pool name for MOS types: mos, mosdir, config, bpobj,
 *	spacemap, metaslab, errlog.
 *
 *	-e	Error name (default io). Typical data errors: io,
 *		checksum, decompress, decrypt.
 *	-C	Comma-separated 0-based DVA indexes (e.g. 0,2). Not valid
 *		with decompress/decrypt.
 *	-l	Block level (default 0).
 *	-r	Logical byte range start[,end] (translated to blkid range).
 *	-q	Quiet: print only the new handler ID.
 *	-f	Same frequency semantics as device injection.
 *
 * Errno names (-e) are those in errstrtable: io, checksum, decompress,
 * decrypt, nxio, dtl, corrupt, noop. Which names are legal depends on
 * the injection mode (device vs data vs raw bookmark).
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <sys/fs/zfs.h>
#include <sys/mount.h>

#include <libzfs.h>

#undef verify	/* both libzfs.h and zfs_context.h want to define this */

#include "zinject.h"

libzfs_handle_t *g_zfs;
int zfs_fd;

static const char *const errtable[TYPE_INVAL] = {
	"data",
	"dnode",
	"mos",
	"mosdir",
	"metaslab",
	"config",
	"bpobj",
	"spacemap",
	"errlog",
	"uber",
	"nvlist",
	"pad1",
	"pad2"
};

static err_type_t
name_to_type(const char *arg)
{
	int i;
	for (i = 0; i < TYPE_INVAL; i++)
		if (strcmp(errtable[i], arg) == 0)
			return (i);

	return (TYPE_INVAL);
}

static const char *
type_to_name(uint64_t type)
{
	switch (type) {
	case DMU_OT_OBJECT_DIRECTORY:
		return ("mosdir");
	case DMU_OT_OBJECT_ARRAY:
		return ("metaslab");
	case DMU_OT_PACKED_NVLIST:
		return ("config");
	case DMU_OT_BPOBJ:
		return ("bpobj");
	case DMU_OT_SPACE_MAP:
		return ("spacemap");
	case DMU_OT_ERROR_LOG:
		return ("errlog");
	default:
		return ("-");
	}
}

static const struct errstr {
	int		err;
	const char	*str;
} errstrtable[] = {
	{ EIO,		"io" },
	{ ECKSUM,	"checksum" },
	{ EINVAL,	"decompress" },
	{ EACCES,	"decrypt" },
	{ ENXIO,	"nxio" },
	{ ECHILD,	"dtl" },
	{ EILSEQ,	"corrupt" },
	{ ENOSYS,	"noop" },
	{ EFAULT,	"io-prefail" },
	{ ENOTSUP,	"unsupported" },
	{ 0, NULL },
};

static int
str_to_err(const char *str)
{
	for (int i = 0; errstrtable[i].str != NULL; i++)
		if (strcasecmp(errstrtable[i].str, str) == 0)
			return (errstrtable[i].err);
	return (-1);
}
static const char *
err_to_str(int err)
{
	for (int i = 0; errstrtable[i].str != NULL; i++)
		if (errstrtable[i].err == err)
			return (errstrtable[i].str);
	return ("[unknown]");
}

static const char *const iotypestrtable[ZINJECT_IOTYPES] = {
	[ZINJECT_IOTYPE_NULL]	= "null",
	[ZINJECT_IOTYPE_READ]	= "read",
	[ZINJECT_IOTYPE_WRITE]	= "write",
	[ZINJECT_IOTYPE_FREE]	= "free",
	[ZINJECT_IOTYPE_CLAIM]	= "claim",
	[ZINJECT_IOTYPE_FLUSH]	= "flush",
	[ZINJECT_IOTYPE_TRIM]	= "trim",
	[ZINJECT_IOTYPE_ALL]	= "all",
	[ZINJECT_IOTYPE_PROBE]	= "probe",
};

static zinject_iotype_t
str_to_iotype(const char *arg)
{
	for (uint_t iotype = 0; iotype < ZINJECT_IOTYPES; iotype++)
		if (iotypestrtable[iotype] != NULL &&
		    strcasecmp(iotypestrtable[iotype], arg) == 0)
			return (iotype);
	return (ZINJECT_IOTYPES);
}

static const char *
iotype_to_str(zinject_iotype_t iotype)
{
	if (iotype >= ZINJECT_IOTYPES || iotypestrtable[iotype] == NULL)
		return ("[unknown]");
	return (iotypestrtable[iotype]);
}

/* zio priorities, by the names of their vdev_queue tunables */
static const char *const prioritystrtable[ZIO_PRIORITY_NOW + 1] = {
	[ZIO_PRIORITY_SYNC_READ]	= "sync_read",
	[ZIO_PRIORITY_SYNC_WRITE]	= "sync_write",
	[ZIO_PRIORITY_ASYNC_READ]	= "async_read",
	[ZIO_PRIORITY_ASYNC_WRITE]	= "async_write",
	[ZIO_PRIORITY_SCRUB]		= "scrub",
	[ZIO_PRIORITY_REMOVAL]		= "removal",
	[ZIO_PRIORITY_INITIALIZING]	= "initializing",
	[ZIO_PRIORITY_TRIM]		= "trim",
	[ZIO_PRIORITY_REBUILD]		= "rebuild",
	[ZIO_PRIORITY_NOW]		= "now",
};

/* A priority by name, plus one as zi_level holds it, or 0 if unknown. */
static uint32_t
str_to_priority(const char *arg)
{
	for (uint_t p = 0; p <= ZIO_PRIORITY_NOW; p++)
		if (prioritystrtable[p] != NULL &&
		    strcasecmp(prioritystrtable[p], arg) == 0)
			return (p + 1);
	return (0);
}

/* A device handler's priority (zi_level), "all" if it picks none. */
static const char *
priority_to_str(uint32_t level)
{
	if (level == 0)
		return ("all");
	if (level > ZIO_PRIORITY_NOW + 1 || prioritystrtable[level - 1] == NULL)
		return ("[unknown]");
	return (prioritystrtable[level - 1]);
}

/*
 * Print usage message.
 */
void
usage(void)
{
	(void) printf(
	    "usage:\n"
	    "\n"
	    "\tzinject\n"
	    "\n"
	    "\t\tList all active injection records.\n"
	    "\n"
	    "\tzinject -c <id|all>\n"
	    "\n"
	    "\t\tClear the particular record (if given a numeric ID), or\n"
	    "\t\tall records if 'all' is specified.\n"
	    "\n"
	    "\tzinject -w <state|0> [-W delay]\n"
	    "\n"
	    "\t\tWait for an injection event to occur.  The 'state' parameter\n"
	    "\t\tshould be set to zero initially then the value printed to\n"
	    "\t\tstdout after each call to synchronize with kernel state.\n"
	    "\t\tThe optional timeout is specified in milliseconds.\n"
	    "\t\tWaits forever if timeout is omitted.\n"
	    "\n"
	    "\tzinject -a\n"
	    "\tzinject -u pool\n"
	    "\n"
	    "\t\tFlush the ARC (-a) and/or unload the SPA for the given\n"
	    "\t\tpool (-u).  These may also be combined with other forms.\n"
	    "\n"
	    "\tzinject -p <function name> pool [id]\n"
	    "\t\tInject a panic fault at the specified function. Only\n"
	    "\t\tfunctions which call spa_vdev_config_exit(), or\n"
	    "\t\tspa_vdev_exit() will trigger a panic.\n"
	    "\n"
	    "\tzinject -d device [-e errno] [-L <nvlist|uber|pad1|pad2>] [-F]\n"
	    "\t\t[-T <read|write|free|claim|flush|all>] [-Q priority]\n"
	    "\t\t[-f frequency] pool\n"
	    "\n"
	    "\t\tInject a fault into a particular device or the device's\n"
	    "\t\tlabel.  Label injection can either be 'nvlist', 'uber',\n"
	    "\t\t'pad1', or 'pad2'.\n"
	    "\t\t'errno' can be 'nxio' (the default), 'io', 'dtl',\n"
	    "\t\t'corrupt' (bit flip), 'io-prefail' (unsuccessfully do\n"
	    "\t\tnothing), or 'noop' (successfully do nothing).\n"
	    "\t\t'corrupt' requires '-T read' and a frequency (-f).\n"
	    "\t\t'frequency' is a value between 0.0001 and 100.0 that limits\n"
	    "\t\tdevice error injection to a percentage of the IOs.\n"
	    "\t\t'-F' enables failfast: the error is delivered as a first\n"
	    "\t\tattempt failure so ZFS can retry; the injector does not\n"
	    "\t\tforce the same error on IO_RETRY/TRYHARD I/Os.  Without\n"
	    "\t\t'-F', the error is treated as already retried so fault\n"
	    "\t\tmanagement stats and ereports are generated immediately.\n"
	    "\n"
	    "\tzinject -d device -A <degrade|fault> pool\n"
	    "\t\tSet the device to the degraded or faulted state.\n"
	    "\n"
	    "\tzinject -d device -D latency:lanes [-T <read|write|all>]\n"
	    "\t\t[-Q priority] [-f frequency] pool\n"
	    "\n"
	    "\t\tAdd an artificial delay to IO requests on a particular\n"
	    "\t\tdevice, such that the requests take a minimum of 'latency'\n"
	    "\t\tmilliseconds to complete. Each delay has an associated\n"
	    "\t\tnumber of 'lanes' which defines the number of concurrent\n"
	    "\t\tIO requests that can be processed.\n"
	    "\n"
	    "\t\tFor example, with a single lane delay of 10 ms (-D 10:1),\n"
	    "\t\tthe device will only be able to service a single IO request\n"
	    "\t\tat a time with each request taking 10 ms to complete. So,\n"
	    "\t\tif only a single request is submitted every 10 ms, the\n"
	    "\t\taverage latency will be 10 ms; but if more than one request\n"
	    "\t\tis submitted every 10 ms, the average latency will be more\n"
	    "\t\tthan 10 ms.\n"
	    "\n"
	    "\t\tSimilarly, if a delay of 10 ms is specified to have two\n"
	    "\t\tlanes (-D 10:2), then the device will be able to service\n"
	    "\t\ttwo requests at a time, each with a minimum latency of\n"
	    "\t\t10 ms. So, if two requests are submitted every 10 ms, then\n"
	    "\t\tthe average latency will be 10 ms; but if more than two\n"
	    "\t\trequests are submitted every 10 ms, the average latency\n"
	    "\t\twill be more than 10 ms.\n"
	    "\n"
	    "\t\tAlso note, these delays are additive. So two invocations\n"
	    "\t\tof '-D 10:1', is roughly equivalent to a single invocation\n"
	    "\t\tof '-D 10:2'. This also means, one can specify multiple\n"
	    "\t\tlanes with differing target latencies. For example, an\n"
	    "\t\tinvocation of '-D 10:1' followed by '-D 25:2' will\n"
	    "\t\tcreate 3 lanes on the device; one lane with a latency\n"
	    "\t\tof 10 ms and two lanes with a 25 ms latency.\n"
	    "\n"
	    "\tzinject -P import|export -s <seconds> pool\n"
	    "\t\tAdd an artificial delay to a future pool import or export,\n"
	    "\t\tsuch that the operation takes a minimum of supplied seconds\n"
	    "\t\tto complete.\n"
	    "\n"
	    "\tzinject -I [-s <seconds> | -g <txgs>] pool\n"
	    "\t\tCause the pool to stop writing blocks yet not\n"
	    "\t\treport errors for a duration.  Simulates buggy hardware\n"
	    "\t\tthat fails to honor cache flush requests.\n"
	    "\t\tDefault duration is 30 seconds.  The machine is panicked\n"
	    "\t\tat the end of the duration.\n"
	    "\n"
	    "\tzinject -E <delay> [-a] [-m] [-f freq] [-l level] [-r range]\n"
	    "\t\t[-T iotype] [-t type object | -b bookmark pool]\n"
	    "\n"
	    "\t\tInject pipeline ready stage delays for the given object path\n"
	    "\t\t(data or dnode) or raw bookmark. The delay is specified in\n"
	    "\t\tmilliseconds.\n"
	    "\n"
	    "\tzinject -b objset:object:level:blkid pool\n"
	    "\n"
	    "\t\tInject an error into pool 'pool' with the numeric bookmark\n"
	    "\t\tspecified by the remaining tuple.  Each number is in\n"
	    "\t\thexadecimal, and only one block can be specified.\n"
	    "\n"
	    "\tzinject -n <point> [-e errno | -D msecs |\n"
	    "\t\t-A pause [-D msecs]] [-f freq] pool\n"
	    "\n"
	    "\t\tAct at a named injection point in the code.\n"
	    "\t\t-e\tReturn an error once (default 'io'), then clear\n"
	    "\t\t\tthe handler.\n"
	    "\t\t-D\tDelay each thread that reaches the point.\n"
	    "\t\t-A pause\tBlock each thread that reaches the point\n"
	    "\t\t\tuntil the handler is cleared (-c).  Use -w to wait\n"
	    "\t\t\tuntil a thread has reached it.  With -D, a pause\n"
	    "\t\t\talso ends after that many milliseconds.\n"
	    "\n"
	    "\tzinject -d device -A pause [-n point] [-T iotype]\n"
	    "\t\t[-Q priority] [-f freq] pool\n"
	    "\n"
	    "\t\tHold each I/O to the device at a hold point,\n"
	    "\t\tzio:vdev_io_start unless -n names another, until the\n"
	    "\t\thandler is cleared (-c).  -Q picks the I/O by priority\n"
	    "\t\t(sync_read, sync_write, async_read, async_write, scrub,\n"
	    "\t\tremoval, initializing, trim, rebuild or now); it also\n"
	    "\t\tgoes with -d and -e or -D.\n"
	    "\n"
	    "\tzinject [-q] <-t type> [-C dvas] [-e errno] [-l level]\n"
	    "\t\t[-r range] [-a] [-m] [-u] [-f freq] <object>\n"
	    "\n"
	    "\t\tInject an error into the object specified by the '-t' option\n"
	    "\t\tand the object descriptor.  The 'object' parameter is\n"
	    "\t\tinterpreted depending on the '-t' option.\n"
	    "\n"
	    "\t\t-q\tQuiet mode.  Only print out the handler number added.\n"
	    "\t\t-e\tInject a specific error.  Must be one of 'io',\n"
	    "\t\t\t'checksum', 'decompress', or 'decrypt'.  Default is 'io'.\n"
	    "\t\t-C\tInject the given error only into specific DVAs. The\n"
	    "\t\t\tDVAs should be specified as a list of 0-indexed DVAs\n"
	    "\t\t\tseparated by commas (ex. '0,2').\n"
	    "\t\t-l\tInject error at a particular block level. Default is "
	    "0.\n"
	    "\t\t-m\tAutomatically remount underlying filesystem.\n"
	    "\t\t-r\tInject error over a particular logical range of an\n"
	    "\t\t\tobject, specified as 'start[,end]'.  Numeric\n"
	    "\t\t\tsuffixes (K, M, G, T, P, E) are accepted.\n"
	    "\t\t\tWill be translated to the appropriate blkid\n"
	    "\t\t\trange according to the object's properties.\n"
	    "\t\t-a\tFlush the ARC cache.  Can be specified without any\n"
	    "\t\t\tassociated object.\n"
	    "\t\t-u\tUnload the associated pool.  Can be specified with only\n"
	    "\t\t\ta pool object.\n"
	    "\t\t-f\tOnly inject errors a fraction of the time.  Expressed as\n"
	    "\t\t\ta percentage between 0.0001 and 100.\n"
	    "\n"
	    "\t-t data\t\tInject an error into the plain file contents of a\n"
	    "\t\t\tfile.  The object must be specified as a complete path\n"
	    "\t\t\tto a file on a ZFS filesystem.\n"
	    "\n"
	    "\t-t dnode\tInject an error into the metadnode in the block\n"
	    "\t\t\tcorresponding to the dnode for a file or directory.  The\n"
	    "\t\t\t'-r' option is incompatible with this mode.  The object\n"
	    "\t\t\tis specified as a complete path to a file or directory\n"
	    "\t\t\ton a ZFS filesystem.\n"
	    "\n"
	    "\t-t <mos>\tInject errors into the MOS for objects of the given\n"
	    "\t\t\ttype.  Valid types are: mos, mosdir, config, bpobj,\n"
	    "\t\t\tspacemap, metaslab, errlog.  The only valid <object> is\n"
	    "\t\t\tthe poolname.\n");
}

static int
iter_handlers(int (*func)(int, const char *, zinject_record_t *, void *),
    void *data)
{
	zfs_cmd_t zc = {"\0"};
	int ret;

	while (zfs_ioctl(g_zfs, ZFS_IOC_INJECT_LIST_NEXT, &zc) == 0)
		if ((ret = func((int)zc.zc_guid, zc.zc_name,
		    &zc.zc_inject_record, data)) != 0)
			return (ret);

	if (errno != ENOENT) {
		(void) fprintf(stderr, "Unable to list handlers: %s\n",
		    strerror(errno));
		return (-1);
	}

	return (0);
}

static int
print_data_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	int *count = data;

	if (record->zi_guid != 0 || record->zi_func[0] != '\0' ||
	    record->zi_duration != 0) {
		return (0);
	}

	if (*count == 0) {
		(void) printf("%3s  %-15s  %-6s  %-6s  %-8s  %3s  %-4s  "
		    "%-15s  %-6s  %-15s\n", "ID", "POOL", "OBJSET", "OBJECT",
		    "TYPE", "LVL", "DVAs", "RANGE", "MATCH", "INJECT");
		(void) printf("---  ---------------  ------  "
		    "------  --------  ---  ----  ---------------  "
		    "------  ------\n");
	}

	*count += 1;

	char rangebuf[32];
	if (record->zi_start == 0 && record->zi_end == -1ULL)
		snprintf(rangebuf, sizeof (rangebuf), "all");
	else
		snprintf(rangebuf, sizeof (rangebuf), "[%llu, %llu]",
		    (u_longlong_t)record->zi_start,
		    (u_longlong_t)record->zi_end);


	(void) printf("%3d  %-15s  %-6llu  %-6llu  %-8s  %-3d  0x%02x  %-15s  "
	    "%6" PRIu64 "  %6" PRIu64 "\n", id, pool,
	    (u_longlong_t)record->zi_objset,
	    (u_longlong_t)record->zi_object, type_to_name(record->zi_type),
	    record->zi_level, record->zi_dvas, rangebuf,
	    record->zi_match_count, record->zi_inject_count);

	return (0);
}

static int
print_device_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	int *count = data;

	if (record->zi_guid == 0 || record->zi_func[0] != '\0')
		return (0);

	if (record->zi_cmd == ZINJECT_DELAY_IO)
		return (0);

	if (*count == 0) {
		(void) printf("%3s  %-15s  %-16s  %-5s  %-10s  %-9s  "
		    "%-6s  %-6s\n",
		    "ID", "POOL", "GUID", "TYPE", "ERROR", "FREQ",
		    "MATCH", "INJECT");
		(void) printf(
		    "---  ---------------  ----------------  "
		    "-----  ----------  ---------  "
		    "------  ------\n");
	}

	*count += 1;

	double freq = record->zi_freq == 0 ? 100.0f :
	    (((double)record->zi_freq) / ZI_PERCENTAGE_MAX) * 100.0f;

	(void) printf("%3d  %-15s  %llx  %-5s  %-10s  %8.4f%%  "
	    "%6" PRIu64 "  %6" PRIu64 "\n", id, pool,
	    (u_longlong_t)record->zi_guid,
	    iotype_to_str(record->zi_iotype), err_to_str(record->zi_error),
	    freq, record->zi_match_count, record->zi_inject_count);

	return (0);
}

static int
print_delay_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	int *count = data;

	if (record->zi_guid == 0 || record->zi_func[0] != '\0')
		return (0);

	if (record->zi_cmd != ZINJECT_DELAY_IO)
		return (0);

	if (*count == 0) {
		(void) printf("%3s  %-15s  %-16s  %-10s  %-5s  %-9s  "
		    "%-6s  %-6s\n",
		    "ID", "POOL", "GUID", "DELAY (ms)", "LANES", "FREQ",
		    "MATCH", "INJECT");
		(void) printf("---  ---------------  ----------------  "
		    "----------  -----  ---------  "
		    "------  ------\n");
	}

	*count += 1;

	double freq = record->zi_freq == 0 ? 100.0f :
	    (((double)record->zi_freq) / ZI_PERCENTAGE_MAX) * 100.0f;

	(void) printf("%3d  %-15s  %llx  %10llu  %5llu  %8.4f%%  "
	    "%6" PRIu64 "  %6" PRIu64 "\n", id, pool,
	    (u_longlong_t)record->zi_guid,
	    (u_longlong_t)NSEC2MSEC(record->zi_timer),
	    (u_longlong_t)record->zi_nlanes,
	    freq, record->zi_match_count, record->zi_inject_count);

	return (0);
}

static const char *
point_action_str(const zinject_record_t *record, boolean_t verbose)
{
	static char buf[64];

	switch (record->zi_type) {
	case ZINJECT_POINT_DELAY:
		(void) snprintf(buf, sizeof (buf), "delay%s%llums",
		    verbose ? " " : "=",
		    (u_longlong_t)NSEC2MSEC(record->zi_timer));
		return (buf);
	case ZINJECT_POINT_PAUSE:
		if (record->zi_timer == 0)
			return (verbose ? "pause until cleared" : "pause");
		(void) snprintf(buf, sizeof (buf), "%s%llums",
		    verbose ? "pause until cleared or for " : "pause<=",
		    (u_longlong_t)NSEC2MSEC(record->zi_timer));
		return (buf);
	default:
		(void) snprintf(buf, sizeof (buf), "error%s%s%s",
		    verbose ? " " : "=", err_to_str(record->zi_error),
		    verbose ? " (once)" : "");
		return (buf);
	}
}

static int
print_point_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	int *count = data;

	if (record->zi_cmd != ZINJECT_FUNC_FAULT)
		return (0);

	if (*count == 0) {
		(void) printf("%3s  %-15s  %-24s  %-12s  %6s  %s\n",
		    "ID", "POOL", "POINT", "ACTION", "MATCH", "INJECT");
		(void) printf("---  ---------------  ------------------------"
		    "  ------------  ------  ------\n");
	}

	*count += 1;

	(void) printf("%3d  %-15s  %-24s  %-12s  %6llu  %llu\n", id, pool,
	    record->zi_func, point_action_str(record, B_FALSE),
	    (u_longlong_t)record->zi_match_count,
	    (u_longlong_t)record->zi_inject_count);

	return (0);
}

static int
print_hold_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	int *count = data;

	if (record->zi_cmd != ZINJECT_DEVICE_HOLD)
		return (0);

	if (*count == 0) {
		(void) printf("%3s  %-15s  %-24s  %-16s  %-5s  %-12s  %-9s  "
		    "%6s  %s\n", "ID", "POOL", "POINT", "GUID", "TYPE",
		    "PRIORITY", "FREQ", "MATCH", "INJECT");
		(void) printf("---  ---------------  ------------------------"
		    "  ----------------  -----  ------------  ---------"
		    "  ------  ------\n");
	}

	*count += 1;

	double freq = record->zi_freq == 0 ? 100.0f :
	    (((double)record->zi_freq) / ZI_PERCENTAGE_MAX) * 100.0f;

	(void) printf("%3d  %-15s  %-24s  %-16llx  %-5s  %-12s  %8.4f%%  "
	    "%6llu  %llu\n", id, pool, record->zi_func,
	    (u_longlong_t)record->zi_guid, iotype_to_str(record->zi_iotype),
	    priority_to_str(record->zi_level), freq,
	    (u_longlong_t)record->zi_match_count,
	    (u_longlong_t)record->zi_inject_count);

	return (0);
}

static int
print_panic_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	int *count = data;

	if (record->zi_func[0] == '\0' ||
	    record->zi_cmd == ZINJECT_FUNC_FAULT ||
	    record->zi_cmd == ZINJECT_DEVICE_HOLD)
		return (0);

	if (*count == 0) {
		(void) printf("%3s  %-15s  %s\n", "ID", "POOL", "FUNCTION");
		(void) printf("---  ---------------  ----------------\n");
	}

	*count += 1;

	(void) printf("%3d  %-15s  %s\n", id, pool, record->zi_func);

	return (0);
}

static int
print_pool_delay_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	int *count = data;

	if (record->zi_cmd != ZINJECT_DELAY_IMPORT &&
	    record->zi_cmd != ZINJECT_DELAY_EXPORT) {
		return (0);
	}

	if (*count == 0) {
		(void) printf("%3s  %-19s  %-11s  %s\n",
		    "ID", "POOL", "DELAY (sec)", "COMMAND");
		(void) printf("---  -------------------  -----------"
		    "  -------\n");
	}

	*count += 1;

	(void) printf("%3d  %-19s  %-11llu  %s\n",
	    id, pool, (u_longlong_t)record->zi_duration,
	    record->zi_cmd == ZINJECT_DELAY_IMPORT ? "import": "export");

	return (0);
}

/*
 * Print all registered error handlers.  Returns the number of handlers
 * registered.
 */
static int
print_all_handlers(void)
{
	int count = 0, total = 0;

	(void) iter_handlers(print_device_handler, &count);
	if (count > 0) {
		total += count;
		(void) printf("\n");
		count = 0;
	}

	(void) iter_handlers(print_delay_handler, &count);
	if (count > 0) {
		total += count;
		(void) printf("\n");
		count = 0;
	}

	(void) iter_handlers(print_data_handler, &count);
	if (count > 0) {
		total += count;
		(void) printf("\n");
		count = 0;
	}

	(void) iter_handlers(print_pool_delay_handler, &count);
	if (count > 0) {
		total += count;
		(void) printf("\n");
		count = 0;
	}

	(void) iter_handlers(print_point_handler, &count);
	if (count > 0) {
		total += count;
		(void) printf("\n");
		count = 0;
	}

	(void) iter_handlers(print_hold_handler, &count);
	if (count > 0) {
		total += count;
		(void) printf("\n");
		count = 0;
	}

	(void) iter_handlers(print_panic_handler, &count);

	return (count + total);
}

static int
cancel_one_handler(int id, const char *pool, zinject_record_t *record,
    void *data)
{
	(void) pool, (void) record, (void) data;
	zfs_cmd_t zc = {"\0"};

	zc.zc_guid = (uint64_t)id;

	if (zfs_ioctl(g_zfs, ZFS_IOC_CLEAR_FAULT, &zc) != 0) {
		(void) fprintf(stderr, "failed to remove handler %d: %s\n",
		    id, strerror(errno));
		return (1);
	}

	return (0);
}

/*
 * Remove all fault injection handlers.
 */
static int
cancel_all_handlers(void)
{
	int ret = iter_handlers(cancel_one_handler, NULL);

	if (ret == 0)
		(void) printf("removed all registered handlers\n");

	return (ret);
}

/*
 * Remove a specific fault injection handler.
 */
static int
cancel_handler(int id)
{
	zfs_cmd_t zc = {"\0"};

	zc.zc_guid = (uint64_t)id;

	if (zfs_ioctl(g_zfs, ZFS_IOC_CLEAR_FAULT, &zc) != 0) {
		(void) fprintf(stderr, "failed to remove handler %d: %s\n",
		    id, strerror(errno));
		return (1);
	}

	(void) printf("removed handler %d\n", id);

	return (0);
}

/*
 * Register a new fault injection handler.
 */
static int
register_handler(const char *pool, int flags, zinject_record_t *record,
    int quiet)
{
	zfs_cmd_t zc = {"\0"};

	(void) strlcpy(zc.zc_name, pool, sizeof (zc.zc_name));
	zc.zc_inject_record = *record;
	zc.zc_guid = flags;

	if (zfs_ioctl(g_zfs, ZFS_IOC_INJECT_FAULT, &zc) != 0) {
		const char *errmsg = strerror(errno);

		switch (errno) {
		case EDOM:
			errmsg = "block level exceeds max level of object";
			break;
		case EEXIST:
			if (record->zi_cmd == ZINJECT_DELAY_IMPORT)
				errmsg = "pool already imported";
			if (record->zi_cmd == ZINJECT_DELAY_EXPORT)
				errmsg = "a handler already exists";
			break;
		case ENOENT:
			/* import delay injector running on older zfs module */
			if (record->zi_cmd == ZINJECT_DELAY_IMPORT)
				errmsg = "import delay injector not supported";
			break;
		case ENOTSUP:
			if (record->zi_cmd == ZINJECT_FUNC_FAULT ||
			    record->zi_cmd == ZINJECT_DEVICE_HOLD)
				errmsg = "injection points are not built into "
				    "this ZFS module (it needs --enable-debug "
				    "or --enable-inject-points)";
			break;
		default:
			break;
		}
		(void) fprintf(stderr, "failed to add handler: %s\n", errmsg);
		return (1);
	}

	if (flags & ZINJECT_NULL)
		return (0);

	if (quiet) {
		(void) printf("%llu\n", (u_longlong_t)zc.zc_guid);
	} else {
		boolean_t show_object = B_FALSE;
		boolean_t show_iotype = B_FALSE;
		(void) printf("Added handler %llu with the following "
		    "properties:\n", (u_longlong_t)zc.zc_guid);
		(void) printf("  pool: %s\n", pool);
		if (record->zi_guid) {
			(void) printf("  vdev: %llx\n",
			    (u_longlong_t)record->zi_guid);
			if (record->zi_cmd == ZINJECT_DEVICE_HOLD)
				(void) printf("  hold point: %s\n",
				    record->zi_func);
			if (record->zi_level != 0)
				(void) printf("  priority: %s\n",
				    priority_to_str(record->zi_level));
			show_iotype = B_TRUE;
		} else if (record->zi_cmd == ZINJECT_FUNC_FAULT) {
			(void) printf("  injection point: %s\n",
			    record->zi_func);
			(void) printf("  action: %s\n",
			    point_action_str(record, B_TRUE));
		} else if (record->zi_func[0] != '\0') {
			(void) printf("  panic function: %s\n",
			    record->zi_func);
		} else if (record->zi_duration > 0) {
			(void) printf(" time: %lld seconds\n",
			    (u_longlong_t)record->zi_duration);
		} else if (record->zi_duration < 0) {
			(void) printf(" txgs: %lld \n",
			    (u_longlong_t)-record->zi_duration);
		} else if (record->zi_timer > 0) {
			(void) printf(" timer: %lld ms\n",
			    (u_longlong_t)NSEC2MSEC(record->zi_timer));
			if (record->zi_cmd == ZINJECT_DELAY_READY) {
				show_object = B_TRUE;
				show_iotype = B_TRUE;
			}
		} else {
			show_object = B_TRUE;
		}
		if (show_iotype) {
			(void) printf("iotype: %s\n",
			    iotype_to_str(record->zi_iotype));
		}
		if (show_object) {
			(void) printf("objset: %llu\n",
			    (u_longlong_t)record->zi_objset);
			(void) printf("object: %llu\n",
			    (u_longlong_t)record->zi_object);
			(void) printf("  type: %llu\n",
			    (u_longlong_t)record->zi_type);
			(void) printf(" level: %d\n", record->zi_level);
			if (record->zi_start == 0 &&
			    record->zi_end == -1ULL)
				(void) printf(" range: all\n");
			else
				(void) printf(" range: [%llu, %llu)\n",
				    (u_longlong_t)record->zi_start,
				    (u_longlong_t)record->zi_end);
			(void) printf("  dvas: 0x%x\n", record->zi_dvas);
		}
	}

	return (0);
}

static int
perform_action(const char *pool, zinject_record_t *record, int cmd)
{
	zfs_cmd_t zc = {"\0"};

	ASSERT(cmd == VDEV_STATE_DEGRADED || cmd == VDEV_STATE_FAULTED);
	(void) strlcpy(zc.zc_name, pool, sizeof (zc.zc_name));
	zc.zc_guid = record->zi_guid;
	zc.zc_cookie = cmd;

	if (zfs_ioctl(g_zfs, ZFS_IOC_VDEV_SET_STATE, &zc) == 0)
		return (0);

	return (1);
}

static int
parse_delay(char *str, uint64_t *delay, uint64_t *nlanes)
{
	unsigned long scan_delay;
	unsigned long scan_nlanes;

	if (sscanf(str, "%lu:%lu", &scan_delay, &scan_nlanes) != 2)
		return (1);

	/*
	 * We explicitly disallow a delay of zero here, because we key
	 * off this value being non-zero in translate_device(), to
	 * determine if the fault is a ZINJECT_DELAY_IO fault or not.
	 */
	if (scan_delay == 0)
		return (1);

	/*
	 * The units for the CLI delay parameter is milliseconds, but
	 * the data passed to the kernel is interpreted as nanoseconds.
	 * Thus we scale the milliseconds to nanoseconds here, and this
	 * nanosecond value is used to pass the delay to the kernel.
	 */
	*delay = MSEC2NSEC(scan_delay);
	*nlanes = scan_nlanes;

	return (0);
}

static int
parse_frequency(const char *str, uint32_t *percent)
{
	double val;
	char *post;

	val = strtod(str, &post);
	if (post == NULL || *post != '\0')
		return (EINVAL);

	/* valid range is [0.0001, 100.0] */
	val /= 100.0f;
	if (val < 0.000001f || val > 1.0f)
		return (ERANGE);

	/* convert to an integer for use by kernel */
	*percent = ((uint32_t)(val * ZI_PERCENTAGE_MAX));

	return (0);
}

/*
 * This function converts a string specifier for DVAs into a bit mask.
 * The dva's provided by the user should be 0 indexed and separated by
 * a comma. For example:
 *	"1"	-> 0b0010  (0x2)
 *	"0,1"	-> 0b0011  (0x3)
 *	"0,1,2"	-> 0b0111  (0x7)
 */
static int
parse_dvas(const char *str, uint32_t *dvas_out)
{
	const char *c = str;
	uint32_t mask = 0;
	boolean_t need_delim = B_FALSE;

	/* max string length is 5 ("0,1,2") */
	if (strlen(str) > 5 || strlen(str) == 0)
		return (EINVAL);

	while (*c != '\0') {
		switch (*c) {
		case '0':
		case '1':
		case '2':
			/* check for pipe between DVAs */
			if (need_delim)
				return (EINVAL);

			/* check if this DVA has been set already */
			if (mask & (1 << ((*c) - '0')))
				return (EINVAL);

			mask |= (1 << ((*c) - '0'));
			need_delim = B_TRUE;
			break;
		case ',':
			need_delim = B_FALSE;
			break;
		default:
			/* check for invalid character */
			return (EINVAL);
		}
		c++;
	}

	/* check for dangling delimiter */
	if (!need_delim)
		return (EINVAL);

	*dvas_out = mask;
	return (0);
}

int
main(int argc, char **argv)
{
	int c;
	char *range = NULL;
	char *cancel = NULL;
	char *end;
	char *raw = NULL;
	char *device = NULL;
	int level = 0;
	int quiet = 0;
	int error = 0;
	int domount = 0;
	int io_type = ZINJECT_IOTYPE_ALL;
	int action = VDEV_STATE_UNKNOWN;
	err_type_t type = TYPE_INVAL;
	err_type_t label = TYPE_INVAL;
	zinject_record_t record = { 0 };
	char pool[MAXNAMELEN] = "";
	char dataset[MAXNAMELEN] = "";
	zfs_handle_t *zhp = NULL;
	int nowrites = 0;
	int dur_txg = 0;
	int dur_secs = 0;
	int ret;
	int flags = 0;
	uint32_t dvas = 0;
	hrtime_t ready_delay = -1;
	char *wait = NULL;
	hrtime_t wait_timeout = -1;
	char *delay_arg = NULL;
	int point_pause = 0;
	int error_given = 0;
	uint32_t priority = 0;
	char hold_point[MAXNAMELEN] = "";

	if ((g_zfs = libzfs_init()) == NULL) {
		(void) fprintf(stderr, "%s\n", libzfs_error_init(errno));
		return (1);
	}

	libzfs_print_on_error(g_zfs, B_TRUE);

	if ((zfs_fd = open(ZFS_DEV, O_RDWR)) < 0) {
		(void) fprintf(stderr, "failed to open ZFS device\n");
		libzfs_fini(g_zfs);
		return (1);
	}

	if (argc == 1) {
		/*
		 * No arguments.  Print the available handlers.  If there are no
		 * available handlers, direct the user to '-h' for help
		 * information.
		 */
		if (print_all_handlers() == 0) {
			(void) printf("No handlers registered.\n");
			(void) printf("Run 'zinject -h' for usage "
			    "information.\n");
		}
		libzfs_fini(g_zfs);
		return (0);
	}

	while ((c = getopt(argc, argv,
	    ":aA:b:C:d:D:E:f:Fg:qhIc:t:T:l:mn:r:s:e:uL:p:P:Q:w:W:")) != -1) {
		switch (c) {
		case 'a':
			flags |= ZINJECT_FLUSH_ARC;
			break;
		case 'A':
			if (strcasecmp(optarg, "degrade") == 0) {
				action = VDEV_STATE_DEGRADED;
			} else if (strcasecmp(optarg, "fault") == 0) {
				action = VDEV_STATE_FAULTED;
			} else if (strcasecmp(optarg, "pause") == 0) {
				point_pause = 1;
			} else {
				(void) fprintf(stderr, "invalid action '%s': "
				    "must be 'degrade', 'fault' or 'pause'\n",
				    optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'b':
			raw = optarg;
			break;
		case 'c':
			cancel = optarg;
			break;
		case 'C':
			ret = parse_dvas(optarg, &dvas);
			if (ret != 0) {
				(void) fprintf(stderr, "invalid DVA list '%s': "
				    "DVAs should be 0 indexed and separated by "
				    "commas.\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'd':
			device = optarg;
			break;
		case 'D':
			/* parsed below, once we know if this is for -n */
			delay_arg = optarg;
			break;
		case 'e':
			error_given = 1;
			error = str_to_err(optarg);
			if (error < 0) {
				(void) fprintf(stderr, "invalid error type "
				    "'%s': must be one of: io decompress "
				    "decrypt nxio dtl corrupt noop "
				    "io-prefail\n",
				    optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'f':
			ret = parse_frequency(optarg, &record.zi_freq);
			if (ret != 0) {
				(void) fprintf(stderr, "%sfrequency value must "
				    "be in the range [0.0001, 100.0]\n",
				    ret == EINVAL ? "invalid value: " :
				    ret == ERANGE ? "out of range: " : "");
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'F':
			record.zi_failfast = B_TRUE;
			break;
		case 'g':
			dur_txg = 1;
			record.zi_duration = (int)strtol(optarg, &end, 10);
			if (record.zi_duration <= 0 || *end != '\0') {
				(void) fprintf(stderr, "invalid duration '%s': "
				    "must be a positive integer\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			/* store duration of txgs as its negative */
			record.zi_duration *= -1;
			break;
		case 'h':
			usage();
			libzfs_fini(g_zfs);
			return (0);
		case 'I':
			/* default duration, if one hasn't yet been defined */
			nowrites = 1;
			if (dur_secs == 0 && dur_txg == 0)
				record.zi_duration = 30;
			break;
		case 'l':
			level = (int)strtol(optarg, &end, 10);
			if (*end != '\0') {
				(void) fprintf(stderr, "invalid level '%s': "
				    "must be an integer\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'm':
			domount = 1;
			break;
		case 'n':
			(void) strlcpy(record.zi_func, optarg,
			    sizeof (record.zi_func));
			record.zi_cmd = ZINJECT_FUNC_FAULT;
			if (error == 0)
				error = EIO;
			break;
		case 'p':
			(void) strlcpy(record.zi_func, optarg,
			    sizeof (record.zi_func));
			record.zi_cmd = ZINJECT_PANIC;
			break;
		case 'P':
			if (strcasecmp(optarg, "import") == 0) {
				record.zi_cmd = ZINJECT_DELAY_IMPORT;
			} else if (strcasecmp(optarg, "export") == 0) {
				record.zi_cmd = ZINJECT_DELAY_EXPORT;
			} else {
				(void) fprintf(stderr, "invalid command '%s': "
				    "must be 'import' or 'export'\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'q':
			quiet = 1;
			break;
		case 'r':
			range = optarg;
			flags |= ZINJECT_CALC_RANGE;
			break;
		case 's':
			dur_secs = 1;
			record.zi_duration = (int)strtol(optarg, &end, 10);
			if (record.zi_duration <= 0 || *end != '\0') {
				(void) fprintf(stderr, "invalid duration '%s': "
				    "must be a positive integer\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'Q':
			priority = str_to_priority(optarg);
			if (priority == 0) {
				(void) fprintf(stderr, "invalid priority "
				    "'%s': must be 'sync_read', 'sync_write', "
				    "'async_read', 'async_write', 'scrub', "
				    "'removal', 'initializing', 'trim', "
				    "'rebuild' or 'now'\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'T':
			io_type = str_to_iotype(optarg);
			if (io_type == ZINJECT_IOTYPES) {
				(void) fprintf(stderr, "invalid I/O type "
				    "'%s': must be 'read', 'write', 'free', "
				    "'claim', 'flush' or 'all'\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 't':
			if ((type = name_to_type(optarg)) == TYPE_INVAL &&
			    !MOS_TYPE(type)) {
				(void) fprintf(stderr, "invalid type '%s'\n",
				    optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'u':
			flags |= ZINJECT_UNLOAD_SPA;
			break;
		case 'w':
			wait = optarg;
			break;
		case 'E':
			ready_delay = MSEC2NSEC(strtol(optarg, &end, 10));
			if (ready_delay <= 0 || *end != '\0') {
				(void) fprintf(stderr, "invalid delay '%s': "
				    "must be a positive duration\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			record.zi_cmd = ZINJECT_DELAY_READY;
			record.zi_timer = ready_delay;
			break;
		case 'L':
			if ((label = name_to_type(optarg)) == TYPE_INVAL &&
			    !LABEL_TYPE(type)) {
				(void) fprintf(stderr, "invalid label type "
				    "'%s'\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case 'W':
			wait_timeout = MSEC2NSEC(strtol(optarg, &end, 10));
			if (wait_timeout < 0 || *end != '\0') {
				(void) fprintf(stderr, "invalid timeout '%s': "
				    "must be a non-negative integer\n", optarg);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			break;
		case ':':
			(void) fprintf(stderr, "option -%c requires an "
			    "operand\n", optopt);
			usage();
			libzfs_fini(g_zfs);
			return (1);
		case '?':
			(void) fprintf(stderr, "invalid option '%c'\n",
			    optopt);
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
	}

	argc -= optind;
	argv += optind;

	if (delay_arg != NULL && record.zi_cmd == ZINJECT_FUNC_FAULT) {
		unsigned long ms;

		if (sscanf(delay_arg, "%lu%n", &ms, &ret) != 1 ||
		    delay_arg[ret] != '\0' || ms == 0) {
			(void) fprintf(stderr, "invalid injection point "
			    "delay '%s': must be a number of milliseconds\n",
			    delay_arg);
			usage();
			libzfs_fini(g_zfs);
			return (1);
		}
		record.zi_timer = MSEC2NSEC(ms);
	} else if (delay_arg != NULL) {
		if (parse_delay(delay_arg, &record.zi_timer,
		    &record.zi_nlanes) != 0) {
			(void) fprintf(stderr, "invalid i/o delay "
			    "value: '%s'\n", delay_arg);
			usage();
			libzfs_fini(g_zfs);
			return (1);
		}
	}

	/*
	 * '-d device -A pause' holds I/O to the device at a hold point,
	 * zio:vdev_io_start unless -n names another.  It is a device handler,
	 * so take -n out of the way here.
	 */
	if (device != NULL && point_pause) {
		if (error_given || delay_arg != NULL ||
		    label != TYPE_INVAL) {
			(void) fprintf(stderr, "action 'pause' (-A) with a "
			    "device (-d) takes none of '-e', '-D' and '-L'\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
		if (record.zi_cmd == ZINJECT_FUNC_FAULT) {
			(void) strlcpy(hold_point, record.zi_func,
			    sizeof (hold_point));
			record.zi_func[0] = '\0';
			record.zi_cmd = ZINJECT_UNINITIALIZED;
		} else {
			(void) strlcpy(hold_point, "zio:vdev_io_start",
			    sizeof (hold_point));
		}
		error = 0;
	} else if (point_pause && record.zi_cmd != ZINJECT_FUNC_FAULT) {
		(void) fprintf(stderr, "action 'pause' (-A) requires an "
		    "injection point (-n) or a device (-d)\n");
		usage();
		libzfs_fini(g_zfs);
		return (2);
	}

	if (point_pause && action != VDEV_STATE_UNKNOWN) {
		(void) fprintf(stderr, "action 'pause' (-A) doesn't go with "
		    "'degrade' or 'fault'\n");
		usage();
		libzfs_fini(g_zfs);
		return (2);
	}

	if (priority != 0 && (device == NULL || label != TYPE_INVAL ||
	    action != VDEV_STATE_UNKNOWN)) {
		(void) fprintf(stderr, "priority (-Q) requires a "
		    "device (-d), and doesn't go with '-L' or with "
		    "'-A degrade|fault'\n");
		usage();
		libzfs_fini(g_zfs);
		return (2);
	}

	if (record.zi_duration != 0 && record.zi_cmd == 0)
		record.zi_cmd = ZINJECT_IGNORED_WRITES;

	/*
	 * '-c' and '-w' are invalid with any other options.
	 */
	if (raw != NULL || range != NULL || type != TYPE_INVAL ||
	    level != 0 || record.zi_cmd != ZINJECT_UNINITIALIZED ||
	    record.zi_freq > 0 || dvas != 0 || ready_delay >= 0) {
		if (cancel != NULL) {
			(void) fprintf(stderr, "cancel (-c) incompatible with "
			    "any other options\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
		if (wait != NULL) {
			(void) fprintf(stderr, "wait (-w) incompatible with "
			    "any other options\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
	}

	if (cancel != NULL) {
		if (wait != NULL) {
			(void) fprintf(stderr, "cancel (-c) incompatible with "
			    "wait (-w) option\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
		if (argc != 0) {
			(void) fprintf(stderr, "extraneous argument to '-c'\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (strcmp(cancel, "all") == 0) {
			return (cancel_all_handlers());
		} else {
			int id = (int)strtol(cancel, &end, 10);
			if (*end != '\0') {
				(void) fprintf(stderr, "invalid handle id '%s':"
				    " must be an integer or 'all'\n", cancel);
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
			return (cancel_handler(id));
		}
	}

	if (wait != NULL) {
		uint64_t state;
		if (argc != 0) {
			(void) fprintf(stderr, "extraneous argument to '-w'\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
		state = (uint64_t)strtoull(wait, &end, 10);
		if (*end != 0) {
			(void) fprintf(stderr, "invalid state '%s': "
			    "must be an unsigned integer\n", wait);
			usage();
			libzfs_fini(g_zfs);
			return (1);
		}
		error = lzc_wait_inject(&state, wait_timeout);
		if (error == ETIMEDOUT)
			(void) printf("wait timeout\n");
		else if (error != 0)
			(void) printf("wait failed: %s\n", strerror(error));
		else
			(void) printf("%"PRIu64"\n", state);
		return (error == 0 ? 0 : 1);
	}

	if (device != NULL) {
		/*
		 * Device (-d) injection uses a completely different mechanism
		 * for doing injection, so handle it separately here.
		 */
		if (raw != NULL || range != NULL || type != TYPE_INVAL ||
		    level != 0 || record.zi_cmd != ZINJECT_UNINITIALIZED ||
		    dvas != 0 || ready_delay >= 0) {
			(void) fprintf(stderr, "device (-d) incompatible with "
			    "data error injection\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (argc != 1) {
			(void) fprintf(stderr, "device (-d) injection requires "
			    "a single pool name\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		(void) strlcpy(pool, argv[0], sizeof (pool));
		dataset[0] = '\0';

		if (error == ECKSUM) {
			(void) fprintf(stderr, "device error type must be "
			    "'io', 'nxio' or 'corrupt'\n");
			libzfs_fini(g_zfs);
			return (1);
		}

		if (error == EILSEQ &&
		    (record.zi_freq == 0 || io_type != ZINJECT_IOTYPE_READ)) {
			(void) fprintf(stderr, "device corrupt errors require "
			    "io type read and a frequency value\n");
			libzfs_fini(g_zfs);
			return (1);
		}

		record.zi_iotype = io_type;
		record.zi_level = priority;
		if (translate_device(pool, device, label, &record) != 0) {
			libzfs_fini(g_zfs);
			return (1);
		}
		if (hold_point[0] != '\0') {
			record.zi_cmd = ZINJECT_DEVICE_HOLD;
			(void) strlcpy(record.zi_func, hold_point,
			    sizeof (record.zi_func));
		}

		if (record.zi_nlanes) {
			switch (io_type) {
			case ZINJECT_IOTYPE_READ:
			case ZINJECT_IOTYPE_WRITE:
			case ZINJECT_IOTYPE_ALL:
				break;
			default:
				(void) fprintf(stderr, "I/O type for a delay "
				    "must be 'read' or 'write'\n");
				usage();
				libzfs_fini(g_zfs);
				return (1);
			}
		}

		if (!error && hold_point[0] == '\0')
			error = ENXIO;

		if (action != VDEV_STATE_UNKNOWN)
			return (perform_action(pool, &record, action));

	} else if (raw != NULL) {
		if (range != NULL || type != TYPE_INVAL || level != 0 ||
		    record.zi_cmd != ZINJECT_UNINITIALIZED ||
		    record.zi_freq > 0 || dvas != 0) {
			(void) fprintf(stderr, "raw (-b) format with "
			    "any other options\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (argc != 1) {
			(void) fprintf(stderr, "raw (-b) format expects a "
			    "single pool name\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		(void) strlcpy(pool, argv[0], sizeof (pool));
		dataset[0] = '\0';

		if (error == ENXIO) {
			(void) fprintf(stderr, "data error type must be "
			    "'checksum' or 'io'\n");
			libzfs_fini(g_zfs);
			return (1);
		}

		if (record.zi_cmd == ZINJECT_UNINITIALIZED) {
			record.zi_cmd = ZINJECT_DATA_FAULT;
			if (!error)
				error = EIO;
		} else if (error != 0) {
			(void) fprintf(stderr, "error type -e incompatible "
			    "with delay injection\n");
			libzfs_fini(g_zfs);
			return (1);
		} else {
			record.zi_iotype = io_type;
		}

		if (translate_raw(raw, &record) != 0) {
			libzfs_fini(g_zfs);
			return (1);
		}
	} else if (record.zi_cmd == ZINJECT_PANIC) {
		if (raw != NULL || range != NULL || type != TYPE_INVAL ||
		    level != 0 || device != NULL || record.zi_freq > 0 ||
		    dvas != 0) {
			(void) fprintf(stderr, "%s incompatible with other "
			    "options\n", "import|export delay (-P)");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (argc < 1 || argc > 2) {
			(void) fprintf(stderr, "panic (-p) injection requires "
			    "a single pool name and an optional id\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		(void) strlcpy(pool, argv[0], sizeof (pool));
		if (argv[1] != NULL)
			record.zi_type = atoi(argv[1]);
		dataset[0] = '\0';
	} else if (record.zi_cmd == ZINJECT_DELAY_IMPORT ||
	    record.zi_cmd == ZINJECT_DELAY_EXPORT) {
		if (raw != NULL || range != NULL || type != TYPE_INVAL ||
		    level != 0 || device != NULL || record.zi_freq > 0 ||
		    dvas != 0) {
			(void) fprintf(stderr, "%s incompatible with other "
			    "options\n", "import|export delay (-P)");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (argc != 1 || record.zi_duration <= 0) {
			(void) fprintf(stderr, "import|export delay (-P) "
			    "injection requires a duration (-s) and a single "
			    "pool name\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		(void) strlcpy(pool, argv[0], sizeof (pool));
	} else if (record.zi_cmd == ZINJECT_IGNORED_WRITES) {
		if (raw != NULL || range != NULL || type != TYPE_INVAL ||
		    level != 0 || record.zi_freq > 0 || dvas != 0) {
			(void) fprintf(stderr, "hardware failure (-I) "
			    "incompatible with other options\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (nowrites == 0) {
			(void) fprintf(stderr, "-s or -g meaningless "
			    "without -I (ignore writes)\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		} else if (dur_secs && dur_txg) {
			(void) fprintf(stderr, "choose a duration either "
			    "in seconds (-s) or a number of txgs (-g) "
			    "but not both\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		} else if (argc != 1) {
			(void) fprintf(stderr, "ignore writes (-I) "
			    "injection requires a single pool name\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		(void) strlcpy(pool, argv[0], sizeof (pool));
		dataset[0] = '\0';
	} else if (record.zi_cmd == ZINJECT_FUNC_FAULT) {
		if (range != NULL || type != TYPE_INVAL || level != 0 ||
		    dvas != 0 || ready_delay >= 0 || flags != 0 ||
		    ((point_pause || delay_arg != NULL) + error_given) > 1) {
			(void) fprintf(stderr, "injection point (-n) takes "
			    "one of '-e', '-D' or '-A pause' (with an optional "
			    "'-D' bound), and '-f'\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
		if (argc != 1) {
			(void) fprintf(stderr, "injection point (-n) "
			    "requires a single pool name\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}
		if (point_pause) {
			record.zi_type = ZINJECT_POINT_PAUSE;
			error = 0;
		} else if (delay_arg != NULL) {
			record.zi_type = ZINJECT_POINT_DELAY;
			error = 0;
		} else {
			record.zi_type = ZINJECT_POINT_ERROR;
		}
		(void) strlcpy(pool, argv[0], sizeof (pool));
		dataset[0] = '\0';
	} else if (type == TYPE_INVAL) {
		if (flags == 0) {
			(void) fprintf(stderr, "at least one of '-b', '-d', "
			    "'-t', '-a', '-p', '-I' or '-u' "
			    "must be specified\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (argc == 1 && (flags & ZINJECT_UNLOAD_SPA)) {
			(void) strlcpy(pool, argv[0], sizeof (pool));
			dataset[0] = '\0';
		} else if (argc != 0) {
			(void) fprintf(stderr, "extraneous argument for "
			    "'-f'\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		flags |= ZINJECT_NULL;
	} else {
		if (argc != 1) {
			(void) fprintf(stderr, "missing object\n");
			usage();
			libzfs_fini(g_zfs);
			return (2);
		}

		if (error == ENXIO || error == EILSEQ) {
			(void) fprintf(stderr, "data error type must be "
			    "'checksum' or 'io'\n");
			libzfs_fini(g_zfs);
			return (1);
		}

		if (dvas != 0) {
			if (error == EACCES || error == EINVAL) {
				(void) fprintf(stderr, "the '-C' option may "
				    "not be used with logical data errors "
				    "'decrypt' and 'decompress'\n");
				libzfs_fini(g_zfs);
				return (1);
			}

			record.zi_dvas = dvas;
		}

		if (record.zi_cmd != ZINJECT_UNINITIALIZED && error != 0) {
			(void) fprintf(stderr, "error type -e incompatible "
			    "with delay injection\n");
			libzfs_fini(g_zfs);
			return (1);
		}

		if (error == EACCES) {
			if (type != TYPE_DATA) {
				(void) fprintf(stderr, "decryption errors "
				    "may only be injected for 'data' types\n");
				libzfs_fini(g_zfs);
				return (1);
			}

			record.zi_cmd = ZINJECT_DECRYPT_FAULT;
			/*
			 * Internally, ZFS actually uses ECKSUM for decryption
			 * errors since EACCES is used to indicate the key was
			 * not found.
			 */
			error = ECKSUM;
		} else if (record.zi_cmd == ZINJECT_UNINITIALIZED) {
			record.zi_cmd = ZINJECT_DATA_FAULT;
			if (!error)
				error = EIO;
		} else {
			record.zi_iotype = io_type;
		}

		if (translate_record(type, argv[0], range, level, &record, pool,
		    dataset) != 0) {
			libzfs_fini(g_zfs);
			return (1);
		}
	}

	/*
	 * If this is pool-wide metadata, unmount everything.  The ioctl() will
	 * unload the pool, so that we trigger spa-wide reopen of metadata next
	 * time we access the pool.
	 */
	if (dataset[0] != '\0' && domount) {
		if ((zhp = zfs_open(g_zfs, dataset,
		    ZFS_TYPE_DATASET)) == NULL) {
			libzfs_fini(g_zfs);
			return (1);
		}
		if (zfs_unmount(zhp, NULL, 0) != 0) {
			libzfs_fini(g_zfs);
			return (1);
		}
	}

	record.zi_error = error;

	ret = register_handler(pool, flags, &record, quiet);

	if (dataset[0] != '\0' && domount)
		ret = (zfs_mount(zhp, NULL, 0) != 0);

	libzfs_fini(g_zfs);

	return (ret);
}
