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
 * Add a draid log vdev to a pool.  zpool(8) only accepts mirror logs, but
 * the kernel accepts a log of any raid type, and ztest adds draid logs.
 *
 * usage: draid_log_add <pool> <nparity> <ndata> <nspares> <file> ...
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <libzfs.h>
#include <sys/fs/zfs.h>
#include <sys/nvpair.h>

static int
parse_u64(const char *s, uint64_t *valp)
{
	char *end = NULL;
	unsigned long long v;

	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno != 0 || end == s || *end != '\0')
		return (-1);

	*valp = (uint64_t)v;
	return (0);
}

int
main(int argc, char *argv[])
{
	libzfs_handle_t *hdl = NULL;
	zpool_handle_t *zhp = NULL;
	nvlist_t *nvroot = NULL;
	nvlist_t *draid = NULL;
	nvlist_t **child = NULL;
	uint64_t nparity;
	uint64_t ndata;
	uint64_t nspares;
	uint64_t nchildren;
	uint64_t ngroups = 1;
	int ret = 1;

	if (argc < 6) {
		(void) fprintf(stderr, "usage: %s <pool> <nparity> <ndata> "
		    "<nspares> <file> ...\n", argv[0]);
		return (2);
	}

	if (parse_u64(argv[2], &nparity) != 0 ||
	    parse_u64(argv[3], &ndata) != 0 ||
	    parse_u64(argv[4], &nspares) != 0) {
		(void) fprintf(stderr, "invalid numeric argument\n");
		return (2);
	}

	nchildren = argc - 5;
	if (nparity == 0 || ndata == 0 || nspares >= nchildren ||
	    nparity > nchildren - nspares ||
	    ndata > nchildren - nspares - nparity) {
		(void) fprintf(stderr, "invalid draid layout\n");
		return (2);
	}

	/* As in zpool(8): enough groups to fill a slice. */
	while (ngroups * (ndata + nparity) % (nchildren - nspares) != 0)
		ngroups++;

	child = calloc(nchildren, sizeof (nvlist_t *));
	if (child == NULL) {
		perror("calloc");
		return (1);
	}
	for (uint64_t c = 0; c < nchildren; c++) {
		child[c] = fnvlist_alloc();
		fnvlist_add_string(child[c], ZPOOL_CONFIG_TYPE, VDEV_TYPE_FILE);
		fnvlist_add_string(child[c], ZPOOL_CONFIG_PATH, argv[5 + c]);
	}

	draid = fnvlist_alloc();
	fnvlist_add_string(draid, ZPOOL_CONFIG_TYPE, VDEV_TYPE_DRAID);
	fnvlist_add_uint64(draid, ZPOOL_CONFIG_IS_LOG, 1);
	fnvlist_add_string(draid, ZPOOL_CONFIG_ALLOCATION_BIAS,
	    VDEV_ALLOC_BIAS_LOG);
	fnvlist_add_uint64(draid, ZPOOL_CONFIG_NPARITY, nparity);
	fnvlist_add_uint64(draid, ZPOOL_CONFIG_DRAID_NDATA, ndata);
	fnvlist_add_uint64(draid, ZPOOL_CONFIG_DRAID_NSPARES, nspares);
	fnvlist_add_uint64(draid, ZPOOL_CONFIG_DRAID_NGROUPS, ngroups);
	fnvlist_add_nvlist_array(draid, ZPOOL_CONFIG_CHILDREN,
	    (const nvlist_t **)child, nchildren);

	nvroot = fnvlist_alloc();
	fnvlist_add_string(nvroot, ZPOOL_CONFIG_TYPE, VDEV_TYPE_ROOT);
	fnvlist_add_nvlist_array(nvroot, ZPOOL_CONFIG_CHILDREN,
	    (const nvlist_t **)&draid, 1);

	if ((hdl = libzfs_init()) == NULL) {
		(void) fprintf(stderr, "%s\n", libzfs_error_init(errno));
		goto out;
	}
	libzfs_print_on_error(hdl, B_TRUE);
	if ((zhp = zpool_open(hdl, argv[1])) == NULL)
		goto out;

	if (zpool_add(zhp, nvroot, B_FALSE) == 0)
		ret = 0;

out:
	if (zhp != NULL)
		zpool_close(zhp);
	if (hdl != NULL)
		libzfs_fini(hdl);
	fnvlist_free(nvroot);
	fnvlist_free(draid);
	for (uint64_t c = 0; c < nchildren; c++)
		fnvlist_free(child[c]);
	free(child);

	return (ret);
}
