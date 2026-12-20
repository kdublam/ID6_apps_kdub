/* SPDX-License-Identifier: MIT
 *
 * libshiftlight.so: the HUD shift light (steps 4 and 5), with its undo and a MOST trace. Runs on hu-omap (NBT Evo ID6,
 * QNX 6.5) as an LD_PRELOAD of /bin/cat: the constructor does the work and _exit()s, so cat itself never runs.
 * One MOST client (dsi.c): engine speed from the vehicle's 05.00 CD0 broadcast (or the DME's OBD 01 0C through the head
 * unit's tunnel while it is missing), and the bars on the HUD (HUDTerminal 82/00 at the cluster). Needs the HMI's library
 * path and DSI address (tools/run.sh sets them):
 *
 *   LD_LIBRARY_PATH=... DSI_IP_ADDRESS=... SL_SHIFT=3000 LD_PRELOAD=/var/opt/shiftlight-dev/libshiftlight.so /bin/cat
 *
 * SL_MODE=stages (default) the three-stage shift light (stages.h): white bars at both ends, then longer white bars, then
 *                        one orange bar across at SL_SHIFT, the only rpm setting. The white stages come SL_TIME1 and
 *                        SL_TIME2 before the shift point at the current climb rate, never more than 1,000 and 500 rpm
 *                        before it; an upshift goes straight to where the revs land (logic.h). Drawn ahead into pictures
 *                        5 and 6: the shift itself is one call.
 *    SL_SHIFT=3000 rpm  SL_PCT1=20  SL_PCT2=35 (% per side)  SL_WHITE=6  SL_SECONDS=120
 *    tuning: SL_TIME1=700 SL_TIME2=350 ms (0 0: fixed at 1,000 and 500 below)  SL_FALL=3000 rpm/s (a shift; 0 off)
 *            SL_RATE=300 ms (climb rate window)  SL_HYST=250 rpm  SL_LEAD=150 ms  SL_MINON=300 ms
 * SL_MODE=bar            the step 4 proof of concept: one bar, shown or hidden as the rpm crosses SL_ON.
 *    SL_ON=3000 rpm  SL_TOGGLE=frame (panel 1 on/off) | buffer (picture 6 on/off) | switch (SwitchVisibility 5 <-> 6)
 * both:  SL_SOURCE=auto (the 05.00 CD0 broadcast, OBD 01 0C while it is missing) | broadcast | obd
 *        SL_COLOUR=auto (SL_DAY=8 by day, SL_NIGHT=4 at night, from 05.00 C31) | a palette index (the orange)
 *        SL_X0=21 SL_X1=95 SL_Y0=0 SL_H=6  SL_VERBOSE=1 (every reading)
 *        They stop after SL_SECONDS, on Enter, or on SIGHUP/INT/TERM/PIPE, then leave the HUD as the BMW navigation does
 *        after a route.
 * SL_MODE=sport          the sport HUD (rev line, gear, drive mode; sporthud.h), by hand: see sp_session below.
 * SL_MODE=clear          only leaves the HUD as the BMW navigation does after a route (the undo), and exits.
 * SL_MODE=trace          logs every MOST message record the client receives, with times, for SL_SECONDS (default 60);
 *                        SL_RPM=1 (default) polls and logs rpm alongside, SL_TUNNEL=1 also logs the tunnel's own records.
 * SL_ALL=1               subscribe to every message notification (default on; needed for the broadcasts).
 * SL_DETACH=1            a drive run (tools/drive.sh): SIGHUP and SIGPIPE are ignored and stdin is not read, so it goes on
 *                        when the SSH session ends; SIGTERM, SL_SECONDS or a route ends it.
 * SL_FORCE=1             skips the checks for a route on the HUD.
 *
 * Read-only towards the car's computers: it listens to the rpm and day/night broadcasts; the only requests it can send
 * are OBD 01 0C to the DME (fallback) and one property Get of 05.00 C31. The only HUD calls are the ones
 * hud_call_ok() allows. It never draws while a CarPlay route guides (librghook's route file, ROUTE_FILE or ROUTE_FILE_OLD) or while another
 * client draws on 82/00 (the BMW navigation: drawing calls that are not ours, as st1ng's hud.h detects them); it then
 * stops at once without touching the HUD.
 */
#include "qnx.h"
#include "dsi.h"
#include "hud.h"
#include "logic.h"
#include "stages.h"
#include "gate.h"
#include "slplugin_ids.h"
#include "sporthud.h"
#include "bitmap.h"
#include "tvhud.h"
#include "mhud.h"
#ifdef HUDSIM
void sim_shown(int rpm); /* sim/sim_dsi.c: the revs of a drawn rev picture */
#endif

/* librghook's decoded CarPlay route: in RAM since st1ng's nbtevo-carplay-advanced 1.4.4, on the disk before (1.5.x
   removes the old one at start). Both read, as jdog-35's worker does since 2026-12-13 (068edcf, car-tested with 1.5.3) */
#define ROUTE_FILE "/dev/shmem/carplaymenu-routeguidance"
#define ROUTE_FILE_OLD "/var/iap/pps/routeguidance"
#define HUD_KEY 0x8200

static volatile int g_stop, g_stop_sig;
static volatile u32 g_alive_us;
static u32 g_t0;
static int g_force;

/* ---- environment -------------------------------------------------------------------------------------------------- */

static int g_bad_env;

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static const char *env_str(const char *name, const char *def)
{
    const char *s = getenv(name);
    return s && *s ? s : def;
}

static u32 env_num(const char *name, u32 def, u32 lo, u32 hi)
{
    const char *s = getenv(name);
    u32 v = 0;
    if (!s || !*s)
        return def;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || v > 100000u) {
            OUTF("shiftlight: %s must be a number from %u to %u\n", name, lo, hi);
            g_bad_env = 1;
            return def;
        }
        v = v * 10u + (u32)(*s - '0');
    }
    if (v < lo || v > hi) {
        OUTF("shiftlight: %s must be a number from %u to %u\n", name, lo, hi);
        g_bad_env = 1;
        return def;
    }
    return v;
}

static void tstamp(char *b, u32 t_us) { ms1(b, t_us - g_t0); }

/* ---- stopping: signals, Enter, the watchdog ----------------------------------------------------------------------- */

static void on_signal(int sig)
{
    g_stop_sig = sig;
    g_stop = 1;
}

/* SL_DETACH: the SSH session ending (the cable pulled) must not stop a drive run */
static void on_ignored_signal(int sig) { (void)sig; }

/* Enter stops it. End of input stops it too, unless it came at once (stdin is /dev/null). */
static void *stdin_thread(void *arg)
{
    char c;
    u32 t = now_us();
    long r;
    (void)arg;
    r = read(0, &c, 1);
    if (r > 0 || now_us() - t > 500000u)
        g_stop = 1;
    return 0;
}

static void kc_flush(void);

/* a DSI send has no timeout: never hang on the head unit */
static void *watchdog(void *arg)
{
    (void)arg;
    u32 k = 0;
    for (;;) {
        usleep(250000);
        if (++k % 8 == 0)
            kc_flush();
        if (us_since(g_alive_us, now_us()) > 20000000u) {
            out("shiftlight: watchdog: no progress for 20 s, exiting. If a bar stays on the HUD: SL_MODE=clear\n");
            _exit(3);
        }
    }
    return 0;
}

/* ---- the trace ring (filled on the DSI thread, printed on the main thread) --------------------------------------- */

#define TR_N 4096
struct tr_rec {
    u32 t_us, kind, flags, len;
    u16 tgt, src, fkt;
    u8 fb, inst, op, n;
    u8 p[24];
};
static struct tr_rec g_tr[TR_N];
static volatile u32 g_tr_w, g_tr_r, g_tr_lost;
static volatile int g_trace_on, g_trace_tunnel;

/* SL_DUMP=<dir>: every HUDTerminal picture call (82 Cxx) seen in the trace kept whole as <dir>/c<fkt>-<n>.bin, e.g. the
   BMW navigation's own arrow pictures (2026-12-02: they show on the HUD, so their bytes are the format the 6WA wants) */
static void trace_dump(const struct dsi_msg *m)
{
    static const char *dir;
    static int checked;
    static u32 n;
    char path[200];
    int fd;
    if (!checked) {
        checked = 1;
        dir = getenv("SL_DUMP");
    }
    if (!dir || !*dir || m->fb != 0x82 || (m->fkt & 0xF00) != 0xC00 || !m->len || n >= 400)
        return;
    snprintf(path, sizeof path, "%s/c%03x-%03u-op%x-%04x.bin", dir, m->fkt, n++, m->op, m->src);
    fd = open(path, QNX_O_WRONLY | QNX_O_CREAT | QNX_O_TRUNC, 0644);
    if (fd < 0)
        return;
    (void)write(fd, m->p, m->len);
    close(fd);
}

static void trace_push(const struct dsi_msg *m)
{
    struct tr_rec *r;
    u32 i, k;
    trace_dump(m);
    if (!g_trace_tunnel && m->fb == 0x06 && m->inst == 0xF0)
        return;
    if (g_tr_w - g_tr_r >= TR_N) {
        g_tr_lost++;
        return;
    }
    r = &g_tr[g_tr_w & (TR_N - 1)];
    r->t_us = m->t_us;
    r->kind = m->kind;
    r->flags = m->flags;
    r->len = m->len;
    r->tgt = m->tgt;
    r->src = m->src;
    r->fkt = m->fkt;
    r->fb = m->fb;
    r->inst = m->inst;
    r->op = m->op;
    k = m->len < sizeof r->p ? m->len : sizeof r->p;
    for (i = 0; i < k; i++)
        r->p[i] = m->p[i];
    r->n = (u8)k;
    SL_BARRIER();
    g_tr_w++;
}

/* ---- the cluster log (service and sport runs): every MOST message from or to the cluster (device 0x0101: 82.00 HUD,
   E0.00 its own block, 06.60) and every 82.xx / E0.xx call, kept on the DSI thread and appended to <SL_DIR>/kombi-log.txt
   by the watchdog thread every 2 s. To learn, with no extra test, how the navigation sets up the HUD's surfaces
   (82 200 CreateInstance / 22B FrameAddItem, at HMI start), how the entertainment / phone lists and warnings reach it,
   and what the head unit and the cluster send when the HUD view (standard / M View) or the drive mode changes. Our own
   drawing calls (82 201..22A, C03..C0A) and the answers to them are left out (kc_wanted). The
   previous run's log becomes kombi-log.old.txt. Read-only: nothing is sent for it. */
#define KC_N 2048
#define KC_P 64
struct kc_rec {
    u32 t_us, len;
    u16 tgt, src, fkt;
    u8 fb, inst, op, n;
    u8 p[KC_P];
};
static struct kc_rec g_kc[KC_N];
static volatile u32 g_kc_w, g_kc_done, g_kc_lost;
static volatile int g_kc_on;
static const char *g_dir;
static u16 g_frame2;     /* SP_BUFS' third number: another layout's frame to show (0: none) */
static int g_bufs_env;   /* SP_BUFS given by hand: the big-surface choice below is left alone */
static int g_big_off;    /* 1: surface 19 refused the drawing calls: the sport HUD stays on 5/6 */
static u32 g_big_t;      /* when it fell back */
static int g_big_soft;   /* the fall-back came from a refused clear (maybe every surface was gone, not just 19) */
static u32 g_dev_end_us; /* a hand run's end (run_sport), over set-ups again (SV_RESIZE, SV_FAIL) */

static int is_ours(u16 fkt, const u8 *p, u32 n, u32 now);
static u16 g_self;

/* Our own drawing calls and the cluster's answers to them are left out; another client's (the navigation's text and
   lists, e.g. the entertainment list) are kept. */
static int kc_wanted(const struct dsi_msg *m)
{
    if (m->fb == 0x82 && ((m->fkt >= 0x201 && m->fkt <= 0x22A) || (m->fkt >= 0xC03 && m->fkt <= 0xC0A))) {
        if (m->op >= 0xC || m->op == 0x9 || m->op == 0xF)
            return !g_self || m->tgt != g_self;
        return !is_ours(m->fkt, m->p, m->len, m->t_us);
    }
    return m->src == 0x0101 || m->tgt == 0x0101 || m->fb == 0x82 || m->fb == 0xE0;
}

static void kc_push(const struct dsi_msg *m)
{
    struct kc_rec *r;
    u32 i, k;
    if (g_kc_w >= KC_N) {
        g_kc_lost++;
        return;
    }
    r = &g_kc[g_kc_w];
    r->t_us = m->t_us;
    r->len = m->len;
    r->tgt = m->tgt;
    r->src = m->src;
    r->fkt = m->fkt;
    r->fb = m->fb;
    r->inst = m->inst;
    r->op = m->op;
    k = m->len < KC_P ? m->len : KC_P;
    for (i = 0; i < k; i++)
        r->p[i] = m->p[i];
    r->n = (u8)k;
    SL_BARRIER();
    g_kc_w++;
}

/* the records not yet in the file, appended (watchdog thread) */
static void kc_flush(void)
{
    char path[200], b[64 + 2 * KC_P + 8];
    u32 w = g_kc_w, i, j;
    int fd, n;
    if (!g_kc_on || !g_dir || g_kc_done >= w)
        return;
    snprintf(path, sizeof path, "%s/kombi-log.txt", g_dir);
    fd = open(path, QNX_O_WRONLY | QNX_O_CREAT | QNX_O_APPEND, 0666);
    if (fd < 0)
        return;
    for (i = g_kc_done; i < w; i++) {
        const struct kc_rec *r = &g_kc[i];
        n = snprintf(b, 64, "%9u.%03u  %04x>%04x  %02x.%02x  %03x op %x  n%u  ", r->t_us / 1000000u,
                     r->t_us / 1000u % 1000u, r->src, r->tgt, r->fb, r->inst, r->fkt, r->op, r->len);
        if (n < 0 || n > 63)
            n = 63;
        for (j = 0; j < r->n; j++)
            n += snprintf(b + n, 3, "%02x", r->p[j]);
        if (r->len > r->n)
            b[n++] = '+';
        b[n++] = '\n';
        write(fd, b, (unsigned long)n);
    }
    if (w >= KC_N && g_kc_done < KC_N) {
        n = snprintf(b, sizeof b, "kombi-log full (%u records); later ones not kept\n", KC_N);
        write(fd, b, (unsigned long)n);
    }
    close(fd);
    g_kc_done = w;
}

/* start the cluster log: the last one is kept as kombi-log.old.txt */
static void kc_start(const char *why)
{
    char a[200], o[200], b[160];
    int fd, n;
    if (!g_dir)
        return;
    snprintf(a, sizeof a, "%s/kombi-log.txt", g_dir);
    snprintf(o, sizeof o, "%s/kombi-log.old.txt", g_dir);
    unlink(o);
    rename(a, o);
    fd = open(a, QNX_O_WRONLY | QNX_O_CREAT | QNX_O_TRUNC, 0666);
    if (fd >= 0) {
        n = snprintf(b, sizeof b, "kombi-log (%s), clock %u s: time  src>tgt  fblock.inst  fkt op  len  data\n", why,
                     now_us() / 1000000u);
        write(fd, b, (unsigned long)n);
        close(fd);
    }
    g_kc_w = g_kc_done = g_kc_lost = 0;
    SL_BARRIER();
    g_kc_on = 1;
}

/* ---- HUD calls (main thread) and their answers (DSI thread) ------------------------------------------------------- */

static u16 g_hud;

/* Our calls come back to every client with the head unit's node address as the source (st1ng): a drawing call equal
   (function, length, payload hash) to one of our last 32 within 5 s is ours, not the BMW navigation. */
struct recent {
    u16 fkt;
    u32 n, h, t_us;
};
static struct recent g_recent[32];
static volatile u32 g_recent_n;

static volatile int g_call_wait, g_call_done, g_call_op;
static volatile u16 g_call_fkt;
static volatile u32 g_call_us;
static volatile u32 g_answers, g_errors, g_err_fkt, g_err_op, g_err_n;
static volatile u8 g_err_p[4];
static volatile int g_foreign;
static volatile u32 g_foreign_last_us, g_foreign_calls; /* the last other client's call, how many */
static volatile u16 g_foreign_src, g_foreign_tgt, g_foreign_fkt;
static volatile u8 g_foreign_op;
static volatile u32 g_dn_seen;
static volatile u8 g_foreign_p[8], g_foreign_n;
static u32 g_last_call_us;
static u32 g_gap_us = 20000u; /* between calls: st1ng's 20 ms ("like the navigation"); SL_GAP */
static int g_no_answers;

/* Vehicle data from FBlock 05.00 (device 0x5000 on this car), seen with SL_ALL (found 2026-11-19):
   CD0 Status: engine speed, u16 big-endian / 4, every ~100 ms, ~100 ms ahead of the OBD reading;
   C31 Status: day/night, 01 day, 02 night (follows the headlights; sent on a change, or when asked with a Get). */
#define VEH_KEY 0x0500
static u16 g_veh;
static volatile u32 g_bc_seq, g_bc_us;
static volatile int g_bc_rpm;
/* revs older than this are not shown (SP_RPM_STALE_MS, default 500: five missed CD0 readings at ~10 a second) */
static u32 g_rpm_stale_us = 500000u;
static volatile int g_night = -1; /* -1 unknown, 0 day, 1 night */
static volatile u32 g_night_seq;

static void note_sent(const struct hud_call *c)
{
    struct recent *r = &g_recent[g_recent_n & 31u];
    r->fkt = c->fkt;
    r->n = c->n;
    r->h = sl_hash(c->p, c->n);
    r->t_us = now_us() | 1u;
    SL_BARRIER();
    g_recent_n++;
}

static int is_ours(u16 fkt, const u8 *p, u32 n, u32 now)
{
    u32 h = sl_hash(p, n), i;
    for (i = 0; i < 32; i++) {
        const struct recent *r = &g_recent[i];
        if (r->t_us && r->fkt == fkt && r->n == n && r->h == h && now - r->t_us < 5000000u)
            return 1;
    }
    return 0;
}

/* ---- ImageAddBitmap (0xC05): a picture as NBT_RLE32 (bitmap.h) ------------------------------------------------------
   Payload [handle u16][x u16][y u16][4 header bytes][RLE32] (JayJay3071: header 01 01 00 <bitmap no.>, a wrong 4th byte
   is ErrorAck 06 04; the picture must be the surface's size). Waits for the answer (wait_ms) and returns its op, -1 none,
   -3 not sent, -4 too big. *bytes: the payload's size. */
static struct bmp g_bmp;
static int g_bmp_x, g_bmp_y; /* picture x, y on the surface (C05 header bytes 2..5) */
static u8 g_bmp_pay[0xF000];
static int g_bmp_rle16; /* SP_RLE16=1: NBT_RLE16 as the NBT's navigation codes it (Conti / the F80 6WA) */
static int g_bmp_nowait; /* 1: no wait for each segment's answer (only the last one's) */
static u32 g_bmp_gap = 20; /* ms after each segment */
static int g_bmp_seg; /* SP_SEG: data bytes per C05 call (0: one call) */
static u8 g_bmp_hdr[4] = { 3, 1, 0, 0 }; /* the F80 6WA takes type 03 (01 is refused 06 04) */
static u32 g_bmp_tx;

/* 0: the picture data right after the 4 header bytes (the Bosch way). Else a TGA file header first (18 bytes), as
   the Jade RLD flow expects ("the microcontroller decodes the TGA header": bpp, size), with this image descriptor
   byte (alpha bits | 0x20 for top-left origin), and g_bmp_tgatype as the TGA image type (10 RLE, 2 raw). */
static int g_bmp_tgahdr = -1, g_bmp_tgatype = 10;

/* the 6WA showed picture 1 of the RGB555 test (2026-12-02) upside down and only its left half, stretched:
   as if it took the data as 125 x 232, bottom row first, and scaled it to 250 x 116. g_bmp_geo pre-turns the
   picture: 0 as it is, 1 flipped, 2 = 125 x 232 bottom row first, 3 = 125 x 232 top row first. */
static int g_bmp_geo;
static struct bmp g_bmp_t;

static const struct bmp *bmp_geo(const struct bmp *b)
{
    int x, y, w2 = b->w >> 1, h2 = b->h << 1;
    struct bmp *t = &g_bmp_t;
    if (!g_bmp_geo)
        return b;
    if (g_bmp_geo == 1) {
        t->w = b->w;
        t->h = b->h;
        for (y = 0; y < b->h; y++)
            for (x = 0; x < b->w; x++)
                t->px[y * b->w + x] = b->px[(b->h - 1 - y) * b->w + x];
        return t;
    }
    t->w = w2;
    t->h = h2;
    for (y = 0; y < h2; y++) {
        int sy = g_bmp_geo == 2 ? b->h - 1 - (y >> 1) : y >> 1;
        for (x = 0; x < w2; x++)
            t->px[y * w2 + x] = b->px[sy * b->w + (x << 1)];
    }
    return t;
}

static int hud_bitmap_segments(int n, u32 wait_ms, u32 *bytes);
static int hud_bitmap(u16 h, const struct bmp *b, u32 wait_ms, u32 *bytes)
{
    /* Type with bit 7 set (0x83): the 6WA's own ImageAddBitmap code (KOMBI SWFL 000025A6 002.117.055, the handler at
       0x42432374, read 2026-12-02) takes the picture's width and height from the first 4 data bytes (u16 big-endian
       each) and stores them in the picture; without bit 7 it keeps the size it had. Header: handle, x, y (u16 BE),
       type, this segment (1..), segments in all, and one byte it does not read. Only handles 0x13/0x14 (19/20) take
       pictures there. */
    int wh = (g_bmp_hdr[0] & 0x80) != 0, off = (g_bmp_tgahdr >= 0 ? 28 : 10) + (wh ? 4 : 0);
    b = bmp_geo(b);
    int n = g_bmp_rle16 ? bmp_rle16nbt(b, g_bmp_pay + off, (int)sizeof g_bmp_pay - off)
                        : bmp_rle32(b, g_bmp_pay + off, (int)sizeof g_bmp_pay - off), i;
    u32 t;
    struct recent *r;
    if (n < 0)
        return -4;
    g_bmp_pay[0] = (u8)(h >> 8);
    g_bmp_pay[1] = (u8)h;
    for (i = 2; i < 6; i++)
        g_bmp_pay[i] = 0;
    g_bmp_pay[2] = (u8)(g_bmp_x >> 8);
    g_bmp_pay[3] = (u8)g_bmp_x;
    g_bmp_pay[4] = (u8)(g_bmp_y >> 8); /* X and Y: the 6WA places the picture there (0x42432374 -> 0x4242a222 / a26c) */
    g_bmp_pay[5] = (u8)g_bmp_y;
    for (i = 0; i < 4; i++)
        g_bmp_pay[6 + i] = g_bmp_hdr[i];
    if (wh) {
        g_bmp_pay[10] = (u8)(b->w >> 8);
        g_bmp_pay[11] = (u8)b->w;
        g_bmp_pay[12] = (u8)(b->h >> 8);
        g_bmp_pay[13] = (u8)b->h;
        n += 4;
        while (!g_bmp_rle16 && (n & 7) && 10 + n < (int)sizeof g_bmp_pay) /* the whole data (size + rows) padded to 8 bytes */
            g_bmp_pay[10 + n] = 0, n++;
    }
    if (wh && g_bmp_seg > 0) /* st1ng's C05 coding (nbtevo-carplay-advanced 2.0, tools/hud_c05.py): segments of <= 438 data bytes */
        return hud_bitmap_segments(n, wait_ms, bytes);
    if (g_bmp_tgahdr >= 0) {
        u8 *t = g_bmp_pay + 10;
        int f = g_bmp_fmt;
        for (i = 0; i < 18; i++)
            t[i] = 0;
        t[2] = (u8)g_bmp_tgatype;
        t[12] = (u8)b->w;
        t[13] = (u8)(b->w >> 8);
        t[14] = (u8)b->h;
        t[15] = (u8)(b->h >> 8);
        t[16] = f == BMPF_BGR24 ? 24 : (f >= BMPF_ARGB4444 && f <= BMPF_ARGB1555_LE) ? 16 : 32;
        t[17] = (u8)g_bmp_tgahdr;
        n += 18;
    }
    n += 10;
    if (bytes)
        *bytes = (u32)n;
    r = &g_recent[g_recent_n & 31u]; /* ours, when it comes back with the head unit's address */
    r->fkt = 0xC05;
    r->n = (u32)n;
    r->h = sl_hash(g_bmp_pay, (u32)n);
    r->t_us = now_us() | 1u;
    SL_BARRIER();
    g_recent_n++;
    g_call_done = 0;
    g_call_fkt = 0xC05;
    SL_BARRIER();
    g_call_wait = 1;
    t = now_us();
    if (dsi_send_tx(g_hud, 0x82, 0x00, 0xC05, HUD_OP_CALL, g_bmp_pay, (u32)n, g_bmp_tx) != 0) {
        g_call_wait = 0;
        return -3;
    }
    g_last_call_us = now_us();
    g_alive_us = g_last_call_us;
    if (!wait_ms)
        return 0;
    while (!g_call_done && now_us() - t < wait_ms * 1000u)
        usleep(2000);
    g_call_wait = 0;
    return g_call_done ? g_call_op : -1;
}

static u32 bmp_err(void);
/* g_bmp_pay holds the 10-byte header and n data bytes: send them as segments of g_bmp_seg data bytes, each call with the same
   header but byte 7 = this segment (1..) and byte 8 = segments in all (the 6WA's handler 0x42432374 appends them and draws when
   the last has come), waiting for each answer */
static int hud_bitmap_segments(int n, u32 wait_ms, u32 *bytes)
{
    static u8 seg[16 + 448];
    int per = g_bmp_seg > 438 ? 438 : g_bmp_seg, total = 0, k, i, op = -1, left;
    for (left = n; left > 0; left -= per) /* no division: the build has no division helper */
        total++;
    if (total > 255)
        return -4;
    if (bytes)
        *bytes = (u32)(n + 10 * total);
    for (k = 0; k < total; k++) {
        int len = n - k * per < per ? n - k * per : per;
        u32 t;
        for (i = 0; i < 10; i++)
            seg[i] = g_bmp_pay[i];
        seg[7] = (u8)(k + 1);
        seg[8] = (u8)total;
        for (i = 0; i < len; i++)
            seg[10 + i] = g_bmp_pay[10 + k * per + i];
        g_call_done = 0;
        g_call_fkt = 0xC05;
        SL_BARRIER();
        g_call_wait = 1;
        t = now_us();
        if (dsi_send_tx(g_hud, 0x82, 0x00, 0xC05, HUD_OP_CALL, seg, (u32)(10 + len), g_bmp_tx) != 0) {
            g_call_wait = 0;
            return -3;
        }
        g_last_call_us = now_us();
        g_alive_us = g_last_call_us;
        if (g_bmp_nowait && k + 1 < total) {
            g_call_wait = 0;
            op = 0;
        } else {
            while (!g_call_done && now_us() - t < (wait_ms ? wait_ms : 300) * 1000u)
                usleep(2000);
            g_call_wait = 0;
            op = g_call_done ? g_call_op : -1;
            if (op == HUD_OP_ERRORACK || op == HUD_OP_ERROR)
                return op;
        }
        if (g_bmp_gap)
            usleep(g_bmp_gap * 1000u);
    }
    return op;
}

/* the car (F80 6WA): tx 0 above ~2 KB is refused 0c 01, and the next message after that is refused 0c 01 too
   (its reassembly still busy); so tx 1, and up to 3 tries while the answer is a segmentation error */
static int hud_bitmap_try(u16 h, const struct bmp *b, u32 wait_ms, u32 *bytes)
{
    int op = -1, k;
    for (k = 0; k < 3; k++) {
        op = hud_bitmap(h, b, wait_ms, bytes);
        if (!((op == HUD_OP_ERRORACK || op == HUD_OP_ERROR) && (bmp_err() >> 8) == 0x0C))
            break;
        g_bmp_tx = 1;
        usleep(300000);
    }
    return op;
}

/* an ErrorAck's code and info: HUDTerminal puts the handle first (00 05 06 04), the network layer does not (0c 01) */
static u32 bmp_err(void)
{
    if (g_err_p[0] == 0 && g_err_n >= 4)
        return (u32)g_err_p[2] << 8 | g_err_p[3];
    return (u32)g_err_p[0] << 8 | g_err_p[1];
}


/* the scan's ImageGetSize answers (on_msg fills, run_sport reads) */
#define SCAN_MAX 512
struct scan_ans {
    u8 inst, op, len, p[8];
};
static struct scan_ans g_scan[SCAN_MAX];
static volatile u32 g_scan_n;
static volatile int g_scan_on;

/* the vehicle FBlock's answers to our Gets (SP_RDC): the tyre data hunt (05.00 C09: four tyre temperatures on an A90) */
static volatile int g_rdc_on;
/* the tyres (05.00 C02 pressures?, C09 temperatures; 4 x u16 FL FR RL RR, FFFE none): the last answers, 0 = never */
static volatile u16 g_tyre_p[4], g_tyre_t[4];
static volatile u32 g_tyre_p_us, g_tyre_t_us;
static volatile u32 g_rdc_n;
static struct { u16 fkt; u8 op, len, p[24]; } g_rdc[64];
static void on_msg(const struct dsi_msg *m)
{
    int normal = m->kind == 2 && !(m->flags >= 4 && m->flags <= 9); /* not the send status of a message of ours */
    if (g_trace_on)
        trace_push(m);
    if (g_kc_on && kc_wanted(m))
        kc_push(m);
    /* day/night as the HMI tells CarPlay (24.70 CD7, 00 day, 01 night) and as the vehicle sends it (05.00 C31) */
    if ((m->fb == 0x24 && m->inst == 0x70 && m->fkt == 0xCD7) || (m->fb == 0x05 && m->fkt == 0xC31))
        g_dn_seen++;
    if (g_rdc_on && m->fb == 0x05 && m->inst == 0x00 && normal && m->fkt != 0xCD0 && m->fkt >= 0xC00 && m->fkt <= 0xCFF &&
        m->op >= 0xC) {
        u32 k = g_rdc_n, i;
        if (k < 64) {
            g_rdc[k].fkt = m->fkt;
            g_rdc[k].op = m->op;
            g_rdc[k].len = (u8)(m->len < 24 ? m->len : 24);
            for (i = 0; i < g_rdc[k].len; i++)
                g_rdc[k].p[i] = m->p[i];
            SL_BARRIER();
            g_rdc_n = k + 1;
        }
    }
    if (m->fb == 0x05 && m->inst == 0x00 && m->op == 0xC && normal && g_veh && m->src == g_veh) {
        if (m->fkt == 0xCD0 && m->len >= 2) {
            g_bc_rpm = (m->p[0] << 8 | m->p[1]) >> 2;
            g_bc_us = m->t_us;
            SL_BARRIER();
            g_bc_seq++;
        } else if ((m->fkt == 0xC02 || m->fkt == 0xC09) && m->len >= 8) {
            volatile u16 *d = m->fkt == 0xC02 ? g_tyre_p : g_tyre_t;
            u32 i;
            for (i = 0; i < 4; i++)
                d[i] = (u16)(m->p[2 * i] << 8 | m->p[2 * i + 1]);
            SL_BARRIER();
            if (m->fkt == 0xC02)
                g_tyre_p_us = m->t_us | 1;
            else
                g_tyre_t_us = m->t_us | 1;
        } else if (m->fkt == 0xC31 && m->len >= 1 && (m->p[0] == 1 || m->p[0] == 2)) {
            int n = m->p[0] == 2;
            if (n != g_night) {
                g_night = n;
                SL_BARRIER();
                g_night_seq++;
            }
        }
        return;
    }
    if (m->fb == 0x82 && m->fkt == 0xC04 && g_scan_on && m->tgt == g_self && m->op >= HUD_OP_ERRORACK) { /* ImageGetSize answers: the scan */
        u32 k = g_scan_n;
        if (k < SCAN_MAX) {
            u32 i;
            g_scan[k].inst = m->inst;
            g_scan[k].op = m->op;
            g_scan[k].len = (u8)(m->len < 8 ? m->len : 8);
            for (i = 0; i < g_scan[k].len; i++)
                g_scan[k].p[i] = m->p[i];
            SL_BARRIER();
            g_scan_n = k + 1;
        }
    }
    if (m->fb != 0x82 || m->inst != 0x00)
        return;
    if (g_hud && m->src == g_hud && m->tgt == g_self && m->op >= HUD_OP_ERRORACK) { /* an answer to us */
        if (m->op != HUD_OP_RESULTACK && m->op != HUD_OP_ERRORACK && m->op != HUD_OP_ERROR)
            return; /* ProcessingAck and the like: the result follows */
        if (m->op == HUD_OP_RESULTACK) {
            g_answers++;
        } else {
            u32 i;
            g_err_fkt = m->fkt;
            g_err_op = m->op;
            g_err_n = m->len < 4 ? m->len : 4;
            for (i = 0; i < g_err_n; i++)
                g_err_p[i] = m->p[i];
            g_errors++;
        }
        if (g_call_wait && !g_call_done && m->fkt == g_call_fkt) {
            g_call_op = m->op;
            g_call_us = m->t_us;
            SL_BARRIER();
            g_call_done = 1;
        }
        return;
    }
    /* another client's drawing (not ImageGetSize C04: a read-only question; st1ng's CarPlay client asks it at every
       start, without a route) */
    if (m->op <= 8 && m->src != g_self && normal &&
        ((m->fkt >= 0x200 && m->fkt <= 0x22B) || (m->fkt >= 0xC03 && m->fkt <= 0xC09 && m->fkt != 0xC04)) &&
        !is_ours(m->fkt, m->p, m->len, m->t_us)) {
        g_foreign_last_us = m->t_us | 1u;
        g_foreign_calls++;
        if (!g_foreign) {
            u32 i;
            g_foreign_src = m->src;
            g_foreign_tgt = m->tgt;
            g_foreign_fkt = m->fkt;
            g_foreign_op = m->op;
            g_foreign_n = (u8)(m->len < 8 ? m->len : 8);
            for (i = 0; i < g_foreign_n; i++)
                g_foreign_p[i] = m->p[i];
            SL_BARRIER();
            g_foreign = 1;
        }
    }
}

/* One call to the HUDTerminal, at least 20 ms after the last one (like the navigation: one at a time, no bursts).
   wait_ms 0: don't wait (the hook stamps the answer: g_call_done, g_call_us). Returns the answer's op (D: done), 0 when not
   waited, -1 no answer in time, -2 not allowed, -3 not sent. */
static int hud_send(const struct hud_call *c, u32 wait_ms, u32 *sent_us, u32 *lat_us)
{
    u32 t, gap;
    if (!hud_call_ok(c)) {
        char b[256];
        hud_format(c, b);
        OUTF("shiftlight: refused to send %s\n", b);
        return -2;
    }
    t = now_us();
    gap = t - g_last_call_us;
    if (g_last_call_us && gap < g_gap_us)
        usleep(g_gap_us - gap);
    note_sent(c);
    g_call_done = 0;
    g_call_fkt = c->fkt;
    SL_BARRIER();
    g_call_wait = 1;
    t = now_us();
    if (dsi_send(g_hud, 0x82, 0x00, c->fkt, HUD_OP_CALL, c->p, c->n) != 0) {
        g_call_wait = 0;
        return -3;
    }
    g_last_call_us = now_us();
    g_alive_us = g_last_call_us;
    if (sent_us)
        *sent_us = t;
    if (!wait_ms || g_no_answers)
        return 0;
    while (!g_call_done && now_us() - t < wait_ms * 1000u)
        usleep(2000); /* answers take 40..300 ms: 2 ms steps halve the wake-ups (NBT load, audit 2026-12-10) */
    g_call_wait = 0;
    if (!g_call_done)
        return -1;
    if (lat_us)
        *lat_us = g_call_us - t;
    return g_call_op;
}

static u32 g_setup_lat[24];
static u32 g_setup_n;

/* Calls in order, each waiting for its answer (1 s). Without answers: once, then on by time only. */
static int hud_seq(const struct hud_call *c, int n, const char *what)
{
    int i, op;
    u32 lat;
    char b[256];
    for (i = 0; i < n; i++) {
        op = hud_send(&c[i], 1000, 0, &lat);
        if (op == -1) {
            if (!g_no_answers)
                out("shiftlight: no answer from the cluster within 1 s: going on without waiting for answers\n");
            g_no_answers = 1;
            continue;
        }
        if (op < -1)
            return -1;
        if (op == HUD_OP_ERRORACK || op == HUD_OP_ERROR) {
            hud_format(&c[i], b);
            OUTF("shiftlight: %s: the cluster refused %s (op %x, %u bytes: %02x %02x %02x %02x)\n", what, b, op,
                 g_err_n, g_err_p[0], g_err_p[1], g_err_p[2], g_err_p[3]);
            return -1;
        }
        if (op == HUD_OP_RESULTACK && g_setup_n < sizeof g_setup_lat / sizeof g_setup_lat[0])
            g_setup_lat[g_setup_n++] = lat;
    }
    return 0;
}

/* The HUD as the BMW navigation leaves it after a route: panel off first (nothing can flash up), both pictures emptied,
   picture 6 the visible one, the texts emptied, the street text hidden. */
static int clear_hud(void)
{
    struct hud_call s[8], c[16];
    int n = hud_clear_seq(s), k = 0, i;
    c[k++] = s[0]; /* panel off */
    c[k++] = s[1]; /* 5 emptied */
    c[k++] = s[2]; /* 6 emptied */
    hud_vis(&c[k++], HUD_BUF_A, 0);
    hud_vis(&c[k++], HUD_BUF_B, g_buf_a == 5);
    if (g_buf_a != 5) { /* the big surfaces 19/20: 5 and 6 emptied and hidden too (their frame made the black Pi over 19) */
        hud_remove_all(&c[k++], 5);
        hud_remove_all(&c[k++], 6);
        hud_vis(&c[k++], 5, 0);
        hud_vis(&c[k++], 6, 0);
    }
    for (i = 3; i < n; i++)
        c[k++] = s[i];
    return hud_seq(c, k, "clear");
}

/* A CarPlay route guiding, as st1ng's HUD client decides it: librghook's file says route_state 1 (route active),
   5 (recalculating) or 6 (heading to the route). The file also exists with route_state 0 while a guidance app such as
   Waze is open without a route (car, 2026-11-19). There but unreadable: treated as guiding. */
static int route_file_active(const char *path)
{
    static const char key[] = "route_state:n:";
    char b[512];
    long n, i, k;
    int fd = open(path, QNX_O_RDONLY), rs = -1;
    if (fd < 0)
        return 0;
    n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0)
        return 1;
    b[n] = 0;
    for (i = 0; i + (long)sizeof key - 1 <= n && rs < 0; i++) {
        for (k = 0; key[k] && b[i + k] == key[k]; k++)
            ;
        if (!key[k]) {
            rs = 0;
            for (k = i + (long)sizeof key - 1; b[k] >= '0' && b[k] <= '9' && rs < 1000; k++)
                rs = rs * 10 + (b[k] - '0');
        }
    }
    return rs < 0 || rs == 1 || rs == 5 || rs == 6;
}

static int route_active(void)
{
    return route_file_active(ROUTE_FILE) || route_file_active(ROUTE_FILE_OLD);
}

static int start_client(int need_hud)
{
    int rc = dsi_start("shiftlight", 3000);
    u32 t;
    char a[16];
    if (rc != DSI_UP) {
        OUTF("shiftlight: %s\n", dsi_why());
        return -1;
    }
    g_self = dsi_self();
    t = now_us();
    while (!(g_hud = dsi_host_of(HUD_KEY)) && need_hud && now_us() - t < 3000000u) {
        g_alive_us = now_us();
        usleep(20000);
    }
    g_veh = dsi_host_of(VEH_KEY);
    tstamp(a, now_us());
    if (g_hud)
        OUTF("shiftlight: %s ms: MOST client device 0x%04x, HUDTerminal 82/00 at device 0x%04x\n", a, g_self, g_hud);
    else
        OUTF("shiftlight: %s ms: MOST client device 0x%04x, no HUDTerminal 82/00 in the registry\n", a, g_self);
    if (need_hud && !g_hud) {
        dsi_stop();
        return -1;
    }
    return 0;
}

/* 2 s quiet on 82/00 from other clients, and no CarPlay route: the HUD is ours to draw on */
static int hud_is_free(const char *what)
{
    u32 t = now_us();
    if (g_force)
        return 1;
    if (route_active()) {
        OUTF("shiftlight: a CarPlay route is guiding: no %s (SL_FORCE=1 overrides)\n", what);
        return 0;
    }
    while (now_us() - t < 2000000u && !g_foreign && !g_stop) {
        g_alive_us = now_us();
        usleep(50000);
    }
    if (g_foreign) {
        OUTF("shiftlight: another client is drawing on the HUD: no %s\n", what);
        return 0;
    }
    return 1;
}

static void sort_u32(u32 *a, u32 n)
{
    u32 i, j, v;
    for (i = 1; i < n; i++) {
        v = a[i];
        for (j = i; j > 0 && a[j - 1] > v; j--)
            a[j] = a[j - 1];
        a[j] = v;
    }
}

static void print_lat(const char *what, u32 *v, u32 n)
{
    char a[16], b[16], c[16];
    if (!n) {
        OUTF("shiftlight: %s: no answers\n", what);
        return;
    }
    sort_u32(v, n);
    ms1(a, v[0]);
    ms1(b, v[n / 2u]);
    ms1(c, v[n - 1]);
    OUTF("shiftlight: %s: %u answers, min %s ms, median %s ms, max %s ms\n", what, n, a, b, c);
}

/* ---- SL_MODE=bar --------------------------------------------------------------------------------------------------- */

enum { T_FRAME, T_BUFFER, T_SWITCH };
static int g_toggle;

static void toggle_call(struct hud_call *c, int show)
{
    if (g_toggle == T_FRAME)
        hud_vis(c, HUD_FRAME, show);
    else if (g_toggle == T_BUFFER)
        hud_vis(c, HUD_BUF_B, show);
    else if (show)
        hud_switch(c, HUD_BUF_A, HUD_BUF_B);
    else
        hud_switch(c, HUD_BUF_B, HUD_BUF_A);
}

static void print_foreign(void)
{
    char hx[2 * 8 + 1];
    u32 i;
    for (i = 0; i < g_foreign_n && i < 8; i++)
        snprintf(hx + 2 * i, 3, "%02x", g_foreign_p[i]);
    hx[2 * i] = 0;
    OUTF("shiftlight: other client on the HUD: %04x -> %04x fkt %03x op %x data %s\n", g_foreign_src, g_foreign_tgt,
         g_foreign_fkt, g_foreign_op, hx);
}

static u32 g_x0, g_x1, g_y0, g_h;

/* the bar into picture 6 in a colour: emptied, colour, no outline, the rectangle */
static int bar_calls(struct hud_call *c, u8 colour)
{
    int k = 0;
    hud_remove_all(&c[k++], HUD_BUF_B);
    hud_fill(&c[k++], HUD_BUF_B, colour);
    hud_line_width(&c[k++], HUD_BUF_B, 0);
    hud_rect(&c[k++], HUD_BUF_B, 0, (int)g_x0, (int)g_y0, (int)g_x1, (int)(g_y0 + g_h - 1));
    return k;
}

/* Asks the vehicle FBlock for day/night once (a property Get: op 1, no data; a read). The Status answer reaches on_msg. */
static void ask_day_night(void)
{
    if (g_veh)
        dsi_send(g_veh, 0x05, 0x00, 0xC31, 1, 0, 0);
}

enum { S_AUTO, S_BROADCAST, S_OBD };

static int run_bar(void)
{
    const char *tg = env_str("SL_TOGGLE", "frame"), *ss = env_str("SL_SOURCE", "auto");
    const char *cs = env_str("SL_COLOUR", "auto");
    u32 on = env_num("SL_ON", 3000, 1000, 9000), hyst = env_num("SL_HYST", 250, 0, 2000);
    u32 lead = env_num("SL_LEAD", 150, 0, 400), minon = env_num("SL_MINON", 300, 0, 2000);
    u32 secs = env_num("SL_SECONDS", 120, 5, 3600), verbose = env_num("SL_VERBOSE", 0, 0, 1);
    u32 c_day = env_num("SL_DAY", 8, 0, 15), c_night = env_num("SL_NIGHT", 4, 0, 15);
    int c_auto = streq(cs, "auto");
    u32 c_fixed = c_auto ? 8 : env_num("SL_COLOUR", 8, 0, 15), colour;
    int src = streq(ss, "auto") ? S_AUTO : streq(ss, "broadcast") ? S_BROADCAST : streq(ss, "obd") ? S_OBD : -1;
    struct hud_call c[16];
    struct sl_logic L;
    static const u8 req[2] = { 0x01, 0x0C };
    u8 rep[8], nrc;
    u32 len, rt, k, t_start, t_route = 0, n_read = 0, n_fail = 0, n_bc = 0, streak = 0, toggles = 0, t_toggle = 0;
    u32 lat[128], n_lat = 0, rt_sum = 0, seen_bc, seen_night, recolours = 0, t_warn = 0, i;
    int rc, rpm = 0, yielded = 0, lost = 0, waiting_answer = 0;
    const char *why = "";
    char a[16], b[16];

    g_x0 = env_num("SL_X0", 21, 0, 125);
    g_x1 = env_num("SL_X1", 95, 0, 125);
    g_y0 = env_num("SL_Y0", 0, 0, 76);
    g_h = env_num("SL_H", 6, 1, 20);
    dsi_set_listen_all((int)env_num("SL_ALL", 1, 0, 1)); /* the vehicle broadcasts and other clients' HUD calls */
    g_toggle = streq(tg, "frame") ? T_FRAME : streq(tg, "buffer") ? T_BUFFER : streq(tg, "switch") ? T_SWITCH : -1;
    if (g_toggle < 0) {
        out("shiftlight: SL_TOGGLE must be frame, buffer or switch\n");
        g_bad_env = 1;
    }
    if (src < 0) {
        out("shiftlight: SL_SOURCE must be auto, broadcast or obd\n");
        g_bad_env = 1;
    }
    if (g_x1 <= g_x0 || g_y0 + g_h > 77) {
        out("shiftlight: the bar must have SL_X0 < SL_X1 and SL_Y0 + SL_H <= 77\n");
        g_bad_env = 1;
    }
    if (g_bad_env)
        return 2;
    OUTF("shiftlight: bar at %u rpm (off below %u), lead %u ms, min on %u ms, toggle %s, rpm source %s, colour %s, "
         "x %u-%u y %u-%u, %u s\n", on, on - hyst, lead, minon, tg, ss, cs, g_x0, g_x1, g_y0, g_y0 + g_h - 1, secs);
    if (start_client(1) != 0)
        return 1;
    if (src != S_BROADCAST && dsi_tunnel_open(3000) != DSI_UP) {
        OUTF("shiftlight: no tunnel: %s\n", dsi_why());
        if (src == S_OBD) {
            dsi_stop();
            return 1;
        }
    }
    if (!hud_is_free("bar")) {
        if (g_foreign)
            print_foreign();
        dsi_stop();
        return 1;
    }
    if (c_auto) {
        u32 t = now_us();
        ask_day_night();
        while (g_night < 0 && now_us() - t < 1000000u)
            usleep(10000);
        ms1(a, now_us() - t);
        if (g_night < 0)
            OUTF("shiftlight: day/night unknown (no answer from 05.00 C31 in %s ms): day colour until it changes\n", a);
        else
            OUTF("shiftlight: %s (05.00 C31 answered in %s ms)\n", g_night ? "night" : "day", a);
    }
    colour = c_auto ? (g_night == 1 ? c_night : c_day) : c_fixed;

    /* draw once: the HUD to its resting state, the bar into picture 6, then what the toggle needs */
    t_start = now_us();
    if (clear_hud() != 0) {
        dsi_stop();
        return 1;
    }
    k = (u32)bar_calls(c, (u8)colour);
    if (g_toggle == T_BUFFER) {
        hud_vis(&c[k++], HUD_BUF_B, 0);
        hud_vis(&c[k++], HUD_FRAME, 1);
    } else if (g_toggle == T_SWITCH) {
        hud_switch(&c[k++], HUD_BUF_B, HUD_BUF_A); /* the empty picture 5 up */
        hud_vis(&c[k++], HUD_FRAME, 1);
    } /* frame: picture 6 is the visible one already (clear_hud); the panel stays off until shown */
    if (hud_seq(c, (int)k, "set-up") != 0) {
        clear_hud();
        dsi_stop();
        return 1;
    }
    ms1(a, now_us() - t_start);
    OUTF("shiftlight: bar drawn in colour %u and hidden in %s ms (%u calls)\n", colour, a, 9 + k);
    if (src != S_OBD) {
        u32 t = now_us(), seq = g_bc_seq;
        while (g_bc_seq == seq && now_us() - t < 500000u)
            usleep(5000);
        out(g_bc_seq != seq ? "shiftlight: rpm from the 05.00 CD0 broadcast\n"
                            : (src == S_AUTO ? "shiftlight: no 05.00 CD0 broadcast: rpm by OBD polling until it comes\n"
                                             : "shiftlight: no 05.00 CD0 broadcast yet\n"));
    }
    out("shiftlight: running; Enter stops\n");

    sl_logic_init(&L, (int)on, (int)hyst, lead, minon);
    t_start = now_us();
    SL_BARRIER();
    seen_bc = g_bc_seq;
    seen_night = g_night_seq;
    while (!g_stop) {
        u32 now = now_us(), t_ms, t_sample;
        char tag;
        g_alive_us = now;
        if (now - t_start >= secs * 1000000u) {
            why = "time is up";
            break;
        }
        if (g_foreign && !g_force) {
            yielded = 1;
            why = "another client drew on the HUD";
            break;
        }
        if (!g_force && now - t_route >= 500000u) {
            t_route = now;
            if (route_active()) {
                yielded = 1;
                why = "a CarPlay route started";
                break;
            }
        }
        /* day/night changed: the bar again, in the other colour (no waiting: ~80 ms) */
        if (c_auto && g_night_seq != seen_night) {
            u32 want;
            seen_night = g_night_seq;
            want = g_night == 1 ? c_night : c_day;
            if (want != colour) {
                colour = want;
                k = (u32)bar_calls(c, (u8)colour);
                for (i = 0; i < k; i++)
                    hud_send(&c[i], 0, 0, 0);
                waiting_answer = 0;
                g_call_wait = 0;
                recolours++;
                tstamp(a, now_us());
                OUTF("%9s ms  %s: bar colour %u\n", a, g_night ? "night" : "day", colour);
            }
        }
        /* the next reading: the broadcast when it comes, else (auto, or obd) the tunnel */
        if (src != S_OBD && g_bc_seq != seen_bc) {
            seen_bc = g_bc_seq;
            SL_BARRIER();
            rpm = g_bc_rpm;
            t_sample = g_bc_us;
            n_bc++;
            tag = 'b';
            rt = 0;
        } else if (src == S_OBD || (src == S_AUTO && (!g_bc_seq || us_since(g_bc_us, now) > 500000u))) {
            rc = dsi_tunnel_request(req, 2, rep, sizeof rep, &len, 1000, &rt, &nrc);
            if (rc == DSI_CLOSED) {
                lost = 1;
                why = "the MOST tunnel closed";
                break;
            }
            if (rc != DSI_REPLY || len < 4) {
                n_fail++;
                if (++streak >= 5) {
                    why = "5 failed readings in a row";
                    break;
                }
                continue;
            }
            streak = 0;
            n_read++;
            rt_sum += rt / 100u; /* 0.1 ms units: no overflow in an hour */
            rpm = (rep[2] << 8 | rep[3]) >> 2;
            t_sample = now_us();
            tag = 'o';
        } else {
            if (src == S_BROADCAST && now - t_warn > 5000000u && (!g_bc_seq || us_since(g_bc_us, now) > 2000000u)) {
                t_warn = now;
                out("shiftlight: no 05.00 CD0 broadcast for 2 s\n");
            }
            usleep(2000);
            continue;
        }
        now = now_us();
        t_ms = (int)(t_sample - t_start) > 0 ? (t_sample - t_start) / 1000u : 0;
        if (waiting_answer && g_call_done) {
            if (n_lat < sizeof lat / sizeof lat[0])
                lat[n_lat++] = g_call_us - t_toggle;
            ms1(a, g_call_us - t_toggle);
            OUTF("              the cluster answered op %x after %s ms\n", g_call_op, a);
            waiting_answer = 0;
            g_call_wait = 0;
        }
        if (sl_logic_feed(&L, t_ms, rpm)) {
            toggle_call(&c[0], L.shown);
            if (hud_send(&c[0], 0, &t_toggle, 0) == 0) {
                toggles++;
                waiting_answer = !g_no_answers;
            }
            tstamp(a, now);
            OUTF("%9s ms  %s  rpm %d (%c)  pred %d  slope %d rpm/s\n", a, L.shown ? "SHOW" : "hide", rpm, tag, L.pred,
                 L.slope);
        } else if (verbose) {
            tstamp(a, now);
            ms1(b, rt);
            OUTF("%9s ms  rpm %d (%c)  pred %d  rt %s ms%s\n", a, rpm, tag, L.pred, b, L.shown ? "  [shown]" : "");
        }
    }
    if (g_stop)
        why = g_stop_sig ? "a signal" : "Enter";

    if (yielded) {
        OUTF("shiftlight: stepping aside (%s): the HUD is left to it\n", why);
        if (g_foreign)
            print_foreign();
    } else if (lost || !dsi_up()) {
        OUTF("shiftlight: stopped (%s); the MOST link is gone: if the bar stays up, run SL_MODE=clear\n", why);
    } else {
        OUTF("shiftlight: stopping (%s); clearing the HUD\n", why);
        if (clear_hud() == 0)
            out("shiftlight: HUD cleared\n");
    }

    {
        u32 el_ms = (now_us() - t_start) / 1000u, d = el_ms ? el_ms : 1;
        u32 bc10 = sl_udiv(n_bc * 10000u, d), obd10 = sl_udiv(n_read * 10000u, d);
        ms1(a, el_ms * 1000u);
        OUTF("shiftlight: in %s ms: %u broadcast samples (%u.%u/s), %u OBD readings (%u.%u/s, %u failed)", a, n_bc,
             bc10 / 10u, bc10 % 10u, n_read, obd10 / 10u, obd10 % 10u, n_fail);
        if (n_read) {
            ms1(b, sl_udiv(rt_sum, n_read) * 100u);
            OUTF(", OBD mean round trip %s ms", b);
        }
        out("\n");
    }
    OUTF("shiftlight: %u toggles, %u colour changes; cluster answers %u, errors %u%s\n", toggles, recolours, g_answers,
         g_errors, g_no_answers ? " (answers did not reach us)" : "");
    print_lat("set-up calls", g_setup_lat, g_setup_n);
    print_lat("toggle calls", lat, n_lat);
    OUTF("shiftlight: day/night at the end: %s; day/night messages seen: %u\n",
         g_night < 0 ? "unknown" : g_night ? "night" : "day", g_dn_seen);
    dsi_stop();
    return 0;
}

/* ---- SL_MODE=stages (step 5) --------------------------------------------------------------------------------------- */

static int run_stages(void)
{
    const char *ss = env_str("SL_SOURCE", "auto"), *cs = env_str("SL_COLOUR", "auto");
    u32 shift = env_num("SL_SHIFT", 3000, 1500, 9000), hyst = env_num("SL_HYST", 250, 0, 1000);
    u32 time1 = env_num("SL_TIME1", 700, 0, 3000), time2 = env_num("SL_TIME2", 350, 0, 3000);
    u32 fall = env_num("SL_FALL", 3000, 0, 20000), rate_ms = env_num("SL_RATE", 300, 100, 1000);
    u32 lead = env_num("SL_LEAD", 150, 0, 400), minon = env_num("SL_MINON", 300, 0, 2000);
    u32 secs = env_num("SL_SECONDS", 120, 5, 3600), verbose = env_num("SL_VERBOSE", 0, 0, 1);
    u32 c_day = env_num("SL_DAY", 8, 0, 15), c_night = env_num("SL_NIGHT", 4, 0, 15);
    u32 white = env_num("SL_WHITE", 6, 0, 15), pct1 = env_num("SL_PCT1", 20, 1, 49), pct2 = env_num("SL_PCT2", 35, 2, 50);
    u32 t1 = shift - 1000, t2 = shift - 500, t3 = shift; /* the earliest the white stages come, and the shift point */
    int c_auto = streq(cs, "auto");
    u32 c_fixed = c_auto ? 8 : env_num("SL_COLOUR", 8, 0, 15), orange;
    int src = streq(ss, "auto") ? S_AUTO : streq(ss, "broadcast") ? S_BROADCAST : streq(ss, "obd") ? S_OBD : -1;
    struct hud_call c[SL_STAGE_MAX_CALLS];
    struct sl_stage_pics S;
    struct sl_logic L;
    static const u8 req[2] = { 0x01, 0x0C };
    u8 rep[8], nrc;
    u32 len, rt, n, i, t_start, t_route = 0, n_read = 0, n_fail = 0, n_bc = 0, streak = 0, changes = 0, t_change = 0;
    u32 lat[128], n_lat = 0, rt_sum = 0, seen_bc, seen_night, recolours = 0, t_warn = 0, reached[4] = { 0 };
    int rc, rpm = 0, yielded = 0, lost = 0, waiting_answer = 0;
    const char *why = "";
    char a[16], b[16];

    g_x0 = env_num("SL_X0", 21, 0, 125);
    g_x1 = env_num("SL_X1", 95, 0, 125);
    g_y0 = env_num("SL_Y0", 0, 0, 76);
    g_h = env_num("SL_H", 6, 1, 20);
    g_gap_us = env_num("SL_GAP", 20, 0, 100) * 1000u;
    dsi_set_listen_all((int)env_num("SL_ALL", 1, 0, 1)); /* the vehicle broadcasts and other clients' HUD calls */
    if (src < 0) {
        out("shiftlight: SL_SOURCE must be auto, broadcast or obd\n");
        g_bad_env = 1;
    }
    if (time1 && !(time2 && time2 < time1)) {
        out("shiftlight: needs SL_TIME1 > SL_TIME2 > 0 (or SL_TIME1=0)\n");
        g_bad_env = 1;
    }
    if (pct2 <= pct1 || g_x1 <= g_x0 + 10 || g_y0 + g_h > 77) {
        out("shiftlight: needs SL_PCT1 < SL_PCT2, SL_X0 + 10 < SL_X1 and SL_Y0 + SL_H <= 77\n");
        g_bad_env = 1;
    }
    if (g_bad_env)
        return 2;
    OUTF("shiftlight: shift point %u rpm; white stages %u / %u ms before it (no earlier than %u / %u), shift falls from "
         "%u rpm/s, rate over %u ms; off %u below, lead %u ms, min %u ms, rpm source %s, colour %s, x %u-%u y %u-%u, "
         "%u s, gap %u ms\n", t3, time1, time2, t1, t2, fall, rate_ms, hyst, lead, minon, ss, cs, g_x0, g_x1, g_y0,
         g_y0 + g_h - 1, secs, g_gap_us / 1000u);
    if (start_client(1) != 0)
        return 1;
    if (src != S_BROADCAST && dsi_tunnel_open(3000) != DSI_UP) {
        OUTF("shiftlight: no tunnel: %s\n", dsi_why());
        if (src == S_OBD) {
            dsi_stop();
            return 1;
        }
    }
    if (!hud_is_free("shift light")) {
        if (g_foreign)
            print_foreign();
        dsi_stop();
        return 1;
    }
    if (c_auto) {
        u32 t = now_us();
        ask_day_night();
        while (g_night < 0 && now_us() - t < 1000000u)
            usleep(10000);
        ms1(a, now_us() - t);
        if (g_night < 0)
            OUTF("shiftlight: day/night unknown (no answer from 05.00 C31 in %s ms): day colour until it changes\n", a);
        else
            OUTF("shiftlight: %s (05.00 C31 answered in %s ms)\n", g_night ? "night" : "day", a);
    }
    orange = c_auto ? (g_night == 1 ? c_night : c_day) : c_fixed;

    /* draw ahead: the HUD to rest, then the orange bar into 6 and the stage 1 bars into 5, 5 the visible one */
    t_start = now_us();
    if (clear_hud() != 0) {
        dsi_stop();
        return 1;
    }
    sl_stage_init(&S, (int)g_x0, (int)g_x1, (int)g_y0, (int)g_h, (int)pct1, (int)pct2, (u8)white, (u8)orange);
    n = (u32)sl_stage_setup(&S, c);
    if (hud_seq(c, (int)n, "set-up") != 0) {
        clear_hud();
        dsi_stop();
        return 1;
    }
    ms1(a, now_us() - t_start);
    OUTF("shiftlight: stages drawn (white %u, orange %u) and hidden in %s ms (%u calls)\n", white, orange, a, 9 + n);
    if (src != S_OBD) {
        u32 t = now_us(), seq = g_bc_seq;
        while (g_bc_seq == seq && now_us() - t < 500000u)
            usleep(5000);
        out(g_bc_seq != seq ? "shiftlight: rpm from the 05.00 CD0 broadcast\n"
                            : (src == S_AUTO ? "shiftlight: no 05.00 CD0 broadcast: rpm by OBD polling until it comes\n"
                                             : "shiftlight: no 05.00 CD0 broadcast yet\n"));
    }
    out("shiftlight: running; Enter stops\n");

    sl_stages_init(&L, (int)t1, (int)t2, (int)t3, (int)hyst, lead, minon);
    sl_stages_tune(&L, time1, time2, (int)fall);
    L.rate_ms = rate_ms;
    t_start = now_us();
    SL_BARRIER();
    seen_bc = g_bc_seq;
    seen_night = g_night_seq;
    while (!g_stop) {
        u32 now = now_us(), t_ms, t_sample;
        char tag;
        g_alive_us = now;
        if (now - t_start >= secs * 1000000u) {
            why = "time is up";
            break;
        }
        if (g_foreign && !g_force) {
            yielded = 1;
            why = "another client drew on the HUD";
            break;
        }
        if (!g_force && now - t_route >= 500000u) {
            t_route = now;
            if (route_active()) {
                yielded = 1;
                why = "a CarPlay route started";
                break;
            }
        }
        /* day/night changed: the orange bar again in the other colour (no waiting: ~80 ms) */
        if (c_auto && g_night_seq != seen_night) {
            u32 want;
            seen_night = g_night_seq;
            want = g_night == 1 ? c_night : c_day;
            if (want != orange) {
                orange = want;
                n = (u32)sl_stage_recolour(&S, (u8)orange, c);
                for (i = 0; i < n; i++)
                    hud_send(&c[i], 0, 0, 0);
                waiting_answer = 0;
                g_call_wait = 0;
                recolours++;
                tstamp(a, now_us());
                OUTF("%9s ms  %s: orange %u\n", a, g_night ? "night" : "day", orange);
            }
        }
        /* the next reading: the broadcast when it comes, else (auto, or obd) the tunnel */
        if (src != S_OBD && g_bc_seq != seen_bc) {
            seen_bc = g_bc_seq;
            SL_BARRIER();
            rpm = g_bc_rpm;
            t_sample = g_bc_us;
            n_bc++;
            tag = 'b';
            rt = 0;
        } else if (src == S_OBD || (src == S_AUTO && (!g_bc_seq || us_since(g_bc_us, now) > 500000u))) {
            rc = dsi_tunnel_request(req, 2, rep, sizeof rep, &len, 1000, &rt, &nrc);
            if (rc == DSI_CLOSED) {
                lost = 1;
                why = "the MOST tunnel closed";
                break;
            }
            if (rc != DSI_REPLY || len < 4) {
                n_fail++;
                if (++streak >= 5) {
                    why = "5 failed readings in a row";
                    break;
                }
                continue;
            }
            streak = 0;
            n_read++;
            rt_sum += rt / 100u;
            rpm = (rep[2] << 8 | rep[3]) >> 2;
            t_sample = now_us();
            tag = 'o';
        } else {
            if (src == S_BROADCAST && now - t_warn > 5000000u && (!g_bc_seq || us_since(g_bc_us, now) > 2000000u)) {
                t_warn = now;
                out("shiftlight: no 05.00 CD0 broadcast for 2 s\n");
            }
            usleep(2000);
            continue;
        }
        now = now_us();
        t_ms = (int)(t_sample - t_start) > 0 ? (t_sample - t_start) / 1000u : 0;
        if (waiting_answer && g_call_done) {
            if (n_lat < sizeof lat / sizeof lat[0])
                lat[n_lat++] = g_call_us - t_change;
            ms1(a, g_call_us - t_change);
            OUTF("              confirmed after %s ms\n", a);
            waiting_answer = 0;
            g_call_wait = 0;
        }
        if (sl_stages_feed(&L, t_ms, rpm)) {
            n = (u32)sl_stage_to(&S, L.stage, c);
            for (i = 0; i < n; i++)
                hud_send(&c[i], 0, i == 0 ? &t_change : 0, 0);
            waiting_answer = n && !g_no_answers; /* the answer to the last call: the transition is through */
            changes++;
            reached[L.stage & 3]++;
            tstamp(a, now);
            OUTF("%9s ms  stage %d  rpm %d (%c)  pred %d  slope %d rpm/s  rate %d  on %d/%d  (%u call%s)%s\n", a,
                 L.stage, rpm, tag, L.pred, L.slope, L.rate, L.on[1], L.on[2], n, n == 1 ? "" : "s",
                 L.landed == 2 ? "  shift" : L.landed ? "  landed" : "");
        } else if (verbose) {
            tstamp(a, now);
            ms1(b, rt);
            OUTF("%9s ms  rpm %d (%c)  pred %d  rate %d  on %d/%d  rt %s ms  [stage %d]%s\n", a, rpm, tag, L.pred,
                 L.rate, L.on[1], L.on[2], b, L.stage, L.falling == 1 ? "  falling" : "");
        }
    }
    if (g_stop)
        why = g_stop_sig ? "a signal" : "Enter";

    if (yielded) {
        OUTF("shiftlight: stepping aside (%s): the HUD is left to it\n", why);
        if (g_foreign)
            print_foreign();
    } else if (lost || !dsi_up()) {
        OUTF("shiftlight: stopped (%s); the MOST link is gone: if bars stay up, run SL_MODE=clear\n", why);
    } else {
        OUTF("shiftlight: stopping (%s); clearing the HUD\n", why);
        if (clear_hud() == 0)
            out("shiftlight: HUD cleared\n");
    }
    {
        u32 el_ms = (now_us() - t_start) / 1000u, d = el_ms ? el_ms : 1;
        u32 bc10 = sl_udiv(n_bc * 10000u, d), obd10 = sl_udiv(n_read * 10000u, d);
        ms1(a, el_ms * 1000u);
        OUTF("shiftlight: in %s ms: %u broadcast samples (%u.%u/s), %u OBD readings (%u.%u/s, %u failed)", a, n_bc,
             bc10 / 10u, bc10 % 10u, n_read, obd10 / 10u, obd10 % 10u, n_fail);
        if (n_read) {
            ms1(b, sl_udiv(rt_sum, n_read) * 100u);
            OUTF(", OBD mean round trip %s ms", b);
        }
        out("\n");
    }
    OUTF("shiftlight: %u stage changes (to 0: %u, 1: %u, 2: %u, 3: %u), %u colour changes; cluster answers %u, errors "
         "%u%s\n", changes, reached[0], reached[1], reached[2], reached[3], recolours, g_answers, g_errors,
         g_no_answers ? " (answers did not reach us)" : "");
    print_lat("set-up calls", g_setup_lat, g_setup_n);
    print_lat("stage changes (first call sent to last call confirmed)", lat, n_lat);
    if (g_errors)
        OUTF("shiftlight: last error: fkt %03x op %x, %u bytes: %02x %02x %02x %02x\n", g_err_fkt, g_err_op, g_err_n,
             g_err_p[0], g_err_p[1], g_err_p[2], g_err_p[3]);
    OUTF("shiftlight: day/night at the end: %s\n", g_night < 0 ? "unknown" : g_night ? "night" : "day");
    dsi_stop();
    return 0;
}

/* ---- SL_MODE=service (step 6): the shift light for good, started by the Shift Light plugin ------------------------- *
 * One process for as long as "Shift light" is ticked (the file SL_DIR/on), started by libShiftLight.so at every iDrive
 * start and from the menu. It reads the switches every second (SL_DIR: shift-rpm, sport-only, manual-only, car-map) and
 * the plugin's car data (SLP_CAR), and the stages as on the drives (timed, cut at the upshift; logic.h).
 *   a CarPlay route    it steps aside (no HUD calls) and comes back 5 s after the route ends
 *   BMW guidance       (navigation.guidanceStatus 1, from the plugin): the same. The BMW navigation's own HUD calls are
 *                      not seen by this client (car, 2026-11-19: arrows and map on the HUD, no call seen), and after a
 *                      route it clears the HUD, so the pictures are drawn again when it ends
 *   another client     draws on the HUD (the BMW navigation, or a one-off like st1ng's clear at mm-ipod's start): it
 *                      steps aside (no HUD calls, SLP_ASIDE) and comes back once navigation.guidanceStatus is 0 and the
 *                      HUD has been quiet for 5 s; with no guidance status after 60 s quiet, and in any case after 300 s
 *                      quiet (before 2026-11-19 evening it ended and waited for the next iDrive start or tick)
 *   "on" gone, SIGTERM it clears the HUD and ends; the MOST link lost or the set-up refused: it ends (the plugin starts it
 *                      again after 20 s)
 * Broadcast rpm only (05.00 CD0, every ~100 ms on this car): the OBD tunnel is never opened, so BoostDeck and the other
 * apps' MOST fallback keep it to themselves. Rare events (start, end, stepping aside and back) also go to SL_DIR/events.log
 * on flash (at most ~32 KB), so a hiccup can be looked at after the next reboot. */

struct svc_cfg {
    int on, rpm, sport, manual;
    struct sl_car car;
    struct sl_map map;
};
static const char *g_dir;

enum { SV_STOP, SV_OFF, SV_ROUTE, SV_NAV, SV_FOREIGN, SV_LOST, SV_FAIL, SV_RESIZE };

static void svc_log(const char *s)
{
    struct sl_timespec t;
    clock_gettime(QNX_CLOCK_MONOTONIC, &t);
    OUTF("%7ld s  shiftlight: %s\n", t.sec, s);
}

/* "2026-01-31 12:34:56" (UTC) from seconds since 1970, into b[24] (days to a date: Howard Hinnant's civil_from_days) */
static void utc_text(char *b, long secs)
{
    u32 s = secs > 0 ? (u32)secs : 0u, days = sl_udiv(s, 86400u), sod = s - days * 86400u;
    u32 z = days + 719468u, era = sl_udiv(z, 146097u), doe = z - era * 146097u;
    u32 yoe = sl_udiv(doe - sl_udiv(doe, 1460u) + sl_udiv(doe, 36524u) - sl_udiv(doe, 146096u), 365u);
    u32 doy = doe - (365u * yoe + sl_udiv(yoe, 4u) - sl_udiv(yoe, 100u)), mp = sl_udiv(5u * doy + 2u, 153u);
    u32 d = doy - sl_udiv(153u * mp + 2u, 5u) + 1u, m = mp < 10u ? mp + 3u : mp - 9u, y = yoe + era * 400u + (m <= 2u);
    snprintf(b, 24, "%04u-%02u-%02u %02u:%02u:%02u", y, m, d, sl_udiv(sod, 3600u), sl_udiv(sod % 3600u, 60u), sod % 60u);
}

/* a rare event: the RAM log, and SL_DIR/events.log on flash with the head unit's clock (UTC). Past ~30 KB it is renamed
   events.old.log and a new one begins, so the last drives are always there (the plugin empties a file over 32 KB). */
static u32 g_events_bytes = 0xffffffffu; /* unknown until the first event */
static u32 g_redraws;                    /* idle redraws of the pictures */
static void svc_event(const char *s)
{
    struct sl_timespec t;
    char p[200], b[360], w[24];
    int fd, n, flags = QNX_O_WRONLY | QNX_O_CREAT | QNX_O_APPEND;
    svc_log(s);
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_EVENTS);
    if (g_events_bytes == 0xffffffffu) { /* its size now */
        char x[1024];
        long r;
        g_events_bytes = 0;
        fd = open(p, QNX_O_RDONLY);
        if (fd >= 0) {
            while ((r = read(fd, x, sizeof x)) > 0 && g_events_bytes < 64000u)
                g_events_bytes += (u32)r;
            close(fd);
        }
    }
    if (g_events_bytes > 30000u) {
        char old[200];
        snprintf(old, sizeof old, "%s/events.old.log", g_dir);
        if (rename(p, old) != 0)
            flags = QNX_O_WRONLY | QNX_O_CREAT | QNX_O_TRUNC;
        g_events_bytes = 0;
    }
    clock_gettime(QNX_CLOCK_MONOTONIC, &t);
    utc_text(w, time(0));
    n = snprintf(b, sizeof b, "%s UTC %6ld s  worker %d: %s\n", w, t.sec, getpid(), s);
    if (n < 0)
        return;
    if (n > (int)sizeof b - 1)
        n = (int)sizeof b - 1;
    fd = open(p, flags, 0666);
    if (fd < 0)
        return;
    write(fd, b, (unsigned long)n);
    close(fd);
    g_events_bytes += (u32)n;
}

/* the first call of the other client's drawing, for the log */
static void foreign_desc(char *b, int cap)
{
    char hx[2 * 8 + 1];
    u32 i;
    for (i = 0; i < g_foreign_n && i < 8; i++)
        snprintf(hx + 2 * i, 3, "%02x", g_foreign_p[i]);
    hx[2 * i] = 0;
    snprintf(b, (unsigned long)cap, "from %04x, fkt %03x op %x data %s", g_foreign_src, g_foreign_fkt, g_foreign_op, hx);
}

/* the text of a small file, 0-terminated; -1 when there is none */
static int read_small(const char *path, char *b, int cap)
{
    int fd = open(path, QNX_O_RDONLY);
    long n;
    b[0] = 0;
    if (fd < 0)
        return -1;
    n = read(fd, b, (unsigned long)(cap - 1));
    close(fd);
    if (n < 0)
        n = 0;
    b[n] = 0;
    return (int)n;
}

#include "deck-camera-overlay.h"

static void svc_read(struct svc_cfg *c)
{
    char p[200], b[512];
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_ON);
    c->on = read_small(p, b, sizeof b) >= 0;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_SPORT);
    c->sport = read_small(p, b, sizeof b) >= 0;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_MANUAL);
    c->manual = read_small(p, b, sizeof b) >= 0;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_RPM);
    c->rpm = read_small(p, b, sizeof b) >= 0 ? sl_text_int(b, SLP_RPM_DEFAULT) : SLP_RPM_DEFAULT;
    if (c->rpm < 2500 || c->rpm > 9000)
        c->rpm = SLP_RPM_DEFAULT;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_MAP);
    read_small(p, b, sizeof b);
    sl_map_parse(&c->map, b);
    read_small(SLP_CAR, b, sizeof b);
    sl_car_parse(&c->car, b);
}

/* one worker at a time: the pid file names a live other one -> 0 */
static int svc_claim(void)
{
    char b[24];
    int other = read_small(SLP_PID, b, sizeof b) > 0 ? sl_text_int(b, 0) : 0, me = getpid(), fd, n;
    if (other > 0 && other != me && kill(other, 0) == 0)
        return 0;
    fd = open(SLP_PID, QNX_O_WRONLY | QNX_O_CREAT | QNX_O_TRUNC, 0666);
    if (fd >= 0) {
        n = snprintf(b, sizeof b, "%d\n", me);
        write(fd, b, (unsigned long)n);
        close(fd);
    }
    return 1;
}

static void svc_logic(struct sl_logic *L, int rpm)
{
    sl_stages_init(L, rpm - 1000, rpm - 500, rpm, 250, 150, 300); /* timed stages, cut at the upshift: the defaults */
}

/* waits ms while keeping the watchdog fed; 0 when stopped */
static int svc_sleep(u32 ms)
{
    u32 t = now_us();
    while (now_us() - t < ms * 1000u) {
        g_alive_us = now_us();
        if (g_stop)
            return 0;
        usleep(50000);
    }
    return 1;
}

/* Another client drew on the HUD: no HUD calls until it is ours again. Back (1) once the BMW navigation does not guide
   (navigation.guidanceStatus 0) and the HUD has been quiet 5 s; without a guidance status, after 60 s quiet; in any case
   after 300 s quiet. A CarPlay route meanwhile keeps it waiting. 0: switched off or stopped. */
static int svc_aside(struct svc_cfg *cfg)
{
    char b[260], d[120];
    u32 quiet;
    foreign_desc(d, sizeof d);
    snprintf(b, sizeof b, "another client draws on the HUD (%s), guidance %d: stepping aside", d, cfg->car.v[4]);
    svc_event(b);
    {
        int fd = open(SLP_ASIDE, QNX_O_WRONLY | QNX_O_CREAT | QNX_O_TRUNC, 0666);
        if (fd >= 0)
            close(fd);
    }
    for (;;) {
        if (!svc_sleep(500))
            break;
        svc_read(cfg);
        if (!cfg->on)
            break;
        quiet = us_since(g_foreign_last_us, now_us());
        if (route_active())
            continue;
        if ((cfg->car.v[4] == 0 && quiet >= 5000000u) || (cfg->car.v[4] < 0 && quiet >= 60000000u) || quiet >= 300000000u) {
            unlink(SLP_ASIDE);
            g_foreign = 0;
            snprintf(b, sizeof b, "the HUD is free again (guidance %d, quiet %u s, %u calls from other clients so far)",
                     cfg->car.v[4], quiet / 1000000u, g_foreign_calls);
            svc_event(b);
            return 1;
        }
    }
    unlink(SLP_ASIDE);
    return 0;
}

/* Owns the HUD from the set-up until a route, another client, "off", a signal or a lost link. */
static int svc_session(struct svc_cfg *cfg, u8 white, u32 c_day, u32 c_night, u32 *changes)
{
    struct hud_call c[SL_STAGE_MAX_CALLS];
    struct sl_stage_pics S;
    struct sl_logic L;
    u32 n, i, t_poll = 0, t_route = 0, seen_bc, seen_night, t_last = 0, t_ms = 0, orange, t_drawn, t_start, gap_seq = 0;
    int rpm_set = cfg->rpm, gate = 1, was_gate = -1, target, last_rpm = 0, no_rpm = 0;
    /* one line per pull into events.log: from the earliest stage 1 point until it falls well below, or an upshift */
    int pull = 0, pull_max = 0, pull_shown = 0, pull_logic = 0, pull_hidden = 0, was_falling = 0;
    const char *why = "on";
    char b[200];

    orange = g_night == 1 ? c_night : c_day;
    if (clear_hud() != 0)
        return SV_FAIL;
    sl_stage_init(&S, (int)g_x0, (int)g_x1, (int)g_y0, (int)g_h, 20, 35, white, (u8)orange);
    n = (u32)sl_stage_setup(&S, c);
    if (hud_seq(c, (int)n, "set-up") != 0) {
        clear_hud();
        return SV_FAIL;
    }
    svc_logic(&L, rpm_set);
    seen_bc = g_bc_seq;
    seen_night = g_night_seq;
    t_drawn = now_us();
    t_start = t_drawn;
    snprintf(b, sizeof b, "drawn (shift point %d, orange %u)", rpm_set, orange);
    svc_log(b);
    for (;;) {
        u32 now = now_us();
        g_alive_us = now;
        if (g_stop) {
            clear_hud();
            return SV_STOP;
        }
        if (g_foreign) {
            /* st1ng's CarPlay client may draw a moment before its route file says so: a route within 1.5 s is a route */
            u32 t = now_us();
            while (now_us() - t < 1500000u && !route_active() && svc_sleep(100))
                ;
            return route_active() ? SV_ROUTE : SV_FOREIGN; /* no HUD calls: it is someone else's now */
        }
        if (!dsi_up())
            return SV_LOST;
        if (now - t_route >= 500000u) {
            t_route = now;
            if (route_active())
                return SV_ROUTE;
        }
        if (now - t_poll >= 1000000u) {
            t_poll = now;
            svc_read(cfg);
            if (!cfg->on) {
                clear_hud();
                return SV_OFF;
            }
            if (cfg->car.v[4] > 0) { /* BMW guidance: our stage off (one call), then nothing until it ends */
                if (S.stage) {
                    n = (u32)sl_stage_to(&S, 0, c);
                    if (n)
                        hud_send(&c[0], 0, 0, 0); /* the panel off only; the rest would draw into its pictures */
                }
                return SV_NAV;
            }
            if (cfg->rpm != rpm_set) {
                rpm_set = cfg->rpm;
                svc_logic(&L, rpm_set);
                snprintf(b, sizeof b, "shift point %d", rpm_set);
                svc_log(b);
            }
            /* for the log: 5 s without a reading (from the start of this session if none came yet), and "back" at the
               next reading. Until 2026-11-24 a reading that came in just after `now` was read looked 71 minutes old
               here: 231 of the first 252 logged gaps were false ones. The bars were not affected. */
            if (!no_rpm && us_since(g_bc_seq ? g_bc_us : t_start, now) > 5000000u) {
                no_rpm = 1;
                gap_seq = g_bc_seq;
                svc_event("no rpm broadcast for 5 s");
            } else if (no_rpm && g_bc_seq != gap_seq) {
                no_rpm = 0;
                svc_event("the rpm broadcast is back");
            }
            /* Idle, at low revs: the pictures drawn again, unseen (panel off), every 2 minutes. Something can wipe them
               without a call we see (after BMW guidance it is the navigation; on 2026-11-20 the bars did not show until
               "Shift light" was ticked again); a pull starting meanwhile waits behind ~10 calls, ~1 s at most. */
            if (S.stage == 0 && last_rpm < 3000 && (L.rate < 500 && L.rate > -500) && now - t_drawn >= 120000000u) {
                struct hud_call r[SL_STAGE_MAX_CALLS + 1];
                hud_vis(&r[0], HUD_FRAME, 0);
                sl_stage_init(&S, (int)g_x0, (int)g_x1, (int)g_y0, (int)g_h, 20, 35, white, (u8)orange);
                n = (u32)sl_stage_setup(&S, r + 1);
                for (i = 0; i <= n; i++)
                    hud_send(&r[i], 0, 0, 0);
                t_drawn = now_us();
                g_redraws++;
            }
            gate = sl_gate(&cfg->car, &cfg->map, cfg->sport, cfg->manual, &why);
            if (gate != was_gate) {
                snprintf(b, sizeof b, "%s %s (mode %d, gear %d, guidance %d)", gate ? "showing:" : "hidden:", why,
                         cfg->car.v[0], cfg->car.v[2], cfg->car.v[4]);
                svc_event(b);
                was_gate = gate;
            }
        }
        if (g_night_seq != seen_night) { /* day/night: the orange bar again in the other colour */
            u32 want;
            seen_night = g_night_seq;
            want = g_night == 1 ? c_night : c_day;
            if (want != orange) {
                orange = want;
                n = (u32)sl_stage_recolour(&S, (u8)orange, c);
                for (i = 0; i < n; i++)
                    hud_send(&c[i], 0, 0, 0);
                svc_log(g_night ? "night colour" : "day colour");
            }
        }
        target = S.stage;
        if (g_bc_seq != seen_bc) {
            u32 ts;
            int rpm;
            seen_bc = g_bc_seq;
            SL_BARRIER();
            rpm = g_bc_rpm;
            ts = g_bc_us;
            if (t_last)
                t_ms += (ts - t_last) / 1000u; /* a running ms clock: now_us() wraps every 71 minutes */
            t_last = ts;
            sl_stages_feed(&L, t_ms, rpm);
            target = gate ? L.stage : 0;
            last_rpm = rpm;
            if (!pull && rpm >= rpm_set - 1000) {
                pull = 1;
                pull_max = pull_shown = pull_logic = pull_hidden = 0;
            }
            if (pull) {
                if (rpm > pull_max)
                    pull_max = rpm;
                if (L.stage > pull_logic)
                    pull_logic = L.stage;
                if (target > pull_shown)
                    pull_shown = target;
                if (!gate)
                    pull_hidden = 1;
                if (rpm < rpm_set - 1500 || (L.falling == 1 && !was_falling)) {
                    if (pull_max >= rpm_set - 500) { /* near the shift point: worth a line */
                        snprintf(b, sizeof b, "pull to %d rpm: shown stage %d (logic %d)%s, mode %d, %s", pull_max,
                                 pull_shown, pull_logic, pull_hidden ? ", hidden by Only in SPORT" : "",
                                 cfg->car.v[0], L.falling == 1 ? "ended by an upshift" : "revs dropped");
                        svc_event(b);
                    }
                    pull = 0;
                }
            }
            was_falling = L.falling == 1;
        } else if (!gate || us_since(g_bc_us, now) > 1000000u) {
            target = 0; /* hidden, or no rpm for a second */
        }
        if (target != S.stage) {
            n = (u32)sl_stage_to(&S, target, c);
            for (i = 0; i < n; i++)
                hud_send(&c[i], 0, 0, 0);
            (*changes)++;
        }
        usleep(2000);
    }
}

/* ---- the sport HUD (sporthud.h): SL_MODE=sport by hand, or the service when SL_DIR/sport-hud exists ---------------- *
 * Rev line from the 05.00 CD0 broadcast, gear and drive mode from the plugin's car data (SLP_CAR: driving.gear,
 * driving.mode, driving.speedActual), all drawn incrementally on the visible picture buffer; redrawn whole into the other
 * buffer and switched when the buffer holds many shapes (SP_SOFT while the revs are steady, SP_HARD at the latest), and on a
 * day/night change. It steps aside for routes and other clients exactly like the shift light (svc_session).
 * Files in SL_DIR (optional):
 *   sport-hud     exists: the service draws the sport HUD instead of the shift light
 *   sport-box     "x y w h": moves / scales the layout (default 0 0 126 77: as designed, for an F32 6WA HUD)
 *   sport-text    2, 3 or 4: the mode as the cluster's text on handle 2 street / 3 distance (default) / 4 unit; "draw": in
 *                 a 5x7 font of 2 px strokes (short names: COMF SPRT SPT+ ECO)
 *   mode-names    "<driving.mode value> <TEXT>" per line (default 3 COMFORT, 4 SPORT, 5 SPORT+, 7 ECO PRO)
 *   gear-ratios   rpm per km/h x 10 of gears 1, 2, ... (default for a ZF 8HP, final drive 3.154, ~2.0 m tyres)
 * SL_MODE=sport extras: SL_SECONDS=300, SL_DEMO=1 (made-up revs, gears and modes: no engine needed), SP_GEAR=<char> and
 * SP_MODE=<value> (fixed), SP_TEXT=2|3|4|draw, SP_SOFT=90 SP_HARD=160 (shapes per buffer), SP_LOG=2 (status line every
 * n seconds). */

#define SP_MODES 8
struct sp_cfg {
    int box[4], box_set; /* box_set: from sport-box; otherwise fitted to the measured picture buffer */
    int nmodes, mode_v[SP_MODES];
    char mode_t[SP_MODES][12];
    int nratios, ratios[10];
    int text_h; /* the mode on this text handle (2 street, 3 distance, 4 unit), 0 drawn */
    int bar_len;   /* characters of the text bar (sport-bar / SP_BAR, 8..44; default 32) */
    int text_bar;  /* the revs as a text bar on 2 (the info layout) */
    int text_rpm;  /* the rpm as text on 3 (the M layout) */
    int text_full; /* sport-text f (default): gear + mode on 2, rpm on 3, the picture only a low rev bar */
    int large;  /* sporthud.c's layout: 3 segments (default), 2 wide, 1 large, 0 classic */
    int tyre_mode;      /* the tyre screen: 0 off, 1 when stopped (default), 2 always (sport-tyres: off|stop|always) */
    int gear_est;       /* the gear from rpm / speed when the car sends no gear at all (sport-gear-est 0|1, SP_GEAR_EST; 0) */
    int tyre_div, tyre_warn; /* pressure: raw / tyre_div x 100 = bar x 100 (sport-tyre-scale "1 190": div, warn) */
    int w_day, w_night; /* the palette index of "white" by day / at night (sport-white "6 6"); -1: SL_WHITE */
};

static void sp_read_cfg(struct sp_cfg *k)
{
    static const int def_r[8] = { 657, 420, 282, 226, 173, 131, 108, 84 };
    char p[200], b[400];
    const char *q;
    int i, v, n;
    k->box[0] = 0;
    k->box[1] = 0;
    k->box[2] = 126;
    k->box[3] = 77;
    k->box_set = 0;
    snprintf(p, sizeof p, "%s/sport-box", g_dir);
    if (read_small(p, b, sizeof b) > 0) {
        int t[4];
        for (q = b, n = 0; n < 4 && *q; n++) {
            while (*q && (*q < '0' || *q > '9'))
                q++;
            for (v = 0; *q >= '0' && *q <= '9' && v < 10000; q++)
                v = v * 10 + (*q - '0');
            t[n] = v;
        }
        if (n == 4 && t[0] < 300 && t[1] < 300 && t[2] >= 30 && t[2] <= 400 && t[3] >= 20 && t[3] <= 300) {
            for (i = 0; i < 4; i++)
                k->box[i] = t[i];
            k->box_set = 1;
        }
    }
    k->tyre_mode = 1;
    k->tyre_div = 1;
    k->tyre_warn = 190;
    snprintf(p, sizeof p, "%s/sport-tyres", g_dir);
    if (read_small(p, b, sizeof b) > 0)
        k->tyre_mode = b[0] == 'o' && b[1] == 'f' ? 0 : b[0] == 'a' ? 2 : 1;
    q = getenv("SP_TYRES");
    if (q && *q)
        k->tyre_mode = q[0] == 'o' && q[1] == 'f' ? 0 : q[0] == 'a' ? 2 : 1;
    k->gear_est = 0; /* no estimated gear unless asked for (sport-gear-est 1): the car's driving.gear only */
    snprintf(p, sizeof p, "%s/sport-gear-est", g_dir);
    if (read_small(p, b, sizeof b) > 0)
        k->gear_est = b[0] != '0';
    if (getenv("SP_GEAR_EST"))
        k->gear_est = (int)env_num("SP_GEAR_EST", 0, 0, 1);
    g_rpm_stale_us = env_num("SP_RPM_STALE_MS", 500, 150, 3000) * 1000u;
    mh_tyre_unit = MH_BAR; /* sport-tyre-unit: bar | psi | kpa (SP_TYRE_UNIT) */
    snprintf(p, sizeof p, "%s/sport-tyre-unit", g_dir);
    q = read_small(p, b, sizeof b) > 0 ? b : 0;
    if (getenv("SP_TYRE_UNIT"))
        q = getenv("SP_TYRE_UNIT");
    if (q && (q[0] == 'p' || q[0] == 'P'))
        mh_tyre_unit = MH_PSI;
    else if (q && (q[0] == 'k' || q[0] == 'K'))
        mh_tyre_unit = MH_KPA;
    snprintf(p, sizeof p, "%s/sport-tyre-scale", g_dir);
    if (read_small(p, b, sizeof b) > 0) {
        for (q = b, v = 0; *q >= '0' && *q <= '9' && v < 10000; q++)
            v = v * 10 + (*q - '0');
        if (v >= 1 && v <= 1000)
            k->tyre_div = v;
        while (*q == ' ')
            q++;
        for (v = 0; *q >= '0' && *q <= '9' && v < 10000; q++)
            v = v * 10 + (*q - '0');
        if (v >= 50 && v <= 500)
            k->tyre_warn = v;
    }
    k->w_day = k->w_night = -1;
    snprintf(p, sizeof p, "%s/sport-white", g_dir);
    if (read_small(p, b, sizeof b) > 0) {
        int t[2] = { -1, -1 };
        for (q = b, n = 0; n < 2 && *q; n++) {
            while (*q && (*q < '0' || *q > '9'))
                q++;
            if (!*q)
                break;
            for (v = 0; *q >= '0' && *q <= '9' && v < 100; q++)
                v = v * 10 + (*q - '0');
            t[n] = v <= 15 && v != 7 ? v : -1;
        }
        k->w_day = t[0];
        k->w_night = t[1] >= 0 ? t[1] : t[0];
    }
    q = getenv("SP_WHITE"); /* one run: SP_WHITE=day[,night] */
    if (q && *q >= '0' && *q <= '9') {
        v = 0;
        for (; *q >= '0' && *q <= '9' && v < 100; q++)
            v = v * 10 + (*q - '0');
        k->w_day = k->w_night = v <= 15 && v != 7 ? v : -1;
        if (*q == ',' && q[1] >= '0' && q[1] <= '9') {
            for (v = 0, q++; *q >= '0' && *q <= '9' && v < 100; q++)
                v = v * 10 + (*q - '0');
            k->w_night = v <= 15 && v != 7 ? v : k->w_night;
        }
    }
    k->large = 6; /* photo (default: as the car photo of 2026-12-01), info (revs as a text bar), M, large: everything in the picture buffer (seen on an F30); wide: the rev line in the lane layer */
    snprintf(p, sizeof p, "%s/sport-layout", g_dir);
    if (g_buf_a == 19)
        k->large = 3; /* the big surface 250 x 116: segments (10 slanted rev cells, big gear, mode) */
    if (read_small(p, b, sizeof b) > 0 && !(g_buf_a == 19 && b[0] == 'p')) /* photo is the 120 x 72 design: not on 19 */
        k->large = b[0] == 'c' ? 0 : b[0] == 'l' ? 1 : b[0] == 's' ? 3 : b[0] == 'm' ? 4 : b[0] == 'i' ? 5 : b[0] == 'p' ? 6 : b[0] == 'b' ? 7 : 2;
    q = getenv("SP_LAYOUT");
    if (q && *q)
        k->large = q[0] == 'c' ? 0 : q[0] == 'l' ? 1 : q[0] == 's' ? 3 : q[0] == 'm' ? 4 : q[0] == 'i' ? 5 : q[0] == 'p' ? 6 : q[0] == 'b' ? 7 : 2;
    k->text_h = k->large ? 0 : 3; /* large: the mode drawn right of the gear; classic: the cluster's distance text */
    k->text_full = 0;
    snprintf(p, sizeof p, "%s/sport-text", g_dir);
    if (read_small(p, b, sizeof b) > 0)
    {
        k->text_full = b[0] == 'f';
        k->text_h = b[0] == 'f' ? 3 : b[0] == 'd' ? 0 : b[0] >= '2' && b[0] <= '4' ? b[0] - '0' : k->text_h;
    }
    q = getenv("SP_TEXT");
    if (q && *q)
    {
        k->text_full = q[0] == 'f';
        k->text_h = q[0] == 'f' ? 3 : q[0] == 'd' ? 0 : q[0] >= '2' && q[0] <= '4' ? q[0] - '0' : 3;
    }
    k->text_rpm = 0;
    if (k->large == 4 && !(q && *q && q[0] != 'm')) { /* M (an old sport-text file does not apply): every zone the cluster
        lets us use at once - the picture (rev bar + big gear), the big text line above km/h (the mode), the line under it
        (the rpm). SP_TEXT=d: the mode drawn in the picture instead */
        k->text_h = 2;
        k->text_full = 0;
        k->text_rpm = 1;
    }
    k->bar_len = 32;
    snprintf(p, sizeof p, "%s/sport-bar", g_dir);
    if (read_small(p, b, sizeof b) > 0) {
        for (q = b, v = 0; *q >= '0' && *q <= '9' && v < 100; q++)
            v = v * 10 + (*q - '0');
        if (v >= 8 && v <= SP_TEXT_MAX)
            k->bar_len = v;
    }
    q = getenv("SP_BAR");
    if (q && *q) {
        for (v = 0; *q >= '0' && *q <= '9' && v < 100; q++)
            v = v * 10 + (*q - '0');
        if (v >= 8 && v <= SP_TEXT_MAX)
            k->bar_len = v;
    }
    q = getenv("SP_TEXT");
    k->text_bar = 0;
    if (k->large == 5) { /* info: the revs as a text bar in the big line above km/h, the rpm under it; gear + mode drawn */
        k->text_h = 0;
        k->text_full = 0;
        k->text_rpm = 1;
        k->text_bar = 1;
    }
    if (k->large == 6 && !(q && *q)) { /* photo: the mode drawn (an old sport-text file does not apply) */
        k->text_h = 0;
        k->text_full = 0;
    }
    if (k->large == 4 && q && q[0] == 'd') {
        k->text_h = 0;
        k->text_full = 0;
    }
    k->nmodes = 4;
    k->mode_v[0] = 3; snprintf(k->mode_t[0], 12, k->text_h || k->large ? "COMFORT" : "COMF");
    k->mode_v[1] = 4; snprintf(k->mode_t[1], 12, k->text_h || k->large ? "SPORT" : "SPRT");
    k->mode_v[2] = 5; snprintf(k->mode_t[2], 12, k->text_h || k->large ? "SPORT+" : "SPT+");
    k->mode_v[3] = 7; snprintf(k->mode_t[3], 12, k->text_h || k->large ? "ECO PRO" : "ECO");
    snprintf(p, sizeof p, "%s/mode-names", g_dir);
    if (read_small(p, b, sizeof b) > 0) {
        k->nmodes = 0;
        for (q = b; *q && k->nmodes < SP_MODES;) {
            int got = 0;
            while (*q == ' ' || *q == '\t')
                q++;
            for (v = 0; *q >= '0' && *q <= '9' && v < 1000; q++, got = 1)
                v = v * 10 + (*q - '0');
            while (*q == ' ' || *q == '\t')
                q++;
            if (got) {
                for (i = 0; *q && *q != '\n' && *q != '\r' && i < 11; q++)
                    k->mode_t[k->nmodes][i++] = *q;
                k->mode_t[k->nmodes][i] = 0;
                k->mode_v[k->nmodes++] = v;
            }
            while (*q && *q != '\n')
                q++;
            if (*q)
                q++;
        }
    }
    k->nratios = 8;
    for (i = 0; i < 8; i++)
        k->ratios[i] = def_r[i];
    snprintf(p, sizeof p, "%s/gear-ratios", g_dir);
    if (read_small(p, b, sizeof b) > 0) {
        k->nratios = 0;
        for (q = b; *q && k->nratios < 10;) {
            while (*q && (*q < '0' || *q > '9'))
                q++;
            for (v = 0; *q >= '0' && *q <= '9' && v < 100000; q++)
                v = v * 10 + (*q - '0');
            if (v > 0)
                k->ratios[k->nratios++] = v;
        }
        if (!k->nratios) {
            k->nratios = 8;
            for (i = 0; i < 8; i++)
                k->ratios[i] = def_r[i];
        }
    }
}

static const char *sp_mode_text(const struct sp_cfg *k, int v)
{
    int i;
    for (i = 0; i < k->nmodes; i++)
        if (k->mode_v[i] == v)
            return k->mode_t[i];
    return "";
}

static int str_eq(const char *a, const char *b) { return streq(a, b); }

static void sp_send(struct sp_hud *H)
{
    int i;
    for (i = 0; i < H->n; i++)
        hud_send(&H->c[i], 0, 0, 0);
    sp_reset(H);
}

/* made-up revs for SL_DEMO: pulls through 1st to 3rd, back to idle; t in ms */
static void sp_demo(u32 t, int *rpm, char *gear, int *mode)
{
    u32 c = t % 16000u, m = (t / 16000u) % 4u;
    static const int modes[4] = { 3, 4, 5, 7 };
    *mode = modes[m];
    if (c < 1500) {
        *rpm = 800;
        *gear = 'N';
    } else if (c < 4500) {
        *rpm = 1200 + (int)sl_udiv((c - 1500u) * 5600u, 3000u);
        *gear = '1';
    } else if (c < 7500) {
        *rpm = 4300 + (int)sl_udiv((c - 4500u) * 2500u, 3000u);
        *gear = '2';
    } else if (c < 10500) {
        *rpm = 4700 + (int)sl_udiv((c - 7500u) * 2200u, 3000u);
        *gear = '3';
    } else if (c < 14000) {
        *rpm = 6900 - (int)sl_udiv((c - 10500u) * 6100u, 3500u);
        *gear = '3';
    } else {
        *rpm = 800;
        *gear = 'D';
    }
}

/* ImageGetSize (C04) of handle h on 82/00: 1 with *w x *ht, 0 when the cluster gives no size in 1.5 s */
/* the cluster acknowledges a picture at once (~40 ms with the engine running) but draws it later, one by one: on
   2026-12-04 14:38 83 pictures in 30 s left it busy for ~30 s more (ImageGetSize unanswered until then; the HUD
   showed gear 2 in 6th). ImageGetSize answers after the pictures before it are drawn, so asking it after each
   picture waits for the drawing: no queue builds up. Returns the ms it took, or -1 */
static int hud_measure(u16 h, u32 *w, u32 *ht);
static int hud_drawn(u16 h)
{
    u32 w = 0, ht = 0, t = now_us();
    if (!hud_measure(h, &w, &ht))
        return -1;
    return (int)((now_us() - t) / 1000u);
}

static int hud_measure(u16 h, u32 *w, u32 *ht)
{
    u8 p[2];
    u32 t, i;
    g_scan_n = 0;
    SL_BARRIER();
    g_scan_on = 1;
    p[0] = (u8)(h >> 8);
    p[1] = (u8)h;
    if (dsi_send(g_hud, 0x82, 0x00, 0xC04, HUD_OP_CALL, p, 2) != 0) {
        g_scan_on = 0;
        return 0;
    }
    t = now_us();
    while (now_us() - t < 1500000u) {
        for (i = 0; i < g_scan_n && i < SCAN_MAX; i++) {
            const struct scan_ans *a = &g_scan[i];
            if (a->op == HUD_OP_RESULTACK && a->len >= 6 && a->inst == 0 && (u16)(a->p[0] << 8 | a->p[1]) == h) {
                *w = (u32)(a->p[2] << 8 | a->p[3]);
                *ht = (u32)(a->p[4] << 8 | a->p[5]);
                g_scan_on = 0;
                return *w > 0 && *ht > 0;
            }
        }
        g_alive_us = now_us();
        usleep(20000);
    }
    g_scan_on = 0;
    return 0;
}

static int sp_session2(struct svc_cfg *cfg, int dev, u8 white, u32 c_day, u32 c_night, u32 *changes);
static int sp_session_bmp(struct svc_cfg *cfg, int dev, u32 *changes);

/* Big sport HUD: the second layout's surfaces 19/20 (250 x 116, frame 16) seen on the F80 HUD, drawn with the same
   polygon calls as 5/6. Default on; the file sport-bufs saying 5 (or SP_BUFS) keeps 5/6. Refused: back to 5/6. */
static void bufs_set(int big)
{
    if (big) {
        g_buf_a = 19;
        g_buf_b = 20;
        g_frame2 = 16;
        g_hud_max = 20;
    } else {
        g_buf_a = 5;
        g_buf_b = 6;
        g_frame2 = 0;
        g_hud_max = 6;
    }
}

static void bufs_choose(void)
{
    char p[200], b[8];
    int big;
    if (g_bufs_env)
        return;
    if (g_big_off && g_big_soft && now_us() - g_big_t >= 60000000u) /* a passing refusal: the big surface again */
        g_big_off = g_big_soft = 0;
    big = !g_big_off;
    snprintf(p, sizeof p, "%s/sport-bufs", g_dir);
    if (read_small(p, b, sizeof b) > 0 && b[0] == '5')
        big = 0;
    bufs_set(big);
}

static void bufs_fallback(int soft, const char *why)
{
    char b[200];
    snprintf(b, sizeof b, "big surface 19/20: %s - the sport HUD goes back to surfaces 5/6", why);
    svc_event(b);
    g_big_off = 1;
    g_big_soft = soft;
    g_big_t = now_us();
    bufs_set(0);
}

/* the session, and after it the lane layer emptied (the wide layout), as the factory navigation leaves it: 10 shown */
static int sp_session(struct svc_cfg *cfg, int dev, u8 white, u32 c_day, u32 c_night, u32 *changes)
{
    int r;
    {
        struct sp_cfg K0;
        sp_read_cfg(&K0);
        if (K0.large == 7)
            return sp_session_bmp(cfg, dev, changes);
    }
    bufs_choose();
    r = sp_session2(cfg, dev, white, c_day, c_night, changes);
    if (sp_wide()) {
        struct hud_call c[3];
        int i;
        hud_remove_all(&c[0], HUD_LANE_A);
        hud_remove_all(&c[1], HUD_LANE_B);
        hud_switch(&c[2], HUD_LANE_A, HUD_LANE_B);
        for (i = 0; i < 3; i++)
            hud_send(&c[i], 0, 0, 0);
        g_hud_max = HUD_BUF_B;
    }
    return r;
}

/* layout "bitmap" (sport-layout b / SP_LAYOUT=b): no drawing calls at all - the whole sport HUD is ONE picture on
   surface 19 (250 x 116, HUD and cluster), coded NBT_RLE16 as the NBT's own navigation codes pictures for the F80
   6WA (BitmapType 0x83, 16-bit ARGB1555; the car showed it sharp on 2026-12-02). A new picture only when the lit
   cells (10), the gear or the mode change; each one replaces the last (one picture per handle in the cluster). */
/* our two pictures off the HUD: emptied and hidden (before the BMW navigation, a route or another client draws,
   and at the end) - the simulation showed the last picture staying over the guidance (2026-12-04). And panel 1 (the
   navigation frame) shown again: we hide it while we draw, and on the 6WA the guidance picture (5/6: the BMW
   navigation's, nbtevo-carplay-advanced's CarPlay arrow) only shows with it visible (car, 2026-12-08). */
static void bmp_layers_off(void)
{
    struct hud_call c;
    hud_remove_all(&c, 20);
    hud_send(&c, 1000, 0, 0);
    hud_vis(&c, 20, 0);
    hud_send(&c, 1000, 0, 0);
    hud_remove_all(&c, 19);
    hud_send(&c, 1000, 0, 0);
    hud_vis(&c, 19, 0);
    hud_send(&c, 1000, 0, 0);
    hud_vis(&c, HUD_FRAME, 1);
    hud_send(&c, 1000, 0, 0);
}

/* the HUD style (sport-style: "m" the M band, "curve" the S band; written by the iDrive menu or chon-giao-dien.bat;
   SP_STYLE overrides): read with the settings, once a second, so a new choice shows without a restart */
static int bmp_style(void)
{
    char pp[200], bb[16];
    const char *e = getenv("SP_STYLE");
    if (e && *e)
        return e[0] == 'c' || e[0] == '1' ? MH_STYLE_CURVE : MH_STYLE_M;
    snprintf(pp, sizeof pp, "%s/sport-style", g_dir);
    if (read_small(pp, bb, sizeof bb) > 0 && (bb[0] == 'c' || bb[0] == '1'))
        return MH_STYLE_CURVE;
    return MH_STYLE_M;
}

/* the temperature screen chosen (sport-temps: on; written by the iDrive menu "HUD: Nhiet do dau/nuoc" or
   chon-giao-dien.bat; SP_TEMPS=1 overrides) */
static int bmp_temps_on(void)
{
    char pp[200], bb[8];
    const char *e = getenv("SP_TEMPS");
    if (e && *e)
        return e[0] == '1';
    snprintf(pp, sizeof pp, "%s/sport-temps", g_dir);
    return read_small(pp, bb, sizeof bb) > 1 && bb[0] == 'o' && bb[1] == 'n';
}

/* a usable temperature from the car file: -40..200 C, else none; an oil 0 next to a warm coolant is the placeholder
   MGD4096's Gauge App saw at the start (its commit c3742f9) */
static int temp_ok(int t) { return t >= -40 && t <= 200 ? t : SL_TEMP_NONE; }

/* the shift point of the bitmap HUD: the iDrive menu's "Shift point" (SLP_F_RPM, cfg->rpm, read once a second);
   SP_SHIFT overrides. It was a fixed 7,200 (the M3's) until 2026-12-15: never reached by the test F30's N20. */
static int bmp_shift(const struct svc_cfg *cfg)
{
    const char *e = getenv("SP_SHIFT");
    if (e && *e)
        return (int)env_num("SP_SHIFT", MH_SHIFT_DEFAULT, 3000, 8000);
    return cfg->rpm >= 3000 && cfg->rpm <= 8000 ? cfg->rpm : MH_SHIFT_DEFAULT;
}

/* the drawn-wait setting (sport-sync: "2" = every 2nd picture, a car test; else 1) */
static int bmp_sync_file(void)
{
    char pp[200], bb[8];
    snprintf(pp, sizeof pp, "%s/sport-sync", g_dir);
    return read_small(pp, bb, sizeof bb) > 0 && bb[0] == '2' ? 2 : 1;
}

static int sp_session_bmp(struct svc_cfg *cfg, int dev, u32 *changes)
{
    struct sp_cfg K;
    struct hud_call c[1];
    u32 t0 = now_us(), t_poll = 0, t_route = 0, t_log = 0, w = 0, ht = 0, bytes = 0, sends = 0, ms_sum = 0, ms_max = 0, oks = 0;
    u32 secs = dev ? env_num("SL_SECONDS", 300, 5, 86400) : 0, log_s = env_num("SP_LOG", 2, 0, 60);
    u32 demo = dev ? env_num("SL_DEMO", 0, 0, 1) : 0;
    int lo = (int)env_num("SP_BMP_LO", 1000, 0, 9000), hi = (int)env_num("SP_BMP_HI", 7000, 1000, 9900);
    int clr = (int)env_num("SP_BMPCLR", 0, 0, 1);
    /* two layers (Tuan Vu's video 14:56: his band follows the revs at once - he sends only what changes): 19 holds
       what changes seldom (gear, mode, labels, the unlit band), 20 only the lit band, ~1 KB a picture */
    static struct bmp crop, lay;
    u32 sent_seq = 0, t_band = 0;
    const char *fix_gear = dev ? env_str("SP_GEAR", "") : "";
    int fix_mode = dev && *env_str("SP_MODE", "") ? (int)env_num("SP_MODE", 3, 0, 255) : -1;
    int rpm = 0, mode_v = -1, lit = 0, d_lit = -1, fails = 0, style_tv = *env_str("SP_BMPSTYLE", "") == 't';
    int tyre_demo = dev ? (int)env_num("SP_TYRE_DEMO", 0, 0, 1) : 0, tyres_on = 0, d_tp[4] = { -9, -9, -9, -9 },
        d_tt[4] = { -9, -9, -9, -9 };
    u32 t_tyre_ask = 0, t_stopped = now_us();
    /* The revs drawn are the real ones only: the newest CD0 reading, no look-ahead. The owner forbade predicting the
       revs (2026-12-15 18:31); the look-ahead (SP_PRED) and its slope are gone. */
    u32 bmp_min_us = env_num("SP_BMPMIN", 0, 0, 2000) * 1000u, sync_sum = 0, sync_n = 0, sync_max = 0, sync_miss = 0;
    int sync_on = (int)env_num("SP_SYNC", 1, 0, 1), nocrop = (int)env_num("SP_NOCROP", 0, 0, 1);
    /* sport-sync "2" (SP_SYNCN=2), a car test: wait for the drawn answer after every 2nd rev picture, so one picture is
       sent while the cluster still draws the one before. Real revs only. Helps only if the ~246 ms wait (car 2026-12-15,
       the same for every size) is a fixed answer delay rather than drawing; if the cluster draws for real, the wait
       doubles (~490 ms; the simulator shows the band slower, 515 -> 640 ms): back to every picture by itself when a
       wait passes 380 ms or goes unanswered. */
    int sync_every = (int)env_num("SP_SYNCN", bmp_sync_file(), 1, 2), unsynced = 0;
    u32 p_seq = 0, bc_n = 0, t_rate = now_us(), bc_rate = 0;
    char gear = 0, d_gear = 1, d_mode[16], b[200];
    const char *mode_txt = "";
    u16 H = 19;
    u32 t_carf = 0, car_us = env_num("SP_CARMS", 50, 20, 250) * 1000u, tr_seen_p = 1, tr_seen_t = 0;
    /* the tyre screen after this long stopped (sport-tyre-delay seconds, SP_TYRE_DELAY; 2, was a fixed 5) */
    u32 tyre_delay_us = 2000000u;
    int was_moving = 1;
    /* 2026-12-15 (owner: smooth and accurate, real revs): the band in 40-rpm steps (the drawing's own resolution;
       was 80), and the anti-flicker margin only at idle (below SP_IDLEMAX, 1500 rpm), where the revs wobble; above
       it every 40-rpm change is drawn. The cluster's ~4 pictures a second stay the limit. */
    int l_gcode = -2, tseen = 0, hyst = (int)env_num("SP_HYST", 60, 0, 200),
        idle_max = (int)env_num("SP_IDLEMAX", 1500, 0, 9000);
    u32 gseen = 0;
    unsigned camera_revision=~0u;
    int camera_was_shown=0;
    int style = (mh_shift = bmp_shift(cfg), bmp_style()), temps = bmp_temps_on(), temps_shown = 0, d_cool = SL_TEMP_NONE - 1, d_oil = SL_TEMP_NONE - 1;

    sp_read_cfg(&K);
    svc_read(cfg);
    g_hud_max = 0x40; /* 19, 20 and 16 are above the old layouts' limit: without this every set-up call was refused
                         locally (car 14:11: "refused to send 204 0013 01", 19 never shown, the HUD empty) */
    g_bmp_nowait = (int)env_num("SP_SEGNOWAIT", 1, 0, 1); /* car 14:19: ~360 ms a picture, all accepted (waiting for each: ~1.6 s) */
    /* the pause after each segment was most of a picture's time (car 14:19: ~26 ms a segment with 20 ms pause): now
       none, and 4 ms more after each picture the cluster does not take (up to 20) */
    g_bmp_gap = env_num("SP_SEGGAP", 0, 0, 200);
    g_bmp_rle16 = 1;
    g_bmp_hdr[0] = 0x83;
    g_bmp_hdr[1] = 1;
    g_bmp_hdr[2] = 1;
    g_bmp_hdr[3] = 0;
    g_bmp_seg = (int)env_num("SP_SEG", 438, 50, 438);
    g_bmp_tx = env_num("SP_TX", 0, 0, 7);
    g_bmp_tgahdr = -1;
    g_bmp_raw = 0;
    g_bmp_geo = 0;
    g_bmp_x = 0;
    if (!hud_measure(H, &w, &ht) || w < 200 || ht < 100 || w > BMP_MAX_W || ht > BMP_MAX_H) {
        snprintf(b, sizeof b, "bitmap HUD: surface 19 has no usable size (%u x %u): HUD off or M View? tried again", w, ht);
        svc_event(b);
        return SV_FAIL;
    }
    clear_hud();
    hud_vis(&c[0], 5, 0);
    hud_send(&c[0], 1000, 0, 0);
    hud_vis(&c[0], 6, 0);
    hud_send(&c[0], 1000, 0, 0);
    hud_remove_all(&c[0], 20);
    hud_send(&c[0], 1000, 0, 0);
    hud_vis(&c[0], 20, 0);
    hud_send(&c[0], 1000, 0, 0);

    hud_remove_all(&c[0], H);
    hud_send(&c[0], 1000, 0, 0);
    /* black patches over the picture (car photos 14:06, 14:27: in rev cells and the gear, changing with the picture):
       the panel (1) and 16 are shown with 19 since the first picture tests; the old big layout's comment says the 5/6
       frame drew a black shape over 19. SP_BMPFRAME / SP_BMP16 (0/1) say which of them is shown (a test). */
    {
        /* owner 14:44 (Tuan Vu's video has no black): the black is the old picture's trapezoid - the navigation
           panel (instance 1) drawn black over 19 where they overlap. So the panel is hidden by default; the file
           sport-bmpframe saying 1 (or SP_BMPFRAME=1) shows it again, should 19 need it. */
        int fr = 0, s16 = (int)env_num("SP_BMP16", 1, 0, 1);
        {
            char pp[200], bb[8];
            snprintf(pp, sizeof pp, "%s/sport-bmpframe", g_dir);
            if (read_small(pp, bb, sizeof bb) > 0)
                fr = bb[0] == '1';
            if (getenv("SP_BMPFRAME"))
                fr = (int)env_num("SP_BMPFRAME", 0, 0, 1);
            /* ONE picture (19) only: two pictures (19 + 20) broke up with the engine running (2026-12-04), and pictures
               do not stack on one surface (2026-12-10) - the polygon, delta and two-layer experiments are removed */
            snprintf(pp, sizeof pp, "%s/sport-tyre-delay", g_dir); /* seconds stopped before the tyre screen (0..30) */
            if (read_small(pp, bb, sizeof bb) > 0 && bb[0] >= '0' && bb[0] <= '9')
                tyre_delay_us = (u32)sl_text_int(bb, 2) * 1000000u;
            if (getenv("SP_TYRE_DELAY"))
                tyre_delay_us = env_num("SP_TYRE_DELAY", 2, 0, 30) * 1000000u;
            if (tyre_delay_us > 30000000u)
                tyre_delay_us = 30000000u;
            snprintf(pp, sizeof pp, "%s/sport-tx", g_dir); /* the C05 channel: 0 (default) or 1 (asynchronous) */
            if (!getenv("SP_TX") && read_small(pp, bb, sizeof bb) > 0 && (bb[0] == '0' || bb[0] == '1'))
                g_bmp_tx = (u32)(bb[0] - '0');
        }
        hud_remove_all(&c[0], 16);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], HUD_FRAME, fr);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], 16, s16);
        hud_send(&c[0], 1000, 0, 0);
        snprintf(b, sizeof b, "bitmap HUD: panel 1 %s, 16 emptied and %s, one picture (19), tx %u, style %s, shift %d, "
                 "drawn wait every %d", fr ? "shown" : "hidden", s16 ? "shown" : "hidden", g_bmp_tx,
                 style == MH_STYLE_CURVE ? "curve" : "m", mh_shift, sync_every);
        svc_event(b);
    }
    hud_vis(&c[0], H, 1);
    hud_send(&c[0], 1000, 0, 0);
    d_mode[0] = 0;
    snprintf(b, sizeof b, "bitmap HUD: surface 19 %u x %u, NBT RLE16, seg %d tx %u%s gap %u ms, rev cells %d..%d rpm", w, ht,
             g_bmp_seg, g_bmp_tx, g_bmp_nowait ? " no-wait" : "", g_bmp_gap, lo, hi);
    svc_event(b);
    for (;;) {
        u32 now = now_us();
        g_alive_us = now;
        if (g_stop || (dev && (g_dev_end_us ? (int)(now - g_dev_end_us) >= 0 : now - t0 >= secs * 1000000u))) {
            bmp_layers_off();
            clear_hud();
            return SV_STOP;
        }
        if (g_foreign && !g_force) {
            u32 t = now_us();
            bmp_layers_off();
            while (now_us() - t < 1500000u && !route_active() && svc_sleep(100))
                ;
            return route_active() ? SV_ROUTE : SV_FOREIGN;
        }
        if (!dsi_up())
            return SV_LOST;
        if (!g_force && now - t_route >= 500000u) {
            t_route = now;
            if (route_active()) {
                bmp_layers_off();
                return SV_ROUTE;
            }
        }
        if (now - t_poll >= 1000000u) { /* the app's settings (6 small files on flash): once a second is enough - the
                                            gear and navigation come from the car file, read every 50 ms below */
            t_poll = now;
            svc_read(cfg);
            if (dev)
                cfg->on = 1;
            if (!cfg->on) {
                bmp_layers_off();
                clear_hud();
                return SV_OFF;
            }
            if (cfg->car.v[4] > 0 && !g_force) {
                bmp_layers_off();
                return SV_NAV;
            }
            if (!demo) {
                mode_v = fix_mode >= 0 ? fix_mode : cfg->car.v[0];
                mode_txt = sp_mode_text(&K, mode_v);
            }
            {
                int tn = bmp_temps_on();
                if (tn != temps) {
                    temps = tn;
                    snprintf(b, sizeof b, "bitmap HUD: screen %s", temps ? "temperatures" : "revs");
                    svc_event(b);
                }
            }
            {
                int sh = bmp_shift(cfg);
                if (sh != mh_shift) {
                    mh_shift = sh;
                    d_lit = -1;
                    snprintf(b, sizeof b, "bitmap HUD: shift point %d rpm", sh);
                    svc_event(b);
                }
            }
            {
                int st = bmp_style();
                if (st != style) { /* a new style chosen: the next picture is the new one (it replaces the old) */
                    style = st;
                    d_lit = -1;
                    snprintf(b, sizeof b, "bitmap HUD: style %s", style == MH_STYLE_CURVE ? "curve" : "m");
                    svc_event(b);
                }
            }
        }
        if (demo) {
            int dm;
            char dg;
            sp_demo((now - t0) / 1000u, &rpm, &dg, &dm);
            gear = dg;
            mode_txt = sp_mode_text(&K, dm);
        } else {
            rpm = !g_bc_seq || us_since(g_bc_us, now) > g_rpm_stale_us ? 0 : g_bc_rpm; /* no CD0 for 0.5 s: no revs shown */
            if (now - t_carf >= car_us) { /* only the plugin's car-data file (gear, mode), every 50 ms: the gear no
                                             longer waits up to 250 ms for the full settings read (audit 2026-12-08b) */
                char cb[200];
                t_carf = now;
                if (read_small(SLP_CAR, cb, sizeof cb) > 0)
                    sl_car_parse(&cfg->car, cb);
                if (cfg->car.v[4] > 0 && !g_force) { /* navigation guidance: yield at once, not at the next settings read */
                    bmp_layers_off();
                    return SV_NAV;
                }
            }
            gear = *fix_gear ? *fix_gear : sp_gear_of(cfg->car.v[2], rpm, cfg->car.v[6], K.ratios, K.gear_est ? K.nratios : 0, gear);
            if (cfg->car.v[2] != l_gcode) { /* every gear code the car sends, as it comes: the F80 DCT mapping from a drive */
                snprintf(b, sizeof b, "gear code %d -> %c (was %d; rpm %d, speed %d, mode %d)", cfg->car.v[2], gear ? gear : '-',
                         l_gcode, g_bc_rpm, cfg->car.v[6], cfg->car.v[0]);
                if (cfg->car.v[2] >= -1 && cfg->car.v[2] < 30 && !(gseen & (1u << (cfg->car.v[2] + 1)))) {
                    gseen |= 1u << (cfg->car.v[2] + 1); /* each code once per run in events.log (kept on flash) */
                    svc_event(b);
                } else
                    svc_log(b);
                l_gcode = cfg->car.v[2];
            }
            if (g_bc_seq != p_seq) { /* a new rev reading (counted for the log) */
                p_seq = g_bc_seq;
                bc_n++;
            }
            if (now - t_rate >= 5000000u) {
                bc_rate = bc_n;
                bc_n = 0;
                t_rate = now;
            }
        }
        if (style_tv) {
            lit = 0; /* 10 cells from lo to hi rpm, no division: count the steps */
            if (rpm > lo) {
                int step = 0, r;
                for (r = hi - lo; r >= 10; r -= 10)
                    step++; /* (hi - lo) / 10 */
                for (r = lo + step; r <= rpm && lit < 10; r += step)
                    lit++;
            }
        } else /* the M band: in 40-rpm steps (its drawing resolution); the shift colour at once */
            lit = rpm <= 0 ? 0 : rpm >= MH_SHIFT ? 10000 : (int)sl_udiv((u32)rpm + 20u, 40u) * 40;
        if (!style_tv && d_lit > 0 && d_lit < 10000 && lit > 0 && lit < idle_max && d_lit < idle_max &&
                 (rpm > d_lit ? rpm - d_lit : d_lit - rpm) < hyst)
            lit = d_lit; /* hysteresis at idle: revs wobbling across a 40-rpm step no longer send a new picture 3 times a
                            second (MOST and NBT load for nothing); a real change of >= SP_HYST rpm (60) still does */
        deck_alert_poll(now);
        if (deck_alert_override()) {
            if(!camera_was_shown || camera_revision!=deck_alert_revision) {
                int op;
                bmp_init(&g_bmp,250,116,0);
                deck_alert_draw(&g_bmp);
                g_bmp_x=g_bmp_y=0;
                op=hud_bitmap_try(H,&g_bmp,1000,&bytes);
                if(op==HUD_OP_RESULTACK && sync_on)(void)hud_drawn(H);
                if(op==HUD_OP_RESULTACK){camera_revision=deck_alert_revision;camera_was_shown=1;}
            }
            usleep(20000);
            continue;
        }
        if(camera_was_shown){camera_was_shown=0;d_lit=-1;temps_shown=0;tyres_on=0;}
        if (temps) { /* the oil and coolant screen instead of the revs: a new picture when a value changes by 1 C */
            int cool = temp_ok(cfg->car.v[7]), oil = temp_ok(cfg->car.v[8]);
            if (oil == 0 && cool > 40)
                oil = SL_TEMP_NONE;
            if (!temps_shown || cool != d_cool || oil != d_oil) {
                int bx = 0, by = 0, op;
                u32 ts = now_us();
                mh_temps(&g_bmp, cool, oil);
                if (!nocrop && bmp_crop(&g_bmp, &crop, &bx, &by)) {
                    g_bmp_x = bx, g_bmp_y = by;
                    op = hud_bitmap_try(H, &crop, 1000, &bytes);
                } else
                    op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
                g_bmp_x = g_bmp_y = 0;
                if (op == HUD_OP_RESULTACK && sync_on)
                    (void)hud_drawn(H);
                sends++;
                if (op == HUD_OP_RESULTACK)
                    oks++;
                if (!temps_shown || (d_cool <= SL_TEMP_NONE) != (cool <= SL_TEMP_NONE) || (d_oil <= SL_TEMP_NONE) != (oil <= SL_TEMP_NONE)) {
                    snprintf(b, sizeof b, "bitmap HUD: temperature screen coolant %d oil %d C (raw %d %d), %u bytes, %u ms, %s", cool,
                             oil, cfg->car.v[7], cfg->car.v[8], bytes, (now_us() - ts) / 1000u,
                             op == HUD_OP_RESULTACK ? "accepted" : "NOT accepted");
                    svc_event(b);
                }
                d_cool = cool, d_oil = oil, temps_shown = 1;
                (*changes)++;
            }
            if (log_s && now - t_log >= log_s * 1000000u) {
                t_log = now;
                snprintf(b, sizeof b, "bitmap HUD: temperatures coolant %d oil %d C (car %d %d); %u pictures (%u accepted), last %u bytes",
                         cool, oil, cfg->car.v[7], cfg->car.v[8], sends, oks, bytes);
                svc_log(b);
            }
            usleep(20000);
            continue;
        }
        if (temps_shown) { /* back to the revs */
            temps_shown = 0;
            d_lit = -1;
            d_cool = d_oil = SL_TEMP_NONE - 1;
        }
        { /* the tyre screen (sport-tyres: off | stop (default) | always): asked every 5 s, shown when stopped 5 s */
            int tp[4], tt[4], j, any = 0, spd = demo ? 0 : cfg->car.v[6], want;
            if (K.tyre_mode && g_veh && now - t_tyre_ask >= 5000000u) {
                t_tyre_ask = now;
                dsi_send(g_veh, 0x05, 0x00, 0xC02, 1, 0, 0);
                dsi_send(g_veh, 0x05, 0x00, 0xC09, 1, 0, 0);
            }
            tr_seen_t = 0;
            for (j = 0; j < 4; j++) /* a checksum of the eight raw words: logged when it changes */
                tr_seen_t = tr_seen_t * 31u + g_tyre_p[j] * 7u + g_tyre_t[j];
            if ((g_tyre_p_us || g_tyre_t_us) && tr_seen_t != tr_seen_p) { /* the raw answers when they change (the TPMS
                                                                           hunt: values while driving vs the iDrive screen) */
                tr_seen_p = tr_seen_t;
                snprintf(b, sizeof b, "tyres raw C02 %04x %04x %04x %04x, C09 %04x %04x %04x %04x (FL FR RL RR; speed %d)",
                         g_tyre_p[0], g_tyre_p[1], g_tyre_p[2], g_tyre_p[3], g_tyre_t[0], g_tyre_t[1], g_tyre_t[2], g_tyre_t[3],
                         cfg->car.v[6]);
                if (!tseen && ((g_tyre_p[0] < 0xFFF0 && g_tyre_p_us) || (g_tyre_t[0] < 0xFFF0 && g_tyre_t_us))) {
                    tseen = 1; /* the first real tyre reading of this run: kept in events.log */
                    svc_event(b);
                } else
                    svc_log(b);
            }
            for (j = 0; j < 4; j++) {
                u16 rp = g_tyre_p[j], rt = g_tyre_t[j];
                tp[j] = !g_tyre_p_us || us_since(g_tyre_p_us, now) > 30000000u || rp >= 0xFFF0 ? -1 : (int)sl_udiv((u32)rp, (u32)K.tyre_div);
                tt[j] = !g_tyre_t_us || us_since(g_tyre_t_us, now) > 30000000u || rt >= 0xFFF0 ? -999 : (int)rt - 40;
                if (tp[j] > 500 || tp[j] < 20)
                    tp[j] = -1;
                if (tt[j] > 150 || tt[j] < -40)
                    tt[j] = -999;
                if (tp[j] >= 0 || tt[j] > -100)
                    any = 1;
            }
            if (tyre_demo) {
                static const int dp[4] = { 230, 232, 240, 180 }, dt[4] = { 28, 29, 31, 35 };
                for (j = 0; j < 4; j++)
                    tp[j] = dp[j], tt[j] = dt[j];
                any = 1;
            }
            if (spd != 0)
                t_stopped = now;
            else if (was_moving) /* just stopped: ask the tyres now, not at the next 5 s tick (the screen waited for it) */
                t_tyre_ask = 0;
            was_moving = spd != 0;
            want = K.tyre_mode == 2 || tyre_demo || (K.tyre_mode == 1 && any && spd == 0 && now - t_stopped >= tyre_delay_us);
            if (want) {
                int same = tyres_on;
                for (j = 0; j < 4 && same; j++)
                    same = tp[j] == d_tp[j] && tt[j] == d_tt[j];
                if (!same) {
                    u32 ts = now_us();
                    int op;
                    g_bmp_x = g_bmp_y = 0;
                    mh_tyres(&g_bmp, tp, tt, K.tyre_warn);
                    { /* cut to its content like the rev picture (it went whole: 250 x 116), then wait until drawn so
                         no rev picture queues behind it (owner 2026-12-10: "switching to the tyre screen is laggy") */
                        int bx = 0, by = 0;
                        if (!nocrop && bmp_crop(&g_bmp, &crop, &bx, &by)) {
                            g_bmp_x = bx, g_bmp_y = by;
                            op = hud_bitmap_try(H, &crop, 1000, &bytes);
                        } else
                            op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
                        g_bmp_x = g_bmp_y = 0;
                        if (op == HUD_OP_RESULTACK && sync_on)
                            (void)hud_drawn(H);
                    }
                    if (!tyres_on) {
                        snprintf(b, sizeof b, "bitmap HUD: tyre screen %d %d %d %d (bar x 100), %d %d %d %d C, %u ms, %s", tp[0],
                                 tp[1], tp[2], tp[3], tt[0], tt[1], tt[2], tt[3], (now_us() - ts) / 1000u,
                                 op == HUD_OP_RESULTACK ? "accepted" : "NOT accepted");
                        svc_event(b);
                    }
                    for (j = 0; j < 4; j++)
                        d_tp[j] = tp[j], d_tt[j] = tt[j];
                    tyres_on = 1;
                }
                usleep(5000);
                continue;
            }
            if (tyres_on) { /* moving again: the rev picture */
                tyres_on = 0;
                d_lit = -1;
            }
        }
        /* at most one band picture per rev reading (CD0, ~10 a second): more only loads the MOST bus (the car felt
           laggy, 2026-12-04); the demo has no readings: every 100 ms */
        /* car 2026-12-04 09:39: a ~4 KB picture took 110 ms all told - faster than the revs come (~100 ms apart):
           with the look-ahead on, a picture may go between two readings too (the band moved on by the slope), at
           most one per SP_BMPMIN ms (80), so the band moves ~12 times a second instead of ~9 */
        /* 2026-12-04 13:10 the car: "very laggy, nothing like the cluster" - not reproduced in the simulation, which
           cannot know whether the cluster draws each picture as it acknowledges it or queues them: at most one
           picture per SP_BMPMIN ms (200 = 5 a second) and no look-ahead by default until the car's log says more */
        if ((lit != d_lit && now - t_band >= bmp_min_us &&
             (demo || g_bc_seq != sent_seq)) ||
            gear != d_gear ||
            !str_eq(mode_txt, d_mode)) {
            u32 ts = now_us(), ms;
            int op;
            sent_seq = g_bc_seq;
            t_band = now;
            if (!style_tv) {
                /* one picture: the static part (smooth) and the lit band (crisp, fewer bytes), cut to the drawn box -
                   placed at X, Y (the engine-off photo 09:31 showed the cut picture in its right place) */
                int r = lit >= 10000 ? rpm : lit, bx = 0, by = 0, i2;
                if (style == MH_STYLE_CURVE)
                    mh_curve(&g_bmp, r, gear ? gear : '-', mode_txt);
                else {
                    mh_part(&g_bmp, r, gear ? gear : '-', mode_txt, 1); /* r: the gear red at the shift */
                    mh_part(&lay, r, gear ? gear : '-', mode_txt, 2);
                    for (i2 = 0; i2 < 250 * 116; i2++)
                        if (lay.px[i2] >> 24)
                            g_bmp.px[i2] = lay.px[i2];
                }
                if (!nocrop && bmp_crop(&g_bmp, &crop, &bx, &by)) {
                    g_bmp_x = bx, g_bmp_y = by;
                    op = hud_bitmap_try(H, &crop, 1000, &bytes);
                } else
                    op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
                g_bmp_x = g_bmp_y = 0;
                if (sync_on && op == HUD_OP_RESULTACK && ++unsynced >= sync_every) { /* wait until drawn (hud_drawn) */
                    int d = hud_drawn(H);
#ifdef HUDSIM
                    sim_shown(r);
#endif
                    unsynced = 0;
                    if (d < 0)
                        sync_miss++;
                    else {
                        sync_sum += (u32)d;
                        sync_n++;
                        if ((u32)d > sync_max)
                            sync_max = (u32)d;
                    }
                    if (sync_every > 1 && (d < 0 || d > 380)) {
                        sync_every = 1;
                        snprintf(b, sizeof b, "bitmap HUD: drawn wait %d ms with a picture ahead: back to waiting after "
                                              "every picture", d);
                        svc_event(b);
                    }
                }
            } else {
                tv_frame(&g_bmp, lit, gear ? gear : '-', mode_txt);
                if (clr) {
                    hud_remove_all(&c[0], H);
                    hud_send(&c[0], 1000, 0, 0);
                }
                op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
            }
            ms = (now_us() - ts) / 1000u;
            sends++;
            ms_sum += ms;
            if (ms > ms_max)
                ms_max = ms;
            if (op != HUD_OP_RESULTACK) {
                if (g_bmp_gap < 20) {
                    g_bmp_gap += 4;
                    snprintf(b, sizeof b, "bitmap HUD: a picture not taken (%04x): %u ms between segments now", bmp_err(),
                             g_bmp_gap);
                    svc_event(b);
                }
                if (++fails >= 5) {
                    snprintf(b, sizeof b, "bitmap HUD: 5 pictures in a row not accepted (last %04x): set up again", bmp_err());
                    svc_event(b);
                    return SV_FAIL;
                }
            } else {
                fails = 0;
                oks++;
            }
            d_lit = lit;
            d_gear = gear;
            snprintf(d_mode, sizeof d_mode, "%s", mode_txt);
            (*changes)++;
        }
        if (log_s && now - t_log >= log_s * 1000000u) {
            t_log = now;
            snprintf(b, sizeof b, "bitmap HUD: rpm %d (engine %d, %u ms old) gear %c (car %d%s) mode %s; %u pictures (%u accepted), "
                     "last %u bytes, sent %u ms avg; drawn %u ms avg %u max, %u not confirmed; revs %u per 5 s",
                     rpm, g_bc_rpm, g_bc_seq ? us_since(g_bc_us, now) / 1000u : 0, gear ? gear : '-', cfg->car.v[2],
                     cfg->car.v[2] == -1 && gear ? " estimated" : "", mode_txt, sends, oks, bytes, sends ? sl_udiv(ms_sum, sends) : 0,
                     sync_n ? sl_udiv(sync_sum, sync_n) : 0, sync_max, sync_miss, bc_rate);
            svc_log(b);
        }
        usleep(8000); /* a turn every 8 ms (was 5): CD0 comes every ~100 ms; fewer wake-ups for the NBT */
    }
}

static int sp_session2(struct svc_cfg *cfg, int dev, u8 white, u32 c_day, u32 c_night, u32 *changes)
{
    static struct sp_hud H;
    struct sp_cfg K;
    u32 t_poll = 0, t_route = 0, t_log = 0, t0 = now_us(), seen_night = g_night_seq, redraws = 0;
    u32 secs = dev ? env_num("SL_SECONDS", 300, 5, 86400) : 0, soft = env_num("SP_SOFT", 90, 20, 400),
        hard = env_num("SP_HARD", 160, 30, 600), log_s = env_num("SP_LOG", 2, 0, 60), demo = dev ? env_num("SL_DEMO", 0, 0, 1) : 0;
    const char *fix_gear = dev ? env_str("SP_GEAR", "") : "";
    int fix_mode = dev && *env_str("SP_MODE", "") ? (int)env_num("SP_MODE", 3, 0, 255) : -1;
    int drawn_rpm = 0, rpm = 0, last_change_rpm = 0, mode_v = -1, rtxt = -1;
    u32 t_rtxt = 0, t_btxt = 0, t_tyre_ask = 0, t_stopped = now_us();
    int tyre_shown = 0, tyre_drawn_p[4] = { -2, -2, -2, -2 }, tyre_drawn_t[4] = { -2, -2, -2, -2 };
    int tyre_demo = dev ? (int)env_num("SP_TYRE_DEMO", 0, 0, 1) : 0;
    int kombi = 0; /* 1: the picture is on the cluster's screen (176 x 126), not the HUD */
    u32 t_meas = now_us();
    char btxt[SP_TEXT_MAX + 1] = "";
    u32 t_steady = now_us();
    char gear = 0, drawn_gear = 0, mode_drawn[12], b[240];
    const char *mode_txt = "";
    u16 vis, hid, lvis = HUD_LANE_A, lhid = HUD_LANE_B;
    u8 orange = (u8)(g_night == 1 ? c_night : c_day);

    sp_read_cfg(&K);
    svc_read(cfg);
    sp_layout(K.large);
    {
        u8 w0 = white;
        int wd = K.w_day >= 0 ? K.w_day : w0, wn = K.w_night >= 0 ? K.w_night : 0; /* 0 looked white at night on the F30 (colour test, 2026-12-01) */
        K.w_day = wd;
        K.w_night = wn;
        white = (u8)(g_night == 1 ? wn : wd);
    }
    if (sp_wide())
        g_hud_max = HUD_LANE_B;
    {
        u32 w = 0, ht = 0, lw = 0, lh = 0;
        if (!K.box_set && K.large == 6 && g_buf_a == 5) {
            /* The cluster puts the picture where it shows the navigation: on the HUD it is 120 x 72 (the only surface
               that shows there, hud-tool 2026-12-01); while the HUD shows M View the cluster moves it down to its own
               screen (seen in the car) and the buffer is 176 x 126 (scan, 2026-12-01). The layout follows: the HUD's
               120 x 72, or the whole cluster picture. The loop below asks again every 3 s (SV_RESIZE on a change). */
            if (hud_measure(HUD_BUF_A, &w, &ht) && w >= 150 && w <= 400 && ht >= 90 && ht <= 300) {
                K.box[2] = (int)w;
                K.box[3] = (int)ht;
                kombi = 1;
            } else {
                K.box[2] = 120;
                K.box[3] = 72;
            }
        } else if (!K.box_set && hud_measure(HUD_BUF_A, &w, &ht) && w >= 60 && ht >= 40 && w <= 400 && ht <= 300) {
            /* the design (126 x 77) stretched over the whole measured buffer (176 x 126 on an F30) */
            K.box[2] = (int)w;
            K.box[3] = (int)ht;
        }
        if (g_buf_a == 19 && !g_bufs_env && !K.box_set && (w == 0 || ht == 0)) {
            bufs_fallback(1, "it has no size now (M View or the HUD off?)");
            return SV_RESIZE;
        }
        sp_init(&H, K.box[0], K.box[1], K.box[2], K.box[3], white, orange, 7);
        if (sp_wide() && hud_measure(HUD_LANE_A, &lw, &lh) && lw >= 60 && lh >= 10 && lw <= 600 && lh <= 100)
            sp_lane_box(&H, (int)lw, (int)lh);
        snprintf(b, sizeof b, "picture buffer %u x %u%s, box %d %d %d %d; lanes %u x %u%s", w, ht, K.box_set ? " (box from sport-box)" : "",
                 K.box[0], K.box[1], K.box[2], K.box[3], lw, lh, kombi ? "; bigger than the HUD picture: drawn over all of it" : "");
        svc_event(b);
    }
    H.text_h = (u16)K.text_h;
    sp_layout_text(K.text_full ? 2 : H.text_h != 0);
    if (clear_hud() != 0) { /* panel off, both pictures empty, 6 visible */
        if (g_buf_a != 5 && !g_bufs_env) {
            bufs_fallback(1, "the cluster refused clearing it");
            return SV_RESIZE;
        }
        if (g_big_soft) { /* 5/6 refused too: every surface was gone, not just 19 - try the big one again next time */
            g_big_off = g_big_soft = 0;
            svc_event("surfaces 5/6 refused too: the cluster's HUD is not ready; the big surface is tried again");
        }
        return SV_FAIL;
    }
    vis = HUD_BUF_B;
    hid = HUD_BUF_A;
    mode_drawn[0] = 0;
    sp_full(&H, hid, 0, 0, "");
    hud_switch(&H.c[H.n++], vis, hid);
    if (sp_wide()) { /* the rev line in lane buffer 9, 10 emptied, 9 shown */
        sp_bar_full(&H, HUD_LANE_A, 0);
        hud_remove_all(&H.c[H.n++], HUD_LANE_B);
        hud_switch(&H.c[H.n++], HUD_LANE_B, HUD_LANE_A);
        hud_vis(&H.c[H.n++], HUD_LANE_A, 1);
    }
    hud_vis(&H.c[H.n++], HUD_FRAME, 1);
    if (g_frame2)
        hud_vis(&H.c[H.n++], g_frame2, 1); /* the other layout's frame (SP_BUFS a,b,frame) */
    if (K.text_rpm) {
        sp_text(&H.c[H.n++], HUD_DIST, "");
        hud_vis(&H.c[H.n++], HUD_DIST, 1);
    }
    if (K.text_bar) {
        sp_text(&H.c[H.n++], HUD_STREET, "");
        hud_vis(&H.c[H.n++], HUD_STREET, 1);
    }
    {
        u32 e0 = g_errors, t;
        sp_send(&H); /* ~60 calls without waiting for each answer (~250 ms each); refusals are counted as they come */
        t = now_us();
        while (now_us() - t < 1500000u && svc_sleep(50))
            ;
        if (g_errors != e0) {
            snprintf(b, sizeof b, "sport set-up: the cluster refused %u calls (last fkt %03x op %x: %02x %02x %02x %02x)",
                     g_errors - e0, g_err_fkt, g_err_op, g_err_p[0], g_err_p[1], g_err_p[2], g_err_p[3]);
            svc_event(b);
            if (g_buf_a != 5 && !g_bufs_env) {
                bufs_fallback(0, "the cluster refused the drawing calls");
                return SV_RESIZE;
            }
        }
    }
    vis = hid;
    hid = vis == HUD_BUF_A ? HUD_BUF_B : HUD_BUF_A;
    sp_target(&H, vis);
    snprintf(b, sizeof b, "sport HUD drawn: layout %s, box %d %d %d %d, mode on %s %d, %d gear ratios, %d mode names%s",
             K.large == 6 ? "photo" : K.large == 5 ? "info (revs as text)" : K.large == 4 ? "M" : K.large == 3 ? "segments" : K.large == 2 ? "wide (rev line in lanes 9/10)" : K.large ? "large" : "classic", K.box[0], K.box[1], K.box[2], K.box[3],
             K.text_h ? "text handle" : "drawn", K.text_h, K.nratios, K.nmodes, demo ? ", DEMO revs" : "");
    svc_event(b);

    for (;;) {
        u32 now = now_us();
        int full = 0;
        g_alive_us = now;
        if (g_stop || (dev && (g_dev_end_us ? (int)(now - g_dev_end_us) >= 0 : now - t0 >= secs * 1000000u))) {
            clear_hud();
            return SV_STOP;
        }
        if (g_foreign && !g_force) {
            u32 t = now_us();
            while (now_us() - t < 1500000u && !route_active() && svc_sleep(100))
                ;
            return route_active() ? SV_ROUTE : SV_FOREIGN;
        }
        if (!dsi_up())
            return SV_LOST;
        if (g_big_off && g_big_soft && now - g_big_t >= 60000000u)
            return SV_RESIZE; /* on 5/6 after a passing refusal of 19: try the big surface again */
        if (!K.box_set && K.large == 6 && g_buf_a == 5) { /* where is the picture now: HUD (120 x 72) or cluster (176 x 126) */
            if (!g_scan_on && now - t_meas >= 3000000u) {
                u8 q[2];
                q[0] = (u8)(HUD_BUF_A >> 8);
                q[1] = (u8)HUD_BUF_A;
                g_scan_n = 0;
                SL_BARRIER();
                g_scan_on = 1;
                t_meas = now;
                if (dsi_send(g_hud, 0x82, 0x00, 0xC04, HUD_OP_CALL, q, 2) != 0)
                    g_scan_on = 0;
            } else if (g_scan_on) {
                u32 i;
                for (i = 0; i < g_scan_n && i < SCAN_MAX; i++) {
                    const struct scan_ans *a = &g_scan[i];
                    if (a->op == HUD_OP_ERROR || a->op == HUD_OP_ERRORACK) {
                        /* the cluster refuses even the size question: its surfaces are gone (it slept, car 2026-12-01).
                           When they come back they are empty: set up and draw again (the caller retries) */
                        g_scan_on = 0;
                        svc_event("the cluster refused ImageGetSize: its HUD surfaces are gone, setting up again");
                        return SV_FAIL;
                    }
                    if (a->op == HUD_OP_RESULTACK && a->len >= 6 && a->inst == 0 && (u16)(a->p[0] << 8 | a->p[1]) == HUD_BUF_A) {
                        u32 mw = (u32)(a->p[2] << 8 | a->p[3]), mh = (u32)(a->p[4] << 8 | a->p[5]);
                        int k = mw >= 150 && mw <= 400 && mh >= 90 && mh <= 300;
                        g_scan_on = 0;
                        if (mw && mh && k != kombi) {
                            snprintf(b, sizeof b, "the picture is now %u x %u: %s", mw, mh,
                                     k ? "bigger than the HUD's 120 x 72 (M View: the cluster's screen; or a bigger HUD "
                                         "picture): redrawn to fit"
                                       : "the HUD's 120 x 72 again: redrawn");
                            svc_event(b);
                            return SV_RESIZE;
                        }
                        break;
                    }
                }
                if (g_scan_on && now - t_meas >= 1500000u)
                    g_scan_on = 0; /* no answer: ask again later */
            }
        }
        if (!g_force && now - t_route >= 500000u) {
            t_route = now;
            if (route_active())
                return SV_ROUTE;
        }
        if (now - t_poll >= 250000u) { /* the car data 4 times a second: the gear follows the KOMBI's within ~0.25 s */
            t_poll = now;
            svc_read(cfg);
            if (dev)
                cfg->on = 1;
            if (!cfg->on) {
                clear_hud();
                return SV_OFF;
            }
            if (cfg->car.v[4] > 0 && !g_force) { /* BMW guidance: panel off, then nothing until it ends */
                struct hud_call c;
                hud_vis(&c, HUD_FRAME, 0);
                hud_send(&c, 0, 0, 0);
                return SV_NAV;
            }
            { /* the menu's screen choice (sport-tyres: off | always | stop), read again 4 times a second */
                char pp[200], bb[16];
                snprintf(pp, sizeof pp, "%s/sport-tyres", g_dir);
                if (!getenv("SP_TYRES") && read_small(pp, bb, sizeof bb) > 0)
                    K.tyre_mode = bb[0] == 'o' && bb[1] == 'f' ? 0 : bb[0] == 'a' ? 2 : 1;
            }
            if (!demo) {
                mode_v = fix_mode >= 0 ? fix_mode : cfg->car.v[0];
                mode_txt = sp_mode_text(&K, mode_v);
            }
        }
        /* the revs, the gear and the mode now */
        if (demo) {
            int dm;
            char dg;
            sp_demo((now - t0) / 1000u, &rpm, &dg, &dm);
            gear = dg;
            mode_v = dm;
            mode_txt = sp_mode_text(&K, dm);
        } else {
            rpm = !g_bc_seq || us_since(g_bc_us, now) > g_rpm_stale_us ? 0 : g_bc_rpm; /* no CD0 for 0.5 s: no revs shown */
            gear = *fix_gear ? *fix_gear : sp_gear_of(cfg->car.v[2], rpm, cfg->car.v[6], K.ratios, K.gear_est ? K.nratios : 0, gear);
        }
        /* the tyres: asked every 5 s; the tyre screen while stopped (or always), the sport HUD again when moving */
        if (K.tyre_mode && g_veh && now - t_tyre_ask >= 5000000u) {
            t_tyre_ask = now;
            dsi_send(g_veh, 0x05, 0x00, 0xC02, 1, 0, 0);
            dsi_send(g_veh, 0x05, 0x00, 0xC09, 1, 0, 0);
        }
        {
            int tp[4], tt[4], j, any = 0, want, spd = demo ? 0 : cfg->car.v[6];
            for (j = 0; j < 4; j++) {
                u16 rp = g_tyre_p[j], rt = g_tyre_t[j];
                tp[j] = !g_tyre_p_us || us_since(g_tyre_p_us, now) > 30000000u || rp >= 0xFFF0 ? -1 : (int)sl_udiv((u32)rp, (u32)K.tyre_div);
                tt[j] = !g_tyre_t_us || us_since(g_tyre_t_us, now) > 30000000u || rt >= 0xFFF0 ? -999 : (int)rt - 40;
                if (tp[j] > 500 || tp[j] < 20)
                    tp[j] = -1; /* not a pressure in bar x 100 */
                if (tt[j] > 150 || tt[j] < -40)
                    tt[j] = -999;
                if (tp[j] >= 0 || tt[j] > -100)
                    any = 1;
            }
            if (tyre_demo) {
                static const int dp[4] = { 230, 230, 240, 190 }, dt[4] = { 28, 29, 31, 35 };
                for (j = 0; j < 4; j++) {
                    tp[j] = dp[j];
                    tt[j] = dt[j];
                }
                any = 1;
            }
            if (spd != 0)
                t_stopped = now;
            want = K.tyre_mode == 2 || tyre_demo || (K.tyre_mode == 1 && any && spd == 0 && now - t_stopped >= 5000000u);
            if (want) {
                int same = tyre_shown;
                for (j = 0; j < 4 && same; j++)
                    same = tp[j] == tyre_drawn_p[j] && tt[j] == tyre_drawn_t[j];
                if (!same) {
                    sp_tyres(&H, hid, tp, tt, K.tyre_warn);
                    hud_switch(&H.c[H.n++], vis, hid);
                    sp_send(&H);
                    vis = hid;
                    hid = vis == HUD_BUF_A ? HUD_BUF_B : HUD_BUF_A;
                    sp_target(&H, vis);
                    for (j = 0; j < 4; j++) {
                        tyre_drawn_p[j] = tp[j];
                        tyre_drawn_t[j] = tt[j];
                    }
                    if (!tyre_shown) {
                        snprintf(b, sizeof b, "tyre screen: %d %d %d %d (bar x 100), %d %d %d %d C", tp[0], tp[1], tp[2], tp[3],
                                 tt[0], tt[1], tt[2], tt[3]);
                        svc_event(b);
                    }
                    tyre_shown = 1;
                }
                usleep(5000);
                continue;
            }
            if (tyre_shown) { /* moving again: the sport HUD */
                tyre_shown = 0;
                full = 1;
            }
        }
        if (g_night_seq != seen_night) {
            seen_night = g_night_seq;
            if ((u8)(g_night == 1 ? c_night : c_day) != orange || (u8)(g_night == 1 ? K.w_night : K.w_day) != H.white) {
                orange = (u8)(g_night == 1 ? c_night : c_day);
                H.orange = orange;
                H.white = (u8)(g_night == 1 ? K.w_night : K.w_day);
                full = 1;
                svc_log(g_night ? "night colour" : "day colour");
            }
        }
        if (K.text_full) { /* the cluster's line above km/h: "3  SPORT+" (the gear and the mode) */
            static char lab[SP_TEXT_MAX + 1];
            const char *m = sp_mode_text(&K, mode_v);
            if (gear)
                snprintf(lab, sizeof lab, "%c %s", gear, m);
            else
                snprintf(lab, sizeof lab, "%s", m);
            mode_txt = lab;
        }
        if (sp_quant(rpm) != sp_quant(last_change_rpm) && (rpm - last_change_rpm > 300 || last_change_rpm - rpm > 300)) {
            last_change_rpm = rpm;
            t_steady = now;
        }
        /* a new gear or mode: everything again into the hidden buffer, then switch - no black box over the old one (black
           shows as a light block on the F30 at night, 2026-12-01) */
        if (!full && !K.text_h && (gear != drawn_gear || !str_eq(mode_txt, mode_drawn)))
            full = 1;
        /* too many shapes: everything again into the hidden buffer, then switch (while steady, or at the hard limit) */
        if (!full && ((u32)sp_items(&H, vis) >= hard || ((u32)sp_items(&H, vis) >= soft && now - t_steady > 1500000u)))
            full = 1;
        if (sp_wide() && (full || (u32)sp_items(&H, lvis) >= hard ||
                          ((u32)sp_items(&H, lvis) >= soft && now - t_steady > 1500000u))) {
            u16 t;
            sp_bar_full(&H, lhid, rpm); /* the rev line again into the hidden lane buffer, then switched */
            hud_switch(&H.c[H.n++], lvis, lhid);
            sp_send(&H);
            t = lvis;
            lvis = lhid;
            lhid = t;
            sp_target(&H, vis);
            drawn_rpm = sp_quant(rpm);
            redraws++;
        }
        if (full) {
            sp_full(&H, hid, rpm, gear, mode_txt);
            hud_switch(&H.c[H.n++], vis, hid);
            sp_send(&H);
            if (!sp_wide())
                drawn_rpm = sp_quant(rpm);
            drawn_gear = gear;
            snprintf(mode_drawn, sizeof mode_drawn, "%s", mode_txt);
            vis = hid;
            hid = vis == HUD_BUF_A ? HUD_BUF_B : HUD_BUF_A;
            sp_target(&H, vis);
            redraws++;
            (*changes)++;
            continue;
        }
        if (gear != drawn_gear) {
            sp_gear(&H, gear);
            sp_send(&H);
            drawn_gear = gear;
            (*changes)++;
        }
        if (!str_eq(mode_txt, mode_drawn)) {
            sp_mode(&H, mode_txt);
            sp_send(&H);
            snprintf(mode_drawn, sizeof mode_drawn, "%s", mode_txt);
            snprintf(b, sizeof b, "mode %d: %s", mode_v, *mode_txt ? mode_txt : "(no name: write it to mode-names)");
            svc_event(b);
            (*changes)++;
        }
        if (sp_quant(rpm) != drawn_rpm) {
            if (sp_wide())
                sp_target(&H, lvis);
            sp_band(&H, drawn_rpm, rpm);
            sp_send(&H);
            sp_target(&H, vis);
            drawn_rpm = sp_quant(rpm);
            (*changes)++;
        }
        if (K.text_bar && now - t_btxt >= 150000u) { /* the rev bar as text, up to ~6 times a second */
            char t[SP_TEXT_MAX + 1];
            sp_rev_text(t, K.bar_len, rpm);
            if (!str_eq(t, btxt)) {
                struct hud_call c;
                t_btxt = now;
                snprintf(btxt, sizeof btxt, "%s", t);
                sp_text(&c, HUD_STREET, t);
                hud_send(&c, 0, 0, 0);
            }
        }
        if (K.text_rpm && now - t_rtxt >= 300000u) { /* the rpm on the line under the mode, in 100s, at most ~3 times a second */
            int r100 = (rpm + 50) / 100 * 100;
            if (r100 != rtxt) {
                struct hud_call c;
                char t[8];
                t_rtxt = now;
                rtxt = r100;
                snprintf(t, sizeof t, "%d", r100);
                sp_text(&c, HUD_DIST, t);
                hud_send(&c, 0, 0, 0);
            }
        }
        if (log_s && now - t_log >= log_s * 1000000u) {
            t_log = now;
            snprintf(b, sizeof b, "rpm %d speed %d ratio %d gear raw %d shown %c mode %d %s, shapes %d+%d, redraws %u, answers %u "
                     "errors %u", rpm, cfg->car.v[6], sp_ratio(rpm, cfg->car.v[6]), cfg->car.v[2], gear ? gear : '-', mode_v,
                     mode_txt, sp_items(&H, vis), sp_wide() ? sp_items(&H, lvis) : 0, redraws, g_answers, g_errors);
            svc_log(b);
        }
        usleep(5000);
    }
}

/* SL_MODE=sport: the sport HUD by hand (SSH), as long as SL_SECONDS or until Enter / Ctrl-C */
static int run_sport(void)
{
    struct svc_cfg cfg;
    u32 white = env_num("SL_WHITE", 6, 0, 15), c_day = env_num("SL_DAY", 8, 0, 15), c_night = env_num("SL_NIGHT", 4, 0, 15),
        changes = 0, t;
    int r;
    char b[160];
    g_dir = env_str("SL_DIR", SLP_DIR);
    g_gap_us = env_num("SL_GAP", 20, 5, 200) * 1000u;
    {   /* SP_BUFS=a,b: draw the sport HUD / tyre screen into surfaces a and b instead of 5 and 6 */
        const char *q = getenv("SP_BUFS");
        u32 a = 0, c = 0;
        if (q && *q) {
            while (*q >= '0' && *q <= '9')
                a = a * 10 + (u32)(*q++ - '0');
            if (*q == ',')
                q++;
            while (*q >= '0' && *q <= '9')
                c = c * 10 + (u32)(*q++ - '0');
            if (*q == ',') { /* a third number: that layout's frame, made visible too (e.g. 16 for 19,20) */
                u32 f = 0;
                q++;
                while (*q >= '0' && *q <= '9')
                    f = f * 10 + (u32)(*q++ - '0');
                if (f >= 1 && f <= 0x40)
                    g_frame2 = (u16)f;
            }
            if (a < 5 || c < 5 || a > 0x40 || c > 0x40 || a == c) {
                out("shiftlight: SP_BUFS must be two different surfaces 5..64, e.g. 16,19\n");
                return 2;
            }
            g_bufs_env = 1;
            g_buf_a = (u16)(a < c ? a : c); /* hud_call_ok wants the lower one as A */
            g_buf_b = (u16)(a < c ? c : a);
            g_hud_max = g_buf_b > g_frame2 ? g_buf_b : g_frame2;
            OUTF("shiftlight: drawing into surfaces %u and %u instead of 5 and 6, frame %u shown\n", g_buf_a, g_buf_b,
                 g_frame2 ? g_frame2 : 1);
        }
    }
    if (g_bad_env)
        return 2;
    memset(&cfg, 0, sizeof cfg);
    dsi_set_listen_all(1);
    if (start_client(1) != 0)
        return 1;
    ask_day_night();
    t = now_us();
    while (g_night < 0 && now_us() - t < 1000000u)
        usleep(10000);
    {
        char w[24];
        utc_text(w, time(0));
        OUTF("hudsport: SL_MODE=sport%s, head unit clock %s UTC\n", env_num("SL_DEMO", 0, 0, 1) ? " (demo)" : "", w);
        OUTF("hudsport: copy of this output on a USB stick: %s\n",
             usb_log_active() ? "yes (hudsport.log)" : "no (to have one: an empty hudsport.log on the stick)");
    }
    OUTF("shiftlight: sport HUD, %s, veh 05.00 at 0x%04x\n", g_night == 1 ? "night" : g_night == 0 ? "day" : "day/night unknown",
         g_veh);
    if (!hud_is_free("sport HUD")) {
        if (g_foreign)
            print_foreign();
        dsi_stop();
        return 1;
    }
    if (env_num("SP_RDC", 0, 0, 1)) { /* read-only: a Get to each vehicle function 05.00 C00..C3F, every answer printed */
        u32 f, i, k, t;
        if (!g_veh) {
            OUTF("hudsport: no vehicle FBlock 05.00 in the registry\n");
            dsi_stop();
            return 1;
        }
        u32 hi = env_num("SP_RDC_HI", 0xC3F, 0xC00, 0xCFF);
        OUTF("hudsport: RDC hunt: Get 05.00 C00..%03X (compare with My Vehicle -> Vehicle status -> Tyre Pressure Monitor)\n", hi);
        for (f = 0xC00; f <= hi && !g_stop; f++) {
            if (f == 0xC31 || f == 0xCD0)
                continue;
            g_rdc_n = 0;
            SL_BARRIER();
            g_rdc_on = 1;
            dsi_send(g_veh, 0x05, 0x00, (u16)f, 1, 0, 0);
            t = now_us();
            while (now_us() - t < 400000u) {
                g_alive_us = now_us();
                usleep(20000);
            }
            g_rdc_on = 0;
            for (k = 0; k < g_rdc_n && k < 64; k++) {
                char hex[80];
                u32 n = 0;
                for (i = 0; i < g_rdc[k].len && n + 3 < sizeof hex; i++)
                    n += (u32)snprintf(hex + n, sizeof hex - n, "%02x ", g_rdc[k].p[i]);
                hex[n] = 0;
                OUTF("RDC 05.00 %03x op %x len %u: %s%s\n", g_rdc[k].fkt, g_rdc[k].op, g_rdc[k].len, hex,
                     g_rdc[k].fkt == 0xC09 ? "  <== tyre temperatures on an A90 (4 x u16, FL FR RL RR, raw-40)" : "");
            }
        }
        OUTF("hudsport: RDC hunt end\n");
        dsi_stop();
        return 0;
    }
    g_dev_end_us = now_us() + env_num("SL_SECONDS", 300, 5, 86400) * 1000000u;
    for (;;) {
        r = sp_session(&cfg, 1, (u8)white, c_day, c_night, &changes);
        if (g_stop || (int)(now_us() - g_dev_end_us) >= 0 || (r != SV_RESIZE && r != SV_FAIL))
            break;
        if (r == SV_FAIL) { /* the surfaces are gone: ask again every 2 s until the cluster has them back */
            u32 t = now_us();
            while (!g_stop && now_us() - t < 2000000u) {
                g_alive_us = now_us();
                usleep(50000);
            }
        }
    }
    snprintf(b, sizeof b, "sport HUD end (%s), %u changes, cluster answers %u, errors %u",
             r == SV_STOP ? "stopped, HUD cleared" : r == SV_ROUTE ? "a CarPlay route" : r == SV_NAV ? "BMW guidance"
             : r == SV_FOREIGN ? "another client draws" : r == SV_LOST ? "MOST link gone" : "the cluster refused the set-up",
             changes, g_answers, g_errors);
    svc_log(b);
    if (g_errors)
        OUTF("shiftlight: last refused call: fkt %03x op %x data %02x %02x %02x %02x\n", g_err_fkt, g_err_op, g_err_p[0],
             g_err_p[1], g_err_p[2], g_err_p[3]);
    dsi_stop();
    return r == SV_STOP ? 0 : 1;
}

static int run_service(void)
{
    struct svc_cfg cfg;
    u32 white = env_num("SL_WHITE", 6, 0, 15), c_day = env_num("SL_DAY", 8, 0, 15), c_night = env_num("SL_NIGHT", 4, 0, 15);
    u32 changes = 0, t;
    int r, rc = 0;
    char b[200];

    g_dir = env_str("SL_DIR", SLP_DIR);
    g_x0 = 21;
    g_x1 = 95;
    g_y0 = 0;
    g_h = 6;
    if (!svc_claim()) {
        svc_log("service: another worker is running, this one ends");
        return 0;
    }
    svc_read(&cfg);
    {
        char w[24];
        char sp[200], sb[8];
        utc_text(w, time(0));
        snprintf(sp, sizeof sp, "%s/sport-hud", g_dir);
        snprintf(b, sizeof b, "hudsport service, head unit clock %s UTC, sport HUD %s", w,
                 read_small(sp, sb, sizeof sb) >= 0 ? "on" : "off (shift light)");
        svc_log(b);
        if (usb_log_active())
            svc_log("this log goes to the USB stick's hudsport.log too");
    }
    snprintf(b, sizeof b, "service start: shift point %d, only sport %d, only manual %d, guidance %d, pwf %d", cfg.rpm,
             cfg.sport, cfg.manual, cfg.car.v[4], cfg.car.v[5]);
    svc_event(b);
    if (!cfg.on) {
        svc_log("the shift light is off: nothing to do");
        unlink(SLP_PID);
        return 0;
    }
    dsi_set_listen_all(1); /* the broadcasts and the other clients' HUD calls */
    kc_start("service");
    if (start_client(1) != 0) {
        unlink(SLP_PID);
        return 10;
    }
    ask_day_night();
    t = now_us();
    while (g_night < 0 && now_us() - t < 1000000u)
        usleep(10000);
    for (;;) {
        /* the HUD must be free: no CarPlay route, no BMW guidance, nobody else drawing for 2 s */
        while (route_active() || cfg.car.v[4] > 0) {
            if (!svc_sleep(1000))
                break;
            svc_read(&cfg);
            if (!cfg.on)
                break;
        }
        if (g_stop || !cfg.on) {
            svc_log(g_stop ? "stopped" : "switched off");
            break;
        }
        if (!hud_is_free("shift light")) {
            if (g_foreign && !svc_aside(&cfg)) {
                svc_log(g_stop ? "stopped" : "switched off");
                break;
            }
            continue; /* back, or a route started meanwhile */
        }
        if (g_stop) {
            svc_log("stopped");
            break;
        }
        {
            char sp[200], sb[8];
            snprintf(sp, sizeof sp, "%s/sport-hud", g_dir);
            if (read_small(sp, sb, sizeof sb) < 0 && !g_bufs_env)
                bufs_set(0); /* the shift light stays on 5/6 */
            r = read_small(sp, sb, sizeof sb) >= 0 ? sp_session(&cfg, 0, (u8)white, c_day, c_night, &changes)
                                                   : svc_session(&cfg, (u8)white, c_day, c_night, &changes);
        }
        if (r == SV_RESIZE)
            continue; /* the picture moved between the HUD and the cluster's screen: set up again for its new size */
        if (r == SV_FAIL) {
            /* The cluster refused the set-up: its HUD surfaces are gone for now (ErrorAck 05 to everything, car
               2026-12-01 after the cluster slept). Not the end: ask again every 3 s, so the HUD comes back by itself
               once the navigation has set the surfaces up again (an iDrive or cluster restart). */
            static u32 fails;
            if (fails++ % 100 == 0)
                svc_event("the cluster refused the set-up (its HUD surfaces are gone): trying again every 3 s");
            if (!svc_sleep(3000))
                break;
            svc_read(&cfg);
            if (!cfg.on)
                break;
            continue;
        }
        if (r == SV_ROUTE) {
            svc_event("a CarPlay route is guiding: stepping aside until it ends");
            t = now_us();
            while (!g_stop) { /* 5 s without a route */
                if (route_active())
                    t = now_us();
                else if (now_us() - t >= 5000000u)
                    break;
                if (!svc_sleep(500))
                    break;
            }
            g_foreign = 0; /* the route's own drawing; the 2 s quiet check comes next */
            svc_event("the route ended");
            continue;
        }
        if (r == SV_NAV) {
            svc_event("the BMW navigation is guiding: stepping aside until it ends");
            t = now_us();
            while (!g_stop) { /* 5 s without guidance (and without a CarPlay route) */
                svc_read(&cfg);
                if (!cfg.on)
                    break;
                if (cfg.car.v[4] > 0 || route_active())
                    t = now_us();
                else if (now_us() - t >= 5000000u)
                    break;
                if (!svc_sleep(500))
                    break;
            }
            g_foreign = 0;
            svc_event("the BMW guidance ended: drawing again");
            continue;
        }
        if (r == SV_FOREIGN) {
            if (svc_aside(&cfg))
                continue;
            svc_log(g_stop ? "stopped" : "switched off");
            break;
        }
        svc_event(r == SV_OFF ? "switched off: HUD cleared" : r == SV_STOP ? "stopped: HUD cleared"
                  : r == SV_LOST ? "the MOST link is gone" : "the cluster refused the set-up");
        rc = r == SV_LOST ? 11 : r == SV_FAIL ? 12 : 0;
        break;
    }
    snprintf(b, sizeof b, "service end (%d), %u stage changes, %u idle redraws, cluster answers %u, errors %u", rc, changes,
             g_redraws, g_answers, g_errors);
    svc_event(b);
    kc_flush();
    dsi_stop();
    unlink(SLP_PID);
    return rc;
}

/* ---- SL_MODE=clear ------------------------------------------------------------------------------------------------- */

static int run_clear(void)
{
    if (g_bad_env)
        return 2;
    dsi_set_listen_all((int)env_num("SL_ALL", 1, 0, 1)); /* to see another client drawing */
    if (start_client(1) != 0)
        return 1;
    if (!hud_is_free("clear")) {
        if (g_foreign)
            print_foreign();
        dsi_stop();
        return 1;
    }
    if (clear_hud() == 0)
        out("shiftlight: HUD cleared (the end-of-route state)\n");
    print_lat("calls", g_setup_lat, g_setup_n);
    dsi_stop();
    return 0;
}

/* ---- SL_MODE=trace ------------------------------------------------------------------------------------------------- */

struct key_count {
    u16 src, tgt, fkt;
    u8 fb, inst, op;
    u32 n;
};
static struct key_count g_keys[256];
static u32 g_nkeys, g_keys_full;

static void count_key(const struct tr_rec *r)
{
    u32 i;
    for (i = 0; i < g_nkeys; i++) {
        struct key_count *k = &g_keys[i];
        if (k->src == r->src && k->tgt == r->tgt && k->fkt == r->fkt && k->fb == r->fb && k->inst == r->inst &&
            k->op == r->op) {
            k->n++;
            return;
        }
    }
    if (g_nkeys < 256) {
        struct key_count *k = &g_keys[g_nkeys++];
        k->src = r->src;
        k->tgt = r->tgt;
        k->fkt = r->fkt;
        k->fb = r->fb;
        k->inst = r->inst;
        k->op = r->op;
        k->n = 1;
    } else {
        g_keys_full++;
    }
}

static void trace_drain(void)
{
    char a[16], hx[2 * 24 + 2];
    while (g_tr_r != g_tr_w) {
        const struct tr_rec *r = &g_tr[g_tr_r & (TR_N - 1)];
        u32 i;
        for (i = 0; i < r->n; i++)
            snprintf(hx + 2 * i, 3, "%02x", r->p[i]);
        hx[2 * i] = r->len > r->n ? '+' : 0;
        hx[2 * i + (r->len > r->n ? 1 : 0)] = 0;
        tstamp(a, r->t_us);
        OUTF("%9s  k%u f%x  %04x>%04x  %02x.%02x  %03x op %x  n%u  %s%s\n", a, r->kind, r->flags, r->src, r->tgt, r->fb,
             r->inst, r->fkt, r->op, r->len, hx,
             (r->fb == 0x24 && r->inst == 0x70 && r->fkt == 0xCD7) || (r->fb == 0x05 && r->fkt == 0xC31)
                 ? "  <- day/night?"
                 : "");
        count_key(r);
        SL_BARRIER();
        g_tr_r++;
    }
}

static int run_trace(void)
{
    u32 secs = env_num("SL_SECONDS", 60, 5, 3600), rpm_on = env_num("SL_RPM", 1, 0, 1);
    static const u8 req[2] = { 0x01, 0x0C };
    u8 rep[8], nrc;
    u32 len, rt, t_start, n_reg = 0, i, best, bi, shown;
    u16 dev[512], key[512];
    int rc, reg_printed = 0;
    char a[16];
    g_trace_tunnel = (int)env_num("SL_TUNNEL", 0, 0, 1);
    dsi_set_listen_all((int)env_num("SL_ALL", 1, 0, 1));
    if (g_bad_env)
        return 2;
    OUTF("shiftlight: trace for %u s%s\n", secs, rpm_on ? ", with rpm" : "");
    g_trace_on = 1;
    if (start_client(0) != 0)
        return 1;
    if (rpm_on && dsi_tunnel_open(3000) != DSI_UP) {
        OUTF("shiftlight: no tunnel (%s): tracing without rpm\n", dsi_why());
        rpm_on = 0;
    }
    t_start = now_us();
    while (!g_stop && now_us() - t_start < secs * 1000000u && dsi_up()) {
        g_alive_us = now_us();
        if (!reg_printed && now_us() - t_start > 1000000u) {
            reg_printed = 1;
            n_reg = (u32)dsi_registry(dev, key, 512);
            OUTF("shiftlight: registry, %u entries (device:fblock.inst):", n_reg);
            for (i = 0; i < n_reg; i++)
                OUTF("%s %04x:%02x.%02x", i % 8 ? "" : "\n ", dev[i], key[i] >> 8, key[i] & 0xff);
            out("\n");
        }
        if (rpm_on) {
            rc = dsi_tunnel_request(req, 2, rep, sizeof rep, &len, 1000, &rt, &nrc);
            if (rc == DSI_REPLY && len >= 4) {
                tstamp(a, now_us());
                OUTF("%9s  rpm %d\n", a, (rep[2] << 8 | rep[3]) >> 2);
            } else if (rc == DSI_CLOSED) {
                out("shiftlight: the tunnel closed: tracing without rpm\n");
                rpm_on = 0;
            }
        } else {
            usleep(50000);
        }
        trace_drain();
    }
    usleep(200000);
    trace_drain();
    OUTF("shiftlight: trace done: %u records kept, %u lost (ring full)\n", g_tr_w, g_tr_lost);
    out("shiftlight: most frequent (count  src>tgt  fblock.inst  fkt op):\n");
    for (shown = 0; shown < 40; shown++) { /* the 40 most frequent, by selection */
        best = 0;
        bi = g_nkeys;
        for (i = 0; i < g_nkeys; i++)
            if (g_keys[i].n > best) {
                best = g_keys[i].n;
                bi = i;
            }
        if (bi == g_nkeys)
            break;
        OUTF("  %6u  %04x>%04x  %02x.%02x  %03x op %x\n", g_keys[bi].n, g_keys[bi].src, g_keys[bi].tgt, g_keys[bi].fb,
             g_keys[bi].inst, g_keys[bi].fkt, g_keys[bi].op);
        g_keys[bi].n = 0;
    }
    if (g_keys_full)
        OUTF("  (%u records of further kinds not counted)\n", g_keys_full);
    dsi_stop();
    return 0;
}

/* ---- SL_MODE=strings: names in files (SL_FILES, space separated) that look like car data properties about the tyres
   ("vehicle.xxxTire..."): to find what the plugin can subscribe to. Read-only. ---------------------------------------- */
static int kw_in(const char *t, int n)
{
    static const char *const kw[] = { "tire", "tyre", "rdc", "tpms", "pressure", "reifen", "wheel" };
    int i, j, k;
    for (i = 0; i < n; i++)
        for (k = 0; k < (int)(sizeof kw / sizeof kw[0]); k++) {
            for (j = 0; kw[k][j] && i + j < n; j++) {
                char c = t[i + j];
                if (c >= 'A' && c <= 'Z')
                    c = (char)(c + 32);
                if (c != kw[k][j])
                    break;
            }
            if (!kw[k][j])
                return 1;
        }
    return 0;
}
static int run_strings(void)
{
    const char *f = env_str("SL_FILES", "");
    static char buf[65536], run[128], path[256];
    static u32 seen[512];
    u32 nseen = 0, total = 0;
    while (*f) {
        int pl = 0, fd, rn = 0, dot = 0;
        long n;
        while (*f == ' ')
            f++;
        while (*f && *f != ' ' && pl < 255)
            path[pl++] = *f++;
        path[pl] = 0;
        if (!pl)
            break;
        fd = open(path, QNX_O_RDONLY);
        if (fd < 0)
            continue;
        OUTF("strings: %s\n", path);
        while ((n = read(fd, buf, sizeof buf)) > 0) {
            long i;
            g_alive_us = now_us();
            for (i = 0; i <= n; i++) {
                char c = i < n ? buf[i] : 0;
                int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_';
                if (ok && rn < 127) {
                    run[rn++] = c;
                    if (c == '.')
                        dot = 1;
                    continue;
                }
                if (i == n && ok)
                    break; /* a run across the chunk edge: cut, fine for this */
                if (rn >= 6 && dot && kw_in(run, rn)) {
                    u32 h = 2166136261u, k;
                    int j;
                    for (j = 0; j < rn; j++)
                        h = (h ^ (u8)run[j]) * 16777619u;
                    for (k = 0; k < nseen && seen[k] != h; k++)
                        ;
                    if (k == nseen && nseen < 512) {
                        seen[nseen++] = h;
                        run[rn] = 0;
                        OUTF("  %s\n", run);
                        total++;
                    }
                }
                rn = 0;
                dot = 0;
            }
        }
        close(fd);
    }
    OUTF("strings: %u names\n", total);
    return 0;
}

/* ---- entry --------------------------------------------------------------------------------------------------------- */

__attribute__((constructor)) static void shiftlight_main(void)
{
    const char *mode = env_str("SL_MODE", "stages");
    int tid, rc, detach = (int)env_num("SL_DETACH", 0, 0, 1) || streq(mode, "service");
    g_t0 = now_us();
    g_alive_us = g_t0;
    /* Detached (a drive run, output to a file): the SSH session ending must not stop it; only SIGINT/SIGTERM (or time,
       or a route) do. Attached: the session ending, a closed output or Enter stop it, and it clears the HUD. */
    signal(QNX_SIGHUP, detach ? on_ignored_signal : on_signal);
    signal(QNX_SIGPIPE, detach ? on_ignored_signal : on_signal);
    signal(QNX_SIGINT, on_signal);
    signal(QNX_SIGTERM, on_signal);
    g_force = (int)env_num("SL_FORCE", 0, 0, 1);
    if (pthread_create(&tid, 0, watchdog, 0) != 0 || (!detach && pthread_create(&tid, 0, stdin_thread, 0) != 0)) {
        out("shiftlight: could not start a thread\n");
        _exit(1);
    }
    if (detach && !streq(mode, "service"))
        out("shiftlight: detached: SSH ending does not stop this run; SIGTERM, time or a route does\n");
    dsi_set_hook(on_msg);
    if (streq(mode, "stages"))
        rc = run_stages();
    else if (streq(mode, "bar"))
        rc = run_bar();
    else if (streq(mode, "clear"))
        rc = run_clear();
    else if (streq(mode, "trace"))
        rc = run_trace();
    else if (streq(mode, "service"))
        rc = run_service();
    else if (streq(mode, "sport"))
        rc = run_sport();
    else if (streq(mode, "strings"))
        rc = run_strings();
    else {
        out("shiftlight: SL_MODE must be stages, bar, clear, trace, service or sport\n");
        rc = 2;
    }
    _exit(rc);
}
