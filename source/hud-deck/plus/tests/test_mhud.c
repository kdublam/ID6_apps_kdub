/* SPDX-License-Identifier: MIT */
#include "hudplus_plugin_ids.h"
#include "mhud.h"

static struct bmp limited, full, above, default_scale;

static int same_frame(const struct bmp *a, const struct bmp *b)
{
    int i;
    if (a->w != b->w || a->h != b->h)
        return 0;
    for (i = 0; i < a->w * a->h; i++)
        if (a->px[i] != b->px[i])
            return 0;
    return 1;
}

static void rev_frame(struct bmp *b, int f30, int rpm, int rpm_max)
{
    if (f30)
        mh_f30_frame(b, rpm, '3', "SPORT", 1, 0, 0, rpm_max);
    else
        mh_f15_frame(b, rpm, '3', "SPORT", 1, rpm_max);
}

int main(void)
{
    int f30, max;
    for (f30 = 0; f30 <= 1; f30++) {
        const int x = f30 ? 157 : 190;
        const int y = f30 ? 40 : 36;
        const int end_x = f30 ? 219 : 276;
        const int end_y = f30 ? 37 : 30;
        u32 end_line;
        rev_frame(&default_scale, f30, 0, SLP_REV_MAX_DEFAULT);
        end_line = default_scale.px[end_y * default_scale.w + end_x];
        if (!end_line)
            return 9 + f30;
        for (max = 4000; max <= 8000; max += 1000) {
            int row, column, yellow = 0, red = 0;
            rev_frame(&limited, f30, 0, max);
            if (limited.px[end_y * limited.w + end_x] != end_line)
                return 11 + f30;
            for (row = 0; row < 60; row++) {
                for (column = limited.w / 2; column < limited.w; column++) {
                    const u32 pixel = limited.px[row * limited.w + column];
                    yellow |= pixel == 0xffe6c21eu;
                    red |= pixel == 0xffe8282au;
                }
            }
            if (!yellow || !red)
                return 7 + f30;
            rev_frame(&limited, f30, max - 1000, max);
            rev_frame(&full, f30, max, max);
            rev_frame(&above, f30, 9500, max);
            if (same_frame(&limited, &full) || !same_frame(&full, &above))
                return 1 + f30;
        }
        rev_frame(&default_scale, f30, 4000, SLP_REV_MAX_DEFAULT);
        rev_frame(&limited, f30, 4000, 4500);
        if (!same_frame(&limited, &default_scale))
            return 3 + f30;
        rev_frame(&limited, f30, 4000, 4000);
        /* The same RPM reaches this pixel only on the shorter scale. */
        if (limited.px[y * limited.w + x] != 0xfff4f4f4u || default_scale.px[y * default_scale.w + x] == 0xfff4f4f4u)
            return 5 + f30;
    }
    return 0;
}
