/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VD_STB_IMPL_H
#define VD_STB_IMPL_H

#include <stdbool.h>

bool vd_img_info(const char *path, int *w_out, int *h_out);
unsigned char *vd_img_load_gray(const char *path, int *w_out, int *h_out);
void vd_img_free(unsigned char *px);
void vd_img_resize_gray_fill(const unsigned char *src, int sw, int sh,
                             unsigned char *dst, int dw, int dh);
bool vd_img_write_png_gray(const char *path, int w, int h, const unsigned char *px);

#endif /* VD_STB_IMPL_H */
