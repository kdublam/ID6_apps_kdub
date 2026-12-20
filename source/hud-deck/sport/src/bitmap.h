/* SPDX-License-Identifier: MIT */
/* bitmap.h — pictures for the cluster's ImageAddBitmap (HUDTerminal 0xC05): a small ARGB canvas, filled polygons,
 * rectangles, a 7-segment digit, the sport HUD's own polygon calls drawn into it, and the NBT_RLE32 encoding
 * (JayJay3071/nbt-android-auto docs/CLUSTER-HUDTERMINAL.md: [0x80|n][A B G R] a run of n = 2..127, [n][n x A B G R]
 * n = 1..127 literal pixels, rows one after another, then zeros to a multiple of 8 bytes; A = 0 is transparent).
 * Pure C, no division: also built for the host tests and the simulator. */
#ifndef SL_BITMAP_H
#define SL_BITMAP_H

#include "sltypes.h"
#include "hud.h"

#define BMP_MAX_W 320
#define BMP_MAX_H 200

struct bmp {
    int w, h;
    u32 px[BMP_MAX_W * BMP_MAX_H]; /* 0xAARRGGBB */
};

void bmp_init(struct bmp *b, int w, int h, u32 argb);                 /* w, h clipped to the maximum */
void bmp_rect(struct bmp *b, int x0, int y0, int x1, int y1, u32 argb); /* x1, y1 exclusive */
void bmp_poly(struct bmp *b, const int *xy, int n, u32 argb);          /* points in 1/16 px; even-odd fill */
void bmp_digit(struct bmp *b, int d, int x, int y, int w, int h, int t, u32 argb); /* 7 segments, t = thickness */
/* the sport HUD's calls for one buffer (21B fill colours, 21D polygons, 220 empties) drawn into the canvas, the
   palette index mapped to a colour by pal[16] (0 = leave out); xs16/ys16: scale in 1/16 (16 = 1:1) */
void bmp_from_calls(struct bmp *b, const struct hud_call *c, int n, u16 buf, const u32 *pal, int xs16, int ys16);
/* the pixel format inside the RLE packets (g_bmp_fmt): the Bosch 6WB takes A B G R (NBT_RLE32); the F80 6WA
   (Continental, NBT_RLE16?) takes type 03 and showed RLE32 data as streaks, so the 16-bit forms are tried */
enum { BMPF_ABGR32, BMPF_ARGB4444, BMPF_ARGB4444_LE, BMPF_RGB565, BMPF_RGB565_LE, BMPF_ARGB1555, BMPF_ARGB1555_LE,
       BMPF_ARGB32, BMPF_RGBA32, BMPF_BGRA32, BMPF_BGR24, BMPF_RGB555, BMPF_FJ555, BMPF_N };
extern int g_bmp_fmt;
extern int g_bmp_raw;
/* 1: TGA-style counts as the Fujitsu Jade RLD unit reads them ("Jade" = rle_2, the F80 6WA): a packet byte
   1NNNNNNN = (N+1) copies of one pixel, 0NNNNNNN = (N+1) pixels follow; runs of up to 128 */
extern int g_bmp_tga;
extern int g_bmp_rowsplit;
extern int g_bmp_flaginv;
extern int g_bmp_litonly;
extern int g_bmp_rowpad; /* 1: run-length packets end at each row end */
/* NBT_RLE32 (or the g_bmp_fmt form) into out (cap bytes); the length, or -1 when it does not fit */
int bmp_rle32(const struct bmp *b, u8 *out, int cap);
/* NBT_RLE16 (Conti / Jade, the F80 6WA) byte for byte as the NBT's own navigation makes it; length or -1 */
int bmp_rle16nbt(const struct bmp *b, u8 *out, int cap);
/* the smallest box around the visible pixels (x a multiple of 4) into dst, its place in bx, by; 0: nothing */
int bmp_crop(const struct bmp *src, struct bmp *dst, int *bx, int *by);
/* a test card for a surface: outline, six colour bars, the handle's number big */
void bmp_test_card(struct bmp *b, int w, int h, int handle);

#endif
