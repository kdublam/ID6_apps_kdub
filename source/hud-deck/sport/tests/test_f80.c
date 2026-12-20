/* SPDX-License-Identifier: MIT */
/* Host tests for the F80 bitmap HUD (src/mhud.c): the tyre-pressure units.
 *   cc -Isrc tests/test_f80.c src/mhud.c src/bitmap.c src/hud.c src/util.c -o out/test_f80 && out/test_f80 */
#include <stdio.h>
#include <string.h>
#include "mhud.h"

static int fails, checks;
#define CHECK(c, ...)                                   \
    do {                                                \
        checks++;                                       \
        if (!(c)) {                                     \
            fails++;                                    \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
        }                                               \
    } while (0)

static void pres(int p, int unit, const char *want)
{
    char o[8];
    mh_fmt_pres(o, p, unit);
    CHECK(!strcmp(o, want), "pressure %d unit %d: '%s', want '%s'", p, unit, o, want);
}

int main(void)
{
    /* tyre pressures come in bar x 100 (= kPa); no reading = dashes, never a number */
    pres(230, MH_BAR, "2.3");
    pres(234, MH_BAR, "2.3");
    pres(235, MH_BAR, "2.4");
    pres(230, MH_KPA, "230");
    pres(230, MH_PSI, "33");  /* 33.36 */
    pres(241, MH_PSI, "35");  /* 34.95 */
    pres(207, MH_PSI, "30");  /* 30.02 */
    pres(-1, MH_BAR, "-.-");
    pres(-1, MH_PSI, "--");
    pres(-1, MH_KPA, "--");

    printf("f80: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
