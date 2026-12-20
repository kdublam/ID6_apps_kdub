/* SPDX-License-Identifier: MIT */
#include "tvhud.h"
#include "tvglyphs.h"

#define TV_RED 0xFFFF4637u
#define TV_CREAM 0xFFFFF0C8u
#define TV_LINE 0xFFC8BEAAu /* opaque: NBT_RLE16 keeps only alpha == 255 (bit 15) */

static int streq_(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

static void blit(struct bmp *b, const unsigned char *bits, int w, int h, int x, int y, u32 argb)
{
    int i, j, stride = (w + 7) >> 3;
    for (j = 0; j < h; j++)
        for (i = 0; i < w; i++)
            if (bits[j * stride + (i >> 3)] & (1 << (i & 7))) {
                int X = x + i, Y = y + j;
                if (X >= 0 && Y >= 0 && X < b->w && Y < b->h)
                    b->px[Y * b->w + X] = argb;
            }
}

/* one slanted cell, row by row, every edge on an EVEN column: NBT_RLE16 swaps the pixels in pairs (32-bit words),
   so an edge on an odd column breaks the runs into short literals; even edges keep the picture small (fast to send) */
static void cell(struct bmp *b, int a, int top, int bot, int cw, int sl, int filled)
{
    int y, h = bot - top;
    for (y = top; y < bot; y++) {
        int k = bot - 1 - y, off = 0, x, x0, x1, acc = 0;
        for (x = 0; x < k; x++) /* off = sl * k / h, rounded, without division */
            for (acc += sl; acc >= h; acc -= h)
                off++;
        x0 = (a + off) & ~1;
        x1 = x0 + cw;
        for (x = x0; x < x1; x++) {
            int edge = filled || y < top + 2 || y >= bot - 2 || x < x0 + 2 || x >= x1 - 2;
            if (edge && x >= 0 && x < b->w && y >= 0 && y < b->h)
                b->px[y * b->w + x] = TV_RED;
        }
    }
}

void tv_frame(struct bmp *b, int lit, char gear, const char *mode)
{
    const int x0 = 22, top = 16, bot = 42, sl = 8, gap = 4, cw = 16;
    unsigned k;
    int i;
    bmp_init(b, 250, 116, 0);
    for (i = 0; i < 10; i++)
        cell(b, x0 + i * (cw + gap), top, bot, cw, sl, i < lit);
    for (k = 0; k < sizeof tv_gear / sizeof tv_gear[0]; k++)
        if (tv_gear[k].c == gear) {
            const struct tvglyph *g = &tv_gear[k];
            /* centred on x 96, baseline y 108 */
            int x = 96 - (g->w >> 1);
            blit(b, g->bits, g->w, g->h, x, 108 - g->by, TV_CREAM);
        }
    bmp_rect(b, 124, 62, 127, 105, TV_LINE);
    for (k = 0; mode && k < sizeof tv_word / sizeof tv_word[0]; k++)
        if (streq_(tv_word[k].s, mode)) {
            const struct tvword *w = &tv_word[k];
            blit(b, w->bits, w->w, w->h, 134 - w->bx, 92 - w->by, TV_RED);
        }
}
