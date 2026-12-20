/* SPDX-License-Identifier: MIT */
/* tvhud.h — the HUD picture in the style of Tuan Vu's F-series HUD (approved 2026-12-02): ten slanted rev cells
 * (outlined red when off, filled red when on), the gear in cream, a thin divider and the drive mode in red. Drawn into
 * a 250 x 116 canvas (surface 19/20 of the F80 6WA) for ImageAddBitmap. No division, no floating point. */
#ifndef SL_TVHUD_H
#define SL_TVHUD_H
#include "bitmap.h"
/* lit: 0..10 cells on; gear: '1'..'9', 'N', 'R', 'P', 'D' or '-'; mode: a word of tv_word (SPORT, SPORT+, COMFORT,
   ECO PRO, TRACK, M1, M2) or 0 */
void tv_frame(struct bmp *b, int lit, char gear, const char *mode);
#endif
