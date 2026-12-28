/* VeraDroid: lz4 v1.12.0 (BSD-2-Clause) for the staging zram of 3.0.35 / 3.10.53. GPL-2.0.
 * Per-device algorithm selection (vd_algo stored on struct zram by patch-zram.py);
 * can only change while the device is not initialised. */
#ifndef VD_LZ4_H
#define VD_LZ4_H
#include <linux/lzo.h>

extern int vd_lz4_allowed;	/* module parameter vd_lz4: offer lz4 in comp_algorithm at all */

int vd_lz4_compress(const unsigned char *src, size_t src_len, unsigned char *dst, size_t *dst_len, void *wrkmem);
int vd_lz4_decompress_unknownoutputsize(const unsigned char *src, size_t src_len, unsigned char *dest, size_t *dest_len);

/* LZ4_STREAM_MINSIZE for LZ4_MEMORY_USAGE=14 is (1<<14) + 32 = 16416 bytes. */
#define VD_LZ4_MEM_COMPRESS 16448U
#define VD_ZWORKMEM (LZO1X_MEM_COMPRESS > VD_LZ4_MEM_COMPRESS ? LZO1X_MEM_COMPRESS : VD_LZ4_MEM_COMPRESS)

static inline int vd_zcompress_dev(int use_lz4, const unsigned char *s, size_t sl,
				   unsigned char *d, size_t *dl, void *w)
{
	return use_lz4 ? vd_lz4_compress(s, sl, d, dl, w) : lzo1x_1_compress(s, sl, d, dl, w);
}

static inline int vd_zdecompress_dev(int use_lz4, const unsigned char *s, size_t sl,
				     unsigned char *d, size_t *dl)
{
	return use_lz4 ? vd_lz4_decompress_unknownoutputsize(s, sl, d, dl) : lzo1x_decompress_safe(s, sl, d, dl);
}

ssize_t vd_comp_algorithm_show(int init_done, int use_lz4, char *buf);
ssize_t vd_comp_algorithm_store(int init_done, int *use_lz4, const char *buf, size_t len);
#endif
