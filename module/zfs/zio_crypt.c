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
 * Copyright (c) 2017, Datto, Inc. All rights reserved.
 * Copyright (c) 2026, TrueNAS.
 */

#include <sys/zio_crypt.h>
#include <sys/dmu.h>
#include <sys/dmu_objset.h>
#include <sys/dnode.h>
#include <sys/fs/zfs.h>
#include <sys/zio.h>
#include <sys/zil.h>
#include <sys/sha2.h>
#include <sys/hkdf.h>
#include <sys/qat.h>
#include <sys/kstat.h>
#include <sys/wmsum.h>

/*
 * This file is responsible for handling all of the details of generating
 * encryption parameters and performing encryption and authentication.
 *
 * BLOCK ENCRYPTION PARAMETERS:
 * Encryption /Authentication Algorithm Suite (crypt):
 * The encryption algorithm, mode, and key length we are going to use. We
 * currently support AES in either GCM or CCM modes with 128, 192, and 256 bit
 * keys. All authentication is currently done with SHA512-HMAC.
 *
 * Plaintext:
 * The unencrypted data that we want to encrypt.
 *
 * Initialization Vector (IV):
 * An initialization vector for the encryption algorithms. This is used to
 * "tweak" the encryption algorithms so that two blocks of the same data are
 * encrypted into different ciphertext outputs, thus obfuscating block patterns.
 * The supported encryption modes (AES-GCM and AES-CCM) require that an IV is
 * never reused with the same encryption key. This value is stored unencrypted
 * and must simply be provided to the decryption function. We use a 96 bit IV
 * (as recommended by NIST) for all block encryption. For non-dedup blocks we
 * derive the IV randomly. The first 64 bits of the IV are stored in the second
 * word of DVA[2] and the remaining 32 bits are stored in the upper 32 bits of
 * blk_fill. This is safe because encrypted blocks can't use the upper 32 bits
 * of blk_fill. We only encrypt level 0 blocks, which normally have a fill count
 * of 1. The only exception is for DMU_OT_DNODE objects, where the fill count of
 * level 0 blocks is the number of allocated dnodes in that block. The on-disk
 * format supports at most 2^15 slots per L0 dnode block, because the maximum
 * block size is 16MB (2^24). In either case, for level 0 blocks this number
 * will still be smaller than UINT32_MAX so it is safe to store the IV in the
 * top 32 bits of blk_fill, while leaving the bottom 32 bits of the fill count
 * for the dnode code.
 *
 * Master key:
 * This is the most important secret data of an encrypted dataset. It is used
 * along with the salt to generate that actual encryption keys via HKDF. We
 * do not use the master key to directly encrypt any data because there are
 * theoretical limits on how much data can actually be safely encrypted with
 * any encryption mode. The master key is stored encrypted on disk with the
 * user's wrapping key. Its length is determined by the encryption algorithm.
 * For details on how this is stored see the block comment in dsl_crypt.c
 *
 * Salt:
 * Used as an input to the HKDF function, along with the master key. We use a
 * 64 bit salt, stored unencrypted in the first word of DVA[2]. Any given salt
 * can be used for encrypting many blocks, so we cache the current salt and the
 * associated derived key in zio_crypt_t so we do not need to derive it again
 * needlessly.
 *
 * Encryption Key:
 * A secret binary key, generated from an HKDF function used to encrypt and
 * decrypt data.
 *
 * Message Authentication Code (MAC)
 * The MAC is an output of authenticated encryption modes such as AES-GCM and
 * AES-CCM. Its purpose is to ensure that an attacker cannot modify encrypted
 * data on disk and return garbage to the application. Effectively, it is a
 * checksum that can not be reproduced by an attacker. We store the MAC in the
 * second 128 bits of blk_cksum, leaving the first 128 bits for a truncated
 * regular checksum of the ciphertext which can be used for scrubbing.
 *
 * OBJECT AUTHENTICATION:
 * Some object types, such as DMU_OT_MASTER_NODE cannot be encrypted because
 * they contain some info that always needs to be readable. To prevent this
 * data from being altered, we authenticate this data using SHA512-HMAC. This
 * will produce a MAC (similar to the one produced via encryption) which can
 * be used to verify the object was not modified. HMACs do not require key
 * rotation or IVs, so we can keep up to the full 3 copies of authenticated
 * data.
 *
 * ZIL ENCRYPTION:
 * ZIL blocks have their bp written to disk ahead of the associated data, so we
 * cannot store the MAC there as we normally do. For these blocks the MAC is
 * stored in the embedded checksum within the zil_chain_t header. The salt and
 * IV are generated for the block on bp allocation instead of at encryption
 * time. In addition, ZIL blocks have some pieces that must be left in plaintext
 * for claiming even though all of the sensitive user data still needs to be
 * encrypted. The function zio_crypt_init_uios_zil() handles parsing which
 * pieces of the block need to be encrypted. All data that is not encrypted is
 * authenticated using the AAD mechanisms that the supported encryption modes
 * provide for. In order to preserve the semantics of the ZIL for encrypted
 * datasets, the ZIL is not protected at the objset level as described below.
 *
 * DNODE ENCRYPTION:
 * Similarly to ZIL blocks, the core part of each dnode_phys_t needs to be left
 * in plaintext for scrubbing and claiming, but the bonus buffers might contain
 * sensitive user data. The function zio_crypt_init_uios_dnode() handles parsing
 * which pieces of the block need to be encrypted. For more details about
 * dnode authentication and encryption, see zio_crypt_init_uios_dnode().
 *
 * OBJECT SET AUTHENTICATION:
 * Up to this point, everything we have encrypted and authenticated has been
 * at level 0 (or -2 for the ZIL). If we did not do any further work the
 * on-disk format would be susceptible to attacks that deleted or rearranged
 * the order of level 0 blocks. Ideally, the cleanest solution would be to
 * maintain a tree of authentication MACs going up the bp tree. However, this
 * presents a problem for raw sends. Send files do not send information about
 * indirect blocks so there would be no convenient way to transfer the MACs and
 * they cannot be recalculated on the receive side without the master key which
 * would defeat one of the purposes of raw sends in the first place. Instead,
 * for the indirect levels of the bp tree, we use a regular SHA512 of the MACs
 * from the level below. We also include some portable fields from blk_prop such
 * as the lsize and compression algorithm to prevent the data from being
 * misinterpreted.
 *
 * At the objset level, we maintain 2 separate 256 bit MACs in the
 * objset_phys_t. The first one is "portable" and is the logical root of the
 * MAC tree maintained in the metadnode's bps. The second, is "local" and is
 * used as the root MAC for the user accounting objects, which are also not
 * transferred via "zfs send". The portable MAC is sent in the DRR_BEGIN payload
 * of the send file. The useraccounting code ensures that the useraccounting
 * info is not present upon a receive, so the local MAC can simply be cleared
 * out at that time. For more info about objset_phys_t authentication, see
 * zio_crypt_do_objset_hmacs().
 *
 * CONSIDERATIONS FOR DEDUP:
 * In order for dedup to work, blocks that we want to dedup with one another
 * need to use the same IV and encryption key, so that they will have the same
 * ciphertext. Normally, one should never reuse an IV with the same encryption
 * key or else AES-GCM and AES-CCM can both actually leak the plaintext of both
 * blocks. In this case, however, since we are using the same plaintext as
 * well all that we end up with is a duplicate of the original ciphertext we
 * already had. As a result, an attacker with read access to the raw disk will
 * be able to tell which blocks are the same but this information is given away
 * by dedup anyway. In order to get the same IVs and encryption keys for
 * equivalent blocks of data we use an HMAC of the plaintext. We use an HMAC
 * here so that a reproducible checksum of the plaintext is never available to
 * the attacker. The HMAC key is kept alongside the master key, encrypted on
 * disk. The first 64 bits of the HMAC are used in place of the random salt, and
 * the next 96 bits are used as the IV. As a result of this mechanism, dedup
 * will only work within a clone family since encrypted dedup requires use of
 * the same master and HMAC keys.
 */

/*
 * After encrypting many blocks with the same key we may start to run up
 * against the theoretical limits of how much data can securely be encrypted
 * with a single key using the supported encryption modes. The most obvious
 * limitation is that our risk of generating 2 equivalent 96 bit IVs increases
 * the more IVs we generate (which both GCM and CCM modes strictly forbid).
 * This risk actually grows surprisingly quickly over time according to the
 * Birthday Problem. With a total IV space of 2^(96 bits), and assuming we have
 * generated n IVs with a cryptographically secure RNG, the approximate
 * probability p(n) of a collision is given as:
 *
 * p(n) ~= e^(-n*(n-1)/(2*(2^96)))
 *
 * [http://www.math.cornell.edu/~mec/2008-2009/TianyiZheng/Birthday.html]
 *
 * Assuming that we want to ensure that p(n) never goes over 1 / 1 trillion
 * we must not write more than 398,065,730 blocks with the same encryption key.
 * Therefore, we rotate our keys after 400,000,000 blocks have been written by
 * generating a new random 64 bit salt for our HKDF encryption key generation
 * function.
 */
#define	ZFS_KEY_MAX_SALT_USES_DEFAULT	400000000
#define	ZFS_CURRENT_MAX_SALT_USES	\
	(MIN(zfs_key_max_salt_uses, ZFS_KEY_MAX_SALT_USES_DEFAULT))
uint64_t zfs_key_max_salt_uses = ZFS_KEY_MAX_SALT_USES_DEFAULT;

/*
 * Every key load and every salt rotation starts a new salt, so most blocks
 * that are read were written under a salt other than zk_salt. To spare them
 * an HKDF and a new backend session per block, each key keeps the keys and
 * sessions of a few such salts, indexed by salt.
 *
 * Every dedup block has a salt of its own (see
 * zio_crypt_generate_iv_salt_dedup()), so a salt is only cached when a
 * decryption misses it a second time while it is still among the last
 * ZIO_CRYPT_SALT_GHOST_SIZE missed salts (the ghost list). Encryption only
 * looks up, since its non-current salts are mostly those of dedup writes.
 * Entries are replaced by CLOCK.
 *
 * zsc_lock protects the slots, and zsc_ghost_lock the ghost list, so that
 * hits do not wait behind the misses of dedup blocks. Neither is held with
 * the other or with zk_salt_lock, nor across key derivation, allocation,
 * backend calls or encryption. Entries are reference counted: the slot
 * holds one reference and each user holds one while it uses the key, so an
 * entry evicted while in use is freed by its last user.
 *
 * Hits, misses, admissions and evictions are counted in the zio_crypt_stats
 * kstat.
 */
#define	ZIO_CRYPT_SALT_CACHE_SIZE	16
#define	ZIO_CRYPT_SALT_GHOST_SIZE	(2 * ZIO_CRYPT_SALT_CACHE_SIZE)

typedef struct zio_crypt_salt_key {
	uint32_t		zsk_refcount;
	uint8_t			zsk_keydata[MASTER_KEY_MAX_LEN];
	crypto_key_t		zsk_key;
	zio_crypt_session_t	zsk_sess;
} zio_crypt_salt_key_t;

typedef struct zio_crypt_salt_cache {
	krwlock_t		zsc_lock;
	uint_t			zsc_hand;
	uint64_t		zsc_salt[ZIO_CRYPT_SALT_CACHE_SIZE];
	zio_crypt_salt_key_t	*zsc_key[ZIO_CRYPT_SALT_CACHE_SIZE];
	/* set by readers with atomic_store_32(), cleared by the writer */
	uint32_t		zsc_used[ZIO_CRYPT_SALT_CACHE_SIZE];

	kmutex_t		zsc_ghost_lock;
	uint_t			zsc_ghost_next;
	uint32_t		zsc_ghost_valid;
	uint64_t		zsc_ghost[ZIO_CRYPT_SALT_GHOST_SIZE];
} zio_crypt_salt_cache_t;

_Static_assert(ZIO_DATA_SALT_LEN == sizeof (uint64_t),
	"zio_crypt_salt_cache_t stores salts as uint64_t");
_Static_assert(ZIO_CRYPT_SALT_GHOST_SIZE <= 32,
	"zsc_ghost_valid is a uint32_t");

typedef struct zio_crypt_stats {
	kstat_named_t	zcs_salt_cache_hits;
	kstat_named_t	zcs_salt_cache_misses;
	kstat_named_t	zcs_salt_cache_admissions;
	kstat_named_t	zcs_salt_cache_evictions;
} zio_crypt_stats_t;

static zio_crypt_stats_t zio_crypt_stats = {
	{ "salt_cache_hits",		KSTAT_DATA_UINT64 },
	{ "salt_cache_misses",		KSTAT_DATA_UINT64 },
	{ "salt_cache_admissions",	KSTAT_DATA_UINT64 },
	{ "salt_cache_evictions",	KSTAT_DATA_UINT64 },
};

static struct {
	wmsum_t	zcs_salt_cache_hits;
	wmsum_t	zcs_salt_cache_misses;
	wmsum_t	zcs_salt_cache_admissions;
	wmsum_t	zcs_salt_cache_evictions;
} zio_crypt_sums;

#define	ZIO_CRYPT_STAT_BUMP(stat)	wmsum_add(&zio_crypt_sums.stat, 1)

static kstat_t *zio_crypt_ksp;

static int
zio_crypt_kstats_update(kstat_t *ksp, int rw)
{
	zio_crypt_stats_t *zcs = ksp->ks_data;

	if (rw == KSTAT_WRITE)
		return (EACCES);

	zcs->zcs_salt_cache_hits.value.ui64 =
	    wmsum_value(&zio_crypt_sums.zcs_salt_cache_hits);
	zcs->zcs_salt_cache_misses.value.ui64 =
	    wmsum_value(&zio_crypt_sums.zcs_salt_cache_misses);
	zcs->zcs_salt_cache_admissions.value.ui64 =
	    wmsum_value(&zio_crypt_sums.zcs_salt_cache_admissions);
	zcs->zcs_salt_cache_evictions.value.ui64 =
	    wmsum_value(&zio_crypt_sums.zcs_salt_cache_evictions);

	return (0);
}

void
zio_crypt_init(void)
{
	wmsum_init(&zio_crypt_sums.zcs_salt_cache_hits, 0);
	wmsum_init(&zio_crypt_sums.zcs_salt_cache_misses, 0);
	wmsum_init(&zio_crypt_sums.zcs_salt_cache_admissions, 0);
	wmsum_init(&zio_crypt_sums.zcs_salt_cache_evictions, 0);

	zio_crypt_ksp = kstat_create("zfs", 0, "zio_crypt_stats", "misc",
	    KSTAT_TYPE_NAMED, sizeof (zio_crypt_stats) / sizeof (kstat_named_t),
	    KSTAT_FLAG_VIRTUAL);
	if (zio_crypt_ksp != NULL) {
		zio_crypt_ksp->ks_data = &zio_crypt_stats;
		zio_crypt_ksp->ks_update = zio_crypt_kstats_update;
		kstat_install(zio_crypt_ksp);
	}
}

void
zio_crypt_fini(void)
{
	if (zio_crypt_ksp != NULL) {
		kstat_delete(zio_crypt_ksp);
		zio_crypt_ksp = NULL;
	}

	wmsum_fini(&zio_crypt_sums.zcs_salt_cache_hits);
	wmsum_fini(&zio_crypt_sums.zcs_salt_cache_misses);
	wmsum_fini(&zio_crypt_sums.zcs_salt_cache_admissions);
	wmsum_fini(&zio_crypt_sums.zcs_salt_cache_evictions);
}

static zio_crypt_salt_cache_t *
zio_crypt_salt_cache_create(void)
{
	zio_crypt_salt_cache_t *zsc = kmem_zalloc(sizeof (*zsc), KM_SLEEP);

	rw_init(&zsc->zsc_lock, NULL, RW_DEFAULT, NULL);
	mutex_init(&zsc->zsc_ghost_lock, NULL, MUTEX_DEFAULT, NULL);

	return (zsc);
}

static void
zio_crypt_salt_key_rele(zio_crypt_salt_key_t *zsk)
{
	/*
	 * atomic_dec_32_nv() is not ordered on every platform (FreeBSD), so
	 * fence as FreeBSD's refcount_release() does: this user's accesses to
	 * the entry come before the decrement, and the free after it.
	 */
	membar_sync();
	if (atomic_dec_32_nv(&zsk->zsk_refcount) != 0)
		return;
	membar_consumer();

	zio_crypt_session_fini_os(&zsk->zsk_sess);
	memset(zsk, 0, sizeof (zio_crypt_salt_key_t));
	kmem_free(zsk, sizeof (zio_crypt_salt_key_t));
}

static void
zio_crypt_salt_cache_destroy(zio_crypt_salt_cache_t *zsc)
{
	for (int i = 0; i < ZIO_CRYPT_SALT_CACHE_SIZE; i++) {
		zio_crypt_salt_key_t *zsk = zsc->zsc_key[i];

		if (zsk == NULL)
			continue;

		/* the key is being destroyed, so it has no other user */
		ASSERT3U(zsk->zsk_refcount, ==, 1);
		zio_crypt_salt_key_rele(zsk);
	}

	mutex_destroy(&zsc->zsc_ghost_lock);
	rw_destroy(&zsc->zsc_lock);
	memset(zsc, 0, sizeof (zio_crypt_salt_cache_t));
	kmem_free(zsc, sizeof (zio_crypt_salt_cache_t));
}

static zio_crypt_salt_key_t *
zio_crypt_salt_key_lookup(zio_crypt_salt_cache_t *zsc, uint64_t salt)
{
	zio_crypt_salt_key_t *zsk = NULL;

	rw_enter(&zsc->zsc_lock, RW_READER);
	for (int i = 0; i < ZIO_CRYPT_SALT_CACHE_SIZE; i++) {
		if (zsc->zsc_salt[i] != salt || zsc->zsc_key[i] == NULL)
			continue;

		zsk = zsc->zsc_key[i];
		atomic_inc_32(&zsk->zsk_refcount);
		/* written only when clear, so hits rarely dirty the line */
		if (atomic_load_32(&zsc->zsc_used[i]) == 0)
			atomic_store_32(&zsc->zsc_used[i], 1);
		break;
	}
	rw_exit(&zsc->zsc_lock);

	return (zsk);
}

/*
 * Note a decryption that missed the cache. Returns B_TRUE if the salt
 * already missed recently and should be cached.
 */
static boolean_t
zio_crypt_salt_cache_admit(zio_crypt_salt_cache_t *zsc, uint64_t salt)
{
	boolean_t admit = B_FALSE;

	mutex_enter(&zsc->zsc_ghost_lock);
	for (int i = 0; i < ZIO_CRYPT_SALT_GHOST_SIZE; i++) {
		if ((zsc->zsc_ghost_valid & (1U << i)) != 0 &&
		    zsc->zsc_ghost[i] == salt) {
			/* if it is evicted later, it must miss twice again */
			zsc->zsc_ghost_valid &= ~(1U << i);
			admit = B_TRUE;
			break;
		}
	}
	if (!admit) {
		zsc->zsc_ghost[zsc->zsc_ghost_next] = salt;
		zsc->zsc_ghost_valid |= 1U << zsc->zsc_ghost_next;
		zsc->zsc_ghost_next =
		    (zsc->zsc_ghost_next + 1) % ZIO_CRYPT_SALT_GHOST_SIZE;
	}
	mutex_exit(&zsc->zsc_ghost_lock);

	return (admit);
}

/*
 * Insert a new entry, which holds one reference for the caller. Returns the
 * entry the caller should use: the new one, or the one another thread
 * inserted for the same salt in the meantime, in which case the new one is
 * freed.
 */
static zio_crypt_salt_key_t *
zio_crypt_salt_key_insert(zio_crypt_salt_cache_t *zsc, uint64_t salt,
    zio_crypt_salt_key_t *zsk)
{
	zio_crypt_salt_key_t *old = NULL;
	boolean_t inserted = B_FALSE;
	int slot = -1;

	rw_enter(&zsc->zsc_lock, RW_WRITER);
	for (int i = 0; i < ZIO_CRYPT_SALT_CACHE_SIZE; i++) {
		if (zsc->zsc_key[i] == NULL) {
			if (slot == -1)
				slot = i;
		} else if (zsc->zsc_salt[i] == salt) {
			old = zsk;
			zsk = zsc->zsc_key[i];
			atomic_inc_32(&zsk->zsk_refcount);
			zsc->zsc_used[i] = 1;
			goto out;
		}
	}

	if (slot == -1) {
		while (zsc->zsc_used[zsc->zsc_hand] != 0) {
			zsc->zsc_used[zsc->zsc_hand] = 0;
			zsc->zsc_hand =
			    (zsc->zsc_hand + 1) % ZIO_CRYPT_SALT_CACHE_SIZE;
		}
		slot = zsc->zsc_hand;
		zsc->zsc_hand = (zsc->zsc_hand + 1) % ZIO_CRYPT_SALT_CACHE_SIZE;
		old = zsc->zsc_key[slot];
	}

	/* the slot's reference */
	atomic_inc_32(&zsk->zsk_refcount);
	zsc->zsc_salt[slot] = salt;
	zsc->zsc_key[slot] = zsk;
	zsc->zsc_used[slot] = 1;
	inserted = B_TRUE;
out:
	rw_exit(&zsc->zsc_lock);

	if (inserted) {
		ZIO_CRYPT_STAT_BUMP(zcs_salt_cache_admissions);
		if (old != NULL)
			ZIO_CRYPT_STAT_BUMP(zcs_salt_cache_evictions);
	}
	if (old != NULL)
		zio_crypt_salt_key_rele(old);

	return (zsk);
}

/*
 * Returns a held entry with the key and session for the given salt, which
 * is not the current one, or NULL if the caller should derive a temporary
 * key instead.
 */
static zio_crypt_salt_key_t *
zio_crypt_salt_key_hold(zio_crypt_key_t *key, boolean_t encrypt,
    uint8_t *salt)
{
	zio_crypt_salt_cache_t *zsc = key->zk_salt_cache;
	const zio_crypt_info_t *ci = &zio_crypt_table[key->zk_crypt];
	zio_crypt_salt_key_t *zsk;
	uint64_t salt64;

	memcpy(&salt64, salt, sizeof (salt64));

	zsk = zio_crypt_salt_key_lookup(zsc, salt64);
	if (zsk != NULL) {
		ZIO_CRYPT_STAT_BUMP(zcs_salt_cache_hits);
		return (zsk);
	}
	ZIO_CRYPT_STAT_BUMP(zcs_salt_cache_misses);
	if (encrypt || !zio_crypt_salt_cache_admit(zsc, salt64))
		return (NULL);

	zsk = kmem_zalloc(sizeof (zio_crypt_salt_key_t), KM_SLEEP);
	zsk->zsk_refcount = 1;

	if (hkdf_sha512(key->zk_master_keydata, ci->ci_keylen, NULL, 0,
	    salt, ZIO_DATA_SALT_LEN, zsk->zsk_keydata, ci->ci_keylen) != 0)
		goto error;

	zsk->zsk_key.ck_data = zsk->zsk_keydata;
	zsk->zsk_key.ck_length = CRYPTO_BYTES2BITS(ci->ci_keylen);

	/* a failed session holds nothing, so it needs no fini */
	if (zio_crypt_session_init_os(&zsk->zsk_sess, ci, &zsk->zsk_key) != 0)
		goto error;

	return (zio_crypt_salt_key_insert(zsc, salt64, zsk));

error:
	memset(zsk, 0, sizeof (zio_crypt_salt_key_t));
	kmem_free(zsk, sizeof (zio_crypt_salt_key_t));
	return (NULL);
}

typedef struct blkptr_auth_buf {
	uint64_t bab_prop;			/* blk_prop - portable mask */
	uint8_t bab_mac[ZIO_DATA_MAC_LEN];	/* MAC from blk_cksum */
	uint64_t bab_pad;			/* reserved for future use */
} blkptr_auth_buf_t;

const zio_crypt_info_t zio_crypt_table[ZIO_CRYPT_FUNCTIONS] = {
	{"",			ZC_TYPE_NONE,	0,	"inherit"},
	{"",			ZC_TYPE_NONE,	0,	"on"},
	{"",			ZC_TYPE_NONE,	0,	"off"},
	{SUN_CKM_AES_CCM,	ZC_TYPE_CCM,	16,	"aes-128-ccm"},
	{SUN_CKM_AES_CCM,	ZC_TYPE_CCM,	24,	"aes-192-ccm"},
	{SUN_CKM_AES_CCM,	ZC_TYPE_CCM,	32,	"aes-256-ccm"},
	{SUN_CKM_AES_GCM,	ZC_TYPE_GCM,	16,	"aes-128-gcm"},
	{SUN_CKM_AES_GCM,	ZC_TYPE_GCM,	24,	"aes-192-gcm"},
	{SUN_CKM_AES_GCM,	ZC_TYPE_GCM,	32,	"aes-256-gcm"}
};

/*
 * Return the largest power-of-two block size that suite crypt can encrypt
 * in one operation.  CCM encodes the payload length in the
 * 15 - ZIO_DATA_IV_LEN bytes that the nonce leaves free, so it cannot
 * take a block of 2^24 bytes.
 */
uint64_t
zio_crypt_max_blksz(uint64_t crypt)
{
	if (crypt < ZIO_CRYPT_FUNCTIONS &&
	    zio_crypt_table[crypt].ci_crypt_type == ZC_TYPE_CCM) {
		return (MIN(SPA_MAXBLOCKSIZE,
		    1ULL << (NBBY * (15 - ZIO_DATA_IV_LEN) - 1)));
	}
	return (SPA_MAXBLOCKSIZE);
}

void
zio_crypt_key_destroy(zio_crypt_key_t *key)
{
	if (key->zk_salt_cache != NULL)
		zio_crypt_salt_cache_destroy(key->zk_salt_cache);

	zio_crypt_key_close_os(key);

	rw_destroy(&key->zk_salt_lock);

	/* zero out sensitive data */
	memset(key, 0, sizeof (zio_crypt_key_t));
}

int
zio_crypt_key_init(uint64_t crypt, zio_crypt_key_t *key)
{
	int ret;

	ASSERT3P(key, !=, NULL);
	ASSERT3U(crypt, <, ZIO_CRYPT_FUNCTIONS);

	const zio_crypt_info_t *ci = &zio_crypt_table[crypt];
	if (ci->ci_crypt_type != ZC_TYPE_GCM &&
	    ci->ci_crypt_type != ZC_TYPE_CCM)
		return (ENOTSUP);

	memset(key, 0, sizeof (zio_crypt_key_t));

	/* fill keydata buffers and salt with random data */
	ret = random_get_bytes((uint8_t *)&key->zk_guid, sizeof (uint64_t));
	if (ret != 0)
		return (ret);

	ret = random_get_bytes(key->zk_master_keydata, ci->ci_keylen);
	if (ret != 0)
		return (ret);

	ret = random_get_bytes(key->zk_hmac_keydata, SHA512_HMAC_KEYLEN);
	if (ret != 0)
		return (ret);

	ret = random_get_bytes(key->zk_salt, ZIO_DATA_SALT_LEN);
	if (ret != 0)
		return (ret);

	/* derive the current key from the master key */
	ret = hkdf_sha512(key->zk_master_keydata, ci->ci_keylen, NULL, 0,
	    key->zk_salt, ZIO_DATA_SALT_LEN, key->zk_current_keydata,
	    ci->ci_keylen);
	if (ret != 0)
		return (ret);

	/* initialize keys for the ICP */
	key->zk_current_key.ck_data = key->zk_current_keydata;
	key->zk_current_key.ck_length = CRYPTO_BYTES2BITS(ci->ci_keylen);

	key->zk_hmac_key.ck_data = &key->zk_hmac_key;
	key->zk_hmac_key.ck_length = CRYPTO_BYTES2BITS(SHA512_HMAC_KEYLEN);

	ret = zio_crypt_key_open_os(key, ci);
	if (ret != 0)
		return (ret);

	rw_init(&key->zk_salt_lock, NULL, RW_DEFAULT, NULL);
	key->zk_crypt = crypt;
	key->zk_version = ZIO_CRYPT_KEY_CURRENT_VERSION;
	key->zk_salt_count = 0;
	key->zk_salt_cache = zio_crypt_salt_cache_create();

	return (0);
}

static int
zio_crypt_key_change_salt(zio_crypt_key_t *key)
{
	int ret = 0;
	uint8_t salt[ZIO_DATA_SALT_LEN];
	const zio_crypt_info_t *ci = &zio_crypt_table[key->zk_crypt];

	/* generate a new salt */
	ret = random_get_bytes(salt, ZIO_DATA_SALT_LEN);
	if (ret != 0)
		goto error;

	rw_enter(&key->zk_salt_lock, RW_WRITER);

	/* someone beat us to the salt rotation, just unlock and return */
	if (key->zk_salt_count < ZFS_CURRENT_MAX_SALT_USES)
		goto out_unlock;

	/* derive the current key from the master key and the new salt */
	ret = hkdf_sha512(key->zk_master_keydata, ci->ci_keylen, NULL, 0,
	    salt, ZIO_DATA_SALT_LEN, key->zk_current_keydata, ci->ci_keylen);
	if (ret != 0)
		goto out_unlock;

	/* assign the salt and reset the usage count */
	memcpy(key->zk_salt, salt, ZIO_DATA_SALT_LEN);
	key->zk_salt_count = 0;

	ret = zio_crypt_key_reopen_os(key, ci);
	if (ret != 0)
		goto out_unlock;

	rw_exit(&key->zk_salt_lock);

	return (0);

out_unlock:
	rw_exit(&key->zk_salt_lock);
error:
	return (ret);
}

/* See comment above zfs_key_max_salt_uses definition for details */
int
zio_crypt_key_get_salt(zio_crypt_key_t *key, uint8_t *salt)
{
	int ret;
	boolean_t salt_change;

	rw_enter(&key->zk_salt_lock, RW_READER);

	memcpy(salt, key->zk_salt, ZIO_DATA_SALT_LEN);
	salt_change = (atomic_inc_64_nv(&key->zk_salt_count) >=
	    ZFS_CURRENT_MAX_SALT_USES);

	rw_exit(&key->zk_salt_lock);

	if (salt_change) {
		ret = zio_crypt_key_change_salt(key);
		if (ret != 0)
			goto error;
	}

	return (0);

error:
	return (ret);
}

int
zio_crypt_key_wrap(crypto_key_t *cwkey, zio_crypt_key_t *key, uint8_t *iv,
    uint8_t *mac, uint8_t *keydata_out, uint8_t *hmac_keydata_out)
{
	int ret;
	uint64_t aad[3];
	uint_t aad_len;
	const zio_crypt_info_t *ci = &zio_crypt_table[key->zk_crypt];

	/* generate iv for wrapping the master and hmac key */
	ret = random_get_pseudo_bytes(iv, WRAPPING_IV_LEN);
	if (ret != 0)
		return (ret);

	/*
	 * Although we don't support writing to the old format, we do
	 * support rewrapping the key so that the user can move and
	 * quarantine datasets on the old format.
	 */
	if (key->zk_version == 0) {
		aad_len = sizeof (uint64_t);
		aad[0] = LE_64(key->zk_guid);
	} else {
		ASSERT3U(key->zk_version, ==, ZIO_CRYPT_KEY_CURRENT_VERSION);
		aad_len = sizeof (uint64_t) * 3;
		aad[0] = LE_64(key->zk_guid);
		aad[1] = LE_64(key->zk_crypt);
		aad[2] = LE_64(key->zk_version);
	}

	zfs_uio_t puio, cuio;
	int idx;
	ret = zio_crypt_uios_init_os(&puio, &cuio, 2, &idx);
	if (ret != 0)
		return (ret);

	zfs_uio_iovbase(&puio, idx) = key->zk_master_keydata;
	zfs_uio_iovlen(&puio, idx) = ci->ci_keylen;
	zfs_uio_iovbase(&puio, idx+1) = key->zk_hmac_keydata;
	zfs_uio_iovlen(&puio, idx+1) = SHA512_HMAC_KEYLEN;

	zfs_uio_iovbase(&cuio, idx) = keydata_out;
	zfs_uio_iovlen(&cuio, idx) = ci->ci_keylen;
	zfs_uio_iovbase(&cuio, idx+1) = hmac_keydata_out;
	zfs_uio_iovlen(&cuio, idx+1) = SHA512_HMAC_KEYLEN;

	/* encrypt the keys and store the resulting ciphertext and mac */
	ret = zio_encrypt_os(ci, cwkey, NULL,
	    &puio, &cuio, ci->ci_keylen + SHA512_HMAC_KEYLEN,
	    iv, (uint8_t *)aad, aad_len, mac);

	zio_crypt_uios_fini_os(&puio, &cuio);

	return (ret);
}

int
zio_crypt_key_unwrap(crypto_key_t *cwkey, uint64_t crypt, uint64_t version,
    uint64_t guid, uint8_t *keydata, uint8_t *hmac_keydata, uint8_t *iv,
    uint8_t *mac, zio_crypt_key_t *key)
{
	int ret;
	uint64_t aad[3];
	uint_t aad_len;
	const zio_crypt_info_t *ci = &zio_crypt_table[crypt];

	ASSERT3U(crypt, <, ZIO_CRYPT_FUNCTIONS);

	if (version == 0) {
		aad_len = sizeof (uint64_t);
		aad[0] = LE_64(guid);
	} else {
		ASSERT3U(version, ==, ZIO_CRYPT_KEY_CURRENT_VERSION);
		aad_len = sizeof (uint64_t) * 3;
		aad[0] = LE_64(guid);
		aad[1] = LE_64(crypt);
		aad[2] = LE_64(version);
	}

	zfs_uio_t cuio, puio;
	int idx;
	ret = zio_crypt_uios_init_os(&cuio, &puio, 2, &idx);
	if (ret != 0)
		goto error;

	zfs_uio_iovbase(&cuio, idx) = keydata;
	zfs_uio_iovlen(&cuio, idx) = ci->ci_keylen;
	zfs_uio_iovbase(&cuio, idx+1) = hmac_keydata;
	zfs_uio_iovlen(&cuio, idx+1) = SHA512_HMAC_KEYLEN;

	zfs_uio_iovbase(&puio, idx) = key->zk_master_keydata;
	zfs_uio_iovlen(&puio, idx) = ci->ci_keylen;
	zfs_uio_iovbase(&puio, idx+1) = key->zk_hmac_keydata;
	zfs_uio_iovlen(&puio, idx+1) = SHA512_HMAC_KEYLEN;

	ret = zio_decrypt_os(ci, cwkey, NULL,
	    &cuio, &puio, ci->ci_keylen + SHA512_HMAC_KEYLEN,
	    iv, (uint8_t *)aad, aad_len, mac);

	zio_crypt_uios_fini_os(&cuio, &puio);

	if (ret != 0)
		goto error;

	/* generate a fresh salt */
	ret = random_get_bytes(key->zk_salt, ZIO_DATA_SALT_LEN);
	if (ret != 0)
		goto error;

	/* derive the current key from the master key */
	ret = hkdf_sha512(key->zk_master_keydata, ci->ci_keylen, NULL, 0,
	    key->zk_salt, ZIO_DATA_SALT_LEN, key->zk_current_keydata,
	    ci->ci_keylen);
	if (ret != 0)
		goto error;

	/* initialize keys for ICP */
	key->zk_current_key.ck_data = key->zk_current_keydata;
	key->zk_current_key.ck_length = CRYPTO_BYTES2BITS(ci->ci_keylen);

	key->zk_hmac_key.ck_data = key->zk_hmac_keydata;
	key->zk_hmac_key.ck_length = CRYPTO_BYTES2BITS(SHA512_HMAC_KEYLEN);

	ret = zio_crypt_key_open_os(key, ci);
	if (ret != 0)
		goto error;

	rw_init(&key->zk_salt_lock, NULL, RW_DEFAULT, NULL);
	key->zk_crypt = crypt;
	key->zk_version = version;
	key->zk_guid = guid;
	key->zk_salt_count = 0;
	key->zk_salt_cache = zio_crypt_salt_cache_create();

	return (0);

error:
	memset(key, 0, sizeof (zio_crypt_key_t));
	return (ret);
}

int
zio_crypt_generate_iv(uint8_t *ivbuf)
{
	int ret;

	/* randomly generate the IV */
	ret = random_get_pseudo_bytes(ivbuf, ZIO_DATA_IV_LEN);
	if (ret != 0)
		goto error;

	return (0);

error:
	memset(ivbuf, 0, ZIO_DATA_IV_LEN);
	return (ret);
}

int
zio_crypt_do_hmac(zio_crypt_key_t *key, uint8_t *data, uint_t datalen,
    uint8_t *digestbuf, uint_t digestlen)
{
	uint8_t raw_digestbuf[SHA512_HMAC_LEN];

	ASSERT3U(digestlen, <=, SHA512_HMAC_LEN);

	int err = zio_crypt_hmac_os(key, data, datalen, raw_digestbuf);
	if (err == 0)
		memcpy(digestbuf, raw_digestbuf, digestlen);
	else
		memset(digestbuf, 0, digestlen);

	return (err);
}

int
zio_crypt_generate_iv_salt_dedup(zio_crypt_key_t *key, uint8_t *data,
    uint_t datalen, uint8_t *ivbuf, uint8_t *salt)
{
	int ret;
	uint8_t digestbuf[SHA512_HMAC_LEN];

	ret = zio_crypt_hmac_os(key, data, datalen, digestbuf);
	if (ret != 0)
		return (ret);

	memcpy(salt, digestbuf, ZIO_DATA_SALT_LEN);
	memcpy(ivbuf, digestbuf + ZIO_DATA_SALT_LEN, ZIO_DATA_IV_LEN);

	return (0);
}

/*
 * The following functions are used to encode and decode encryption parameters
 * into blkptr_t and zil_header_t. The ICP wants to use these parameters as
 * byte strings, which normally means that these strings would not need to deal
 * with byteswapping at all. However, both blkptr_t and zil_header_t may be
 * byteswapped by lower layers and so we must "undo" that byteswap here upon
 * decoding and encoding in a non-native byteorder. These functions require
 * that the byteorder bit is correct before being called.
 */
void
zio_crypt_encode_params_bp(blkptr_t *bp, uint8_t *salt, uint8_t *iv)
{
	uint64_t val64;
	uint32_t val32;

	ASSERT(BP_IS_ENCRYPTED(bp));

	if (!BP_SHOULD_BYTESWAP(bp)) {
		memcpy(&bp->blk_dva[2].dva_word[0], salt, sizeof (uint64_t));
		memcpy(&bp->blk_dva[2].dva_word[1], iv, sizeof (uint64_t));
		memcpy(&val32, iv + sizeof (uint64_t), sizeof (uint32_t));
		BP_SET_IV2(bp, val32);
	} else {
		memcpy(&val64, salt, sizeof (uint64_t));
		bp->blk_dva[2].dva_word[0] = BSWAP_64(val64);

		memcpy(&val64, iv, sizeof (uint64_t));
		bp->blk_dva[2].dva_word[1] = BSWAP_64(val64);

		memcpy(&val32, iv + sizeof (uint64_t), sizeof (uint32_t));
		BP_SET_IV2(bp, BSWAP_32(val32));
	}
}

void
zio_crypt_decode_params_bp(const blkptr_t *bp, uint8_t *salt, uint8_t *iv)
{
	uint64_t val64;
	uint32_t val32;

	ASSERT(BP_IS_PROTECTED(bp));

	/* for convenience, so callers don't need to check */
	if (BP_IS_AUTHENTICATED(bp)) {
		memset(salt, 0, ZIO_DATA_SALT_LEN);
		memset(iv, 0, ZIO_DATA_IV_LEN);
		return;
	}

	if (!BP_SHOULD_BYTESWAP(bp)) {
		memcpy(salt, &bp->blk_dva[2].dva_word[0], sizeof (uint64_t));
		memcpy(iv, &bp->blk_dva[2].dva_word[1], sizeof (uint64_t));

		val32 = (uint32_t)BP_GET_IV2(bp);
		memcpy(iv + sizeof (uint64_t), &val32, sizeof (uint32_t));
	} else {
		val64 = BSWAP_64(bp->blk_dva[2].dva_word[0]);
		memcpy(salt, &val64, sizeof (uint64_t));

		val64 = BSWAP_64(bp->blk_dva[2].dva_word[1]);
		memcpy(iv, &val64, sizeof (uint64_t));

		val32 = BSWAP_32((uint32_t)BP_GET_IV2(bp));
		memcpy(iv + sizeof (uint64_t), &val32, sizeof (uint32_t));
	}
}

void
zio_crypt_encode_mac_bp(blkptr_t *bp, uint8_t *mac)
{
	uint64_t val64;

	ASSERT(BP_USES_CRYPT(bp));
	ASSERT3U(BP_GET_TYPE(bp), !=, DMU_OT_OBJSET);

	if (!BP_SHOULD_BYTESWAP(bp)) {
		memcpy(&bp->blk_cksum.zc_word[2], mac, sizeof (uint64_t));
		memcpy(&bp->blk_cksum.zc_word[3], mac + sizeof (uint64_t),
		    sizeof (uint64_t));
	} else {
		memcpy(&val64, mac, sizeof (uint64_t));
		bp->blk_cksum.zc_word[2] = BSWAP_64(val64);

		memcpy(&val64, mac + sizeof (uint64_t), sizeof (uint64_t));
		bp->blk_cksum.zc_word[3] = BSWAP_64(val64);
	}
}

void
zio_crypt_decode_mac_bp(const blkptr_t *bp, uint8_t *mac)
{
	uint64_t val64;

	ASSERT(BP_USES_CRYPT(bp) || BP_IS_HOLE(bp));

	/* for convenience, so callers don't need to check */
	if (BP_GET_TYPE(bp) == DMU_OT_OBJSET) {
		memset(mac, 0, ZIO_DATA_MAC_LEN);
		return;
	}

	if (!BP_SHOULD_BYTESWAP(bp)) {
		memcpy(mac, &bp->blk_cksum.zc_word[2], sizeof (uint64_t));
		memcpy(mac + sizeof (uint64_t), &bp->blk_cksum.zc_word[3],
		    sizeof (uint64_t));
	} else {
		val64 = BSWAP_64(bp->blk_cksum.zc_word[2]);
		memcpy(mac, &val64, sizeof (uint64_t));

		val64 = BSWAP_64(bp->blk_cksum.zc_word[3]);
		memcpy(mac + sizeof (uint64_t), &val64, sizeof (uint64_t));
	}
}

void
zio_crypt_encode_mac_zil(void *data, uint8_t *mac)
{
	zil_chain_t *zilc = data;

	memcpy(&zilc->zc_eck.zec_cksum.zc_word[2], mac, sizeof (uint64_t));
	memcpy(&zilc->zc_eck.zec_cksum.zc_word[3], mac + sizeof (uint64_t),
	    sizeof (uint64_t));
}

void
zio_crypt_decode_mac_zil(const void *data, uint8_t *mac)
{
	/*
	 * The ZIL MAC is embedded in the block it protects, which will
	 * not have been byteswapped by the time this function has been called.
	 * As a result, we don't need to worry about byteswapping the MAC.
	 */
	const zil_chain_t *zilc = data;

	memcpy(mac, &zilc->zc_eck.zec_cksum.zc_word[2], sizeof (uint64_t));
	memcpy(mac + sizeof (uint64_t), &zilc->zc_eck.zec_cksum.zc_word[3],
	    sizeof (uint64_t));
}

/*
 * This routine takes a block of dnodes (src_abd) and copies only the bonus
 * buffers to the same offsets in the dst buffer. datalen should be the size
 * of both the src_abd and the dst buffer (not just the length of the bonus
 * buffers).
 */
void
zio_crypt_copy_dnode_bonus(abd_t *src_abd, uint8_t *dst, uint_t datalen)
{
	uint_t i, max_dnp = datalen >> DNODE_SHIFT;
	uint8_t *src;
	dnode_phys_t *dnp, *sdnp, *ddnp;

	src = abd_borrow_buf_copy(src_abd, datalen);

	sdnp = (dnode_phys_t *)src;
	ddnp = (dnode_phys_t *)dst;

	for (i = 0; i < max_dnp; i += sdnp[i].dn_extra_slots + 1) {
		dnp = &sdnp[i];
		if (dnp->dn_type != DMU_OT_NONE &&
		    DMU_OT_IS_ENCRYPTED(dnp->dn_bonustype) &&
		    dnp->dn_bonuslen != 0) {
			memcpy(DN_BONUS(&ddnp[i]), DN_BONUS(dnp),
			    DN_MAX_BONUS_LEN(dnp));
		}
	}

	abd_return_buf(src_abd, src, datalen);
}

/*
 * This function decides what fields from blk_prop are included in
 * the on-disk various MAC algorithms.
 */
static void
zio_crypt_bp_zero_nonportable_blkprop(blkptr_t *bp, uint64_t version)
{
	/*
	 * Version 0 did not properly zero out all non-portable fields
	 * as it should have done. We maintain this code so that we can
	 * do read-only imports of pools on this version.
	 */
	if (version == 0) {
		BP_SET_DEDUP(bp, 0);
		BP_SET_CHECKSUM(bp, 0);
		BP_SET_PSIZE(bp, SPA_MINBLOCKSIZE);
		return;
	}

	ASSERT3U(version, ==, ZIO_CRYPT_KEY_CURRENT_VERSION);

	/*
	 * The hole_birth feature might set these fields even if this bp
	 * is a hole. We zero them out here to guarantee that raw sends
	 * will function with or without the feature.
	 */
	if (BP_IS_HOLE(bp)) {
		bp->blk_prop = 0ULL;
		return;
	}

	/*
	 * At L0 we want to verify these fields to ensure that data blocks
	 * can not be reinterpreted. For instance, we do not want an attacker
	 * to trick us into returning raw lz4 compressed data to the user
	 * by modifying the compression bits. At higher levels, we cannot
	 * enforce this policy since raw sends do not convey any information
	 * about indirect blocks, so these values might be different on the
	 * receive side. Fortunately, this does not open any new attack
	 * vectors, since any alterations that can be made to a higher level
	 * bp must still verify the correct order of the layer below it.
	 */
	if (BP_GET_LEVEL(bp) != 0) {
		BP_SET_BYTEORDER(bp, 0);
		BP_SET_COMPRESS(bp, 0);

		/*
		 * psize cannot be set to zero or it will trigger
		 * asserts, but the value doesn't really matter as
		 * long as it is constant.
		 */
		BP_SET_PSIZE(bp, SPA_MINBLOCKSIZE);
	}

	BP_SET_DEDUP(bp, 0);
	BP_SET_CHECKSUM(bp, 0);
}

static void
zio_crypt_bp_auth_init(uint64_t version, boolean_t should_bswap, blkptr_t *bp,
    blkptr_auth_buf_t *bab, uint_t *bab_len)
{
	blkptr_t tmpbp = *bp;

	if (should_bswap)
		byteswap_uint64_array(&tmpbp, sizeof (blkptr_t));

	ASSERT(BP_USES_CRYPT(&tmpbp) || BP_IS_HOLE(&tmpbp));
	ASSERT0(BP_IS_EMBEDDED(&tmpbp));

	zio_crypt_decode_mac_bp(&tmpbp, bab->bab_mac);

	/*
	 * We always MAC blk_prop in LE to ensure portability. This
	 * must be done after decoding the mac, since the endianness
	 * will get zero'd out here.
	 */
	zio_crypt_bp_zero_nonportable_blkprop(&tmpbp, version);
	bab->bab_prop = LE_64(tmpbp.blk_prop);
	bab->bab_pad = 0ULL;

	/* version 0 did not include the padding */
	*bab_len = sizeof (blkptr_auth_buf_t);
	if (version == 0)
		*bab_len -= sizeof (uint64_t);
}

static int
zio_crypt_bp_do_hmac_updates(zio_crypt_hmac_t *hmac, uint64_t version,
    boolean_t should_bswap, blkptr_t *bp)
{
	uint_t bab_len;
	blkptr_auth_buf_t bab;

	zio_crypt_bp_auth_init(version, should_bswap, bp, &bab, &bab_len);
	return (zio_crypt_hmac_update_os(hmac, (uint8_t *)&bab, bab_len));
}

static void
zio_crypt_bp_do_indrect_checksum_updates(SHA2_CTX *ctx, uint64_t version,
    boolean_t should_bswap, blkptr_t *bp)
{
	uint_t bab_len;
	blkptr_auth_buf_t bab;

	zio_crypt_bp_auth_init(version, should_bswap, bp, &bab, &bab_len);
	SHA2Update(ctx, &bab, bab_len);
}

static void
zio_crypt_bp_do_aad_updates(uint8_t **aadp, uint_t *aad_len, uint64_t version,
    boolean_t should_bswap, blkptr_t *bp)
{
	uint_t bab_len;
	blkptr_auth_buf_t bab;

	zio_crypt_bp_auth_init(version, should_bswap, bp, &bab, &bab_len);
	memcpy(*aadp, &bab, bab_len);
	*aadp += bab_len;
	*aad_len += bab_len;
}

static int
zio_crypt_do_dnode_hmac_updates(zio_crypt_hmac_t *hmac, uint64_t version,
    boolean_t should_bswap, dnode_phys_t *dnp)
{
	int ret, i;
	dnode_phys_t *adnp, tmp_dncore;
	size_t dn_core_size = offsetof(dnode_phys_t, dn_blkptr);
	boolean_t le_bswap = (should_bswap == ZFS_HOST_BYTEORDER);

	/*
	 * Authenticate the core dnode (masking out non-portable bits).
	 * We only copy the first 64 bytes we operate on to avoid the overhead
	 * of copying 512-64 unneeded bytes. The compiler seems to be fine
	 * with that.
	 */
	memcpy(&tmp_dncore, dnp, dn_core_size);
	adnp = &tmp_dncore;

	if (le_bswap) {
		adnp->dn_datablkszsec = BSWAP_16(adnp->dn_datablkszsec);
		adnp->dn_bonuslen = BSWAP_16(adnp->dn_bonuslen);
		adnp->dn_maxblkid = BSWAP_64(adnp->dn_maxblkid);
		adnp->dn_used = BSWAP_64(adnp->dn_used);
	}
	adnp->dn_flags &= DNODE_CRYPT_PORTABLE_FLAGS_MASK;
	adnp->dn_used = 0;

	ret = zio_crypt_hmac_update_os(hmac, (uint8_t *)adnp, dn_core_size);
	if (ret != 0)
		goto error;

	for (i = 0; i < dnp->dn_nblkptr; i++) {
		ret = zio_crypt_bp_do_hmac_updates(hmac, version,
		    should_bswap, &dnp->dn_blkptr[i]);
		if (ret != 0)
			goto error;
	}

	if (dnp->dn_flags & DNODE_FLAG_SPILL_BLKPTR) {
		ret = zio_crypt_bp_do_hmac_updates(hmac, version,
		    should_bswap, DN_SPILL_BLKPTR(dnp));
		if (ret != 0)
			goto error;
	}

	return (0);

error:
	return (ret);
}

/*
 * objset_phys_t blocks introduce a number of exceptions to the normal
 * authentication process. objset_phys_t's contain 2 separate HMACS for
 * protecting the integrity of their data. The portable_mac protects the
 * metadnode. This MAC can be sent with a raw send and protects against
 * reordering of data within the metadnode. The local_mac protects the user
 * accounting objects which are not sent from one system to another.
 *
 * In addition, objset blocks are the only blocks that can be modified and
 * written to disk without the key loaded under certain circumstances. During
 * zil_claim() we need to be able to update the zil_header_t to complete
 * claiming log blocks and during raw receives we need to write out the
 * portable_mac from the send file. Both of these actions are possible
 * because these fields are not protected by either MAC so neither one will
 * need to modify the MACs without the key. However, when the modified blocks
 * are written out they will be byteswapped into the host machine's native
 * endianness which will modify fields protected by the MAC. As a result, MAC
 * calculation for objset blocks works slightly differently from other block
 * types. Where other block types MAC the data in whatever endianness is
 * written to disk, objset blocks always MAC little endian version of their
 * values. In the code, should_bswap is the value from BP_SHOULD_BYTESWAP()
 * and le_bswap indicates whether a byteswap is needed to get this block
 * into little endian format.
 */
int
zio_crypt_do_objset_hmacs(zio_crypt_key_t *key, void *data, uint_t datalen,
    boolean_t should_bswap, uint8_t *portable_mac, uint8_t *local_mac)
{
	int err;
	zio_crypt_hmac_t hmac;
	objset_phys_t *osp = data;
	uint64_t intval;
	boolean_t le_bswap = (should_bswap == ZFS_HOST_BYTEORDER);
	uint8_t raw_portable_mac[SHA512_HMAC_LEN];
	uint8_t raw_local_mac[SHA512_HMAC_LEN];

	/* calculate the portable MAC from the portable fields and metadnode */
	err = zio_crypt_hmac_init_os(&hmac, key);
	if (err)
		goto error;

	/* add in the os_type */
	intval = (le_bswap) ? osp->os_type : BSWAP_64(osp->os_type);
	err = zio_crypt_hmac_update_os(&hmac, (const uint8_t *)&intval,
	    sizeof (intval));
	if (err)
		goto error;

	/* add in the portable os_flags */
	intval = osp->os_flags;
	if (should_bswap)
		intval = BSWAP_64(intval);
	intval &= OBJSET_CRYPT_PORTABLE_FLAGS_MASK;
	if (!ZFS_HOST_BYTEORDER)
		intval = BSWAP_64(intval);

	err = zio_crypt_hmac_update_os(&hmac, (const uint8_t *)&intval,
	    sizeof (intval));
	if (err)
		goto error;

	/* add in fields from the metadnode */
	err = zio_crypt_do_dnode_hmac_updates(&hmac, key->zk_version,
	    should_bswap, &osp->os_meta_dnode);
	if (err)
		goto error;

	/* store the final digest in a temporary buffer and copy what we need */
	err = zio_crypt_hmac_final_os(&hmac, raw_portable_mac);
	if (err)
		goto error;

	memcpy(portable_mac, raw_portable_mac, ZIO_OBJSET_MAC_LEN);

	/*
	 * This is necessary here as we check next whether
	 * OBJSET_FLAG_USERACCOUNTING_COMPLETE is set in order to
	 * decide if the local_mac should be zeroed out. That flag will always
	 * be set by dmu_objset_id_quota_upgrade_cb() and
	 * dmu_objset_userspace_upgrade_cb() if useraccounting has been
	 * completed.
	 */
	intval = osp->os_flags;
	if (should_bswap)
		intval = BSWAP_64(intval);
	boolean_t uacct_incomplete =
	    !(intval & OBJSET_FLAG_USERACCOUNTING_COMPLETE);

	/*
	 * The local MAC protects the user, group and project accounting.
	 * If these objects are not present, the local MAC is zeroed out.
	 */
	if (uacct_incomplete ||
	    (datalen >= OBJSET_PHYS_SIZE_V3 &&
	    osp->os_userused_dnode.dn_type == DMU_OT_NONE &&
	    osp->os_groupused_dnode.dn_type == DMU_OT_NONE &&
	    osp->os_projectused_dnode.dn_type == DMU_OT_NONE) ||
	    (datalen >= OBJSET_PHYS_SIZE_V2 &&
	    osp->os_userused_dnode.dn_type == DMU_OT_NONE &&
	    osp->os_groupused_dnode.dn_type == DMU_OT_NONE) ||
	    (datalen <= OBJSET_PHYS_SIZE_V1)) {
		memset(local_mac, 0, ZIO_OBJSET_MAC_LEN);
		return (0);
	}

	/* calculate the local MAC from the userused and groupused dnodes */
	err = zio_crypt_hmac_init_os(&hmac, key);
	if (err)
		goto error;

	/* add in the non-portable os_flags */
	intval = osp->os_flags;
	if (should_bswap)
		intval = BSWAP_64(intval);
	intval &= ~OBJSET_CRYPT_PORTABLE_FLAGS_MASK;
	if (!ZFS_HOST_BYTEORDER)
		intval = BSWAP_64(intval);

	err = zio_crypt_hmac_update_os(&hmac, (const uint8_t *)&intval,
	    sizeof (intval));
	if (err)
		goto error;

	/* add in fields from the user accounting dnodes */
	if (osp->os_userused_dnode.dn_type != DMU_OT_NONE) {
		err = zio_crypt_do_dnode_hmac_updates(&hmac, key->zk_version,
		    should_bswap, &osp->os_userused_dnode);
		if (err)
			goto error;
	}

	if (osp->os_groupused_dnode.dn_type != DMU_OT_NONE) {
		err = zio_crypt_do_dnode_hmac_updates(&hmac, key->zk_version,
		    should_bswap, &osp->os_groupused_dnode);
		if (err)
			goto error;
	}

	if (osp->os_projectused_dnode.dn_type != DMU_OT_NONE &&
	    datalen >= OBJSET_PHYS_SIZE_V3) {
		err = zio_crypt_do_dnode_hmac_updates(&hmac, key->zk_version,
		    should_bswap, &osp->os_projectused_dnode);
		if (err)
			goto error;
	}

	/* store the final digest in a temporary buffer and copy what we need */
	err = zio_crypt_hmac_final_os(&hmac, raw_local_mac);
	if (err)
		goto error;

	memcpy(local_mac, raw_local_mac, ZIO_OBJSET_MAC_LEN);

	return (0);

error:
	memset(portable_mac, 0, ZIO_OBJSET_MAC_LEN);
	memset(local_mac, 0, ZIO_OBJSET_MAC_LEN);
	return (err);
}

/*
 * This function parses an uncompressed indirect block and returns a checksum
 * of all the portable fields from all of the contained bps. The portable
 * fields are the MAC and all of the fields from blk_prop except for the dedup,
 * checksum, and psize bits. For an explanation of the purpose of this, see
 * the comment block on object set authentication.
 */
static int
zio_crypt_do_indirect_mac_checksum_impl(boolean_t generate, void *buf,
    uint_t datalen, uint64_t version, boolean_t byteswap, uint8_t *cksum)
{
	blkptr_t *bp;
	int i, epb = datalen >> SPA_BLKPTRSHIFT;
	SHA2_CTX ctx;
	uint8_t digestbuf[SHA512_HMAC_LEN];

	/* checksum all of the MACs from the layer below */
	SHA2Init(SHA512, &ctx);
	for (i = 0, bp = buf; i < epb; i++, bp++) {
		zio_crypt_bp_do_indrect_checksum_updates(&ctx, version,
		    byteswap, bp);
	}
	SHA2Final(digestbuf, &ctx);

	if (generate) {
		memcpy(cksum, digestbuf, ZIO_DATA_MAC_LEN);
		return (0);
	}

	if (memcmp(digestbuf, cksum, ZIO_DATA_MAC_LEN) != 0)
		return (SET_ERROR(ECKSUM));

	return (0);
}

int
zio_crypt_do_indirect_mac_checksum(boolean_t generate, void *buf,
    uint_t datalen, boolean_t byteswap, uint8_t *cksum)
{
	int ret;

	/*
	 * Unfortunately, callers of this function will not always have
	 * easy access to the on-disk format version. This info is
	 * normally found in the DSL Crypto Key, but the checksum-of-MACs
	 * is expected to be verifiable even when the key isn't loaded.
	 * Here, instead of doing a ZAP lookup for the version for each
	 * zio, we simply try both existing formats.
	 */
	ret = zio_crypt_do_indirect_mac_checksum_impl(generate, buf,
	    datalen, ZIO_CRYPT_KEY_CURRENT_VERSION, byteswap, cksum);
	if (ret == ECKSUM) {
		ASSERT(!generate);
		ret = zio_crypt_do_indirect_mac_checksum_impl(generate,
		    buf, datalen, 0, byteswap, cksum);
	}

	return (ret);
}

int
zio_crypt_do_indirect_mac_checksum_abd(boolean_t generate, abd_t *abd,
    uint_t datalen, boolean_t byteswap, uint8_t *cksum)
{
	int ret;
	void *buf;

	buf = abd_borrow_buf_copy(abd, datalen);
	ret = zio_crypt_do_indirect_mac_checksum(generate, buf, datalen,
	    byteswap, cksum);
	abd_return_buf(abd, buf, datalen);

	return (ret);
}

/*
 * Special case handling routine for encrypting / decrypting ZIL blocks.
 * We do not check for the older ZIL chain because the encryption feature
 * was not available before the newer ZIL chain was introduced. The goal
 * here is to encrypt everything except the blkptr_t of a lr_write_t and
 * the zil_chain_t header. Everything that is not encrypted is authenticated.
 */
static int
zio_crypt_init_uios_zil(boolean_t encrypt, uint8_t *plainbuf,
    uint8_t *cipherbuf, uint_t datalen, boolean_t byteswap, zfs_uio_t *puio,
    zfs_uio_t *cuio, uint_t *enc_len, uint8_t **authbuf, uint_t *auth_len,
    boolean_t *no_crypt)
{
	uint64_t txtype, lr_len, nused;
	uint_t crypt_len;
	uint_t aad_len = 0, nr_iovecs = 0, total_len = 0;
	uint8_t *src, *dst, *slrp, *dlrp, *blkend, *aadp;
	int idx;
	iovec_t *src_iovecs, *dst_iovecs;
	zil_chain_t *zilc;
	lr_t *lr;

	if (encrypt) {
		src = plainbuf;
		dst = cipherbuf;
	} else {
		src = cipherbuf;
		dst = plainbuf;
	}
	memset(dst, 0, datalen);

	/* find the start and end record of the log block */
	zilc = (zil_chain_t *)src;
	slrp = src + sizeof (zil_chain_t);
	nused = ((byteswap) ? BSWAP_64(zilc->zc_nused) : zilc->zc_nused);
	ASSERT3U(nused, >=, sizeof (zil_chain_t));
	ASSERT3U(nused, <=, datalen);
	blkend = src + nused;

	/* calculate the number of encrypted iovecs we will need */
	for (; slrp < blkend; slrp += lr_len) {
		lr = (lr_t *)slrp;

		if (!byteswap) {
			txtype = lr->lrc_txtype;
			lr_len = lr->lrc_reclen;
		} else {
			txtype = BSWAP_64(lr->lrc_txtype);
			lr_len = BSWAP_64(lr->lrc_reclen);
		}
		ASSERT3U(lr_len, >=, sizeof (lr_t));
		ASSERT3U(lr_len, <=, blkend - slrp);

		nr_iovecs++;
		if (txtype == TX_WRITE && lr_len != sizeof (lr_write_t))
			nr_iovecs++;
	}

	int err = zio_crypt_uios_init_os(puio, cuio, nr_iovecs, &idx);
	if (err != 0)
		return (err);

	if (encrypt) {
		src_iovecs = zfs_uio_iov(puio);
		dst_iovecs = zfs_uio_iov(cuio);
	} else {
		src_iovecs = zfs_uio_iov(cuio);
		dst_iovecs = zfs_uio_iov(puio);
	}

	/*
	 * Copy the plain zil header over and authenticate everything except
	 * the checksum that will store our MAC. If we are writing the data
	 * the embedded checksum will not have been calculated yet, so we don't
	 * authenticate that.
	 */
	uint8_t *aadbuf = zio_buf_alloc(datalen);
	aadp = aadbuf;
	memcpy(dst, src, sizeof (zil_chain_t));
	memcpy(aadp, src, sizeof (zil_chain_t) - sizeof (zio_eck_t));
	aadp += sizeof (zil_chain_t) - sizeof (zio_eck_t);
	aad_len += sizeof (zil_chain_t) - sizeof (zio_eck_t);

	/* loop over records again, filling in iovecs */
	nr_iovecs = 0;
	slrp = src + sizeof (zil_chain_t);
	dlrp = dst + sizeof (zil_chain_t);

	for (; slrp < blkend; slrp += lr_len, dlrp += lr_len) {
		lr = (lr_t *)slrp;

		if (!byteswap) {
			txtype = lr->lrc_txtype;
			lr_len = lr->lrc_reclen;
		} else {
			txtype = BSWAP_64(lr->lrc_txtype);
			lr_len = BSWAP_64(lr->lrc_reclen);
		}

		/* copy the common lr_t */
		memcpy(dlrp, slrp, sizeof (lr_t));
		memcpy(aadp, slrp, sizeof (lr_t));
		aadp += sizeof (lr_t);
		aad_len += sizeof (lr_t);

		ASSERT3P(src_iovecs, !=, NULL);
		ASSERT3P(dst_iovecs, !=, NULL);

		/*
		 * If this is a TX_WRITE record we want to encrypt everything
		 * except the bp if exists. If the bp does exist we want to
		 * authenticate it.
		 */
		if (txtype == TX_WRITE) {
			const size_t o = offsetof(lr_write_t, lr_blkptr);
			crypt_len = o - sizeof (lr_t);
			src_iovecs[idx].iov_base = slrp + sizeof (lr_t);
			src_iovecs[idx].iov_len = crypt_len;
			dst_iovecs[idx].iov_base = dlrp + sizeof (lr_t);
			dst_iovecs[idx].iov_len = crypt_len;
			idx++;

			/* copy the bp now since it will not be encrypted */
			memcpy(dlrp + o, slrp + o, sizeof (blkptr_t));
			memcpy(aadp, slrp + o, sizeof (blkptr_t));
			aadp += sizeof (blkptr_t);
			aad_len += sizeof (blkptr_t);
			nr_iovecs++;
			total_len += crypt_len;

			if (lr_len != sizeof (lr_write_t)) {
				crypt_len = lr_len - sizeof (lr_write_t);
				src_iovecs[idx].iov_base =
				    slrp + sizeof (lr_write_t);
				src_iovecs[idx].iov_len = crypt_len;
				dst_iovecs[idx].iov_base =
				    dlrp + sizeof (lr_write_t);
				dst_iovecs[idx].iov_len = crypt_len;
				idx++;
				nr_iovecs++;
				total_len += crypt_len;
			}
		} else if (txtype == TX_CLONE_RANGE) {
			const size_t o = offsetof(lr_clone_range_t, lr_nbps);
			crypt_len = o - sizeof (lr_t);
			src_iovecs[idx].iov_base = slrp + sizeof (lr_t);
			src_iovecs[idx].iov_len = crypt_len;
			dst_iovecs[idx].iov_base = dlrp + sizeof (lr_t);
			dst_iovecs[idx].iov_len = crypt_len;
			idx++;

			/* copy the bps now since they will not be encrypted */
			memcpy(dlrp + o, slrp + o, lr_len - o);
			memcpy(aadp, slrp + o, lr_len - o);
			aadp += lr_len - o;
			aad_len += lr_len - o;
			nr_iovecs++;
			total_len += crypt_len;
		} else {
			crypt_len = lr_len - sizeof (lr_t);
			src_iovecs[idx].iov_base = slrp + sizeof (lr_t);
			src_iovecs[idx].iov_len = crypt_len;
			dst_iovecs[idx].iov_base = dlrp + sizeof (lr_t);
			dst_iovecs[idx].iov_len = crypt_len;
			idx++;
			nr_iovecs++;
			total_len += crypt_len;
		}
	}

	*no_crypt = (nr_iovecs == 0);
	*enc_len = total_len;
	*authbuf = aadbuf;
	*auth_len = aad_len;

	return (0);
}

/*
 * Special case handling routine for encrypting / decrypting dnode blocks.
 */
static int
zio_crypt_init_uios_dnode(boolean_t encrypt, uint64_t version,
    uint8_t *plainbuf, uint8_t *cipherbuf, uint_t datalen, boolean_t byteswap,
    zfs_uio_t *puio, zfs_uio_t *cuio, uint_t *enc_len, uint8_t **authbuf,
    uint_t *auth_len, boolean_t *no_crypt)
{
	uint_t crypt_len;
	uint_t aad_len = 0, nr_iovecs = 0, total_len = 0;
	uint_t i, j, max_dnp = datalen >> DNODE_SHIFT;
	uint8_t *src, *dst, *aadp;
	int idx;
	iovec_t *src_iovecs, *dst_iovecs;
	dnode_phys_t *dnp, *adnp, *sdnp, *ddnp;

	if (encrypt) {
		src = plainbuf;
		dst = cipherbuf;
	} else {
		src = cipherbuf;
		dst = plainbuf;
	}

	sdnp = (dnode_phys_t *)src;
	ddnp = (dnode_phys_t *)dst;

	/*
	 * Count the number of iovecs we will need to do the encryption by
	 * counting the number of bonus buffers that need to be encrypted.
	 */
	for (i = 0; i < max_dnp; i += sdnp[i].dn_extra_slots + 1) {
		/*
		 * This block may still be byteswapped. However, all of the
		 * values we use are either uint8_t's (for which byteswapping
		 * is a noop) or a * != 0 check, which will work regardless
		 * of whether or not we byteswap.
		 */
		if (sdnp[i].dn_type != DMU_OT_NONE &&
		    DMU_OT_IS_ENCRYPTED(sdnp[i].dn_bonustype) &&
		    sdnp[i].dn_bonuslen != 0) {
			nr_iovecs++;
		}
	}

	int err = zio_crypt_uios_init_os(puio, cuio, nr_iovecs, &idx);
	if (err != 0)
		return (err);

	if (encrypt) {
		src_iovecs = zfs_uio_iov(puio);
		dst_iovecs = zfs_uio_iov(cuio);
	} else {
		src_iovecs = zfs_uio_iov(cuio);
		dst_iovecs = zfs_uio_iov(puio);
	}

	nr_iovecs = 0;

	uint8_t *aadbuf = zio_buf_alloc(datalen);
	aadp = aadbuf;

	/*
	 * Iterate through the dnodes again, this time filling in the uios
	 * we allocated earlier. We also concatenate any data we want to
	 * authenticate onto aadbuf.
	 */
	for (i = 0; i < max_dnp; i += sdnp[i].dn_extra_slots + 1) {
		dnp = &sdnp[i];

		/* copy over the core fields and blkptrs (kept as plaintext) */
		memcpy(&ddnp[i], dnp,
		    (uint8_t *)DN_BONUS(dnp) - (uint8_t *)dnp);

		if (dnp->dn_flags & DNODE_FLAG_SPILL_BLKPTR) {
			memcpy(DN_SPILL_BLKPTR(&ddnp[i]), DN_SPILL_BLKPTR(dnp),
			    sizeof (blkptr_t));
		}

		/*
		 * Handle authenticated data. We authenticate everything in
		 * the dnode that can be brought over when we do a raw send.
		 * This includes all of the core fields as well as the MACs
		 * stored in the bp checksums and all of the portable bits
		 * from blk_prop. We include the dnode padding here in case it
		 * ever gets used in the future. Some dn_flags and dn_used are
		 * not portable so we mask those out values out of the
		 * authenticated data.
		 */
		crypt_len = offsetof(dnode_phys_t, dn_blkptr);
		memcpy(aadp, dnp, crypt_len);
		adnp = (dnode_phys_t *)aadp;
		adnp->dn_flags &= DNODE_CRYPT_PORTABLE_FLAGS_MASK;
		adnp->dn_used = 0;
		aadp += crypt_len;
		aad_len += crypt_len;

		for (j = 0; j < dnp->dn_nblkptr; j++) {
			zio_crypt_bp_do_aad_updates(&aadp, &aad_len,
			    version, byteswap, &dnp->dn_blkptr[j]);
		}

		if (dnp->dn_flags & DNODE_FLAG_SPILL_BLKPTR) {
			zio_crypt_bp_do_aad_updates(&aadp, &aad_len,
			    version, byteswap, DN_SPILL_BLKPTR(dnp));
		}

		/*
		 * If this bonus buffer needs to be encrypted, we prepare an
		 * iovec_t. The encryption / decryption functions will fill
		 * this in for us with the encrypted or decrypted data.
		 * Otherwise we add the bonus buffer to the authenticated
		 * data buffer and copy it over to the destination. The
		 * encrypted iovec extends to DN_MAX_BONUS_LEN(dnp) so that
		 * we can guarantee alignment with the AES block size
		 * (128 bits).
		 */
		crypt_len = DN_MAX_BONUS_LEN(dnp);
		if (dnp->dn_type != DMU_OT_NONE &&
		    DMU_OT_IS_ENCRYPTED(dnp->dn_bonustype) &&
		    dnp->dn_bonuslen != 0) {
			ASSERT3P(src_iovecs, !=, NULL);
			ASSERT3P(dst_iovecs, !=, NULL);
			src_iovecs[idx].iov_base = DN_BONUS(dnp);
			src_iovecs[idx].iov_len = crypt_len;
			dst_iovecs[idx].iov_base = DN_BONUS(&ddnp[i]);
			dst_iovecs[idx].iov_len = crypt_len;
			idx++;

			nr_iovecs++;
			total_len += crypt_len;
		} else {
			memcpy(DN_BONUS(&ddnp[i]), DN_BONUS(dnp), crypt_len);
			memcpy(aadp, DN_BONUS(dnp), crypt_len);
			aadp += crypt_len;
			aad_len += crypt_len;
		}
	}

	*no_crypt = (nr_iovecs == 0);
	*enc_len = total_len;
	*authbuf = aadbuf;
	*auth_len = aad_len;

	return (0);
}

static int
zio_crypt_init_uios_normal(boolean_t encrypt, uint8_t *plainbuf,
    uint8_t *cipherbuf, uint_t datalen, zfs_uio_t *puio, zfs_uio_t *cuio,
    uint_t *enc_len)
{
	(void) encrypt;

	int idx;
	int err = zio_crypt_uios_init_os(puio, cuio, 1, &idx);
	if (err != 0)
		return (err);

	zfs_uio_iovbase(puio, idx) = plainbuf;
	zfs_uio_iovlen(puio, idx) = datalen;
	zfs_uio_iovbase(cuio, idx) = cipherbuf;
	zfs_uio_iovlen(cuio, idx) = datalen;

	*enc_len = datalen;

	return (0);
}

/*
 * This function builds up the plaintext (puio) and ciphertext (cuio) uios so
 * that they can be used for encryption and decryption by zio_do_crypt_uio().
 * Most blocks will use zio_crypt_init_uios_normal(), with ZIL and dnode blocks
 * requiring special handling to parse out pieces that are to be encrypted. The
 * authbuf is used by these special cases to store additional authenticated
 * data (AAD) for the encryption modes.
 */
static int
zio_crypt_init_uios(boolean_t encrypt, uint64_t version, dmu_object_type_t ot,
    uint8_t *plainbuf, uint8_t *cipherbuf, uint_t datalen, boolean_t byteswap,
    zfs_uio_t *puio, zfs_uio_t *cuio, uint_t *enc_len,
    uint8_t **authbuf, uint_t *auth_len, boolean_t *no_crypt)
{
	int err;

	ASSERT(DMU_OT_IS_ENCRYPTED(ot) || ot == DMU_OT_NONE);

	/* route to handler */
	switch (ot) {
	case DMU_OT_INTENT_LOG:
		err = zio_crypt_init_uios_zil(encrypt, plainbuf, cipherbuf,
		    datalen, byteswap, puio, cuio, enc_len, authbuf, auth_len,
		    no_crypt);
		break;
	case DMU_OT_DNODE:
		err = zio_crypt_init_uios_dnode(encrypt, version, plainbuf,
		    cipherbuf, datalen, byteswap, puio, cuio, enc_len, authbuf,
		    auth_len, no_crypt);
		break;
	default:
		err = zio_crypt_init_uios_normal(encrypt, plainbuf, cipherbuf,
		    datalen, puio, cuio, enc_len);
		*authbuf = NULL;
		*auth_len = 0;
		*no_crypt = B_FALSE;
		break;
	}

	if (err != 0)
		return (err);

	return (0);
}

/*
 * Primary encryption / decryption entrypoint for zio data.
 */
int
zio_do_crypt_data(boolean_t encrypt, zio_crypt_key_t *key,
    dmu_object_type_t ot, boolean_t byteswap, uint8_t *salt, uint8_t *iv,
    uint8_t *mac, uint_t datalen, uint8_t *plainbuf, uint8_t *cipherbuf,
    boolean_t *no_crypt)
{
	int ret;
	boolean_t locked = B_FALSE;
	const zio_crypt_info_t *ci = &zio_crypt_table[key->zk_crypt];
	uint_t enc_len, auth_len;
	zfs_uio_t puio, cuio;
	uint8_t enc_keydata[MASTER_KEY_MAX_LEN];
	crypto_key_t tmp_ckey, *ckey = NULL;
	zio_crypt_session_t *sess;
	zio_crypt_salt_key_t *zsk = NULL;
	uint8_t *authbuf = NULL;

	memset(&puio, 0, sizeof (puio));
	memset(&cuio, 0, sizeof (cuio));

	/*
	 * If the needed key is the current one, just use it. Otherwise use
	 * the one cached for this salt, or generate a temporary one from the
	 * given salt + master key.
	 * If we are encrypting, we must return a copy of the current salt
	 * so that it can be stored in the blkptr_t.
	 */
	rw_enter(&key->zk_salt_lock, RW_READER);
	locked = B_TRUE;

	if (memcmp(salt, key->zk_salt, ZIO_DATA_SALT_LEN) == 0) {
		ckey = &key->zk_current_key;
		sess = &key->zk_current_sess;
	} else {
		rw_exit(&key->zk_salt_lock);
		locked = B_FALSE;

		zsk = zio_crypt_salt_key_hold(key, encrypt, salt);
		if (zsk != NULL) {
			ckey = &zsk->zsk_key;
			sess = &zsk->zsk_sess;
		} else {
			ret = hkdf_sha512(key->zk_master_keydata,
			    ci->ci_keylen, NULL, 0, salt, ZIO_DATA_SALT_LEN,
			    enc_keydata, ci->ci_keylen);
			if (ret != 0)
				goto error;

			tmp_ckey.ck_data = enc_keydata;
			tmp_ckey.ck_length = CRYPTO_BYTES2BITS(ci->ci_keylen);

			ckey = &tmp_ckey;
			sess = NULL;
		}
	}

	/*
	 * Attempt to use QAT acceleration if we can. We currently don't
	 * do this for metadnode and ZIL blocks, since they have a much
	 * more involved buffer layout and the qat_crypt() function only
	 * works in-place.
	 */
	if (qat_crypt_use_accel(datalen) &&
	    ot != DMU_OT_INTENT_LOG && ot != DMU_OT_DNODE) {
		uint8_t *srcbuf, *dstbuf;

		if (encrypt) {
			srcbuf = plainbuf;
			dstbuf = cipherbuf;
		} else {
			srcbuf = cipherbuf;
			dstbuf = plainbuf;
		}

		ret = qat_crypt((encrypt) ? QAT_ENCRYPT : QAT_DECRYPT, srcbuf,
		    dstbuf, NULL, 0, iv, mac, ckey, key->zk_crypt, datalen);
		if (ret == CPA_STATUS_SUCCESS)
			goto out;
		/* If the hardware implementation fails fall back to software */
	}

	/* create uios for encryption */
	ret = zio_crypt_init_uios(encrypt, key->zk_version, ot, plainbuf,
	    cipherbuf, datalen, byteswap, &puio, &cuio, &enc_len,
	    &authbuf, &auth_len, no_crypt);
	if (ret != 0)
		goto error;

	/* perform the encryption / decryption in software */
	if (encrypt)
		ret = zio_encrypt_os(ci, ckey, sess, &puio, &cuio, enc_len,
		    iv, authbuf, auth_len, mac);
	else
		ret = zio_decrypt_os(ci, ckey, sess, &cuio, &puio, enc_len,
		    iv, authbuf, auth_len, mac);
	if (ret != 0)
		goto error;

out:
	if (locked) {
		rw_exit(&key->zk_salt_lock);
	}
	if (zsk != NULL)
		zio_crypt_salt_key_rele(zsk);

	if (authbuf != NULL)
		zio_buf_free(authbuf, datalen);
	/* followed by a call, so that it is not a dead store */
	if (ckey == &tmp_ckey)
		memset(enc_keydata, 0, ci->ci_keylen);

	zio_crypt_uios_fini_os(&puio, &cuio);

	return (0);

error:
	if (locked)
		rw_exit(&key->zk_salt_lock);
	if (zsk != NULL)
		zio_crypt_salt_key_rele(zsk);
	if (authbuf != NULL)
		zio_buf_free(authbuf, datalen);
	if (ckey == &tmp_ckey)
		memset(enc_keydata, 0, ci->ci_keylen);
	zio_crypt_uios_fini_os(&puio, &cuio);
	return (SET_ERROR(ret));
}

/*
 * Simple wrapper around zio_do_crypt_data() to work with abd's instead of
 * linear buffers.
 */
int
zio_do_crypt_abd(boolean_t encrypt, zio_crypt_key_t *key, dmu_object_type_t ot,
    boolean_t byteswap, uint8_t *salt, uint8_t *iv, uint8_t *mac,
    uint_t datalen, abd_t *pabd, abd_t *cabd, boolean_t *no_crypt)
{
	int ret;
	void *ptmp, *ctmp;

	if (encrypt) {
		ptmp = abd_borrow_buf_copy(pabd, datalen);
		ctmp = abd_borrow_buf(cabd, datalen);
	} else {
		ptmp = abd_borrow_buf(pabd, datalen);
		ctmp = abd_borrow_buf_copy(cabd, datalen);
	}

	ret = zio_do_crypt_data(encrypt, key, ot, byteswap, salt, iv, mac,
	    datalen, ptmp, ctmp, no_crypt);
	if (ret != 0)
		goto error;

	if (encrypt) {
		abd_return_buf(pabd, ptmp, datalen);
		abd_return_buf_copy(cabd, ctmp, datalen);
	} else {
		abd_return_buf_copy(pabd, ptmp, datalen);
		abd_return_buf(cabd, ctmp, datalen);
	}

	return (0);

error:
	if (encrypt) {
		abd_return_buf(pabd, ptmp, datalen);
		abd_return_buf_copy(cabd, ctmp, datalen);
	} else {
		abd_return_buf_copy(pabd, ptmp, datalen);
		abd_return_buf(cabd, ctmp, datalen);
	}

	return (SET_ERROR(ret));
}

ZFS_MODULE_PARAM(zfs, zfs_key_,  max_salt_uses, U64, ZMOD_RW,
	"Max number of times a salt value can be used for generating "
	"encryption keys before it is rotated");
