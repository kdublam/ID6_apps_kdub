/* SPDX-License-Identifier: MIT */
/* The sport HUD: a BMW-style rev line (thin track slanting up from the bottom left, then flat; it thickens with the revs;
 * ticks every 1,000 rpm with 0/2/4/6; an orange zone from 6,000), a big 7-segment gear, a divider and the drive mode in a
 * 5x7 font, in the HUD's picture buffer (5/6, 126 x 77 on a 6WA cluster). Pure C: it only produces the calls, so the host
 * tests can render them.
 *
 * Geometry is designed in 0.1 px of the 126 x 77 buffer, for the part an F32 6WA HUD shows (jdog-35/nbtevo-hud-shiftlight
 * docs/findings.md), and can be moved / scaled with a box. The drive mode is the cluster's own text (a text handle) by
 * default: a 5x7 font of 2 px strokes only fits short names.
 *
 * Drawing is incremental on the visible buffer, because each call costs ~20 ms of the link (the cluster confirms in ~250
 * ms, pipelined): shapes stack in send order and black (7) covers white (car, 2026-11-19). So
 *   revs up     the thick band from the old to the new level (1-3 shapes)
 *   revs down   a black band over the dropped part, then the thin track there again
 *   gear, mode  a black box over the old one, then the new one
 * and when a buffer holds too many shapes, everything is drawn again into the hidden buffer and the two are switched. */
#ifndef SP_HUD_H
#define SP_HUD_H

#include "hud.h"

#define SP_MAX_CALLS 200
#define SP_RPM_MAX 7000
#define SP_RPM_STEP 125 /* the band moves in steps of this (~1.7 px) */
#define SP_TEXT_MAX 44  /* characters of a text call (5 + 2 x 44 bytes) */

struct sp_hud {
    /* settings */
    int bx, by;      /* the box's top left in the buffer */
    u32 sx, sy;      /* scale, 16.16: box width / 1260, height / 770 */
    u8 white, orange, black;
    /* the calls made so far (sp_reset empties) */
    struct hud_call c[SP_MAX_CALLS];
    int n;
    /* the buffer being drawn on and what we know of it */
    u16 buf;
    int fill[4];  /* fill colour of buffer 5 / 6 / lane 9 / 10, -1 unknown */
    int items[4]; /* shapes in each since its RemoveAll */
    u16 text_h;   /* the mode as the cluster's own text on this handle (2 street, 3 distance, 4 unit); 0: drawn */
    u32 lsx, lsy; /* the lane buffers' scale, 16.16 (the wide rev line is designed on 184 x 17) */
};

/* the layout (for every sp_hud): 5 info (gear + mode only; revs as text), 4 M, 3 segments (10 slanted cells on top, big gear, mode), 2 wide (the rev line straight in the lane layer 9/10, gear and mode filling 5/6),
   1 large (the BMW-style curved rev line, gear and mode in 5/6), 0 classic */
void sp_layout(int large);
int sp_wide(void);
/* the mode is the cluster's text (text_h set): the large layout drops its divider / drawn mode and makes the gear bigger */
void sp_layout_text(int on); /* 2: everything as text (gear + mode on text_h, rpm on 3); the picture only a low rev bar */
/* wide: the rev line into lane buffer buf (RemoveAll first); sp_band then draws on the lane buffer set by sp_target */
void sp_bar_full(struct sp_hud *H, u16 buf, int rpm);
/* box x, y, w, h in buffer pixels; colours (white 6, orange 8 by day / 4 at night, black 7 on the F32) */
void sp_init(struct sp_hud *H, int x, int y, int w, int h, u8 white, u8 orange, u8 black);
void sp_reset(struct sp_hud *H); /* forget the calls made (after sending them) */
void sp_lane_box(struct sp_hud *H, int w, int h); /* the lane buffers' measured size (default 184 x 17) */
void sp_target(struct sp_hud *H, u16 buf);
int sp_items(const struct sp_hud *H, u16 buf);

/* the revs as a text bar of w characters (out: w + 1): '/' lit, '.' not */
void sp_rev_text(char *out, int w, int rpm);
/* rpm rounded to the band's step, 0..SP_RPM_MAX */
int sp_quant(int rpm);
/* Everything into buffer buf (RemoveAll first): track, band up to rpm, ticks, numbers, divider, gear, mode. */
void sp_full(struct sp_hud *H, u16 buf, int rpm, char gear, const char *mode);
/* Incremental changes on buffer buf (as drawn by sp_full) */
void sp_band(struct sp_hud *H, int from_rpm, int to_rpm);
void sp_gear(struct sp_hud *H, char gear);        /* black box over the gear, then the new one ('\0': none) */
void sp_mode(struct sp_hud *H, const char *mode); /* text_h: SetText; else a black box over the mode, then the text */
/* SetText (UTF-16BE, ASCII only) of s on h */
void sp_text(struct hud_call *c, u16 h, const char *s);

/* The tyre screen into buffer buf (RemoveAll first): pres[4] in bar x 100 (-1 unknown), temp[4] in C (< -100 unknown),
   FL FR RL RR; a tyre under warn (bar x 100) in orange */
void sp_tyres(struct sp_hud *H, u16 buf, const int *pres, const int *temp, int warn);
/* A measuring grid in buffer buf (RemoveAll first): outlines, rulers, colour squares 0..15 */
void sp_grid(struct sp_hud *H, u16 buf);

/* The gear to show. raw: driving.gear (1 N, 2 R, 3 P, 4 D, 5.. the gearbox's gear + 4, as the KOMBI shows it; -1 unknown).
   Only when unknown: from speed (km/h) and rpm, the gear whose rpm per km/h (x10, ratios[0..n-1]) is nearest within 12%
   (kept while within 16%). prev: the gear shown now. */
char sp_gear_of(int raw, int rpm, int speed, const int *ratios, int n, char prev);
/* rpm per km/h x 10 (for calibrating the ratios); 0 when not moving */
int sp_ratio(int rpm, int speed);

#endif
