/* SPDX-License-Identifier: MIT */
#include "bitmap.h"

void bmp_init(struct bmp *b, int w, int h, u32 argb)
{
    int i;
    b->w = w < 1 ? 1 : w > BMP_MAX_W ? BMP_MAX_W : w;
    b->h = h < 1 ? 1 : h > BMP_MAX_H ? BMP_MAX_H : h;
    for (i = 0; i < b->w * b->h; i++)
        b->px[i] = argb;
}

void bmp_rect(struct bmp *b, int x0, int y0, int x1, int y1, u32 argb)
{
    int x, y;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > b->w) x1 = b->w;
    if (y1 > b->h) y1 = b->h;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++)
            b->px[y * b->w + x] = argb;
}

/* even-odd scanline fill, sampled at pixel centres; coordinates in 1/16 px */
void bmp_poly(struct bmp *b, const int *xy, int n, u32 argb)
{
    int y, i, j, k, xs[32], miny = 1 << 30, maxy = -(1 << 30);
    if (n < 3 || n > 32)
        return;
    for (i = 0; i < n; i++) {
        if (xy[2 * i + 1] < miny) miny = xy[2 * i + 1];
        if (xy[2 * i + 1] > maxy) maxy = xy[2 * i + 1];
    }
    miny >>= 4;
    maxy = (maxy >> 4) + 1;
    if (miny < 0) miny = 0;
    if (maxy > b->h) maxy = b->h;
    for (y = miny; y < maxy; y++) {
        int sy = y * 16 + 8, nx = 0;
        for (i = 0, j = n - 1; i < n; j = i++) {
            int y0 = xy[2 * j + 1], y1 = xy[2 * i + 1], x0 = xy[2 * j], x1 = xy[2 * i];
            if ((y0 <= sy && y1 > sy) || (y1 <= sy && y0 > sy)) {
                if (nx < 32)
                    xs[nx++] = x0 + sl_sdiv((sy - y0) * (x1 - x0), y1 - y0);
            }
        }
        for (i = 1; i < nx; i++) /* insertion sort */
            for (k = i; k > 0 && xs[k - 1] > xs[k]; k--) {
                int t = xs[k];
                xs[k] = xs[k - 1];
                xs[k - 1] = t;
            }
        for (i = 0; i + 1 < nx; i += 2) {
            int a = (xs[i] + 8) >> 4, c = (xs[i + 1] + 8) >> 4;
            if (a < 0) a = 0;
            if (c > b->w) c = b->w;
            for (k = a; k < c; k++)
                b->px[y * b->w + k] = argb;
        }
    }
}

/* segments a b c d e f g */
static const u8 k_seg[10] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };

void bmp_digit(struct bmp *b, int d, int x, int y, int w, int h, int t, u32 argb)
{
    u8 s = d >= 0 && d <= 9 ? k_seg[d] : 0;
    int m = y + (h >> 1);
    if (s & 0x01) bmp_rect(b, x, y, x + w, y + t, argb);
    if (s & 0x02) bmp_rect(b, x + w - t, y, x + w, m + (t >> 1), argb);
    if (s & 0x04) bmp_rect(b, x + w - t, m - (t >> 1), x + w, y + h, argb);
    if (s & 0x08) bmp_rect(b, x, y + h - t, x + w, y + h, argb);
    if (s & 0x10) bmp_rect(b, x, m - (t >> 1), x + t, y + h, argb);
    if (s & 0x20) bmp_rect(b, x, y, x + t, m + (t >> 1), argb);
    if (s & 0x40) bmp_rect(b, x, m - (t >> 1), x + w, m - (t >> 1) + t, argb);
}

void bmp_from_calls(struct bmp *b, const struct hud_call *c, int n, u16 buf, const u32 *pal, int xs16, int ys16)
{
    int i, fill = 6;
    for (i = 0; i < n; i++) {
        const u8 *p = c[i].p;
        u16 h;
        if (c[i].n < 2)
            continue;
        h = (u16)(p[0] << 8 | p[1]);
        if (h != buf)
            continue;
        if (c[i].fkt == HUD_SET_FILL_COLOR && c[i].n >= 3) {
            fill = p[2];
        } else if (c[i].fkt == HUD_REMOVE_ALL) {
            bmp_init(b, b->w, b->h, 0);
        } else if (c[i].fkt == HUD_ADD_POLYGON && c[i].n >= 6) {
            int k = p[5], j, xy[32];
            if (k > 16 || 6 + 4 * k > c[i].n || !pal[fill & 15])
                continue;
            for (j = 0; j < k; j++) {
                int x = (short)(p[6 + 4 * j] << 8 | p[7 + 4 * j]), y = (short)(p[8 + 4 * j] << 8 | p[9 + 4 * j]);
                xy[2 * j] = x * xs16;
                xy[2 * j + 1] = y * ys16;
            }
            bmp_poly(b, xy, k, pal[fill & 15]);
        }
    }
}

int g_bmp_fmt; /* BMPF_*: the pixel format inside the RLE packets */

static int put(u8 *out, int cap, int at, u32 argb)
{
    u32 a = argb >> 24, r = (argb >> 16) & 0xFF, g = (argb >> 8) & 0xFF, bl = argb & 0xFF, v;
    int f = g_bmp_fmt;
    if (f >= BMPF_ARGB4444 && f <= BMPF_ARGB1555_LE) { /* 16-bit pixels (NBT_RLE16, the Continental clusters) */
        if (at + 2 > cap)
            return -1;
        if (f <= BMPF_ARGB4444_LE)
            v = (a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | bl >> 4;
        else if (f <= BMPF_RGB565_LE)
            v = a ? ((r >> 3) << 11 | (g >> 2) << 5 | bl >> 3) : 0;
        else
            v = (a >= 0x80 ? 0x8000u : 0) | (r >> 3) << 10 | (g >> 3) << 5 | bl >> 3;
        if (f == BMPF_ARGB4444 || f == BMPF_RGB565 || f == BMPF_ARGB1555) {
            out[at] = (u8)(v >> 8);
            out[at + 1] = (u8)v;
        } else {
            out[at] = (u8)v;
            out[at + 1] = (u8)(v >> 8);
        }
        return at + 2;
    }
    if (f == BMPF_FJ555) { /* Fujitsu GDC (Jasmine/Jade) 16 bpp: R[15:11] G[10:6] B[4:0], bit 5 unused, big-endian */
        if (at + 2 > cap)
            return -1;
        v = a ? ((r >> 3) << 11 | (g >> 3) << 6 | bl >> 3) : 0;
        out[at] = (u8)(v >> 8);
        out[at + 1] = (u8)v;
        return at + 2;
    }
    if (f == BMPF_RGB555) { /* the F80 6WA (Jade, rle_2): 0RRRRRGG GGGBBBBB big-endian, bit 15 not alpha (2026-12-02) */
        if (at + 2 > cap)
            return -1;
        v = a ? ((r >> 3) << 10 | (g >> 3) << 5 | bl >> 3) : 0;
        out[at] = (u8)(v >> 8);
        out[at + 1] = (u8)v;
        return at + 2;
    }
    if (f == BMPF_BGR24) { /* TGA 24-bit: B G R */
        if (at + 3 > cap)
            return -1;
        out[at] = (u8)bl; out[at + 1] = (u8)g; out[at + 2] = (u8)r;
        return at + 3;
    }
    if (at + 4 > cap)
        return -1;
    if (f == BMPF_ARGB32) {
        out[at] = (u8)a; out[at + 1] = (u8)r; out[at + 2] = (u8)g; out[at + 3] = (u8)bl;
    } else if (f == BMPF_RGBA32) {
        out[at] = (u8)r; out[at + 1] = (u8)g; out[at + 2] = (u8)bl; out[at + 3] = (u8)a;
    } else if (f == BMPF_BGRA32) {
        out[at] = (u8)bl; out[at + 1] = (u8)g; out[at + 2] = (u8)r; out[at + 3] = (u8)a;
    } else { /* A B G R (NBT_RLE32, the Bosch clusters) */
        out[at] = (u8)a; out[at + 1] = (u8)bl; out[at + 2] = (u8)g; out[at + 3] = (u8)r;
    }
    return at + 4;
}

int g_bmp_tga;
int g_bmp_rowsplit;
int g_bmp_flaginv;
int g_bmp_litonly;
int g_bmp_rowpad; /* 2, 4 or 8: zeros after each row to a multiple of that many bytes (0: none) */ /* 1: literals only, no runs */ /* 1: bit 7 marks literals, clear marks runs (the 6WA's own icons, 000025A8) */
int g_bmp_raw; /* 1: no packets, the pixels one after another (type 03 = uncompressed? 250 x 116 x 2 = 58000 fits
                  the 60000-byte stream the NBT declares for C05) */

int bmp_rle32(const struct bmp *b, u8 *out, int cap)
{
    int total = b->w * b->h, i = 0, at = 0, col = 0;
    if (g_bmp_raw) {
        for (i = 0; i < total; i++)
            if ((at = put(out, cap, at, b->px[i])) < 0)
                return -1;
        return at;
    }
    while (i < total) {
        int run = 1, mx = g_bmp_tga ? 128 : 127;
        if (g_bmp_rowsplit && b->w > 0) { /* no packet across a row end */
            int left = b->w - col;
            if (mx > left)
                mx = left;
        }
        while (i + run < total && run < mx && b->px[i + run] == b->px[i])
            run++;
        if (run >= 2 && !g_bmp_litonly) {
            if (at + 1 > cap)
                return -1;
            out[at++] = (u8)((g_bmp_flaginv ? 0 : 0x80) | (run - g_bmp_tga));
            if ((at = put(out, cap, at, b->px[i])) < 0)
                return -1;
            i += run;
            for (col += run; b->w > 0 && col >= b->w;)
                col -= b->w;
            if (g_bmp_rowpad > 1 && col == 0)
                while (at & (g_bmp_rowpad - 1)) {
                    if (at + 1 > cap)
                        return -1;
                    out[at++] = 0;
                }
        } else { /* literals up to the next run of 2 */
            int lit = 0, j;
            while (i + lit < total && lit < mx &&
                   (g_bmp_litonly || !(i + lit + 1 < total && b->px[i + lit + 1] == b->px[i + lit])))
                lit++;
            if (!lit)
                lit = 1;
            if (at + 1 > cap)
                return -1;
            out[at++] = (u8)((g_bmp_flaginv ? 0x80 : 0) | (lit - g_bmp_tga));
            for (j = 0; j < lit; j++)
                if ((at = put(out, cap, at, b->px[i + j])) < 0)
                    return -1;
            i += lit;
            for (col += lit; b->w > 0 && col >= b->w;)
                col -= b->w;
            if (g_bmp_rowpad > 1 && col == 0)
                while (at & (g_bmp_rowpad - 1)) {
                    if (at + 1 > cap)
                        return -1;
                    out[at++] = 0;
                }
        }
    }
    do { /* zeros to a multiple of 8, at least one */
        if (at + 1 > cap)
            return -1;
        out[at++] = 0;
    } while (at & 7);
    return at;
}

void bmp_test_card(struct bmp *b, int w, int h, int handle)
{
    static const u32 bars[6] = { 0xFFFF2020, 0xFF20FF20, 0xFF2060FF, 0xFFFFFF20, 0xFF20FFFF, 0xFFFF20FF };
    int i, bw, t = h > 40 ? 3 : 1, dh, dw;
    bmp_init(b, w, h, 0);
    bmp_rect(b, 0, 0, b->w, t, 0xFFFFFFFF);
    bmp_rect(b, 0, b->h - t, b->w, b->h, 0xFFFFFFFF);
    bmp_rect(b, 0, 0, t, b->h, 0xFFFFFFFF);
    bmp_rect(b, b->w - t, 0, b->w, b->h, 0xFFFFFFFF);
    bw = sl_udiv((u32)(b->w - 2 * t), 6);
    for (i = 0; i < 6; i++)
        bmp_rect(b, t + i * bw, t + 1, t + (i + 1) * bw, t + 1 + (b->h >> 2), bars[i]);
    dh = b->h - (b->h >> 2) - 3 * t - 2;
    dw = dh >> 1;
    if (dh > 6) {
        int x = (b->w >> 1) - dw - 2;
        u32 tens = sl_udiv((u32)handle, 10), ones = (u32)handle - tens * 10;
        tens -= sl_udiv(tens, 10) * 10;
        bmp_digit(b, (int)tens, x, b->h - dh - t - 1, dw, dh, dh > 30 ? 4 : 2, 0xFFFF8A1F);
        bmp_digit(b, (int)ones, x + dw + 4, b->h - dh - t - 1, dw, dh, dh > 30 ? 4 : 2, 0xFFFF8A1F);
    }
}

/* NBT_RLE16 exactly as the NBT EVO's own navigation does it for Continental clusters (NavigationFully N18092I,
   CRLE16Compressor, created for "NBT_RLE16"; read from the ARM code 0x8a1238 / 0x8a1b80 / 0x8a1d9c / 0x8a1350):
   1. each pixel to 16 bits: bit 15 = (alpha == 255), then 5 bits each of R G B ("gv_argb1555_rle");
      each row padded with copies of its last pixel to a stride of w*2 bytes rounded up to 8 (0x8a2a90);
   2. that buffer (little-endian halfwords) byte-swapped in 32-bit words;
   3. run-length over its halfwords, rows not split: [0x80 | (n-1)][lo][hi] = run of n = 2..128,
      [n-1][n x lo hi] = n = 1..128 literals, a literal stopping before two equal halfwords;
   4. zeros to a multiple of 4 bytes, then the whole stream byte-swapped in 32-bit words. */
static u16 s_h16[(BMP_MAX_W + 3) * BMP_MAX_H + 4];

int bmp_rle16nbt(const struct bmp *b, u8 *out, int cap)
{
    int sw = (b->w + 3) & ~3, n = 0, i, at = 0, x, y;
    const u32 *row = b->px;
    for (y = 0; y < b->h; y++, row += b->w) {
        u16 v = 0;
        for (x = 0; x < sw; x++) {
            if (x < b->w) {
                u32 p = row[x];
                v = (u16)(((p >> 24) == 0xFF ? 0x8000u : 0) | ((p >> 19) & 0x1F) << 10 | ((p >> 11) & 0x1F) << 5 |
                          ((p >> 3) & 0x1F));
            }
            s_h16[n++] = v;
        }
    }
    /* 32-bit byte swap of the little-endian buffer, read back as little-endian halfwords:
       halfword 2k = bswap16(pixel 2k+1), halfword 2k+1 = bswap16(pixel 2k) */
    for (i = 0; i + 1 < n; i += 2) {
        u16 a = s_h16[i], c = s_h16[i + 1];
        s_h16[i] = (u16)(c >> 8 | c << 8);
        s_h16[i + 1] = (u16)(a >> 8 | a << 8);
    }
    for (i = 0; i < n;) {
        u16 v = s_h16[i];
        int k = 1;
        while (k < 128 && i + k < n && s_h16[i + k] == v)
            k++;
        if (k > 1) {
            if (at + 3 > cap)
                return -1;
            out[at++] = (u8)(0x80 | (k - 1));
            out[at++] = (u8)v;
            out[at++] = (u8)(v >> 8);
        } else {
            int j;
            while (k < 128 && i + k < n) {
                if (i + k < n - 1 && s_h16[i + k] == s_h16[i + k + 1])
                    break;
                k++;
            }
            if (at + 1 + 2 * k > cap)
                return -1;
            out[at++] = (u8)(k - 1);
            for (j = 0; j < k; j++) {
                out[at++] = (u8)s_h16[i + j];
                out[at++] = (u8)(s_h16[i + j] >> 8);
            }
        }
        i += k;
    }
    while (at & 3) {
        if (at >= cap)
            return -1;
        out[at++] = 0;
    }
    for (i = 0; i < at; i += 4) {
        u8 t = out[i];
        out[i] = out[i + 3];
        out[i + 3] = t;
        t = out[i + 1];
        out[i + 1] = out[i + 2];
        out[i + 2] = t;
    }
    return at;
}

/* the smallest box (x a multiple of 4) around the non-transparent pixels of src, copied into dst; 0 when empty */
int bmp_crop(const struct bmp *src, struct bmp *dst, int *bx, int *by)
{
    int x, y, x0 = src->w, y0 = src->h, x1 = -1, y1 = -1;
    for (y = 0; y < src->h; y++)
        for (x = 0; x < src->w; x++)
            if (src->px[y * src->w + x] >> 24) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
    if (x1 < 0)
        return 0;
    x0 &= ~3;
    dst->w = x1 + 1 - x0;
    dst->h = y1 + 1 - y0;
    for (y = 0; y < dst->h; y++)
        for (x = 0; x < dst->w; x++)
            dst->px[y * dst->w + x] = src->px[(y + y0) * src->w + x + x0];
    *bx = x0;
    *by = y0;
    return 1;
}
