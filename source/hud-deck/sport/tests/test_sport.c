/* SPDX-License-Identifier: MIT */
/* Host test of sporthud.c: every call is one hud_call_ok() allows, the call buffer never fills, the gear logic; and a
   session written as test-channel lines (with "# snap <label>" marks) for tools/render_sport.py. */
#include <stdio.h>
#include <stdlib.h>
#include "sporthud.h"

static int fails, checks;
#define CHECK(c, ...)                         \
    do {                                      \
        checks++;                             \
        if (!(c)) {                           \
            fails++;                          \
            printf("FAIL " __VA_ARGS__);      \
            printf("\n");                     \
        }                                     \
    } while (0)

static struct sp_hud H;
static FILE *fo;
static int max_n;

static void flush(const char *what)
{
    int i;
    char b[256];
    if (H.n > max_n)
        max_n = H.n;
    CHECK(H.n < SP_MAX_CALLS - 1, "%s: %d calls, the buffer is nearly full", what, H.n);
    for (i = 0; i < H.n; i++) {
        CHECK(hud_call_ok(&H.c[i]), "%s: call %d not allowed", what, i);
        if (fo) {
            hud_format(&H.c[i], b);
            fprintf(fo, "%s\n", b);
        }
    }
    sp_reset(&H);
}
static void snap(const char *label)
{
    if (fo)
        fprintf(fo, "# snap %s\n", label);
}

/* the wide layout: gear and mode in 5/6, the rev line in lane buffer 9 */
static int wide_run(const char *out)
{
    int r, last = 0;
    fo = fopen(out, "w");
    g_hud_max = HUD_LANE_B; /* as the session raises it for the wide layout */
    sp_init(&H, 0, 0, 126, 77, 6, 8, 7);
    sp_full(&H, HUD_BUF_A, 0, 'N', "COMFORT");
    hud_switch(&H.c[H.n++], HUD_BUF_B, HUD_BUF_A);
    sp_bar_full(&H, HUD_LANE_A, 0);
    hud_switch(&H.c[H.n++], HUD_LANE_B, HUD_LANE_A);
    flush("wide set-up");
    snap("wide: N COMFORT 0");
    for (r = 800; r <= 6800; r += 600) {
        sp_target(&H, HUD_LANE_A);
        sp_band(&H, last, r);
        flush("wide rev");
        last = r;
        if (r == 3800) {
            sp_target(&H, HUD_BUF_A);
            sp_gear(&H, '2');
            sp_mode(&H, "SPORT+");
            flush("wide gear");
            snap("wide: 2 SPORT+ 3800");
        }
    }
    snap("wide: 2 SPORT+ 6800");
    sp_target(&H, HUD_LANE_A);
    sp_band(&H, last, 2500);
    sp_target(&H, HUD_BUF_A);
    sp_gear(&H, '3');
    sp_mode(&H, "ECO PRO");
    flush("wide down");
    snap("wide: 3 ECO PRO 2500");
    printf("%s: %d checks, %d failed (wide)\n", fails ? "FAILED" : "ok", checks, fails);
    fclose(fo);
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    static const int ratios[8] = { 657, 420, 282, 226, 173, 131, 108, 84 };
    int n_full;
    fo = argc > 1 ? fopen(argv[1], "w") : 0;
    /* second argument: "wide", "large" (mode drawn), "classic" (drawn 5x7); none: classic + text */
    sp_layout(argc > 2 ? (argv[2][0] == 'w' ? 2 : argv[2][0] == 'l' ? 1 : argv[2][0] == 's' ? 3 : argv[2][0] == 'm' ? 4 : argv[2][0] == 'i' ? 5 : argv[2][0] == 'p' ? 6 : 0) : 0);
    if (argc > 2 && argv[2][0] == 'w')
        return wide_run(argv[1]);
    if (getenv("TYRES")) {
        static const int pr[4] = { 230, 230, 240, 190 }, te[4] = { 28, 29, 31, 35 };
        if (getenv("BOXW"))
            sp_init(&H, 0, 0, atoi(getenv("BOXW")), atoi(getenv("BOXH")), 6, 8, 7);
        else if (getenv("BOX176"))
            sp_init(&H, 0, 0, 176, 126, 6, 8, 7); /* the cluster's screen (HUD in M View) */
        else
            sp_init(&H, 0, 0, 120, 72, 6, 8, 7);
        sp_tyres(&H, HUD_BUF_A, pr, te, 200);
        for (n_full = 0; n_full < H.n; n_full++) {
            char b[256];
            hud_format(&H.c[n_full], b);
            if (fo) fprintf(fo, "%s\n", b);
        }
        if (fo) fprintf(fo, "20e 00060005\n# snap tyres (%d shapes)\n", H.n);
        printf("tyres: %d calls\n", H.n);
        return 0;
    }
    if (getenv("BOXW"))
        sp_init(&H, 0, 0, atoi(getenv("BOXW")), atoi(getenv("BOXH")), 6, 8, 7);
    else if (getenv("BOX120"))
        sp_init(&H, 0, 0, 120, 72, 6, 8, 7); /* the size measured on the car at demo time */
    else if (getenv("BOXF30"))
        sp_init(&H, 0, 0, 120, 72, 6, 8, 7); /* the photo layout's box */
    else if (getenv("BOX176"))
        sp_init(&H, 0, 0, 176, 126, 6, 8, 7); /* the F30's measured 176 x 126 buffer */
    else
        sp_init(&H, 0, 0, 126, 77, 6, 8, 7);
    H.text_h = argc > 2 ? 0 : HUD_DIST;
    if (getenv("TEXT2")) {
        H.text_h = HUD_STREET;
        sp_layout_text(getenv("TEXTF") ? 2 : 1);
    }

    /* the set-up: everything into 5, switch 6 -> 5 */
    sp_full(&H, HUD_BUF_A, 0, 0, "");
    hud_switch(&H.c[H.n++], HUD_BUF_B, HUD_BUF_A);
    hud_vis(&H.c[H.n++], HUD_FRAME, 1);
    n_full = H.n;
    flush("set-up");
    snap("set-up: 0 rpm");
    sp_target(&H, HUD_BUF_A);
    sp_gear(&H, 'N');
    sp_mode(&H, H.text_h || argc > 2 ? "COMFORT" : "COMF");
    sp_band(&H, 0, 800);
    flush("idle");
    snap("idle N COMFORT 800");
    sp_gear(&H, '1');
    flush("gear");
    {
        int r, last = 800;
        for (r = 1000; r <= 6800; r += 300) {
            sp_band(&H, last, r);
            flush("rev up");
            last = r;
        }
        snap("1st, 6800 rpm");
        sp_band(&H, last, 4300);
        sp_gear(&H, '2');
        flush("upshift");
        snap("2nd, 4300 rpm");
        sp_mode(&H, H.text_h || argc > 2 ? "SPORT+" : "SPT+");
        sp_band(&H, 4300, 5600);
        flush("sport+");
        snap("2nd 5600 SPORT+");
        sp_band(&H, 5600, 1500);
        sp_gear(&H, 'D');
        flush("down");
        snap("D 1500 (mask on the slant)");
    }
    printf("shapes in 5 after the run: %d\n", sp_items(&H, HUD_BUF_A));
    /* a full redraw into 6 and the switch */
    sp_full(&H, HUD_BUF_B, 3500, '3', H.text_h || argc > 2 ? "ECO PRO" : "ECO");
    hud_switch(&H.c[H.n++], HUD_BUF_A, HUD_BUF_B);
    flush("redraw");
    snap("redraw: 3rd 3500 ECO PRO");
    sp_target(&H, HUD_BUF_B);
    sp_band(&H, 3500, 7000);
    sp_gear(&H, '8');
    sp_mode(&H, H.text_h || argc > 2 ? "SPORT" : "SPRT");
    flush("max");
    snap("8th 7000 SPORT");

    sp_grid(&H, HUD_BUF_A);
    hud_switch(&H.c[H.n++], HUD_BUF_B, HUD_BUF_A);
    flush("grid");
    snap("measuring grid");

    /* gear logic */
    CHECK(sp_gear_of(1, 800, 0, ratios, 8, 0) == 'N', "N");
    CHECK(sp_gear_of(3, 800, 0, ratios, 8, 0) == 'P', "P");
    CHECK(sp_gear_of(2, 900, 5, ratios, 8, 0) == 'R', "R");
    CHECK(sp_gear_of(4, 800, 0, ratios, 8, 0) == 'D', "D without a gear");
    CHECK(sp_gear_of(5, 800, 0, ratios, 8, 0) == '1', "5 = 1st (standing in D)");
    CHECK(sp_gear_of(7, 2600, 100, ratios, 8, '2') == '3', "7 = 3rd, whatever rpm / speed say");
    CHECK(sp_gear_of(12, 1300, 100, ratios, 8, 0) == '8', "12 = 8th");
    CHECK(sp_gear_of(-1, 3285, 50, ratios, 8, 0) == '1', "unknown: estimated 1st");
    CHECK(sp_gear_of(-1, 3500, 100, ratios, 8, 0) == 0, "unknown, between gears: nothing");
    CHECK(sp_gear_of(-1, 2000, -1, ratios, 8, 0) == 0, "nothing known: no gear");
    CHECK(sp_gear_of(0, 3285, 50, ratios, 8, '3') == 0, "car data with an unknown gear value: no guess");
    CHECK(sp_gear_of(14, 3285, 50, ratios, 8, 0) == 0, "an out-of-range gear value: no guess");
    CHECK(sp_gear_of(-1, 3285, 50, ratios, 0, 0) == 0, "estimate switched off (no ratios): no gear");
    {
        struct hud_call c;
        sp_text(&c, HUD_DIST, "SPORT+");
        CHECK(hud_call_ok(&c) && c.n == 5 + 12, "text call");
        sp_text(&c, HUD_FRAME, "X");
        CHECK(!hud_call_ok(&c), "no text on the panel");
        sp_text(&c, HUD_STREET, "");
        CHECK(hud_call_ok(&c) && c.n == 5, "empty text");
    }
    CHECK(sp_quant(3560) == 3500 && sp_quant(3570) == 3625 && sp_quant(9000) == 7000 && sp_quant(-5) == 0, "quant");
    printf("full draw: %d calls; most calls in one batch: %d\n", n_full, max_n);
    printf("%s: %d checks, %d failed\n", fails ? "FAILED" : "ok", checks, fails);
    if (fo)
        fclose(fo);
    return fails ? 1 : 0;
}
