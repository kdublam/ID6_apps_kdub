/* SPDX-License-Identifier: MIT */
#include "mhud.h"
#include "mhud_data.h"
#include "mhud_curve.h"

int mh_shift = MH_SHIFT_DEFAULT;
#include "sltypes.h"

#define MH_WHITE 0xF4F4F4u
#define MH_LITEDGE 0xC8C8C8u
#define MH_GREY 0x8A8A8Au
#define MH_YELLOW 0xE6C21Eu
#define MH_RED 0xE8282Au
#define MH_TGREY 0x9A9A9Au

static u32 dig(u32 v, u32 d) /* (v / d) % 10 without the % helper */
{
    u32 q = sl_udiv(v, d);
    return q - sl_udiv(q, 10u) * 10u;
}

/* colour rgb at coverage a (0..255) over what is there, on black: the HUD shows black as nothing, so a smooth edge is
   a darker opaque pixel (NBT_RLE16 has no partial alpha); near-black stays see-through */
static void blend(struct bmp *b, int x, int y, u32 rgb, int a)
{
    u32 o, r, g, bl, k = (u32)a + ((u32)a >> 7);
    if (a <= 0 || x < 0 || y < 0 || x >= b->w || y >= b->h)
        return;
    o = b->px[y * b->w + x];
    r = (((o >> 16) & 255) * (256 - k) + ((rgb >> 16) & 255) * k) >> 8;
    g = (((o >> 8) & 255) * (256 - k) + ((rgb >> 8) & 255) * k) >> 8;
    bl = ((o & 255) * (256 - k) + (rgb & 255) * k) >> 8;
    b->px[y * b->w + x] = r + g + bl < 24 ? 0 : 0xFF000000u | r << 16 | g << 8 | bl;
}

static const struct mhglyph *find(const struct mhglyph *f, int n, char c)
{
    int i;
    for (i = 0; i < n; i++)
        if (f[i].c == c)
            return &f[i];
    return 0;
}

static void draw(struct bmp *b, const struct mhglyph *g, int x, int y, u32 c)
{
    int i, j;
    if (!g)
        return;
    for (j = 0; j < g->h; j++)
        for (i = 0; i < g->w; i++)
            blend(b, x + i, y + j, c, g->a[j * g->w + i]);
}

#define NF(f) ((int)(sizeof f / sizeof f[0]))

static int text(struct bmp *b, const struct mhglyph *f, int n, const char *s, int x, int y, int gap, u32 c, int dry)
{
    int w = 0;
    for (; *s; s++) {
        const struct mhglyph *g = find(f, n, *s);
        if (!g)
            continue;
        if (!dry)
            draw(b, g, x + w, y, c);
        w += g->w + gap;
    }
    return w ? w - gap : 0;
}

/* part: 0 everything; 1 all but the lit band (the static layer); 2 the lit band only (the fast layer) */
void mh_part(struct bmp *b, int rpm, char gear, const char *mode, int part)
{
    int x, y, shift = rpm >= MH_SHIFT;
    u32 lit_c = shift ? MH_RED : MH_WHITE, edge_c = shift ? MH_RED : MH_LITEDGE;
    bmp_init(b, 250, 116, 0);
    for (y = MH_Y0; y < MH_Y1; y++)
        for (x = 0; x < 250; x++) {
            int i = mh_rpm[y - MH_Y0][x], yy = y - MH_Y0;
            if (i) {
                int r = (i - 1) * 40, lit = part != 1 && rpm > 0 && r <= rpm;
                if (part == 2) { /* the fast layer: the lit inside, and the zone stripe where unlit - crisp (half the
                                    bytes); everything that may overlap the static layer is here, so either layer may
                                    lie on top (simulation 2026-12-04, SIM_TOP) */
                    if (lit && mh_in[yy][x] >= 40)
                        b->px[y * b->w + x] = 0xFF000000u | lit_c;
                    else if (!lit && r >= 4000 && mh_stripe[yy][x] >= 128)
                        b->px[y * b->w + x] = 0xFF000000u | (r >= MH_SHIFT ? MH_RED : MH_YELLOW);
                } else if (part == 1) { /* the static layer: the outline only, never over the fast layer's pixels */
                    if (mh_in[yy][x] < 40)
                        blend(b, x, y, MH_GREY, mh_ring[yy][x]);
                } else if (lit) {
                    blend(b, x, y, edge_c, mh_ring[yy][x]);
                    blend(b, x, y, lit_c, mh_in[yy][x]);
                } else if (part != 2) {
                    blend(b, x, y, MH_GREY, mh_ring[yy][x]);
                    if (r >= 4000)
                        blend(b, x, y, r >= MH_SHIFT ? MH_RED : MH_YELLOW, mh_stripe[yy][x]);
                }
            }
            if (part != 2) {
                blend(b, x, y, MH_WHITE, mh_tick[yy][x]);
                blend(b, x, y, MH_GREY, mh_foot[yy][x]);
            }
        }
    if (part == 2)
        return;
    draw(b, find(mh_lab, NF(mh_lab), '0'), MH_FOOT_X - 12, MH_FOOT_Y + 5, MH_WHITE); /* under the foot */
    draw(b, find(mh_lab, NF(mh_lab), '2'), MH_BEND_X + 2, MH_BAND_Y + 10, MH_WHITE);
    draw(b, find(mh_lab, NF(mh_lab), '4'), MH_TICK4 - 3, MH_BAND_Y + 10, MH_WHITE);
    draw(b, find(mh_lab, NF(mh_lab), '6'), MH_TICK6 - 3, MH_BAND_Y + 10, MH_WHITE);
    draw(b, find(mh_lab, NF(mh_lab), '8'), MH_TICK8 - 5, MH_BAND_Y + 10, MH_WHITE);
    { /* the gear at the left, next to the cluster's km/h (owner, 2026-12-02 14:35): centred on x 60, top 50 */
        const struct mhglyph *g = find(mh_big, NF(mh_big), gear ? gear : '-');
        if (!g)
            g = find(mh_big, NF(mh_big), '-');
        if (g)
            draw(b, g, 60 - (g->w >> 1), 50, shift ? MH_RED : MH_WHITE);
    }
    if (mode && *mode) /* the mode right of the gear, small, red, its foot on the gear's */
        text(b, mh_txt, NF(mh_txt), mode, 82, 81, 2, MH_RED, 0);
}

/* the "curve" style (owner's photo 2026-12-12): an S-shaped band from bottom left (0) to top right (8,000 rpm), thin
   to thick, filled white up to the revs, dark grey beyond, red stripes from the shift point; a white top edge with a
   tick every 500 rpm and a label every 1,000; the gear big at the bottom right (green N), the mode left of it */
#define MC_UNLIT 0x3C3C3Cu
#define MC_FILL 0xEDEDEDu
#define MC_GREEN 0xB4E05Au
static void mc_px(struct bmp *b, int x, int y, u32 c, int a)
{
    blend(b, x, y, c, a > 255 ? 255 : a);
}

void mh_curve(struct bmp *b, int rpm, char gear, const char *mode)
{
    int x, y, shift = rpm >= MH_SHIFT, j;
    bmp_init(b, 250, 116, 0);
    for (x = MC_X0; x <= MC_X1; x++) {
        int t16 = mc_top[x], b16 = mc_bot[x], r = mc_r[x] * 40, lit = rpm > 0 && r <= rpm;
        u32 c;
        for (y = (t16 >> 4) - 1; y <= (b16 >> 4) + 1; y++) {
            int y0 = y << 4, y1 = y0 + 16, lo = y0 > t16 ? y0 : t16, hi = y1 < b16 ? y1 : b16, cov = hi - lo;
            if (cov <= 0)
                continue;
            if (lit)
                c = shift ? MH_RED : MC_FILL;
            else if (r >= MH_SHIFT)
                c = (((x << 1) + y) & 7) < 4 ? MH_RED : MC_UNLIT;
            else
                c = MC_UNLIT;
            mc_px(b, x, y, c, cov << 4);
            { /* the top edge: 2 px of white along the band's top */
                int e0 = t16, e1 = t16 + 32, elo = y0 > e0 ? y0 : e0, ehi = y1 < e1 ? y1 : e1;
                if (ehi > elo && !(lit && shift))
                    mc_px(b, x, y, MH_WHITE, (ehi - elo) << 4);
            }
        }
    }
    for (j = 1; j <= 16; j++) { /* ticks every 500 rpm, labels every 1,000 */
        int k = j * 500, xk = MC_X0, ty, len = (j & 1) ? 3 : 6;
        while (xk < MC_X1 && mc_r[xk] * 40 < k)
            xk++;
        ty = mc_top[xk] >> 4;
        for (y = ty - len; y < ty; y++) {
            mc_px(b, xk, y, MH_WHITE, 255);
            mc_px(b, xk - 1, y, MH_WHITE, 120);
        }
        if (!(j & 1)) {
            const struct mhglyph *g = find(mh_lab, NF(mh_lab), (char)('0' + (j >> 1)));
            if (g)
                draw(b, g, xk - (g->w >> 1), ty - len - 2 - g->h, k >= MH_SHIFT + 800 ? MH_RED : MH_WHITE);
        }
    }
    { /* 0 at the foot */
        const struct mhglyph *g = find(mh_lab, NF(mh_lab), '0');
        if (g)
            draw(b, g, MC_X0, (mc_top[MC_X0] >> 4) - 4 - g->h, MH_WHITE);
    }
    {
        const struct mhglyph *g = find(mh_big, NF(mh_big), gear ? gear : '-');
        if (!g)
            g = find(mh_big, NF(mh_big), '-');
        if (g)
            draw(b, g, 208 - (g->w >> 1), 68, shift ? MH_RED : gear == 'N' ? MC_GREEN : MH_WHITE);
    }
    if (mode && *mode) {
        int w = text(b, mh_txt, NF(mh_txt), mode, 0, 0, 2, 0, 1);
        text(b, mh_txt, NF(mh_txt), mode, 188 - w, 99, 2, MH_RED, 0);
    }
}

/* the temperature screen (owner's photo 2026-12-12): OIL and COOLANT, each a label, the value in C at the right, a bar
   (oil 50..150, coolant 50..130) red up to the value with a pointer, pale yellow beyond turning orange and red at the
   hot end, and the scale under it. Unknown: "--" and the bar empty. */
static const unsigned char t5x7[][8] = { /* c, then 7 rows of 5 bits */
    { 'O', 14, 17, 17, 17, 17, 17, 14 }, { 'I', 14, 4, 4, 4, 4, 4, 14 },   { 'L', 16, 16, 16, 16, 16, 16, 31 },
    { 'C', 14, 17, 16, 16, 16, 17, 14 }, { 'A', 14, 17, 17, 31, 17, 17, 17 }, { 'N', 17, 25, 21, 19, 17, 17, 17 },
    { 'T', 31, 4, 4, 4, 4, 4, 4 },       { 'D', 30, 17, 17, 17, 17, 17, 30 }, { 'U', 17, 17, 17, 17, 17, 17, 14 },
    { 'W', 17, 17, 17, 21, 21, 27, 17 }, { 'E', 31, 16, 16, 30, 16, 16, 31 }, { 'R', 30, 17, 17, 30, 20, 18, 17 },
};
static int t5_text(struct bmp *b, const char *s, int x, int y, u32 c) /* 2x: 10 x 14 a letter, 2 px apart */
{
    int x0 = x;
    for (; *s; s++) {
        unsigned i;
        for (i = 0; i < sizeof t5x7 / sizeof t5x7[0]; i++)
            if (t5x7[i][0] == (unsigned char)*s) {
                int r, k;
                for (r = 0; r < 7; r++)
                    for (k = 0; k < 5; k++)
                        if (t5x7[i][1 + r] & (16 >> k))
                            bmp_rect(b, x + k * 2, y + r * 2, x + k * 2 + 2, y + r * 2 + 2, 0xFF000000u | c);
                break;
            }
        x += 12;
    }
    return x - x0;
}

static u32 mix(u32 a, u32 c, int k) /* k 0..256 from a to c */
{
    u32 r = (((a >> 16) & 255) * (256 - k) + ((c >> 16) & 255) * k) >> 8;
    u32 g = (((a >> 8) & 255) * (256 - k) + ((c >> 8) & 255) * k) >> 8;
    u32 bl = ((a & 255) * (256 - k) + (c & 255) * k) >> 8;
    return r << 16 | g << 8 | bl;
}

#define MT_RED 0xE8452Au
#define MT_PALE 0xE6DCA0u
#define MT_ORANGE 0xF09A3Cu
static void num(char *o, int v) /* -99..999 */
{
    int n = 0;
    if (v < 0)
        o[n++] = '-', v = -v;
    if (v >= 100)
        o[n++] = (char)('0' + dig((u32)v, 100u));
    if (v >= 10)
        o[n++] = (char)('0' + dig((u32)v, 10u));
    o[n++] = (char)('0' + dig((u32)v, 1u));
    o[n] = 0;
}

static void gauge(struct bmp *b, int y, const char *label, int t, int lo, int mid, int hi, int hot)
{
    const int x0 = 14, x1 = 236, w = x1 - x0, bt = y + 28, bb = y + 37;
    int x, known = t > -100, vx = x0, k, hotv = known && t >= hot;
    char s[8];
    t5_text(b, label, x0, y + 4, MH_WHITE);
    if (known) {
        int c = t < lo ? lo : t > hi ? hi : t;
        vx = x0 + (int)sl_udiv((u32)((c - lo) * w), (u32)(hi - lo));
        num(s, t);
    } else
        s[0] = '-', s[1] = '-', s[2] = 0;
    { /* the value, right-aligned before the degree sign and C */
        int tw = text(b, mh_mid, NF(mh_mid), s, 0, 0, 2, 0, 1);
        text(b, mh_mid, NF(mh_mid), s, 218 - tw, y + 2, 2, hotv ? MH_RED : MH_WHITE, 0);
        bmp_rect(b, 222, y + 3, 226, y + 4, 0xFF000000u | MH_WHITE); /* the degree sign, a small square ring */
        bmp_rect(b, 222, y + 6, 226, y + 7, 0xFF000000u | MH_WHITE);
        bmp_rect(b, 222, y + 3, 223, y + 7, 0xFF000000u | MH_WHITE);
        bmp_rect(b, 225, y + 3, 226, y + 7, 0xFF000000u | MH_WHITE);
        draw(b, find(mh_lab, NF(mh_lab), 'C'), 228, y + 3, MH_WHITE);
    }
    for (x = x0; x < x1; x++) {
        u32 c;
        if (known && x < vx)
            c = MT_RED;
        else {
            /* pale, then orange and red at the hot end in 8-px steps (whole runs: a small picture) */
            k = (int)sl_udiv((u32)(((x - x0) & ~7) * 256), (u32)w);
            c = k < 180 ? MT_PALE : k < 230 ? mix(MT_PALE, MT_ORANGE, (k - 172) * 4) : mix(MT_ORANGE, MT_RED, (k - 222) * 7 > 256 ? 256 : (k - 222) * 7);
        }
        bmp_rect(b, x, bt, x + 1, bb, 0xFF000000u | c);
    }
    if (known) /* the pointer: 3 px, from above the bar to its foot */
        bmp_rect(b, vx - 1, bt - 3, vx + 2, bb, 0xFF000000u | (hotv ? MH_RED : MH_WHITE));
    {
        int vals[3], xs[3], i;
        vals[0] = lo, vals[1] = mid, vals[2] = hi;
        xs[0] = x0, xs[1] = x0 + (int)sl_udiv((u32)((mid - lo) * w), (u32)(hi - lo)), xs[2] = x1;
        for (i = 0; i < 3; i++) {
            int tw;
            num(s, vals[i]);
            tw = text(b, mh_lab, NF(mh_lab), s, 0, 0, 1, 0, 1);
            text(b, mh_lab, NF(mh_lab), s, i == 0 ? xs[i] : i == 1 ? xs[i] - (tw >> 1) : xs[i] - tw, bb + 3, 1, MH_WHITE, 0);
        }
    }
}

void mh_temps(struct bmp *b, int coolant, int oil)
{
    bmp_init(b, 250, 116, 0);
    gauge(b, 2, "OIL", oil, 50, 100, 150, 130);
    gauge(b, 60, "COOLANT", coolant, 50, 90, 130, 115);
}

void mh_frame(struct bmp *b, int rpm, char gear, const char *mode)
{
    mh_part(b, rpm, gear, mode, 0);
}

int mh_tyre_unit; /* MH_BAR, MH_PSI, MH_KPA */

int mh_fmt_pres(char *o, int p, int unit)
{
    int n = 0, v;
    if (p < 0) { /* no valid reading: dashes, never a number */
        if (unit == MH_BAR)
            o[0] = '-', o[1] = '.', o[2] = '-', o[3] = 0;
        else
            o[0] = '-', o[1] = '-', o[2] = 0;
        return 0;
    }
    if (unit == MH_BAR) {
        p += 5;
        o[0] = (char)('0' + dig((u32)p, 100u));
        o[1] = '.';
        o[2] = (char)('0' + dig((u32)p, 10u));
        o[3] = 0;
        return 3;
    }
    /* bar x 100 is kPa; psi = kPa x 0.1450377, rounded */
    v = unit == MH_KPA ? p : (int)sl_udiv((u32)p * 1450377u + 5000000u, 10000000u);
    if (v >= 100)
        o[n++] = (char)('0' + dig((u32)v, 100u));
    if (v >= 10)
        o[n++] = (char)('0' + dig((u32)v, 10u));
    o[n++] = (char)('0' + dig((u32)v, 1u));
    o[n] = 0;
    return n;
}

static void fmt_bar(char *o, int p)
{
    mh_fmt_pres(o, p, mh_tyre_unit);
}

static void fmt_temp(char *o, int t)
{
    int n = 0;
    if (t < -100) {
        o[0] = '-', o[1] = '-', o[2] = 'C', o[3] = 0;
        return;
    }
    if (t < 0)
        o[n++] = '-', t = -t;
    if (t >= 100)
        o[n++] = (char)('0' + dig((u32)t, 100u));
    if (t >= 10)
        o[n++] = (char)('0' + dig((u32)t, 10u));
    o[n++] = (char)('0' + dig((u32)t, 1u));
    o[n++] = 'C';
    o[n] = 0;
}

static void wheel(struct bmp *b, int x0, int y0, u32 c)
{
    /* a tyre: 6 x 17, rounded ends (corner pixels at half coverage) */
    int x, y;
    for (y = 0; y < 17; y++)
        for (x = 0; x < 6; x++) {
            int corner = (y == 0 || y == 16) && (x == 0 || x == 5);
            blend(b, x0 + x, y0 + y, c, corner ? 90 : 255);
        }
}

void mh_tyres(struct bmp *b, const int *pres, const int *temp, int warn)
{
    /* the car from above in the middle (x 103..146, y 8..107), a tyre at each corner (white, red when under warn);
       FL FR level with the front wheels, RL RR with the rear: pressure in bar (big), temperature under it (grey) */
    static const int wx[4] = { 98, 146, 98, 146 }, wy[4] = { 20, 20, 74, 74 };
    int x, y, i, cx = 103, cy = 8;
    bmp_init(b, 250, 116, 0);
    for (y = 0; y < MH_CAR_H; y++)
        for (x = 0; x < MH_CAR_W; x++)
            blend(b, cx + x, cy + y, MH_TGREY, mh_car[y * MH_CAR_W + x]);
    for (i = 0; i < 4; i++) {
        int bad = pres[i] >= 0 && pres[i] < warn, w;
        char s[8];
        u32 c = bad ? MH_RED : MH_WHITE;
        wheel(b, wx[i], wy[i], c);
        fmt_bar(s, pres[i]);
        w = text(b, mh_mid, NF(mh_mid), s, 0, 0, 2, 0, 1);
        text(b, mh_mid, NF(mh_mid), s, i & 1 ? 160 : 90 - w, wy[i] - 2, 2, c, 0);
        fmt_temp(s, temp[i]);
        w = text(b, mh_lab, NF(mh_lab), s, 0, 0, 1, 0, 1);
        text(b, mh_lab, NF(mh_lab), s, i & 1 ? 160 : 90 - w, wy[i] + 22, 1, MH_TGREY, 0);
    }
}

