/* SPDX-License-Identifier: MIT */
#include "sporthud.h"

/* ---- design (0.1 px of the 126 x 77 picture buffer; the box scales it, default 1:1) ----------------------------------
 * Laid out for what an F32 6WA HUD shows of the buffer (jdog-35 findings): x ~14..96 at the top, to ~108 lower down,
 * y 0..~64, the left edge fading; strokes of 2 px are faint by day, so nothing thinner than 2.5 px. Drawing is clipped
 * to the buffer, so "bigger" means using more of it: the large layout drops the 2/4/6 numbers, puts a thicker band on
 * the very top row and makes the gear nearly twice the size. */
struct sp_layout {
    int p0x, p0y, p1x; /* the slant: from (p0x, p0y) at 0 rpm up to x p1x on the band's bottom edge at 2,000 rpm */
    int yt, bh, th;    /* thick band yt..yt+bh; thin track the bottom th of it */
    int xe;            /* the flat part ends here (7,000 rpm) */
    int tick_w, tick_h; /* ticks under the line: half width, height */
    int numbers;       /* the small 2 / 4 / 6 */
    int gx0, gx1, gy0, gy1, gt; /* the gear: a 7-segment digit, segments gt thick */
    int dvx0, dvx1;    /* the divider */
    int mx, mpx;       /* the mode text when drawn (mpx a font pixel; large: a 3x5 font so full names fit) */
    int curve;         /* the rev line as an outlined band with a rounded corner (k_cx / k_cy below), like BMW's */
    int wide;          /* the rev line straight, in the lane layer (sp_bar_full); 5/6 only the gear and the mode */
    int seg;           /* the rev line as 10 slanted cells (outlined, filled with the revs), like the M / G-series sport HUD */
};
static const struct sp_layout k_classic = { 160, 330, 260, 20, 60, 25, 940, 18, 30, 1,
                                            300, 460, 250, 600, 55, 490, 515, 545, 20, 0, 0, 0 };
static const struct sp_layout k_large = { 140, 280, 210, 0, 70, 30, 960, 25, 35, 0,
                                          260, 500, 250, 630, 65, 540, 565, 595, 20, 1, 0, 0 };
static const struct sp_layout k_wide = { 140, 280, 210, 0, 70, 30, 960, 25, 35, 0,
                                         80, 440, 60, 710, 90, 500, 525, 570, 22, 1, 1, 0 };
/* large with the mode as the cluster's own big text (text_h): no divider / mode here, a bigger gear right of the slant */
static const struct sp_layout k_large_t = { 140, 280, 210, 0, 70, 30, 960, 25, 35, 0,
                                            400, 700, 245, 665, 80, 760, 760, 800, 20, 1, 0, 0 };
/* M (F90 M5 style): a straight thick rev bar across the top with ticks, a big gear under it, a divider and the mode */
static const struct sp_layout k_m = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                      270, 540, 285, 650, 80, 575, 600, 640, 20, 0, 0, 0 };
/* M with the mode as the cluster's text: no divider / drawn mode, the gear bigger and centred under the bar */
static const struct sp_layout k_m_t = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                        360, 690, 265, 740, 85, 760, 760, 800, 20, 0, 0, 0 };
/* info: the picture holds only the gear and the mode (the revs are a text bar in the cluster's line above km/h) */
static const struct sp_layout k_info = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                         140, 470, 60, 720, 90, 520, 548, 590, 21, 0, 0, 0 };
/* photo: the curved line across the whole buffer, a big gear, a thin divider and the mode (as the car photo) */
static const struct sp_layout k_photo = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                          455, 665, 290, 690, 65, 900, 900, 0, 20, 1, 0, 0 };
/* segments: a row of 10 slanted cells on top, a big gear under its left part, a divider and the mode */
static const struct sp_layout k_seg = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                        170, 410, 240, 650, 65, 455, 480, 520, 20, 0, 0, 1 };

/* The large layout's rev line: the band's bottom edge as a polyline (0.1 px) and the rpm at each point: a slant from
 * the lower left, a rounded corner (a quadratic curve, 6 pieces) and the flat top part; 0 rpm at the start, 2,000 at the
 * end of the corner, 7,000 at the right end (by length along the line). The band is CBH thick (straight up from the
 * edge), drawn as an outline CW wide: the outer band in white (orange from 6,000), the inside black; the revs fill the
 * inside, so they never touch the outline. */
#define CN 9
/* the four edges of the band (outer bottom, inner bottom, inner top, outer top), offset at right angles from the line
   (mitred at the joints): made by the generator in tools/ (curve.py) */
static const int k_curve_px[4][CN] = {
    { 160, 215, 230, 244, 258, 272, 286, 300, 960 },
    { 143, 198, 213, 228, 244, 260, 279, 298, 960 },
    { 111, 166, 182, 198, 216, 237, 264, 294, 960 },
    { 94, 150, 165, 182, 201, 224, 256, 292, 960 } };
static const int k_curve_py[4][CN] = {
    { 370, 220, 183, 153, 130, 113, 103, 100, 100 },
    { 364, 214, 176, 145, 119, 100, 87, 82, 82 },
    { 352, 201, 162, 128, 99, 75, 55, 48, 48 },
    { 346, 195, 155, 120, 89, 62, 39, 30, 30 } };
static const int k_curve_cr[CN] = { 0, 1021, 1273, 1486, 1661, 1800, 1910, 2000, 7000 };
/* the wide layout's rev line: straight, in the lane layer (9/10, 184 x 17 per NBT-AAD's measurement), x 2..182, the
   band y 2..15 px (outline 1.8 px); the same 9 points so the same code draws it */
static const int k_flat_px[4][CN] = { { 20, 245, 470, 695, 920, 1145, 1370, 1595, 1820 },
                                      { 20, 245, 470, 695, 920, 1145, 1370, 1595, 1820 },
                                      { 20, 245, 470, 695, 920, 1145, 1370, 1595, 1820 },
                                      { 20, 245, 470, 695, 920, 1145, 1370, 1595, 1820 } };
static const int k_flat_py[4][CN] = { { 150, 150, 150, 150, 150, 150, 150, 150, 150 },
                                      { 132, 132, 132, 132, 132, 132, 132, 132, 132 },
                                      { 38, 38, 38, 38, 38, 38, 38, 38, 38 },
                                      { 20, 20, 20, 20, 20, 20, 20, 20, 20 } };
static const int k_flat_cr[CN] = { 0, 875, 1750, 2625, 3500, 4375, 5250, 6125, 7000 };
/* the photo layout (BMW-style, from the car photo of 2026-12-01): the line starts low at the left edge next to km/h,
   rises to the top within a quarter of the width and runs flat to the right edge (tools/curve.py: A 80,420 B 190,220
   C 330,105 D 1250,105 Q 250,105). Meant for the whole 176-px-wide buffer, 70 px high (the box): the drawing is
   placed as in a photo of another F30 (2026-12-01): from km/h to the right edge, gear bottom at the km/h line */
/* fitted to the part of the 120 x 72 picture the F30's HUD shows: a trapezoid, about x 16..90 px at the top and 2..100 px
   at the bottom (car photo of a filled picture, 2026-12-01; jdog-35 measured the same shape on an F32) */
static const int k_photo_px[4][CN] = {
    { 140, 222, 249, 276, 306, 336, 367, 400, 924 },
    { 123, 206, 233, 262, 293, 326, 362, 399, 924 },
    { 92, 175, 203, 234, 269, 308, 352, 396, 924 },
    { 76, 158, 187, 219, 256, 298, 346, 395, 924 } };
static const int k_photo_py[4][CN] = {
    { 492, 299, 244, 198, 163, 138, 123, 118, 118 },
    { 485, 292, 235, 188, 150, 123, 106, 100, 100 },
    { 472, 278, 219, 168, 126, 94, 73, 66, 66 },
    { 465, 270, 210, 158, 114, 79, 55, 48, 48 } };
static const int k_photo_cr[CN] = { 0, 879, 1136, 1359, 1550, 1715, 1861, 2000, 7000 };
static const int (*k_px)[CN] = k_curve_px, (*k_py)[CN] = k_curve_py, *k_cr = k_curve_cr;
#define CBH 70
#define CW 18
#define CCAP 60 /* rpm of the outline's end caps */
static const struct sp_layout *g_L = &k_large;

#define P0X (g_L->p0x)
#define P0Y (g_L->p0y)
#define P1X (g_L->p1x)
#define YT (g_L->yt)
#define BH (g_L->bh)
#define YB (YT + BH)
#define TH (g_L->th)
#define XE (g_L->xe)
#define RED_RPM 6000
#define GX0 (g_L->gx0)
#define GX1 (g_L->gx1)
#define GY0 (g_L->gy0)
#define GY1 (g_L->gy1)
#define GT (g_L->gt)
#define GM ((GY0 + GY1) / 2)
#define GW (GX1 - GX0)
#define GH (GY1 - GY0)
#define DVX0 (g_L->dvx0)
#define DVX1 (g_L->dvx1)
#define MX (g_L->mx)
#define MPX (g_L->mpx)
#define BIG (g_L != &k_classic) /* the 3x5 mode font, the big gear's mask */
#define MY (BIG ? GM - 5 * MPX / 2 : GM - 70)
#define SMALL_PX 20

static int g_text_mode, g_lowbar, g_gear_text;
#define LOWBAR (g_lowbar || g_L == &k_m || g_L == &k_m_t)
void sp_layout_text(int on)
{
    g_text_mode = on;
    g_lowbar = on == 2;
    g_gear_text = on == 2;
    if (g_L == &k_large || g_L == &k_large_t)
        g_L = on ? &k_large_t : &k_large;
    if (g_L == &k_m || g_L == &k_m_t)
        g_L = on ? &k_m_t : &k_m;
}
void sp_layout(int large)
{
    g_L = large == 6 ? &k_photo : large == 5 ? &k_info : large == 4 ? (g_text_mode ? &k_m_t : &k_m) : large == 3 ? &k_seg : large == 2 ? &k_wide : large ? (g_text_mode ? &k_large_t : &k_large) : &k_classic;
    k_px = g_L->wide ? k_flat_px : g_L == &k_photo ? k_photo_px : k_curve_px;
    k_py = g_L->wide ? k_flat_py : g_L == &k_photo ? k_photo_py : k_curve_py;
    k_cr = g_L->wide ? k_flat_cr : g_L == &k_photo ? k_photo_cr : k_curve_cr;
}
int sp_wide(void) { return g_L->wide; }

/* ---- calls ---------------------------------------------------------------------------------------------------------- */

static int slot(u16 buf) { return buf == HUD_BUF_B ? 1 : buf == HUD_LANE_A ? 2 : buf == HUD_LANE_B ? 3 : 0; }

static struct hud_call *next(struct sp_hud *H)
{
    if (H->n >= SP_MAX_CALLS)
        H->n = SP_MAX_CALLS - 1; /* never past the end (the tests check that it is never reached) */
    return &H->c[H->n++];
}

static void be16(u8 *o, int v)
{
    o[0] = (u8)((u32)v >> 8);
    o[1] = (u8)v;
}

static void colour(struct sp_hud *H, u8 col)
{
    int s = slot(H->buf);
    if (H->fill[s] == col)
        return;
    H->fill[s] = col;
    hud_fill(next(H), H->buf, col);
}

static int lane(const struct sp_hud *H) { return H->buf == HUD_LANE_A || H->buf == HUD_LANE_B; }
static int scx(const struct sp_hud *H, int x)
{
    return (lane(H) ? 0 : H->bx) + (int)(((u32)(x < 0 ? 0 : x) * (lane(H) ? H->lsx : H->sx)) >> 16);
}
static int scy(const struct sp_hud *H, int y)
{
    return (lane(H) ? 0 : H->by) + (int)(((u32)(y < 0 ? 0 : y) * (lane(H) ? H->lsy : H->sy)) >> 16);
}

void sp_lane_box(struct sp_hud *H, int w, int h)
{
    H->lsx = sl_udiv((u32)w << 16, 1840u);
    H->lsy = sl_udiv((u32)h << 16, 170u);
}

/* a filled polygon of k design points (x0, y0, x1, y1, ...), 3..10 */
static void poly(struct sp_hud *H, const int *p, int k)
{
    struct hud_call *c;
    int i;
    if (k < 3 || k > 10)
        return;
    c = next(H);
    c->fkt = HUD_ADD_POLYGON;
    be16(c->p, H->buf);
    be16(c->p + 2, H->items[slot(H->buf)] & 0x7fff);
    c->p[4] = 3; /* filled */
    c->p[5] = (u8)k;
    for (i = 0; i < k; i++) {
        be16(c->p + 6 + 4 * i, scx(H, p[2 * i]));
        be16(c->p + 8 + 4 * i, scy(H, p[2 * i + 1]));
    }
    c->n = (u8)(6 + 4 * k);
    H->items[slot(H->buf)]++;
}

static void rect(struct sp_hud *H, int x0, int y0, int x1, int y1)
{
    const int p[8] = { x0, y0, x1, y0, x1, y1, x0, y1 };
    poly(H, p, 4);
}

void sp_init(struct sp_hud *H, int x, int y, int w, int h, u8 white, u8 orange, u8 black)
{
    H->bx = x;
    H->by = y;
    H->sx = sl_udiv((u32)w << 16, 1260u);
    H->sy = sl_udiv((u32)h << 16, 770u);
    H->white = white;
    H->orange = orange;
    H->black = black;
    H->n = 0;
    H->buf = HUD_BUF_A;
    H->fill[0] = H->fill[1] = H->fill[2] = H->fill[3] = -1;
    H->items[0] = H->items[1] = H->items[2] = H->items[3] = 0;
    H->text_h = 0;
    sp_lane_box(H, 184, 17);
}

void sp_reset(struct sp_hud *H) { H->n = 0; }

void sp_text(struct hud_call *c, u16 h, const char *s)
{
    int k = 0;
    c->fkt = HUD_SET_TEXT;
    be16(c->p, h);
    c->p[2] = 0; /* UTF-16BE */
    for (; *s && k < SP_TEXT_MAX; s++, k++) {
        c->p[3 + 2 * k] = 0;
        c->p[4 + 2 * k] = (u8)(*s >= 0x20 && *s < 0x7f ? *s : ' ');
    }
    c->p[3 + 2 * k] = 0;
    c->p[4 + 2 * k] = 0;
    c->n = (u8)(5 + 2 * k);
}
void sp_target(struct sp_hud *H, u16 buf) { H->buf = buf; }
int sp_items(const struct sp_hud *H, u16 buf) { return H->items[slot(buf)]; }

/* the revs as text: n of w characters lit ('/'), the rest dots; rpm 1,000..7,000 over the width */
void sp_rev_text(char *out, int w, int rpm)
{
    int n = 0, i;
    if (rpm > 1000)
        n = (int)sl_udiv((u32)(rpm - 1000) * (u32)w + 3000u, 6000u);
    if (n > w)
        n = w;
    for (i = 0; i < w; i++)
        out[i] = i < n ? '/' : '.';
    out[w] = 0;
}

int sp_quant(int rpm)
{
    if (rpm <= 0)
        return 0;
    if (rpm >= SP_RPM_MAX)
        return SP_RPM_MAX;
    return (int)sl_udiv((u32)rpm + SP_RPM_STEP / 2, SP_RPM_STEP) * SP_RPM_STEP;
}

/* ---- the rev line --------------------------------------------------------------------------------------------------- */

/* the point on the band's bottom edge at r (0..2,000 rpm: the slant) */
static void slant_at(int r, int *x, int *y)
{
    *x = P0X + (int)sl_udiv((u32)(P1X - P0X) * (u32)r, 2000u);
    *y = P0Y - (int)sl_udiv((u32)(P0Y - YB) * (u32)r, 2000u);
}
static int flat_at(int r) { return P1X + (int)sl_udiv((u32)(XE - P1X) * (u32)(r - 2000), 5000u); }

enum { BAND_LIT, BAND_TRACK, BAND_BLACK };

/* the band between a and b rpm (a < b), t thick (BH or TH), bottom on the line: the slant part, the flat part up to the
   orange zone, the orange zone */
static void band(struct sp_hud *H, int a, int b, int t, int how)
{
    if (a < 0)
        a = 0;
    if (b > SP_RPM_MAX)
        b = SP_RPM_MAX;
    if (a >= b)
        return;
    if (a < 2000) {
        int e = b < 2000 ? b : 2000, x0, y0, x1, y1;
        slant_at(a, &x0, &y0);
        slant_at(e, &x1, &y1);
        {
            /* a mask reaches 1 px further up and 0.5 px down, so no rounding sliver of the old band stays */
            int up = how == BAND_BLACK ? t + 10 : t, dn = how == BAND_BLACK ? 5 : 0;
            const int p[8] = { x0, y0 + dn, x1, y1 + dn, x1, y1 - up, x0, y0 - up };
            colour(H, how == BAND_BLACK ? H->black : H->white);
            poly(H, p, 4);
        }
    }
    if (b > 2000 && a < RED_RPM) {
        int s = a > 2000 ? a : 2000, e = b < RED_RPM ? b : RED_RPM;
        colour(H, how == BAND_BLACK ? H->black : H->white);
        rect(H, flat_at(s), YB - t - (how == BAND_BLACK ? 10 : 0), flat_at(e), YB + (how == BAND_BLACK ? 5 : 0));
    }
    if (b > RED_RPM) {
        int s = a > RED_RPM ? a : RED_RPM;
        colour(H, how == BAND_BLACK ? H->black : H->orange);
        rect(H, flat_at(s), YB - t - (how == BAND_BLACK ? 10 : 0), flat_at(b), YB + (how == BAND_BLACK ? 5 : 0));
    }
}

static void small(struct sp_hud *H, char ch, int x, int y);

/* the point of edge lv (0 outer bottom .. 3 outer top) at r rpm */
static void curve_lv(int lv, int r, int *x, int *y)
{
    const int *k_cx = k_px[lv], *k_cy = k_py[lv];
    int i = 0;
    if (r <= 0) {
        *x = k_cx[0];
        *y = k_cy[0];
        return;
    }
    while (i < CN - 2 && r > k_cr[i + 1])
        i++;
    {
        u32 span = (u32)(k_cr[i + 1] - k_cr[i]), d = (u32)(r - k_cr[i]);
        if (d > span)
            d = span;
        *x = k_cx[i] + (k_cx[i + 1] >= k_cx[i] ? (int)sl_udiv((u32)(k_cx[i + 1] - k_cx[i]) * d, span)
                                               : -(int)sl_udiv((u32)(k_cx[i] - k_cx[i + 1]) * d, span));
        *y = k_cy[i] + (k_cy[i + 1] >= k_cy[i] ? (int)sl_udiv((u32)(k_cy[i + 1] - k_cy[i]) * d, span)
                                               : -(int)sl_udiv((u32)(k_cy[i] - k_cy[i + 1]) * d, span));
    }
}

/* the band from a to b rpm, one quad per piece of the line: outer (the whole thickness) or inner (inside the outline) */
static void curve_at(int r, int *x, int *y) { curve_lv(3, r, x, y); }

static void cband(struct sp_hud *H, int a, int b, int inner)
{
    int i, lo = inner ? 1 : 0, hi = inner ? 2 : 3;
    if (a < 0)
        a = 0;
    if (b > SP_RPM_MAX)
        b = SP_RPM_MAX;
    for (i = 0; i < CN - 1 && a < b; i++) {
        int s = a > k_cr[i] ? a : k_cr[i], e = b < k_cr[i + 1] ? b : k_cr[i + 1], x0, y0, x1, y1, x2, y2, x3, y3;
        if (s >= e)
            continue;
        curve_lv(lo, s, &x0, &y0);
        curve_lv(lo, e, &x1, &y1);
        curve_lv(hi, e, &x2, &y2);
        curve_lv(hi, s, &x3, &y3);
        {
            const int p[8] = { x0, y0, x1, y1, x2, y2, x3, y3 };
            poly(H, p, 4);
        }
    }
}

/* the revs inside the outline, from a to b (a < b): white, orange from 6,000; or black (going down) */
static void cfill(struct sp_hud *H, int a, int b, int black)
{
    if (a < CCAP)
        a = CCAP;
    if (b > SP_RPM_MAX - CCAP)
        b = SP_RPM_MAX - CCAP;
    if (a >= b)
        return;
    if (black) {
        colour(H, H->black);
        cband(H, a, b, 1);
        return;
    }
    if (a < RED_RPM) {
        colour(H, H->white);
        cband(H, a, b < RED_RPM ? b : RED_RPM, 1);
    }
    if (b > RED_RPM) {
        colour(H, H->orange);
        cband(H, a > RED_RPM ? a : RED_RPM, b, 1);
    }
}

/* the outline, its notches and the 0 / 2 / 4 / 6 */
static void cframe(struct sp_hud *H)
{
    int r, x, y;
    colour(H, H->white);
    cband(H, 0, RED_RPM, 0);
    colour(H, H->orange);
    cband(H, RED_RPM, SP_RPM_MAX, 0);
    colour(H, H->black);
    cband(H, CCAP, SP_RPM_MAX - CCAP, 1);
    for (r = g_L->wide ? 1000 : 3000; r <= 6000; r += 1000) { /* notches in the top edge of the flat part */
        int top;
        curve_at(r, &x, &top);
        {
            const int p[8] = { x - 6, top - 5, x + 6, top - 5, x + 3, top + CW + 8, x - 3, top + CW + 8 };
            poly(H, p, 4);
        }
    }
    if (g_L->wide)
        return;
    colour(H, H->white);
    if (g_L == &k_photo) { /* 0 under the start, 2 / 4 / 6 under the flat part */
        int ly = k_py[0][CN - 1] + 25;
        small(H, '0', k_px[0][0] - 20, k_py[0][0] + 30);
        curve_at(2000, &x, &y);
        small(H, '2', x - 30, ly);
        curve_at(4000, &x, &y);
        small(H, '4', x - 30, ly);
        curve_at(6000, &x, &y);
        colour(H, H->orange);
        small(H, '6', x - 30, ly);
        return;
    }
    small(H, '0', 100, 350);
    small(H, '2', 285, 125);
    curve_at(4000, &x, &y);
    small(H, '4', x - 30, 125);
    curve_at(6000, &x, &y);
    colour(H, H->orange);
    small(H, '6', x - 30, 125);
}


/* ---- the segment rev line ------------------------------------------------------------------------------------------- */
#define SG_N 10
#define SG_X0 170   /* the first cell's bottom left */
#define SG_X1 990   /* the last cell's bottom right */
#define SG_Y0 30
#define SG_Y1 165
#define SG_SL 40    /* slant: the top is this far right of the bottom */
#define SG_GAP 18
#define SG_LW 16    /* outline */
#define SG_RPM0 1000 /* the first cell lights at 1,000 + half a step; all ten at 7,000 */
#define SG_STEP 600
#define SG_ORANGE 8  /* cells from this one (0-based) are orange */
static int sg_lit(int rpm)
{
    int n;
    if (rpm < SG_RPM0 + SG_STEP / 2)
        return 0;
    n = (rpm - SG_RPM0 + SG_STEP / 2) / SG_STEP;
    return n > SG_N ? SG_N : n;
}
static void sg_cell(struct sp_hud *H, int i, int inset)
{
    int w = (SG_X1 - SG_X0 - SG_SL - (SG_N - 1) * SG_GAP) / SG_N;
    int x0 = SG_X0 + i * (w + SG_GAP) + inset, x1 = x0 + w - 2 * inset;
    int y0 = SG_Y0 + inset, y1 = SG_Y1 - inset;
    int dx = SG_SL * inset / (SG_Y1 - SG_Y0); /* keep the inner edge parallel */
    const int p[8] = { x0 + SG_SL - dx, y0, x1 + SG_SL - dx, y0, x1 + dx, y1, x0 + dx, y1 };
    poly(H, p, 4);
}
/* cells a..b-1: lit (white / orange) or dark (black inside the outline) */
static void sg_fill(struct sp_hud *H, int a, int b, int lit)
{
    int i;
    for (i = a; i < b; i++) {
        colour(H, !lit ? H->black : i >= SG_ORANGE ? H->orange : H->white);
        sg_cell(H, i, SG_LW);
    }
}
static void sg_frame(struct sp_hud *H)
{
    int i;
    for (i = 0; i < SG_N; i++) {
        colour(H, i >= SG_ORANGE ? H->orange : H->white);
        sg_cell(H, i, 0);
    }
    sg_fill(H, 0, SG_N, 0);
}

/* ---- the low bar (text mode 2: gear + mode + rpm are the cluster's text above km/h; the picture holds only this) ---- */
#define LB_X0 120
#define LB_X1 1000
#define LB_Y0 40   /* the lit bar: at the top, where the cluster's upper text line is */
#define LB_Y1 180
#define LB_TR 40   /* the track: the bottom LB_TR of it */
#define LB_RPM0 1000
static int lb_x(int r)
{
    if (r < LB_RPM0)
        r = LB_RPM0;
    if (r > SP_RPM_MAX)
        r = SP_RPM_MAX;
    return LB_X0 + (int)sl_udiv((u32)(LB_X1 - LB_X0) * (u32)(r - LB_RPM0), (u32)(SP_RPM_MAX - LB_RPM0));
}
/* a..b: 0 lit, 1 black, 2 track */
static void lb_part(struct sp_hud *H, int a, int b, int how)
{
    int y0 = how == 2 ? LB_Y1 - LB_TR : LB_Y0;
    if (a < LB_RPM0)
        a = LB_RPM0;
    if (b <= a)
        return;
    if (how == 1) {
        colour(H, H->black);
        rect(H, lb_x(a), y0, lb_x(b), LB_Y1);
        return;
    }
    if (a < RED_RPM) {
        colour(H, H->white);
        rect(H, lb_x(a), y0, lb_x(b < RED_RPM ? b : RED_RPM), LB_Y1);
    }
    if (b > RED_RPM) {
        colour(H, H->orange);
        rect(H, lb_x(a > RED_RPM ? a : RED_RPM), y0, lb_x(b), LB_Y1);
    }
}
static void lb_frame(struct sp_hud *H)
{
    int r;
    lb_part(H, LB_RPM0, SP_RPM_MAX, 2);
    for (r = 2000; r <= SP_RPM_MAX; r += 1000) { 
        int x = lb_x(r);
        colour(H, r >= RED_RPM ? H->orange : H->white);
        rect(H, x - 12, LB_Y1 + 20, x + 12, LB_Y1 + 65); /* ticks under the bar */
    }
}

void sp_band(struct sp_hud *H, int from, int to)
{
    from = sp_quant(from);
    to = sp_quant(to);
    if (g_L == &k_info)
        return; /* no rev line in the picture */
    if (LOWBAR) {
        if (to > from)
            lb_part(H, from, to, 0);
        else if (to < from) {
            lb_part(H, to, from, 1);
            lb_part(H, to, from, 2);
        }
        return;
    }
    if (g_L->seg) {
        int a = sg_lit(from), b = sg_lit(to);
        if (b > a)
            sg_fill(H, a, b, 1);
        else if (b < a)
            sg_fill(H, b, a, 0);
        return;
    }
    if (g_L->curve) {
        if (to > from)
            cfill(H, from, to, 0);
        else if (to < from)
            cfill(H, to, from, 1);
        return;
    }
    if (to > from) {
        band(H, from, to, BH, BAND_LIT);
    } else if (to < from) {
        band(H, to, from, BH, BAND_BLACK);
        band(H, to, from, TH, BAND_TRACK);
    }
}

/* ---- fonts ---------------------------------------------------------------------------------------------------------- */

/* a glyph as rows of '0'/'1', drawn as rectangles: runs in a row, joined down while the same run continues */
static void glyph(struct sp_hud *H, const char *const *rows, int nrows, int x, int y, int px)
{
    int r[16][4], nr = 0, row, i, k;
    for (row = 0; row < nrows; row++) {
        const char *s = rows[row];
        for (i = 0; s[i];) {
            int a;
            if (s[i] != '1') {
                i++;
                continue;
            }
            a = i;
            while (s[i] == '1')
                i++;
            for (k = 0; k < nr; k++)
                if (r[k][0] == a && r[k][2] == i && r[k][3] == row) {
                    r[k][3] = row + 1;
                    break;
                }
            if (k == nr && nr < 16) {
                r[nr][0] = a;
                r[nr][1] = row;
                r[nr][2] = i;
                r[nr][3] = row + 1;
                nr++;
            }
        }
    }
    for (k = 0; k < nr; k++)
        rect(H, x + r[k][0] * px, y + r[k][1] * px, x + r[k][2] * px, y + r[k][3] * px);
}

struct g57 {
    char ch;
    const char *rows[7];
};
static const struct g57 k_font[] = {
    { 'A', { "01110", "10001", "10001", "11111", "10001", "10001", "10001" } },
    { 'B', { "11110", "10001", "10001", "11110", "10001", "10001", "11110" } },
    { 'C', { "01111", "10000", "10000", "10000", "10000", "10000", "01111" } },
    { 'D', { "11110", "10001", "10001", "10001", "10001", "10001", "11110" } },
    { 'E', { "11111", "10000", "10000", "11110", "10000", "10000", "11111" } },
    { 'F', { "11111", "10000", "10000", "11110", "10000", "10000", "10000" } },
    { 'G', { "01111", "10000", "10000", "10011", "10001", "10001", "01111" } },
    { 'H', { "10001", "10001", "10001", "11111", "10001", "10001", "10001" } },
    { 'I', { "111", "010", "010", "010", "010", "010", "111" } },
    { 'K', { "10001", "10010", "10100", "11000", "10100", "10010", "10001" } },
    { 'L', { "10000", "10000", "10000", "10000", "10000", "10000", "11111" } },
    { 'M', { "10001", "11011", "10101", "10101", "10001", "10001", "10001" } },
    { 'N', { "10001", "11001", "10101", "10011", "10001", "10001", "10001" } },
    { 'O', { "01110", "10001", "10001", "10001", "10001", "10001", "01110" } },
    { 'P', { "11110", "10001", "10001", "11110", "10000", "10000", "10000" } },
    { 'R', { "11110", "10001", "10001", "11110", "10100", "10010", "10001" } },
    { 'S', { "01111", "10000", "10000", "01110", "00001", "00001", "11110" } },
    { 'T', { "11111", "00100", "00100", "00100", "00100", "00100", "00100" } },
    { 'U', { "10001", "10001", "10001", "10001", "10001", "10001", "01110" } },
    { 'V', { "10001", "10001", "10001", "10001", "10001", "01010", "00100" } },
    { 'W', { "10001", "10001", "10001", "10101", "10101", "11011", "10001" } },
    { 'X', { "10001", "10001", "01010", "00100", "01010", "10001", "10001" } },
    { 'Y', { "10001", "10001", "01010", "00100", "00100", "00100", "00100" } },
    { '+', { "000", "010", "111", "010", "000", "000", "000" } },
    { '-', { "000", "000", "000", "111", "000", "000", "000" } },
};

static int str_len(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void text57(struct sp_hud *H, const char *s, int x, int y)
{
    for (; *s; s++) {
        char ch = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
        u32 i;
        int w = 3;
        for (i = 0; i < sizeof k_font / sizeof k_font[0]; i++)
            if (k_font[i].ch == ch) {
                glyph(H, k_font[i].rows, 7, x, y, MPX);
                w = str_len(k_font[i].rows[0]);
                break;
            }
        x += (w + 1) * MPX;
    }
}

struct g35w {
    char ch;
    const char *rows[5];
};
/* the large layout's mode font: 3x5 (M, N, W wider), 2 px strokes */
static const struct g35w k_font35[] = {
    { '0', { "111", "101", "101", "101", "111" } },    { '1', { "010", "110", "010", "010", "111" } },
    { '2', { "111", "001", "111", "100", "111" } },    { '3', { "111", "001", "011", "001", "111" } },
    { '4', { "101", "101", "111", "001", "001" } },    { '5', { "111", "100", "111", "001", "111" } },
    { '6', { "111", "100", "111", "101", "111" } },    { '7', { "111", "001", "010", "010", "010" } },
    { '8', { "111", "101", "111", "101", "111" } },    { '9', { "111", "101", "111", "001", "111" } },
    { 'A', { "010", "101", "111", "101", "101" } },    { 'B', { "110", "101", "110", "101", "110" } },
    { 'C', { "111", "100", "100", "100", "111" } },    { 'D', { "110", "101", "101", "101", "110" } },
    { 'E', { "111", "100", "110", "100", "111" } },    { 'F', { "111", "100", "110", "100", "100" } },
    { 'G', { "111", "100", "101", "101", "111" } },    { 'H', { "101", "101", "111", "101", "101" } },
    { 'I', { "111", "010", "010", "010", "111" } },    { 'K', { "101", "101", "110", "101", "101" } },
    { 'L', { "100", "100", "100", "100", "111" } },    { 'M', { "10001", "11011", "10101", "10001", "10001" } },
    { 'N', { "1001", "1101", "1011", "1001", "1001" } }, { 'O', { "111", "101", "101", "101", "111" } },
    { 'P', { "111", "101", "111", "100", "100" } },    { 'R', { "110", "101", "110", "101", "101" } },
    { 'S', { "111", "100", "111", "001", "111" } },    { 'T', { "111", "010", "010", "010", "010" } },
    { 'U', { "101", "101", "101", "101", "111" } },    { 'V', { "101", "101", "101", "101", "010" } },
    { 'W', { "10001", "10001", "10101", "11011", "10001" } }, { 'X', { "101", "101", "010", "101", "101" } },
    { 'Y', { "101", "101", "010", "010", "010" } },    { '+', { "000", "010", "111", "010", "000" } },
    { '-', { "000", "000", "111", "000", "000" } },
};
static void text35(struct sp_hud *H, const char *s, int x, int y)
{
    for (; *s; s++) {
        char ch = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
        u32 i;
        int w = 2;
        for (i = 0; i < sizeof k_font35 / sizeof k_font35[0]; i++)
            if (k_font35[i].ch == ch) {
                glyph(H, k_font35[i].rows, 5, x, y, MPX);
                w = str_len(k_font35[i].rows[0]);
                break;
            }
        x += w * MPX + 10; /* 1 px between letters */
    }
}
static void mode_text(struct sp_hud *H, const char *s)
{
    if (BIG)
        text35(H, s, MX, MY);
    else
        text57(H, s, MX, MY);
}

struct g35 {
    char ch;
    const char *rows[5];
};
static const struct g35 k_small[] = {
    { '0', { "111", "101", "101", "101", "111" } },
    { '2', { "111", "001", "111", "100", "111" } },
    { '4', { "101", "101", "111", "001", "001" } },
    { '6', { "111", "100", "111", "101", "111" } },
};
static void small(struct sp_hud *H, char ch, int x, int y)
{
    u32 i;
    for (i = 0; i < sizeof k_small / sizeof k_small[0]; i++)
        if (k_small[i].ch == ch)
            glyph(H, k_small[i].rows, 5, x, y, SMALL_PX);
}

/* ---- the gear ------------------------------------------------------------------------------------------------------- */

static void hseg(struct sp_hud *H, int y)
{
    const int p[12] = { GX0 + GT / 2 + 2, y,          GX0 + GT + 2, y - GT / 2, GX1 - GT - 2, y - GT / 2,
                        GX1 - GT / 2 - 2, y,          GX1 - GT - 2, y + GT / 2, GX0 + GT + 2, y + GT / 2 };
    poly(H, p, 6);
}
static void vseg(struct sp_hud *H, int x, int y0, int y1)
{
    const int p[12] = { x,          y0 + 2,          x + GT / 2, y0 + GT / 2 + 2, x + GT / 2, y1 - GT / 2 - 2,
                        x,          y1 - 2,          x - GT / 2, y1 - GT / 2 - 2, x - GT / 2, y0 + GT / 2 + 2 };
    poly(H, p, 6);
}
static void seg(struct sp_hud *H, char s)
{
    switch (s) {
    case 'a': hseg(H, GY0 + GT / 2); break;
    case 'g': hseg(H, GM); break;
    case 'd': hseg(H, GY1 - GT / 2); break;
    case 'f': vseg(H, GX0 + GT / 2, GY0 + GT / 2, GM); break;
    case 'b': vseg(H, GX1 - GT / 2, GY0 + GT / 2, GM); break;
    case 'e': vseg(H, GX0 + GT / 2, GM, GY1 - GT / 2); break;
    case 'c': vseg(H, GX1 - GT / 2, GM, GY1 - GT / 2); break;
    }
}

static void gear_shape(struct sp_hud *H, char g)
{
    const char *s = 0;
    if (!g)
        return;
    colour(H, H->white);
    switch (g) {
    case '1': {
        /* a bar with a flag, in fractions of the gear box (designed on 160 x 350) */
        const int p[14] = { GX0 + GW * 16 / 100, GY0 + GH * 24 / 100, GX0 + GW * 53 / 100, GY0,
                            GX0 + GW * 88 / 100, GY0,                  GX0 + GW * 88 / 100, GY1,
                            GX0 + GW * 51 / 100, GY1,                  GX0 + GW * 51 / 100, GY0 + GH * 26 / 100,
                            GX0 + GW * 22 / 100, GY0 + GH * 36 / 100 };
        poly(H, p, 7);
        return;
    }
    case 'N':
        rect(H, GX0, GY0, GX0 + GT, GY1);
        rect(H, GX1 - GT, GY0, GX1, GY1);
        {
            const int p[8] = { GX0, GY0, GX0 + GT + GT / 3, GY0, GX1, GY1, GX1 - GT - GT / 3, GY1 };
            poly(H, p, 4);
        }
        return;
    case '2': s = "abged"; break;
    case '3': s = "abgcd"; break;
    case '4': s = "fgbc"; break;
    case '5': s = "afgcd"; break;
    case '6': s = "afgedc"; break;
    case '7': s = "abc"; break;
    case '8': s = "abcdefg"; break;
    case '9': s = "abcdfg"; break;
    case 'R': s = "eg"; break;
    case 'P': s = "abefg"; break;
    case 'D': s = "bcdeg"; break;
    default: s = "g"; break;
    }
    for (; *s; s++)
        seg(H, *s);
}

void sp_gear(struct sp_hud *H, char g)
{
    if (g_gear_text)
        return; /* the gear is in the text */
    colour(H, H->black);
    rect(H, GX0 - (BIG ? 5 : 30), GY0 - (BIG ? 0 : 10), DVX0 - 5, GY1 + (BIG ? 5 : 10));
    gear_shape(H, g);
}

void sp_mode(struct sp_hud *H, const char *mode)
{
    if (H->text_h) {
        sp_text(next(H), H->text_h, mode);
        return;
    }
    if (!g_L->mx)
        return; /* no drive mode on this layout */
    colour(H, H->black);
    rect(H, MX - 10, MY - 15, 1250, MY + (BIG ? 5 : 7) * MPX + 15);
    colour(H, H->white);
    mode_text(H, mode);
}

/* ---- everything ----------------------------------------------------------------------------------------------------- */

void sp_full(struct sp_hud *H, u16 buf, int rpm, char g, const char *mode)
{
    int r;
    H->buf = buf;
    hud_remove_all(next(H), buf);
    H->items[slot(buf)] = 0;
    H->fill[slot(buf)] = -1;
    hud_line_width(next(H), buf, 0);
    if (g_L->wide)
        goto rest; /* the rev line is in the lane layer: sp_bar_full */
    if (g_L == &k_info)
        goto rest;
    if (LOWBAR) {
        lb_frame(H);
        lb_part(H, LB_RPM0, sp_quant(rpm), 0);
        if (g_gear_text)
            goto text;
        goto rest;
    }
    if (g_L->seg) {
        sg_frame(H);
        sg_fill(H, 0, sg_lit(rpm), 1);
        goto rest;
    }
    if (g_L->curve) {
        cframe(H);
        cfill(H, 0, sp_quant(rpm), 0);
        goto rest;
    }
    band(H, 0, SP_RPM_MAX, TH, BAND_TRACK);
    band(H, 0, sp_quant(rpm), BH, BAND_LIT);
    for (r = 2000; r <= SP_RPM_MAX; r += 1000) { /* ticks under the line */
        int x = flat_at(r), y = YB + 15;
        const int p[6] = { x - g_L->tick_w, y, x + g_L->tick_w, y, x, y + g_L->tick_h };
        colour(H, r >= RED_RPM ? H->orange : H->white);
        poly(H, p, 3);
    }
    if (g_L->numbers) {
        colour(H, H->white);
        small(H, '2', flat_at(2000) + 40, YB + 60); /* right of its tick: left of it is the slant */
        small(H, '4', flat_at(4000) - 30, YB + 60);
        colour(H, H->orange);
        small(H, '6', flat_at(6000) - 30, YB + 60);
    }
rest:
    colour(H, H->white);
    if (DVX1 > DVX0)
        rect(H, DVX0, GY0 + 20, DVX1, GY1 - 10);
    gear_shape(H, g);
text:
    if (H->text_h) {
        hud_vis(next(H), H->text_h, 1);
        sp_text(next(H), H->text_h, mode);
    } else if (g_L->mx) {
        mode_text(H, mode);
    }
}

/* ---- the gear from rpm and speed ------------------------------------------------------------------------------------ */

int sp_ratio(int rpm, int speed)
{
    if (speed < 8 || rpm < 600)
        return 0;
    return (int)sl_udiv((u32)rpm * 10u, (u32)speed);
}

/* |r - g| in % of g */
static int off_pct(int r, int g) { return g > 0 ? (int)sl_udiv((u32)(r > g ? r - g : g - r) * 100u, (u32)g) : 1000; }

char sp_gear_of(int raw, int rpm, int speed, const int *ratios, int n, char prev)
{
    int r, i, best = -1, best_off = 1000;
    /* driving.gear as the car sends it (the gearbox's own gear, as the KOMBI shows it): 1 N, 2 R, 3 P, 4 D with no gear
       yet, 5.. the gear + 4 (MGD4096's Gauge App, car-verified: 5 = D1; jdog-35's F32 parked in D / S / M1: 5) */
    if (raw == 1)
        return 'N';
    if (raw == 2)
        return 'R';
    if (raw == 3)
        return 'P';
    if (raw == 4)
        return 'D';
    if (raw >= 5 && raw <= 13)
        return (char)('1' + raw - 5);
    /* the car sends a gear value we do not know (0, a transitional or invalid code): nothing rather than a guess - an
       estimate is only for when there is no car data at all (raw -1) (audit 2026-12-08) */
    if (raw != -1)
        return 0;
    /* unknown (no car data, e.g. without the iDrive app): the gear from rpm / speed, as a fallback */
    r = sp_ratio(rpm, speed);
    if (!r || n <= 0)
        return 0;
    if (prev >= '1' && prev <= '9' && prev - '1' < n && off_pct(r, ratios[prev - '1']) <= 16)
        return prev;
    for (i = 0; i < n; i++) {
        int o = off_pct(r, ratios[i]);
        if (o < best_off) {
            best_off = o;
            best = i;
        }
    }
    if (best >= 0 && best_off <= 12)
        return (char)('1' + best);
    return 0;
}

/* ---- a measuring grid (sport.sh grid): which part of the buffer the HUD shows, and what each colour index looks like ----
 * In buffer pixels (the box is ignored): a white (6) outline at the buffer's edges, an orange (8) outline 12 px in, a
 * ruler along the top and the left (a tick every 10 px, longer every 50), and 16 colour squares: indexes 0..7 left to
 * right in the upper row, 8..15 in the lower row, each with a white marker above index 0 and 8. */
static void grect(struct sp_hud *H, int x0, int y0, int x1, int y1)
{
    u32 sx = H->sx, sy = H->sy;
    int bx = H->bx, by = H->by;
    H->sx = H->sy = 6554; /* 0.1: design units are buffer pixels x 10 */
    H->bx = H->by = 0;
    rect(H, x0 * 10, y0 * 10, x1 * 10, y1 * 10);
    H->sx = sx;
    H->sy = sy;
    H->bx = bx;
    H->by = by;
}

/* ---- the tyre screen: pressure and temperature of the four tyres around a car seen from above ------------------------
 * Laid out in 0.1 px of a 120 x 72 picture (the F30's), converted to the design units (126 x 77) the box scales. */
#define TX(v) ((v) * 21 / 20)
#define TY(v) ((v) * 77 / 72)
static void trect(struct sp_hud *H, int x0, int y0, int x1, int y1) { rect(H, TX(x0), TY(y0), TX(x1), TY(y1)); }
__attribute__((unused)) static void tpoly(struct sp_hud *H, const int *p, int k)
{
    int q[20], i;
    for (i = 0; i < k && i < 10; i++) {
        q[2 * i] = TX(p[2 * i]);
        q[2 * i + 1] = TY(p[2 * i + 1]);
    }
    poly(H, q, k);
}
/* a seven-segment digit of plain bars (crisp at the HUD's resolution): box x..x+w, y..y+h, strokes t (0.1 px) */
static void tdigit(struct sp_hud *H, char ch, int x, int y, int w, int h, int t)
{
    static const char *const segs[10] = { "abcdef", "bc", "abged", "abgcd", "fgbc", "afgcd", "afgedc", "abc", "abcdefg", "abcdfg" };
    const char *s;
    int m = y + (h - t) / 2;
    if (ch < '0' || ch > '9')
        return;
    for (s = segs[ch - '0']; *s; s++)
        switch (*s) {
        case 'a': trect(H, x, y, x + w, y + t); break;
        case 'g': trect(H, x, m, x + w, m + t); break;
        case 'd': trect(H, x, y + h - t, x + w, y + h); break;
        case 'f': trect(H, x, y, x + t, m + t); break;
        case 'b': trect(H, x + w - t, y, x + w, m + t); break;
        case 'e': trect(H, x, m, x + t, y + h); break;
        case 'c': trect(H, x + w - t, m, x + w, y + h); break;
        }
}
/* text of digits and '.', right-aligned to xr (right) or from x (left); returns nothing */
static int twidth(const char *s, int w, int dotw)
{
    int n = 0;
    for (; *s; s++)
        n += (*s == '.' ? dotw : w) + (s[1] ? 10 : 0);
    return n;
}
static void ttext(struct sp_hud *H, const char *s, int x, int y, int w, int h, int t, int dotw)
{
    for (; *s; s++) {
        if (*s == '.')
            trect(H, x + (dotw - t) / 2, y + h - t, x + (dotw + t) / 2, y + h);
        else if (*s == '-')
            trect(H, x + t / 2, y + h / 2 - t / 2, x + w - t / 2, y + h / 2 + t / 2);
        else
            tdigit(H, *s, x, y, w, h, t);
        x += (*s == '.' ? dotw : w) + 10;
    }
}
static void tnum(char *o, int v, int dec) /* v >= 0; dec: one decimal from hundredths ("2.3") */
{
    if (dec) {
        int d = (v + 5) / 10; /* tenths */
        o[0] = (char)('0' + (d / 10) % 10);
        o[1] = '.';
        o[2] = (char)('0' + d % 10);
        o[3] = 0;
    } else if (v >= 100) {
        o[0] = (char)('0' + v / 100 % 10);
        o[1] = (char)('0' + v / 10 % 10);
        o[2] = (char)('0' + v % 10);
        o[3] = 0;
    } else {
        o[0] = (char)('0' + v / 10 % 10);
        o[1] = (char)('0' + v % 10);
        o[2] = 0;
        if (o[0] == '0') {
            o[0] = o[1];
            o[1] = 0;
        }
    }
}
void sp_tyres(struct sp_hud *H, u16 buf, const int *pres, const int *temp, int warn)
{
    /* in the trapezoid the HUD shows (x ~16..90 px at the top, 2..100 at the bottom): a thin cross, and in each quarter
       the pressure (9 x 17 px) with the temperature under it (5 x 8 px, a degree mark), FL FR / RL RR; a tyre under
       warn in orange */
    static const int cx[2] = { 325, 725 }, py[2] = { 20, 350 };
    int i;
    H->buf = buf;
    hud_remove_all(next(H), buf);
    H->items[slot(buf)] = 0;
    H->fill[slot(buf)] = -1;
    hud_line_width(next(H), buf, 0);
    colour(H, H->white);
    trect(H, 522, 20, 538, 620); /* the cross */
    trect(H, 120, 312, 920, 326);
    for (i = 0; i < 4; i++) {
        int bad = pres[i] >= 0 && pres[i] < warn, x = cx[i & 1], y = py[i >> 1];
        char a[8], b[8];
        colour(H, bad ? H->orange : H->white);
        if (pres[i] >= 0)
            tnum(a, pres[i], 1);
        else {
            a[0] = '-';
            a[1] = '.';
            a[2] = '-';
            a[3] = 0;
        }
        if (temp[i] > -100)
            tnum(b, temp[i] < 0 ? 0 : temp[i], 0);
        else {
            b[0] = '-';
            b[1] = '-';
            b[2] = 0;
        }
        ttext(H, a, x - twidth(a, 90, 30) / 2, y, 90, 170, 28, 30);
        {
            int bw = twidth(b, 50, 0) + 30, bx = x - bw / 2;
            ttext(H, b, bx, y + 190, 50, 85, 18, 0);
            trect(H, bx + bw - 18, y + 190, bx + bw, y + 208); /* degree mark */
        }
    }
}

void sp_grid(struct sp_hud *H, u16 buf)
{
    int i;
    H->buf = buf;
    hud_remove_all(next(H), buf);
    H->items[slot(buf)] = 0;
    H->fill[slot(buf)] = -1;
    hud_line_width(next(H), buf, 0);
    colour(H, 6);
    grect(H, 0, 0, 126, 2);
    grect(H, 0, 75, 126, 77);
    grect(H, 0, 0, 2, 77);
    grect(H, 124, 0, 126, 77);
    for (i = 10; i < 126; i += 10)
        grect(H, i, 2, i + 1, i % 50 ? 6 : 10);
    for (i = 10; i < 77; i += 10)
        grect(H, 2, i, i % 50 ? 6 : 10, i + 1);
    colour(H, 8);
    grect(H, 12, 12, 114, 14);
    grect(H, 12, 63, 114, 65);
    grect(H, 12, 12, 14, 65);
    grect(H, 112, 12, 114, 65);
    colour(H, 6);
    grect(H, 30, 22, 32, 26);
    grect(H, 30, 40, 32, 44);
    for (i = 0; i < 16; i++) {
        int x = 30 + (i % 8) * 10, y = i < 8 ? 28 : 46;
        colour(H, (u8)i);
        grect(H, x, y, x + 8, y + 8);
    }
}

/* the wide layout's rev line, everything, into lane buffer buf (RemoveAll first) */
void sp_bar_full(struct sp_hud *H, u16 buf, int rpm)
{
    H->buf = buf;
    hud_remove_all(next(H), buf);
    H->items[slot(buf)] = 0;
    H->fill[slot(buf)] = -1;
    hud_line_width(next(H), buf, 0);
    cframe(H);
    cfill(H, 0, sp_quant(rpm), 0);
}
