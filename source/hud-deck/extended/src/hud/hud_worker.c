/* ExtendedHUD worker (hud-sportbar-qnx), started by libExtendedHUD.so.
 *
 *   --dump [--trace pull|idle|sweep] [--rtt MS] [--seconds S]   host: simulate, print one JSON line per frame
 *   --get-size                                                  car: ask both images for their size, print answers
 *   --probe-sizes A-B                                           car: ImageGetSize in both forms ([h], 6WB [h][01]) for
 *                                                               every instance A..B: which exist on this cluster, how big
 *   --grid [--seconds S]                                        car: 32 markers over the canvas, column = width, row =
 *                                                               height: a photo shows which part of the image is visible
 *   --swatches FIRST [--seconds S]                              car: 16 colour swatches FIRST..FIRST+15
 *     [--swatch-n N [--swatch-pages P] [--swatch-line]]         ... or N big bars over the whole canvas, P pages of
 *                                                               --seconds each (FIRST, FIRST+N, ...), line colour
 *   --draw-parked [--seconds S] [--trace pull]                  car: demo sweep (or a trace, with gear), no engine data
 *   --draw-live --udp-port N [--collector PATH --host IP]       car: RPM and speed from a drive collector
 *
 * Common: --most-inst N (talk to 82/N; 82/02 may be the HUD on a 6WB car), --canvas WxH, --handles A,B, --static-handle N,
 * --palette b0,b1,y0,y1,r0,r1,ink, --settings FILE, --log (every call and answer to stderr).
 * --draw-live: --cameras PATH (cameras.txt, tools/cameras_build.py) with the GPS the plugin sends (geo_frame) gives the
 * speed-camera alert; --scene cam makes --dump and --draw-parked show a scripted pass instead (whole picture, then with the bar).
 * The split layout over the whole --canvas (strip on top, gear left and RPM right under it; --layout split is accepted, the
 * only one), --flash-ms N (0 = steady), --shift-hold MS (pull trace),
 * --shift-colour N (whole bar in N from the shift point), --backs fill|none|outline (unlit fields),
 * Undoing state an earlier run left in the terminal (it outlives us until the HUD sleeps): --hide H,H,... (SetVisibility 0,
 * e.g. 33,34,37,46 after grids, 26,27 for the 6WB text areas), --pen-reset (line colour 0 is refused with op F, width 0
 * accepted). CarPlay navigation lives on the feature/nav branch.
 * Car modes clear what they drew on exit. */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <spawn.h>

extern char **environ;

#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "drive_frame.h"
#include "hud_cam.h"
#include "hud_most.h"
#include "hud_gear.h"
#include "hud_scene.h"
#include "hud_sender.h"
#include "hud_strip.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum mode { M_NONE, M_DUMP, M_SIZE, M_PROBE, M_GRID, M_SWATCH, M_PARKED, M_LIVE };

static volatile sig_atomic_t g_run = 1;
static void on_signal(int s) { (void)s; g_run = 0; }

static struct {
    enum mode mode;
    const char *trace, *settings, *collector, *host, *cameras;
    int cam;   /* --scene cam */
    int red;   /* --red N: the red fill index for a test; 0 = the settings' red= */
    int rtt, seconds, udp_port, first, last, log, most_inst, container;
    int swatch_n, swatch_pages, swatch_line, trace_set, shift_hold, pen_reset, nhide;
    int in_flight, merge, gear_every, pipeline;   /* 0: the defaults (HUD_IN_FLIGHT, the layout's merging, the collector's) */
    uint16_t hide[8];
    const char *show;   /* how --grid/--swatches bring the image up: switch, set or both */
    hud_profile prof;
    hud_palette pal;
    hud_geom geom;
    hud_handles hh;
} o;

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000);
}

/* usleep is not in POSIX 2008, and QNX hides it under _POSIX_C_SOURCE 200809L. */
static void sleep_us(long us)
{
    struct timespec ts = { us / 1000000, us % 1000000 * 1000 };
    nanosleep(&ts, NULL);
}

static int parse_list(const char *s, int *out, int n)
{
    int i;
    char *end;
    for (i = 0; i < n; i++) {
        long v = strtol(s, &end, 10);
        if (end == s || v < 0 || v > 65535) return -1;
        out[i] = (int)v;
        if (i + 1 < n) {
            if (*end != ',') return -1;
            s = end + 1;
        } else if (*end) return -1;
    }
    return 0;
}

static int usage(void)
{
    fputs("usage: hud-worker (--dump | --get-size | --probe-sizes A-B | --grid | --swatches FIRST | --draw-parked |"
          " --draw-live --udp-port N) [--most-inst N]"
          " [--trace pull|idle|sweep] [--rtt MS] [--seconds S] [--canvas WxH] [--handles A,B]"
          " [--scene rpm|cam] [--static-handle N] [--palette b0,b1,y0,y1,r0,r1,ink] [--settings FILE] [--cameras PATH]"
          " [--collector PATH --host IP] [--show switch|set|both] [--container N] [--log]"
          " [--swatch-n N --swatch-pages P --swatch-line] [--layout split] [--flash-ms N] [--shift-hold MS]"
          " [--shift-colour N] [--backs fill|none|outline] [--pen-reset] [--hide H,H,...]"
          " [--in-flight N] [--pipeline] [--merge PTS] [--gear-every N] [--red N]\n", stderr);
    return 2;
}

static int parse_args(int argc, char **argv)
{
    int i, v[7];
    hud_profile_b58(&o.prof);
    hud_palette_default(&o.pal);
    hud_geom_split(&o.geom, 120, 72);
    hud_handles_default(&o.hh);
    o.show = "switch";
    o.trace = "pull";
    o.rtt = 10;
    o.seconds = 20;
    o.swatch_pages = 1;
    o.shift_hold = 320;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *n = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--dump")) o.mode = M_DUMP;
        else if (!strcmp(a, "--get-size")) o.mode = M_SIZE;
        else if (!strcmp(a, "--grid")) o.mode = M_GRID;
        else if (!strcmp(a, "--draw-parked")) o.mode = M_PARKED;
        else if (!strcmp(a, "--draw-live")) o.mode = M_LIVE;
        else if (!strcmp(a, "--log")) o.log = 1;
        else if (!strcmp(a, "--swatch-line")) o.swatch_line = 1;
        /* run 4 T0 left both images' pen at width 3 with a line colour; every later draw got outlines (the run-5 "shade") */
        else if (!strcmp(a, "--pen-reset")) o.pen_reset = 1;
        /* run 4 T1a-c left images 33/34, 37 and 46 visible over ours (the run-5 "shade"): SetVisibility(h, 0) first */
        else if (!strcmp(a, "--hide") && n) {
            char *e; const char *q = n;
            o.nhide = 0;
            while (*q && o.nhide < 8) {
                long h = strtol(q, &e, 10);
                if (e == q || h < 1 || h > 255) return usage();
                o.hide[o.nhide++] = (uint16_t)h;
                q = *e == ',' ? e + 1 : e;
                if (*e && *e != ',') return usage();
            }
            i++;
        }
        else if (!n) return usage();
        else if (!strcmp(a, "--swatches") && !parse_list(n, v, 1) && v[0] <= 240) { o.mode = M_SWATCH; o.first = v[0]; i++; }
        else if (!strcmp(a, "--probe-sizes") && sscanf(n, "%d-%d", &v[0], &v[1]) == 2 && v[0] >= 1 && v[1] >= v[0] &&
                 v[1] <= 255 && v[1] - v[0] < 64) { o.mode = M_PROBE; o.first = v[0]; o.last = v[1]; i++; }
        else if (!strcmp(a, "--most-inst") && !parse_list(n, v, 1) && v[0] <= 15) { o.most_inst = v[0]; i++; }
        else if (!strcmp(a, "--trace")) { o.trace = n; o.trace_set = 1; i++; }
        else if (!strcmp(a, "--swatch-n") && !parse_list(n, v, 1) && v[0] >= 1 && v[0] <= 8) { o.swatch_n = v[0]; i++; }
        else if (!strcmp(a, "--swatch-pages") && !parse_list(n, v, 1) && v[0] >= 1 && v[0] <= 32) { o.swatch_pages = v[0]; i++; }
        else if (!strcmp(a, "--layout") && !strcmp(n, "split")) i++;   /* the only layout; the plugin still passes it */
        else if (!strcmp(a, "--shift-colour") && !parse_list(n, v, 1) && v[0] <= 255) { o.pal.shift_on = (uint8_t)v[0]; i++; }
        else if (!strcmp(a, "--backs") && (!strcmp(n, "fill") || !strcmp(n, "none") || !strcmp(n, "outline"))) {
            o.pal.backs = !strcmp(n, "none") ? HUD_BACKS_NONE : !strcmp(n, "outline") ? HUD_BACKS_OUTLINE : HUD_BACKS_FILL; i++;
        }
        else if (!strcmp(a, "--flash-ms") && !parse_list(n, v, 1) && v[0] <= 5000) { o.prof.flash_ms = v[0]; i++; }
        else if (!strcmp(a, "--shift-hold") && !parse_list(n, v, 1) && v[0] <= 10000) { o.shift_hold = v[0]; i++; }
        else if (!strcmp(a, "--show") && (!strcmp(n, "switch") || !strcmp(n, "set") || !strcmp(n, "both"))) {
            o.show = n; i++;
        }
        else if (!strcmp(a, "--container") && !parse_list(n, v, 1) && v[0] >= 1 && v[0] <= 255) { o.container = v[0]; i++; }
        else if (!strcmp(a, "--scene") && (!strcmp(n, "rpm") || !strcmp(n, "cam"))) { o.cam = !strcmp(n, "cam"); i++; }
        else if (!strcmp(a, "--static-handle") && !parse_list(n, v, 1) && v[0] >= 1 && v[0] <= 255) {
            o.hh.static_h = (uint16_t)v[0]; o.hh.static_backs = 1; i++;
        }
        else if (!strcmp(a, "--rtt") && !parse_list(n, v, 1) && v[0] <= 2000) { o.rtt = v[0]; i++; }
        /* 2026-11-18 latency: calls awaiting an answer (the factory sends 3), points per merged polygon (0 = one per
           outline), and how often the collector reads the gearbox instead of the DME */
        else if (!strcmp(a, "--in-flight") && !parse_list(n, v, 1) && v[0] >= 1 && v[0] <= HUD_MAX_IN_FLIGHT) { o.in_flight = v[0]; i++; }
        else if (!strcmp(a, "--merge") && !parse_list(n, v, 1) && v[0] <= HUD_MAX_POINTS) { o.merge = v[0] ? v[0] : -1; i++; }
        else if (!strcmp(a, "--pipeline")) o.pipeline = 1;
        else if (!strcmp(a, "--gear-every") && !parse_list(n, v, 1) && v[0] >= 1 && v[0] <= 20) { o.gear_every = v[0]; i++; }
        else if (!strcmp(a, "--seconds") && !parse_list(n, v, 1) && v[0] >= 1 && v[0] <= 3600) { o.seconds = v[0]; i++; }
        else if (!strcmp(a, "--udp-port") && !parse_list(n, v, 1) && v[0] >= 1) { o.udp_port = v[0]; i++; }
        else if (!strcmp(a, "--settings")) { o.settings = n; i++; }
        else if (!strcmp(a, "--cameras")) { o.cameras = n; i++; }
        else if (!strcmp(a, "--red") && !parse_list(n, v, 1) && v[0] >= 0 && v[0] <= 255) { o.red = v[0]; i++; }
        else if (!strcmp(a, "--collector")) { o.collector = n; i++; }
        else if (!strcmp(a, "--host")) { o.host = n; i++; }
        else if (!strcmp(a, "--canvas") && sscanf(n, "%dx%d", &v[0], &v[1]) == 2 && v[0] > 0 && v[1] > 0 &&
                 v[0] <= 4096 && v[1] <= 4096) { hud_geom_split(&o.geom, v[0], v[1]); i++; }
        else if (!strcmp(a, "--handles") && !parse_list(n, v, 2) && v[0] >= 1 && v[0] <= 255 && v[1] >= 1 &&
                 v[1] <= 255) { o.hh.buf[0] = (uint16_t)v[0]; o.hh.buf[1] = (uint16_t)v[1]; i++; }
        else if (!strcmp(a, "--palette") && !parse_list(n, v, 7)) {
            o.pal.base_off = (uint8_t)v[0]; o.pal.base_on = (uint8_t)v[1]; o.pal.yellow_off = (uint8_t)v[2];
            o.pal.yellow_on = (uint8_t)v[3]; o.pal.red_off = (uint8_t)v[4]; o.pal.red_on = (uint8_t)v[5];
            o.pal.ink = (uint8_t)v[6]; i++;
        }
        else return usage();
    }
    if (o.mode == M_NONE || (o.mode == M_LIVE && !o.udp_port) || (o.collector && !o.host)) return usage();
    if (o.swatch_n && o.first + o.swatch_n * o.swatch_pages > 256) return usage();
    if (o.merge) o.geom.merge_pts = o.merge < 0 ? 0 : o.merge;
    return 0;
}

/* ---- traces: raw RPM and speed at time t ---- */

static const double k_ratio[6] = { 0, 5.0, 3.2, 2.143, 1.72, 1.314 };

static void trace_at(const char *name, uint32_t t, double *rpm, double *kph)
{
    if (!strcmp(name, "idle")) {
        uint32_t c = t % 3200;
        *rpm = c < 260 ? 760 + 2500 * sin(M_PI * c / 520.0) : 760 + 15 * sin(t / 90.0);
        *kph = 0;
    } else if (!strcmp(name, "sweep")) {
        double ph = (t % 8000) / 8000.0;
        *rpm = 800 + 6300 * (ph < .5 ? ph * 2 : 2 - ph * 2);
        *kph = 0;
    } else {
        /* Full-throttle pull 1st to 5th; the driver upshifts 320 ms after the shift point while the engine keeps
           revving toward the redline (B58: 7000), coast, repeat. */
        static const double rate[6] = { 0, 9000, 6200, 4300, 3300, 2500 };
        static uint32_t last = 0, hold = 0;
        static double r = 1500;
        static int gear = 1, phase = 0;
        uint32_t dt = t - last;
        double top = o.prof.shift + 60;
        last = t;
        if (phase == 0) { r += rate[gear] * dt / 1000.0; if (r >= top) { r = top; phase = 1; hold = (uint32_t)o.shift_hold; } }
        else if (phase == 1) {
            r += rate[gear] * dt / 1000.0;
            if (r > o.prof.redline) r = o.prof.redline;
            if (hold > dt) hold -= dt;
            else if (gear < 5) { gear++; r = r * k_ratio[gear] / k_ratio[gear - 1]; phase = 0; }
            else phase = 2;
        } else if (phase == 2) { r -= 2600 * dt / 1000.0; if (r <= 1500) { r = 1500; gear = 1; phase = 3; hold = 900; } }
        else { if (hold > dt) hold -= dt; else phase = 0; }
        *rpm = r;
        *kph = r / (k_ratio[gear] * 3.15) * 2.04 * 60 / 1000;
    }
}

/* ---- host simulation ---- */

typedef struct { uint16_t fkt; uint8_t p[2]; uint32_t due; } sim_answer;
static sim_answer g_sim[HUD_MAX_IN_FLIGHT * 4];
static unsigned g_nsim;
static uint32_t g_sim_now;

static int sim_send(void *u, const hud_call *c)
{
    (void)u;
    if (g_nsim >= sizeof g_sim / sizeof g_sim[0]) return -1;
    g_sim[g_nsim].fkt = c->fkt;
    memcpy(g_sim[g_nsim].p, c->p, 2);
    g_sim[g_nsim].due = g_sim_now + (uint32_t)o.rtt;
    g_nsim++;
    return 0;
}

/* ---- the drive story: what happens in a real car, for --dump --trace drive ---- */

enum ev_kind { EV_MODE, EV_FACTORY, EV_SPORT_BAR, EV_ALWAYS };

typedef struct { uint32_t at; enum ev_kind kind; int value; const char *text; } story_event;

static const story_event k_story[] = {
    {     0, EV_MODE, HUD_MODE_COMFORT, "Ignition on, Comfort: the HUD shows only the factory content" },
    { 14000, EV_MODE, HUD_MODE_SPORT, "Driving experience switch: Sport. The Sport Bar" },
    { 30000, EV_MODE, HUD_MODE_SPORT_PLUS, "Driving experience switch: Sport+" },
    { 48000, EV_ALWAYS, 1, "iDrive menu: Always show Sport Bar, on" },
    { 52000, EV_MODE, HUD_MODE_COMFORT, "Driving experience switch: Comfort. Always keeps the Sport Bar" },
    { 58000, EV_FACTORY, 1, "Factory navigation starts guidance: we give the HUD back" },
    { 64000, EV_FACTORY, 0, "Factory navigation finished" },
    { 68000, EV_ALWAYS, 0, "iDrive menu: Always show Sport Bar, off. Comfort: nothing of ours" },
    { 80000, EV_MODE, HUD_MODE_ECO_PRO, "Driving experience switch: Eco Pro" },
    { 84000, EV_SPORT_BAR, 0, "iDrive menu: Sport Bar, off" },
    { 92000, EV_MODE, HUD_MODE_SPORT_PLUS, "Driving experience switch: Sport+, still nothing" },
    {100000, EV_SPORT_BAR, 1, "iDrive menu: Sport Bar, on. Sport+ shows the bar again" },
};

static const char *mode_name(hud_drive_mode m)
{
    switch (m) {
    case HUD_MODE_COMFORT: return "Comfort";
    case HUD_MODE_SPORT: return "Sport";
    case HUD_MODE_SPORT_PLUS: return "Sport+";
    case HUD_MODE_ECO_PRO: return "Eco Pro";
    default: return "unknown";
    }
}

/* The gear blinks from the Shift point (owner 2026-11-18: only the gear, 6200..6600, default 6400): past it the next frame
   flips the digit once a phase has been drawn for BLINK_MS. That is one flip per frame at the run-6 rate (161 ms a frame);
   owner 2026-11-19: faster frames must not blink faster. Returns what to draw. */
enum { BLINK_MS = 160 };
typedef struct { int off, drawn; uint32_t at; } blink_state;

static hud_anim blink_view(const hud_anim *a, int blink_rpm, blink_state *k)
{
    hud_anim v = *a;
    v.gear_alert = blink_rpm > 0 && a->rpm >= blink_rpm;
    if (!v.gear_alert) k->off = k->drawn = 0;
    else if (k->drawn && (int32_t)(a->now_ms - k->at) >= BLINK_MS) { k->off = !k->off; k->drawn = 0; }
    if (v.gear_alert && k->off) v.gear = 0;
    return v;
}

/* A frame with the current phase went out: its BLINK_MS start from the first one. */
static void blink_drawn(const hud_anim *a, blink_state *k)
{
    if (!k->drawn) { k->drawn = 1; k->at = a->now_ms; }
}

static const char *scene_name(hud_scene s)
{
    return s == HUD_SCENE_RPM ? "rpm" : "none";
}

/* Cruise in Comfort and Eco Pro: 6th gear, a gentle wave around 1,900 rpm. */
static void cruise_at(uint32_t t, double *rpm, double *kph)
{
    *rpm = 1900 + 250 * sin(t / 2500.0);
    *kph = *rpm / (1.0 * 3.15) * 2.04 * 60 / 1000;
}

static void print_json_string(const char *s)
{
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') putchar('\\');
        putchar(*s);
    }
    putchar('"');
}

static void print_batch(uint32_t t, double rpm, int gear, hud_scene scene, const hud_batch *b, const hud_sender *s)
{
    unsigned i, k;
    printf("{\"t\":%u,\"scene\":\"%s\",\"rpm\":%.0f,\"gear\":%d,\"last_ms\":%u,\"calls\":[", t, scene_name(scene), rpm,
           gear, s->st.last_batch_ms);
    for (i = 0; i < b->n; i++) {
        printf("%s\"%03X:", i ? "," : "", b->call[i].fkt);
        for (k = 0; k < b->call[i].len; k++) printf("%02x", b->call[i].p[k]);
        putchar('"');
    }
    puts("]}");
}

static void print_event(uint32_t t, const story_event *e, const hud_settings *set, const hud_state *st)
{
    printf("{\"t\":%u,\"event\":", t);
    print_json_string(e->text);
    printf(",\"mode\":\"%s\",\"settings\":{\"sport_bar\":%d,\"always\":%d,\"cameras\":%d,\"shift_rpm\":%d},"
           "\"factory_nav\":%d}\n", mode_name(st->mode), set->sport_bar, set->always, set->cameras, set->shift_rpm,
           st->factory_nav);
}

static void apply_event(const story_event *e, hud_settings *set, hud_state *st)
{
    switch (e->kind) {
    case EV_MODE: st->mode = (hud_drive_mode)e->value; break;
    case EV_FACTORY: st->factory_nav = e->value; break;
    case EV_SPORT_BAR: set->sport_bar = e->value; break;
    case EV_ALWAYS: set->always = e->value; break;
    }
}

/* --scene cam: a camera passed at 90 km/h every 30 s, from 100 m before the warning distance (600 m at 500) to 80 m
   after it, so a pass takes longer from 800 m; odd passes with the Sport Bar (3200 rpm, 3rd), the limit 50 then 110. */
static uint32_t cam_pass_ms(int show_m)
{
    uint32_t pass = (uint32_t)(show_m + 180) * 40u;   /* ms at 25 m/s: 680 m = 27.2 s, padded to 30 s at 500 m */
    return pass < 30000u ? 30000u : pass;
}

static void cam_demo_at(uint32_t t, int show_m, int *dist, int *limit, int *with_bar)
{
    uint32_t pass = cam_pass_ms(show_m);
    *dist = show_m + 100 - (int)(t % pass) * 25 / 1000;
    *with_bar = (int)(t / pass % 2u);
    *limit = t / (2u * pass) % 2u ? 110 : 50;
}

static int cam_shown(int dist, int show_m) { return dist <= show_m && dist >= -HUD_CAM_PAST_M; }

/* The car's red for everything the owner asked red (2026-11-19), when settings red=N names one: the lit 6000+ zone, the
   gear's blink, the camera. */
static void apply_red(hud_palette *pal, const hud_palette *base, int red, int cam_orange)
{
    *pal = *base;
    if (red > 0) { pal->alert = (uint8_t)red; pal->red_on = (uint8_t)red; }
    if (cam_orange) pal->cam = 5;   /* orange (runs 2-3); the menu's Orange camera warning */
}

static void read_settings(hud_settings *st);

static int load_cameras(hud_cam *cams, int max)
{
    char *buf;
    FILE *f;
    long size;
    size_t n;
    int c;
    if (!o.cameras || !(f = fopen(o.cameras, "r"))) return 0;
    /* any size: a country's list (tools/cameras_sources.json) may run to a few hundred KB */
    if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0 ||
        !(buf = malloc((size_t)size + 1))) {
        fclose(f);
        return 0;
    }
    n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    c = hud_cams_parse(buf, n, cams, max);
    free(buf);
    fprintf(stderr, "[hud] cameras: %d from %s\n", c, o.cameras);
    return c;
}

/* One loop for every dump: the Sport Bar alone, the camera pass, or the drive story where the menu settings and the
   driving mode decide the scene, as hud_scene_select does in the car. */
static int run_dump(void)
{
    hud_sender s;
    hud_anim a;
    hud_batch b;
    hud_strip_key last_key;
    hud_settings set;
    hud_state st;
    hud_scene scene, last_scene = HUD_SCENE_NONE;
    int shown = 0, have_key = 0, story = !strcmp(o.trace, "drive"), drawn = 0, drawn_gear = 0, cam_key = -1;
    blink_state blink = { 0, 0, 0 };
    unsigned next_ev = 0;
    uint32_t t, end = (uint32_t)o.seconds * 1000u, frames = 0;
    hud_sender_init(&s, sim_send, NULL);
    if (o.in_flight) hud_sender_set_window(&s, (unsigned)o.in_flight);
    hud_sender_set_pipeline(&s, o.pipeline);
    hud_anim_reset(&a);
    hud_settings_default(&set);
    read_settings(&set);   /* --settings: cam_dist, cam_orange, red for the camera pass */
    memset(&st, 0, sizeof st);
    st.mode = HUD_MODE_COMFORT;
    if (story) end = 118000;
    else if (o.cam) end = 2u * cam_pass_ms(set.cam_dist);
    apply_red(&o.pal, &o.pal, o.red ? o.red : set.red, set.cam_orange);
    printf("{\"canvas\":[%d,%d],\"handles\":[%u,%u],\"rtt\":%d,\"story\":%d,\"cam_dist\":%d,\"cam_ink\":%u,"
           "\"profile\":[%d,%d,%d,%d],\"palette\":[%u,%u,%u,%u,%u,%u,%u]}\n",
           o.geom.canvas_w, o.geom.canvas_h, o.hh.buf[0], o.hh.buf[1], o.rtt, story, set.cam_dist, hud_cam_ink(&o.pal),
           o.prof.lo, o.prof.yellow, o.prof.red, o.prof.shift,
           o.pal.base_off, o.pal.base_on, o.pal.yellow_off, o.pal.yellow_on, o.pal.red_off, o.pal.red_on, o.pal.ink);
    if (o.hh.static_backs) {
        hud_batch_init(&b);
        hud_strip_static(&b, &o.prof, &o.pal, &o.geom, &o.hh);
        hud_sender_submit(&s, &b, 0);
        print_batch(0, 0, 0, HUD_SCENE_RPM, &b, &s);
    }
    for (t = 0; t < end; t++) {
        double rpm, kph;
        unsigned i;
        g_sim_now = t;
        while (story && next_ev < sizeof k_story / sizeof k_story[0] && k_story[next_ev].at <= t) {
            apply_event(&k_story[next_ev], &set, &st);
            print_event(t, &k_story[next_ev], &set, &st);
            next_ev++;
        }
        int cam_mode = 0, cam_dist = 0, cam_limit = 0, with_bar = 0;
        if (o.cam) cam_demo_at(t, set.cam_dist, &cam_dist, &cam_limit, &with_bar);
        if (o.cam) { rpm = 3200; kph = 90; }
        else if (story && st.mode != HUD_MODE_SPORT && st.mode != HUD_MODE_SPORT_PLUS) cruise_at(t, &rpm, &kph);
        else trace_at(story ? "pull" : o.trace, t, &rpm, &kph);
        hud_anim_step(&a, rpm, t);
        a.gear = hud_gear_estimate(rpm, kph);
        scene = story ? hud_scene_select(&set, &st) : HUD_SCENE_RPM;
        if (o.cam) {
            scene = with_bar ? HUD_SCENE_RPM : HUD_SCENE_NONE;
            cam_mode = cam_shown(cam_dist, set.cam_dist) ? (with_bar ? 1 : 2) : 0;
            if (!with_bar) a.gear = 0;
        }
        for (i = 0; i < g_nsim;)
            if (g_sim[i].due <= t) {
                sim_answer x = g_sim[i];
                memmove(&g_sim[i], &g_sim[i + 1], (g_nsim - i - 1) * sizeof g_sim[0]);
                g_nsim--;
                hud_sender_answer(&s, x.fkt, 0xC, x.p, 2, t);
            } else i++;
        hud_sender_tick(&s, t);
        /* A new frame only when the last one is done and the picture changed. */
        if (!hud_sender_ready(&s)) continue;
        hud_batch_init(&b);
        if (scene != last_scene) {   /* leaving a scene: take down what only it draws */
            if (scene == HUD_SCENE_NONE && drawn) { hud_strip_clear(&b, &o.hh); drawn = 0; }
            have_key = 0;
            last_scene = scene;
        }
        if (cam_mode == 2) {
            int key = (cam_limit+2) * 1000 + (cam_dist > 0 ? cam_dist / 10 : -1) + 1;
            if (key != cam_key) {
                if (hud_cam_frame(&b, &o.pal, &o.hh, cam_limit, cam_dist, set.cam_dist, &shown) > 0) drawn = 1;
                cam_key = key;
                have_key = 0;
            }
        } else if (o.cam && scene == HUD_SCENE_NONE && drawn) {
            hud_strip_clear(&b, &o.hh);
            drawn = 0;
            cam_key = -1;
        } else if (scene == HUD_SCENE_RPM) {
            hud_anim v = blink_view(&a, set.blink_rpm, &blink);
            hud_strip_key k;
            cam_key = -1;
            v.cam_limit = cam_mode == 1 ? cam_limit : 0;
            k = hud_strip_key_of(&o.prof, &o.geom, &v);
            if (!have_key || !hud_strip_key_equal(&k, &last_key)) {
                if (hud_strip_frame(&b, &o.prof, &o.pal, &o.geom, &o.hh, &v, &shown) > 0) drawn = 1;
                blink_drawn(&a, &blink);
                drawn_gear = v.gear;
                last_key = k;
                have_key = 1;
            }
        }
        if (b.n) {
            hud_sender_submit(&s, &b, t);
            print_batch(t, a.rpm, scene == HUD_SCENE_RPM ? drawn_gear : a.gear, scene, &b, &s);
            frames++;
        }
    }
    o.seconds = (int)(end / 1000);
    fprintf(stderr, "dump: %u frames in %d s (%.1f fps), batch %u ms last, %u ms max, %u timeouts\n",
            frames, o.seconds, frames / (double)o.seconds, s.st.last_batch_ms, s.st.max_batch_ms, s.st.timeouts);
    return 0;
}

/* ---- car ---- */

static uint32_t g_t0;   /* --log stamps every tx/rx with the ms since the worker started (car run 6 measures latency) */

static void log_call(void *u, const hud_call *c)
{
    char line[1024];
    (void)u;
    hud_call_format(c, line, sizeof line);
    fprintf(stderr, "[hud] tx %s t=%u\n", line, now_ms() - g_t0);
}

static int car_send(void *u, const hud_call *c)
{
    if (o.log) log_call(u, c);
    return hud_most_send(u, c);
}

static void pump(hud_sender *s)
{
    hud_answer ans[16];
    int i, n;
    uint32_t t = now_ms();
    while ((n = hud_most_poll(ans, 16)) > 0)
        for (i = 0; i < n; i++) {
            if (o.log || o.mode == M_SIZE || o.mode == M_PROBE) {
                int k;
                fprintf(stderr, "[hud] rx %03X op %X len %u:", ans[i].fkt, ans[i].op, ans[i].n);
                for (k = 0; k < ans[i].n; k++) fprintf(stderr, " %02x", ans[i].p[k]);
                fprintf(stderr, " t=%u\n", t - g_t0);
            }
            hud_sender_answer(s, ans[i].fkt, ans[i].op, ans[i].p, ans[i].n, t);
        }
    hud_sender_tick(s, t);
}

static void wait_idle(hud_sender *s, int ms)
{
    uint32_t until = now_ms() + (uint32_t)ms;
    while (!hud_sender_idle(s) && (int32_t)(until - now_ms()) > 0) {
        pump(s);
        sleep_us(2000);
    }
}

static int open_udp(int port)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_DGRAM, 0), on = 1;
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

/* spawn, not fork: QNX refuses fork() once a process has threads, and the MOST link has them by now (car run 6: the
   collector never started). diagnostic_worker.h does the same with QNX spawn(). */
static pid_t spawn_collector(void)
{
    char port[8], every[8];
    char *argv[11];
    pid_t pid = -1;
    snprintf(port, sizeof port, "%d", o.udp_port);
    snprintf(every, sizeof every, "%d", o.gear_every ? o.gear_every : 2);
    argv[0] = (char *)o.collector;
    argv[1] = "--host";
    argv[2] = (char *)o.host;
    argv[3] = "--udp-port";
    argv[4] = port;
    /* the real gear from the gearbox; speed is not drawn, so its request goes to the gear instead (2026-11-18) */
    argv[5] = "--gear";
    argv[6] = "--gear-every";
    argv[7] = every;
    argv[8] = "--no-speed";
    argv[9] = NULL;
    if (posix_spawn(&pid, o.collector, NULL, NULL, argv, environ) != 0) pid = -1;
    if (pid < 0) fprintf(stderr, "[hud] collector %s: %s\n", o.collector, strerror(errno));
    return pid;
}

static void read_settings(hud_settings *st)
{
    char buf[512];
    size_t n;
    FILE *f;
    if (!o.settings || !(f = fopen(o.settings, "r"))) return;
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    hud_settings_parse(st, buf, n);
}

/* Brings the freshly drawn back buffer up; the image calls come first so it shows complete. */
static void add_show(hud_batch *b)
{
    if (strcmp(o.show, "switch")) hud_set_visibility(b, o.hh.buf[1], 1);
    if (strcmp(o.show, "set")) hud_switch_visibility(b, o.hh.buf[0], o.hh.buf[1]);
    /* On the 6WB the cluster's whole nav picture sits in container 0x17 (JayJay3071/nbt-android-auto). */
    if (o.container) hud_set_visibility(b, (uint16_t)o.container, 1);
}

static int factory_guidance(void)
{
    char line[160];int state=0;FILE *f=fopen("/dev/shmem/huddeck-car","r");
    if(f){while(fgets(line,sizeof line,f))if(sscanf(line,"nav %d",&state)==1)break;fclose(f);}
    if(state>0)return 1;
    f=fopen("/dev/shmem/carplaymenu-routeguidance","r");
    if(!f)f=fopen("/var/iap/pps/routeguidance","r");
    if(f){while(fgets(line,sizeof line,f))if(sscanf(line,"route_state:n:%d",&state)==1)break;fclose(f);}
    return state==1||(state>=3&&state<=6);
}

static int run_car(void)
{
    hud_sender s;
    hud_batch b;
    hud_anim a;
    hud_settings set;
    hud_strip_key last_key;
    int shown = 0, have_key = 0, drawn = 0, fd = -1;
    blink_state blink = { 0, 0, 0 };
    pid_t child = -1;
    uint32_t start, next_stats, next_settings = 0;
    /* each value with the time it arrived (0 = never) and its source, as the collector and the plugin's CDS feed them */
    hud_live live;
    int cur_merge = -1, layout_merge = o.geom.merge_pts;
    uint32_t last_sample = 0, lag_sample = 0, lag_last = 0, lag_max = 0;
    unsigned lag_done = 0;
    int lag_wait = 0;
    double rpm = 0, kph = 0;
    enum hud_most_rc rc;
    static hud_cam cams[HUD_CAM_MAX];
    hud_cam_track trk;
    struct geo_frame geo;
    hud_palette pal_base = o.pal;
    int ncam = 0, cam_key = -1, cam_logged = -1, ink_red = -1, ink_orange = -1;
    uint32_t geo_at = 0, next_cam = 0, next_heading_log = 0;
    int nav_active=0, nav_was_active=0;
    hud_most_set_instance((uint8_t)o.most_inst);
    rc = hud_most_open(5000);
    if (rc != HUD_MOST_UP) {
        fprintf(stderr, "[hud] MOST open failed: %d (-1 no 82/00 target, -2 no server, -3 no DSI library)\n", (int)rc);
        hud_most_close();
        return 1;
    }
    fprintf(stderr, "[hud] 82/%02X up, host %04X\n", o.most_inst, hud_most_host());
    hud_sender_init(&s, car_send, NULL);
    if (o.in_flight) hud_sender_set_window(&s, (unsigned)o.in_flight);
    hud_sender_set_pipeline(&s, o.pipeline);
    hud_settings_default(&set);
    read_settings(&set);   /* the parked camera pass takes cam_dist and cam_orange from it too */
    hud_cam_track_init(&trk);
    memset(&geo, 0, sizeof geo);
    apply_red(&o.pal, &pal_base, o.red ? o.red : set.red, set.cam_orange);
    hud_anim_reset(&a);
    hud_live_init(&live);
    start = next_stats = g_t0 = now_ms();

    if (o.mode == M_SIZE) {
        hud_batch_init(&b);
        hud_get_size(&b, o.hh.buf[0]);
        hud_get_size(&b, o.hh.buf[1]);
        hud_sender_submit(&s, &b, now_ms());
        wait_idle(&s, 3000);
        fprintf(stderr, "[hud] get-size: %u answers, %u errors, %u timeouts\n", s.st.answers, s.st.errors, s.st.timeouts);
        hud_most_close();
        return s.st.answers ? 0 : 1;
    }
    if (o.mode == M_PROBE) {   /* both forms per instance; an unknown one answers an error or nothing */
        int h = o.first;
        while (h <= o.last && g_run) {
            hud_batch_init(&b);
            for (; h <= o.last && b.n + 2 <= HUD_MAX_CALLS; h++) {
                hud_get_size(&b, (uint16_t)h);
                hud_get_size_6wb(&b, (uint16_t)h);
            }
            hud_sender_submit(&s, &b, now_ms());
            wait_idle(&s, 8000);
        }
        fprintf(stderr, "[hud] probe-sizes %d..%d: %u answers, %u errors, %u timeouts. The rx C04 lines with op C/D carry"
                " [h](01)[w u16][h u16].\n", o.first, o.last, s.st.answers, s.st.errors, s.st.timeouts);
        hud_most_close();
        return s.st.answers ? 0 : 1;
    }
    if (o.mode == M_GRID) {
        hud_batch_init(&b);
        hud_grid(&b, o.hh.buf[1], &o.geom, o.pal.ink);
        add_show(&b);
        hud_sender_submit(&s, &b, now_ms());
        wait_idle(&s, 5000);
        fprintf(stderr, "[hud] grid on %ux%u: %u errors, %u timeouts. Photograph the HUD: columns grow wider to the right,"
                " rows taller downward.\n", o.geom.canvas_w, o.geom.canvas_h, s.st.errors, s.st.timeouts);
        while (g_run && (int32_t)(now_ms() - start) < o.seconds * 1000) { pump(&s); sleep_us(20000); }
        drawn = 1;
    }
    if (o.mode == M_SWATCH && o.swatch_n) {
        int page;
        for (page = 0; page < o.swatch_pages && g_run; page++) {
            int first = o.first + page * o.swatch_n;
            uint32_t t0 = now_ms();
            hud_batch_init(&b);
            hud_swatch_bars(&b, o.hh.buf[1], &o.geom, (uint8_t)first, o.swatch_n, o.swatch_line, o.pal.ink);
            if (page == 0) add_show(&b);
            hud_sender_submit(&s, &b, now_ms());
            wait_idle(&s, 5000);
            fprintf(stderr, "[hud] page %d at %.1f s: %s %d..%d left to right, %u ms, %u errors, %u timeouts\n",
                    page + 1, (now_ms() - start) / 1000.0, o.swatch_line ? "line colours" : "fill colours", first,
                    first + o.swatch_n - 1, s.st.last_batch_ms, s.st.errors, s.st.timeouts);
            while (g_run && (int32_t)(now_ms() - t0) < o.seconds * 1000) { pump(&s); sleep_us(20000); }
        }
        drawn = 1;
    } else if (o.mode == M_SWATCH) {
        hud_batch_init(&b);
        hud_swatches(&b, o.hh.buf[1], &o.geom, (uint8_t)o.first);
        add_show(&b);
        hud_sender_submit(&s, &b, now_ms());
        wait_idle(&s, 5000);
        fprintf(stderr, "[hud] swatches %d..%d: %u ms, %u errors, %u timeouts. Photograph the HUD.\n",
                o.first, o.first + 15, s.st.last_batch_ms, s.st.errors, s.st.timeouts);
        while (g_run && (int32_t)(now_ms() - start) < o.seconds * 1000) { pump(&s); sleep_us(20000); }
        drawn = 1;
    }
    if (o.mode == M_LIVE) {
        ncam = load_cameras(cams, HUD_CAM_MAX);
        if (o.collector) child = spawn_collector();
        fd = open_udp(o.udp_port);
        if (fd < 0) fprintf(stderr, "[hud] UDP port %d: %s\n", o.udp_port, strerror(errno));
    }
    if (o.mode == M_PARKED || o.mode == M_LIVE) {
        if (o.container || o.pen_reset || o.nhide) {
            int k;
            hud_batch_init(&b);
            for (k = 0; k < o.nhide; k++) hud_set_visibility(&b, o.hide[k], 0);
            if (o.pen_reset) {   /* colour first: 0 draws nothing, so the outline is gone even if a width is refused */
                hud_line_color(&b, o.hh.buf[0], 0);
                hud_line_color(&b, o.hh.buf[1], 0);
                hud_line_width(&b, o.hh.buf[0], 0);
                hud_line_width(&b, o.hh.buf[1], 0);
            }
            if (o.container) hud_set_visibility(&b, (uint16_t)o.container, 1);
            hud_sender_submit(&s, &b, now_ms());
            wait_idle(&s, 3000);
        }
        if (o.hh.static_backs) {
            hud_batch_init(&b);
            hud_strip_static(&b, &o.prof, &o.pal, &o.geom, &o.hh);
            hud_sender_submit(&s, &b, now_ms());
            wait_idle(&s, 3000);
        }
        while (g_run && (o.mode == M_LIVE || (int32_t)(now_ms() - start) < o.seconds * 1000)) {
            uint32_t t = now_ms();
            hud_scene scene = HUD_SCENE_RPM;
            int cam_mode = 0, cam_dist = 0, cam_limit = 0;   /* 1: badge with the bar, 2: the whole picture */
            if (o.mode == M_PARKED && o.cam) {
                int with_bar;
                cam_demo_at(t - start, set.cam_dist, &cam_dist, &cam_limit, &with_bar);
                rpm = 3200;
                a.gear = with_bar ? 3 : 0;
                scene = with_bar ? HUD_SCENE_RPM : HUD_SCENE_NONE;
                cam_mode = cam_shown(cam_dist, set.cam_dist) ? (with_bar ? 1 : 2) : 0;
            } else if (o.mode == M_PARKED) {
                trace_at(o.trace_set ? o.trace : "sweep", t - start, &rpm, &kph);
                a.gear = o.trace_set ? hud_gear_estimate(rpm, kph) : 0;
            } else {
                struct drive_frame f;
                hud_state st;
                union { struct drive_frame d; struct geo_frame g; unsigned char raw[64]; } in;
                ssize_t got;
                while (fd >= 0 && (got = recv(fd, &in, sizeof in, 0)) > 0) {
                    if (got == (ssize_t)sizeof in.g && in.g.magic == GEO_MAGIC) {   /* the car's position (plugin, CDS) */
                        geo = in.g;
                        geo_at = t ? t : 1;
                        continue;
                    }
                    if (got != (ssize_t)sizeof in.d) continue;
                    f = in.d;
                    if (f.rpm >= 0) last_sample = (uint32_t)f.sampled_ms;   /* the collector's CLOCK_MONOTONIC, same node */
                    if (hud_live_feed(&live, &f, t))
                        fprintf(stderr, "[hud] driving mode raw %d from %s: %s\n", f.mode_raw,
                                f.source == DRIVE_SRC_CDS ? "CDS" : "OBD", mode_name(hud_live_mode(&live, t)));
                }
                if ((int32_t)(t - next_settings) >= 0) {
                    read_settings(&set);
                    nav_active=factory_guidance();
                    next_settings = t + 1000;
                    if ((!o.red && set.red != ink_red) || set.cam_orange != ink_orange) {
                        ink_red = o.red ? ink_red : set.red;
                        ink_orange = set.cam_orange;
                        apply_red(&o.pal, &pal_base, o.red ? o.red : set.red, set.cam_orange);
                        have_key = 0;
                        cam_key = -1;
                        fprintf(stderr, "[hud] red: %d, camera colour: %u\n", o.red ? o.red : set.red, hud_cam_ink(&o.pal));
                    }
                    trk.show_m = set.cam_dist;
                    /* the latency knobs (car run 6 tunes them in settings.txt); a command-line value wins */
                    if (!o.in_flight && s.window != (unsigned)set.in_flight) {
                        hud_sender_set_window(&s, (unsigned)set.in_flight);
                        fprintf(stderr, "[hud] in flight: %u\n", s.window);
                    }
                    if (!o.merge && set.merge_pts != cur_merge) {
                        cur_merge = set.merge_pts;
                        o.geom.merge_pts = cur_merge < 0 ? layout_merge : cur_merge;
                        have_key = 0;
                        fprintf(stderr, "[hud] merge: %d points\n", o.geom.merge_pts);
                    }
                }
                hud_profile_for_shift(&o.prof, set.shift_rpm);
                memset(&st, 0, sizeof st);
                /* unknown (no source, or a value not mapped yet) counts as Comfort: the bar needs Always */
                st.mode = hud_live_mode(&live, t);
                st.factory_nav=nav_active;
                scene = hud_scene_select(&set, &st);
                a.gear = hud_live_gear(&live, t);
                rpm = hud_live_rpm(&live, t);
                /* The user may view the rev bar in Park and with no gear signal. */
                if (rpm < 0) {
                    hud_anim_reset(&a);
                    rpm = 0;
                }
                if (ncam && (int32_t)(t - next_cam) >= 0) {   /* the camera ahead, from the GPS (fresh only) */
                    hud_geo_fix fx;
                    fx.valid = set.cameras && geo_at && (uint32_t)(t - geo_at) < GEO_STALE_MS;
                    fx.lat_e6 = geo.lat_e6;
                    fx.lon_e6 = geo.lon_e6;
                    fx.heading = geo.heading >= 0 && geo.heading < 360 ? geo.heading : -1;
                    if (hud_cam_track_update(&trk, cams, ncam, &fx) && (trk.active ? trk.idx : -1) != cam_logged) {
                        cam_logged = trk.active ? trk.idx : -1;
                        fprintf(stderr, "[hud] camera %s: #%d %d m, limit %d, heading %d\n", trk.active ? "ahead" : "none",
                                trk.idx, trk.dist_m, trk.limit, trk.heading);
                    }
                    if (fx.valid && trk.track_heading >= 0 && (int32_t)(t - next_heading_log) >= 0) {
                        /* car run 8 G1: the CDS heading (after the CCW -> CW turn in hud_cds.c) against the GPS track */
                        fprintf(stderr, "[hud] heading: cds %d, track %d\n", fx.heading, trk.track_heading);
                        next_heading_log = t + 5000;
                    }
                    next_cam = t + 200;
                }
                /* only with the engine running (parked at home is not driving past a camera), never over the factory nav */
                if (trk.active && set.cameras && !st.factory_nav) {
                    cam_dist = trk.dist_m;
                    cam_limit = trk.kind == 2 ? -1 : trk.limit;
                    cam_mode = scene == HUD_SCENE_RPM && cam_limit > 0 ? 1 : 2;
                }
            }
            if (o.mode==M_LIVE && nav_active) {
                if(!nav_was_active){
                    /* Drop our pending frames while the factory route owns the HUD. */
                    hud_sender_init(&s,car_send,NULL);
                    hud_sender_set_pipeline(&s,o.pipeline);
                    hud_sender_set_window(&s,(unsigned)set.in_flight);
                    drawn=have_key=0;cam_key=-1;nav_was_active=1;
                }
                pump(&s);sleep_us(20000);continue;
            }
            nav_was_active=0;
            hud_anim_step(&a, rpm, t);
            pump(&s);
            if (hud_sender_ready(&s)) {
                if (cam_mode == 2) {   /* the whole picture: redrawn every 10 m (the bar), not every loop */
                    int key = (cam_limit+2) * 1000 + (cam_dist > 0 ? cam_dist / 10 : -1) + 1;
                    if (key != cam_key) {
                        hud_batch_init(&b);
                        if (hud_cam_frame(&b, &o.pal, &o.hh, cam_limit, cam_dist, set.cam_dist, &shown) > 0) {
                            hud_sender_submit(&s, &b, t);
                            drawn = 1;
                        }
                        cam_key = key;
                        have_key = 0;
                    }
                } else if (scene == HUD_SCENE_RPM) {
                    hud_anim v = blink_view(&a, set.blink_rpm, &blink);
                    hud_strip_key k;
                    cam_key = -1;
                    v.cam_limit = cam_mode == 1 ? cam_limit : 0;
                    k = hud_strip_key_of(&o.prof, &o.geom, &v);
                    if (!have_key || !hud_strip_key_equal(&k, &last_key)) {
                        hud_batch_init(&b);
                        if (hud_strip_frame(&b, &o.prof, &o.pal, &o.geom, &o.hh, &v, &shown) > 0) {
                            hud_sender_submit(&s, &b, t);
                            blink_drawn(&a, &blink);
                            /* lag: from the revs' sample to this frame's last answer */
                            if (o.mode == M_LIVE && a.have && !lag_wait) { lag_sample = last_sample; lag_done = s.st.done; lag_wait = 1; }
                        }
                        last_key = k;
                        have_key = drawn = 1;
                    }
                } else if (drawn) {
                    cam_key = -1;
                    hud_batch_init(&b);
                    hud_strip_clear(&b, &o.hh);
                    hud_sender_submit(&s, &b, t);
                    drawn = have_key = 0;
                }
            }
            if (lag_wait && s.st.done > lag_done) {
                lag_last = now_ms() - lag_sample;
                if (lag_last > lag_max) lag_max = lag_last;
                lag_wait = 0;
            } else if (lag_wait && hud_sender_idle(&s)) lag_wait = 0;   /* that frame failed */
            if ((int32_t)(t - next_stats) >= 0) {
                fprintf(stderr, "[hud] rpm %.0f gear %d: batches %u done %u replaced %u failed %u, calls %u answers %u "
                        "errors %u timeouts %u strays %u, batch %u ms (max %u), lag %u ms (max %u), gear raw %d mode %s\n",
                        a.rpm, a.gear, s.st.batches, s.st.done, s.st.replaced, s.st.failed, s.st.calls, s.st.answers,
                        s.st.errors, s.st.timeouts, s.st.strays, s.st.last_batch_ms, s.st.max_batch_ms, lag_last, lag_max,
                        live.gear_raw, mode_name(hud_live_mode(&live, t)));
                next_stats = t + 2000;
            }
            if (hud_most_alive() != 0) { fprintf(stderr, "[hud] MOST link lost\n"); break; }
            sleep_us(2000);
        }
    }
    if (drawn) {
        wait_idle(&s, 2000);
        hud_batch_init(&b);
        hud_strip_clear(&b, &o.hh);
        hud_sender_submit(&s, &b, now_ms());
        wait_idle(&s, 2000);
    }
    if (child > 0) { kill(child, SIGTERM); waitpid(child, NULL, 0); }
    if (fd >= 0) close(fd);
    hud_most_close();
    return 0;
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    if (parse_args(argc, argv)) return 2;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    /* A DSI send has no timeout; bound the whole run as the diagnostic workers do. */
    /* Run 3: the bars page through --seconds each; an alarm of one page killed S0f on page 5, uncleared. */
    if (o.mode != M_DUMP)
        alarm((unsigned)(o.mode == M_LIVE ? 0 : o.seconds * (o.mode == M_SWATCH && o.swatch_n ? o.swatch_pages : 1) + 30));
    return o.mode == M_DUMP ? run_dump() : run_car();
}
