/* SPDX-License-Identifier: MIT */
#include "mhud.h"
#include "mhud_data.h"
#include "hudplus_plugin_ids.h"
#include "sltypes.h"

#define MH_WHITE 0xF4F4F4u
#define MH_LITEDGE 0xC8C8C8u
#define MH_GREY 0x8A8A8Au
#define MH_YELLOW 0xE6C21Eu
#define MH_RED 0xE8282Au
#define MH_LIGHT_BLUE 0x66BFFFu
#define MH_ORANGE 0xFF6820u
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

/* Scale factors are in eighths. */
static void draw_enlarged(struct bmp *b, const struct mhglyph *g, int x, int y, u32 color, int scale_x, int scale_y)
{
    int i, j;
    if (!g)
        return;
    for (j = 0; j < (g->h * scale_y + 7) / 8; j++)
        for (i = 0; i < (g->w * scale_x + 7) / 8; i++)
            blend(b, x + i, y + j, color, g->a[(j * 8 / scale_y) * g->w + i * 8 / scale_x]);
}

static void draw_tick_label(struct bmp *b, char digit, int x, int y, int larger, u32 color)
{
    const struct mhglyph *g = find(mh_lab, NF(mh_lab), digit);
    if (!larger)
        draw(b, g, x, y, color);
    else if (digit == '0')
        draw_enlarged(b, g, x, y, color, 10, 10);
    else
        draw_enlarged(b, g, x, y + 2, color, 12, 11);
}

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

struct mh_layout {
    int gear_x, gear_y, zero_dx, larger_labels, band_extra;
    int yellow_rpm, red_rpm, marker_rpm;
};

static void blend_band(struct bmp *b, int x, int y, u32 color, int alpha, int extra)
{
    blend(b, x, y, color, alpha);
    if (extra)
        blend(b, x, y - 1, color, alpha);
}

static void draw_rev_scale(struct bmp *b, int rpm_max, const struct mh_layout *layout, u32 color)
{
    const int larger = layout->larger_labels;
    const int end = rpm_max / 1000;
    int k, step = end <= 5 ? 1 : 2;
    draw_tick_label(b, '0', MH_FOOT_X - 12 + layout->zero_dx, MH_FOOT_Y + 5, larger, color);
    if (rpm_max == SLP_REV_MAX_DEFAULT) {
        const int middle_dx = larger ? -2 : 0;
        draw_tick_label(b, '2', MH_BEND_X + 2, MH_BAND_Y + 10, larger, color);
        draw_tick_label(b, '4', MH_TICK4 - 3 + middle_dx, MH_BAND_Y + 10, larger, color);
        draw_tick_label(b, '6', MH_TICK6 - 3 + middle_dx, MH_BAND_Y + 10, larger, color);
        draw_tick_label(b, '8', MH_TICK8 - 5, MH_BAND_Y + 10, larger, color);
        return;
    }
    for (k = step; k < end; k += step) {
        /* Follow the same slant and flat portion as the fill's 0–8,000 artwork. */
        const int r = (int)sl_udiv((u32)k * SLP_REV_MAX_DEFAULT, (u32)end);
        if (r < 2000) {
            const int x = MH_FOOT_X + (MH_BEND_X - MH_FOOT_X) * r / 2000;
            const int y = MH_FOOT_Y - (MH_FOOT_Y - MH_BAND_Y) * r / 2000;
            bmp_rect(b, x + 3, y, x + 7, y + 2, 0xff000000u | MH_WHITE);
            draw_tick_label(b, (char)('0' + k), x + 8, y + 3, larger, color);
        } else {
            const int x = MH_BEND_X + ((MH_TICK8 - MH_BEND_X) * (r - 2000) + 3000) / 6000;
            bmp_rect(b, x, MH_BAND_Y + 4, x + 2, MH_BAND_Y + 8, 0xff000000u | MH_WHITE);
            draw_tick_label(b, (char)('0' + k), x - (k == 1 ? 2 : 5), MH_BAND_Y + 10, larger, color);
        }
    }
    draw_tick_label(b, (char)('0' + end), MH_TICK8 - 5, MH_BAND_Y + 10, larger, color);
}

/* part: 0 everything; 1 all but the lit band (the static layer); 2 the lit band only (the fast layer) */
static void mh_render(struct bmp *b, int rpm, char gear, const char *mode, int part, const struct mh_layout *layout, int night,
                      int fixed_gear_color, int rpm_max)
{
    int x, y, shift = rpm >= layout->red_rpm;
    const int shown_rpm = rpm > rpm_max ? rpm_max : rpm;
    const int fill = shown_rpm > 0 ? (int)sl_udiv((u32)shown_rpm * SLP_REV_MAX_DEFAULT, (u32)rpm_max) : 0;
    const int marker = (shown_rpm - layout->marker_rpm) * SLP_REV_MAX_DEFAULT;
    const u32 text_color = night ? MH_ORANGE : MH_WHITE;
    u32 lit_c = shift ? MH_RED : MH_WHITE;
    bmp_init(b, 250, 116, 0);
    for (y = MH_Y0; y < MH_Y1; y++)
        for (x = 0; x < 250; x++) {
            int i = mh_rpm[y - MH_Y0][x], yy = y - MH_Y0;
            if (i) {
                const int r = (i - 1) * 40;
                const int actual = r * rpm_max;
                const int lit = part != 1 && shown_rpm > 0 && r <= fill;
                if (part == 2) { /* the fast layer: the lit inside, and the zone stripe where unlit - crisp (half the
                                    bytes); everything that may overlap the static layer is here, so either layer may
                                    lie on top (simulation 2026-12-04, SIM_TOP) */
                    if (lit && mh_in[yy][x] >= 40)
                        b->px[y * b->w + x] = 0xFF000000u | lit_c;
                    else if (!lit && r >= layout->yellow_rpm && mh_stripe[yy][x] >= 128)
                        b->px[y * b->w + x] = 0xFF000000u | (r >= layout->red_rpm ? MH_RED : MH_YELLOW);
                } else if (part == 1) { /* the static layer: the outline only, never over the fast layer's pixels */
                    if (mh_in[yy][x] < 40)
                        blend(b, x, y, MH_GREY, mh_ring[yy][x]);
                } else if (lit) {
                    int red = layout->marker_rpm ? r >= layout->red_rpm || actual > marker : shift;
                    blend_band(b, x, y, red ? MH_RED : MH_LITEDGE, mh_ring[yy][x], layout->band_extra);
                    blend_band(b, x, y, red ? MH_RED : MH_WHITE, mh_in[yy][x], layout->band_extra);
                } else if (part != 2) {
                    blend_band(b, x, y, MH_GREY, mh_ring[yy][x], layout->band_extra);
                    if (r >= layout->yellow_rpm)
                        blend_band(b, x, y, r >= layout->red_rpm ? MH_RED : MH_YELLOW, mh_stripe[yy][x], layout->band_extra);
                }
            }
            if (part != 2) {
                if (rpm_max == SLP_REV_MAX_DEFAULT || x >= MH_TICK8 - 1)
                    blend(b, x, y, MH_WHITE, mh_tick[yy][x]);
                blend(b, x, y, MH_GREY, mh_foot[yy][x]);
            }
        }
    if (part == 2)
        return;
    draw_rev_scale(b, rpm_max, layout, text_color);
    {
        const struct mhglyph *g = find(mh_big, NF(mh_big), gear ? gear : '-');
        if (!g)
            g = find(mh_big, NF(mh_big), '-');
        if (g)
            draw(b, g, layout->gear_x - (g->w >> 1), layout->gear_y, shift && !night && !fixed_gear_color ? MH_RED : text_color);
    }
    if (mode && *mode) {
        if (layout->larger_labels) {
            /* The F15 mode names start with C (Comfort), E (Eco), or S (Sport). */
            const u32 mode_color = *mode == 'C' ? text_color : (*mode == 'E' ? MH_LIGHT_BLUE : MH_RED);
            x = 96;
            for (; *mode; mode++) {
                const struct mhglyph *g = find(mh_txt, NF(mh_txt), *mode);
                if (g) {
                    /* Keep the stretched label's baseline aligned with the gear. */
                    const int y = layout->gear_y + 28 + (g->h * 5 + 3) / 4 - (g->h * 6 + 3) / 4;
                    draw_enlarged(b, g, x, y, mode_color, 10, 12);
                    x += (g->w * 5 + 3) / 4 + 2;
                }
            }
        } else {
            text(b, mh_txt, NF(mh_txt), mode, 82, 81, 2, MH_RED, 0);
        }
    }
}

void mh_part(struct bmp *b, int rpm, char gear, const char *mode, int part)
{
    static const struct mh_layout layout = { 60, 50, 0, 0, 0, 4000, MH_SHIFT, 0 };
    mh_render(b, rpm, gear, mode, part, &layout, 0, 0, SLP_REV_MAX_DEFAULT);
}

void mh_frame(struct bmp *b, int rpm, char gear, const char *mode)
{
    mh_part(b, rpm, gear, mode, 0);
}

/* Reduce antialiasing shades on the F15 so flat colours encode into longer RLE runs. */
static u32 f15_pixel(u32 c, int night)
{
    const u32 red = (c >> 16) & 255, green = (c >> 8) & 255, blue = c & 255;
    if (!(c >> 24))
        return 0;
    if (blue >= 65 && blue > red + 26)
        return 0xff000000u | MH_LIGHT_BLUE;
    if (red < 65)
        return 0;
    if (red > green + 26 && red > blue + 26) {
        if (green > red / 2)
            return 0xff000000u | MH_YELLOW;
        if (night && green * 8 >= red * 3 && blue * 5 < red)
            return 0xff000000u | MH_ORANGE;
        return 0xff000000u | MH_RED;
    }
    return 0xff000000u | (red >= 175 ? MH_WHITE : MH_GREY);
}

static void mh_wide_frame(struct bmp *b, int rpm, char gear, const char *mode, int night, int fixed_gear_color, int rpm_max)
{
    enum { art_x = 10, art_y = 10, art_w = 274, art_h = 116 };
    static const struct mh_layout layout = { 67, 64, 18, 1, 1, 6800, 7500, 160 };
    static struct bmp m;
    int x, y;
    mh_render(&m, rpm < 0 ? 0 : rpm, gear, mode, 0, &layout, night, fixed_gear_color, slp_rev_max(rpm_max));
    /* End the slant above the F15's lower-left projection cutoff. */
    bmp_rect(&m, 0, MH_FOOT_Y - 4, 31, MH_Y1, 0);
    bmp_rect(&m, 15, MH_FOOT_Y - 6, 29, MH_FOOT_Y - 4,
             0xff000000u | (rpm > 0 ? MH_WHITE : MH_LITEDGE));
    bmp_init(b, 286, 150, 0);
    for (y = 0; y < art_h; y++)
        for (x = 0; x < art_w; x++)
            b->px[(y + art_y) * b->w + x + art_x] = f15_pixel(m.px[y * m.w + 8 + (x * 234) / art_w], night);
}

void mh_f15_frame(struct bmp *b, int rpm, char gear, const char *mode, int night, int rpm_max)
{
    mh_wide_frame(b, rpm, gear, mode, night, 0, rpm_max);
}

void mh_f15_minimal_frame(struct bmp *b, char gear, const char *mode, int night)
{
    static struct bmp art;
    const int baseline = 114;
    const int drop = 25;
    const int right = 10;
    const int text_x = 15 + right;
    const u32 text_color = night ? MH_ORANGE : MH_WHITE;
    const u32 mode_color = *mode == 'C' ? text_color : (*mode == 'E' ? MH_LIGHT_BLUE : MH_RED);
    const struct mhglyph *g = find(mh_big, NF(mh_big), gear);
    int x, y;

    bmp_init(&art, 250, 116, 0);
    if (!g)
        g = find(mh_big, NF(mh_big), '-');
    draw(&art, g, 18, baseline - g->h, text_color);
    x = 55;
    for (; *mode; mode++) {
        const struct mhglyph *g = find(mh_txt, NF(mh_txt), *mode);
        if (!g)
            continue;
        draw_enlarged(&art, g, x, baseline - (g->h * 12 + 7) / 8, mode_color, 10, 12);
        x += (g->w * 10 + 7) / 8 + 2;
    }
    bmp_init(b, 286, 150, 0);
    for (y = baseline - 42; y < baseline; y++)
        for (x = 0; x < 274 && x + text_x < b->w; x++)
            b->px[(y + 10 + drop) * b->w + x + text_x] = f15_pixel(art.px[y * art.w + 8 + x * 234 / 274], night);
    for (y = 69; y < 72; y++) {
        const int first = y == 71 ? 104 : 105;
        const int second = y == 71 ? 183 : 184;
        bmp_rect(b, 18 + right, y + drop, first + right, y + drop + 1, 0xff72bbebu);
        bmp_rect(b, first + right, y + drop, second + right, y + drop + 1, 0xff3969beu);
        bmp_rect(b, second + right, y + drop, 268 + right, y + drop + 1, 0xffed3f45u);
    }
}

#if defined(F30_HUD_LAYOUT_PREVIEW) || defined(F30_HUD_PLUS_WORKER)
enum { F30_LEFT = 25, F30_TOP = 18, F30_WIDTH = 200, F30_HEIGHT = 93 };

void mh_f30_frame(struct bmp *b, int rpm, char gear, const char *mode, int night, int minimal, int shift_stage, int rpm_max)
{
    static struct bmp source;
    int x, y;

    if (minimal)
        mh_f15_minimal_frame(&source, gear, mode, night);
    else {
        mh_wide_frame(&source, rpm, gear, mode, night, 1, rpm_max);
        if (shift_stage)
            mh_f15_shift_light(&source, MH_F15_SHIFT_LIGHT_TOP, shift_stage);
    }
    bmp_init(b, 250, 116, 0);
    for (y = 0; y < F30_HEIGHT; y++)
        for (x = 0; x < F30_WIDTH; x++)
            b->px[(F30_TOP + y) * b->w + F30_LEFT + x] = source.px[(y * 150 / F30_HEIGHT) * 286 + x * 286 / F30_WIDTH];
}

void mh_f30_crop_composite(const struct bmp *frame, const struct bmp *background, struct bmp *crop, int *left, int *top)
{
    int x, y, x0 = frame->w, y0 = frame->h, x1 = -1, y1 = -1;
    for (y = 0; y < frame->h; y++)
        for (x = 0; x < frame->w; x++) {
            const int pos = y * frame->w + x;
            if (frame->px[pos] == background->px[pos])
                continue;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    if (x1 < 0) {
        /* A transparent bitmap replaces the previous overlay when the whole band is unlit. */
        bmp_init(crop, 4, 4, 0);
        *left = *top = 0;
        return;
    }
    x0 &= ~3;
    crop->w = x1 + 1 - x0;
    crop->h = y1 + 1 - y0;
    for (y = 0; y < crop->h; y++)
        for (x = 0; x < crop->w; x++)
            crop->px[y * crop->w + x] = frame->px[(y + y0) * frame->w + x + x0];
    *left = x0;
    *top = y0;
}
#endif

#ifdef F30_HUD_LAYOUT_PREVIEW
void mh_f30_wide_preview(struct bmp *b, int minimal)
{
    const int bottom = F30_TOP + F30_HEIGHT;
    const int right = F30_LEFT + F30_WIDTH;
    mh_f30_frame(b, 4200, '3', "SPORT", 0, minimal, 0, SLP_REV_MAX_DEFAULT);
    /* A matching tick at both sides makes projection clipping apparent. */
    bmp_rect(b, F30_LEFT + 3, bottom - 8, F30_LEFT + 6, bottom - 3, 0xfff4f4f4u);
    bmp_rect(b, right - 6, bottom - 8, right - 3, bottom - 3, 0xfff4f4f4u);
}

int mh_f30_overlay_polygon(int rpm, int *xy)
{
    const int count = mh_band_poly(rpm, xy);
    int i;
    for (i = 0; i < count; i++) {
        const int x = 10 + (xy[2 * i] - 8) * 274 / 234;
        const int y = 10 + (xy[2 * i + 1] > 65 ? 65 : xy[2 * i + 1]);
        xy[2 * i] = F30_LEFT + x * F30_WIDTH / 286;
        xy[2 * i + 1] = F30_TOP + y * F30_HEIGHT / 150;
    }
    return count;
}

void mh_f30_overlay_bitmap(struct bmp *b, int rpm, int stage)
{
    static struct bmp background;
    int i;
    if (!background.w)
        mh_f30_frame(&background, 0, '3', "SPORT", 0, 0, 0, SLP_REV_MAX_DEFAULT);
    mh_f30_frame(b, rpm, '3', "SPORT", 0, 0, stage, SLP_REV_MAX_DEFAULT);
    for (i = 0; i < b->w * b->h; i++)
        if (b->px[i] == background.px[i])
            b->px[i] = 0;
}
#endif

/* Draw on the 286 x 150 surface, centred over the flat portion of the rev band. */
void mh_f15_shift_light(struct bmp *b, int y, int stage)
{
    const int centre = 170;
    const int above_bar = y == MH_F15_SHIFT_LIGHT_TOP;
    const int height = above_bar ? 10 : 7;
    const int reach = above_bar ? 84 : 54;
    const int pitch = above_bar ? 21 : 13;
    const int segment_width = above_bar ? 19 : 10;
    const int centre_half_width = above_bar ? 18 : 13;
    int pair, row;
    for (pair = 0; pair < 3 && pair < stage; pair++) {
        const u32 amber = 0xffff911fu;
        const int outside = reach - pair * pitch;
        for (row = 0; row < height; row++) {
            const int left = centre - outside + (height - 1 - row) / 2;
            const int right = 2 * centre - left;
            bmp_rect(b, left, y + row, left + segment_width, y + row + 1, amber);
            bmp_rect(b, right - segment_width, y + row, right, y + row + 1, amber);
        }
    }
    if (stage == 4)
        bmp_rect(b, centre - centre_half_width, y, centre + centre_half_width, y + height, 0xffff302bu);
}

static void fmt_bar(char *o, int p)
{
    if (p < 0) {
        o[0] = '-', o[1] = '.', o[2] = '-', o[3] = 0;
        return;
    }
    p += 5;
    o[0] = (char)('0' + dig((u32)p, 100u));
    o[1] = '.';
    o[2] = (char)('0' + dig((u32)p, 10u));
    o[3] = 0;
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

/* rpm x 100 at (x, y) on the slant (fitted to mh_rpm: 22.23 x - 28.46 y + 1594.8, rms 13 rpm) */
static int slant_r(int x, int y) { return 2223 * x - 2846 * y + 159480; }

int mh_band_poly(int rpm, int *xy)
{
    static const int sl[10] = { 15, 68, 49, 24, 53, 29, 21, 71, 15, 71 }; /* the slant, clockwise on screen */
    int n = 0, i;
    if (rpm <= 0)
        return 0;
    if (rpm < 2000) { /* the slant cut where r = rpm: keep the side with r <= rpm (Sutherland-Hodgman, one edge) */
        int lim = rpm * 100;
        for (i = 0; i < 5; i++) {
            int ax = sl[2 * i], ay = sl[2 * i + 1], bx = sl[(2 * i + 2) % 10], by = sl[(2 * i + 3) % 10];
            int ra = slant_r(ax, ay) - lim, rb = slant_r(bx, by) - lim;
            if (ra <= 0)
                xy[2 * n] = ax, xy[2 * n + 1] = ay, n++;
            if ((ra < 0 && rb > 0) || (ra > 0 && rb < 0)) { /* the crossing: a + (b - a) x ra / (ra - rb), rounded */
                int d = ra - rb;
                xy[2 * n] = ax + sl_sdiv((bx - ax) * ra * 2 + d, 2 * d);
                xy[2 * n + 1] = ay + sl_sdiv((by - ay) * ra * 2 + d, 2 * d);
                n++;
            }
        }
        return n >= 3 ? n : 0;
    }
    {
        int xr = sl_sdiv((rpm - 291) * 100 + 1633, 3267) + 1; /* r = 32.67 x + 291 on the flat part */
        static const int full[16] = { 15, 68, 49, 24, 52, 23, 0, 23, 0, 29, 53, 29, 21, 71, 15, 71 };
        if (xr < 53)
            xr = 53;
        if (xr > 236)
            xr = 236;
        for (i = 0; i < 16; i++)
            xy[i] = full[i];
        xy[6] = xy[8] = xr;
        return 8;
    }
}
