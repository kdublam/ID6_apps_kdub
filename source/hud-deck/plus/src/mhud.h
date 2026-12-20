/* SPDX-License-Identifier: MIT */
/* mhud.h — the bitmap HUD in the BMW M style (2026-12-02, from the owner's photo of an M sport display): a rev band
 * rising from 0 on a slant to 2,000 rpm, then flat to 8,000 (ticks at 4/6/8, labels 0 2 4 6 8), white where lit, a
 * yellow stripe 4,000..7,200 and red above while unlit, all red from 7,200 (shift); the gear big in squared digits;
 * the drive mode small in red. And a tyre screen: the car from above, pressure and temperature at each wheel.
 * 250 x 116 for ImageAddBitmap (NBT_RLE16). No floating point. */
#ifndef SL_MHUD_H
#define SL_MHUD_H
#include "bitmap.h"
#define MH_SHIFT 7200
void mh_frame(struct bmp *b, int rpm, char gear, const char *mode);
void mh_f15_frame(struct bmp *b, int rpm, char gear, const char *mode, int night, int rpm_max);
void mh_f15_minimal_frame(struct bmp *b, char gear, const char *mode, int night);
#ifdef F30_HUD_LAYOUT_PREVIEW
void mh_f30_wide_preview(struct bmp *b, int minimal);
int mh_f30_overlay_polygon(int rpm, int *xy);
void mh_f30_overlay_bitmap(struct bmp *b, int rpm, int stage);
#endif
#if defined(F30_HUD_LAYOUT_PREVIEW) || defined(F30_HUD_PLUS_WORKER)
void mh_f30_frame(struct bmp *b, int rpm, char gear, const char *mode, int night, int minimal, int shift_stage, int rpm_max);
void mh_f30_crop_composite(const struct bmp *frame, const struct bmp *background, struct bmp *crop, int *left, int *top);
#endif
#define MH_F15_SHIFT_LIGHT_TOP 18
void mh_f15_shift_light(struct bmp *b, int y, int stage);
/* part 1: all but the lit band; part 2: the lit band only (two layers: 19 static, 20 the band) */
void mh_part(struct bmp *b, int rpm, char gear, const char *mode, int part);
/* pres: bar x 100 (-1 unknown), temp: C (< -100 unknown), FL FR RL RR; warn: bar x 100 under which a tyre is red */
/* the lit band as ONE filled polygon (surface coordinates, 250 x 116) for HUDTerminal AddPolygon: the band is a
   slant (0..2,000 rpm, a convex 5-point shape cut across where the revs end) and a flat bar (2,000..8,000, 52..236 x
   23..29); returns the points (0..8) in xy[2 n]; the revs along the band as fitted to mh_rpm (rms ~13 rpm) */
int mh_band_poly(int rpm, int *xy);
void mh_tyres(struct bmp *b, const int *pres, const int *temp, int warn);
#endif
