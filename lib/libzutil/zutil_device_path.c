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
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libzutil.h>

/* Substring from after the last slash, or the string itself if none */
const char *
zfs_basename(const char *path)
{
	const char *bn = strrchr(path, '/');
	return (bn ? bn + 1 : path);
}

/* Return index of last slash or -1 if none */
ssize_t
zfs_dirnamelen(const char *path)
{
	const char *end = strrchr(path, '/');
	return (end ? end - path : -1);
}

/*
 * Given a shorthand device name check if a file by that name exists in any
 * of the 'zpool_default_import_path' or ZPOOL_IMPORT_PATH directories.  If
 * one is found, store its fully qualified path in the 'path' buffer passed
 * by the caller and return 0, otherwise return an error.
 */
int
zfs_resolve_shortname(const char *name, char *path, size_t len)
{
	const char *env = getenv("ZPOOL_IMPORT_PATH");

	if (env) {
		for (;;) {
			env += strspn(env, ":");
			size_t dirlen = strcspn(env, ":");
			if (dirlen) {
				(void) snprintf(path, len, "%.*s/%s",
				    (int)dirlen, env, name);
				if (access(path, F_OK) == 0)
					return (0);

				env += dirlen;
			} else
				break;
		}
	} else {
		size_t count;
		const char *const *zpool_default_import_path =
		    zpool_default_search_paths(&count);

		for (size_t i = 0; i < count; ++i) {
			(void) snprintf(path, len, "%s/%s",
			    zpool_default_import_path[i], name);
			if (access(path, F_OK) == 0)
				return (0);
		}
	}

	/*
	 * The user can pass a relative path like ./file1 for the vdev. The path
	 * must contain a directory prefix like './file1' or '../file1'.  Simply
	 * passing 'file1' is not allowed, as it may match a block device name.
	 */
	if (strncmp(name, "./", 2) == 0 || strncmp(name, "../", 3) == 0) {
		char *resolved_path = realpath(name, NULL);
		if (resolved_path != NULL) {
			if (access(resolved_path, F_OK) == 0 &&
			    strlen(resolved_path) + 1 <= len) {
				if (strlcpy(path, resolved_path, len) < len) {
					free(resolved_path);
					return (0); /* success */
				}
			}
			free(resolved_path);
		}
	}
	return (errno = ENOENT);
}

/*
 * Given a shorthand device name look for a match against 'cmp_name'.  This
 * is done by checking all prefix expansions using either the default
 * 'zpool_default_import_paths' or the ZPOOL_IMPORT_PATH environment
 * variable.  Proper partition suffixes will be appended if this is a
 * whole disk.  When a match is found 0 is returned otherwise ENOENT.
 */
static int
zfs_strcmp_shortname(const char *name, const char *cmp_name, int wholedisk)
{
	int path_len, cmp_len, i = 0, error = ENOENT;
	char *dir, *env, *envdup = NULL, *tmp = NULL;
	char *path_name;
	const char *const *zpool_default_import_path = NULL;
	size_t count;

	cmp_len = strlen(cmp_name);
	env = getenv("ZPOOL_IMPORT_PATH");

	if (env) {
		envdup = strdup(env);
		if (envdup == NULL)
			return (ENOMEM);
		dir = strtok_r(envdup, ":", &tmp);
	} else {
		zpool_default_import_path = zpool_default_search_paths(&count);
		dir = (char *)zpool_default_import_path[i];
	}

	path_name = malloc(MAXPATHLEN);
	if (path_name == NULL) {
		free(envdup);
		return (ENOMEM);
	}

	while (dir) {
		/* Trim trailing directory slashes from ZPOOL_IMPORT_PATH */
		if (env) {
			while ((dir[0] != '\0') && (dir[strlen(dir)-1] == '/'))
				dir[strlen(dir)-1] = '\0';
		}

		path_len = snprintf(path_name, MAXPATHLEN, "%s/%s", dir, name);
		if (wholedisk)
			path_len = zfs_append_partition(path_name, MAXPATHLEN);

		if ((path_len == cmp_len) && strcmp(path_name, cmp_name) == 0) {
			error = 0;
			break;
		}

		if (env) {
			dir = strtok_r(NULL, ":", &tmp);
		} else if (++i < count) {
			dir = (char *)zpool_default_import_path[i];
		} else {
			dir = NULL;
		}
	}

	free(path_name);
	free(envdup);

	return (error);
}

/*
 * Given either a shorthand or fully qualified path name look for a match
 * against 'cmp'.  The passed name will be expanded as needed for comparison
 * purposes and redundant slashes stripped to ensure an accurate match.
 */
int
zfs_strcmp_pathname(const char *name, const char *cmp, int wholedisk)
{
	int path_len, cmp_len;
	char *path_name;
	char *cmp_name;
	size_t j = 0;

	/* Strip redundant slashes if they exist due to ZPOOL_IMPORT_PATH */
	cmp_name = malloc(strlen(cmp) + 2);
	if (cmp_name == NULL)
		return (ENOMEM);

	for (const char *p = cmp; *p != '\0'; ) {
		while (*p == '/')
			p++;
		if (*p == '\0')
			break;
		cmp_name[j++] = '/';
		while (*p != '\0' && *p != '/')
			cmp_name[j++] = *p++;
	}
	cmp_name[j] = '\0';

	if (name[0] != '/') {
		int err = zfs_strcmp_shortname(name, cmp_name, wholedisk);
		free(cmp_name);
		return (err);
	}

	path_name = malloc(MAXPATHLEN);
	if (path_name == NULL) {
		free(cmp_name);
		return (ENOMEM);
	}

	(void) strlcpy(path_name, name, MAXPATHLEN);
	path_len = strlen(path_name);
	cmp_len = strlen(cmp_name);

	if (wholedisk) {
		path_len = zfs_append_partition(path_name, MAXPATHLEN);
		if (path_len == -1) {
			free(path_name);
			free(cmp_name);
			return (ENOMEM);
		}
	}

	int rv = ((path_len != cmp_len) || strcmp(path_name, cmp_name)) ?
	    ENOENT : 0;
	free(path_name);
	free(cmp_name);
	return (rv);
}
