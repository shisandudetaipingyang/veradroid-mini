/* VeraDroid: freestanding wrapper around vendored lz4/lz4 v1.12.0 (BSD-2-Clause)
 * for legacy Kindle 3.0.35 / 3.10.53 zram.ko. GPL-2.0. */
#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/bug.h>
#include "vd_lz4.h"
#else
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#define BUILD_BUG_ON(cond) ((void)sizeof(char[1 - 2 * !!(cond)]))
#define VD_LZ4_MEM_COMPRESS 16448U
#endif

#define LZ4_FREESTANDING 1
#define LZ4_MEMORY_USAGE 14
#define LZ4_HEAPMODE 0
#define LZ4_FORCE_MEMORY_ACCESS 0
#define LZ4LIB_VISIBILITY static
#define LZ4_memcpy memcpy
#define LZ4_memmove memmove
#define LZ4_memset memset

#include "third_party/lz4/lz4.c"

int vd_lz4_compress(const unsigned char *src, size_t src_len,
		    unsigned char *dst, size_t *dst_len, void *wrkmem)
{
	int out;
	BUILD_BUG_ON(VD_LZ4_MEM_COMPRESS < LZ4_STREAM_MINSIZE);
	if (!src || !dst || !dst_len || !wrkmem)
		return -EINVAL;
	if (src_len > (size_t)LZ4_MAX_INPUT_SIZE || *dst_len > (size_t)0x7fffffff)
		return -EINVAL;
	out = LZ4_compress_fast_extState(wrkmem, (const char *)src, (char *)dst,
					 (int)src_len, (int)*dst_len, 1);
	if (out <= 0)
		return -ENOSPC;
	*dst_len = (size_t)out;
	return 0;
}

int vd_lz4_decompress_unknownoutputsize(const unsigned char *src, size_t src_len,
					unsigned char *dest, size_t *dest_len)
{
	int out;
	if (!src || !dest || !dest_len)
		return -EINVAL;
	if (src_len > (size_t)0x7fffffff || *dest_len > (size_t)0x7fffffff)
		return -EINVAL;
	out = LZ4_decompress_safe((const char *)src, (char *)dest,
				  (int)src_len, (int)*dest_len);
	if (out < 0)
		return -EINVAL;
	*dest_len = (size_t)out;
	return 0;
}
