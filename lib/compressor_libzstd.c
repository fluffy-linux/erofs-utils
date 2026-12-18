// SPDX-License-Identifier: GPL-2.0+ OR MIT
#include "erofs/internal.h"
#include "erofs/print.h"
#include "erofs/config.h"
#include <zstd.h>
#include <zstd_errors.h>
#include <stdlib.h>
#include "compressor.h"
#include "erofs/atomic.h"
#include "erofs/list.h"
#include "erofs/lock.h"
#include "liberofs_sha256.h"
#include "liberofs_xxhash.h"

struct erofs_libzstd_context {
	ZSTD_CCtx *cctx;
	u8 *fitblk_buffer;
	unsigned int fitblk_bufsiz;
};

static int libzstd_compress(const struct erofs_compress *c,
			    const void *src, unsigned int srcsize,
			    void *dst, unsigned int dstcapacity)
{
	struct erofs_libzstd_context *ctx = c->private_data;
	size_t csize;

	csize = ZSTD_compress2(ctx->cctx, dst, dstcapacity, src, srcsize);
	if (ZSTD_isError(csize)) {
		if (ZSTD_getErrorCode(csize) == ZSTD_error_dstSize_tooSmall)
			return -ENOSPC;
		erofs_err("Zstd compress failed: %s", ZSTD_getErrorName(csize));
		return -EFAULT;
	}
	return csize;
}

/*
 * libzstd_compress_destsize() below compresses its input about 15 times
 * to fill a pcluster.  Its answer depends only on the compression level,
 * the window, dstsize, the input bytes it read and, if its search ever
 * reached the end of the input, the input size.  Identical inputs, such
 * as duplicate files (only their tails are deduplicated as fragments),
 * get their answers from this memo instead of searching again.
 */
#define LIBZSTD_MEMO_HASHBITS	12
#define LIBZSTD_MEMO_MAXBYTES	(64U << 20)
#define LIBZSTD_MEMO_KEYLEN	65536

struct libzstd_memo {
	struct list_head hash, fifo;
	u64 key;		/* xxh64 of the first LIBZSTD_MEMO_KEYLEN bytes */
	u8 sha256[32];		/* of the `probed` bytes the search read */
	unsigned int probed, srcsize, dstsize, level, dict_size;
	unsigned int insize, csize;	/* the answer */
	u8 data[];
};

static EROFS_DEFINE_MUTEX(libzstd_memo_lock);
static struct {
	struct list_head hash[1 << LIBZSTD_MEMO_HASHBITS], fifo;
	unsigned long bytes;
	unsigned int users;
} libzstd_memo;

static u64 libzstd_memo_key(const void *src, unsigned int srcsize)
{
	return xxh64(src, min_t(unsigned int, srcsize, LIBZSTD_MEMO_KEYLEN), 0);
}

/* the memoized answer for this input, or -ENOENT */
static int libzstd_memo_lookup(const struct erofs_compress *c, u64 key,
			       const void *src, unsigned int *srcsize,
			       void *dst, unsigned int dstsize)
{
	struct list_head *head = &libzstd_memo.hash[key &
				((1 << LIBZSTD_MEMO_HASHBITS) - 1)];
	struct libzstd_memo *e;
	unsigned int hashed = 0;
	u8 sha256[32];
	int ret = -ENOENT;

	erofs_mutex_lock(&libzstd_memo_lock);
	list_for_each_entry(e, head, hash) {
		if (e->key != key || e->dstsize != dstsize ||
		    e->level != c->compression_level ||
		    e->dict_size != c->dict_size)
			continue;
		/*
		 * The search clamps to the input size: if it never got there,
		 * any longer input than it read takes the same path.
		 */
		if (e->probed < e->srcsize ? *srcsize <= e->probed :
					     *srcsize != e->srcsize)
			continue;
		if (hashed != e->probed) {
			erofs_sha256(src, e->probed, sha256);
			hashed = e->probed;
		}
		if (memcmp(sha256, e->sha256, sizeof(sha256)))
			continue;
		memcpy(dst, e->data, e->csize);
		*srcsize = e->insize;
		ret = e->csize;
		break;
	}
	erofs_mutex_unlock(&libzstd_memo_lock);
	return ret;
}

static void libzstd_memo_insert(const struct erofs_compress *c, u64 key,
				const void *src, unsigned int probed,
				unsigned int srcsize, unsigned int dstsize,
				unsigned int insize, const void *dst,
				unsigned int csize)
{
	struct libzstd_memo *e = malloc(sizeof(*e) + csize);

	if (!e)
		return;		/* only a memo */
	*e = (struct libzstd_memo) {
		.key = key,
		.probed = probed,
		.srcsize = srcsize,
		.dstsize = dstsize,
		.level = c->compression_level,
		.dict_size = c->dict_size,
		.insize = insize,
		.csize = csize,
	};
	erofs_sha256(src, probed, e->sha256);
	memcpy(e->data, dst, csize);

	erofs_mutex_lock(&libzstd_memo_lock);
	list_add(&e->hash, &libzstd_memo.hash[key &
				((1 << LIBZSTD_MEMO_HASHBITS) - 1)]);
	list_add_tail(&e->fifo, &libzstd_memo.fifo);
	libzstd_memo.bytes += sizeof(*e) + csize;
	while (libzstd_memo.bytes > LIBZSTD_MEMO_MAXBYTES) {
		e = list_first_entry(&libzstd_memo.fifo,
				     struct libzstd_memo, fifo);
		list_del(&e->hash);
		list_del(&e->fifo);
		libzstd_memo.bytes -= sizeof(*e) + e->csize;
		free(e);
	}
	erofs_mutex_unlock(&libzstd_memo_lock);
}

static void libzstd_memo_get(void)
{
	unsigned int i;

	erofs_mutex_lock(&libzstd_memo_lock);
	if (!libzstd_memo.users++) {
		for (i = 0; i < ARRAY_SIZE(libzstd_memo.hash); ++i)
			init_list_head(&libzstd_memo.hash[i]);
		init_list_head(&libzstd_memo.fifo);
		libzstd_memo.bytes = 0;
	}
	erofs_mutex_unlock(&libzstd_memo_lock);
}

static void libzstd_memo_put(void)
{
	struct libzstd_memo *e, *n;

	erofs_mutex_lock(&libzstd_memo_lock);
	if (!--libzstd_memo.users)
		list_for_each_entry_safe(e, n, &libzstd_memo.fifo, fifo)
			free(e);
	erofs_mutex_unlock(&libzstd_memo_lock);
}

/* How close to the pcluster an output may stop (libzstd_compress_destsize). */
#define LIBZSTD_FIT_SLACK	512

static int libzstd_compress_destsize(const struct erofs_compress *c,
				     const void *src, unsigned int *srcsize,
				     void *dst, unsigned int dstsize)
{
	struct erofs_libzstd_context *ctx = c->private_data;
	size_t l = 0;		/* largest input that fits so far */
	size_t l_csize = 0;
	size_t r = *srcsize + 1; /* smallest input that doesn't fit so far */
	size_t m, probed = 0;
	u64 key = libzstd_memo_key(src, *srcsize);
	int ret;

	ret = libzstd_memo_lookup(c, key, src, srcsize, dst, dstsize);
	if (ret != -ENOENT)
		return ret;

	if (dstsize + 32 > ctx->fitblk_bufsiz) {
		u8 *buf = realloc(ctx->fitblk_buffer, dstsize + 32);

		if (!buf)
			return -ENOMEM;
		ctx->fitblk_bufsiz = dstsize + 32;
		ctx->fitblk_buffer = buf;
	}

	m = dstsize * 4;
	for (;;) {
		size_t csize;

		m = max(m, l + 1);
		m = min(m, r - 1);
		probed = max(probed, m);

		csize = ZSTD_compress2(ctx->cctx, ctx->fitblk_buffer,
				       dstsize + 32, src, m);
		if (ZSTD_isError(csize)) {
			if (ZSTD_getErrorCode(csize) == ZSTD_error_dstSize_tooSmall)
				goto doesnt_fit;
			return -EFAULT;
		}

		if (csize > 0 && csize <= dstsize) {
			/* Fits */
			memcpy(dst, ctx->fitblk_buffer, csize);
			l = m;
			l_csize = csize;
			/*
			 * Within LIBZSTD_FIT_SLACK bytes of the pcluster is
			 * full enough: each probe is a whole compression, and
			 * closing the last few bytes costs more probes than it
			 * saves space.
			 */
			if (r <= l + 1 || csize + LIBZSTD_FIT_SLACK >= dstsize)
				break;
			/*
			 * Estimate needed input prefix size based on current
			 * compression ratio.
			 */
			m = (dstsize * m) / csize;
		} else {
doesnt_fit:
			/* Doesn't fit */
			r = m;
			if (r <= l + 1)
				break;
			m = (l + r) / 2;
		}
	}
	libzstd_memo_insert(c, key, src, probed, *srcsize, dstsize, l, dst,
			    l_csize);
	*srcsize = l;
	return l_csize;
}

static int compressor_libzstd_exit(struct erofs_compress *c)
{
	struct erofs_libzstd_context *ctx = c->private_data;

	if (!ctx)
		return -EINVAL;

	free(ctx->fitblk_buffer);
	ZSTD_freeCCtx(ctx->cctx);
	free(ctx);
	libzstd_memo_put();
	return 0;
}

static int erofs_compressor_libzstd_setlevel(struct erofs_compress *c,
					     int compression_level)
{
	if (compression_level > erofs_compressor_libzstd.best_level) {
		erofs_err("invalid compression level %d", compression_level);
		return -EINVAL;
	}
	c->compression_level = compression_level;
	return 0;
}

static int erofs_compressor_libzstd_setdictsize(struct erofs_compress *c,
						u32 dict_size, u32 pclustersize_max)
{
	if (!dict_size) {
		if (erofs_compressor_libzstd.default_dictsize) {
			dict_size = erofs_compressor_libzstd.default_dictsize;
		} else {
			dict_size = min_t(u32, Z_EROFS_ZSTD_MAX_DICT_SIZE,
					  pclustersize_max << 3);
			dict_size = 1U << ilog2(dict_size);
		}
	}
	if (dict_size != 1U << ilog2(dict_size) ||
	    dict_size > Z_EROFS_ZSTD_MAX_DICT_SIZE) {
		erofs_err("invalid dictionary size %u", dict_size);
		return -EINVAL;
	}
	c->dict_size = dict_size;
	return 0;
}

static int compressor_libzstd_init(struct erofs_compress *c)
{
	struct erofs_libzstd_context *ctx = c->private_data;
	static erofs_atomic_bool_t __warnonce;
	ZSTD_CCtx *cctx;
	size_t errcode;
	int err;

	if (ctx) {
		ZSTD_freeCCtx(ctx->cctx);
		ctx->cctx = NULL;
		c->private_data = NULL;
	} else {
		ctx = calloc(1, sizeof(*ctx));
		if (!ctx)
			return -ENOMEM;
		libzstd_memo_get();
	}
	cctx = ZSTD_createCCtx();
	if (!cctx) {
		err = -ENOMEM;
		goto out_err;
	}

	err = -EINVAL;
	errcode = ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, c->compression_level);
	if (ZSTD_isError(errcode)) {
		erofs_err("failed to set compression level: %s",
			  ZSTD_getErrorName(errcode));
		goto out_err;
	}
	errcode = ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog, ilog2(c->dict_size));
	if (ZSTD_isError(errcode)) {
		erofs_err("failed to set window log: %s", ZSTD_getErrorName(errcode));
		goto out_err;
	}
	ctx->cctx = cctx;
	c->private_data = ctx;

	if (!erofs_atomic_test_and_set(&__warnonce)) {
		erofs_warn("EXPERIMENTAL libzstd compressor in use. Note that `fitblk` isn't supported by upstream zstd for now.");
		erofs_warn("If unaligned compression isn't used (without -E48bit), it will take more time in order to get the optimal result.");
	}
	return 0;
out_err:
	ZSTD_freeCCtx(cctx);
	free(ctx);
	libzstd_memo_put();
	return err;
}

const struct erofs_compressor erofs_compressor_libzstd = {
	.default_level = ZSTD_CLEVEL_DEFAULT,
	.best_level = 22,
	.max_dictsize = Z_EROFS_ZSTD_MAX_DICT_SIZE,
	.init = compressor_libzstd_init,
	.exit = compressor_libzstd_exit,
	.setlevel = erofs_compressor_libzstd_setlevel,
	.setdictsize = erofs_compressor_libzstd_setdictsize,
	.compress = libzstd_compress,
	.compress_destsize = libzstd_compress_destsize,
};
