/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "stb_impl.h"

#include <stdint.h>
#include <stdlib.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_NO_SIMD
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PSD
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_TGA
#define STBI_NO_FAILURE_STRINGS
#define STBI_MAX_DIMENSIONS (1 << 13)
#include "third_party/stb/stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include "third_party/stb/stb_image_write.h"

bool vd_img_info(const char *path, int *w_out, int *h_out) {
    if (!path || !w_out || !h_out) return false;
    int w = 0, h = 0, comp = 0;
    if (!stbi_info(path, &w, &h, &comp)) return false;
    if (w <= 0 || w > 16384 || h <= 0 || h > 16384) return false;
    *w_out = w;
    *h_out = h;
    return true;
}

unsigned char *vd_img_load_gray(const char *path, int *w_out, int *h_out) {
    if (!path || !w_out || !h_out) return NULL;
    int w = 0, h = 0, comp = 0;
    unsigned char *px = stbi_load(path, &w, &h, &comp, 1);
    if (!px || w <= 0 || h <= 0) {
        if (px) stbi_image_free(px);
        return NULL;
    }
    *w_out = w;
    *h_out = h;
    return px;
}

void vd_img_free(unsigned char *px) {
    if (px) stbi_image_free(px);
}

/* Fixed-point center-crop + box-average grayscale resizer (zero floats, Cortex-A9 friendly). */
void vd_img_resize_gray_fill(const unsigned char *src, int sw, int sh,
                             unsigned char *dst, int dw, int dh) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    int cw = sw, ch = sh, cx = 0, cy = 0;
    if ((int64_t)sw * dh > (int64_t)sh * dw) {
        cw = (int)((int64_t)sh * dw / dh);
        cx = (sw - cw) / 2;
    } else {
        ch = (int)((int64_t)sw * dh / dw);
        cy = (sh - ch) / 2;
    }
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;

    for (int y = 0; y < dh; y++) {
        int y0 = cy + (int)((int64_t)y * ch / dh);
        int y1 = cy + (int)((int64_t)(y + 1) * ch / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        unsigned char *drow = dst + (size_t)y * (size_t)dw;
        for (int x = 0; x < dw; x++) {
            int x0 = cx + (int)((int64_t)x * cw / dw);
            int x1 = cx + (int)((int64_t)(x + 1) * cw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            uint32_t sum = 0, cnt = 0;
            for (int yy = y0; yy < y1; yy++) {
                const unsigned char *srow = src + (size_t)yy * (size_t)sw;
                for (int xx = x0; xx < x1; xx++) {
                    sum += srow[xx];
                    cnt++;
                }
            }
            drow[x] = (unsigned char)(cnt ? (sum + cnt / 2U) / cnt : 255U);
        }
    }
}

bool vd_img_write_png_gray(const char *path, int w, int h, const unsigned char *px) {
    if (!path || !px || w <= 0 || h <= 0) return false;
    stbi_write_png_compression_level = 9;
    return stbi_write_png(path, w, h, 1, px, w) != 0;
}
