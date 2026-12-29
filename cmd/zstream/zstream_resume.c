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
 * Copyright (c) 2026 by Will Rouesnel. All rights reserved.
 */

#include <err.h>
#include <libnvpair.h>
#include <libzfs.h>
#include <stdio.h>
#include <string.h>
#include <sys/dmu_send.h>
#include <sys/nvpair.h>
#include <sys/stdtypes.h>
#include <sys/sysmacros.h>
#include <sys/zfs_ioctl.h>
#include <unistd.h>

#include "zstream.h"
#include "zstream_fletcher4.h"
#include "zstream_modules.h"
#include "zstream_util.h"

/*
 * zstream resume converts a complete (or partial) saved send stream into the
 * stream that "zfs send -t" would have generated for a given receive resume
 * token. Only the records at or after the resume point are passed through,
 * and the DRR_BEGIN record is marked as resuming so that "zfs receive" will
 * accept it into the partially received dataset.
 *
 * A compound stream (from zfs send -R, -p, -h or -b) holds a DRR_BEGIN
 * record with its own payload and DRR_END record, then one substream per
 * snapshot, then a concluding DRR_END record. The token names one of those
 * snapshots. Its substream is resumed as above, the substreams before it are
 * omitted, as they were received completely, and the leading records and
 * the substreams after it are passed through, so that a single "zfs
 * receive" with the original options completes the whole stream.
 *
 * Given the receiving dataset instead of a token, the snapshots under it
 * decide: substreams of snapshots it has are omitted, the substream named
 * by a resume token under it is resumed, and the rest are passed through.
 * That also continues a receive that left no token, because it was stopped
 * between substreams or was not run with -s.
 *
 * The token's "bytes" field is not used to locate the resume point. It
 * excludes the DRR_BEGIN header, accumulates across successive resumed
 * receives, and can be held back by records the receiver deferred, so it
 * does not reliably correspond to an offset in the saved stream. Instead,
 * records are matched against the token's object and offset, mirroring the
 * logic that the kernel uses when it generates a resumed stream.
 */

/*
 * Stream features that are recorded in the resume token and must agree with
 * the saved stream. See dmu_recv_begin_sync().
 */
#define	RESUME_FEATURES	(DMU_BACKUP_FEATURE_LARGE_BLOCKS |		\
	DMU_BACKUP_FEATURE_EMBED_DATA | DMU_BACKUP_FEATURE_COMPRESSED |	\
	DMU_BACKUP_FEATURE_RAW)

/* The nvh_endian value of a natively packed nvlist from this system */
#if defined(_ZFS_LITTLE_ENDIAN)
#define	NATIVE_NVL_ENDIAN	1
#else
#define	NATIVE_NVL_ENDIAN	0
#endif

/*
 * What becomes of the stream at a record: a compound stream's own leading
 * records (RS_START) and the gaps between its substreams (RS_BETWEEN) are
 * passed through, and each substream, or a non-compound stream as a whole,
 * is omitted (RS_OMIT), resumed (RS_TOKEN) or passed through (RS_PASS).
 */
typedef enum {
	RS_START,
	RS_BETWEEN,
	RS_OMIT,
	RS_TOKEN,
	RS_PASS
} resume_state_t;

typedef struct {
	resume_state_t	rp_state;
	boolean_t	rp_started;	/* has seen the first record */
	boolean_t	rp_token_seen;	/* has seen the token's substream */
} resume_pos_t;

typedef struct {
	uint64_t	rc_object;
	uint64_t	rc_offset;
	uint64_t	rc_toguid;
	uint64_t	rc_fromguid;
	uint64_t	rc_features;
	char		rc_toname[ZFS_MAX_DATASET_NAME_LEN];
	boolean_t	rc_have_token;
	const char	*rc_dataset;	/* the receiving dataset, if given */
	char		rc_token_fs[ZFS_MAX_DATASET_NAME_LEN];
	uint64_t	*rc_have;	/* sorted guids of its snapshots */
	size_t		rc_nhave;
	size_t		rc_have_alloc;
	boolean_t	rc_seen_begin;
	boolean_t	rc_compound;
	boolean_t	rc_token_found;	/* resumed the token's (sub)stream */
	boolean_t	rc_seen_end;
	boolean_t	rc_found;	/* saw the record named by the token */
	boolean_t	rc_resumed;	/* passed a record after the BEGIN */
	off_t		rc_resume_stream_offset;
	uint64_t	rc_dropped;	/* records dropped by the chain step */
	uint64_t	rc_skipped;	/* records the reader skipped */
	uint64_t	rc_omitted;	/* substreams the chain step omitted */
	uint64_t	rc_passed;	/* (sub)streams passed through whole */
	resume_pos_t	rc_pos;		/* the chain step's position */
	/* Used only by the reader, which runs ahead of the chain step */
	resume_pos_t	rc_skip_pos;
	uint64_t	rc_skip_omitted;	/* substreams it skipped */
} resume_context_t;

/*
 * Compare a stream position against the resume point.
 */
static inline int
resume_cmp(const resume_context_t *rc, uint64_t object, uint64_t offset)
{
	if (object != rc->rc_object)
		return (object < rc->rc_object ? -1 : 1);
	if (offset != rc->rc_offset)
		return (offset < rc->rc_offset ? -1 : 1);
	return (0);
}

static inline uint64_t
saturating_end(uint64_t start, uint64_t length)
{
	return (length > UINT64_MAX - start ? UINT64_MAX : start + length);
}

static void
parse_resume_token(const char *token, resume_context_t *rc)
{
	require_libzfs();
	nvlist_t *nvl = zfs_send_resume_token_to_nvlist(libzfs_handle, token);
	if (nvl == NULL) {
		errx(1, "unable to parse resume token: %s",
		    libzfs_error_description(libzfs_handle));
	}

	if (nvlist_lookup_uint64(nvl, "object", &rc->rc_object) != 0 ||
	    nvlist_lookup_uint64(nvl, "offset", &rc->rc_offset) != 0 ||
	    nvlist_lookup_uint64(nvl, "toguid", &rc->rc_toguid) != 0) {
		errx(1, "resume token is corrupt");
	}
	rc->rc_fromguid = 0;
	(void) nvlist_lookup_uint64(nvl, "fromguid", &rc->rc_fromguid);
	const char *toname = "";
	(void) nvlist_lookup_string(nvl, "toname", &toname);
	(void) strlcpy(rc->rc_toname, toname, sizeof (rc->rc_toname));

	rc->rc_features = 0;
	if (nvlist_exists(nvl, "largeblockok"))
		rc->rc_features |= DMU_BACKUP_FEATURE_LARGE_BLOCKS;
	if (nvlist_exists(nvl, "embedok"))
		rc->rc_features |= DMU_BACKUP_FEATURE_EMBED_DATA;
	if (nvlist_exists(nvl, "compressok"))
		rc->rc_features |= DMU_BACKUP_FEATURE_COMPRESSED;
	if (nvlist_exists(nvl, "rawok"))
		rc->rc_features |= DMU_BACKUP_FEATURE_RAW;

	fnvlist_free(nvl);
	rc->rc_have_token = B_TRUE;
}

static int
guid_compare(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return (x < y ? -1 : x > y);
}

static boolean_t
dest_has_snapshot(const resume_context_t *rc, uint64_t guid)
{
	return (rc->rc_nhave > 0 && bsearch(&guid, rc->rc_have, rc->rc_nhave,
	    sizeof (uint64_t), guid_compare) != NULL);
}

static int
gather_snapshot(zfs_handle_t *zhp, void *arg)
{
	resume_context_t *rc = arg;

	if (rc->rc_nhave == rc->rc_have_alloc) {
		rc->rc_have_alloc = MAX(64, rc->rc_have_alloc * 2);
		rc->rc_have = realloc(rc->rc_have,
		    rc->rc_have_alloc * sizeof (uint64_t));
		if (rc->rc_have == NULL)
			errx(1, "out of memory");
	}
	rc->rc_have[rc->rc_nhave++] = zfs_prop_get_int(zhp, ZFS_PROP_GUID);
	zfs_close(zhp);
	return (0);
}

/*
 * Note the snapshots of a dataset and its descendants, and the resume token
 * that one of them may have.
 */
static int
gather_dataset(zfs_handle_t *zhp, void *arg)
{
	resume_context_t *rc = arg;
	char token[ZFS_MAXPROPLEN];

	if (zfs_prop_get(zhp, ZFS_PROP_RECEIVE_RESUME_TOKEN, token,
	    sizeof (token), NULL, NULL, 0, B_TRUE) == 0 &&
	    strcmp(token, "-") != 0) {
		if (rc->rc_have_token) {
			errx(1, "both %s and %s have a partial receive; "
			    "abort all but one with \"zfs receive -A\"",
			    rc->rc_token_fs, zfs_get_name(zhp));
		}
		parse_resume_token(token, rc);
		(void) strlcpy(rc->rc_token_fs, zfs_get_name(zhp),
		    sizeof (rc->rc_token_fs));
	}
	if (zfs_iter_snapshots_v2(zhp, 0, gather_snapshot, rc, 0, 0) != 0 ||
	    zfs_iter_filesystems_v2(zhp, 0, gather_dataset, rc) != 0) {
		errx(1, "unable to list the snapshots of %s",
		    zfs_get_name(zhp));
	}
	zfs_close(zhp);
	return (0);
}

static void
gather_destination(resume_context_t *rc)
{
	require_libzfs();
	zfs_handle_t *zhp = zfs_open(libzfs_handle, rc->rc_dataset,
	    ZFS_TYPE_FILESYSTEM | ZFS_TYPE_VOLUME);
	if (zhp == NULL) {
		if (libzfs_errno(libzfs_handle) != EZFS_NOENT)
			errx(1, "%s", libzfs_error_description(libzfs_handle));
		/* Nothing was received: pass the whole stream */
		return;
	}
	(void) gather_dataset(zhp, rc);
	if (rc->rc_nhave > 0) {
		qsort(rc->rc_have, rc->rc_nhave, sizeof (uint64_t),
		    guid_compare);
	}
}

/*
 * Framing of an XDR-encoded packed nvlist (see nvs_xdr_nvlist() and
 * nvs_xdr_nvpair()): a 4-byte stream header, the list version and flags,
 * then a sequence of pairs, each starting with its total encoded length and
 * its decoded length, terminated by a pair whose lengths are both zero.
 * All integers are 4-byte big-endian.
 */
#define	XDR_NVL_HDR_SIZE	(4 + 4 + 4)
#define	XDR_NVP_HDR_SIZE	(4 + 4 + 4)	/* lengths, name length */
#define	XDR_NVL_END_SIZE	(4 + 4)

static inline uint32_t
xdr_get32(const uint8_t *p)
{
	return (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	    ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}

/*
 * Return the length of the XDR nvpair at buf[off], or 0 for the list
 * terminator. If name is not NULL, report whether the pair has that name.
 */
static size_t
xdr_nvpair_len(const uint8_t *buf, size_t len, size_t off,
    const char *name, boolean_t *match)
{
	if (off + XDR_NVL_END_SIZE > len)
		errx(1, "DRR_BEGIN payload is truncated");
	uint32_t encode_len = xdr_get32(buf + off);
	if (encode_len == 0)
		return (0);
	if (encode_len < XDR_NVP_HDR_SIZE || encode_len % 4 != 0 ||
	    encode_len > len - off - XDR_NVL_END_SIZE) {
		errx(1, "DRR_BEGIN payload is corrupt");
	}
	if (name != NULL) {
		uint32_t name_len = xdr_get32(buf + off + 8);
		*match = (name_len == strlen(name) &&
		    name_len <= encode_len - XDR_NVP_HDR_SIZE &&
		    memcmp(buf + off + XDR_NVP_HDR_SIZE, name, name_len) == 0);
	}
	return (encode_len);
}

static boolean_t
is_resume_nvpair(const uint8_t *buf, size_t len, size_t off)
{
	boolean_t object, offset;
	(void) xdr_nvpair_len(buf, len, off, BEGINNV_RESUME_OBJECT, &object);
	(void) xdr_nvpair_len(buf, len, off, BEGINNV_RESUME_OFFSET, &offset);
	return (object || offset);
}

/*
 * Insert the pairs of the packed nvlist "add" into the packed DRR_BEGIN
 * payload, replacing any existing resume pairs. The original pairs are
 * copied verbatim rather than being unpacked and repacked: the userland
 * XDR encoder sign-extends the elements of uint8 arrays (such as the wrapped
 * keys of a raw stream), producing an nvlist that the kernel will not
 * decode. The new pairs go before "crypt_keydata", matching the layout of
 * the stream that the kernel generates. As in the kernel, the result is
 * zero-padded to a multiple of 8 bytes.
 */
static char *
splice_resume_pairs(const void *orig_in, size_t orig_len,
    const void *add_in, size_t add_len, size_t *out_len)
{
	const uint8_t *orig = orig_in;
	const uint8_t *add = add_in;

	if (orig_len == 0) {
		*out_len = P2ROUNDUP(add_len, 8);
		char *out = safe_calloc(*out_len);
		memcpy(out, add, add_len);
		return (out);
	}
	if (orig_len < XDR_NVL_HDR_SIZE + XDR_NVL_END_SIZE)
		errx(1, "DRR_BEGIN payload is truncated");
	if (orig[0] != NV_ENCODE_XDR)
		errx(1, "DRR_BEGIN payload is not XDR encoded");

	const uint8_t *add_pairs = add + XDR_NVL_HDR_SIZE;
	size_t add_pairs_len = add_len - XDR_NVL_HDR_SIZE - XDR_NVL_END_SIZE;

	uint8_t *out = safe_calloc(P2ROUNDUP(orig_len + add_pairs_len,
	    8));
	memcpy(out, orig, XDR_NVL_HDR_SIZE);
	size_t pos = XDR_NVL_HDR_SIZE;
	boolean_t inserted = B_FALSE;

	size_t off = XDR_NVL_HDR_SIZE, pair_len;
	boolean_t is_keydata;
	while ((pair_len = xdr_nvpair_len(orig, orig_len, off, "crypt_keydata",
	    &is_keydata)) != 0) {
		if (is_keydata && !inserted) {
			memcpy(out + pos, add_pairs, add_pairs_len);
			pos += add_pairs_len;
			inserted = B_TRUE;
		}
		if (!is_resume_nvpair(orig, orig_len, off)) {
			memcpy(out + pos, orig + off, pair_len);
			pos += pair_len;
		}
		off += pair_len;
	}
	if (!inserted) {
		memcpy(out + pos, add_pairs, add_pairs_len);
		pos += add_pairs_len;
	}
	/* The terminator and padding are already zero */
	*out_len = P2ROUNDUP(pos + XDR_NVL_END_SIZE, 8);
	return ((char *)out);
}

/*
 * Rebuild a natively encoded DRR_BEGIN payload with the token's resume pairs,
 * replacing any existing ones. Released versions of OpenZFS pack the payload
 * in the native encoding, which, unlike XDR, can be safely unpacked and
 * repacked. The pairs are placed as in splice_resume_pairs().
 */
static char *
repack_native_payload(nvlist_t *nvl, const resume_context_t *rc,
    size_t *out_len)
{
	nvlist_t *out = fnvlist_alloc();
	boolean_t inserted = B_FALSE;

	for (nvpair_t *pair = nvlist_next_nvpair(nvl, NULL); pair != NULL;
	    pair = nvlist_next_nvpair(nvl, pair)) {
		const char *name = nvpair_name(pair);

		if (!inserted && strcmp(name, "crypt_keydata") == 0) {
			fnvlist_add_uint64(out, BEGINNV_RESUME_OBJECT,
			    rc->rc_object);
			fnvlist_add_uint64(out, BEGINNV_RESUME_OFFSET,
			    rc->rc_offset);
			inserted = B_TRUE;
		}
		if (strcmp(name, BEGINNV_RESUME_OBJECT) != 0 &&
		    strcmp(name, BEGINNV_RESUME_OFFSET) != 0)
			fnvlist_add_nvpair(out, pair);
	}
	if (!inserted) {
		fnvlist_add_uint64(out, BEGINNV_RESUME_OBJECT, rc->rc_object);
		fnvlist_add_uint64(out, BEGINNV_RESUME_OFFSET, rc->rc_offset);
	}

	char *buf = NULL;
	VERIFY0(nvlist_pack(out, &buf, out_len, NV_ENCODE_NATIVE, 0));
	fnvlist_free(out);
	return (buf);
}

/*
 * Check that the DRR_BEGIN record describes the stream that the token was
 * issued for, then mark it as resuming.
 */
static void
resume_begin(drr_packet_t *item, resume_context_t *rc)
{
	struct drr_begin *drrb = &item->dp_drr.drr_u.drr_begin;
	uint64_t featureflags = DMU_GET_FEATUREFLAGS(drrb->drr_versioninfo);

	if (drrb->drr_toguid != rc->rc_toguid) {
		errx(1, "stream toguid %llu does not match resume token "
		    "toguid %llu", (u_longlong_t)drrb->drr_toguid,
		    (u_longlong_t)rc->rc_toguid);
	}
	if (drrb->drr_fromguid != rc->rc_fromguid) {
		errx(1, "stream fromguid %llu does not match resume token "
		    "fromguid %llu", (u_longlong_t)drrb->drr_fromguid,
		    (u_longlong_t)rc->rc_fromguid);
	}
	if ((featureflags & RESUME_FEATURES) != rc->rc_features) {
		errx(1, "stream feature flags 0x%llx do not match the "
		    "features recorded in the resume token (0x%llx)",
		    (u_longlong_t)(featureflags & RESUME_FEATURES),
		    (u_longlong_t)rc->rc_features);
	}

	nvlist_t *nvl;
	const uint8_t *nvh = item->dp_payload;
	boolean_t native = (item->dp_payload_size > 0 &&
	    nvh[0] == NV_ENCODE_NATIVE);
	if (item->dp_payload_size > 0) {
		if (nvlist_unpack((char *)item->dp_payload,
		    item->dp_payload_size, &nvl, 0) != 0) {
			if (native && item->dp_payload_size > 1 &&
			    nvh[1] != NATIVE_NVL_ENDIAN) {
				errx(1, "DRR_BEGIN payload was packed in the "
				    "native encoding of a system with the "
				    "opposite byte order, and cannot be "
				    "decoded on this system");
			}
			errx(1, "unable to unpack DRR_BEGIN payload");
		}
	} else {
		nvl = fnvlist_alloc();
	}

	/*
	 * The saved stream may itself be a resumed stream, in which case it
	 * can serve only resume points at or after its own.
	 */
	uint64_t prev_object, prev_offset;
	if ((featureflags & DMU_BACKUP_FEATURE_RESUMING) &&
	    nvlist_lookup_uint64(nvl, BEGINNV_RESUME_OBJECT,
	    &prev_object) == 0 &&
	    nvlist_lookup_uint64(nvl, BEGINNV_RESUME_OFFSET,
	    &prev_offset) == 0 &&
	    resume_cmp(rc, prev_object, prev_offset) > 0) {
		errx(1, "stream was resumed at object %llu offset %llu, "
		    "which is past the token's resume point",
		    (u_longlong_t)prev_object, (u_longlong_t)prev_offset);
	}

	size_t size;
	char *payload;
	if (native) {
		payload = repack_native_payload(nvl, rc, &size);
	} else {
		nvlist_t *resume_nvl = fnvlist_alloc();
		fnvlist_add_uint64(resume_nvl, BEGINNV_RESUME_OBJECT,
		    rc->rc_object);
		fnvlist_add_uint64(resume_nvl, BEGINNV_RESUME_OFFSET,
		    rc->rc_offset);
		char *resume_buf = NULL;
		size_t resume_size = 0;
		VERIFY0(nvlist_pack(resume_nvl, &resume_buf, &resume_size,
		    NV_ENCODE_XDR, 0));
		fnvlist_free(resume_nvl);

		payload = splice_resume_pairs(item->dp_payload,
		    item->dp_payload_size, resume_buf, resume_size, &size);
		free(resume_buf);
	}
	fnvlist_free(nvl);

	set_payload(item, payload, size);
	item->dp_drr.drr_payloadlen = size;

	featureflags |= DMU_BACKUP_FEATURE_RESUMING;
	DMU_SET_FEATUREFLAGS(drrb->drr_versioninfo, featureflags);
}

/*
 * Decide whether a record lies entirely before the resume point, so that it
 * can be dropped. Records that straddle the resume point are kept; the
 * receiver applies them idempotently. This must depend only on the record
 * header and the token, as the stream reader also uses it to seek past
 * records without reading them.
 */
static boolean_t
resume_before_point(const dmu_replay_record_t *drr,
    const resume_context_t *rc)
{
	const struct drr_object *drro = &drr->drr_u.drr_object;
	const struct drr_freeobjects *drrfo = &drr->drr_u.drr_freeobjects;
	const struct drr_write *drrw = &drr->drr_u.drr_write;
	const struct drr_free *drrf = &drr->drr_u.drr_free;
	const struct drr_spill *drrs = &drr->drr_u.drr_spill;
	const struct drr_write_embedded *drrwe =
	    &drr->drr_u.drr_write_embedded;
	const struct drr_object_range *drror = &drr->drr_u.drr_object_range;
	const struct drr_redact *drrr = &drr->drr_u.drr_redact;
	uint64_t end;

	switch (drr->drr_type) {
	case DRR_END:
		return (B_FALSE);

	case DRR_OBJECT:
		return (drro->drr_object < rc->rc_object);

	case DRR_FREEOBJECTS:
		end = saturating_end(drrfo->drr_firstobj, drrfo->drr_numobjs);
		return (end <= rc->rc_object);

	case DRR_OBJECT_RANGE:
		end = saturating_end(drror->drr_firstobj, drror->drr_numslots);
		return (end <= rc->rc_object);

	case DRR_WRITE:
		return (resume_cmp(rc, drrw->drr_object,
		    drrw->drr_offset) < 0);

	case DRR_WRITE_EMBEDDED:
		return (resume_cmp(rc, drrwe->drr_object,
		    drrwe->drr_offset) < 0);

	case DRR_FREE:
		end = saturating_end(drrf->drr_offset, drrf->drr_length);
		return (drrf->drr_object < rc->rc_object ||
		    (drrf->drr_object == rc->rc_object &&
		    end <= rc->rc_offset));

	case DRR_REDACT:
		end = saturating_end(drrr->drr_offset, drrr->drr_length);
		return (drrr->drr_object < rc->rc_object ||
		    (drrr->drr_object == rc->rc_object &&
		    end <= rc->rc_offset));

	case DRR_SPILL:
		return (drrs->drr_object < rc->rc_object);

	default:
		errx(1, "unexpected record type %u in stream",
		    (unsigned)drr->drr_type);
	}
}

/*
 * Decide what becomes of a substream, or of a non-compound stream.
 */
static resume_state_t
resume_classify(resume_pos_t *pos, uint64_t toguid,
    const resume_context_t *rc)
{
	if (rc->rc_dataset != NULL) {
		if (dest_has_snapshot(rc, toguid))
			return (RS_OMIT);
		if (rc->rc_have_token && toguid == rc->rc_toguid)
			return (RS_TOKEN);
		return (RS_PASS);
	}
	if (pos->rp_token_seen)
		return (RS_PASS);
	if (toguid == rc->rc_toguid) {
		pos->rp_token_seen = B_TRUE;
		return (RS_TOKEN);
	}
	return (RS_OMIT);
}

/*
 * Track the position in the stream, and return what becomes of the record.
 * This must depend only on the record header, the position and the context,
 * as the stream reader and the chain step each keep their own position. The
 * reader does not see every record, only the first and those from each
 * DRR_BEGIN or DRR_END record until one is kept, so it may not see the
 * DRR_END of a substream that is kept, and takes the next DRR_BEGIN as the
 * end of it.
 */
static resume_state_t
resume_advance(resume_pos_t *pos, const dmu_replay_record_t *drr,
    const resume_context_t *rc)
{
	boolean_t first = !pos->rp_started;
	resume_state_t state = pos->rp_state;

	pos->rp_started = B_TRUE;
	if (drr->drr_type == DRR_BEGIN) {
		const struct drr_begin *drrb = &drr->drr_u.drr_begin;

		if (first && DMU_GET_STREAM_HDRTYPE(drrb->drr_versioninfo) ==
		    DMU_COMPOUNDSTREAM)
			pos->rp_state = RS_START;
		else
			pos->rp_state = resume_classify(pos, drrb->drr_toguid,
			    rc);
		return (pos->rp_state);
	}
	if (drr->drr_type == DRR_END)
		pos->rp_state = RS_BETWEEN;
	return (state);
}

/*
 * Skip function for the stream reader. Counts the records it skips in the
 * token's stream, which includes the one that the reader hands on for
 * checksum resynchronization, and the substreams it omits.
 */
static boolean_t
resume_skip_record(const dmu_replay_record_t *drr, void *arg)
{
	resume_context_t *rc = arg;
	boolean_t first = !rc->rc_skip_pos.rp_started;
	resume_state_t state = resume_advance(&rc->rc_skip_pos, drr, rc);

	if (first)
		return (B_FALSE);
	if (state == RS_OMIT) {
		if (drr->drr_type == DRR_BEGIN)
			rc->rc_skip_omitted++;
		return (B_TRUE);
	}
	if (state != RS_TOKEN || drr->drr_type == DRR_BEGIN ||
	    !resume_before_point(drr, rc))
		return (B_FALSE);
	rc->rc_skipped++;
	return (B_TRUE);
}

/*
 * Decide whether to keep a record, noting whether the record named by the
 * token was seen. FREEOBJECTS records are trimmed, as the kernel never sends
 * frees for objects before the resume object.
 */
static boolean_t
resume_keep_record(dmu_replay_record_t *drr, resume_context_t *rc)
{
	struct drr_freeobjects *drrfo = &drr->drr_u.drr_freeobjects;
	uint64_t end;

	if (resume_before_point(drr, rc))
		return (B_FALSE);

	switch (drr->drr_type) {
	case DRR_OBJECT:
		/* The receiver records offset 0 for OBJECT records */
		if (drr->drr_u.drr_object.drr_object == rc->rc_object &&
		    rc->rc_offset == 0)
			rc->rc_found = B_TRUE;
		break;

	case DRR_FREEOBJECTS:
		end = saturating_end(drrfo->drr_firstobj, drrfo->drr_numobjs);
		if (drrfo->drr_firstobj < rc->rc_object) {
			drrfo->drr_numobjs = end - rc->rc_object;
			drrfo->drr_firstobj = rc->rc_object;
		}
		break;

	case DRR_WRITE:
		if (resume_cmp(rc, drr->drr_u.drr_write.drr_object,
		    drr->drr_u.drr_write.drr_offset) == 0)
			rc->rc_found = B_TRUE;
		break;

	case DRR_WRITE_EMBEDDED:
		if (resume_cmp(rc, drr->drr_u.drr_write_embedded.drr_object,
		    drr->drr_u.drr_write_embedded.drr_offset) == 0)
			rc->rc_found = B_TRUE;
		break;

	default:
		break;
	}
	return (B_TRUE);
}

static void
resume_summary(const resume_context_t *rc)
{
	if (!rc->rc_seen_begin)
		errx(1, "stream contains no DRR_BEGIN record");
	if (rc->rc_have_token && !rc->rc_token_found) {
		if (rc->rc_dataset != NULL) {
			errx(1, "the resume token of %s names %s, which is not "
			    "in the stream", rc->rc_token_fs, rc->rc_toname);
		}
		errx(1, "stream does not contain the snapshot named by the "
		    "resume token (%s)", rc->rc_toname);
	}
	if (!rc->rc_have_token && rc->rc_passed == 0) {
		errx(1, "nothing to resume: %s already has every snapshot in "
		    "the stream", rc->rc_dataset);
	}
	if (rc->rc_token_found && !rc->rc_resumed) {
		errx(1, "stream ends before the resume point "
		    "(object %llu offset %llu)",
		    (u_longlong_t)rc->rc_object,
		    (u_longlong_t)rc->rc_offset);
	}
	if (rc->rc_token_found && !rc->rc_found) {
		warnx("warning - no record at the resume point "
		    "(object %llu offset %llu) was found in the "
		    "stream", (u_longlong_t)rc->rc_object,
		    (u_longlong_t)rc->rc_offset);
	}
	if (!rc->rc_seen_end) {
		warnx("warning - input ended without a DRR_END "
		    "record; the resumed stream is incomplete");
	}
	if (!OPTION_ENABLED(CA_VERBOSE))
		return;

	if (rc->rc_token_found) {
		(void) fprintf(stderr, "resumed %s at object %llu offset %llu, "
		    "input stream offset %llu; %llu records skipped",
		    rc->rc_toname, (u_longlong_t)rc->rc_object,
		    (u_longlong_t)rc->rc_offset,
		    (u_longlong_t)rc->rc_resume_stream_offset,
		    (u_longlong_t)(rc->rc_dropped + rc->rc_skipped));
	} else {
		(void) fprintf(stderr, "no partial receive to resume");
	}
	if (rc->rc_compound || rc->rc_dataset != NULL) {
		(void) fprintf(stderr, "; %llu substreams omitted, %llu passed "
		    "through", (u_longlong_t)(rc->rc_omitted +
		    rc->rc_skip_omitted), (u_longlong_t)rc->rc_passed);
	}
	(void) fprintf(stderr, "\n");
}

static disposition_t
chain_resume(void *item_in, void *context_in)
{
	drr_packet_t *item = (drr_packet_t *)item_in;
	resume_context_t *rc = (resume_context_t *)context_in;

	if (item == NULL) {
		resume_summary(rc);
		return (D_OK);
	}

	dmu_replay_record_t *drr = &item->dp_drr;
	boolean_t first = !rc->rc_pos.rp_started;

	if (first && drr->drr_type != DRR_BEGIN)
		errx(1, "stream does not start with a DRR_BEGIN record");
	if (!first && drr->drr_type == DRR_BEGIN && !rc->rc_compound) {
		errx(1, "unexpected DRR_BEGIN record at offset %llu",
		    (u_longlong_t)item->dp_stream_offset);
	}

	resume_state_t state = resume_advance(&rc->rc_pos, drr, rc);

	if (first) {
		rc->rc_seen_begin = B_TRUE;
		rc->rc_compound = (state == RS_START);
		/* Report a stream of the wrong snapshot in detail */
		if (!rc->rc_compound && rc->rc_dataset == NULL)
			state = RS_TOKEN;
		if (state == RS_OMIT) {
			errx(1, "nothing to resume: %s already has %s",
			    rc->rc_dataset, drr->drr_u.drr_begin.drr_toname);
		}
	}
	if (drr->drr_type == DRR_END &&
	    (rc->rc_compound ? IS_CONCLUSION(drr, DRR_END) : state != RS_OMIT))
		rc->rc_seen_end = B_TRUE;

	switch (state) {
	case RS_OMIT:
		if (drr->drr_type == DRR_BEGIN)
			rc->rc_omitted++;
		set_payload(item, NULL, 0);
		return (D_DROP);

	case RS_PASS:
		if (drr->drr_type == DRR_BEGIN)
			rc->rc_passed++;
		return (D_OK);

	case RS_TOKEN:
		break;

	default:
		/* The compound stream's own records */
		return (D_OK);
	}

	if (drr->drr_type == DRR_BEGIN) {
		if (rc->rc_token_found) {
			errx(1, "stream has a second substream of %s",
			    rc->rc_toname);
		}
		rc->rc_token_found = B_TRUE;
		resume_begin(item, rc);
		return (D_OK);
	}

	if (!resume_keep_record(drr, rc)) {
		/* the reader already counted the resync record */
		if (!item->dp_cksum_resync)
			rc->rc_dropped++;
		set_payload(item, NULL, 0);
		return (D_DROP);
	}

	if (!rc->rc_resumed) {
		rc->rc_resumed = B_TRUE;
		rc->rc_resume_stream_offset = item->dp_stream_offset;
	}
	return (D_OK);
}

static chain_step_t
serial_resume(resume_context_t *rc)
{
	chain_step_t step = {
		.cs_type = CS_SERIAL,
		.cs_in_size = sizeof (drr_packet_t),
		.cs_out_size = sizeof (drr_packet_t),
		.cs_context = rc,
		.cs_serial = {
			.process = chain_resume
		}
	};
	return (step);
}

int
zstream_do_resume(int argc, char *argv[])
{
	int c;
	chain_attrs_t attrs = {0};
	resume_context_t rc = {0};

	while ((c = getopt(argc, argv, "d:v")) != -1) {
		switch (c) {
		case 'd':
			rc.rc_dataset = optarg;
			break;
		case 'v':
			ENABLE_OPTION(&attrs, CA_VERBOSE);
			break;
		case '?':
			warnx("invalid option '%c'", optopt);
			zstream_usage();
		}
	}

	argc -= optind;
	argv += optind;

	int nargs = (rc.rc_dataset == NULL) ? 1 : 0;
	if (argc < nargs) {
		warnx("missing resume token");
		zstream_usage();
	} else if (argc > nargs + 1) {
		warnx("too many arguments");
		zstream_usage();
	}

	if (rc.rc_dataset != NULL)
		gather_destination(&rc);
	else
		parse_resume_token(argv[0], &rc);
	release_libzfs();
	const char *stream_file = (argc > nargs) ? argv[nargs] : NULL;

	ENABLE_OPTION(&attrs, CA_FORBID_DEDUP);

	zstream_chain_t resume_chain = {
		serial_read_stream_skip(stream_file, resume_skip_record, &rc),
		parallel_calc_fletcher4(),
		serial_validate_fletcher4(),
		serial_byteswap(BS_INCOMING),
		serial_validate_records(),
		serial_resume(&rc),
		STANDARD_OUTPUT_STACK(NULL)
	};
	zstream_chain_exec(resume_chain, &attrs);
	free(rc.rc_have);

	return (0);
}
