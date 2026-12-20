/* SPDX-License-Identifier: MIT */
/* mhud.h — the bitmap HUD in the BMW M style (2026-12-02, from the owner's photo of an M sport display): a rev band
 * rising from 0 on a slant to 2,000 rpm, then flat to 8,000 (ticks at 4/6/8, labels 0 2 4 6 8), white where lit, a
 * yellow stripe 4,000..7,200 and red above while unlit, all red from 7,200 (shift); the gear big in squared digits;
 * the drive mode small in red. And a tyre screen: the car from above, pressure and temperature at each wheel.
 * 250 x 116 for ImageAddBitmap (NBT_RLE16). No floating point. */
#ifndef SL_MHUD_H
#define SL_MHUD_H
#include "bitmap.h"
/* the shift point (rpm): red from here. The iDrive menu's "Shift point", set by the worker; default 6,500 (the test F30
   has an N20, limiter ~7,000: the old fixed 7,200 of the M3 was never reached) */
extern int mh_shift;
#define MH_SHIFT mh_shift
#define MH_SHIFT_DEFAULT 6500
/* the HUD styles (sport-style: m | curve), chosen in the iDrive menu or by chon-giao-dien.bat */
enum { MH_STYLE_M, MH_STYLE_CURVE, MH_STYLE_N };
/* the oil and coolant screen; C, < -99 unknown */
void mh_temps(struct bmp *b, int coolant, int oil);
void mh_curve(struct bmp *b, int rpm, char gear, const char *mode);
void mh_frame(struct bmp *b, int rpm, char gear, const char *mode);
/* part 1: all but the lit band; part 2: the lit band only (two layers: 19 static, 20 the band) */
void mh_part(struct bmp *b, int rpm, char gear, const char *mode, int part);
/* pres: bar x 100 (-1 unknown), temp: C (< -100 unknown), FL FR RL RR; warn: bar x 100 under which a tyre is red */
/* the tyre screen's pressure unit (sport-tyre-unit: bar | psi | kpa); pressures come in bar x 100 (= kPa) */
enum { MH_BAR, MH_PSI, MH_KPA };
extern int mh_tyre_unit;
/* p in bar x 100 (< 0: no reading -> dashes); returns the characters written (0 for dashes) */
int mh_fmt_pres(char *o, int p, int unit);
void mh_tyres(struct bmp *b, const int *pres, const int *temp, int warn);
#endif
