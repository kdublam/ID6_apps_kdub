/* SPDX-License-Identifier: MIT */
#include "hud.h"

static void be16(u8 *o, int v)
{
    o[0] = (u8)((u32)v >> 8);
    o[1] = (u8)v;
}

void hud_vis(struct hud_call *c, u16 h, int on)
{
    c->fkt = HUD_SET_VISIBILITY;
    be16(c->p, h);
    c->p[2] = on ? 1 : 0;
    c->n = 3;
}

void hud_switch(struct hud_call *c, u16 hide, u16 show)
{
    c->fkt = HUD_SWITCH_VISIBILITY;
    be16(c->p, hide);
    be16(c->p + 2, show);
    c->n = 4;
}

void hud_remove_all(struct hud_call *c, u16 h)
{
    c->fkt = HUD_REMOVE_ALL;
    be16(c->p, h);
    c->n = 2;
}

void hud_fill(struct hud_call *c, u16 h, u8 colour)
{
    c->fkt = HUD_SET_FILL_COLOR;
    be16(c->p, h);
    c->p[2] = colour;
    c->n = 3;
}

void hud_line_width(struct hud_call *c, u16 h, u8 w)
{
    c->fkt = HUD_SET_LINE_WIDTH;
    be16(c->p, h);
    c->p[2] = w;
    c->n = 3;
}

void hud_rect(struct hud_call *c, u16 h, u16 item, int x0, int y0, int x1, int y1)
{
    const int pts[8] = { x0, y0, x1, y0, x1, y1, x0, y1 };
    int i;
    c->fkt = HUD_ADD_POLYGON;
    be16(c->p, h);
    be16(c->p + 2, item);
    c->p[4] = 3; /* filled */
    c->p[5] = 4;
    for (i = 0; i < 8; i++)
        be16(c->p + 6 + 2 * i, pts[i] & 0xffff);
    c->n = 22;
}

void hud_poly(struct hud_call *c, u16 h, u16 item, const int *xy, int n)
{
    int i;
    if (n > 22)
        n = 22;
    c->fkt = HUD_ADD_POLYGON;
    be16(c->p, h);
    be16(c->p + 2, item);
    c->p[4] = 3; /* filled */
    c->p[5] = (u8)n;
    for (i = 0; i < 2 * n; i++)
        be16(c->p + 6 + 2 * i, xy[i] & 0xffff);
    c->n = (u8)(6 + 4 * n);
}

void hud_text_empty(struct hud_call *c, u16 h)
{
    c->fkt = HUD_SET_TEXT;
    be16(c->p, h);
    c->p[2] = 0; /* encoding */
    c->p[3] = 0; /* terminator 0000 */
    c->p[4] = 0;
    c->n = 5;
}

void hud_two_bars(struct hud_call *c, u16 h, u16 item, int x0, int lx1, int rx0, int x1, int y0, int y1)
{
    const int pts[16] = { x0, y0, x1, y0, x1, y1, rx0, y1, rx0, y0, lx1, y0, lx1, y1, x0, y1 };
    int i;
    c->fkt = HUD_ADD_POLYGON;
    be16(c->p, h);
    be16(c->p + 2, item);
    c->p[4] = 3; /* filled */
    c->p[5] = 8;
    for (i = 0; i < 16; i++)
        be16(c->p + 6 + 2 * i, pts[i] & 0xffff);
    c->n = 38;
}

int hud_clear_seq(struct hud_call *c)
{
    hud_vis(&c[0], HUD_FRAME, 0);
    hud_remove_all(&c[1], HUD_BUF_A);
    hud_remove_all(&c[2], HUD_BUF_B);
    hud_text_empty(&c[3], HUD_STREET);
    hud_text_empty(&c[4], HUD_DIST);
    hud_text_empty(&c[5], HUD_UNIT);
    hud_vis(&c[6], HUD_STREET, 0);
    return 7;
}

u16 g_buf_a = 5, g_buf_b = 6;
int g_hud_max = 6; /* the highest handle allowed: raised only by the surface probe (sport.sh probe) */

int hud_call_ok(const struct hud_call *c)
{
    u16 h, h2;
    if (c->n < 2 || c->n > sizeof c->p)
        return 0;
    h = (u16)(c->p[0] << 8 | c->p[1]);
    if (h < HUD_FRAME || h > g_hud_max)
        return 0;
    switch (c->fkt) {
    case HUD_SET_VISIBILITY:
        return c->n == 3 && c->p[2] <= 1;
    case HUD_SWITCH_VISIBILITY:
        h2 = (u16)(c->p[2] << 8 | c->p[3]);
        /* F15 HUD Plus uses frame 3 and gives frame 1 back to navigation. */
        return c->n == 4 && ((g_hud_max == 22 && ((h == 1 && h2 == 3) || (h == 3 && h2 == 1))) ||
                            (h >= HUD_BUF_A && h2 >= HUD_BUF_A && h2 <= g_hud_max && h != h2));
    case HUD_SET_TEXT: /* UTF-16BE, up to 44 ASCII characters (the sport HUD's mode; empty to clear) */
        if (c->n < 5 || c->n > 5 + 2 * 44 || (c->n - 5) % 2 || c->p[2] || c->p[c->n - 2] || c->p[c->n - 1] || h < HUD_STREET || h > HUD_UNIT)
            return 0;
        for (h2 = 3; h2 + 1 < c->n - 2; h2 += 2)
            if (c->p[h2] || c->p[h2 + 1] < 0x20 || c->p[h2 + 1] > 0x7e)
                return 0;
        return 1;
    case HUD_SET_LINE_WIDTH:
    case HUD_SET_FILL_COLOR:
        return c->n == 3 && h >= HUD_BUF_A;
    case HUD_ADD_POLYGON: /* filled polygons, plus the F15 junction outline probe */
        if (c->p[4] == 2)
            return (h == 21 || h == 22) && c->p[5] >= 2 && c->p[5] <= 10 && c->n == 6 + 4 * c->p[5];
        return h >= HUD_BUF_A && c->p[4] == 3 && c->p[5] >= 3 && c->p[5] <= 10 && c->n == 6 + 4 * c->p[5];
    case HUD_REMOVE_ALL: /* also 5/6 while drawing on the big surfaces 19/20 (emptied there, the black Pi) */
        return c->n == 2 && (h >= HUD_BUF_A || h == 5 || h == 6);
    case HUD_SET_BAR_VALUE: /* scoped to the F15 junction bar probe */
        return h == 0x14 && c->n == 7 && !c->p[2] && !c->p[3] && !c->p[4] && c->p[6] == 2;
    }
    return 0;
}

void hud_format(const struct hud_call *c, char *b)
{
    static const char hx[] = "0123456789abcdef";
    u32 i, k = 0;
    b[k++] = hx[(c->fkt >> 8) & 15];
    b[k++] = hx[(c->fkt >> 4) & 15];
    b[k++] = hx[c->fkt & 15];
    b[k++] = ' ';
    for (i = 0; i < c->n && i < sizeof c->p; i++) {
        b[k++] = hx[c->p[i] >> 4];
        b[k++] = hx[c->p[i] & 15];
    }
    b[k] = 0;
}
