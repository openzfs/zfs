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
 * Copyright (c) 2025, Klara Inc.
 */

/*
 * Anyraid vdevs are a way to get the benefits of mirror (and, in the future,
 * raidz) vdevs while using disks with mismatched sizes. The primary goal of
 * this feature is maximizing the available space of the provided devices.
 * Performance is secondary to that goal; nice to have, but not required. This
 * feature is also designed to work on modern hard drives: while the feature
 * will work on drives smaller than 1TB, the default tuning values are
 * optimized for drives of at least that size.
 *
 * Anyraid works by splitting the vdev into "tiles". Each tile is the same
 * size; by default, 1/1024th of the size of the smallest disk in the vdev, or
 * 16GiB, whichever is larger. A tile represents an area of
 * logical-to-physical mapping: bytes within that logical tile are stored
 * physically together. Subsequent tiles may be stored in different locations
 * on the same disk, or different disks altogether. A mapping is stored on each
 * disk to enable the vdev to be read normally.
 *
 * When parity is not considered, this provides some small benefits (device
 * removal within the vdev is not yet implemented, but is very feasible, as is
 * rebalancing data onto new disks), but is not generally recommended. However,
 * if parity is considered, it is more useful. With mirror parity P, each
 * tile is allocated onto P separate disks, providing the reliability and
 * performance characteristics of a mirror vdev. In addition, because each tile
 * can be allocated separately, smaller drives can work together to mirror
 * larger ones dynamically and seamlessly.
 *
 * The mapping for these tiles is stored in a special area at the start of
 * each device. Each disk has 4 full copies of the tile map, which rotate
 * per txg in a similar manner to uberblocks. The tile map itself is 64MiB,
 * plus a small header (~8KiB) before it.
 *
 * The exact space that is allocatable in an anyraid vdev is not easy to
 * calculate in the general case. It's a variant of the bin-packing problem, so
 * an optimal solution is complex. However, this case seems to be a sub-problem
 * where greedy algorithms give optimal solutions, so that is what we do here.
 * Each tile is allocated from the P disks that have the most available
 * capacity. This does mean that calculating the size of a disk requires
 * running the allocation algorithm until completion, but for the relatively
 * small number of tiles we are working with, an O(n * log n) runtime is
 * acceptable.
 *
 * Currently, an anyraid vdev holds at most 2^8 disks and 2^20 tiles per disk
 * (2^16 for vdevs created with version 0 of the tile map). This means that by
 * default, the largest device that can be fully utilized by an anyraid vdev
 * is at least 1024 times the size of the smallest device that was present
 * during device creation, and at least 16PiB. The tile map has room for 2^24
 * 4-byte entries, 2^26 bytes = 64MiB, fewer than 2^8 disks of 2^20 tiles
 * would need, so the size of the vdev is capped at what the map can always
 * store (see VDEV_ANYRAID_MAX_TILES). The cap is only reached beyond 2^24
 * physical tiles, e.g. 16 disks of 2^20 tiles.
 *
 * When it comes to performance, there is a tradeoff. While the per-disk I/O
 * rates are equivalent to using mirrors (because only a small amount of extra
 * logic is used on top of the mirror code), the overall vdev throughput may
 * not be. This is because the actively used tiles may be allocated to the
 * same devices, leaving other devices idle for writes. This is especially true
 * as the variation in drive sizes increases. To some extent, this problem is
 * fundamental: writes fill up disks. If we want to fill all the disks, smaller
 * disks will not be able to satisfy as many writes. Rewrite- and read-heavy
 * workloads will encounter this problem to a lesser extent. The performance
 * downsides can be mitigated with smaller tile sizes, larger metaslabs,
 * and more active metaslab allocators.
 *
 * Checkpoints are currently supported by storing the maximum allocated tile
 * at the time of the checkpoint, and then discarding all tiles after that
 * when a checkpoint is rolled back. Because device addition is forbidden while
 * a checkpoint is outstanding, no more complex logic is required.
 *
 * Currently, anyraid vdevs only work with mirror-type parity. However, plans
 * for future work include:
 *   Raidz-type parity
 *   Anyraid vdev shrinking via device removal
 *   Rebalancing after device addition
 *
 * Possible future work also includes:
 *   Enabling rebalancing with an outstanding checkpoint
 *   Trim and initialize beyond the end of the allocated tiles
 *   Store device asizes so we can make better allocation decisions while a
 *     device is faulted
 */

#include <sys/zfs_context.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/vdev_impl.h>
#include <sys/vdev_anyraid.h>
#include <sys/vdev_mirror.h>

/*
 * The smallest allowable tile size. Shrinking this is mostly useful for
 * testing. Increasing it may be useful if you plan to add much larger disks to
 * an array in the future, and want to be sure their full capacity will be
 * usable.
 */
uint64_t vdev_anyraid_min_tile_size = (16ULL << 30);
/*
 * This controls how many tiles we have per disk (based on the smallest disk
 * present at creation time). A larger shift gives smaller tiles: less space
 * lost at the end of each disk, but a smaller largest usable disk.
 */
int vdev_anyraid_disk_shift = 10;

static inline uint64_t
vdev_anyraid_header_offset(vdev_t *vd, int id)
{
	uint64_t full_size = VDEV_ANYRAID_SINGLE_MAP_SIZE;
	if (id < VDEV_ANYRAID_START_COPIES)
		return (VDEV_LABEL_START_SIZE + id * full_size);
	else
		return (vd->vdev_psize - VDEV_LABEL_END_SIZE -
		    (VDEV_ANYRAID_MAP_COPIES - id) * full_size);
}

/*
 * The header stores each child's capacity in tiles, minus one, as a uint16
 * array in version 0 and a uint32 array in version 1, under the same key.
 * The bytes of a child's tiles have to fit in 64 bits.  With caps NULL, only
 * check that there are count valid ones.
 */
static int
anyraid_header_get_sizes(nvlist_t *nvl, uint16_t version, uint64_t tile_size,
    uint_t count, int32_t *caps)
{
	uint64_t max = MIN(VDEV_ANYRAID_MAX_TPD(version),
	    UINT64_MAX / tile_size);
	uint16_t *sizes16 = NULL;
	uint32_t *sizes32 = NULL;
	uint_t n = 0;
	int error = version == 0 ?
	    nvlist_lookup_uint16_array(nvl, VDEV_ANYRAID_HEADER_DISK_SIZES,
	    &sizes16, &n) :
	    nvlist_lookup_uint32_array(nvl, VDEV_ANYRAID_HEADER_DISK_SIZES,
	    &sizes32, &n);
	if (error != 0 || n != count)
		return (SET_ERROR(EINVAL));

	for (uint_t i = 0; i < count; i++) {
		uint32_t size = version == 0 ? sizes16[i] : sizes32[i];
		if (size >= max)
			return (SET_ERROR(EINVAL));
		if (caps != NULL)
			caps[i] = size + 1;
	}
	return (0);
}

static void
anyraid_header_add_sizes(nvlist_t *nvl, uint16_t version,
    uint32_t *sizes, uint_t count)
{
	if (version != 0) {
		fnvlist_add_uint32_array(nvl, VDEV_ANYRAID_HEADER_DISK_SIZES,
		    sizes, count);
		return;
	}

	uint16_t *sizes16 = kmem_alloc(sizeof (*sizes16) * count, KM_SLEEP);
	for (uint_t i = 0; i < count; i++)
		sizes16[i] = sizes[i];
	fnvlist_add_uint16_array(nvl, VDEV_ANYRAID_HEADER_DISK_SIZES, sizes16,
	    count);
	kmem_free(sizes16, sizeof (*sizes16) * count);
}

static inline int
anyraid_tile_compare(const void *p1, const void *p2)
{
	const anyraid_tile_t *r1 = p1, *r2 = p2;

	return (TREE_CMP(r1->at_tile_id, r2->at_tile_id));
}

static inline int
anyraid_child_compare(const void *p1, const void *p2)
{
	const vdev_anyraid_node_t *van1 = p1, *van2 = p2;

	int cmp = TREE_CMP(van2->van_capacity - van2->van_next_offset,
	    van1->van_capacity - van1->van_next_offset);
	if (cmp != 0)
		return (cmp);

	return (TREE_CMP(van1->van_id, van2->van_id));
}

/*
 * Initialize private VDEV specific fields from the nvlist.
 */
static int
vdev_anyraid_init(spa_t *spa, nvlist_t *nv, void **tsd)
{
	(void) spa;
	uint_t children;
	nvlist_t **child;
	int error = nvlist_lookup_nvlist_array(nv,
	    ZPOOL_CONFIG_CHILDREN, &child, &children);
	if (error != 0 || children > VDEV_ANYRAID_MAX_DISKS)
		return (SET_ERROR(EINVAL));

	uint64_t nparity;
	if (nvlist_lookup_uint64(nv, ZPOOL_CONFIG_NPARITY, &nparity) != 0)
		return (SET_ERROR(EINVAL));

	uint8_t parity_u8 = VAP_TYPES;
	if (nvlist_lookup_uint8(nv, ZPOOL_CONFIG_ANYRAID_PARITY_TYPE,
	    (uint8_t *)&parity_u8) != 0)
		return (SET_ERROR(EINVAL));
	vdev_anyraid_parity_type_t parity_type = parity_u8;
	if (parity_type != VAP_MIRROR)
		return (SET_ERROR(ENOTSUP));
	if (children < nparity + 1)
		return (SET_ERROR(EINVAL));

	vdev_anyraid_t *var = kmem_zalloc(sizeof (*var), KM_SLEEP);
	var->vd_parity_type = parity_type;
	var->vd_nparity = nparity;
	rw_init(&var->vd_lock, NULL, RW_DEFAULT, NULL);
	avl_create(&var->vd_tile_map, anyraid_tile_compare,
	    sizeof (anyraid_tile_t), offsetof(anyraid_tile_t, at_node));
	avl_create(&var->vd_children_tree, anyraid_child_compare,
	    sizeof (vdev_anyraid_node_t),
	    offsetof(vdev_anyraid_node_t, van_node));

	var->vd_children = kmem_zalloc(sizeof (*var->vd_children) * children,
	    KM_SLEEP);
	for (int c = 0; c < children; c++) {
		vdev_anyraid_node_t *van = kmem_zalloc(sizeof (*van), KM_SLEEP);
		van->van_id = c;
		avl_add(&var->vd_children_tree, van);
		var->vd_children[c] = van;
	}

	*tsd = var;
	return (0);
}

static void
vdev_anyraid_fini(vdev_t *vd)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	avl_destroy(&var->vd_tile_map);

	vdev_anyraid_node_t *node;
	void *cookie = NULL;
	while ((node = avl_destroy_nodes(&var->vd_children_tree, &cookie))) {
		kmem_free(node, sizeof (*node));
	}
	avl_destroy(&var->vd_children_tree);

	rw_destroy(&var->vd_lock);
	kmem_free(var->vd_children,
	    sizeof (*var->vd_children) * vd->vdev_children);
	kmem_free(var, sizeof (*var));
}

/*
 * Add ANYRAID specific fields to the config nvlist.
 */
static void
vdev_anyraid_config_generate(vdev_t *vd, nvlist_t *nv)
{
	ASSERT3P(vd->vdev_ops, ==, &vdev_anyraid_ops);
	vdev_anyraid_t *var = vd->vdev_tsd;

	fnvlist_add_uint64(nv, ZPOOL_CONFIG_NPARITY, var->vd_nparity);
	fnvlist_add_uint8(nv, ZPOOL_CONFIG_ANYRAID_PARITY_TYPE,
	    (uint8_t)var->vd_parity_type);
}

/*
 * Import/open related functions.
 */

/*
 * Add an entry to the tile map for the provided tile.
 */
static void
create_tile_entry(vdev_anyraid_t *var, anyraid_map_loc_entry_t *amle,
    uint8_t *pat_cnt, anyraid_tile_t **out_at, uint32_t *cur_tile)
{
	uint8_t disk = amle_get_disk(amle, var->vd_version);
	uint32_t offset = amle_get_offset(amle, var->vd_version);
	anyraid_tile_t *at = *out_at;

	if (*pat_cnt == 0) {
		at = kmem_alloc(sizeof (*at), KM_SLEEP);
		at->at_tile_id = *cur_tile;
		at->at_synced = 0;
		avl_add(&var->vd_tile_map, at);
		list_create(&at->at_list,
		    sizeof (anyraid_tile_node_t),
		    offsetof(anyraid_tile_node_t, atn_node));

		(*cur_tile)++;
	}

	anyraid_tile_node_t *atn = kmem_alloc(sizeof (*atn), KM_SLEEP);
	atn->atn_disk = disk;
	atn->atn_offset = offset;
	list_insert_tail(&at->at_list, atn);
	*pat_cnt = (*pat_cnt + 1) % (var->vd_nparity + 1);

	vdev_anyraid_node_t *van = var->vd_children[disk];
	avl_remove(&var->vd_children_tree, van);
	van->van_next_offset = MAX(van->van_next_offset, offset + 1);
	avl_add(&var->vd_children_tree, van);
	*out_at = at;
}

static void
anyraid_free_tile_map(vdev_anyraid_t *var)
{
	anyraid_tile_t *tile = NULL;
	void *cookie = NULL;
	while ((tile = avl_destroy_nodes(&var->vd_tile_map, &cookie))) {
		anyraid_tile_node_t *atn = NULL;
		while ((atn = list_remove_head(&tile->at_list)))
			kmem_free(atn, sizeof (*atn));
		list_destroy(&tile->at_list);
		kmem_free(tile, sizeof (*tile));
	}
}

static void
child_read_done(zio_t *zio)
{
	zio_t *pio = zio_unique_parent(zio);
	abd_t **cbp = pio->io_private;

	if (zio->io_error == 0) {
		mutex_enter(&pio->io_lock);
		if (*cbp == NULL)
			*cbp = zio->io_abd;
		else
			abd_free(zio->io_abd);
		mutex_exit(&pio->io_lock);
	} else {
		abd_free(zio->io_abd);
	}
}

static void
child_read(zio_t *zio, vdev_t *vd, int header, uint64_t reloff, uint64_t size,
    int checksum, void *private, int flags)
{
	for (int c = 0; c < vd->vdev_children; c++) {
		child_read(zio, vd->vdev_child[c], header, reloff, size,
		    checksum, private, flags);
	}

	if (vd->vdev_ops->vdev_op_leaf && vdev_readable(vd)) {
		uint64_t offset = vdev_anyraid_header_offset(vd, header) +
		    reloff;
		zio_nowait(zio_read_phys(zio, vd, offset, size,
		    abd_alloc_linear(size, B_TRUE), checksum,
		    child_read_done, private, ZIO_PRIORITY_SYNC_READ, flags,
		    B_FALSE));
	}
}

/*
 * This function is non-static for ZDB, and shouldn't be used for anything else.
 * Reads the tile map of copy 'mapping' of cvd, map_length bytes long, into
 * map_abds[], one SPA_MAXBLOCKSIZE buffer per block, each checked against its
 * checksum in 'header'.  The tile map is 64 MiB and the largest I/O 16 MiB, so
 * it takes up to 4 reads; a longer map_length, or one that is not a whole
 * number of entries, is invalid.  The caller frees the buffers, also on error.
 */
int
vdev_anyraid_read_map(vdev_t *cvd, int mapping, anyraid_header_t *header,
    uint32_t map_length, abd_t **map_abds, int flags)
{
	spa_t *spa = cvd->vdev_spa;
	uint64_t ashift = cvd->vdev_top->vdev_ashift;
	uint64_t header_size = VDEV_ANYRAID_MAP_HEADER_SIZE(ashift);

	if (map_length > VDEV_ANYRAID_MAP_SIZE ||
	    map_length % sizeof (anyraid_map_entry_t) != 0)
		return (SET_ERROR(EINVAL));

	zio_t *rio = zio_root(spa, NULL, NULL, flags);
	uint_t num_maps = (((int64_t)map_length - 1) / SPA_MAXBLOCKSIZE) + 1;

	for (int i = 0; i < num_maps; i++) {
		uint64_t length = MAX(P2ROUNDUP(MIN(map_length -
		    i * SPA_MAXBLOCKSIZE, SPA_MAXBLOCKSIZE), 1 << ashift),
		    1 << ashift);
		zio_eck_t *cksum = (zio_eck_t *)
		    &header->ah_buf[VDEV_ANYRAID_NVL_BYTES(ashift) +
		    i * sizeof (*cksum)];
		zio_t *nio = zio_null(rio, spa, cvd, NULL, &map_abds[i], flags);
		child_read(nio, cvd, mapping, header_size +
		    i * SPA_MAXBLOCKSIZE, length, ZIO_CHECKSUM_SHA256,
		    cksum, flags);
		zio_nowait(nio);
	}
	int error = zio_wait(rio);

	/* With no readable leaf under cvd, nothing was read. */
	for (int i = 0; error == 0 && i < num_maps; i++) {
		if (map_abds[i] == NULL)
			error = SET_ERROR(ENXIO);
	}
	return (error);
}

/*
 * This function is non-static for ZDB, and shouldn't be used for anything else.
 * Utility function that issues the read for the header and parses out the
 * nvlist.
 */
int
vdev_anyraid_open_header(vdev_t *cvd, int header, anyraid_header_t *out_header)
{
	spa_t *spa = cvd->vdev_spa;
	uint64_t ashift = cvd->vdev_top->vdev_ashift;
	uint64_t header_size = VDEV_ANYRAID_MAP_HEADER_SIZE(ashift);
	int flags = ZIO_FLAG_CONFIG_WRITER | ZIO_FLAG_CANFAIL |
	    ZIO_FLAG_SPECULATIVE;

	abd_t *header_abd = NULL;
	zio_t *rio = zio_root(spa, NULL, &header_abd, flags);
	child_read(rio, cvd, header, 0, header_size, ZIO_CHECKSUM_LABEL,
	    NULL, flags);

	int error;
	if ((error = zio_wait(rio)) != 0) {
		zfs_dbgmsg("Error %d reading anyraid header %d on vdev %s",
		    error, header, cvd->vdev_path);
		abd_free(header_abd);
		return (error);
	}

	char *header_buf = abd_borrow_buf(header_abd, header_size);
	nvlist_t *header_nvl;
	error = nvlist_unpack(header_buf, header_size, &header_nvl,
	    KM_SLEEP);
	if (error != 0) {
		zfs_dbgmsg("Error %d unpacking anyraid header %d on vdev %s",
		    error, header, cvd->vdev_path);
		abd_return_buf(header_abd, header_buf, header_size);
		abd_free(header_abd);
		return (error);
	}
	out_header->ah_abd = header_abd;
	out_header->ah_buf = header_buf;
	out_header->ah_nvl = header_nvl;
	out_header->ah_mapping = header;
	out_header->ah_target = spa_load_max_txg(spa);
	out_header->ah_vd = cvd;

	return (0);
}

static void
free_header(anyraid_header_t *header, uint64_t header_size)
{
	fnvlist_free(header->ah_nvl);
	abd_return_buf(header->ah_abd, header->ah_buf, header_size);
	abd_free(header->ah_abd);
}

/*
 * This function is non-static for ZDB, and shouldn't be used for anything else.
 *
 * Iterate over all the copies of the map for the given child vdev. For each,
 * if it passes sanity checks, add it to the tree
 */
int
vdev_anyraid_open_mappings(vdev_t *cvd, avl_tree_t *tree)
{
	vdev_t *vd = cvd->vdev_top;
	spa_t *spa = cvd->vdev_spa;
	uint64_t ashift = cvd->vdev_top->vdev_ashift;
	int error = 0;
	uint64_t header_size = VDEV_ANYRAID_MAP_HEADER_SIZE(ashift);

	anyraid_header_t *header = kmem_alloc(sizeof (*header),
	    KM_SLEEP);
	for (int i = 0; i < VDEV_ANYRAID_MAP_COPIES; i++) {
		error = vdev_anyraid_open_header(cvd, i, header);

		if (error)
			continue;

		nvlist_t *hnvl = header->ah_nvl;
		uint16_t version;
		if ((error = nvlist_lookup_uint16(hnvl,
		    VDEV_ANYRAID_HEADER_VERSION, &version)) != 0) {
			free_header(header, header_size);
			zfs_dbgmsg("Anyraid header %d on vdev %s: missing "
			    "version", i, cvd->vdev_path);
			continue;
		}
		if (version > VDEV_ANYRAID_VERSION) {
			free_header(header, header_size);
			error = SET_ERROR(ENOTSUP);
			zfs_dbgmsg("Anyraid header %d on vdev %s: invalid "
			    "version %u", i, cvd->vdev_path, version);
			continue;
		}

		uint64_t pool_guid = 0;
		if (nvlist_lookup_uint64(hnvl, VDEV_ANYRAID_HEADER_GUID,
		    &pool_guid) != 0 || pool_guid != spa_guid(spa)) {
			free_header(header, header_size);
			error = SET_ERROR(EINVAL);
			zfs_dbgmsg("Anyraid header %d on vdev %s: guid "
			    "mismatch: %llu %llu", i, cvd->vdev_path,
			    (u_longlong_t)pool_guid,
			    (u_longlong_t)spa_guid(spa));
			continue;
		}

		uint64_t written_txg;
		if (nvlist_lookup_uint64(hnvl, VDEV_ANYRAID_HEADER_TXG,
		    &written_txg) != 0) {
			free_header(header, header_size);
			error = SET_ERROR(EINVAL);
			zfs_dbgmsg("Anyraid header %d on vdev %s: no txg",
			    i, cvd->vdev_path);
			continue;
		}
		header->ah_txg = written_txg;

		nvlist_t *nvl = header->ah_nvl;
		uint64_t tile_size;
		uint32_t map_length;
		if (!nvlist_exists(nvl, VDEV_ANYRAID_HEADER_DISK) ||
		    nvlist_lookup_uint64(nvl, VDEV_ANYRAID_HEADER_TILE_SIZE,
		    &tile_size) != 0 ||
		    nvlist_lookup_uint32(nvl, VDEV_ANYRAID_HEADER_LENGTH,
		    &map_length) != 0) {
			free_header(header, header_size);
			error = SET_ERROR(EINVAL);
			continue;
		}
		/*
		 * A tile holds a block of the largest size, and no block
		 * crosses one.
		 */
		if (tile_size < SPA_MAXBLOCKSIZE || !ISP2(tile_size)) {
			free_header(header, header_size);
			error = SET_ERROR(EINVAL);
			zfs_dbgmsg("Anyraid header %d on vdev %s: invalid "
			    "tile size %llu", i, cvd->vdev_path,
			    (u_longlong_t)tile_size);
			continue;
		}

		if (anyraid_header_get_sizes(nvl, version, tile_size,
		    vd->vdev_children, NULL) != 0) {
			free_header(header, header_size);
			error = SET_ERROR(EINVAL);
			continue;
		}
		avl_add(tree, header);
		header = kmem_alloc(sizeof (*header), KM_SLEEP);
	}
	kmem_free(header, sizeof (*header));
	return (error);
}

/*
 * This function is non-static for ZDB
 */
int
vdev_anyraid_header_compar(const void *a, const void *b)
{
	const anyraid_header_t *ha = a, *hb = b;
	uint64_t target_txg = ha->ah_target;
	uint64_t dist_a = ha->ah_txg > target_txg ?
	    ha->ah_txg - target_txg : target_txg - ha->ah_txg;
	uint64_t dist_b = hb->ah_txg > target_txg ?
	    hb->ah_txg - target_txg : target_txg - hb->ah_txg;

	int cmp = TREE_CMP(dist_a, dist_b);
	if (cmp != 0)
		return (cmp);
	cmp = TREE_CMP(ha->ah_mapping, hb->ah_mapping);
	if (cmp != 0)
		return (cmp);
	cmp = TREE_PCMP(ha->ah_vd, hb->ah_vd);
	ASSERT(cmp);
	return (cmp);
}

static int
anyraid_open_existing(vdev_t *vd, int32_t **child_capacities)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	uint64_t ashift = vd->vdev_ashift;
	spa_t *spa = vd->vdev_spa;
	int flags = ZIO_FLAG_CONFIG_WRITER | ZIO_FLAG_CANFAIL |
	    ZIO_FLAG_SPECULATIVE;
	uint64_t header_size = VDEV_ANYRAID_MAP_HEADER_SIZE(ashift);
	boolean_t checkpoint_rb = spa_importing_checkpoint(spa);

	int lasterror = 0;
	avl_tree_t t;
	avl_create(&t, vdev_anyraid_header_compar, sizeof (anyraid_header_t),
	    offsetof(anyraid_header_t, ah_node));
	for (uint64_t i = 0; i < vd->vdev_children; i++) {
		vdev_t *cvd = vd->vdev_child[i];
		if (cvd->vdev_open_error != 0) {
			cvd = NULL;
			continue;
		}
		int error = vdev_anyraid_open_mappings(cvd, &t);
		if (error != 0) {
			lasterror = error;
			continue;
		}
	}
	if (avl_numnodes(&t) == 0) {
		avl_destroy(&t);
		return (lasterror);
	}
	uint64_t min_txg = spa_current_txg(spa) -
	    (vd->vdev_reopening ? 1 : 0);
	anyraid_header_t *header = avl_first(&t);
	ASSERT(header);
loop:
	/* We've tried every mapping, time to give up */
	if (header == NULL) {
		vd->vdev_stat.vs_aux = VDEV_AUX_NO_REPLICAS;
		goto out;
	}
	int mapping = header->ah_mapping;
	uint64_t txg = header->ah_txg;
	vdev_t *cvd = header->ah_vd;
	if (txg < min_txg) {
		zfs_dbgmsg("Anyraid opening header from child %llu mapping "
		    "%d, which was written in txg %llu, which is before the "
		    "current txg of %llu", (u_longlong_t)cvd->vdev_id,
		    mapping, (u_longlong_t)txg,
		    (u_longlong_t)min_txg);
	}

	var->vd_last_map = mapping;
	nvlist_t *nvl = header->ah_nvl;
	uint64_t tile_size = fnvlist_lookup_uint64(nvl,
	    VDEV_ANYRAID_HEADER_TILE_SIZE);
	uint32_t map_length = fnvlist_lookup_uint32(nvl,
	    VDEV_ANYRAID_HEADER_LENGTH);
	var->vd_version = fnvlist_lookup_uint16(nvl,
	    VDEV_ANYRAID_HEADER_VERSION);
	uint_t count = vd->vdev_children;

	*child_capacities = kmem_alloc(sizeof (**child_capacities) * count,
	    KM_SLEEP);
	VERIFY0(anyraid_header_get_sizes(nvl, var->vd_version, tile_size,
	    count, *child_capacities));
	if (vd->vdev_reopening) {
		lasterror = 0;
		goto out;
	}

	var->vd_checkpoint_tile = INT64_MAX;
	(void) nvlist_lookup_int64(nvl,
	    VDEV_ANYRAID_HEADER_CHECKPOINT, &var->vd_checkpoint_tile);

	/*
	 * When processing the mapping, we need to iterate across the separate
	 * buffers of the map.
	 */
	abd_t *map_abds[VDEV_ANYRAID_MAP_SIZE / SPA_MAXBLOCKSIZE] = {0};
	int i;
	int error = vdev_anyraid_read_map(cvd, mapping, header,
	    map_length, map_abds, flags);
	if (error != 0) {
		for (i = 0; i < ARRAY_SIZE(map_abds); i++)
			abd_free(map_abds[i]);
		zfs_dbgmsg("Error opening anyraid vdev %llu: map read error %d",
		    (u_longlong_t)vd->vdev_id, error);
		header = AVL_NEXT(&t, header);
		kmem_free(*child_capacities, sizeof (**child_capacities) *
		    count);
		lasterror = error;
		goto loop;
	}

	uint32_t map = -1, cur_tile = 0;
	/*
	 * For now, all entries are the size of a uint32_t. If that
	 * ever changes, the logic here needs to be altered to work for
	 * adaptive sizes, including entries split across 16MiB boundaries.
	 */
	uint32_t size = sizeof (anyraid_map_loc_entry_t);
	uint8_t *map_buf = NULL;
	uint8_t pat_cnt = 0;
	anyraid_tile_t *at = NULL;
	uint64_t abd_length = 1 << ashift;
	for (uint32_t off = 0; off < map_length; off += size) {
		if (checkpoint_rb && cur_tile > var->vd_checkpoint_tile &&
		    pat_cnt == 0)
			break;
		/* Bounding tile numbers also keeps skips from wrapping them. */
		if (pat_cnt == 0 && cur_tile >= VDEV_ANYRAID_MAX_TILES) {
			zfs_dbgmsg("Invalid tile %u", cur_tile);
			error = SET_ERROR(EINVAL);
			break;
		}

		int next_map = off / SPA_MAXBLOCKSIZE;
		if (map != next_map) {
			// switch maps
			if (map != -1) {
				abd_return_buf(map_abds[map], map_buf,
				    SPA_MAXBLOCKSIZE);
			}
			abd_length = MIN(map_length -
			    next_map * SPA_MAXBLOCKSIZE, SPA_MAXBLOCKSIZE);
			map_buf = abd_borrow_buf(map_abds[next_map],
			    abd_length);
			map = next_map;

#ifdef _ZFS_BIG_ENDIAN
			byteswap_uint32_array(map_buf, abd_length);
#endif
		}
		anyraid_map_entry_t *entry =
		    (anyraid_map_entry_t *)(map_buf + (off % SPA_MAXBLOCKSIZE));
		uint8_t type = ame_get_type(entry, var->vd_version);
		switch (type) {
			case AMET_SKIP: {
				anyraid_map_skip_entry_t *amse =
				    &entry->ame_u.ame_amse;
				if (pat_cnt) {
					zfs_dbgmsg("Invalid entry type %d",
					    type);
					error = SET_ERROR(EINVAL);
					off = map_length;
				}
				cur_tile += amse_get_skip_count(amse,
				    var->vd_version);
				break;
			}
			case AMET_LOC: {
				anyraid_map_loc_entry_t *amle =
				    &entry->ame_u.ame_amle;
				uint32_t disk = amle_get_disk(amle,
				    var->vd_version);
				if (disk >= vd->vdev_children) {
					zfs_dbgmsg("Invalid disk %u of %llu",
					    disk,
					    (u_longlong_t)vd->vdev_children);
					error = SET_ERROR(EINVAL);
					off = map_length;
					break;
				}
				uint32_t offset = amle_get_offset(amle,
				    var->vd_version);
				if (offset >= (*child_capacities)[disk]) {
					zfs_dbgmsg("Invalid offset %u of %d on "
					    "disk %u", offset,
					    (*child_capacities)[disk], disk);
					error = SET_ERROR(EINVAL);
					off = map_length;
					break;
				}
				create_tile_entry(var, amle,
				    &pat_cnt, &at, &cur_tile);
				break;
			}
			default:
				zfs_dbgmsg("Invalid entry type %d", type);
				error = SET_ERROR(ENOTSUP);
				off = map_length;
		}
	}
	if (error == 0 && pat_cnt != 0) {
		zfs_dbgmsg("Map ends inside tile %u", cur_tile - 1);
		error = SET_ERROR(EINVAL);
	}
	if (map_buf)
		abd_return_buf(map_abds[map], map_buf, abd_length);

	var->vd_tile_size = tile_size;

	for (i = 0; i < ARRAY_SIZE(map_abds); i++)
		abd_free(map_abds[i]);

	if (error != 0) {
		/* Drop the tiles this mapping added before trying the next. */
		anyraid_free_tile_map(var);
		for (i = 0; i < vd->vdev_children; i++) {
			vdev_anyraid_node_t *van = var->vd_children[i];
			avl_remove(&var->vd_children_tree, van);
			van->van_next_offset = 0;
			avl_add(&var->vd_children_tree, van);
		}
		header = AVL_NEXT(&t, header);
		kmem_free(*child_capacities, sizeof (**child_capacities) *
		    count);
		lasterror = error;
		goto loop;
	}
	/*
	 * Now that we have the tile map read in, we have to reopen the
	 * children to properly set and handle the min_asize
	 */
	for (i = 0; i < vd->vdev_children; i++) {
		vdev_t *cvd = vd->vdev_child[i];
		cvd->vdev_min_asize = vdev_get_min_asize(cvd);
	}

	lasterror = 0;
	int numerrors = 0;
	for (int c = 0; c < vd->vdev_children; c++) {
		vdev_t *cvd = vd->vdev_child[c];

		/*
		 * The child was opened before the tile size was known, so
		 * vdev_open() could not check it against the tiles the map
		 * records for it.  A device that shrank, or was reused after
		 * the map was written, can hold fewer of them, or none: fail
		 * it as vdev_open() fails a device below its min_asize.
		 */
		if (cvd->vdev_open_error == 0 && cvd->vdev_asize <
		    VDEV_ANYRAID_TOTAL_MAP_SIZE +
		    (*child_capacities)[c] * tile_size) {
			vdev_dbgmsg(cvd, "too small for its %d anyraid tiles",
			    (*child_capacities)[c]);
			vdev_set_state(cvd, B_TRUE, VDEV_STATE_CANT_OPEN,
			    VDEV_AUX_BAD_LABEL);
			cvd->vdev_open_error = SET_ERROR(EINVAL);
		}
		if (cvd->vdev_open_error != 0) {
			lasterror = cvd->vdev_open_error;
			numerrors++;
			continue;
		}
	}

	if (numerrors > var->vd_nparity) {
		vd->vdev_stat.vs_aux = VDEV_AUX_NO_REPLICAS;
		kmem_free(*child_capacities, sizeof (**child_capacities) *
		    count);
		*child_capacities = NULL;
	} else {
		lasterror = 0;
	}

out:
	{
		void *cookie = NULL;
		while ((header = avl_destroy_nodes(&t, &cookie)) != NULL) {
			free_header(header, header_size);
			kmem_free(header, sizeof (*header));
		}
	}
	avl_destroy(&t);
	return (lasterror);
}

/*
 * When creating a new anyraid vdev, this function calculates the tile size
 * to use. We take (by default) 1/1024th of the size of the smallest disk or 16
 * GiB, whichever is larger, rounded up to a power of two.
 */
static int
anyraid_calculate_size(vdev_t *vd)
{
	vdev_anyraid_t *var = vd->vdev_tsd;

	uint64_t smallest_disk_size = UINT64_MAX;
	uint64_t disk_shift = vdev_anyraid_disk_shift;
	uint64_t min_size = vdev_anyraid_min_tile_size;
	uint_t toosmall = 0;

	for (int c = 0; c < vd->vdev_children; c++) {
		vdev_t *cvd = vd->vdev_child[c];
		uint64_t disk_size = MAX(VDEV_ANYRAID_TOTAL_MAP_SIZE,
		    cvd->vdev_asize) - VDEV_ANYRAID_TOTAL_MAP_SIZE;
		smallest_disk_size = MIN(smallest_disk_size, disk_size);
	}
	ASSERT3U(smallest_disk_size, !=, UINT64_MAX);

	/*
	 * Rounding the tile size up to a power of two can take it past the
	 * smallest disk, with a minimum that is not a power of two or a
	 * shift of 0, so the disks are checked against the rounded size.
	 */
	uint64_t tile_size = 0;
	uint64_t need = MAX(1 << disk_shift, min_size);
	if (smallest_disk_size >= need) {
		tile_size = MAX(smallest_disk_size >> disk_shift, min_size);
		tile_size = 1ULL << highbit64(tile_size - 1);
		need = tile_size;
	}

	if (smallest_disk_size < need) {
		for (int c = 0; c < vd->vdev_children; c++) {
			vdev_t *cvd = vd->vdev_child[c];
			uint64_t disk_size = MAX(VDEV_ANYRAID_TOTAL_MAP_SIZE,
			    cvd->vdev_asize) - VDEV_ANYRAID_TOTAL_MAP_SIZE;
			if (disk_size < need)
				toosmall++;
		}
		char **vdevs = kmem_alloc(toosmall * sizeof (*vdevs),
		    KM_SLEEP);
		int idx = 0;
		uint_t ashift = 0;
		for (int c = 0; c < vd->vdev_children; c++) {
			vdev_t *cvd = vd->vdev_child[c];
			uint64_t disk_size = MAX(VDEV_ANYRAID_TOTAL_MAP_SIZE,
			    cvd->vdev_asize) - VDEV_ANYRAID_TOTAL_MAP_SIZE;
			if (disk_size < need) {
				char *namebuf = kmem_zalloc(MAXPATHLEN,
				    KM_SLEEP);
				vdevs[idx++] = vdev_name(cvd, namebuf,
				    MAXPATHLEN);
				ashift = MAX(ashift, cvd->vdev_ashift);
			}
		}
		ASSERT3U(idx, ==, toosmall);
		spa_t *spa = vd->vdev_spa;
		if (spa->spa_create_info == NULL) {
			nvlist_t *nv = fnvlist_alloc();
			fnvlist_add_string_array(nv, ZPOOL_CREATE_INFO_VDEV,
			    (const char *const *)vdevs, toosmall);
			fnvlist_add_uint64(nv, ZPOOL_CREATE_INFO_SIZE,
			    need + VDEV_ANYRAID_TOTAL_MAP_SIZE);
			spa->spa_create_info = nv;
		}
		for (int i = 0; i < toosmall; i++)
			kmem_free(vdevs[i], MAXPATHLEN);
		kmem_free(vdevs, toosmall * sizeof (*vdevs));
		return (SET_ERROR(ENOLCK));
	}

	var->vd_tile_size = tile_size;
	var->vd_version = VDEV_ANYRAID_VERSION;

	/*
	 * Later, we're going to cap the metaslab size at the tile
	 * size, so we need a tile to hold at least enough to store a
	 * max-size block, or we'll assert in that code.
	 */
	if (var->vd_tile_size < SPA_MAXBLOCKSIZE)
		return (SET_ERROR(ENOSPC));
	return (0);
}

struct tile_count {
	avl_node_t node;
	int disk;
	int remaining;
};

static int
rc_compar(const void *a, const void *b)
{
	const struct tile_count *ra = a;
	const struct tile_count *rb = b;

	int cmp = TREE_CMP(rb->remaining, ra->remaining);
	if (cmp != 0)
		return (cmp);
	return (TREE_CMP(rb->disk, ra->disk));
}

/*
 * I think the only way to calculate the asize for anyraid devices is to
 * actually run the allocation algorithm and see what we end up with. It's a
 * variant of the bin-packing problem, which is NP-hard. Thankfully
 * a first-fit descending algorithm seems to give optimal results for this
 * variant. The result is capped at VDEV_ANYRAID_MAX_TILES / width tiles, so
 * that the tile map can always store every tile of the vdev.
 */
static uint64_t
calculate_asize(vdev_t *vd, uint64_t *num_tiles)
{
	vdev_anyraid_t *var = vd->vdev_tsd;

	if (var->vd_nparity == 0) {
		uint64_t count = 0;
		for (int c = 0; c < vd->vdev_children; c++) {
			count += num_tiles[c];
		}
		return (MIN(count, VDEV_ANYRAID_MAX_TILES) * var->vd_tile_size);
	}

	/*
	 * Sort the disks by the number of additional tiles they can store.
	 */
	avl_tree_t t;
	avl_create(&t, rc_compar, sizeof (struct tile_count),
	    offsetof(struct tile_count, node));
	for (int c = 0; c < vd->vdev_children; c++) {
		if (num_tiles[c] == 0) {
			ASSERT(vd->vdev_child[c]->vdev_open_error);
			continue;
		}
		struct tile_count *rc = kmem_alloc(sizeof (*rc), KM_SLEEP);
		rc->disk = c;
		rc->remaining = num_tiles[c] -
		    var->vd_children[c]->van_next_offset;
		avl_add(&t, rc);
	}

	uint32_t map_width = var->vd_nparity + 1;
	uint64_t count = avl_numnodes(&var->vd_tile_map);
	struct tile_count **cur = kmem_alloc(sizeof (*cur) * map_width,
	    KM_SLEEP);
	for (;;) {
		/* Grab the nparity + 1 children with the most free capacity */
		for (int c = 0; c < map_width; c++) {
			struct tile_count *rc = avl_first(&t);
			ASSERT(rc);
			cur[c] = rc;
			avl_remove(&t, rc);
		}
		struct tile_count *rc = cur[map_width - 1];
		struct tile_count *next = avl_first(&t);
		uint64_t next_rem = next == NULL ? 0 : next->remaining;
		ASSERT3U(next_rem, <=, rc->remaining);
		/* If one of the top N + 1 has no capacity left, we're done */
		if (rc->remaining == 0)
			break;

		/*
		 * This is a performance optimization; if the child with the
		 * lowest free capacity of the ones we've selected has N more
		 * capacity than the next child, the next N iterations would
		 * all select the same children. So to save time, we add N
		 * tiles right now and reduce our iteration count.
		 */
		uint64_t this_iter = MAX(1, rc->remaining - next_rem);
		count += this_iter;

		/* Re-add the selected children with their reduced capacity */
		for (int c = 0; c < map_width; c++) {
			ASSERT3U(cur[c]->remaining, >=, this_iter);
			cur[c]->remaining -= this_iter;
			avl_add(&t, cur[c]);
		}
	}
	for (int c = 0; c < map_width; c++)
		kmem_free(cur[c], sizeof (*cur[c]));
	kmem_free(cur, sizeof (*cur) * map_width);
	void *cookie = NULL;
	struct tile_count *node;

	while ((node = avl_destroy_nodes(&t, &cookie)) != NULL)
		kmem_free(node, sizeof (*node));
	avl_destroy(&t);
	return (MIN(count, VDEV_ANYRAID_MAX_TILES / map_width) *
	    var->vd_tile_size);
}

static int
vdev_anyraid_open(vdev_t *vd, uint64_t *asize, uint64_t *max_asize,
    uint64_t *logical_ashift, uint64_t *physical_ashift, cred_t *cr)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	int lasterror = 0;
	int numerrors = 0;

	vdev_open_children(vd, cr);

	for (int c = 0; c < vd->vdev_children; c++) {
		vdev_t *cvd = vd->vdev_child[c];

		if (cvd->vdev_open_error != 0) {
			lasterror = cvd->vdev_open_error;
			numerrors++;
			continue;
		}
	}

	/*
	 * If we have more faulted disks than parity, we can't open the device.
	 */
	if (numerrors > var->vd_nparity) {
		vd->vdev_stat.vs_aux = VDEV_AUX_NO_REPLICAS;
		return (lasterror);
	}

	int32_t *child_capacities = NULL;
	if (vd->vdev_reopening) {
		child_capacities = kmem_alloc(sizeof (*child_capacities) *
		    vd->vdev_children, KM_SLEEP);
		for (uint64_t c = 0; c < vd->vdev_children; c++) {
			child_capacities[c] = var->vd_children[c]->van_capacity;
		}
	} else if (spa_load_state(vd->vdev_spa) != SPA_LOAD_CREATE &&
	    spa_load_state(vd->vdev_spa) != SPA_LOAD_ERROR &&
	    spa_load_state(vd->vdev_spa) != SPA_LOAD_NONE) {
		int error = anyraid_open_existing(vd, &child_capacities);
		if (error)
			return (error);
	} else {
		int error = anyraid_calculate_size(vd);
		if (error != 0)
			return (error);
		/*
		 * A new vdev has no capacity recorded for a child that failed
		 * to open, and vdev_create() needs every child anyway.  Those
		 * that failed before their size was known are reported as too
		 * small above.
		 */
		if (numerrors != 0)
			return (lasterror);
	}

	/* In tiles: 2^20 tiles of 16TiB would overflow a byte count. */
	uint64_t max_tpd = VDEV_ANYRAID_MAX_TPD(var->vd_version);

	/*
	 * Calculate the number of tiles each child could fit, then use that
	 * to calculate the asize and min_asize.
	 */
	uint64_t *num_tiles = kmem_zalloc(vd->vdev_children *
	    sizeof (*num_tiles), KM_SLEEP);
	for (int c = 0; c < vd->vdev_children; c++) {
		vdev_t *cvd = vd->vdev_child[c];

		if (cvd->vdev_open_error == 0) {
			vdev_set_min_asize(cvd);
			num_tiles[c] = MIN(max_tpd, (cvd->vdev_asize -
			    VDEV_ANYRAID_TOTAL_MAP_SIZE) / var->vd_tile_size);
		} else {
			ASSERT(child_capacities);
			num_tiles[c] = child_capacities[c];
		}

		avl_remove(&var->vd_children_tree, var->vd_children[c]);
		var->vd_children[c]->van_capacity = num_tiles[c];
		avl_add(&var->vd_children_tree, var->vd_children[c]);
	}
	*asize = calculate_asize(vd, num_tiles);

	for (int i = 0; i < vd->vdev_children; i++) {
		vdev_t *cvd = vd->vdev_child[i];
		cvd->vdev_min_asize = vdev_get_min_asize(cvd);
	}

	for (int c = 0; c < vd->vdev_children; c++) {
		vdev_t *cvd = vd->vdev_child[c];

		if (cvd->vdev_open_error == 0) {
			num_tiles[c] = MIN(max_tpd, (cvd->vdev_max_asize -
			    VDEV_ANYRAID_TOTAL_MAP_SIZE) / var->vd_tile_size);
		} else {
			num_tiles[c] = child_capacities[c] + 1;
		}
	}
	*max_asize = calculate_asize(vd, num_tiles);

	if (child_capacities) {
		kmem_free(child_capacities, sizeof (*child_capacities) *
		    vd->vdev_children);
	}
	for (int c = 0; c < vd->vdev_children; c++) {
		vdev_t *cvd = vd->vdev_child[c];

		if (cvd->vdev_open_error != 0)
			continue;

		*logical_ashift = MAX(*logical_ashift, cvd->vdev_ashift);
		*physical_ashift = vdev_best_ashift(*logical_ashift,
		    *physical_ashift, cvd->vdev_physical_ashift);
	}
	kmem_free(num_tiles, vd->vdev_children * sizeof (*num_tiles));
	return (0);
}

/*
 * We cap the metaslab size at the tile size. This prevents us from having to
 * split IOs across multiple tiles, which would be complex extra logic for
 * little gain.
 */
static void
vdev_anyraid_metaslab_size(vdev_t *vd, uint64_t *shiftp)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	*shiftp = MIN(*shiftp, highbit64(var->vd_tile_size) - 1);
}

static void
vdev_anyraid_close(vdev_t *vd)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	for (int c = 0; c < vd->vdev_children; c++) {
		if (vd->vdev_child[c] != NULL)
			vdev_close(vd->vdev_child[c]);
	}
	if (vd->vdev_reopening)
		return;
	anyraid_free_tile_map(var);
}

/*
 * I/O related functions.
 */

/*
 * Configure the mirror_map and then hand the write off to the normal mirror
 * logic.
 */
static void
vdev_anyraid_mirror_start(zio_t *zio, anyraid_tile_t *tile)
{
	vdev_t *vd = zio->io_vd;
	vdev_anyraid_t *var = vd->vdev_tsd;
	mirror_map_t *mm = vdev_mirror_map_alloc(var->vd_nparity + 1, B_FALSE,
	    B_FALSE);
	uint64_t rsize = var->vd_tile_size;

	anyraid_tile_node_t *atn = list_head(&tile->at_list);
	for (int c = 0; c < mm->mm_children; c++) {
		ASSERT(atn);
		mirror_child_t *mc = &mm->mm_child[c];
		vdev_t *cvd = vd->vdev_child[atn->atn_disk];
		mc->mc_vd = cvd;
		mc->mc_offset = VDEV_ANYRAID_START_OFFSET +
		    atn->atn_offset * rsize + zio->io_offset % rsize;
		/* A child that failed to open may be too small for it */
		ASSERT(vdev_is_dead(cvd) || mc->mc_offset <
		    cvd->vdev_psize - VDEV_LABEL_END_SIZE);
		mm->mm_rebuilding = mc->mc_rebuilding = B_FALSE;
		atn = list_next(&tile->at_list, atn);
	}
	ASSERT(atn == NULL);

	zio->io_vsd = mm;
	zio->io_vsd_ops = &vdev_mirror_vsd_ops;

	vdev_mirror_io_start_impl(zio, mm);
}

typedef struct anyraid_map {
	abd_t *am_abd;
} anyraid_map_t;

static void
vdev_anyraid_map_free_vsd(zio_t *zio)
{
	anyraid_map_t *mm = zio->io_vsd;
	abd_free(mm->am_abd);
	mm->am_abd = NULL;
	kmem_free(mm, sizeof (*mm));
}

const zio_vsd_ops_t vdev_anyraid_vsd_ops = {
	.vsd_free = vdev_anyraid_map_free_vsd,
};

static void
vdev_anyraid_child_done(zio_t *zio)
{
	zio_t *pio = zio->io_private;
	pio->io_error = zio_worst_error(pio->io_error, zio->io_error);
}

/*
 * How many more stripes of the given width the free tiles can form, with at
 * most one tile per child in each stripe: the largest k for which the sum of
 * MIN(nfree[c], k) is at least width * k.  That is needed, as a child gives
 * at most one tile to each of k stripes, and enough, as dealing the tiles out
 * one child after the other, round-robin over the k stripes, never puts two
 * tiles of a child in one stripe.  Taking the children with the most free
 * tiles, as the allocator and calculate_asize() do, forms that many stripes.
 */
static uint64_t
anyraid_free_stripes(const uint64_t *nfree, int children, uint_t width)
{
	uint64_t lo = 0;
	uint64_t hi = 0;
	for (int c = 0; c < children; c++)
		hi += nfree[c];
	hi /= width;
	while (lo < hi) {
		uint64_t mid = (lo + hi + 1) / 2;
		uint64_t sum = 0;
		for (int c = 0; c < children; c++)
			sum += MIN(nfree[c], mid);
		if (sum >= width * mid)
			lo = mid;
		else
			hi = mid - 1;
	}
	return (lo);
}

/*
 * Pick the children of a new tile when some children cannot be written.
 * The asize assumes that the free tiles can still form every stripe left to
 * map, which taking the children with the most free tiles always keeps true.
 * Use as few unwriteable children as possible while keeping that true: a
 * choice is taken only if the free tiles left after it can still form every
 * stripe left to map.  For a given number of unwriteable children, the
 * writeable and the unwriteable children with the most free tiles leave at
 * least as many stripes as any other choice, so they are the only ones to
 * try.  Returns B_FALSE when every child is writeable or no choice keeps the
 * stripes.
 */
static boolean_t
anyraid_pick_writeable(vdev_t *vd, vdev_anyraid_node_t **vans, uint_t width)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	int children = vd->vdev_children;
	int c;

	for (c = 0; c < children; c++) {
		if (!vdev_writeable(vd->vdev_child[c]))
			break;
	}
	if (c == children)
		return (B_FALSE);

	uint64_t *nfree = kmem_alloc(sizeof (*nfree) * children, KM_SLEEP);
	vdev_anyraid_node_t **live = kmem_alloc(sizeof (*live) * children,
	    KM_SLEEP);
	vdev_anyraid_node_t **dead = kmem_alloc(sizeof (*dead) * children,
	    KM_SLEEP);
	uint_t nlive = 0;
	uint_t ndead = 0;
	for (vdev_anyraid_node_t *van = avl_first(&var->vd_children_tree);
	    van != NULL; van = AVL_NEXT(&var->vd_children_tree, van)) {
		int32_t left = van->van_capacity - van->van_next_offset;
		nfree[van->van_id] = MAX(left, 0);
		if (left <= 0)
			continue;
		if (vdev_writeable(vd->vdev_child[van->van_id]))
			live[nlive++] = van;
		else
			dead[ndead++] = van;
	}

	boolean_t picked = B_FALSE;
	uint64_t before = anyraid_free_stripes(nfree, children, width);
	uint_t d = nlive < width ? width - nlive : 0;
	for (; before > 0 && !picked && d <= MIN(width, ndead); d++) {
		for (uint_t i = 0; i < width; i++) {
			vans[i] = i < width - d ? live[i] :
			    dead[i - (width - d)];
			nfree[vans[i]->van_id]--;
		}
		picked = anyraid_free_stripes(nfree, children, width) ==
		    before - 1;
		for (uint_t i = 0; i < width; i++)
			nfree[vans[i]->van_id]++;
	}
	kmem_free(dead, sizeof (*dead) * children);
	kmem_free(live, sizeof (*live) * children);
	kmem_free(nfree, sizeof (*nfree) * children);
	return (picked);
}

static anyraid_tile_t *
vdev_anyraid_map_impl(vdev_t *vd, uint64_t tile_id, avl_index_t where)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	anyraid_tile_t *tile = kmem_alloc(sizeof (*tile), KM_SLEEP);
	tile->at_tile_id = tile_id;
	tile->at_synced = UINT64_MAX - VDEV_ANYRAID_MAP_COPIES;
	list_create(&tile->at_list, sizeof (anyraid_tile_node_t),
	    offsetof(anyraid_tile_node_t, atn_node));

	uint_t width = var->vd_nparity + 1;
	vdev_anyraid_node_t **vans = kmem_alloc(sizeof (*vans) * width,
	    KM_SLEEP);
	boolean_t picked = anyraid_pick_writeable(vd, vans, width);
	for (int i = 0; i < width; i++) {
		if (!picked)
			vans[i] = avl_first(&var->vd_children_tree);
		ASSERT(vans[i] && vans[i]->van_next_offset <
		    vans[i]->van_capacity);
		avl_remove(&var->vd_children_tree, vans[i]);

		anyraid_tile_node_t *atn =
		    kmem_alloc(sizeof (*atn), KM_SLEEP);
		atn->atn_disk = vans[i]->van_id;
		atn->atn_offset =
		    vans[i]->van_next_offset++;
		list_insert_tail(&tile->at_list, atn);
	}
	for (int i = 0; i < width; i++)
		avl_add(&var->vd_children_tree, vans[i]);

	kmem_free(vans, sizeof (*vans) * width);
	avl_insert(&var->vd_tile_map, tile, where);
	return (tile);
}

void
vdev_anyraid_map(vdev_t *vd, uint64_t offset)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	uint64_t rsize = var->vd_tile_size;
	uint64_t tile_id = offset / rsize;

	anyraid_tile_t search;
	search.at_tile_id = tile_id;
	avl_index_t where;
	rw_enter(&var->vd_lock, RW_WRITER);
	anyraid_tile_t *tile = avl_find(&var->vd_tile_map, &search,
	    &where);
	if (tile != NULL) {
		/*
		 * In this case the tile is mapped, just not synced yet; we can
		 * return.
		 */
		rw_exit(&var->vd_lock);
		return;
	}
	(void) vdev_anyraid_map_impl(vd, tile_id, where);
	rw_exit(&var->vd_lock);
}

static void
vdev_anyraid_io_start(zio_t *zio)
{
	vdev_t *vd = zio->io_vd;
	vdev_anyraid_t *var = vd->vdev_tsd;
	uint64_t rsize = var->vd_tile_size;

	uint64_t start_tile_id = zio->io_offset / rsize;
	anyraid_tile_t search;
	search.at_tile_id = start_tile_id;
	avl_index_t where;
	rw_enter(&var->vd_lock, RW_READER);
	anyraid_tile_t *tile = avl_find(&var->vd_tile_map, &search,
	    &where);

	/*
	 * If we're doing an I/O somewhere that hasn't been allocated yet, we
	 * may need to allocate a new tile. Upgrade to a write lock so we can
	 * safely modify the data structure, and then check if someone else
	 * beat us to it.
	 */
	if (tile == NULL) {
		rw_exit(&var->vd_lock);
		rw_enter(&var->vd_lock, RW_WRITER);
		tile = avl_find(&var->vd_tile_map, &search, &where);
	}
	if (tile == NULL) {
		ASSERT3U(zio->io_type, ==, ZIO_TYPE_WRITE);
		zfs_dbgmsg("Allocating tile %llu for zio %px",
		    (u_longlong_t)start_tile_id, zio);
		tile = vdev_anyraid_map_impl(vd, start_tile_id, where);
	}
	rw_exit(&var->vd_lock);

	ASSERT3U(zio->io_offset % rsize + zio->io_size, <=,
	    var->vd_tile_size);

	if (var->vd_nparity > 0) {
		vdev_anyraid_mirror_start(zio, tile);
		zio_execute(zio_batch_rele(zio));
		return;
	}

	anyraid_tile_node_t *atn = list_head(&tile->at_list);
	vdev_t *cvd = vd->vdev_child[atn->atn_disk];
	uint64_t child_offset = atn->atn_offset * rsize +
	    zio->io_offset % rsize;
	child_offset += VDEV_ANYRAID_START_OFFSET;

	anyraid_map_t *mm = kmem_alloc(sizeof (*mm), KM_SLEEP);
	mm->am_abd = abd_get_offset(zio->io_abd, 0);
	zio->io_vsd = mm;
	zio->io_vsd_ops = &vdev_anyraid_vsd_ops;

	zio_t *cio = zio_vdev_child_io(zio, zio->io_bp, cvd, child_offset,
	    mm->am_abd, zio->io_size, zio->io_type, zio->io_priority, 0,
	    vdev_anyraid_child_done, zio);
	zio_nowait(cio);

	zio_execute(zio);
}

static void
vdev_anyraid_io_done(zio_t *zio)
{
	vdev_t *vd = zio->io_vd;
	vdev_anyraid_t *var = vd->vdev_tsd;

	if (var->vd_nparity > 0)
		vdev_mirror_io_done(zio);
}

static void
vdev_anyraid_state_change(vdev_t *vd, int faulted, int degraded)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	if (faulted > var->vd_nparity) {
		vdev_set_state(vd, B_FALSE, VDEV_STATE_CANT_OPEN,
		    VDEV_AUX_NO_REPLICAS);
	} else if (degraded + faulted != 0) {
		vdev_set_state(vd, B_FALSE, VDEV_STATE_DEGRADED, VDEV_AUX_NONE);
	} else {
		vdev_set_state(vd, B_FALSE, VDEV_STATE_HEALTHY, VDEV_AUX_NONE);
	}
}

/*
 * Determine if any portion of the provided block resides on a child vdev
 * with a dirty DTL and therefore needs to be resilvered.  The function
 * assumes that at least one DTL is dirty which implies that full stripe
 * width blocks must be resilvered.
 */
static boolean_t
vdev_anyraid_need_resilver(vdev_t *vd, const dva_t *dva, size_t psize,
    uint64_t phys_birth)
{
	(void) psize;
	vdev_anyraid_t *var = vd->vdev_tsd;

	if (phys_birth != TXG_UNKNOWN && !vdev_dtl_contains(vd, DTL_PARTIAL,
	    phys_birth, 1))
		return (B_FALSE);

	uint64_t start_tile_id = DVA_GET_OFFSET(dva) / var->vd_tile_size;
	anyraid_tile_t search;
	search.at_tile_id = start_tile_id;
	avl_index_t where;
	rw_enter(&var->vd_lock, RW_READER);
	anyraid_tile_t *tile = avl_find(&var->vd_tile_map, &search,
	    &where);
	rw_exit(&var->vd_lock);
	/*
	 * We should pretty much never hit this case, but it is possible if we
	 * are forced to import a tile map that doesn't have the latest
	 * allocations in it. In that case, safest just to assume we do need a
	 * resilver.
	 */
	if (!tile)
		return (B_TRUE);

	for (anyraid_tile_node_t *atn = list_head(&tile->at_list);
	    atn != NULL; atn = list_next(&tile->at_list, atn)) {
		vdev_t *cvd = vd->vdev_child[atn->atn_disk];

		if (phys_birth == TXG_UNKNOWN) {
			if (cvd->vdev_ops == &vdev_replacing_ops ||
			    cvd->vdev_ops == &vdev_spare_ops)
				return (B_TRUE);
		} else {
			if (!vdev_dtl_empty(cvd, DTL_PARTIAL))
				return (B_TRUE);
		}
	}

	return (B_FALSE);
}

/*
 * Right now, we don't translate anything beyond the end of the allocated
 * ranges for the target leaf vdev. This means that trim and initialize won't
 * affect those areas on anyraid devices. Given the target use case, this is
 * not a significant concern, but a rework of the xlate logic could enable this
 * in the future.
 */
static void
vdev_anyraid_xlate(vdev_t *cvd, const zfs_range_seg64_t *logical_rs,
    zfs_range_seg64_t *physical_rs, zfs_range_seg64_t *remain_rs)
{
	vdev_t *anyraidvd = cvd->vdev_parent;
	ASSERT3P(anyraidvd->vdev_ops, ==, &vdev_anyraid_ops);
	vdev_anyraid_t *var = anyraidvd->vdev_tsd;
	uint64_t rsize = var->vd_tile_size;

	uint64_t start_tile_id = logical_rs->rs_start / rsize;
	ASSERT3U(start_tile_id, ==, (logical_rs->rs_end - 1) / rsize);
	anyraid_tile_t search;
	search.at_tile_id = start_tile_id;
	avl_index_t where;
	rw_enter(&var->vd_lock, RW_READER);
	anyraid_tile_t *tile = avl_find(&var->vd_tile_map, &search,
	    &where);
	rw_exit(&var->vd_lock);
	// This tile doesn't exist yet
	if (tile == NULL) {
		physical_rs->rs_start = physical_rs->rs_end = 0;
		return;
	}
	anyraid_tile_node_t *atn = list_head(&tile->at_list);
	for (; atn != NULL; atn = list_next(&tile->at_list, atn))
		if (anyraidvd->vdev_child[atn->atn_disk] == cvd)
			break;
	// The tile exists, but isn't stored on this child
	if (atn == NULL) {
		physical_rs->rs_start = physical_rs->rs_end = 0;
		return;
	}

	uint64_t child_offset = atn->atn_offset * rsize +
	    logical_rs->rs_start % rsize;
	child_offset += VDEV_ANYRAID_START_OFFSET;
	uint64_t size = logical_rs->rs_end - logical_rs->rs_start;

	physical_rs->rs_start = child_offset;
	physical_rs->rs_end = child_offset + size;
	remain_rs->rs_start = 0;
	remain_rs->rs_end = 0;
}

static uint64_t
vdev_anyraid_nparity(vdev_t *vd)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	return (var->vd_nparity);
}

static uint64_t
vdev_anyraid_ndisks(vdev_t *vd)
{
	return (vd->vdev_children);
}

/*
 * Functions related to syncing out the tile map each TXG.
 */
static boolean_t
map_write_loc_entry(anyraid_tile_node_t *atn, uint16_t version, void *buf,
    uint32_t *offset)
{
	anyraid_map_loc_entry_t *entry = (void *)((char *)buf + *offset);
	amle_set_type(entry, version);
	amle_set_disk(entry, version, atn->atn_disk);
	amle_set_offset(entry, version, atn->atn_offset);
	*offset += sizeof (*entry);
	return (*offset == SPA_MAXBLOCKSIZE);
}

static boolean_t
map_write_skip_entry(uint32_t tile, uint16_t version, void *buf,
    uint32_t *offset, uint32_t prev_id)
{
	anyraid_map_skip_entry_t *entry = (void *)((char *)buf + *offset);
	amse_set_type(entry, version);
	amse_set_skip_count(entry, version, tile - prev_id - 1);
	*offset += sizeof (*entry);
	return (*offset == SPA_MAXBLOCKSIZE);
}

static void
anyraid_map_write_done(zio_t *zio)
{
	abd_free(zio->io_abd);
}

static void
map_write_issue(zio_t *zio, vdev_t *vd, uint64_t base_offset,
    uint8_t idx, uint32_t length, abd_t *abd, zio_eck_t *cksum_out,
    int flags)
{
#ifdef _ZFS_BIG_ENDIAN
	void *buf = abd_borrow_buf(abd, SPA_MAXBLOCKSIZE);
	byteswap_uint32_array(buf, length);
	abd_return_buf(abd, buf, SPA_MAXBLOCKSIZE);
#endif

	/* The read rounds to the same ashift; a leaf's can be smaller. */
	uint64_t ashift = vd->vdev_top->vdev_ashift;
	zio_nowait(zio_write_phys(zio, vd, base_offset +
	    idx * SPA_MAXBLOCKSIZE +
	    VDEV_ANYRAID_MAP_HEADER_SIZE(vd->vdev_top->vdev_ashift),
	    MAX(1 << ashift, P2ROUNDUP(length, 1 << ashift)), abd,
	    ZIO_CHECKSUM_SHA256, anyraid_map_write_done, cksum_out,
	    ZIO_PRIORITY_SYNC_WRITE, flags, B_FALSE));
}

static void
vdev_anyraid_write_map_done(zio_t *zio)
{
	uint64_t *good_writes = zio->io_private;

	if (zio->io_error == 0 && good_writes != NULL)
		atomic_inc_64(good_writes);
}

void
vdev_anyraid_write_map_sync(vdev_t *vd, zio_t *pio, uint64_t txg,
    uint64_t *good_writes, int flags, vdev_config_sync_status_t status)
{
	vdev_t *anyraidvd = vd->vdev_top;
	ASSERT3P(anyraidvd->vdev_ops, ==, &vdev_anyraid_ops);
	spa_t *spa = vd->vdev_spa;
	vdev_anyraid_t *var = anyraidvd->vdev_tsd;
	uint32_t header_size =
	    VDEV_ANYRAID_MAP_HEADER_SIZE(vd->vdev_top->vdev_ashift);
	uint32_t nvl_bytes = VDEV_ANYRAID_NVL_BYTES(vd->vdev_top->vdev_ashift);
	/* Every leaf of this vdev writes the same copy in a given txg. */
	if (var->vd_last_map_txg != txg) {
		var->vd_last_map = (var->vd_last_map + 1) %
		    VDEV_ANYRAID_MAP_COPIES;
		var->vd_last_map_txg = txg;
	}
	uint8_t update_target = var->vd_last_map;
	uint64_t base_offset = vdev_anyraid_header_offset(vd, update_target);

	abd_t *header_abd =
	    abd_alloc_linear(header_size, B_TRUE);
	abd_zero(header_abd, header_size);
	void *header_buf = abd_borrow_buf(header_abd, header_size);
	zio_eck_t *cksums = (zio_eck_t *)&((char *)header_buf)[nvl_bytes];

	abd_t *map_abd = abd_alloc_linear(SPA_MAXBLOCKSIZE, B_TRUE);
	abd_zero(map_abd, SPA_MAXBLOCKSIZE);
	uint8_t written = 0;
	void *buf = abd_borrow_buf(map_abd, SPA_MAXBLOCKSIZE);

	rw_enter(&var->vd_lock, RW_READER);
	anyraid_tile_t *cur = avl_first(&var->vd_tile_map);
	anyraid_tile_node_t *curn = cur != NULL ?
	    list_head(&cur->at_list) : NULL;
	uint32_t buf_offset = 0, prev_id = UINT32_MAX;
	zio_t *zio = zio_root(spa, NULL, NULL, flags);
	/* Write out each sub-tile in turn */
	while (cur) {
		if (status == VDEV_CONFIG_REWINDING_CHECKPOINT &&
		    cur->at_tile_id > var->vd_checkpoint_tile)
			break;

		anyraid_tile_t *next = AVL_NEXT(&var->vd_tile_map, cur);
		IMPLY(prev_id != UINT32_MAX, cur->at_tile_id >= prev_id);
		/*
		 * Determine if we need to write a skip entry before the
		 * current one.
		 */
		boolean_t skip =
		    (prev_id == UINT32_MAX && cur->at_tile_id != 0) ||
		    (prev_id != UINT32_MAX && cur->at_tile_id > prev_id + 1);
		if (cur->at_synced > txg)
			cur->at_synced = txg;
		if ((skip && map_write_skip_entry(cur->at_tile_id,
		    var->vd_version, buf, &buf_offset, prev_id)) ||
		    (!skip && map_write_loc_entry(curn, var->vd_version, buf,
		    &buf_offset))) {
			/*
			 * Leave a full last chunk to the final write, but only
			 * once its last entry is in it.
			 */
			if (next == NULL && !skip &&
			    list_next(&cur->at_list, curn) == NULL)
				break;
			abd_return_buf_copy(map_abd, buf, SPA_MAXBLOCKSIZE);
			map_write_issue(zio, vd, base_offset, written,
			    buf_offset, map_abd, &cksums[written], flags);

			map_abd = abd_alloc_linear(SPA_MAXBLOCKSIZE, B_TRUE);
			written++;
			ASSERT3U(written, <,
			    VDEV_ANYRAID_MAP_SIZE / SPA_MAXBLOCKSIZE);
			buf = abd_borrow_buf(map_abd, SPA_MAXBLOCKSIZE);
			buf_offset = 0;
		}
		prev_id = cur->at_tile_id;
		/*
		 * Advance the current sub-tile; if it moves us past the end
		 * of the current list of sub-tiles, start the next tile.
		 */
		if (!skip) {
			curn = list_next(&cur->at_list, curn);
			if (curn == NULL) {
				cur = next;
				curn = cur != NULL ?
				    list_head(&cur->at_list) : NULL;
			}
		}
	}

	if (status == VDEV_CONFIG_NO_CHECKPOINT) {
		var->vd_checkpoint_tile = INT64_MAX;
	} else if (status == VDEV_CONFIG_CREATING_CHECKPOINT) {
		anyraid_tile_t *at = avl_last(&var->vd_tile_map);
		if (at)
			var->vd_checkpoint_tile = at->at_tile_id;
		else
			var->vd_checkpoint_tile = -1;
	}
	rw_exit(&var->vd_lock);

	abd_return_buf_copy(map_abd, buf, SPA_MAXBLOCKSIZE);
	map_write_issue(zio, vd, base_offset, written, buf_offset, map_abd,
	    &cksums[written], flags);

	if (zio_wait(zio)) {
		abd_return_buf(header_abd, header_buf, header_size);
		abd_free(header_abd);
		return;
	}

	// Populate the header
	uint32_t *sizes = kmem_zalloc(sizeof (*sizes) *
	    anyraidvd->vdev_children, KM_SLEEP);
	uint64_t disk_id = 0;
	for (uint64_t i = 0; i < anyraidvd->vdev_children; i++) {
		if (anyraidvd->vdev_child[i] == vd ||
		    anyraidvd->vdev_child[i] == vd->vdev_parent)
			disk_id = i;
		/* Stored minus one, so that 2^16 tiles fit in version 0 */
		ASSERT(0 < var->vd_children[i]->van_capacity &&
		    var->vd_children[i]->van_capacity <=
		    VDEV_ANYRAID_MAX_TPD(var->vd_version));
		sizes[i] = var->vd_children[i]->van_capacity - 1;
	}
	ASSERT3U(disk_id, <, anyraidvd->vdev_children);
	nvlist_t *header = fnvlist_alloc();
	fnvlist_add_uint16(header, VDEV_ANYRAID_HEADER_VERSION,
	    var->vd_version);
	fnvlist_add_uint8(header, VDEV_ANYRAID_HEADER_DISK, disk_id);
	fnvlist_add_uint64(header, VDEV_ANYRAID_HEADER_TXG, txg);
	fnvlist_add_uint64(header, VDEV_ANYRAID_HEADER_GUID, spa_guid(spa));
	fnvlist_add_uint64(header, VDEV_ANYRAID_HEADER_TILE_SIZE,
	    var->vd_tile_size);
	fnvlist_add_uint32(header, VDEV_ANYRAID_HEADER_LENGTH,
	    written * SPA_MAXBLOCKSIZE + buf_offset);
	anyraid_header_add_sizes(header, var->vd_version, sizes,
	    anyraidvd->vdev_children);
	kmem_free(sizes, sizeof (*sizes) * anyraidvd->vdev_children);

	if (var->vd_checkpoint_tile != INT64_MAX) {
		fnvlist_add_int64(header, VDEV_ANYRAID_HEADER_CHECKPOINT,
		    var->vd_checkpoint_tile);
	}
	size_t packed_size;
	char *packed = NULL;
	VERIFY0(nvlist_pack(header, &packed, &packed_size, NV_ENCODE_XDR,
	    KM_SLEEP));
	fnvlist_free(header);
	ASSERT3U(packed_size, <, nvl_bytes);
	memcpy(header_buf, packed, packed_size);
	fnvlist_pack_free(packed, packed_size);
	abd_return_buf_copy(header_abd, header_buf, header_size);

	// Write out the header
	zio_t *header_zio = zio_write_phys(pio, vd, base_offset, header_size,
	    header_abd, ZIO_CHECKSUM_LABEL, vdev_anyraid_write_map_done,
	    good_writes, ZIO_PRIORITY_SYNC_WRITE, flags, B_FALSE);
	zio_nowait(header_zio);
	abd_free(header_abd);
}

static uint64_t
vdev_anyraid_min_attach_size(vdev_t *vd)
{
	ASSERT3P(vd->vdev_ops, ==, &vdev_anyraid_ops);
	ASSERT3U(spa_config_held(vd->vdev_spa, SCL_ALL, RW_READER), !=, 0);
	vdev_anyraid_t *var = vd->vdev_tsd;
	ASSERT(var->vd_tile_size);
	return (VDEV_ANYRAID_TOTAL_MAP_SIZE +
	    var->vd_tile_size);
}

static uint64_t
vdev_anyraid_min_asize(vdev_t *pvd, vdev_t *cvd)
{
	ASSERT3P(pvd->vdev_ops, ==, &vdev_anyraid_ops);
	ASSERT3U(spa_config_held(pvd->vdev_spa, SCL_ALL, RW_READER), !=, 0);
	vdev_anyraid_t *var = pvd->vdev_tsd;
	if (var->vd_tile_size == 0)
		return (VDEV_ANYRAID_TOTAL_MAP_SIZE);

	rw_enter(&var->vd_lock, RW_READER);
	uint64_t size = VDEV_ANYRAID_TOTAL_MAP_SIZE +
	    (var->vd_children[cvd->vdev_id]->van_capacity) *
	    var->vd_tile_size;
	rw_exit(&var->vd_lock);
	return (size);
}

void
vdev_anyraid_expand(vdev_t *tvd, vdev_t *newvd)
{
	vdev_anyraid_t *var = tvd->vdev_tsd;
	uint64_t old_children = tvd->vdev_children - 1;

	ASSERT3U(spa_config_held(tvd->vdev_spa, SCL_ALL, RW_WRITER), ==,
	    SCL_ALL);
	vdev_anyraid_node_t **nc = kmem_alloc(tvd->vdev_children * sizeof (*nc),
	    KM_SLEEP);
	vdev_anyraid_node_t *newchild = kmem_alloc(sizeof (*newchild),
	    KM_SLEEP);
	newchild->van_id = newvd->vdev_id;
	newchild->van_next_offset = 0;
	newchild->van_capacity = MIN(VDEV_ANYRAID_MAX_TPD(var->vd_version),
	    (newvd->vdev_asize - VDEV_ANYRAID_TOTAL_MAP_SIZE) /
	    var->vd_tile_size);
	rw_enter(&var->vd_lock, RW_WRITER);
	memcpy(nc, var->vd_children, old_children * sizeof (*nc));
	kmem_free(var->vd_children, old_children * sizeof (*nc));
	var->vd_children = nc;
	var->vd_children[old_children] = newchild;
	avl_add(&var->vd_children_tree, newchild);
	rw_exit(&var->vd_lock);
}

boolean_t
vdev_anyraid_mapped(vdev_t *vd, uint64_t offset, uint64_t txg)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	anyraid_tile_t search;
	search.at_tile_id = offset / var->vd_tile_size;

	rw_enter(&var->vd_lock, RW_READER);
	anyraid_tile_t *tile = avl_find(&var->vd_tile_map, &search, NULL);
	boolean_t result = tile != NULL && tile->at_synced +
	    VDEV_ANYRAID_MAP_COPIES <= txg;
	rw_exit(&var->vd_lock);

	return (result);
}

/*
 * Return the maximum asize for a rebuild zio in the provided range
 * given the following constraints.  An anyraid chunk may not:
 *
 * - Exceed the maximum allowed block size (SPA_MAXBLOCKSIZE), or
 * - Span anyraid tiles
 */
static uint64_t
vdev_anyraid_rebuild_asize(vdev_t *vd, uint64_t start, uint64_t asize,
    uint64_t max_segment)
{
	vdev_anyraid_t *var = vd->vdev_tsd;
	ASSERT3P(vd->vdev_ops, ==, &vdev_anyraid_ops);

	uint64_t psize = MIN(P2ROUNDUP(max_segment, 1 << vd->vdev_ashift),
	    SPA_MAXBLOCKSIZE);

	if (start / var->vd_tile_size !=
	    (start + psize - 1) / var->vd_tile_size) {
		psize = P2ROUNDUP(start, var->vd_tile_size) - start;
	}

	return (MIN(asize, vdev_psize_to_asize(vd, psize)));
}

uint64_t
vdev_anyraid_count(vdev_t *vd)
{
	uint64_t count = 0;
	for (uint64_t i = 0; i < vd->vdev_children; i++) {
		vdev_t *cvd = vd->vdev_child[i];
		if (cvd->vdev_ops == &vdev_anyraid_ops)
			count++;
	}
	return (count);
}

vdev_ops_t vdev_anyraid_ops = {
	.vdev_op_init = vdev_anyraid_init,
	.vdev_op_fini = vdev_anyraid_fini,
	.vdev_op_open = vdev_anyraid_open,
	.vdev_op_close = vdev_anyraid_close,
	.vdev_op_psize_to_asize = vdev_default_asize,
	.vdev_op_asize_to_psize = vdev_default_asize,
	.vdev_op_min_asize = vdev_anyraid_min_asize,
	.vdev_op_min_attach_size = vdev_anyraid_min_attach_size,
	.vdev_op_min_alloc = NULL,
	.vdev_op_io_start = vdev_anyraid_io_start,
	.vdev_op_io_done = vdev_anyraid_io_done,
	.vdev_op_state_change = vdev_anyraid_state_change,
	.vdev_op_need_resilver = vdev_anyraid_need_resilver,
	.vdev_op_hold = NULL,
	.vdev_op_rele = NULL,
	.vdev_op_remap = NULL,
	.vdev_op_xlate = vdev_anyraid_xlate,
	.vdev_op_rebuild_asize = vdev_anyraid_rebuild_asize,
	.vdev_op_metaslab_init = NULL,
	.vdev_op_config_generate = vdev_anyraid_config_generate,
	.vdev_op_nparity = vdev_anyraid_nparity,
	.vdev_op_ndisks = vdev_anyraid_ndisks,
	.vdev_op_metaslab_size = vdev_anyraid_metaslab_size,
	.vdev_op_type = VDEV_TYPE_ANYMIRROR,	/* name of this vdev type */
	.vdev_op_leaf = B_FALSE			/* not a leaf vdev */
};


ZFS_MODULE_PARAM(zfs_vdev, vdev_, anyraid_min_tile_size, U64,
	ZMOD_RW, "Minimum tile size for anyraid");
ZFS_MODULE_PARAM(zfs_vdev, vdev_, anyraid_disk_shift, INT,
	ZMOD_RW, "Default shift for tile size of anyraid vdevs");