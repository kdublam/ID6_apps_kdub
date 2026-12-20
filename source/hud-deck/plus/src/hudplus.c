/* SPDX-License-Identifier: MIT
 *
 * libhudplus.so: the HUD shift indicator (steps 4 and 5), with its undo and a MOST trace. Runs on hu-omap (NBT Evo ID6,
 * QNX 6.5) as an LD_PRELOAD of /bin/cat: the constructor does the work and _exit()s, so cat itself never runs.
 * One MOST client (dsi.c): engine speed from the vehicle's 05.00 CD0 broadcast (or the DME's OBD 01 0C through the head
 * unit's tunnel while it is missing), and the bars on the HUD (HUDTerminal 82/00 at the cluster). Needs the HMI's library
 * path and DSI address (tools/run.sh sets them):
 *
 *   LD_LIBRARY_PATH=... DSI_IP_ADDRESS=... SL_SHIFT=3000 LD_PRELOAD=/var/opt/hudplus-dev/libhudplus.so /bin/cat
 *
 * SL_MODE=stages (default) the three-stage shift indicator (stages.h): white bars at both ends, then longer white bars, then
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
 * hud_call_ok() allows. It never draws while a CarPlay route guides or while another
 * client draws on 82/00 (the BMW navigation: drawing calls that are not ours, as st1ng's hud.h detects them); it then
 * stops at once without touching the HUD.
 */
#include "qnx.h"
#include "dsi.h"
#include "hud.h"
#include "logic.h"
#include "stages.h"
#include "gate.h"
#include "hudplus_plugin_ids.h"
#include "sporthud.h"
#include "bitmap.h"
#include "tvhud.h"
#include "mhud.h"

#if defined(F15_REV_BAND_REFRESH_TEST)
#define F15_REV_BAND_REFRESH_MS 110u
#elif defined(F15_HUD_PLUS_WORKER) && !defined(F15_SHIFT_LIGHT_PREVIEW) && !defined(F30_HUD_LAYOUT_PREVIEW) && !defined(F30_HUD_PLUS_WORKER)
#define F15_REV_BAND_REFRESH_MS 200u
#define F15_REV_BAND_RECOVERY
#endif
#if defined(F15_REV_BAND_RECOVERY_TEST) && !defined(F15_REV_BAND_RECOVERY)
#define F15_REV_BAND_RECOVERY
#endif

#define ROUTE_FILE "/dev/shmem/carplaymenu-routeguidance"
#define ROUTE_FILE_LEGACY "/var/iap/pps/routeguidance"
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
            OUTF("hudplus: %s must be a number from %u to %u\n", name, lo, hi);
            g_bad_env = 1;
            return def;
        }
        v = v * 10u + (u32)(*s - '0');
    }
    if (v < lo || v > hi) {
        OUTF("hudplus: %s must be a number from %u to %u\n", name, lo, hi);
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
            out("hudplus: watchdog: no progress for 20 s, exiting. If a bar stays on the HUD: SL_MODE=clear\n");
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
static volatile int g_trace_on, g_trace_tunnel, g_trace_hud_only;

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
    if (g_trace_hud_only && (m->fb != 0x82 || m->kind != 2))
        return;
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
#define BITMAP_REPLY_PREFIX 16
static volatile u32 g_bitmap_reply_len;
static volatile u8 g_bitmap_reply[BITMAP_REPLY_PREFIX];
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
static volatile int g_f15_gear_raw = -1, g_f15_mode_raw = -1;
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
static struct bmp g_bmp2; /* a cropped copy (SP_BMPREV width-240 variants) */
static int g_bmp_x, g_bmp_y; /* picture x, y on the surface (C05 header bytes 2..5) */
static u8 g_bmp_pay[0xF000];
static int g_bmp_rle16; /* SP_RLE16=1: NBT_RLE16 as the NBT's navigation codes it (Conti / the F80 6WA) */
static int g_bmp_nowait; /* 1: no wait for each segment's answer (only the last one's) */
static u32 g_bmp_gap = 20; /* ms after each segment */
static int g_bmp_seg; /* SP_SEG: data bytes per C05 call (0: one call) */
static int g_bmp_log_segments;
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
            if (g_bmp_log_segments)
                OUTF("C05 segment: handle %u, type 0x%02x, %d/%d, result %d\n",
                     (u16)(seg[0] << 8 | seg[1]), seg[6], k + 1, total, op);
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

static void bmp_env(void)
{
    const char *q = getenv("SP_BMPHDR"); /* e.g. 01010000 */
    int i;
    g_bmp_tx = env_num("SP_TX", 1, 0, 7); /* tx 0 is refused 0c 01 above ~2 KB on the 6WA */
    g_bmp_seg = (int)env_num("SP_SEG", 0, 0, 438);
    g_bmp_rle16 = (int)env_num("SP_RLE16", 0, 0, 1);
    for (i = 0; q && i < 4 && q[2 * i] && q[2 * i + 1]; i++) {
        int a = q[2 * i], c = q[2 * i + 1];
        a = a <= '9' ? a - '0' : (a | 32) - 'a' + 10;
        c = c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
        g_bmp_hdr[i] = (u8)(a << 4 | c);
    }
    /* type 03 (the F80 6WA, a Continental/VDO cluster): NBT_RLE16. The head unit writes its pixels as native
       little-endian words (the Bosch RLE32 bytes A B G R are the word 0xRRGGBBAA stored little-endian), so the 16-bit
       word is taken as RGB565 little-endian until the car's bmpclean run says otherwise (sim/search_formats.py). */
    g_bmp_fmt = (int)env_num("SP_BMPFMT", g_bmp_hdr[0] == 3 ? BMPF_RGB565_LE : BMPF_ABGR32, 0, BMPF_N - 1);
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
        } else if (m->fkt == 0x228 && m->len == 1) {
            g_f15_gear_raw = m->p[0];
        } else if (m->fkt == 0xC73 && m->len == 4) {
            g_f15_mode_raw = m->p[0];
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
            if (g_bmp_log_segments && m->fkt == 0xC05 && m->len == 4)
                OUTF("C05 acknowledgement: %02x %02x %02x %02x\n", m->p[0], m->p[1], m->p[2], m->p[3]);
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
            if (m->fkt == 0xC05 && m->op != HUD_OP_RESULTACK) {
                u32 i;
                g_bitmap_reply_len = m->len;
                for (i = 0; i < m->len && i < BITMAP_REPLY_PREFIX; i++)
                    g_bitmap_reply[i] = m->p[i];
            }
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
        OUTF("hudplus: refused to send %s\n", b);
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
        usleep(1000);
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
                out("hudplus: no answer from the cluster within 1 s: going on without waiting for answers\n");
            g_no_answers = 1;
            continue;
        }
        if (op < -1)
            return -1;
        if (op == HUD_OP_ERRORACK || op == HUD_OP_ERROR) {
            hud_format(&c[i], b);
            OUTF("hudplus: %s: the cluster refused %s (op %x, %u bytes: %02x %02x %02x %02x)\n", what, b, op,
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

/* CarPlay Advanced moved its PPS record to shared memory in 1.4.4. States 3/4 can keep its last picture visible,
   as can a brief state 0 after guidance. An idle phone or an arrived route can leave the record in place. */
static int route_active(void)
{
    static u32 last_guidance;
    char b[512];
    long n;
    int fd = open(ROUTE_FILE, QNX_O_RDONLY), rs = -1;
    if (fd < 0)
        fd = open(ROUTE_FILE_LEGACY, QNX_O_RDONLY);
    if (fd < 0) {
        last_guidance = 0;
        return 0;
    }
    n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n > 0) {
        b[n] = 0;
        rs = sl_carplay_route_state(b);
    }
    if (rs == 1 || (rs >= 3 && rs <= 6)) {
        last_guidance = now_us() | 1u;
        return 1;
    }
    if (rs == 0 && last_guidance && us_since(last_guidance, now_us()) < 8000000u)
        return 1;
    if (rs >= 0)
        last_guidance = 0;
    return rs < 0;
}

static int start_client(int need_hud)
{
    int rc = dsi_start("hudplus", 3000);
    u32 t;
    char a[16];
    if (rc != DSI_UP) {
        OUTF("hudplus: %s\n", dsi_why());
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
        OUTF("hudplus: %s ms: MOST client device 0x%04x, HUDTerminal 82/00 at device 0x%04x\n", a, g_self, g_hud);
    else
        OUTF("hudplus: %s ms: MOST client device 0x%04x, no HUDTerminal 82/00 in the registry\n", a, g_self);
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
        OUTF("hudplus: a CarPlay route is guiding: no %s (SL_FORCE=1 overrides)\n", what);
        return 0;
    }
    while (now_us() - t < 2000000u && !g_foreign && !g_stop) {
        g_alive_us = now_us();
        usleep(50000);
    }
    if (g_foreign) {
        OUTF("hudplus: another client is drawing on the HUD: no %s\n", what);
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
        OUTF("hudplus: %s: no answers\n", what);
        return;
    }
    sort_u32(v, n);
    ms1(a, v[0]);
    ms1(b, v[n / 2u]);
    ms1(c, v[n - 1]);
    OUTF("hudplus: %s: %u answers, min %s ms, median %s ms, max %s ms\n", what, n, a, b, c);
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
    OUTF("hudplus: other client on the HUD: %04x -> %04x fkt %03x op %x data %s\n", g_foreign_src, g_foreign_tgt,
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
        out("hudplus: SL_TOGGLE must be frame, buffer or switch\n");
        g_bad_env = 1;
    }
    if (src < 0) {
        out("hudplus: SL_SOURCE must be auto, broadcast or obd\n");
        g_bad_env = 1;
    }
    if (g_x1 <= g_x0 || g_y0 + g_h > 77) {
        out("hudplus: the bar must have SL_X0 < SL_X1 and SL_Y0 + SL_H <= 77\n");
        g_bad_env = 1;
    }
    if (g_bad_env)
        return 2;
    OUTF("hudplus: bar at %u rpm (off below %u), lead %u ms, min on %u ms, toggle %s, rpm source %s, colour %s, "
         "x %u-%u y %u-%u, %u s\n", on, on - hyst, lead, minon, tg, ss, cs, g_x0, g_x1, g_y0, g_y0 + g_h - 1, secs);
    if (start_client(1) != 0)
        return 1;
    if (src != S_BROADCAST && dsi_tunnel_open(3000) != DSI_UP) {
        OUTF("hudplus: no tunnel: %s\n", dsi_why());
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
            OUTF("hudplus: day/night unknown (no answer from 05.00 C31 in %s ms): day colour until it changes\n", a);
        else
            OUTF("hudplus: %s (05.00 C31 answered in %s ms)\n", g_night ? "night" : "day", a);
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
    OUTF("hudplus: bar drawn in colour %u and hidden in %s ms (%u calls)\n", colour, a, 9 + k);
    if (src != S_OBD) {
        u32 t = now_us(), seq = g_bc_seq;
        while (g_bc_seq == seq && now_us() - t < 500000u)
            usleep(5000);
        out(g_bc_seq != seq ? "hudplus: rpm from the 05.00 CD0 broadcast\n"
                            : (src == S_AUTO ? "hudplus: no 05.00 CD0 broadcast: rpm by OBD polling until it comes\n"
                                             : "hudplus: no 05.00 CD0 broadcast yet\n"));
    }
    out("hudplus: running; Enter stops\n");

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
                out("hudplus: no 05.00 CD0 broadcast for 2 s\n");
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
        OUTF("hudplus: stepping aside (%s): the HUD is left to it\n", why);
        if (g_foreign)
            print_foreign();
    } else if (lost || !dsi_up()) {
        OUTF("hudplus: stopped (%s); the MOST link is gone: if the bar stays up, run SL_MODE=clear\n", why);
    } else {
        OUTF("hudplus: stopping (%s); clearing the HUD\n", why);
        if (clear_hud() == 0)
            out("hudplus: HUD cleared\n");
    }

    {
        u32 el_ms = (now_us() - t_start) / 1000u, d = el_ms ? el_ms : 1;
        u32 bc10 = sl_udiv(n_bc * 10000u, d), obd10 = sl_udiv(n_read * 10000u, d);
        ms1(a, el_ms * 1000u);
        OUTF("hudplus: in %s ms: %u broadcast samples (%u.%u/s), %u OBD readings (%u.%u/s, %u failed)", a, n_bc,
             bc10 / 10u, bc10 % 10u, n_read, obd10 / 10u, obd10 % 10u, n_fail);
        if (n_read) {
            ms1(b, sl_udiv(rt_sum, n_read) * 100u);
            OUTF(", OBD mean round trip %s ms", b);
        }
        out("\n");
    }
    OUTF("hudplus: %u toggles, %u colour changes; cluster answers %u, errors %u%s\n", toggles, recolours, g_answers,
         g_errors, g_no_answers ? " (answers did not reach us)" : "");
    print_lat("set-up calls", g_setup_lat, g_setup_n);
    print_lat("toggle calls", lat, n_lat);
    OUTF("hudplus: day/night at the end: %s; day/night messages seen: %u\n",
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
        out("hudplus: SL_SOURCE must be auto, broadcast or obd\n");
        g_bad_env = 1;
    }
    if (time1 && !(time2 && time2 < time1)) {
        out("hudplus: needs SL_TIME1 > SL_TIME2 > 0 (or SL_TIME1=0)\n");
        g_bad_env = 1;
    }
    if (pct2 <= pct1 || g_x1 <= g_x0 + 10 || g_y0 + g_h > 77) {
        out("hudplus: needs SL_PCT1 < SL_PCT2, SL_X0 + 10 < SL_X1 and SL_Y0 + SL_H <= 77\n");
        g_bad_env = 1;
    }
    if (g_bad_env)
        return 2;
    OUTF("hudplus: shift point %u rpm; white stages %u / %u ms before it (no earlier than %u / %u), shift falls from "
         "%u rpm/s, rate over %u ms; off %u below, lead %u ms, min %u ms, rpm source %s, colour %s, x %u-%u y %u-%u, "
         "%u s, gap %u ms\n", t3, time1, time2, t1, t2, fall, rate_ms, hyst, lead, minon, ss, cs, g_x0, g_x1, g_y0,
         g_y0 + g_h - 1, secs, g_gap_us / 1000u);
    if (start_client(1) != 0)
        return 1;
    if (src != S_BROADCAST && dsi_tunnel_open(3000) != DSI_UP) {
        OUTF("hudplus: no tunnel: %s\n", dsi_why());
        if (src == S_OBD) {
            dsi_stop();
            return 1;
        }
    }
    if (!hud_is_free("shift indicator")) {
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
            OUTF("hudplus: day/night unknown (no answer from 05.00 C31 in %s ms): day colour until it changes\n", a);
        else
            OUTF("hudplus: %s (05.00 C31 answered in %s ms)\n", g_night ? "night" : "day", a);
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
    OUTF("hudplus: stages drawn (white %u, orange %u) and hidden in %s ms (%u calls)\n", white, orange, a, 9 + n);
    if (src != S_OBD) {
        u32 t = now_us(), seq = g_bc_seq;
        while (g_bc_seq == seq && now_us() - t < 500000u)
            usleep(5000);
        out(g_bc_seq != seq ? "hudplus: rpm from the 05.00 CD0 broadcast\n"
                            : (src == S_AUTO ? "hudplus: no 05.00 CD0 broadcast: rpm by OBD polling until it comes\n"
                                             : "hudplus: no 05.00 CD0 broadcast yet\n"));
    }
    out("hudplus: running; Enter stops\n");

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
                out("hudplus: no 05.00 CD0 broadcast for 2 s\n");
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
        OUTF("hudplus: stepping aside (%s): the HUD is left to it\n", why);
        if (g_foreign)
            print_foreign();
    } else if (lost || !dsi_up()) {
        OUTF("hudplus: stopped (%s); the MOST link is gone: if bars stay up, run SL_MODE=clear\n", why);
    } else {
        OUTF("hudplus: stopping (%s); clearing the HUD\n", why);
        if (clear_hud() == 0)
            out("hudplus: HUD cleared\n");
    }
    {
        u32 el_ms = (now_us() - t_start) / 1000u, d = el_ms ? el_ms : 1;
        u32 bc10 = sl_udiv(n_bc * 10000u, d), obd10 = sl_udiv(n_read * 10000u, d);
        ms1(a, el_ms * 1000u);
        OUTF("hudplus: in %s ms: %u broadcast samples (%u.%u/s), %u OBD readings (%u.%u/s, %u failed)", a, n_bc,
             bc10 / 10u, bc10 % 10u, n_read, obd10 / 10u, obd10 % 10u, n_fail);
        if (n_read) {
            ms1(b, sl_udiv(rt_sum, n_read) * 100u);
            OUTF(", OBD mean round trip %s ms", b);
        }
        out("\n");
    }
    OUTF("hudplus: %u stage changes (to 0: %u, 1: %u, 2: %u, 3: %u), %u colour changes; cluster answers %u, errors "
         "%u%s\n", changes, reached[0], reached[1], reached[2], reached[3], recolours, g_answers, g_errors,
         g_no_answers ? " (answers did not reach us)" : "");
    print_lat("set-up calls", g_setup_lat, g_setup_n);
    print_lat("stage changes (first call sent to last call confirmed)", lat, n_lat);
    if (g_errors)
        OUTF("hudplus: last error: fkt %03x op %x, %u bytes: %02x %02x %02x %02x\n", g_err_fkt, g_err_op, g_err_n,
             g_err_p[0], g_err_p[1], g_err_p[2], g_err_p[3]);
    OUTF("hudplus: day/night at the end: %s\n", g_night < 0 ? "unknown" : g_night ? "night" : "day");
    dsi_stop();
    return 0;
}

/* ---- SL_MODE=service (step 6): the shift indicator for good, started by the HUD Plus plugin ------------------------- *
 * One process for as long as "HUD+ Enable" is ticked (the file SL_DIR/on), started by libHUDPlus.so at every iDrive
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
    int on, rpm, rev_max, sport, manual, aa_session_priority, shift_indicator, night, minimal;
#ifdef F15_REV_BAND_RECOVERY
    int rev_suspended;
#endif
    struct sl_car car;
    struct sl_map map;
};
static const char *g_dir;

enum { SV_STOP, SV_OFF, SV_ROUTE, SV_NAV, SV_FOREIGN, SV_LOST, SV_FAIL, SV_RESIZE,
       SV_AA, SV_AA_PENDING, SV_AA_SESSION, SV_MODE, SV_READY, SV_REV_REBUILD, SV_F30_STYLE_CHANGED };

static void svc_log(const char *s)
{
    struct sl_timespec t;
    clock_gettime(QNX_CLOCK_MONOTONIC, &t);
    OUTF("%7ld s  hudplus: %s\n", t.sec, s);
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

static void f15_bitmap_failure(const char *phase, int result, u32 bytes, u32 elapsed_ms,
                               int rpm, char gear, int most_gear, int cds_gear, int previous_rpm, char previous_gear)
{
    char message[256], reply[BITMAP_REPLY_PREFIX * 2 + 1];
    const char *status = "unexpected reply";
    u32 i, n = 0, reply_len = 0;
    if (result == HUD_OP_ERRORACK || result == HUD_OP_ERROR) {
        status = result == HUD_OP_ERRORACK ? "ErrorAck" : "Error";
        SL_BARRIER();
        reply_len = g_bitmap_reply_len;
        n = reply_len < BITMAP_REPLY_PREFIX ? reply_len : BITMAP_REPLY_PREFIX;
    } else if (result == -1) {
        status = "timeout";
    } else if (result == -3) {
        status = "send failed";
    } else if (result == -4) {
        status = "encode failed";
    }
    for (i = 0; i < n; i++)
        snprintf(reply + 2 * i, 3, "%02x", g_bitmap_reply[i]);
    reply[2 * n] = 0;
    snprintf(message, sizeof message,
             "HUD Plus C05 %s failed: %s (result %d), reply %s%s len %u, %u bytes, %u ms, rpm %d gear %c (MOST %d CDS %d), previous rpm %d gear %c",
             phase, status, result, n ? reply : "-", reply_len > n ? "..." : "", reply_len,
             bytes, elapsed_ms, rpm, gear, most_gear, cds_gear, previous_rpm, previous_gear);
    svc_event(message);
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
#include "deck-styles.h"

static void svc_read(struct svc_cfg *c)
{
    static int night_active;
    char p[200], b[512];
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_ON);
    c->on = read_small(p, b, sizeof b) >= 0;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_SHIFT_INDICATOR_OFF);
    c->shift_indicator = read_small(p, b, sizeof b) < 0;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_MINIMAL_STYLE);
    c->minimal = read_small(p, b, sizeof b) >= 0;
    deck_alert_poll(now_us());
    if(deck_alert_override())c->minimal=1;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_SPORT);
    c->sport = read_small(p, b, sizeof b) >= 0;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_MANUAL);
    c->manual = read_small(p, b, sizeof b) >= 0;
    snprintf(p, sizeof p, "%s/aa-session-priority", g_dir);
    c->aa_session_priority = read_small(p, b, sizeof b) >= 0;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_RPM);
    c->rpm = read_small(p, b, sizeof b) >= 0 ? sl_text_int(b, SLP_RPM_DEFAULT) : SLP_RPM_DEFAULT;
    if (c->rpm < SLP_RPM_FIRST || c->rpm > 9000)
        c->rpm = SLP_RPM_DEFAULT;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_REV_MAX);
    c->rev_max = read_small(p, b, sizeof b) >= 0 ? slp_rev_max(sl_text_int(b, SLP_REV_MAX_DEFAULT)) : SLP_REV_MAX_DEFAULT;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_MAP);
    read_small(p, b, sizeof b);
    sl_map_parse(&c->map, b);
    read_small(SLP_CAR, b, sizeof b);
    sl_car_parse(&c->car, b);
    deck_style_poll(&c->car,now_us());
    c->minimal=deck_style==2 || deck_style_custom() || deck_alert_override();
    if (c->car.v[SLP_CAR_DAY_NIGHT] == SLP_DAY_NIGHT_DAY || c->car.v[SLP_CAR_DAY_NIGHT] == SLP_DAY_NIGHT_NIGHT)
        night_active = c->car.v[SLP_CAR_DAY_NIGHT] == SLP_DAY_NIGHT_NIGHT;
    snprintf(p, sizeof p, "%s/%s", g_dir, SLP_F_NIGHT);
    c->night = night_active && read_small(p, b, sizeof b) >= 0;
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
               "HUD+ Enable" was ticked again); a pull starting meanwhile waits behind ~10 calls, ~1 s at most. */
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
 * day/night change. It steps aside for routes and other clients exactly like the shift indicator (svc_session).
 * Files in SL_DIR (optional):
 *   sport-hud     exists: the service draws the sport HUD instead of the shift indicator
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

#if defined(F15_HUD_PLUS_WORKER) && !defined(F30_HUD_LAYOUT_PREVIEW)
/* Installer preflight: discover the HUD and read surface sizes without drawing. */
static int run_profile_probe(void)
{
    u32 w, h;
    const char *profile = "Unknown";
    if (start_client(1) == 0) {
        if (hud_measure(21, &w, &h) && w == 286 && h == 150 &&
            hud_measure(22, &w, &h) && w == 286 && h == 150)
            profile = "F15";
        else if (hud_measure(16, &w, &h) && w == 250 && h == 116 &&
                 hud_measure(19, &w, &h) && w == 250 && h == 116)
            profile = "F30";
        dsi_stop();
    }
    OUTF("HUD Plus profile: %s\n", profile);
    return 0;
}
#endif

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
   and at the end) - the simulation showed the last picture staying over the guidance (2026-12-04) */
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
    int two = 0, d_static = 0, band_shown = 1;
    static struct bmp crop, lay;
    u32 sent_seq = 0, t_band = 0;
    const char *fix_gear = dev ? env_str("SP_GEAR", "") : "";
    int fix_mode = dev && *env_str("SP_MODE", "") ? (int)env_num("SP_MODE", 3, 0, 255) : -1;
    int rpm = 0, mode_v = -1, lit = 0, d_lit = -1, fails = 0, style_tv = *env_str("SP_BMPSTYLE", "") == 't';
    int tyre_demo = dev ? (int)env_num("SP_TYRE_DEMO", 0, 0, 1) : 0, tyres_on = 0, d_tp[4] = { -9, -9, -9, -9 },
        d_tt[4] = { -9, -9, -9, -9 };
    u32 t_tyre_ask = 0, t_stopped = now_us();
    /* catching up with the engine (owner 14:39: the band lags the revs): the revs come ~N times a second (CD0) and a
       picture takes ~T ms to reach the HUD, so the band is drawn where the revs WILL be: rpm + slope x (age + T) */
    int slope = 0, p_rpm = 0, pred = (int)env_num("SP_PRED", 0, 0, 1), lead_max = (int)env_num("SP_PREDMAX", 200, 0, 800),
        pred_down = (int)env_num("SP_PREDDOWN", 0, 0, 1);
    u32 bmp_min_us = env_num("SP_BMPMIN", 0, 0, 2000) * 1000u, sync_sum = 0, sync_n = 0, sync_max = 0, sync_miss = 0;
    int sync_on = (int)env_num("SP_SYNC", 1, 0, 1), nocrop = (int)env_num("SP_NOCROP", 0, 0, 1);
    u32 p_seq = 0, p_us = 0, bc_n = 0, t_rate = now_us(), bc_rate = 0, ms_ema = 250;
    char gear = 0, d_gear = 1, d_mode[16], b[200];
    const char *mode_txt = "";
    u16 H = 19;
    /* the band as a POLYGON (sport-band "p" / SP_BANDPOLY=1, car 2026-12-04 14:44: the cluster takes ~720 ms to draw
       each bitmap, cropped or whole - a bitmap band moves ~1.3 times a second at best). The picture on 19 keeps
       what changes seldom (outline, ticks, labels, stripes, gear, mode); the lit band is one filled polygon on 20
       (SP_BANDH): rising = ONE AddPolygon call (stacked over the last), falling / the shift colour = RemoveAll, fill,
       AddPolygon. Every ~2 s ImageGetSize on 20 says how long the cluster took to draw it (logged). */
    int poly = 0, band_h = (int)env_num("SP_BANDH", 20, 1, 0x40), d_band = -1, band_items = 0, band_col = -1;
    int lit_col = (int)env_num("SP_LITCOL", 6, 0, 255), sh_day = (int)env_num("SP_SHIFTCOL", 8, 0, 255),
        sh_night = (int)env_num("SP_SHIFTCOLN", 4, 0, 255);
    u32 band_n = 0, band_add = 0, band_redraw = 0, band_ms_sum = 0, band_ms_max = 0, band_bad = 0, t_bmeas = 0,
        bdraw_sum = 0, bdraw_n = 0, bdraw_max = 0, bdraw_miss = 0, band_gap = env_num("SP_BANDGAP", 5, 0, 50) * 1000u;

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
            /* ONE picture (19): with a second one on 20 the car lost the picture as soon as the engine ran (2026-12-04
               09:29..09:31: fine with the engine off, broken pieces with the revs moving - the cluster redraws the
               HUD often then, and the two pictures spoil each other). SP_BMP2L=1 only for tests */
            if (getenv("SP_BMP2L"))
                two = (int)env_num("SP_BMP2L", 1, 0, 1);
            snprintf(pp, sizeof pp, "%s/sport-band", g_dir);
            if (read_small(pp, bb, sizeof bb) > 0)
                poly = bb[0] == 'p';
            if (getenv("SP_BANDPOLY"))
                poly = (int)env_num("SP_BANDPOLY", 1, 0, 1);
            if (poly)
                two = 0;
        }
        hud_remove_all(&c[0], 16);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], HUD_FRAME, fr);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], 16, s16);
        hud_send(&c[0], 1000, 0, 0);
        if (two) {
            hud_vis(&c[0], 20, 1);
            hud_send(&c[0], 1000, 0, 0);
        }
        if (poly) {
            hud_remove_all(&c[0], (u16)band_h);
            hud_send(&c[0], 1000, 0, 0);
            hud_vis(&c[0], (u16)band_h, 1);
            hud_send(&c[0], 1000, 0, 0);
        }
        snprintf(b, sizeof b, "bitmap HUD: panel 1 %s, 16 emptied and %s, %s", fr ? "shown" : "hidden", s16 ? "shown" : "hidden",
                 poly ? "picture 19 + the band as a polygon" : two ? "two layers (19 + 20)" : "one picture (19)");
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
        if (now - t_poll >= 250000u) {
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
        }
        if (demo) {
            int dm;
            char dg;
            sp_demo((now - t0) / 1000u, &rpm, &dg, &dm);
            gear = dg;
            mode_txt = sp_mode_text(&K, dm);
        } else {
            rpm = us_since(g_bc_us, now) > 1000000u ? 0 : g_bc_rpm;
            gear = *fix_gear ? *fix_gear : sp_gear_of(cfg->car.v[2], rpm, cfg->car.v[6], K.ratios, K.nratios, gear);
            if (g_bc_seq != p_seq) { /* a new rev sample: its slope (rpm per second), smoothed */
                u32 seq = g_bc_seq, us = g_bc_us;
                int r = g_bc_rpm;
                u32 dt = us - p_us;
                if (p_seq && dt >= 20000u && dt <= 600000u) {
                    int inst = sl_sdiv((r - p_rpm) * 1000, (int)(dt / 1000u));
                    slope = (slope * 1 + inst * 3) >> 2;
                } else if (dt > 600000u)
                    slope = 0;
                p_seq = seq;
                p_us = us;
                p_rpm = r;
                bc_n++;
            }
            if (now - t_rate >= 5000000u) {
                bc_rate = bc_n;
                bc_n = 0;
                t_rate = now;
            }
            if (pred && rpm > 0) {
                int lead = (int)(us_since(g_bc_us, now) / 1000u) + (int)ms_ema, add;
                if (lead > lead_max)
                    lead = lead_max;
                add = sl_sdiv(slope * lead, 1000);
                if (add < 0 && !pred_down) /* a falling rev (a shift): the sample already shows the drop; guessing
                                              further down overshot in the simulation (sim 15:0x) */
                    add = 0;
                if (add > 2500)
                    add = 2500;
                if (add < -2500)
                    add = -2500;
                rpm += add;
                if (rpm < 600)
                    rpm = 600;
                if (rpm > 9000)
                    rpm = 9000;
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
        } else /* the M band: in 80-rpm steps (2 px on the flat part); the shift colour at once */
            lit = rpm <= 0 ? 0 : rpm >= MH_SHIFT ? 10000 : (int)sl_udiv((u32)rpm + 40u, 80u) * 80;
        if (poly && !style_tv) /* the polygon band in 40-rpm steps (1.2 px), the shift colour as +100000 */
            lit = rpm <= 0 ? 0 : (int)sl_udiv((u32)rpm + 20u, 40u) * 40 + (rpm >= MH_SHIFT ? 100000 : 0);
        { /* the tyre screen (sport-tyres: off | stop (default) | always): asked every 5 s, shown when stopped 5 s */
            int tp[4], tt[4], j, any = 0, spd = demo ? 0 : cfg->car.v[6], want;
            if (K.tyre_mode && g_veh && now - t_tyre_ask >= 5000000u) {
                t_tyre_ask = now;
                dsi_send(g_veh, 0x05, 0x00, 0xC02, 1, 0, 0);
                dsi_send(g_veh, 0x05, 0x00, 0xC09, 1, 0, 0);
            }
            for (j = 0; j < 4; j++) {
                u16 rp = g_tyre_p[j], rt = g_tyre_t[j];
                tp[j] = !g_tyre_p_us || rp >= 0xFFF0 ? -1 : (int)sl_udiv((u32)rp, (u32)K.tyre_div);
                tt[j] = !g_tyre_t_us || rt >= 0xFFF0 ? -999 : (int)rt - 40;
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
            want = K.tyre_mode == 2 || tyre_demo || (K.tyre_mode == 1 && any && spd == 0 && now - t_stopped >= 5000000u);
            if (want) {
                int same = tyres_on;
                for (j = 0; j < 4 && same; j++)
                    same = tp[j] == d_tp[j] && tt[j] == d_tt[j];
                if (!same) {
                    u32 ts = now_us();
                    int op;
                    g_bmp_x = g_bmp_y = 0;
                    if ((two || poly) && !tyres_on) { /* the band layer hidden (one short call), shown again with the revs */
                        hud_vis(&c[0], poly ? (u16)band_h : 20, 0);
                        hud_send(&c[0], 1000, 0, 0);
                    }
                    mh_tyres(&g_bmp, tp, tt, K.tyre_warn);
                    op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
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
                d_band = -1;
                d_static = 0;
                band_shown = 0;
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
        if (poly && !style_tv) {
            if (!d_static || gear != d_gear || !str_eq(mode_txt, d_mode)) { /* the static picture: seldom */
                u32 ts = now_us(), ms;
                int bx = 0, by = 0, i2, op;
                mh_part(&g_bmp, 0, gear ? gear : '-', mode_txt, 1);
                mh_part(&lay, 0, gear ? gear : '-', mode_txt, 2); /* rpm 0: the zone stripes only */
                for (i2 = 0; i2 < 250 * 116; i2++)
                    if (lay.px[i2] >> 24)
                        g_bmp.px[i2] = lay.px[i2];
                if (!nocrop && bmp_crop(&g_bmp, &crop, &bx, &by)) {
                    g_bmp_x = bx, g_bmp_y = by;
                    op = hud_bitmap_try(H, &crop, 1000, &bytes);
                } else
                    op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
                g_bmp_x = g_bmp_y = 0;
                ms = (now_us() - ts) / 1000u;
                sends++;
                ms_sum += ms;
                if (ms > ms_max)
                    ms_max = ms;
                if (op != HUD_OP_RESULTACK) {
                    if (++fails >= 5) {
                        snprintf(b, sizeof b, "bitmap HUD: 5 pictures in a row not accepted (last %04x): set up again", bmp_err());
                        svc_event(b);
                        return SV_FAIL;
                    }
                } else {
                    fails = 0;
                    oks++;
                }
                d_static = 1;
                d_gear = gear;
                snprintf(d_mode, sizeof d_mode, "%s", mode_txt);
                (*changes)++;
            }
            if (lit != d_band && now - t_band >= band_gap && (demo || g_bc_seq != sent_seq || d_band < 0)) {
                int r = lit >= 100000 ? lit - 100000 : lit, xy[16], np = mh_band_poly(r, xy), op = HUD_OP_RESULTACK;
                int col = lit >= 100000 ? (g_night == 1 ? sh_night : sh_day) : lit_col;
                u32 ts = now_us(), ms;
                sent_seq = g_bc_seq;
                t_band = now;
                if (!band_shown) {
                    hud_vis(&c[0], (u16)band_h, 1);
                    hud_send(&c[0], 0, 0, 0);
                    band_shown = 1;
                }
                if (!np || d_band < 0 || lit < d_band || col != band_col || band_items >= 40) {
                    hud_remove_all(&c[0], (u16)band_h); /* falling, the shift colour or a long stack: anew */
                    hud_send(&c[0], 0, 0, 0);
                    band_items = 0;
                    band_redraw++;
                    if (np) {
                        hud_line_width(&c[0], (u16)band_h, 0); /* as the old layouts always did before a fill */
                        hud_send(&c[0], 0, 0, 0);
                        hud_fill(&c[0], (u16)band_h, (u8)col);
                        hud_send(&c[0], 0, 0, 0);
                        band_col = col;
                    }
                } else
                    band_add++; /* rising: one call, over the last shape */
                if (np) {
                    hud_poly(&c[0], (u16)band_h, (u16)band_items++, xy, np);
                    op = hud_send(&c[0], 300, 0, 0);
                }
                if (np && op != HUD_OP_RESULTACK)
                    band_bad++;
                ms = (now_us() - ts) / 1000u;
                band_n++;
                band_ms_sum += ms;
                if (ms > band_ms_max)
                    band_ms_max = ms;
                d_band = lit;
                d_lit = lit;
                (*changes)++;
                if (now - t_bmeas >= 2000000u) { /* how long the cluster takes to DRAW it */
                    int d = hud_drawn((u16)band_h);
                    t_bmeas = now_us();
                    if (d < 0)
                        bdraw_miss++;
                    else {
                        bdraw_sum += (u32)d;
                        bdraw_n++;
                        if ((u32)d > bdraw_max)
                            bdraw_max = (u32)d;
                    }
                }
            }
        } else if ((lit != d_lit && now - t_band >= bmp_min_us &&
             (demo || g_bc_seq != sent_seq || (pred && slope > 0))) ||
            gear != d_gear ||
            !str_eq(mode_txt, d_mode)) {
            u32 ts = now_us(), ms;
            int op;
            sent_seq = g_bc_seq;
            t_band = now;
            if (two && !style_tv) {
                int r = lit >= 10000 ? rpm : lit;
                op = HUD_OP_RESULTACK;
                if (!d_static || gear != d_gear || !str_eq(mode_txt, d_mode)) { /* the shift red only on the band
                    layer: no 4 KB static picture at each shift (simulation 15:0x: +100 ms at the shift) */
                    /* whole-surface pictures only: the cropped ones (placed at X, Y) came out as a few broken
                       pieces on the car (2026-12-04 09:29, photo IMG_5204); 250 x 116 at 0, 0 is what showed right */
                    mh_part(&g_bmp, 0, gear ? gear : '-', mode_txt, 1);
                    g_bmp_x = g_bmp_y = 0;
                    op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
                    d_static = 1;
                }
                mh_part(&g_bmp, r, gear ? gear : '-', mode_txt, 2);
                g_bmp_x = g_bmp_y = 0;
                if (hud_bitmap_try(20, &g_bmp, 1000, &bytes) != HUD_OP_RESULTACK)
                    op = -1;
                g_bmp_x = g_bmp_y = 0;
                if (!band_shown) { /* after the tyre screen: the band layer back once its new picture is in */
                    hud_vis(&c[0], 20, 1);
                    hud_send(&c[0], 1000, 0, 0);
                    band_shown = 1;
                }
            } else if (!style_tv) {
                /* one picture: the static part (smooth) and the lit band (crisp, fewer bytes), cut to the drawn box -
                   placed at X, Y (the engine-off photo 09:31 showed the cut picture in its right place) */
                int r = lit >= 10000 ? rpm : lit, bx = 0, by = 0, i2;
                mh_part(&g_bmp, r, gear ? gear : '-', mode_txt, 1); /* r: the gear red at the shift */
                mh_part(&lay, r, gear ? gear : '-', mode_txt, 2);
                for (i2 = 0; i2 < 250 * 116; i2++)
                    if (lay.px[i2] >> 24)
                        g_bmp.px[i2] = lay.px[i2];
                if (!nocrop && bmp_crop(&g_bmp, &crop, &bx, &by)) {
                    g_bmp_x = bx, g_bmp_y = by;
                    op = hud_bitmap_try(H, &crop, 1000, &bytes);
                } else
                    op = hud_bitmap_try(H, &g_bmp, 1000, &bytes);
                g_bmp_x = g_bmp_y = 0;
                if (sync_on && op == HUD_OP_RESULTACK) { /* wait until it is drawn (see hud_drawn) */
                    int d = hud_drawn(H);
                    if (d < 0)
                        sync_miss++;
                    else {
                        sync_sum += (u32)d;
                        sync_n++;
                        if ((u32)d > sync_max)
                            sync_max = (u32)d;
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
            ms_ema = (ms_ema * 3 + ms) >> 2;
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
            snprintf(b, sizeof b, "bitmap HUD: rpm %d (engine %d) gear %c mode %s; %u pictures (%u accepted), last %u bytes, sent %u ms "
                     "avg; drawn %u ms avg %u max, %u not confirmed; revs %u per 5 s",
                     rpm, g_bc_rpm, gear ? gear : '-', mode_txt, sends, oks, bytes, sends ? sl_udiv(ms_sum, sends) : 0,
                     sync_n ? sl_udiv(sync_sum, sync_n) : 0, sync_max, sync_miss, bc_rate);
            svc_log(b);
            if (poly) {
                snprintf(b, sizeof b, "polygon band on %d: %u updates (%u one-call rises, %u redraws), call %u ms avg %u max, "
                         "%u not taken; cluster drew it in %u ms avg %u max (%u checks, %u unanswered)",
                         band_h, band_n, band_add, band_redraw, band_n ? sl_udiv(band_ms_sum, band_n) : 0, band_ms_max,
                         band_bad, bdraw_n ? sl_udiv(bdraw_sum, bdraw_n) : 0, bdraw_max, bdraw_n, bdraw_miss);
                svc_log(b);
            }
        }
        usleep(5000);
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
            rpm = us_since(g_bc_us, now) > 1000000u ? 0 : g_bc_rpm;
            gear = *fix_gear ? *fix_gear : sp_gear_of(cfg->car.v[2], rpm, cfg->car.v[6], K.ratios, K.nratios, gear);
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
                tp[j] = !g_tyre_p_us || rp >= 0xFFF0 ? -1 : (int)sl_udiv((u32)rp, (u32)K.tyre_div);
                tt[j] = !g_tyre_t_us || rt >= 0xFFF0 ? -999 : (int)rt - 40;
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

static int f15_sport_rpm(int step)
{
    if (!g_bc_seq || now_us() - g_bc_us > 1500000u || g_bc_rpm > 9999)
        return -1;
    return g_bc_rpm / step * step;
}

#ifdef F15_REV_BAND_RECOVERY
static volatile int g_f15_sampled_rpm = -1;
static volatile u32 g_f15_sampled_at;

/* Read the MOST RPM feed independently of bitmap uploads. Keep only the newest sample. */
static void *f15_rpm_sampler(void *unused)
{
    (void)unused;
    while (!g_stop) {
        g_f15_sampled_rpm = f15_sport_rpm(50);
        SL_BARRIER();
        g_f15_sampled_at = now_us();
        usleep(20000);
    }
    return 0;
}
#endif

static int f15_display_rpm(const struct svc_cfg *service, int step)
{
#ifdef F15_REV_BAND_RECOVERY
    if (service) {
        const u32 sampled_at = g_f15_sampled_at;
        SL_BARRIER();
        return sampled_at && now_us() - sampled_at <= 500000u ? g_f15_sampled_rpm : -1;
    }
#else
    (void)service;
#endif
    return f15_sport_rpm(step);
}

static char f15_sport_gear(const struct sl_car *car)
{
    int raw = g_f15_gear_raw;
    char b[16];
    char gear;
    if (raw < 0)
        raw = car->v[2];
    if (raw < 0 && read_small("/dev/shmem/nbt-aad-gear", b, sizeof b) > 0)
        raw = sl_text_int(b, -1);
    gear = sp_gear_of(raw, 0, 0, 0, 0, 0);
    return gear ? gear : '-';
}

static const char *f15_drive_mode_label(int raw)
{
    switch (raw) {
    case 2: case 9: return "COMFORT+";
    case 3: return "COMFORT";
    case 4: return "SPORT";
    case 5: return "SPORT+";
    case 7: return "ECO PRO";
    case 8: return "ECO PRO+";
    default: return "";
    }
}

static const char *f15_sport_mode(const struct sl_car *car)
{
    return f15_drive_mode_label(g_f15_mode_raw > 0 ? g_f15_mode_raw : car->v[0]);
}

static int f15_aa_session(int *connecting)
{
    char state[48], *separator = state;
    *connecting = 0;
    read_small("/dev/shmem/nbt-aad-state", state, sizeof state);
    while (*separator && *separator != ' ')
        separator++;
    if (*separator) {
        const int pid = sl_text_int(separator + 1, 0);
        *separator = 0;
        *connecting = streq(state, "connecting");
        if ((streq(state, "connected") || *connecting) && pid > 0 && kill(pid, 0) == 0)
            return pid;
    }
    return 0;
}

static int line_starts_with(const char *line, const char *prefix)
{
    while (*prefix && *line == *prefix) {
        line++;
        prefix++;
    }
    return !*prefix;
}

static int f15_aa_guidance(int pid)
{
    static const char nav_prefix[] = "[AASession] nav status ch10: msg 0x8003 ";
    static struct {
        int pid, guidance, length, observed, live;
        long offset;
        u32 checked;
        char line[256];
    } log;
    char chunk[1024];
    const u32 now = now_us();
    long end, n, i;
    int fd;
    if (pid != log.pid) {
        memset(&log, 0, sizeof log);
        log.pid = pid;
        log.guidance = -1;
    } else if (now - log.checked < 150000u) {
        return log.live ? log.guidance : -1;
    }
    log.checked = now;
    fd = open("/dev/shmem/nbt-aad.log", QNX_O_RDONLY);
    if (fd < 0) {
        log.observed = log.live = log.length = 0;
        log.offset = 0;
        return log.guidance = -1;
    }
    end = lseek(fd, 0, QNX_SEEK_END);
    if (end < log.offset) {
        log.offset = 0;
        log.length = 0;
        log.guidance = -1;
        log.observed = log.live = 0;
    }
    /* The daemon's RAM log is capped. Read its history once per process or
       truncation: a route can stay idle long after its last status line. */
    if (end < 0 || lseek(fd, log.offset, QNX_SEEK_SET) < 0) {
        close(fd);
        return log.guidance = -1;
    }
    if (log.observed && end > log.offset)
        log.live = 1;
    log.observed = 1;
    while (log.offset < end && (n = read(fd, chunk, sizeof chunk)) > 0) {
        log.offset += n;
        for (i = 0; i < n; i++) {
            const char c = chunk[i];
            if (c == '\n') {
                log.line[log.length] = 0;
                if (line_starts_with(log.line, nav_prefix)) {
                    const char *s = log.line + sizeof nav_prefix - 1;
                    while (*s && *s != ')')
                        s++;
                    if (streq(s, ") guidance ACTIVE"))
                        log.guidance = 1;
                    else if (streq(s, ") guidance inactive"))
                        log.guidance = 0;
                } else if (line_starts_with(log.line, "[KombiNav] cluster arrows ON ") ||
                           line_starts_with(log.line, "[KombiNav] CLEAR (Android Auto session ended)")) {
                    /* Before the phone reports its first route, a fresh navigation session is idle. */
                    log.guidance = 0;
                } else if (line_starts_with(log.line, "[Log] USB stick found:") ||
                           line_starts_with(log.line, "[Log] RAM log full") ||
                           line_starts_with(log.line, "[Log] back on the RAM log")) {
                    log.guidance = -1;
                }
                log.length = 0;
            } else if (log.length < (int)sizeof log.line - 1) {
                log.line[log.length++] = c;
            }
        }
    }
    close(fd);
    return log.live ? log.guidance : -1;
}

static int f15_hud_status(const struct svc_cfg *cfg)
{
#ifndef F30_HUD_PLUS_WORKER
    static int last_aa_pid;
    static u32 aa_connected_us;
#endif
    char marker[2];
    if (cfg) {
#ifdef F15_SHIFT_LIGHT_PREVIEW
        if (cfg->car.v[6] > 0)
            return SV_OFF;
#endif
        if (cfg->car.v[4] > 0)
            return SV_NAV;
        if (read_small("/dev/shmem/nbt-aad-kombi-nav.shown", marker, sizeof marker) >= 0)
            return SV_AA;
        {
            int connecting;
            const int pid = f15_aa_session(&connecting);
#ifdef F30_HUD_PLUS_WORKER
            /* Give up the F30 HUD for a route, not for the phone connection. */
            if (pid > 0 && f15_aa_guidance(pid) > 0)
                return SV_AA_PENDING;
#else
            const u32 now = now_us();
            if (pid != last_aa_pid || connecting) {
                last_aa_pid = pid;
                aa_connected_us = now;
            }
            if (pid > 0) {
                int guidance;
                if (cfg->aa_session_priority)
                    return SV_AA_SESSION;
                guidance = f15_aa_guidance(pid);
                if (guidance > 0)
                    return SV_AA_PENDING;
                /* An idle phone handshake can briefly precede the route log. */
                if (guidance < 0 && !connecting && now - aa_connected_us >= 2000000u)
                    return SV_AA_SESSION;
            }
#endif
        }
    }
    if (route_active())
        return SV_ROUTE;
    if (g_foreign)
        return SV_FOREIGN;
    if (g_stop)
        return SV_STOP;
    if (cfg && !cfg->on)
        return SV_OFF;
    if (cfg && cfg->sport && !deck_alert_override()) {
        const char *profile = f15_sport_mode(&cfg->car);
        if (!streq(profile, "SPORT") && !streq(profile, "SPORT+"))
            return SV_MODE;
    }
    return SV_READY;
}

#ifdef F15_SHIFT_LIGHT_PREVIEW
static int f15_preview_rpm(u32 elapsed, int shift_rpm)
{
    const u32 phase = (elapsed / 400000u) % 16u;
    if (phase < 5 || phase >= 14)
        return shift_rpm - 1800;
    if (phase < 8)
        return shift_rpm - (8 - (int)phase) * 250;
    return shift_rpm;
}
#endif

static int f15_shift_light_stage(int rpm, int shift_rpm, u32 elapsed)
{
    const int remaining = shift_rpm - rpm;
    if (remaining <= 0)
        return 4 - (int)((elapsed / 400000u) & 1u);
    if (remaining > 750)
        return 0;
    return 4 - (remaining + 249) / 250;
}

/* F15 factory capture: C05 tx 3 -> bar value -> 22/21 swap -> 1/3 swap. */
static int run_f15_factory_bitmap(struct svc_cfg *service)
{
    struct hud_call prepare[] = {
        { HUD_SET_VISIBILITY, 3, { 0, 3, 0 } },
        { HUD_SET_VISIBILITY, 3, { 0, 21, 0 } },
        { HUD_SET_VISIBILITY, 3, { 0, 22, 1 } },
        { HUD_REMOVE_ALL, 2, { 0, 21 } },
        { HUD_SET_VISIBILITY, 3, { 0, 20, 1 } }
    };
    static const struct hud_call present[] = {
        { HUD_SET_BAR_VALUE, 7, { 0, 20, 0, 0, 0, 0xff, 2 } },
        { HUD_SWITCH_VISIBILITY, 4, { 0, 22, 0, 21 } },
        { HUD_SWITCH_VISIBILITY, 4, { 0, 1, 0, 3 } }
    };
    static const struct hud_call cleanup[] = {
        { HUD_SET_VISIBILITY, 3, { 0, 3, 0 } },
        { HUD_SET_VISIBILITY, 3, { 0, 21, 0 } },
        { HUD_SET_VISIBILITY, 3, { 0, 22, 0 } },
        { HUD_REMOVE_ALL, 2, { 0, 21 } },
        { HUD_SET_VISIBILITY, 3, { 0, 20, 0 } },
        { HUD_SET_BAR_VALUE, 7, { 0, 20, 0, 0, 0, 0, 2 } }
    };
    const u32 white = 0xffffffffu;
    const int sport = service || env_num("SP_F15_LIVE_SPORT", 0, 0, 1);
    const int in_place = service || (sport && env_num("SP_F15_REPLACE", 0, 0, 1));
    const int hide_bar = sport || env_num("SP_F15_NO_BAR", 0, 0, 1);
    const int rpm_step = in_place ? 50 : 100;
    const u32 rpm_interval = in_place ? 90000u : 125000u;
#ifdef F15_REV_BAND_REFRESH_MS
    const u32 rev_band_interval = service ? F15_REV_BAND_REFRESH_MS * 1000u : rpm_interval;
    u32 last_rev_band_reject = 0;
#else
    const u32 rev_band_interval = rpm_interval;
#endif
    const u32 recovery_delay_us = 120000u, recovery_backoff_us = 1000000u;
#ifdef F15_REV_BAND_RECOVERY
    const u32 rev_recovery_limit = 2000000u, rev_probe_interval = 2000000u;
    u32 rev_recovery_since = 0, rev_probe_at = 0;
#endif
    const u32 seconds = sport ? env_num("SP_F15_SPORT_SECONDS", 30, 30, 90) : 20;
#ifdef F15_SHIFT_LIGHT_PREVIEW
    const int minimal_preview = service && env_num("SP_F15_MINIMAL_PREVIEW", 0, 0, 1);
    const int shift_light_y = (int)env_num("SP_F15_SHIFT_LIGHT_Y", MH_F15_SHIFT_LIGHT_TOP, 0, 65);
#else
    const int minimal_preview = 0;
    const int shift_light_y = MH_F15_SHIFT_LIGHT_TOP;
#endif
    u32 w = 0, ht = 0, bytes = 0, start, i, updated, car_read = 0;
    u32 shift_flash_since;
    int op, rpm = -1, result = SV_FAIL, touched = 0, frame_visible = 0;
    u32 recovery_wait_us = 0;
    u16 visible = 21;
    int shift_light_stage = 0;
    unsigned camera_revision = deck_alert_revision, style_revision=deck_style_revision;
    int night = service && service->night;
    int minimal = service && service->minimal;
    int rpm_max = service ? service->rev_max : SLP_REV_MAX_DEFAULT;
    int highest_light_stage = 0, peak_rpm = -1, shift_at_peak = 0;
    int logged_most = -2, logged_cds = -2, logged_35up = -2;
    char gear = '-';
    const char *mode = "";
    u32 initial_upload;
    struct sl_car car;
    char car_data[160];
    struct hud_call clear;
    g_hud_max = 22;
    result = f15_hud_status(service);
    if (result != SV_READY)
        return result;
    if (!hud_measure(21, &w, &ht) || w != 286 || ht != 150) {
        OUTF("F15 factory bitmap: handle 21 measured %u x %u; expected 286 x 150\n", w, ht);
        return SV_FAIL;
    }
    if (!hud_measure(22, &w, &ht) || w != 286 || ht != 150) {
        OUTF("F15 factory bitmap: handle 22 measured %u x %u; expected 286 x 150\n", w, ht);
        return SV_FAIL;
    }

    prepare[4].p[2] = (u8)!hide_bar;
    OUTF("F15 distance bar: %s\n", hide_bar ? "hidden" : "shown");
    for (i = 0; i < sizeof prepare / sizeof prepare[0]; i++) {
        if (f15_hud_status(service) != SV_READY)
            goto done;
        touched = 1;
        op = hud_send(&prepare[i], 1000, 0, 0);
        OUTF("F15 setup %03x handle %u: result %d\n", prepare[i].fkt, prepare[i].p[1], op);
        if (op != HUD_OP_RESULTACK)
            goto done;
    }

#ifdef F15_SHIFT_LIGHT_PREVIEW
    if (minimal_preview) {
        car = service->car;
        gear = '3';
        mode = "SPORT";
        mh_f15_minimal_frame(&g_bmp, gear, mode, 0);
        out("F15 parked Minimal HUD preview: sample gear 3, SPORT\n");
    } else
#endif
    if (sport) {
        read_small(SLP_CAR, car_data, sizeof car_data);
        sl_car_parse(&car, car_data);
        if (g_veh) {
            if (g_f15_gear_raw < 0)
                dsi_send(g_veh, 0x05, 0x00, 0x228, 1, 0, 0); /* Get gear */
            if (g_f15_mode_raw <= 0)
                dsi_send(g_veh, 0x05, 0x00, 0xC73, 1, 0, 0); /* Get driving profile */
            for (i = 0; i < 12 && !g_stop &&
                 ((g_f15_gear_raw < 0 && car.v[2] < 0) || (g_f15_mode_raw <= 0 && car.v[0] <= 0)); i++) {
                g_alive_us = now_us();
                usleep(50000);
                read_small(SLP_CAR, car_data, sizeof car_data);
                sl_car_parse(&car, car_data);
            }
        }
        car_read = now_us();
        rpm = f15_display_rpm(service, rpm_step);
#ifdef F15_SHIFT_LIGHT_PREVIEW
        if (service && shift_light_y) {
            rpm = f15_preview_rpm(0, service->rpm);
            OUTF("F15 parked shift light: simulated RPM, shift point %d, bitmap row %d\n",
                 service->rpm, shift_light_y);
        }
#endif
        gear = f15_sport_gear(&car);
        mode = f15_sport_mode(&car);
        if (minimal)
            mh_f15_minimal_frame(&g_bmp, gear, mode, night);
        else {
#ifdef F15_REV_BAND_RECOVERY
            if (service && service->rev_suspended)
                rpm = -1;
#endif
            mh_f15_frame(&g_bmp, rpm, gear, mode, night, rpm_max);
        }
        if (service) {
            peak_rpm = rpm;
            shift_at_peak = service->rpm;
            if (service->shift_indicator && !minimal)
                shift_light_stage = f15_shift_light_stage(rpm, service->rpm, 0);
            if (shift_light_stage)
                mh_f15_shift_light(&g_bmp, shift_light_y, shift_light_stage);
        }
        OUTF("F15 sport data: rpm %d, gear %c (MOST %d, CDS %d), profile '%s' (MOST %d, CDS %d)\n",
             rpm, gear, g_f15_gear_raw, car.v[2], mode, g_f15_mode_raw, car.v[0]);
    } else {
        bmp_init(&g_bmp, 286, 150, 0);
        bmp_rect(&g_bmp, 0, 48, 8, 102, white);
        bmp_rect(&g_bmp, 16, 58, 22, 92, white);
        bmp_rect(&g_bmp, 274, 48, 286, 102, white);
        bmp_rect(&g_bmp, 0, 72, 286, 76, white);
        bmp_rect(&g_bmp, 139, 61, 147, 87, white);
    }
    if(service){deck_style_draw(&g_bmp,rpm,gear,mode,service->rpm,service->rev_max);deck_alert_draw(&g_bmp);}
    g_bmp_hdr[0] = 1;
    g_bmp_hdr[1] = 1;
    g_bmp_hdr[2] = 1;
    g_bmp_hdr[3] = 1;
    g_bmp_fmt = BMPF_ABGR32;
    g_bmp_tx = 3;
    g_bmp_log_segments = !service;
    if (f15_hud_status(service) != SV_READY)
        goto done;
    /* Send exactly once: hud_bitmap_try would switch transports on a segmentation error. */
    initial_upload = now_us();
    op = hud_bitmap(21, &g_bmp, 5000, &bytes);
    OUTF("F15 C05 handle 21: 286 x 150 at (0,0), header 01010101, tx 3, %u bytes, result %d\n", bytes, op);
    if (op != HUD_OP_RESULTACK) {
        if (service)
            f15_bitmap_failure("initial upload", op, bytes, (now_us() - initial_upload) / 1000u,
                               rpm, gear, g_f15_gear_raw, car.v[2], -1, '-');
        goto done;
    }

    for (i = 0; i < sizeof present / sizeof present[0]; i++) {
        if (f15_hud_status(service) != SV_READY)
            goto done;
        if (hide_bar && present[i].fkt == HUD_SET_BAR_VALUE)
            continue;
        op = hud_send(&present[i], 1000, 0, 0);
        OUTF("F15 present %03x %02x%02x%02x%02x: result %d\n", present[i].fkt, present[i].p[0], present[i].p[1],
             present[i].p[2], present[i].p[3], op);
        if (op != HUD_OP_RESULTACK)
            goto done;
        if (present[i].p[3] == 3 && present[i].fkt == HUD_SWITCH_VISIBILITY)
            frame_visible = 1;
    }
    if (service)
        svc_event("HUD Plus drawing on F15 handle 21");
    else if (sport)
        OUTF("F15 sport HUD active for %u seconds\n", seconds);
    else
        out("F15 pattern active for 20 seconds: two left marks, centre tick, one right mark\n");
    if (in_place)
        out("F15 sport refresh: replace bitmap ID 1 in place\n");
#ifdef F15_REV_BAND_REFRESH_MS
    if (service) {
        char message[128];
        snprintf(message, sizeof message,
                 "HUD Plus Rev band refresh: RPM-only minimum %u ms; 06 07 retries logged every 10 s while failing",
                 F15_REV_BAND_REFRESH_MS);
        svc_event(message);
    }
#endif
    start = updated = shift_flash_since = now_us();
#ifdef F15_REV_BAND_RECOVERY
    rev_probe_at = start;
    if (service && service->rev_suspended && !minimal)
        svc_event("HUD Plus rebuilt Rev band with gear and mode; live RPM artwork paused");
#endif
    highest_light_stage = shift_light_stage;
    hud_remove_all(&clear, 21);
    while (service || now_us() - start < seconds * 1000000u) {
        g_alive_us = now_us();
        if (service && g_alive_us - car_read >= 100000u) {
            svc_read(service);
            car = service->car;
            car_read = g_alive_us;
        }
        if (f15_hud_status(service) != SV_READY)
            goto done;
        if (sport && !minimal_preview) {
            int next_rpm = f15_display_rpm(service, rpm_step);
            const u32 since_update = g_alive_us - updated;
            const int next_night = service && service->night;
            const int next_minimal = service && service->minimal;
            const int next_rpm_max = service ? service->rev_max : SLP_REV_MAX_DEFAULT;
            int rev_suspended = 0, restore_rev = 0;
            int next_light_stage = shift_light_stage;
            char next_gear;
            const char *next_mode;
            if (g_alive_us - car_read >= 250000u) {
                read_small(SLP_CAR, car_data, sizeof car_data);
                sl_car_parse(&car, car_data);
                car_read = g_alive_us;
            }
            next_gear = f15_sport_gear(&car);
            next_mode = f15_sport_mode(&car);
#ifdef F15_REV_BAND_RECOVERY
            if (service && recovery_wait_us && !minimal &&
                (next_minimal || g_alive_us - rev_recovery_since >= rev_recovery_limit)) {
                service->rev_suspended = !next_minimal;
                svc_event(next_minimal ? "HUD Plus cancelled Rev band recovery for Minimal"
                          : "HUD Plus Rev band 06 07 recovery timed out; rebuilding the HUD frame");
                result = SV_REV_REBUILD;
                goto done;
            }
            if (service && next_minimal)
                service->rev_suspended = 0;
            rev_suspended = service && service->rev_suspended;
            restore_rev = rev_suspended && !recovery_wait_us && next_rpm >= 0 &&
                          next_gear == gear && streq(next_mode, mode) && next_night == night &&
                          g_alive_us - rev_probe_at >= rev_probe_interval;
            if (restore_rev)
                rev_probe_at = g_alive_us;
            else if (rev_suspended)
                next_rpm = -1;
#endif
#ifdef F15_SHIFT_LIGHT_PREVIEW
            if (service && shift_light_y)
                next_rpm = f15_preview_rpm(g_alive_us - start, service->rpm);
#endif
            if (service) {
                if (next_rpm > peak_rpm) {
                    peak_rpm = next_rpm;
                    shift_at_peak = service->rpm;
                }
                if (next_minimal || !service->shift_indicator || rpm < service->rpm || next_rpm < service->rpm)
                    shift_flash_since = g_alive_us;
                next_light_stage = !next_minimal && service->shift_indicator ?
                    f15_shift_light_stage(next_rpm, service->rpm, g_alive_us - shift_flash_since) : 0;
            }
            if (!service && (logged_most != g_f15_mode_raw || logged_cds != car.v[0] || logged_35up != car.v[1])) {
                logged_most = g_f15_mode_raw;
                logged_cds = car.v[0];
                logged_35up = car.v[1];
                OUTF("F15 profile source: MOST %d, CDS %d, CDS 35up %d -> '%s'\n", logged_most, logged_cds, logged_35up, next_mode);
            }
            if (camera_revision != deck_alert_revision || style_revision!=deck_style_revision || (deck_style_custom()&&next_rpm!=rpm&&since_update>=rpm_interval) || restore_rev || (recovery_wait_us ? since_update >= recovery_wait_us :
                next_gear != gear || !streq(next_mode, mode) || next_night != night || next_minimal != minimal ||
                (!next_minimal && next_rpm_max != rpm_max) ||
                (!next_minimal && !rev_suspended && (next_light_stage != shift_light_stage || next_rpm != rpm) &&
                 since_update >= (next_light_stage != shift_light_stage ? rpm_interval : rev_band_interval)))) {
                u32 clear_at, upload_at, replied_at;
                const int most_gear = g_f15_gear_raw;
                const u16 hidden = visible == 21 ? 22 : 21;
                const int write_hidden = recovery_wait_us || restore_rev;
                const u16 target = write_hidden ? hidden : visible;
                updated = g_alive_us;
                if (next_minimal)
                    mh_f15_minimal_frame(&g_bmp, next_gear, next_mode, next_night);
                else
                    mh_f15_frame(&g_bmp, next_rpm, next_gear, next_mode, next_night, next_rpm_max);
                if (next_light_stage)
                    mh_f15_shift_light(&g_bmp, shift_light_y, next_light_stage);
                if(service){deck_style_draw(&g_bmp,next_rpm,next_gear,next_mode,service->rpm,service->rev_max);deck_alert_draw(&g_bmp);}
                camera_revision=deck_alert_revision;style_revision=deck_style_revision;
                clear_at = now_us();
                if (f15_hud_status(service) != SV_READY)
                    goto done;
                if (write_hidden)
                    hud_remove_all(&clear, target);
                if (write_hidden || !in_place) {
                    if (hud_send(&clear, 1000, 0, 0) != HUD_OP_RESULTACK) {
#ifdef F15_REV_BAND_RECOVERY
                        if (restore_rev) {
                            svc_event("HUD Plus Rev band restore probe could not clear the hidden surface");
                            continue;
                        }
#endif
                        if (!recovery_wait_us)
                            goto done;
                        if (recovery_wait_us != recovery_backoff_us)
                            svc_event("HUD Plus: hidden bitmap surface clear failed; keeping the visible frame");
                        recovery_wait_us = recovery_backoff_us;
                        updated = now_us();
                        continue;
                    }
                    if (f15_hud_status(service) != SV_READY)
                        goto done;
                }
                upload_at = now_us();
                bytes = 0;
                op = hud_bitmap(target, &g_bmp, write_hidden ? 750 : 5000, &bytes);
                replied_at = now_us();
                if (!service)
                    OUTF("F15 sport refresh: rpm %d, gear %c (raw %d), profile '%s', %u bytes, result %d, %u ms through reply (clear %u ms, C05 %u ms, gap %u ms)\n",
                         next_rpm, next_gear, g_f15_gear_raw, next_mode, bytes, op, (replied_at - updated) / 1000u, (upload_at - clear_at) / 1000u,
                         (replied_at - upload_at) / 1000u, since_update / 1000u);
                if (op != HUD_OP_RESULTACK) {
                    const char *phase = recovery_wait_us ? "hidden refresh" : "refresh";
                    int log_failure = service && recovery_wait_us != recovery_backoff_us;
                    int rejected;
                    SL_BARRIER();
                    rejected = op == HUD_OP_ERRORACK && g_bitmap_reply_len == 4 &&
                               g_bitmap_reply[0] == 0 && g_bitmap_reply[1] == target &&
                               g_bitmap_reply[2] == 0x06 && g_bitmap_reply[3] == 0x07;
#ifdef F15_REV_BAND_REFRESH_MS
                    if (service && !next_minimal) {
                        phase = recovery_wait_us ? "Rev band hidden refresh" : "Rev band refresh";
                        if (rejected && (log_failure || replied_at - last_rev_band_reject >= 10000000u)) {
                            last_rev_band_reject = replied_at;
                            log_failure = 1;
                        }
                    }
#endif
#ifdef F15_REV_BAND_RECOVERY
                    if (restore_rev) {
                        if (!rejected || replied_at - last_rev_band_reject >= 10000000u) {
                            last_rev_band_reject = replied_at;
                            f15_bitmap_failure("Rev band restore probe", op, bytes, (replied_at - upload_at) / 1000u,
                                               next_rpm, next_gear, most_gear, car.v[2], rpm, gear);
                        }
                        continue;
                    }
#endif
                    if (log_failure)
                        f15_bitmap_failure(phase, op, bytes, (replied_at - upload_at) / 1000u,
                                           next_rpm, next_gear, most_gear, car.v[2], rpm, gear);
                    /* A rejected visible bitmap does not change which surface is displayed. */
                    if (recovery_wait_us) {
                        updated = replied_at;
                        recovery_wait_us = recovery_backoff_us;
                        continue;
                    }
                    if (service && rejected) {
#ifdef F15_REV_BAND_RECOVERY
                        rev_recovery_since = replied_at;
#endif
                        updated = replied_at;
                        recovery_wait_us = recovery_delay_us;
                        continue;
                    }
                    goto done;
                }
                if (write_hidden) {
                    struct hud_call swap = { HUD_SWITCH_VISIBILITY, 4, { 0, (u8)visible, 0, (u8)target } };
                    char message[96];
                    if (f15_hud_status(service) != SV_READY)
                        goto done;
                    op = hud_send(&swap, 1000, 0, 0);
                    if (op != HUD_OP_RESULTACK) {
                        svc_event("HUD Plus: bitmap swap unconfirmed; rebuilding the HUD frame");
                        goto done;
                    }
                    snprintf(message, sizeof message, "HUD Plus C05 refresh recovered by swapping handle %u to %u",
                             (unsigned)visible, (unsigned)target);
                    svc_event(message);
#ifdef F15_REV_BAND_RECOVERY
                    if (restore_rev) {
                        service->rev_suspended = 0;
                        svc_event("HUD Plus restored live Rev band RPM artwork");
                    }
#endif
                    visible = target;
                    recovery_wait_us = 0;
                    updated = now_us();
                }
                rpm = next_rpm;
                gear = next_gear;
                mode = next_mode;
                night = next_night;
                minimal = next_minimal;
                rpm_max = next_rpm_max;
                shift_light_stage = next_light_stage;
                if (next_light_stage > highest_light_stage)
                    highest_light_stage = next_light_stage;
            }
        }
        usleep(in_place ? 15000 : sport ? 50000 : 100000);
    }
    result = SV_STOP;
done:
    if (f15_hud_status(service) != SV_READY)
        result = f15_hud_status(service);
    else if (result != SV_STOP && result != SV_REV_REBUILD)
        result = SV_FAIL;
    if (touched && service) {
        if (frame_visible && result == SV_ROUTE) {
            struct hud_call hide;
            /* Hide the selected junction bitmap and let CarPlay control the navigation frame. */
            hud_vis(&hide, visible, 0);
            op = hud_send(&hide, 1000, 0, 0);
            OUTF("HUD Plus bitmap %u hidden for CarPlay: result %d\n", (unsigned)visible, op);
        } else if (!g_foreign && result != SV_AA && frame_visible) {
            if (result == SV_NAV) {
                static const struct hud_call release = { HUD_SWITCH_VISIBILITY, 4, { 0, 3, 0, 1 } };
                op = hud_send(&release, 1000, 0, 0);
                OUTF("HUD Plus frame 3 to frame 1: result %d\n", op);
            } else {
                static const struct hud_call frame_off = { HUD_SET_VISIBILITY, 3, { 0, 1, 0 } };
                op = hud_send(&cleanup[0], 1000, 0, 0);
                OUTF("HUD Plus frame 3 hidden: result %d\n", op);
                if (!g_foreign && (result == SV_AA_PENDING || result == SV_AA_SESSION)) {
                    op = hud_send(&frame_off, 1000, 0, 0);
                    OUTF("HUD Plus released navigation frame: result %d\n", op);
                }
            }
        }
    } else if (touched && !g_foreign && !route_active()) {
        for (i = 0; i < sizeof cleanup / sizeof cleanup[0]; i++) {
            op = hud_send(&cleanup[i], 1000, 0, 0);
            OUTF("F15 cleanup %03x handle %u: result %d\n", cleanup[i].fkt, cleanup[i].p[1], op);
            if (op != HUD_OP_RESULTACK)
                result = SV_FAIL;
        }
    } else if (!service) {
        out("F15 test yielded to active guidance or another HUD client\n");
    }
    if (service && frame_visible && !minimal_preview) {
        char summary[128];
        snprintf(summary, sizeof summary, "F15 shift light: peak RPM %d, shift point at peak %d, highest acknowledged stage %d",
                 peak_rpm, shift_at_peak, highest_light_stage);
        svc_event(summary);
    }
    return result;
}

#if defined(F30_HUD_LAYOUT_PREVIEW) || defined(F30_HUD_PLUS_WORKER)
static int f30_prepare_wide(const struct svc_cfg *service, int *touched)
{
    static const struct hud_call setup[] = {
        { HUD_SET_VISIBILITY, 3, { 0, 1, 0 } },
        { HUD_SET_VISIBILITY, 3, { 0, 20, 0 } },
        { HUD_REMOVE_ALL, 2, { 0, 19 } },
        { HUD_SET_VISIBILITY, 3, { 0, 16, 1 } },
        { HUD_SET_VISIBILITY, 3, { 0, 19, 1 } }
    };
    u32 w = 0, h = 0, i;
    int status = f15_hud_status(service);
    if (status != SV_READY)
        return status;
    g_hud_max = 20;
    if (!hud_measure(16, &w, &h) || w != 250 || h != 116 ||
        !hud_measure(19, &w, &h) || w != 250 || h != 116) {
        out("F30 preview or service requires 250 x 116 on frame 16 and picture 19\n");
        return SV_FAIL;
    }
    g_bmp_rle16 = 1;
    g_bmp_hdr[0] = 0x83;
    g_bmp_hdr[1] = g_bmp_hdr[2] = 1;
    g_bmp_hdr[3] = 0;
    g_bmp_seg = 438;
    g_bmp_tx = 0;
    g_bmp_nowait = 1;
    g_bmp_gap = 20;
    for (i = 0; i < sizeof setup / sizeof setup[0]; i++) {
        status = f15_hud_status(service);
        if (status != SV_READY)
            return status;
        *touched = 1;
        if (hud_send(&setup[i], 1000, 0, 0) != HUD_OP_RESULTACK)
            return SV_FAIL;
    }
    return SV_READY;
}

static void f30_hide_picture(u16 frame, u16 picture)
{
    struct hud_call c;
    if (g_foreign || route_active())
        return;
    hud_vis(&c, frame, 0);
    hud_send(&c, 1000, 0, 0);
    hud_vis(&c, picture, 0);
    hud_send(&c, 1000, 0, 0);
    hud_remove_all(&c, picture);
    hud_send(&c, 1000, 0, 0);
}

static void f30_hide_wide_pair(void)
{
    struct hud_call c;
    f30_hide_picture(16, 19);
    if (g_foreign || route_active())
        return;
    hud_vis(&c, 20, 0);
    hud_send(&c, 1000, 0, 0);
    hud_remove_all(&c, 20);
    hud_send(&c, 1000, 0, 0);
}

#ifdef F30_HUD_PLUS_WORKER
static void f30_release_wide(int status, const struct svc_cfg *service)
{
    if (status == SV_AA_PENDING) {
        struct hud_call c;
        /* Android Auto may claim the HUD between visibility calls. */
        if (g_foreign || route_active() || f15_hud_status(service) != SV_AA_PENDING)
            return;
        hud_vis(&c, 16, 0);
        OUTF("HUD Plus F30 overlay hidden for Android Auto: result %d\n", hud_send(&c, 1000, 0, 0));
        if (g_foreign || route_active() || f15_hud_status(service) != SV_AA_PENDING)
            return;
        hud_vis(&c, 1, 0);
        OUTF("HUD Plus F30 navigation frame released for Android Auto: result %d\n", hud_send(&c, 1000, 0, 0));
    } else if (status == SV_ROUTE) {
        struct hud_call c;
        /* Leave the navigation frame and picture contents to the route owner. */
        hud_vis(&c, 16, 0);
        OUTF("HUD Plus frame 16 hidden for CarPlay: result %d\n", hud_send(&c, 1000, 0, 0));
    } else if (status != SV_AA && status != SV_FOREIGN) {
        f30_hide_wide_pair();
    }
}
#endif

static int f30_upload_composite(const struct bmp *background, u32 *bytes)
{
    int op;
    mh_f30_crop_composite(&g_bmp, background, &g_bmp2, &g_bmp_x, &g_bmp_y);
    op = hud_bitmap(20, &g_bmp2, 1000, bytes);
    g_bmp_x = g_bmp_y = 0;
    return op;
}

static int f30_upload_background(const struct bmp *background, u32 *bytes)
{
    int op;
    if (!bmp_crop(background, &g_bmp2, &g_bmp_x, &g_bmp_y))
        return -4;
    op = hud_bitmap(19, &g_bmp2, 1000, bytes);
    g_bmp_x = g_bmp_y = 0;
    return op;
}
#endif

#ifdef F30_HUD_PLUS_WORKER
static int run_f30_rev_overlay(struct svc_cfg *service)
{
    static struct bmp background;
    struct hud_call call;
    const u32 rpm_interval = 150000u, shift_interval = 90000u, retry_interval = 300000u;
    u32 w = 0, h = 0, read_at, sent_at, flash_since;
    int status = f15_hud_status(service), touched = 0, shown = 0, failures = 0;
    int previous_sample = -1, last_rpm = -1, last_stage = 0, last_night = -1, last_rpm_max = 0;
    char last_gear = '-';
    const char *last_mode = "";
    unsigned timed_crops = 0;

    if (status != SV_READY)
        return status;
    if (!hud_measure(20, &w, &h) || w != 250 || h != 116) {
        OUTF("HUD Plus F30: overlay handle 20 measured %u x %u; expected 250 x 116\n", w, h);
        return SV_FAIL;
    }
    status = f30_prepare_wide(service, &touched);
    g_bmp_gap = 4;
    if (status == SV_READY) {
        hud_remove_all(&call, 20);
        if (hud_send(&call, 1000, 0, 0) != HUD_OP_RESULTACK)
            status = SV_FAIL;
    }
    read_at = sent_at = flash_since = now_us();
    while (status == SV_READY) {
        const u32 now = now_us();
        int rpm, rpm_max, stage, redraw_background;
        char gear;
        const char *mode;

        g_alive_us = now;
        if (now - read_at >= 100000u) {
            svc_read(service);
            read_at = now;
        }
        status = f15_hud_status(service);
        if (status != SV_READY)
            break;
        if (service->minimal) {
            status = SV_F30_STYLE_CHANGED;
            break;
        }
        rpm = f15_sport_rpm(50);
        rpm_max = service->rev_max;
        gear = f15_sport_gear(&service->car);
        mode = f15_sport_mode(&service->car);
        if (rpm < service->rpm || previous_sample < service->rpm)
            flash_since = now;
        previous_sample = rpm;
        stage = service->shift_indicator ? f15_shift_light_stage(rpm, service->rpm, now - flash_since) : 0;
        redraw_background = last_gear != gear || !streq(last_mode, mode) || last_night != service->night || last_rpm_max != rpm_max;
        if ((failures && now - sent_at >= retry_interval) ||
            (!failures && (!shown || redraw_background ||
             (last_stage != stage && now - sent_at >= shift_interval) ||
             (last_rpm != rpm && now - sent_at >= rpm_interval)))) {
            u32 started, bytes = 0;
            int op;

            if (redraw_background) {
                status = f15_hud_status(service);
                if (status != SV_READY)
                    break;
                mh_f30_frame(&background, 0, gear, mode, service->night, 0, 0, rpm_max);
                started = now_us();
                op = f30_upload_background(&background, &bytes);
                if (op != HUD_OP_RESULTACK) {
                    f15_bitmap_failure("F30 overlay background", op, bytes, (now_us() - started) / 1000u,
                                       rpm, gear, g_f15_gear_raw, service->car.v[2], last_rpm, last_gear);
                    status = SV_FAIL;
                    break;
                }
                last_gear = gear;
                last_mode = mode;
                last_night = service->night;
                last_rpm_max = rpm_max;
                OUTF("HUD Plus F30 cropped background on 19, gear %c, mode '%s', %u bytes\n", gear, mode, bytes);
            }
            status = f15_hud_status(service);
            if (status != SV_READY)
                break;
            mh_f30_frame(&g_bmp, rpm, gear, mode, service->night, 0, stage, rpm_max);
            started = now_us();
            op = f30_upload_composite(&background, &bytes);
            sent_at = now_us();
            if (op != HUD_OP_RESULTACK) {
                f15_bitmap_failure("F30 cropped overlay", op, bytes, (sent_at - started) / 1000u,
                                   rpm, gear, g_f15_gear_raw, service->car.v[2], last_rpm, last_gear);
                if (++failures >= 3) {
                    svc_event("HUD Plus F30: three overlay attempts failed; rebuilding frame 16");
                    status = SV_FAIL;
                    break;
                }
            } else {
                if (!shown) {
                    status = f15_hud_status(service);
                    if (status != SV_READY)
                        break;
                    hud_vis(&call, 20, 1);
                    if (hud_send(&call, 1000, 0, 0) != HUD_OP_RESULTACK) {
                        status = SV_FAIL;
                        break;
                    }
                    shown = 1;
                    svc_event("HUD Plus F30 live Rev band: background 19, cropped overlay 20");
                }
                if (timed_crops < 12 || last_stage != stage || failures)
                    OUTF("HUD Plus F30 overlay at %d RPM, stage %d -> %d: %u bytes, %u ms\n",
                         rpm, last_stage, stage, bytes, (sent_at - started) / 1000u);
                timed_crops++;
                sent_at = started;
                last_rpm = rpm;
                last_stage = stage;
                failures = 0;
            }
        }
        usleep(20000);
    }
    if (touched)
        f30_release_wide(status, service);
    return status;
}

static int run_f30_minimal(struct svc_cfg *service)
{
    const u32 retry_interval = 300000u;
    struct hud_call call;
    u32 w = 0, h = 0;
    u16 visible = 19;
    int touched = 0, status = f15_hud_status(service);
    int shown = 0, failures = 0;
    unsigned timed_swaps = 0, camera_revision = ~0u, style_revision=~0u;
    int last_style_rpm=-999;
    int last_night = -1;
    char last_gear = '-';
    const char *last_mode = "";
    u32 read_at = now_us(), sent_at = read_at;

    if (status != SV_READY)
        return status;
    if (!hud_measure(20, &w, &h) || w != 250 || h != 116) {
        OUTF("HUD Plus F30: handle 20 measured %u x %u; expected 250 x 116\n", w, h);
        return SV_FAIL;
    }
    status = f30_prepare_wide(service, &touched);
    /* Keep the display swap synchronized while reducing idle time between RLE segments. */
    g_bmp_gap = 4;
    while (status == SV_READY) {
        const u32 now = now_us();
        int controls_changed,style_rpm;
        char gear;
        const char *mode;

        g_alive_us = now;
        if (now - read_at >= 100000u) {
            svc_read(service);
            read_at = now;
        }
        status = f15_hud_status(service);
        if (status != SV_READY)
            break;
        if (!service->minimal) {
            status = SV_F30_STYLE_CHANGED;
            break;
        }
        gear = f15_sport_gear(&service->car);
        mode = f15_sport_mode(&service->car);
        style_rpm=f15_sport_rpm(50);
        controls_changed = camera_revision!=deck_alert_revision || style_revision!=deck_style_revision || (deck_style_custom()&&style_rpm!=last_style_rpm&&now-sent_at>=150000u) || last_gear != gear || !streq(last_mode, mode) || last_night != service->night;
        if (failures ? now - sent_at >= retry_interval : !shown || controls_changed) {
            const u16 target = shown ? (visible == 19 ? 20 : 19) : visible;
            u32 bytes = 0, started, clear_us = 0;
            int op;
            mh_f30_frame(&g_bmp, -1, gear, mode, service->night, 1, 0, SLP_REV_MAX_DEFAULT);
            deck_style_draw(&g_bmp,style_rpm,gear,mode,service->rpm,service->rev_max);
            deck_alert_draw(&g_bmp);
            status = f15_hud_status(service);
            if (status != SV_READY)
                break;
            if (shown || failures) {
                const u32 clear_started = now_us();
                hud_remove_all(&call, target);
                op = hud_send(&call, 1000, 0, 0);
                clear_us = now_us() - clear_started;
                if (op != HUD_OP_RESULTACK) {
                    OUTF("HUD Plus F30: buffer %u clear failed, result %d\n", target, op);
                    sent_at = now_us();
                    if (++failures >= 3) {
                        svc_event("HUD Plus F30: repeated bitmap clear failures; rebuilding frame 16");
                        status = SV_FAIL;
                        break;
                    }
                    continue;
                }
            }
            status = f15_hud_status(service);
            if (status != SV_READY)
                break;
            started = now_us();
            op = hud_bitmap(target, &g_bmp, 1000, &bytes);
            sent_at = now_us();
            if (op != HUD_OP_RESULTACK) {
                f15_bitmap_failure("F30 Minimal", op, bytes, (sent_at - started) / 1000u,
                                   -1, gear, g_f15_gear_raw, service->car.v[2], -1, last_gear);
                if (++failures == 3) {
                    svc_event("HUD Plus F30: three bitmap attempts failed; rebuilding frame 16");
                    status = SV_FAIL;
                    break;
                }
            } else {
                if (shown) {
                    u32 swap_started, swap_done;
                    status = f15_hud_status(service);
                    if (status != SV_READY)
                        break;
                    hud_switch(&call, visible, target);
                    swap_started = now_us();
                    op = hud_send(&call, 1000, 0, 0);
                    swap_done = now_us();
                    if (op != HUD_OP_RESULTACK) {
                        svc_event("HUD Plus F30: bitmap swap unconfirmed; rebuilding frame 16");
                        status = SV_FAIL;
                        break;
                    }
                    if (controls_changed || failures)
                        OUTF("HUD Plus F30 swap %u -> %u, gear %c, mode '%s'\n", visible, target, gear, mode);
                    if (timed_swaps < 16) {
                        OUTF("HUD Plus F30 Minimal timing %u -> %u: %u bytes, clear %u ms, upload %u ms, swap %u ms\n",
                             visible, target, bytes, clear_us / 1000u,
                             (sent_at - started) / 1000u, (swap_done - swap_started) / 1000u);
                        timed_swaps++;
                    }
                    visible = target;
                }
                if (!shown || failures)
                    svc_event("HUD Plus F30 double-buffered Minimal on handles 19/20");
                shown = 1;
                failures = 0;
                last_mode = mode;
                last_gear = gear;
                last_night = service->night;
                camera_revision=deck_alert_revision;style_revision=deck_style_revision;last_style_rpm=style_rpm;
            }
        }
        usleep(20000);
    }
    if (touched)
        f30_release_wide(status, service);
    return status;
}
#endif

#ifdef F30_HUD_LAYOUT_PREVIEW
static int f30_preview_hold(u32 seconds)
{
    const u32 start = now_us();
    while ((g_alive_us = now_us()) - start < seconds * 1000000u) {
        if (f15_hud_status(0) != SV_READY)
            return 0;
        usleep(50000);
    }
    return 1;
}

static void run_f30_swap_preview(void)
{
    struct svc_cfg cfg;
    struct hud_call call;
    u32 w = 0, h = 0, start, changed_at, bytes = 0, swaps = 0, live_swaps = 0;
    int touched = 0, op, most_mode, cds_mode;
    u16 visible = 19;
    const char *shown_mode, *observed_mode;

    svc_read(&cfg);
    cfg.on = 1;
    if (cfg.car.v[6] > 0 || f15_hud_status(&cfg) != SV_READY)
        return;
    if (!hud_measure(20, &w, &h) || w != 250 || h != 116) {
        OUTF("F30 swap preview skipped: handle 20 measured %u x %u\n", w, h);
        return;
    }
    if (f30_prepare_wide(&cfg, &touched) != SV_READY)
        goto done;
    most_mode = g_f15_mode_raw;
    cds_mode = cfg.car.v[0];
    observed_mode = f15_drive_mode_label(cds_mode > 0 ? cds_mode : most_mode);
    shown_mode = observed_mode;
    if (!*shown_mode)
        shown_mode = "COMFORT";
    mh_f30_frame(&g_bmp, 4200, 'P', shown_mode, cfg.night, 0, 0, cfg.rev_max);
    op = hud_bitmap(visible, &g_bmp, 3000, &bytes);
    OUTF("F30 swap baseline: handle 19, %s, %u bytes, result %d\n", shown_mode, bytes, op);
    if (op != HUD_OP_RESULTACK)
        goto done;
    out("F30 swap preview ready for 55 seconds: switch driving modes while parked\n");
    OUTF("F30 swap mode input: CDS %d, MOST %d\n", cds_mode, most_mode);
    start = changed_at = now_us();
    while ((g_alive_us = now_us()) - start < 55000000u) {
        const u16 hidden = visible == 19 ? 20 : 19;
        const char *mode, *source = "live";
        int preview_rpm = 4200;
        svc_read(&cfg);
        cfg.on = 1;
        if (cfg.car.v[6] > 0 || f15_hud_status(&cfg) != SV_READY)
            break;
        if (most_mode != g_f15_mode_raw || cds_mode != cfg.car.v[0]) {
            most_mode = g_f15_mode_raw;
            cds_mode = cfg.car.v[0];
            OUTF("F30 swap mode input: CDS %d, MOST %d\n", cds_mode, most_mode);
        }
        mode = f15_drive_mode_label(cds_mode > 0 ? cds_mode : most_mode);
        if (*mode && !streq(mode, observed_mode)) {
            observed_mode = mode;
            changed_at = g_alive_us;
        } else if (!live_swaps && g_alive_us - changed_at >= 10000000u) {
            mode = streq(shown_mode, "SPORT") ? "COMFORT" : "SPORT";
            preview_rpm = streq(mode, "SPORT") ? 5200 : 4200;
            changed_at = g_alive_us;
            source = "simulated";
        } else {
            mode = shown_mode;
        }
        if (*mode && !streq(mode, shown_mode)) {
            hud_remove_all(&call, hidden);
            op = hud_send(&call, 1000, 0, 0);
            if (op != HUD_OP_RESULTACK) {
                OUTF("F30 hidden clear on %u refused: result %d\n", hidden, op);
                break;
            }
            mh_f30_frame(&g_bmp, preview_rpm, 'P', mode, cfg.night, 0, 0, cfg.rev_max);
            if (f15_hud_status(&cfg) != SV_READY)
                break;
            op = hud_bitmap(hidden, &g_bmp, 3000, &bytes);
            OUTF("F30 hidden upload: handle %u, %s, %u bytes, result %d, error %04x\n",
                 hidden, mode, bytes, op, op == HUD_OP_RESULTACK ? 0 : bmp_err());
            if (op != HUD_OP_RESULTACK || f15_hud_status(&cfg) != SV_READY)
                break;
            hud_switch(&call, visible, hidden);
            op = hud_send(&call, 1000, 0, 0);
            OUTF("F30 swap %u -> %u, %s (%s): result %d\n", visible, hidden, mode, source, op);
            if (op != HUD_OP_RESULTACK)
                break;
            visible = hidden;
            shown_mode = mode;
            swaps++;
            if (streq(source, "live"))
                live_swaps++;
        }
        usleep(100000);
    }
done:
    if (touched && f15_hud_status(&cfg) != SV_AA)
        f30_hide_wide_pair();
    OUTF("F30 swap preview finished: %u acknowledged swaps, %u from live mode changes\n", swaps, live_swaps);
}

static int f30_preview_overlay_bitmap(int rpm, int stage, int clear_between, u32 *bytes)
{
    static struct bmp cropped;
    static struct bmp background;
    struct hud_call c;
    int x = 0, y = 0, op;

    if (!clear_between) {
        if (!background.w)
            mh_f30_frame(&background, 0, '3', "SPORT", 0, 0, 0, SLP_REV_MAX_DEFAULT);
        mh_f30_frame(&g_bmp, rpm, '3', "SPORT", 0, 0, stage, SLP_REV_MAX_DEFAULT);
        return f30_upload_composite(&background, bytes);
    }
    mh_f30_overlay_bitmap(&g_bmp, rpm, stage);
    if (!bmp_crop(&g_bmp, &cropped, &x, &y))
        return -4;
    hud_remove_all(&c, 20);
    op = hud_send(&c, 1000, 0, 0);
    if (op != HUD_OP_RESULTACK)
        return op;
    if (f15_hud_status(0) != SV_READY)
        return -3;
    g_bmp_x = x;
    g_bmp_y = y;
    op = hud_bitmap(20, &cropped, 3000, bytes);
    g_bmp_x = g_bmp_y = 0;
    return op;
}

static int f30_preview_overlay_vectors(int rpm, int stage, int reset, int *item)
{
    struct hud_call c;
    int xy[16], count, op;

    if (reset) {
        hud_remove_all(&c, 20);
        if (hud_send(&c, 0, 0, 0) < 0)
            return -3;
        *item = 0;
        hud_fill(&c, 20, 6);
        if (hud_send(&c, 0, 0, 0) < 0)
            return -3;
    }
    count = mh_f30_overlay_polygon(rpm, xy);
    if (!count)
        return -4;
    hud_poly(&c, 20, (u16)(*item)++, xy, count);
    op = hud_send(&c, 800, 0, 0);
    if (op != HUD_OP_RESULTACK || !stage || !reset)
        return op;

    hud_fill(&c, 20, 8);
    if (hud_send(&c, 0, 0, 0) < 0)
        return -3;
    if (stage == 4) {
        hud_rect(&c, 20, (u16)(*item)++, 124, 29, 172, 35);
    } else {
        const int gap = 20 - stage * 4;
        hud_two_bars(&c, 20, (u16)(*item)++, 124, 148 - gap, 148 + gap, 172, 29, 35);
    }
    return hud_send(&c, 800, 0, 0);
}

static void run_f30_overlay_preview(int bitmap_overlay, int clear_between)
{
    static const struct { int rpm, stage; } sweep[] = {
        { 1200, 0 }, { 1900, 0 }, { 2700, 0 }, { 3500, 0 }, { 4300, 0 }, { 5100, 0 },
        { 5650, 1 }, { 6050, 2 }, { 6350, 3 }, { 6650, 4 }, { 6650, 3 }, { 6650, 4 },
        { 4400, 0 }, { 2700, 0 }, { 1200, 0 }
    };
    struct svc_cfg cfg;
    struct hud_call c;
    u32 w = 0, h = 0, bytes = 0, pass, i, sent = 0, refused = 0;
    u32 fastest = 0xffffffffu, slowest = 0, total = 0;
    int touched = 0, op, old_rpm = 0, old_stage = 0, item = 0;

    svc_read(&cfg);
    cfg.on = 1;
    if (cfg.car.v[6] > 0 || f15_hud_status(&cfg) != SV_READY)
        return;
    if (!hud_measure(20, &w, &h) || w != 250 || h != 116) {
        OUTF("F30 overlay preview skipped: handle 20 measured %u x %u\n", w, h);
        return;
    }
    if (f30_prepare_wide(&cfg, &touched) != SV_READY)
        goto done;
    mh_f30_frame(&g_bmp, 0, '3', "SPORT", 0, 0, 0, SLP_REV_MAX_DEFAULT);
    op = hud_bitmap(19, &g_bmp, 3000, &bytes);
    OUTF("F30 overlay background: handle 19, gear 3, SPORT, %u bytes, result %d\n", bytes, op);
    if (op != HUD_OP_RESULTACK || !f30_preview_hold(3))
        goto done;
    hud_remove_all(&c, 20);
    if (hud_send(&c, 1000, 0, 0) != HUD_OP_RESULTACK)
        goto done;
    if (!bitmap_overlay) {
        hud_line_width(&c, 20, 0);
        if (hud_send(&c, 1000, 0, 0) != HUD_OP_RESULTACK)
            goto done;
    }
    hud_vis(&c, 20, 1);
    op = hud_send(&c, 1000, 0, 0);
    OUTF("F30 overlay: show handle 20 alongside 19, result %d\n", op);
    if (op != HUD_OP_RESULTACK)
        goto done;

    for (pass = 0; pass < (clear_between ? 4u : 2u); pass++) {
        for (i = 0; i < sizeof sweep / sizeof sweep[0]; i++) {
            const int rpm = sweep[i].rpm, stage = sweep[i].stage;
            const int reset = !item || rpm < old_rpm || stage != old_stage;
            u32 started, elapsed, overlay_bytes = 0;

            svc_read(&cfg);
            cfg.on = 1;
            if (cfg.car.v[6] > 0 || f15_hud_status(&cfg) != SV_READY)
                goto done;
            started = now_us();
            op = bitmap_overlay ? f30_preview_overlay_bitmap(rpm, stage, clear_between, &overlay_bytes) :
                                  f30_preview_overlay_vectors(rpm, stage, reset, &item);
            if (op != HUD_OP_RESULTACK) {
                refused++;
                OUTF("F30 %s overlay RPM %d, shift stage %d: rejected or unacknowledged, result %d\n",
                     bitmap_overlay ? "cropped bitmap" : "vector", rpm, stage, op);
                goto done;
            }
            elapsed = (now_us() - started) / 1000u;
            if (elapsed < fastest)
                fastest = elapsed;
            if (elapsed > slowest)
                slowest = elapsed;
            total += elapsed;
            sent++;
            OUTF("F30 overlay RPM %d, shift stage %d, %s: %u ms through acknowledgement, %u bitmap bytes\n",
                 rpm, stage, bitmap_overlay ? (clear_between ? "cropped bitmap" : "composited crop without clear") :
                 (reset ? "clear and draw 20" : "draw 20"), elapsed, overlay_bytes);
            old_rpm = rpm;
            old_stage = stage;
            if (!svc_sleep(180))
                goto done;
        }
    }
done:
    if (touched && f15_hud_status(&cfg) != SV_AA)
        f30_hide_wide_pair();
    OUTF("F30 overlay preview finished: %u updates, %u unacknowledged, %u/%u/%u ms min/mean/max\n",
         sent, refused, sent ? fastest : 0, sent ? total / sent : 0, slowest);
}

static void run_f30_background_preview(void)
{
    static struct bmp background;
    static const struct { char gear; const char *mode; } phases[] = {
        { 'P', "COMFORT" }, { '3', "SPORT" }, { 'N', "ECO PRO" }, { 'P', "COMFORT" }
    };
    struct svc_cfg cfg;
    struct hud_call call;
    u32 w = 0, h = 0, i, bytes = 0;
    int touched = 0, op;

    svc_read(&cfg);
    cfg.on = 1;
    if (cfg.car.v[6] > 0 || f15_hud_status(&cfg) != SV_READY)
        return;
    if (!hud_measure(20, &w, &h) || w != 250 || h != 116)
        return;
    if (f30_prepare_wide(&cfg, &touched) != SV_READY)
        goto done;
    hud_remove_all(&call, 20);
    if (hud_send(&call, 1000, 0, 0) != HUD_OP_RESULTACK)
        goto done;
    for (i = 0; i < sizeof phases / sizeof phases[0]; i++) {
        if (f15_hud_status(&cfg) != SV_READY)
            break;
        mh_f30_frame(&background, 0, phases[i].gear, phases[i].mode, 0, 0, 0, SLP_REV_MAX_DEFAULT);
        op = f30_upload_background(&background, &bytes);
        OUTF("F30 no-clear background on 19: gear %c, %s, %u bytes, result %d\n",
             phases[i].gear, phases[i].mode, bytes, op);
        if (op != HUD_OP_RESULTACK)
            break;
        if (i == 0) {
            mh_f30_frame(&g_bmp, 4200, phases[i].gear, phases[i].mode, 0, 0, 0, SLP_REV_MAX_DEFAULT);
            op = f30_upload_composite(&background, &bytes);
            if (op != HUD_OP_RESULTACK)
                break;
            hud_vis(&call, 20, 1);
            if (hud_send(&call, 1000, 0, 0) != HUD_OP_RESULTACK)
                break;
        }
        if (!f30_preview_hold(5))
            break;
        svc_read(&cfg);
        cfg.on = 1;
        if (cfg.car.v[6] > 0)
            break;
    }
done:
    g_bmp_x = g_bmp_y = 0;
    if (touched && f15_hud_status(&cfg) != SV_AA)
        f30_hide_wide_pair();
    OUTF("F30 no-clear background preview finished\n");
}

static void run_f30_preview(u8 white, u8 orange)
{
    struct hud_call clear;
    static struct sp_hud compact;
    u32 w = 0, h = 0, bytes = 0;
    int layout, op, touched = 0;

    if (f30_prepare_wide(0, &touched) == SV_READY) {
        for (layout = 0; layout < 2 && f15_hud_status(0) == SV_READY; layout++) {
            if (layout) {
                hud_remove_all(&clear, 19);
                if (hud_send(&clear, 1000, 0, 0) != HUD_OP_RESULTACK)
                    break;
            }
            mh_f30_wide_preview(&g_bmp, layout);
            op = hud_bitmap(19, &g_bmp, 3000, &bytes);
            OUTF("F30 phase %d: wide %s, handle 19, 250 x 116, %u bytes, result %d, error %04x\n",
                 layout + 1, layout ? "Minimal" : "Rev band", bytes, op,
                 op == HUD_OP_RESULTACK ? 0 : bmp_err());
            if (op == HUD_OP_RESULTACK && !f30_preview_hold(14))
                break;
        }
    }
    if (touched)
        f30_hide_picture(16, 19);
    if (f15_hud_status(0) != SV_READY)
        return;
    w = h = 0;
    if (!hud_measure(5, &w, &h) || w != 126 || h != 77) {
        OUTF("F30 compact preview skipped: handle 5 measured %u x %u\n", w, h);
        return;
    }
    if (f15_hud_status(0) != SV_READY)
        return;
    if (clear_hud() != 0)
        return;
    sp_layout(6);
    sp_init(&compact, 0, 0, 126, 77, white, orange, 7);
    sp_full(&compact, 5, 4200, '3', "SPORT");
    hud_switch(&compact.c[compact.n++], 6, 5);
    hud_vis(&compact.c[compact.n++], 1, 1);
    op = hud_seq(compact.c, compact.n, "F30 compact Rev band");
    OUTF("F30 phase 3: compact Rev band, handle 5, 126 x 77, sequence result %d\n", op);
    if (op == 0)
        f30_preview_hold(14);
    f30_hide_picture(1, 5);
    out("F30 preview finished\n");
}
#endif

/* SL_MODE=sport: the sport HUD by hand (SSH), as long as SL_SECONDS or until Enter / Ctrl-C */
static int run_sport(int factory_bitmap)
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
                out("hudplus: SP_BUFS must be two different surfaces 5..64, e.g. 16,19\n");
                return 2;
            }
            g_bufs_env = 1;
            g_buf_a = (u16)(a < c ? a : c); /* hud_call_ok wants the lower one as A */
            g_buf_b = (u16)(a < c ? c : a);
            g_hud_max = g_buf_b > g_frame2 ? g_buf_b : g_frame2;
            OUTF("hudplus: drawing into surfaces %u and %u instead of 5 and 6, frame %u shown\n", g_buf_a, g_buf_b,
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
    OUTF("hudplus: sport HUD, %s, veh 05.00 at 0x%04x\n", g_night == 1 ? "night" : g_night == 0 ? "day" : "day/night unknown",
         g_veh);
    if (!hud_is_free("sport HUD")) {
        if (g_foreign)
            print_foreign();
        dsi_stop();
        return 1;
    }
#ifdef F30_HUD_LAYOUT_PREVIEW
    if (env_num("SP_F30_PREVIEW", 0, 0, 6)) {
        const u32 preview = env_num("SP_F30_PREVIEW", 0, 0, 6);
        if (preview == 6)
            run_f30_background_preview();
        else if (preview >= 3)
            run_f30_overlay_preview(preview >= 4, preview != 5);
        else if (preview == 2)
            run_f30_swap_preview();
        else
            run_f30_preview((u8)white, (u8)c_day);
        dsi_stop();
        return 0;
    }
#endif
    if (env_num("SP_SCAN", 0, 0, 1)) { /* read-only: ImageGetSize (C04) of handles 1..64 on 82/00 and 82/02 */
        static const u8 insts[2] = { 0x00, 0x02 };
        u32 ii, h, form, i, seen = 0;
        g_scan_on = 1;
        for (ii = 0; ii < 2; ii++) {
            u16 host = dsi_host_of((u16)(0x8200 | insts[ii]));
            OUTF("hudsport: scan 82/%02x: %s (device 0x%04x)\n", insts[ii], host ? "in the registry" : "not in the registry",
                 host);
            if (!host)
                continue;
            for (form = 0; form < 2; form++)
                for (h = 1; h <= 64 && !g_stop; h++) {
                    u8 p[3];
                    p[0] = 0;
                    p[1] = (u8)h;
                    p[2] = 1;
                    dsi_send(host, 0x82, insts[ii], 0xC04, HUD_OP_CALL, p, form ? 3 : 2);
                    g_alive_us = now_us();
                    usleep(40000);
                }
        }
        t = now_us();
        while (now_us() - t < 2000000u && !g_stop) {
            g_alive_us = now_us();
            usleep(50000);
        }
        g_scan_on = 0;
        OUTF("hudsport: %u answers to ImageGetSize\n", g_scan_n);
        for (i = 0; i < g_scan_n && i < SCAN_MAX; i++) {
            const struct scan_ans *a = &g_scan[i];
            if (a->op == HUD_OP_RESULTACK && a->len >= 6) {
                u32 hh = (u32)(a->p[0] << 8 | a->p[1]), off = a->len >= 7 ? 3 : 2;
                u32 w = (u32)(a->p[off] << 8 | a->p[off + 1]), ht = (u32)(a->p[off + 2] << 8 | a->p[off + 3]);
                OUTF("SIZE 82/%02x handle 0x%02x (%u): %u x %u%s\n", a->inst, hh, hh, w, ht, off == 3 ? " (6WB form)" : "");
                seen++;
            } else {
                OUTF("     82/%02x op %x data %02x %02x %02x %02x\n", a->inst, a->op, a->p[0], a->p[1], a->p[2], a->p[3]);
            }
        }
        OUTF("hudsport: scan end, %u sizes\n", seen);
        dsi_stop();
        return 0;
    }
    if (env_num("SP_TYRE", 0, 0, 1)) { /* read-only: 05.00 C02 (4 x u16: tyre pressures?), C09 (4 x u16: temperatures), C10 */
        static const u16 fs[3] = { 0xC02, 0xC09, 0xC10 };
        u32 j, k, i, t;
        if (!g_veh) {
            OUTF("hudsport: no vehicle FBlock 05.00\n");
            dsi_stop();
            return 1;
        }
        for (j = 0; j < 3 && !g_stop; j++) {
            int done = 0;
            g_rdc_n = 0;
            SL_BARRIER();
            g_rdc_on = 1;
            dsi_send(g_veh, 0x05, 0x00, fs[j], 1, 0, 0);
            t = now_us();
            while (now_us() - t < 600000u) {
                g_alive_us = now_us();
                usleep(20000);
            }
            g_rdc_on = 0;
            for (k = 0; k < g_rdc_n && k < 64 && !done; k++) {
                char b[200];
                u32 n = 0;
                if (g_rdc[k].fkt != fs[j])
                    continue;
                done = 1;
                for (i = 0; i < g_rdc[k].len && n + 3 < sizeof b; i++)
                    n += (u32)snprintf(b + n, sizeof b - n, "%02x ", g_rdc[k].p[i]);
                b[n] = 0;
                OUTF("TYRE 05.00 %03x op %x: %s\n", fs[j], g_rdc[k].op, b);
                if (g_rdc[k].len == 8 && g_rdc[k].op == 0xC) {
                    static const char *const w[4] = { "FL", "FR", "RL", "RR" };
                    for (i = 0; i < 4; i++) {
                        u32 v = (u32)(g_rdc[k].p[2 * i] << 8 | g_rdc[k].p[2 * i + 1]);
                        if (v >= 0xFFF0)
                            OUTF("   %s: no value (%04x)\n", w[i], v);
                        else
                            OUTF("   %s: raw %u  (as bar/100: %u.%02u bar; as kPa: %u.%02u bar; raw-40: %d C)\n", w[i], v,
                                 v / 100, v % 100, v / 100, v % 100, (int)v - 40);
                    }
                }
            }
            if (!done)
                OUTF("TYRE 05.00 %03x: no answer\n", fs[j]);
        }
        dsi_stop();
        return 0;
    }
    if (env_num("SP_RDC", 0, 0, 1)) { /* read-only: a Get to each vehicle function 05.00 C00..C3F, every answer printed */
        u32 f, i, k, t;
        if (!g_veh) {
            OUTF("hudsport: no vehicle FBlock 05.00 in the registry\n");
            dsi_stop();
            return 1;
        }
        OUTF("hudsport: RDC hunt: Get 05.00 C00..C3F (compare with My Vehicle -> Vehicle status -> Tyre Pressure Monitor)\n");
        for (f = 0xC00; f <= 0xC3F && !g_stop; f++) {
            if (f == 0xC31)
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
    if (env_num("SP_WATCH", 0, 0, 1)) { /* the sizes of the main surfaces, again and again: what changes while the
                                            music list (or anything else) shows on the HUD; read-only */
        static const u16 hs[] = { 1, 2, 5, 7, 9, 16, 19, 20 };
        u32 secs = env_num("SL_SECONDS", 40, 5, 600), t0 = now_us(), last[8][2], n, k, w, ht;
        for (k = 0; k < 8; k++)
            last[k][0] = last[k][1] = 0xffffffffu;
        OUTF("hudsport: WATCH %u s: open the music list on the HUD (thumb wheel) a few times now\n", secs);
        for (n = 0; !g_stop && now_us() - t0 < secs * 1000000u; n++) {
            for (k = 0; k < sizeof hs / sizeof hs[0] && !g_stop; k++) {
                w = ht = 0;
                if (!hud_measure(hs[k], &w, &ht))
                    w = ht = 0;
                if (w != last[k][0] || ht != last[k][1]) {
                    OUTF("hudsport: %5u ms  handle %2u: %u x %u%s\n", (now_us() - t0) / 1000u, hs[k], w, ht,
                         last[k][0] == 0xffffffffu ? "" : "   <== CHANGED");
                    last[k][0] = w;
                    last[k][1] = ht;
                }
            }
        }
        OUTF("hudsport: WATCH end (%u rounds)\n", n);
        dsi_stop();
        return 0;
    }
    if (env_num("SP_SAY", 0, 0, 1)) { /* SP_SAY=1 SP_SAY_H=2|3|4 SP_SAY_T=text ('_' = space): text zone h shows it */
        struct hud_call c;
        u32 h = env_num("SP_SAY_H", 2, 2, 4), secs = env_num("SL_SECONDS", 20, 2, 600), t0, e0, i;
        const char *t = env_str("SP_SAY_T", "SPORT+_3_6500");
        char tt[SP_TEXT_MAX + 1];
        for (i = 0; t[i] && i < SP_TEXT_MAX; i++)
            tt[i] = t[i] == '_' ? ' ' : t[i];
        tt[i] = 0;
        if (clear_hud() != 0) {
            dsi_stop();
            return 1;
        }
        e0 = g_errors;
        hud_vis(&c, HUD_FRAME, 1);
        hud_send(&c, 0, 0, 0);
        sp_text(&c, (u16)h, tt);
        hud_send(&c, 0, 0, 0);
        hud_vis(&c, (u16)h, 1);
        hud_send(&c, 0, 0, 0);
        OUTF("hudsport: text zone %u shows '%s' for %u s\n", h, tt, secs);
        t0 = now_us();
        while (!g_stop && now_us() - t0 < secs * 1000000u) {
            g_alive_us = now_us();
            usleep(100000);
        }
        OUTF("hudsport: text zone %u: %u refused\n", h, g_errors - e0);
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_POLYPROBE", 0, 0, 1)) {
        /* car 2026-12-04 14:56: the polygon band on 20 was taken (every call answered, ~250 ms) but nothing showed.
           Which surface shows a filled polygon with the bitmap HUD? Five phases of SP_EACH s (8), phase k drawing k
           white bars (so a video tells them apart), 2 s empty between:
           1 bars on 20, the picture on 19   2 bars on 20, 19 hidden   3 as 1 with the panel (1) shown
           4 bars on 19 OVER its picture      5 bars on 5/6 with the panel shown (the old layout's surfaces) */
        static const char *pn[5] = { "20 over picture 19", "20 alone (19 hidden)", "20 + picture 19 + panel 1 shown",
                                     "19 itself, after its picture", "5/6 with panel 1 shown" };
        u32 each = env_num("SP_EACH", 8, 2, 60), t0, bytes = 0;
        int k, i, op;
        struct hud_call c[1];
        g_hud_max = 0x40;
        g_bmp_nowait = 1;
        g_bmp_gap = 0;
        g_bmp_rle16 = 1;
        g_bmp_hdr[0] = 0x83, g_bmp_hdr[1] = 1, g_bmp_hdr[2] = 1, g_bmp_hdr[3] = 0;
        g_bmp_seg = 438;
        g_bmp_tx = 0;
        g_bmp_tgahdr = -1;
        g_bmp_raw = 0;
        g_bmp_geo = 0;
        g_bmp_x = g_bmp_y = 0;
        clear_hud();
        for (k = 1; k <= 5 && !g_stop; k++) {
            u16 h = k <= 3 ? 20 : k == 4 ? 19 : 6, j;
            u16 all[6] = { 5, 6, 19, 20, 16, HUD_FRAME };
            for (j = 0; j < 6; j++) { /* everything off and empty */
                if (all[j] != HUD_FRAME) {
                    hud_remove_all(&c[0], all[j]);
                    hud_send(&c[0], 1000, 0, 0);
                }
                hud_vis(&c[0], all[j], 0);
                hud_send(&c[0], 1000, 0, 0);
            }
            usleep(2000000);
            OUTF("POLY phase %d (%d bars): %s\n", k, k, pn[k - 1]);
            hud_vis(&c[0], HUD_FRAME, k == 3 || k == 5);
            hud_send(&c[0], 1000, 0, 0);
            hud_vis(&c[0], 16, 1);
            hud_send(&c[0], 1000, 0, 0);
            if (k != 2 && k != 5) { /* the static picture on 19 */
                mh_part(&g_bmp, 0, 'P', "TEST", 1);
                op = hud_bitmap_try(19, &g_bmp, 1000, &bytes);
                hud_vis(&c[0], 19, 1);
                hud_send(&c[0], 1000, 0, 0);
                OUTF("POLY phase %d: picture on 19 %s (%u bytes)\n", k, op == HUD_OP_RESULTACK ? "accepted" : "NOT accepted", bytes);
            }
            hud_line_width(&c[0], h, 0);
            op = hud_send(&c[0], 1000, 0, 0);
            OUTF("POLY phase %d: line width on %u: op %x\n", k, h, op);
            hud_fill(&c[0], h, (u8)env_num("SP_LITCOL", 6, 0, 255));
            op = hud_send(&c[0], 1000, 0, 0);
            OUTF("POLY phase %d: fill on %u: op %x\n", k, h, op);
            for (i = 0; i < k; i++) {
                u32 lat = 0;
                if (h == 6)
                    hud_rect(&c[0], h, (u16)i, 10 + 22 * i, 30, 26 + 22 * i, 40);
                else
                    hud_rect(&c[0], h, (u16)(100 + i), 70 + 30 * i, 40, 90 + 30 * i, 52);
                op = hud_send(&c[0], 1000, 0, &lat);
                OUTF("POLY phase %d: bar %d on %u: op %x in %u ms\n", k, i + 1, h, op, lat / 1000u);
            }
            hud_vis(&c[0], h, 1);
            hud_send(&c[0], 1000, 0, 0);
            {
                int d = hud_drawn(h);
                OUTF("POLY phase %d: shown; ImageGetSize on %u after %d ms\n", k, h, d);
            }
            t0 = now_us();
            while (!g_stop && now_us() - t0 < each * 1000000u) {
                g_alive_us = now_us();
                usleep(100000);
            }
        }
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_BARPROBE", 0, 0, 1)) {
        /* 6WA KOMBI 000025A6 (read 2026-12-02 14:5x): HUDTerminal 0x227 (7 bytes: handle, value u32, one more) sets a
           BAR on handles 0x15/0x16 (21/22): fill = value x height / max (redrawn by the cluster at once, a 7-byte call);
           0x229 (18 bytes: max u32 at bytes 8..11) sets the max. Which bar it is on the HUD is not known: this shows
           21 and 22 and moves each from 0 to full and back in 8 s, so it can be seen (and timed: one call each step). */
        u16 hs[2] = { 21, 22 };
        int k, step;
        g_hud_max = 0x40;
        for (k = 0; k < 2 && !g_stop; k++) {
            u8 q[18];
            u32 t0, sent = 0, ok = 0;
            int i;
            for (i = 0; i < 18; i++)
                q[i] = 0;
            q[0] = 0, q[1] = (u8)hs[k], q[2] = 1;
            dsi_send(g_hud, 0x82, 0x00, 0x204, HUD_OP_CALL, q, 3); /* visible */
            usleep(200000);
            q[2] = 0;
            q[8] = 0, q[9] = 0, q[10] = 0x1F, q[11] = 0x40; /* max 8000 */
            dsi_send(g_hud, 0x82, 0x00, 0x229, HUD_OP_CALL, q, 18);
            usleep(200000);
            OUTF("BAR %u: shown, max 8000 sent\n", hs[k]);
            t0 = now_us();
            for (step = 0; step <= 80 && !g_stop; step++) {
                u32 v = (u32)(step <= 40 ? step : 80 - step) * 200u, t = now_us();
                q[2] = (u8)(v >> 24), q[3] = (u8)(v >> 16), q[4] = (u8)(v >> 8), q[5] = (u8)v, q[6] = 0;
                g_call_done = 0;
                g_call_fkt = 0x227;
                SL_BARRIER();
                g_call_wait = 1;
                if (dsi_send(g_hud, 0x82, 0x00, 0x227, HUD_OP_CALL, q, 7) == 0)
                    sent++;
                while (!g_call_done && now_us() - t < 200000u)
                    usleep(2000);
                g_call_wait = 0;
                if (g_call_done && g_call_op == HUD_OP_RESULTACK)
                    ok++;
                else if (g_call_done && step < 3)
                    OUTF("BAR %u: value %u answered op %x (%02x %02x %02x %02x)\n", hs[k], v, g_call_op, g_err_p[0],
                         g_err_p[1], g_err_p[2], g_err_p[3]);
                while (now_us() - t < 100000u)
                    usleep(5000);
            }
            OUTF("BAR %u: %u values sent, %u answered OK, in %u ms\n", hs[k], sent, ok, (now_us() - t0) / 1000u);
            q[0] = 0, q[1] = (u8)hs[k], q[2] = 0;
            dsi_send(g_hud, 0x82, 0x00, 0x204, HUD_OP_CALL, q, 3);
            usleep(1500000);
        }
        dsi_stop();
        return 0;
    }
    if (env_num("SP_BMPREV", 0, 0, 0x40)) { /* the rev screen as one picture, five codings, SP_EACH s each: SP_BMPREV=<h> */
        /* 2026-12-02: st1ng's coding showed the right colours over the whole 250 x 116 but with streaks. Which part is off:
           1 runs n, segments of 200 bytes (st1ng)   2 the same, segments of 438   3 segments of 100
           4 runs with n+1 counts (TGA), 200         5 runs n, one call (no segments). Surfaces 5 and 6 hidden (the notch). */
        /* later (12:5x): all five streaked alike, so neither segments nor counts: the rows. Each row was 10..40 bytes, so
           most rows started off a 4-byte boundary; if the Jade reads rows from aligned words, those rows come out wrong and
           a white picture (all ff) cannot show it - as seen. Now each row padded with zeros to 4, 8, 2, 16 bytes; 5: none. */
        /* 13:0x: st1ng's tool (release-2.0.0 tools/hud_c05.py) sends its segments with transmission type 0 or 4
           ("tx 0|4"), never 1, and the plugin waits 20 ms after each. Ours went with tx 1 (tx 0 had been refused 0c 01
           only for whole pictures above ~2 KB). So: the repo's exact way, by transmission type. */
        /* 2026-12-02 14:06: RLE16 (NBT coding) shows the picture sharp, but black patches in lit cells 5/6 and in
           the gear 3 (photo IMG_5191). Which: the data or something on screen over it? 1 the same picture again,
           2 the content moved 40 px right (patches move with it = data; stay = something drawn over that spot),
           3 the whole 250 x 116 solid red (patches show anything covering), 4 the picture in segments of 438 tx 4,
           5 the picture tx 1 seg 200. All NBT RLE16, 250 wide. */
        static const char *vn[5] = { "1 RLE16 same as before", "2 RLE16 content moved 40 px right",
                                     "3 RLE16 all red 250x116", "4 RLE16 tx 4, seg 438", "5 RLE16 tx 1, seg 200" };
        static const int vseg[5] = { 200, 200, 200, 438, 200 }, vlit[5] = { 0, 0, 0, 0, 0 }, vtga[5] = { 0, 0, 0, 0, 0 },
                         vpad[5] = { 0, 0, 0, 0, 0 }, vtx[5] = { 0, 0, 0, 4, 1 }, vr16[5] = { 1, 1, 1, 1, 1 },
                         vmode[5] = { 0, 1, 2, 0, 0 };
        u16 h = (u16)env_num("SP_BMPREV", 0, 0, 0x40), other = h == 19 ? 20 : 19;
        u32 each = env_num("SP_EACH", 10, 2, 60), w = 0, ht = 0, bytes = 0, t0, k;
        int op;
        struct hud_call c[1];
        bmp_env();
        g_hud_max = 0x40;
        clear_hud();
        if (!hud_measure(h, &w, &ht) || w < 60 || ht < 40 || w > BMP_MAX_W || ht > BMP_MAX_H) {
            OUTF("REV surface %u has no usable size (%u x %u)\n", h, w, ht);
            dsi_stop();
            return 0;
        }
        tv_frame(&g_bmp, (int)env_num("SP_LIT", 6, 0, 10), '3', "SPORT"); /* Tuan Vu style, approved */
        hud_remove_all(&c[0], other);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], other, 0);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], 5, 0);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], 6, 0);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], HUD_FRAME, 1);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], 16, 1);
        hud_send(&c[0], 1000, 0, 0);
        hud_vis(&c[0], h, 1);
        hud_send(&c[0], 1000, 0, 0);
        g_bmp_fmt = BMPF_ABGR32;
        g_bmp_rowsplit = 1;
        g_bmp_flaginv = 0;
        g_bmp_tgahdr = -1;
        g_bmp_raw = 0;
        g_bmp_geo = 0;
        for (k = 0; k < 5 && !g_stop; k++) {
            hud_remove_all(&c[0], h);
            hud_send(&c[0], 1000, 0, 0);
            g_bmp_seg = vseg[k];
            g_bmp_litonly = vlit[k];
            g_bmp_tga = vtga[k];
            g_bmp_rowpad = vpad[k];
            g_bmp_tx = (u32)vtx[k];
            g_bmp_rle16 = vr16[k];
            g_bmp_x = 0;
            t0 = now_us();
            if (vmode[k]) {
                int yy, xx;
                g_bmp2.w = g_bmp.w;
                g_bmp2.h = g_bmp.h;
                for (yy = 0; yy < g_bmp.h; yy++)
                    for (xx = 0; xx < g_bmp.w; xx++)
                        g_bmp2.px[yy * g_bmp.w + xx] = vmode[k] == 2 ? 0xFFFF2020u
                                                       : xx >= 40 ? g_bmp.px[yy * g_bmp.w + xx - 40] : 0;
                op = hud_bitmap_try(h, &g_bmp2, 3000, &bytes);
            } else
                op = hud_bitmap_try(h, &g_bmp, 3000, &bytes);
            g_bmp_x = 0;
            OUTF("REV picture %s: %u bytes in %u ms, %s %04x\n", vn[k], bytes, (now_us() - t0) / 1000u,
                 op == HUD_OP_RESULTACK ? "accepted" : op == -1 ? "no answer" : "refused", op == HUD_OP_RESULTACK ? 0 : bmp_err());
            t0 = now_us();
            while (!g_stop && now_us() - t0 < each * 1000000u) {
                g_alive_us = now_us();
                usleep(50000);
            }
        }
        hud_remove_all(&c[0], h);
        hud_send(&c[0], 1000, 0, 0);
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_BMPCLEAN", 0, 0, 0x40)) { /* one picture at a time on an EMPTY surface: SP_BMPCLEAN=<h> */
        /* 2026-12-02: bmpsport and bmpvar never emptied 19 (clear_hud empties 5/6 only), so every photo after them
           showed all earlier pictures (and old polygons) stacked. Here, before each picture: RemoveAllItems on 19 and
           20, 20 hidden, then one picture of four bands (left|right colours: red|green, blue|white, yellow|cyan,
           white|red), held SP_EACH s, then emptied again and SP_GAP s blank. Forms (SP_VARS digits, default all),
           most likely first by the stacked-replay simulation (sim/decoders.py: the mid-run photo of the rev screen
           fits 16-bit pixels, RGB565 little-endian best; 4-byte pixels would have shown a clean rev screen):
           all with TGA-style counts (N+1): BimmerCode names rle_2 (this car) "Jade", the Fujitsu MB86R0x whose
           RLD unit reads 1NNNNNNN / 0NNNNNNN packets of N+1 pixels; with those counts the stacked replay of the
           car photos fits ARGB1555 LE (TGA's own 16-bit form) best: 0 ARGB1555 LE, 1 ARGB1555 BE, 2 RGB565 LE,
           3 RGB565 BE, 4 24-bit B G R, 5 32-bit B G R A, 6 32-bit A B G R. */
        /* 2026-12-02: the four quadrant pictures all came out mostly white with some green, never as quadrants.
           Now plain pictures that are easy to describe: full red, green, blue, white, then red top half only,
           then red left half only (the rest black). Fujitsu GDC 16 bpp (R[15:11] G[10:6] B[4:0], Jasmine manual table 3-13),
           big-endian, N+1 counts (TGA run length, as PutCP). */
        /* 2026-12-02 (from the cluster's code): type 0x83 with width and height first (SP_BMPHDR=83010100), runs
           ending at each row end. Pictures: red, green, blue, red left | blue right, white top | black bottom (all
           0RRRRRGG GGGBBBBB big-endian), then red in the other 16-bit order (RRRRRGGG GG0BBBBB). */
        /* 2026-12-02 later: the cluster's own icons (000025A8) are runs with bit 7 CLEAR (count+1, one pixel) and
           literals with bit 7 SET, pixels ARGB1555 little-endian with bit 15 = opaque. Plain pictures use runs only. */
        /* later: st1ng's coding (nbtevo-carplay-advanced 2.0 tools/hud_c05.py, found in the cluster firmware in emulation):
           4-byte pixels A B G R, runs 0x80|n of one pixel (n = 2..127, not n+1), literals n (1..127), runs end at row ends,
           the data padded to 8, segments of 200 bytes (SP_SEG=200), format 0x83 on the MINI. Picture 6: five bands red,
           green, blue, white, orange (which byte order is right shows at once). */
        static const u8 fm[6] = { BMPF_ABGR32, BMPF_ABGR32, BMPF_ABGR32, BMPF_ABGR32, BMPF_ABGR32, BMPF_ABGR32 };
        static const short desc[6] = { -1, -1, -1, -1, -1, -1 };
        static const u8 ttype[6] = { 10, 10, 10, 10, 10, 10 };
        static const u8 geo[6] = { 0, 0, 0, 0, 0, 0 };
        static const u32 fill[6] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFF0000FFu, 0xFF000000u, 0xFFFFFFFFu };
        static const char *nm[6] = { "1 all RED", "2 all GREEN", "3 all BLUE", "4 RED left, BLUE right",
                                     "5 WHITE top, nothing bottom", "6 bands R G B W orange" };
        static const u32 L[4] = { 0xFFFF0000u, 0xFF0000FFu, 0xFFFFFF00u, 0xFFFFFFFFu };
        static const u32 R[4] = { 0xFF00FF00u, 0xFFFFFFFFu, 0xFF00FFFFu, 0xFFFF0000u };
        u16 h = (u16)env_num("SP_BMPCLEAN", 0, 0, 0x40), other = h == 19 ? 20 : h == 20 ? 19 : 0;
        u32 each = env_num("SP_EACH", 10, 2, 60), gap = env_num("SP_GAP", 3, 0, 10), w = 0, ht = 0, bytes = 0, t0, k, b;
        const char *vs = getenv("SP_VARS");
        int op;
        struct hud_call c[4];
        bmp_env();
        g_hud_max = 0x40;
        clear_hud();
        if (!hud_measure(h, &w, &ht) || w < 8 || ht < 8 || w > BMP_MAX_W || ht > BMP_MAX_H) {
            OUTF("CLEAN surface %u has no usable size (%u x %u)\n", h, w, ht);
            dsi_stop();
            return 0;
        }
        OUTF("CLEAN surface %u: %u x %u, header %02x%02x%02x%02x tx %u; the other buffer %u hidden and emptied\n", h, w,
             ht, g_bmp_hdr[0], g_bmp_hdr[1], g_bmp_hdr[2], g_bmp_hdr[3], g_bmp_tx, other);
        for (k = 0; k < 6 && !g_stop; k++) {
            int f = (int)k;
            if (vs && *vs) { /* a list of digits 0..3 */
                const char *q = vs;
                u32 i = 0;
                f = -1;
                for (; *q; q++)
                    if (*q >= '0' && *q <= '5' && i++ == k)
                        f = *q - '0';
                if (f < 0)
                    break;
            }
            hud_remove_all(&c[0], h);
            hud_send(&c[0], 1000, 0, 0);
            if (other) {
                hud_remove_all(&c[0], other);
                hud_send(&c[0], 1000, 0, 0);
                hud_vis(&c[0], other, 0);
                hud_send(&c[0], 1000, 0, 0);
            }
            hud_vis(&c[0], HUD_FRAME, 1);
            hud_send(&c[0], 1000, 0, 0);
            if (other) {
                hud_vis(&c[0], 16, 1);
                hud_send(&c[0], 1000, 0, 0);
            }
            hud_vis(&c[0], h, 1);
            hud_send(&c[0], 1000, 0, 0);
            g_bmp_fmt = fm[f];
            g_bmp_tga = 0;
            g_bmp_tgahdr = desc[f];
            g_bmp_tgatype = ttype[f];
            g_bmp_raw = ttype[f] == 2;
            g_bmp_geo = geo[f];
            g_bmp_rowsplit = 1;
            g_bmp_flaginv = 0;
            bmp_init(&g_bmp, (int)w, (int)ht, fill[f]);
            if (f == 3)
                bmp_rect(&g_bmp, 0, 0, (int)(w >> 1), (int)ht, 0xFFFF0000u);
            if (f == 4) {
                bmp_init(&g_bmp, (int)w, (int)ht, 0);
                bmp_rect(&g_bmp, 0, 0, (int)w, (int)(ht >> 1), 0xFFFFFFFFu);
            }
            if (f == 5) {
                static const u32 band[5] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu, 0xFFFFA000u };
                int q;
                int bw = 0;
                while ((bw + 1) * 5 <= (int)w)
                    bw++;
                for (q = 0; q < 5; q++)
                    bmp_rect(&g_bmp, q * bw, 0, q == 4 ? (int)w : (q + 1) * bw, (int)ht, band[q]);
            }
            (void)L; (void)R; (void)b;
            op = hud_bitmap_try(h, &g_bmp, 3000, &bytes);
            OUTF("CLEAN picture %u (%s): %u bytes, %s %04x\n", k + 1, nm[f], bytes,
                 op == HUD_OP_RESULTACK ? "accepted" : op == -1 ? "no answer" : "refused", op == HUD_OP_RESULTACK ? 0 : bmp_err());
            t0 = now_us();
            while (!g_stop && now_us() - t0 < each * 1000000u) {
                g_alive_us = now_us();
                usleep(50000);
            }
            hud_remove_all(&c[0], h);
            hud_send(&c[0], 1000, 0, 0);
            t0 = now_us();
            while (!g_stop && now_us() - t0 < gap * 1000000u) {
                g_alive_us = now_us();
                usleep(50000);
            }
        }
        if (other) {
            hud_remove_all(&c[0], other);
            hud_send(&c[0], 1000, 0, 0);
        }
        g_bmp_tgahdr = -1;
        g_bmp_raw = 0;
        g_bmp_geo = 0;
        out("CLEAN: photo each picture; a clean one is four bands, each split left|right in two colours\n");
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_BMPVAR", 0, 0, 0x40)) { /* picture forms one after another on surface h: SP_BMPVAR=<h> */
        /* 2026-12-02 car: type 03 takes everything and shows streaks for RLE32 and the RLE16 forms (0..9).
           10..15: no packets at all (uncompressed 16-bit, 58000 bytes for 250 x 116, ~3 s each).
           16..19: one colour over the whole surface with the number cut out in black: white RLE32, white RLE16,
           red RLE32, red RLE16 565 -- does even a plain fill come out clean? SP_VARS picks (default 16-19,10-15). */
        static const char *names[22] = { "RLE32 A B G R", "RLE16 ARGB4444 BE", "RLE16 ARGB4444 LE", "RLE16 RGB565 BE",
                                          "RLE16 RGB565 LE", "RLE16 ARGB1555 BE", "RLE16 ARGB1555 LE", "RLE32 A R G B",
                                          "RLE32 R G B A", "RLE32 B G R A", "RAW ARGB4444 BE", "RAW ARGB4444 LE",
                                          "RAW RGB565 BE", "RAW RGB565 LE", "RAW ARGB1555 BE", "RAW ARGB1555 LE",
                                          "WHITE fill RLE32", "WHITE fill RLE16 565", "RED fill RLE32", "RED fill RLE16 565",
                                          "RED|GREEN halves RLE32", "RED|GREEN halves RLE16 565" };
        static const u8 fmts[22] = { BMPF_ABGR32, BMPF_ARGB4444, BMPF_ARGB4444_LE, BMPF_RGB565, BMPF_RGB565_LE,
                                     BMPF_ARGB1555, BMPF_ARGB1555_LE, BMPF_ARGB32, BMPF_RGBA32, BMPF_BGRA32,
                                     BMPF_ARGB4444, BMPF_ARGB4444_LE, BMPF_RGB565, BMPF_RGB565_LE, BMPF_ARGB1555,
                                     BMPF_ARGB1555_LE, BMPF_ABGR32, BMPF_RGB565, BMPF_ABGR32, BMPF_RGB565,
                                     BMPF_ABGR32, BMPF_RGB565 };
        static u8 list[40];
        const char *lst = getenv("SP_VARS");
        u16 h = (u16)env_num("SP_BMPVAR", 0, 0, 0x40);
        u32 each = env_num("SP_EACH", 6, 2, 60), w = 0, ht = 0, bytes = 0, t0, t1, nl = 0, k;
        int op;
        struct hud_call c[2];
        if (!lst || !*lst)
            lst = "16-19,10-15";
        { /* "a-b,c" */
            u32 v = 0, from = 0, got = 0, rng = 0;
            for (;; lst++) {
                if (*lst >= '0' && *lst <= '9') {
                    v = v * 10 + (u32)(*lst - '0');
                    got = 1;
                } else if (*lst == '-' && got) {
                    from = v;
                    rng = 1;
                    v = 0;
                    got = 0;
                } else {
                    if (got) {
                        u32 a0 = rng ? from : v, i;
                        for (i = a0; i <= v && i < 22 && nl < 40; i++)
                            list[nl++] = (u8)i;
                    }
                    v = 0;
                    got = 0;
                    rng = 0;
                    if (!*lst)
                        break;
                }
            }
        }
        bmp_env();
        g_hud_max = 0x40;
        clear_hud();
        if (!hud_measure(h, &w, &ht) || w < 4 || ht < 4 || w > BMP_MAX_W || ht > BMP_MAX_H) {
            OUTF("VAR surface %u has no usable size (%u x %u)\n", h, w, ht);
            dsi_stop();
            return 0;
        }
        hud_vis(&c[0], HUD_FRAME, 1);
        hud_send(&c[0], 1000, 0, 0);
        if (h == 19 || h == 20) {
            hud_vis(&c[0], 16, 1);
            hud_send(&c[0], 1000, 0, 0);
        }
        hud_vis(&c[1], h, 1);
        hud_send(&c[1], 1000, 0, 0);
        OUTF("VAR surface %u: %u x %u, header %02x%02x%02x%02x, %u s each\n", h, w, ht, g_bmp_hdr[0], g_bmp_hdr[1],
             g_bmp_hdr[2], g_bmp_hdr[3], each);
        for (k = 0; k < nl && !g_stop; k++) {
            int f = list[k], dh = (int)ht - 16;
            g_bmp_fmt = fmts[f];
            g_bmp_raw = f >= 10 && f <= 15;
            if (f >= 20) { /* left half red, right half green, nothing else */
                bmp_init(&g_bmp, (int)w, (int)ht, 0xFFFF0000u);
                bmp_rect(&g_bmp, (int)(w >> 1), 0, (int)w, (int)ht, 0xFF00FF00u);
            } else if (f >= 16) {
                u32 col = f <= 17 ? 0xFFFFFFFFu : 0xFFFF0000u;
                u32 tens = sl_udiv((u32)f, 10);
                bmp_init(&g_bmp, (int)w, (int)ht, col);
                bmp_digit(&g_bmp, (int)tens, (int)(w >> 1) - (dh >> 1) - 4, 8, dh >> 1, dh, 6, 0xFF000000u);
                bmp_digit(&g_bmp, f - (int)tens * 10, (int)(w >> 1) + 4, 8, dh >> 1, dh, 6, 0xFF000000u);
            } else {
                bmp_test_card(&g_bmp, (int)w, (int)ht, f);
            }
            t1 = now_us();
            op = hud_bitmap_try(h, &g_bmp, 8000, &bytes);
            OUTF("VAR %d (%s): %u bytes, %u ms, %s %04x\n", f, names[f], bytes, sl_udiv(now_us() - t1, 1000u),
                 op == HUD_OP_RESULTACK ? "accepted" : op == -1 ? "no answer" : op == -4 ? "too big" : "refused",
                 op == HUD_OP_RESULTACK ? 0 : bmp_err());
            t0 = now_us();
            while (!g_stop && now_us() - t0 < each * 1000000u) {
                g_alive_us = now_us();
                usleep(50000);
            }
            if (env_num("SP_GAP", 0, 0, 10)) { /* an empty surface between them, so each one is told apart */
                hud_vis(&c[1], h, 0);
                hud_send(&c[1], 1000, 0, 0);
                t0 = now_us();
                while (!g_stop && now_us() - t0 < env_num("SP_GAP", 0, 0, 10) * 1000000u) {
                    g_alive_us = now_us();
                    usleep(50000);
                }
                hud_vis(&c[1], h, 1);
                hud_send(&c[1], 1000, 0, 0);
            }
        }
        g_bmp_raw = 0;
        out("VAR: which numbers looked clean? (white fills 16/17 should be a plain white block with the number cut out)\n");
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_BMPSCAN", 0, 0, 0x40)) { /* which header values the cluster takes: SP_BMPSCAN=<h> */
        /* The car refused 01 01 00 00 with ErrorAck 06 04: parameter 4 (the file type byte) out of range. Here each
           header byte the cluster names as wrong (06 04..06 07) is tried 0..255 on surface h with a test card of its
           size; the first value it does not name as wrong is kept, then the next byte the cluster names. A value
           it takes shows the card (the number on it is the type byte) for SP_EACH s. */
        u16 h = (u16)env_num("SP_BMPSCAN", 0, 0, 0x40);
        u32 each = env_num("SP_EACH", 6, 2, 60), w = 0, ht = 0, bytes = 0, t0, round, e, v;
        int op = -1, ok = 0, found;
        struct hud_call c[2];
        bmp_env();
        g_hud_max = 0x40;
        clear_hud();
        hud_vis(&c[0], HUD_FRAME, 1);
        hud_send(&c[0], 1000, 0, 0);
        hud_measure(h, &w, &ht);
        OUTF("SCAN surface %u: %u x %u\n", h, w, ht);
        if (w < 4 || ht < 4 || w > BMP_MAX_W || ht > BMP_MAX_H) {
            out("SCAN: no usable size for that surface (try 5)\n");
            dsi_stop();
            return 0;
        }
        hud_vis(&c[0], h, 1);
        hud_send(&c[0], 1000, 0, 0);
        bmp_test_card(&g_bmp, (int)w, (int)ht, g_bmp_hdr[0]);
        if (!getenv("SP_TX"))
            g_bmp_tx = 1;
        op = hud_bitmap_try(h, &g_bmp, 3000, &bytes);
        OUTF("SCAN start: header %02x%02x%02x%02x tx %u, %u bytes: %s %04x\n", g_bmp_hdr[0], g_bmp_hdr[1], g_bmp_hdr[2],
             g_bmp_hdr[3], g_bmp_tx, bytes, op == HUD_OP_RESULTACK ? "accepted" : op == -1 ? "no answer" : "refused",
             op == HUD_OP_RESULTACK ? 0 : bmp_err());
        for (round = 0; round < 4 && !g_stop && op != HUD_OP_RESULTACK; round++) {
            u32 bad = op == -1 ? 0 : bmp_err(), idx;
            if ((bad >> 8) != 0x06 || (bad & 0xFF) < 4 || (bad & 0xFF) > 7) {
                OUTF("SCAN: the cluster's answer %04x does not name a header byte, stopping\n", bad);
                break;
            }
            idx = (bad & 0xFF) - 4;
            found = 0;
            for (v = 0; v < 256 && !g_stop; v++) {
                if (v == g_bmp_hdr[idx])
                    continue;
                g_bmp_hdr[idx] = (u8)v;
                bmp_test_card(&g_bmp, (int)w, (int)ht, g_bmp_hdr[0]);
                op = hud_bitmap_try(h, &g_bmp, 2000, &bytes);
                g_alive_us = now_us();
                e = op == HUD_OP_RESULTACK ? 0 : op == -1 ? 0xFFFF : bmp_err();
                if (e != bad) {
                    OUTF("SCAN byte %u = %02x: %s %04x\n", idx + 4, v,
                         op == HUD_OP_RESULTACK ? "ACCEPTED - LOOK at the HUD and the cluster" : op == -1 ? "no answer" : "other answer",
                         e);
                    if (op != -1) {
                        found = 1;
                        break;
                    }
                }
            }
            if (!found) {
                OUTF("SCAN byte %u: no value 00..ff gets past %04x\n", idx + 4, bad);
                break;
            }
        }
        if (op == HUD_OP_RESULTACK) {
            ok = 1;
            OUTF("SCAN RESULT: header %02x%02x%02x%02x tx %u ACCEPTED on surface %u (card shows its number)\n",
                 g_bmp_hdr[0], g_bmp_hdr[1], g_bmp_hdr[2], g_bmp_hdr[3], g_bmp_tx, h);
            t0 = now_us();
            while (!g_stop && now_us() - t0 < each * 1000000u) {
                g_alive_us = now_us();
                usleep(50000);
            }
        }
        if (env_num("SP_BMPALL", 0, 0, 1) && !g_stop) { /* every type byte the cluster takes, no holding */
            u8 keep = g_bmp_hdr[0];
            out("SCAN ALL types taken:");
            for (v = 0; v < 256 && !g_stop; v++) {
                g_bmp_hdr[0] = (u8)v;
                bmp_test_card(&g_bmp, (int)w, (int)ht, (int)v);
                op = hud_bitmap_try(h, &g_bmp, 2000, &bytes);
                g_alive_us = now_us();
                if (op == HUD_OP_RESULTACK)
                    OUTF(" %02x", v);
            }
            out("\n");
            g_bmp_hdr[0] = keep;
        }
        if (!ok)
            OUTF("SCAN RESULT: nothing accepted on surface %u, last header %02x%02x%02x%02x\n", h, g_bmp_hdr[0],
                 g_bmp_hdr[1], g_bmp_hdr[2], g_bmp_hdr[3]);
        hud_remove_all(&c[1], h);
        hud_send(&c[1], 1000, 0, 0);
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_BMP", 0, 0, 1)) { /* ImageAddBitmap on each surface: a test card the surface's size, SP_EACH s */
        /* Made to get the most out of one run in the car: every surface's size first (1..64), then on each one with
           a size a test card; refused with a parameter error -> the other header forms; refused as too big for one
           message -> transmission type 1; at the end a small card (32 x 16) at (4, 4) on the first surface that took
           one (does the cluster take pieces, for fast updates?), and a summary table. */
        static u16 hs[64];
        static u8 hdrs[6][4] = { { 1, 1, 0, 0 }, { 1, 1, 0, 1 }, { 1, 1, 0, 2 }, { 1, 1, 0, 0x80 }, { 1, 0, 0, 0 },
                                       { 0, 1, 0, 0 } };
        static u32 rw[64], rh[64], rbytes[64];
        static int rop[64], rhdr[64], rtx[64];
        u32 each = env_num("SP_EACH", 8, 2, 60), nh = 0, k, t0, w, ht, bytes = 0, first_ok = 0;
        int best = 0;
        const char *lst = getenv("SP_HANDLES");
        struct hud_call c[3];
        bmp_env();
        for (k = 0; k < 4; k++) /* SP_BMPHDR first (the car: 03 01 00 00 taken on surface 5); the other forms keep its type byte */
            hdrs[0][k] = g_bmp_hdr[k];
        for (k = 1; k < 6; k++)
            if (hdrs[k][0] == 1)
                hdrs[k][0] = g_bmp_hdr[0];
        g_hud_max = 0x40;
        if (lst && *lst) {
            u32 v = 0, got = 0;
            for (;; lst++) {
                if (*lst >= '0' && *lst <= '9') {
                    v = v * 10 + (u32)(*lst - '0');
                    got = 1;
                } else {
                    if (got && v >= 1 && v <= 0x40 && nh < 64)
                        hs[nh++] = (u16)v;
                    v = 0;
                    got = 0;
                    if (!*lst)
                        break;
                }
            }
        } else {
            for (k = 1; k <= 64; k++)
                hs[nh++] = (u16)k;
        }
        OUTF("hudsport: bitmap probe: %u surfaces, %u s each, header %02x %02x %02x %02x, transmission %u\n", nh, each,
             g_bmp_hdr[0], g_bmp_hdr[1], g_bmp_hdr[2], g_bmp_hdr[3], g_bmp_tx);
        clear_hud();
        hud_vis(&c[0], HUD_FRAME, 1);
        hud_send(&c[0], 1000, 0, 0);
        out("SIZES:");
        for (k = 0; k < nh; k++) {
            rw[k] = rh[k] = 0;
            rop[k] = -9;
            hud_measure(hs[k], &rw[k], &rh[k]);
            if (rw[k] && rh[k])
                OUTF(" %u=%ux%u", hs[k], rw[k], rh[k]);
        }
        out("\n");
        for (k = 0; k < nh && !g_stop; k++) {
            u16 h = hs[k];
            int op = -1, v = 0, vi, tx = (int)g_bmp_tx;
            w = rw[k];
            ht = rh[k];
            if (w < 4 || ht < 4 || w > BMP_MAX_W || ht > BMP_MAX_H)
                continue;
            bmp_test_card(&g_bmp, (int)w, (int)ht, h);
            for (vi = 0; vi < 6; vi++) { /* header forms, the one that worked last first */
                int i;
                v = vi == 0 ? best : vi <= best ? vi - 1 : vi;
                if (vi && !(rop[k] == HUD_OP_ERRORACK || rop[k] == HUD_OP_ERROR))
                    break;
                if (vi && (bmp_err() >> 8) != 0x06) /* only a parameter error asks for another header */
                    break;
                for (i = 0; i < 4; i++)
                    g_bmp_hdr[i] = hdrs[v][i];
                g_bmp_tx = (u32)tx;
                op = hud_bitmap_try(h, &g_bmp, 3000, &bytes);
                rop[k] = op;
                rhdr[k] = v;
                rtx[k] = (int)g_bmp_tx;
                rbytes[k] = bytes;
                OUTF("BMP %u: %u x %u, %u bytes, header %02x%02x%02x%02x, tx %u: %s op %x (%02x %02x %02x %02x)\n", h, w, ht,
                     bytes, hdrs[v][0], hdrs[v][1], hdrs[v][2], hdrs[v][3], g_bmp_tx,
                     op == HUD_OP_RESULTACK ? "ACCEPTED - LOOK at the HUD and the cluster for this number;" : "refused", op,
                     g_err_p[0], g_err_p[1], g_err_p[2], g_err_p[3]);
            }
            if (rop[k] == HUD_OP_RESULTACK) {
                best = rhdr[k];
                if (!first_ok)
                    first_ok = k + 1;
            }
            hud_vis(&c[0], h, 1);
            hud_send(&c[0], 1000, 0, 0);
            if (rop[k] == HUD_OP_RESULTACK) {
                t0 = now_us();
                while (!g_stop && now_us() - t0 < each * 1000000u) {
                    g_alive_us = now_us();
                    usleep(50000);
                }
            }
            hud_remove_all(&c[1], h);
            hud_send(&c[1], 1000, 0, 0);
        }
        if (first_ok && !g_stop) { /* a piece: 32 x 16 at (4, 4) */
            u32 i = first_ok - 1;
            int op, j;
            u16 h = hs[i];
            for (j = 0; j < 4; j++)
                g_bmp_hdr[j] = hdrs[rhdr[i]][j];
            g_bmp_tx = (u32)rtx[i];
            bmp_test_card(&g_bmp, 32, 16, h);
            op = hud_bitmap(h, &g_bmp, 3000, &bytes); /* at 0,0 first: the size rule */
            OUTF("PIECE %u: 32 x 16 at 0,0: %s op %x (%02x %02x)\n", h, op == HUD_OP_RESULTACK ? "accepted" : "refused", op,
                 g_err_p[0], g_err_p[1]);
        }
        out("SUMMARY (surface: size, result, header form, transmission, bytes):\n");
        for (k = 0; k < nh; k++)
            if (rop[k] != -9)
                OUTF("  %2u: %3u x %3u  %-8s form %d  tx %d  %u bytes\n", hs[k], rw[k], rh[k],
                     rop[k] == HUD_OP_RESULTACK ? "accepted" : rop[k] == -1 ? "no answer" : "refused", rhdr[k], rtx[k],
                     rbytes[k]);
        out("Which of the accepted numbers did you SEE, and where (HUD / cluster)? That surface is the one for pictures.\n"
            "The card's bars are, left to right: RED GREEN BLUE YELLOW CYAN MAGENTA. Other colours = wrong byte order.\n");
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_BMPSPORT", 0, 0, 0x40)) { /* the rev screen as a bitmap into one surface (demo revs): SP_BMPSPORT=<h> */
        static struct sp_hud G;
        static const u32 pal[16] = { 0xFFF2F2F2, 0, 0, 0, 0xFFFF8A1F, 0, 0xFFF2F2F2, 0, 0xFFFF8A1F };
        u16 h = (u16)env_num("SP_BMPSPORT", 0, 0, 0x40);
        u32 secs = env_num("SL_SECONDS", 30, 5, 600), t0 = now_us(), w = 0, ht = 0, frames = 0, bytes = 0, tsum = 0;
        struct hud_call c[2];
        bmp_env();
        g_hud_max = 0x40;
        if (!hud_measure(h, &w, &ht) || w < 20 || ht < 10) {
            OUTF("hudsport: surface %u has no size (%u x %u)\n", h, w, ht);
            dsi_stop();
            return 1;
        }
        OUTF("hudsport: the rev screen as a %u x %u bitmap on surface %u for %u s\n", w, ht, h, secs);
        sp_layout(6);
        hud_vis(&c[0], HUD_FRAME, 1);
        hud_send(&c[0], 1000, 0, 0);
        if (h == 19 || h == 20) { /* the big pair's frame (16), as the car showed them */
            hud_vis(&c[0], 16, 1);
            hud_send(&c[0], 1000, 0, 0);
        }
        hud_vis(&c[1], h, 1);
        hud_send(&c[1], 1000, 0, 0);
        while (!g_stop && now_us() - t0 < secs * 1000000u) {
            u32 t = now_us(), el = sl_udiv(t - t0, 1000u), q = sl_udiv(el, 6000u), g6 = q - sl_udiv(q, 6u) * 6u;
            int rpm = 900 + (int)(el - q * 6000u);
            char gear = (char)('1' + g6);
            int op;
            sp_init(&G, 0, 0, (int)w, (int)ht, 6, 8, 7);
            sp_full(&G, HUD_BUF_A, rpm, gear, "");
            bmp_init(&g_bmp, (int)w, (int)ht, 0);
            bmp_from_calls(&g_bmp, G.c, G.n, HUD_BUF_A, pal, 16, 16);
            op = hud_bitmap_try(h, &g_bmp, 1500, &bytes);
            frames++;
            tsum += now_us() - t;
            { /* SP_FPS pictures a second at most (default 5: ~3 KB each, MOST carries ~15-19 KB/s of them) */
                u32 per = sl_udiv(1000000u, env_num("SP_FPS", 5, 1, 25));
                while (!g_stop && now_us() - t < per) {
                    g_alive_us = now_us();
                    usleep(5000);
                }
            }
            if (op != HUD_OP_RESULTACK && frames < 5)
                OUTF("hudsport: frame %u: answer op %x (data %02x %02x %02x %02x), %u bytes\n", frames, op, g_err_p[0],
                     g_err_p[1], g_err_p[2], g_err_p[3], bytes);
            g_alive_us = now_us();
        }
        OUTF("hudsport: %u bitmap frames, %u ms each on average, last %u bytes\n", frames, frames ? sl_udiv(sl_udiv(tsum, frames), 1000u) : 0, bytes);
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (factory_bitmap) {
        const int result = run_f15_factory_bitmap(0) != SV_STOP;
        dsi_stop();
        return result;
    }
    if (env_num("SP_F15_VECTOR", 0, 0, 20)) {
        const u32 mode = env_num("SP_F15_VECTOR", 0, 0, 20);
        const int layer19 = mode == 19 || mode == 20;
        const int test_lines = mode == 11;
        const int full_canvas = mode == 10, legacy_bitmap = mode == 9 || full_canvas;
        const int show_pair = mode == 6, swap_pair = mode == 7 || mode == 8 || legacy_bitmap;
        const int test_bitmap = mode == 5 || show_pair || swap_pair, show_bar = mode == 4 || test_bitmap || test_lines;
        const u16 frame = mode == 2 || mode == 8 || mode == 20 ? HUD_FRAME : (mode == 3 || show_bar ? 3 : 0);
        const u16 first = layer19 ? 19 : 21, last = layer19 ? 19 : 22;
        struct hud_call panel;
        struct hud_call bar = { HUD_SET_BAR_VALUE, 7, { 0, 0x14, 0, 0, 0, 128, 2 } };
        u16 h;
        int failed = 0, pair_started = 0;
        g_hud_max = 22;
        if (frame) {
            int op;
            hud_vis(&panel, frame, 1);
            op = hud_send(&panel, 1000, 0, 0);
            OUTF("VECTOR frame 0x%02x: show result %d\n", frame, op);
            if (op != HUD_OP_RESULTACK) {
                hud_vis(&panel, frame, 0);
                hud_send(&panel, 1000, 0, 0);
                dsi_stop();
                return 1;
            }
        }
        if (show_bar) {
            int value_op, show_op;
            const u16 bar_handle = bar.p[1];
            struct hud_call vis;
            value_op = hud_send(&bar, 1000, 0, 0);
            OUTF("VECTOR bar 0x14: set 128 result %d\n", value_op);
            hud_vis(&vis, bar_handle, 1);
            show_op = hud_send(&vis, 1000, 0, 0);
            OUTF("VECTOR bar 0x14: show result %d\n", show_op);
            if (value_op != HUD_OP_RESULTACK || show_op != HUD_OP_RESULTACK) {
                failed = 1;
                goto vector_cleanup;
            }
        }
        if (test_lines) {
            for (h = first; h <= last; h++) {
                int op;
                hud_vis(&panel, h, 0);
                op = hud_send(&panel, 1000, 0, 0);
                OUTF("POLYLINE %u: initial hide result %d\n", h, op);
                if (op != HUD_OP_RESULTACK) {
                    failed = 1;
                    goto vector_cleanup;
                }
            }
        }
        if (show_pair || swap_pair) {
            struct hud_call call;
            pair_started = 1;
            g_bmp_log_segments = swap_pair;
            for (h = first; h <= last; h++) {
                int visible = show_pair || h == last, clear_op, visibility_op;
                hud_remove_all(&call, h);
                clear_op = hud_send(&call, 1000, 0, 0);
                hud_vis(&call, h, visible);
                visibility_op = hud_send(&call, 1000, 0, 0);
                OUTF("C05 pair %u: clear result %d, %s result %d\n", h, clear_op,
                     visible ? "show" : "hide", visibility_op);
                if (clear_op != HUD_OP_RESULTACK || visibility_op != HUD_OP_RESULTACK) {
                    failed = 1;
                    goto vector_cleanup;
                }
            }
        }
        for (h = first; h <= last && !g_stop && !g_foreign && !route_active(); h++) {
            struct hud_call c[10];
            u32 w = 0, ht = 0, t0;
            int n = 0, i, accepted = 0, op;
            int measured = hud_measure(h, &w, &ht);
            if (layer19) {
                OUTF("VECTOR %u: measured %u x %u, using 250 x 116 test geometry\n", h, w, ht);
                w = 250;
                ht = 116;
            } else if (!measured || w != 286 || ht != 150) {
                OUTF("VECTOR %u: size %u x %u, skipped\n", h, w, ht);
                failed = 1;
                if (swap_pair)
                    break;
                continue;
            }
            OUTF("VECTOR %u: %u x %u, %u centre ticks\n", h, w, ht, h == 22 ? 2u : 1u);
            hud_remove_all(&c[n++], h);
            hud_line_width(&c[n++], h, test_lines ? 12 : 0);
            hud_fill(&c[n++], h, g_night == 1 ? 0 : 6);
            if (test_lines) {
                const int right = (int)w - 7, bottom = (int)ht - 7;
                const int border[] = { 6, 6, right, 6, right, bottom, 6, bottom, 6, 6 };
                const int tick[] = { 138, 64, 138, 86 }, tick2[] = { 156, 64, 156, 86 };
                hud_poly(&c[n], h, 1, border, 5);
                c[n++].p[4] = 2;
                hud_poly(&c[n], h, 2, tick, 2);
                c[n++].p[4] = 2;
                if (h == 22) {
                    hud_poly(&c[n], h, 3, tick2, 2);
                    c[n++].p[4] = 2;
                }
            } else {
                hud_rect(&c[n++], h, 1, 0, 0, w - 1, 4);
                hud_rect(&c[n++], h, 2, 0, ht - 5, w - 1, ht - 1);
                hud_rect(&c[n++], h, 3, 0, 0, 4, ht - 1);
                hud_rect(&c[n++], h, 4, w - 5, 0, w - 1, ht - 1);
                hud_rect(&c[n++], h, 5, w / 2 - 5, ht / 2 - 11, w / 2, ht / 2 + 11);
                if (h == 22)
                    hud_rect(&c[n++], h, 6, 150, 64, 155, 86);
            }
            hud_vis(&c[n++], h, 1);
            if (test_bitmap) {
                static const u32 colours[16] = { [0] = 0xffffffffu, [6] = 0xffffffffu };
                if (full_canvas) {
                    bmp_init(&g_bmp, (int)w, (int)ht, 0xffb0b0b0u);
                    bmp_rect(&g_bmp, 0, 0, w, ht / 3, 0xffffffffu);
                    bmp_rect(&g_bmp, 0, 2 * ht / 3, w, ht, 0xffffffffu);
                    OUTF("C05 %u: opaque full-canvas bands at (0,0)\n", h);
                } else {
                    bmp_init(&g_bmp, (int)w, (int)ht, 0);
                    bmp_from_calls(&g_bmp, c, n, h, colours, 16, 16);
                }
                if (!show_pair && !swap_pair) {
                    op = hud_send(&c[n - 1], 1000, 0, 0);
                    OUTF("C05 %u: show result %d\n", h, op);
                }
                if (swap_pair)
                    OUTF("C05 double buffer: sending to hidden %u while %u is visible\n", h, h == first ? last : first);
                for (i = 0; i < (legacy_bitmap ? 1 : 2) && !g_stop && !g_foreign && !route_active(); i++) {
                    u32 bytes = 0;
                    hud_send(&c[0], 1000, 0, 0);
                    g_bmp_rle16 = !legacy_bitmap && i == 0;
                    g_bmp_hdr[0] = legacy_bitmap ? 0x01 : (i == 0 ? 0x83 : 0x81);
                    g_bmp_hdr[2] = legacy_bitmap ? 0 : 1;
                    g_bmp_hdr[3] = legacy_bitmap ? (u8)(h - first + 1) : 0;
                    g_bmp_seg = legacy_bitmap ? 0 : 438;
                    g_bmp_tx = 0;
                    g_bmp_fmt = BMPF_ABGR32;
                    g_bmp_rowsplit = !legacy_bitmap;
                    op = hud_bitmap_try(h, &g_bmp, legacy_bitmap ? 5000 : 1000, &bytes);
                    OUTF("C05 %u: %u x %u, type 0x%02x, %u bytes, tx %u, result %d, error %04x\n",
                         h, w, ht, g_bmp_hdr[0], bytes, g_bmp_tx, op, op == HUD_OP_RESULTACK ? 0u : bmp_err());
                    if (swap_pair && op == HUD_OP_RESULTACK) {
                        accepted = 1;
                        break;
                    }
                    t0 = now_us();
                    while (op == HUD_OP_RESULTACK && !g_stop && !g_foreign && !route_active() &&
                           now_us() - t0 < 20000000u) {
                        g_alive_us = now_us();
                        usleep(100000);
                    }
                }
                if (swap_pair && !g_stop && !g_foreign && !route_active()) {
                    const u16 visible = h == first ? last : first;
                    hud_switch(&panel, visible, h);
                    op = hud_send(&panel, 1000, 0, 0);
                    OUTF("C05 double buffer: switch %u to %u, result %d\n", visible, h, op);
                    if (op != HUD_OP_RESULTACK) {
                        failed = 1;
                        break;
                    }
                }
            } else {
                for (i = 0; i < n && !g_stop; i++) {
                    char call[64];
                    hud_format(&c[i], call);
                    op = hud_send(&c[i], 1000, 0, 0);
                    OUTF("VECTOR %u: %s, result %d, reply %02x %02x %02x %02x\n",
                         h, call, op, g_err_p[0], g_err_p[1], g_err_p[2], g_err_p[3]);
                    if (c[i].fkt == HUD_ADD_POLYGON && op == HUD_OP_RESULTACK)
                        accepted++;
                }
                OUTF("VECTOR %u: %d %s acknowledged\n", h, accepted, test_lines ? "polylines" : "polygons");
            }
            t0 = now_us();
            while (accepted && !g_stop && !g_foreign && !route_active() &&
                   now_us() - t0 < (full_canvas ? 12000000u : 25000000u)) {
                g_alive_us = now_us();
                usleep(100000);
            }
            if (full_canvas)
                break;
            if (show_pair || swap_pair)
                continue;
            hud_vis(&c[0], h, 0);
            op = hud_send(&c[0], 1000, 0, 0);
            OUTF("VECTOR %u: hide result %d\n", h, op);
            hud_remove_all(&c[0], h);
            op = hud_send(&c[0], 1000, 0, 0);
            OUTF("VECTOR %u: clear result %d\n", h, op);
            if (g_foreign || route_active())
                break;
            usleep(500000);
        }
    vector_cleanup:
        if (frame && !g_foreign && !route_active()) {
            int op;
            if (pair_started) {
                for (h = first; h <= last; h++) {
                    int hide_op, clear_op;
                    hud_vis(&panel, h, 0);
                    hide_op = hud_send(&panel, 1000, 0, 0);
                    hud_remove_all(&panel, h);
                    clear_op = hud_send(&panel, 1000, 0, 0);
                    OUTF("C05 pair %u: hide result %d, clear result %d\n", h, hide_op, clear_op);
                }
            }
            if (show_bar) {
                hud_vis(&panel, bar.p[1], 0);
                op = hud_send(&panel, 1000, 0, 0);
                OUTF("VECTOR bar 0x14: hide result %d\n", op);
                bar.p[5] = 0;
                op = hud_send(&bar, 1000, 0, 0);
                OUTF("VECTOR bar 0x14: reset result %d\n", op);
            }
            hud_vis(&panel, frame, 0);
            op = hud_send(&panel, 1000, 0, 0);
            OUTF("VECTOR frame 0x%02x: hide result %d\n", frame, op);
        }
        dsi_stop();
        return failed;
    }
    if (env_num("SP_PROBE", 0, 0, 1)) { /* the other picture surfaces: each filled in turn, numbered by black stripes */
        static u16 hs[16] = { 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
        static struct sp_hud G;
        u32 each = env_num("SP_EACH", 8, 2, 60), k, t0, nh = 10;
        const char *lst = getenv("SP_HANDLES"); /* e.g. 11,13,14,15,22: the music list's pieces */
        g_hud_max = 0x20;
        if (lst && *lst) {
            u32 v = 0, got = 0;
            nh = 0;
            for (;; lst++) {
                if (*lst >= '0' && *lst <= '9') {
                    v = v * 10 + (u32)(*lst - '0');
                    got = 1;
                } else {
                    if (got && v >= 1 && v <= 0x20 && nh < 16)
                        hs[nh++] = (u16)v;
                    v = 0;
                    got = 0;
                    if (!*lst)
                        break;
                }
            }
        }
        if (env_num("SP_BIGTEXT", 0, 0, 1)) { /* the cluster's own big list-style text lines (handles 2, 3, 4) */
            static const char *const tx[3][3] = {
                { "3  SPORT+  6500", "", "" },
                { "", "3", "SPORT+" },
                { "3  SPORT+", "6500", "RPM" },
            };
            struct hud_call c;
            u32 r, j;
            if (clear_hud() != 0) {
                dsi_stop();
                return 1;
            }
            hud_vis(&c, HUD_FRAME, 1);
            hud_send(&c, 0, 0, 0);
            for (r = 0; r < 3 && !g_stop; r++) {
                u32 e0 = g_errors;
                for (j = 0; j < 3; j++) {
                    sp_text(&c, (u16)(HUD_STREET + j), tx[r][j]);
                    hud_send(&c, 0, 0, 0);
                    hud_vis(&c, (u16)(HUD_STREET + j), tx[r][j][0] ? 1 : 0);
                    hud_send(&c, 0, 0, 0);
                }
                OUTF("hudsport: text test %u: [2]='%s' [3]='%s' [4]='%s' for %u s\n", r + 1, tx[r][0], tx[r][1], tx[r][2], each);
                t0 = now_us();
                while (!g_stop && now_us() - t0 < each * 1000000u) {
                    g_alive_us = now_us();
                    usleep(100000);
                }
                OUTF("hudsport:   %u refused\n", g_errors - e0);
            }
            clear_hud();
        }
        sp_init(&G, 0, 0, 126, 77, 6, 8, 7);
        if (clear_hud() != 0) {
            dsi_stop();
            return 1;
        }
        {
            struct hud_call c;
            hud_vis(&c, HUD_FRAME, 1);
            hud_send(&c, 0, 0, 0);
        }
        for (k = 0; k < nh && !g_stop; k++) {
            u16 h = hs[k];
            u32 e0 = g_errors, a0 = g_answers, i, w = 0, ht = 0;
            int measured = hud_measure(h, &w, &ht);
            u8 col = (u8)env_num("SP_COL", 6, 0, 15);
            if (!measured || w < 4 || ht < 4 || w > 480 || ht > 240) {
                w = 176;
                ht = 126;
            }
            sp_reset(&G);
            hud_remove_all(&G.c[G.n++], h);
            hud_line_width(&G.c[G.n++], h, 0);
            hud_fill(&G.c[G.n++], h, col);
            {
                /* a frame 3 px wide around the whole surface, a filled square in the top left corner and k+1 bars
                   beside it (which surface this is): one colour only, no black (black is not black at night) */
                u32 r4[24][4], nr = 0, bw = w > 40 && ht > 20 ? 3 : 1;
                r4[nr][0] = 0; r4[nr][1] = 0; r4[nr][2] = w; r4[nr][3] = bw; nr++;
                r4[nr][0] = 0; r4[nr][1] = ht - bw; r4[nr][2] = w; r4[nr][3] = ht; nr++;
                r4[nr][0] = 0; r4[nr][1] = 0; r4[nr][2] = bw; r4[nr][3] = ht; nr++;
                r4[nr][0] = w - bw; r4[nr][1] = 0; r4[nr][2] = w; r4[nr][3] = ht; nr++;
                if (w >= 30 && ht >= 26) {
                    r4[nr][0] = 6; r4[nr][1] = 6; r4[nr][2] = 16; r4[nr][3] = 16; nr++;
                    for (i = 0; i <= k && nr < 24 && 20 + 6 * i + 3 < w; i++) {
                        r4[nr][0] = 20 + 6 * i; r4[nr][1] = 6; r4[nr][2] = 23 + 6 * i; r4[nr][3] = 20; nr++;
                    }
                } else {
                    r4[nr][0] = 0; r4[nr][1] = 0; r4[nr][2] = w; r4[nr][3] = ht; nr++; /* too small: filled */
                }
                for (i = 0; i < nr; i++) {
                    struct hud_call *c = &G.c[G.n++];
                    u32 j, xy[8];
                    xy[0] = r4[i][0]; xy[1] = r4[i][1]; xy[2] = r4[i][2]; xy[3] = r4[i][1];
                    xy[4] = r4[i][2]; xy[5] = r4[i][3]; xy[6] = r4[i][0]; xy[7] = r4[i][3];
                    c->fkt = HUD_ADD_POLYGON;
                    c->p[0] = (u8)(h >> 8);
                    c->p[1] = (u8)h;
                    c->p[2] = 0;
                    c->p[3] = (u8)i;
                    c->p[4] = 3;
                    c->p[5] = 4;
                    for (j = 0; j < 8; j++) {
                        c->p[6 + 2 * j] = (u8)(xy[j] >> 8);
                        c->p[7 + 2 * j] = (u8)xy[j];
                    }
                    c->n = 22;
                }
            }
            hud_vis(&G.c[G.n++], h, 1);
            for (i = 0; i < (u32)G.n; i++)
                hud_send(&G.c[i], 0, 0, 0);
            OUTF("hudsport: VUNG %u = handle %u, size %u x %u%s, %u vach: hien %u giay\n", k + 1, h, w, ht,
                 measured ? "" : " (khong tra loi: ve 176 x 126)", k + 1, each);
            t0 = now_us();
            while (!g_stop && now_us() - t0 < each * 1000000u) {
                g_alive_us = now_us();
                usleep(100000);
            }
            OUTF("hudsport:   handle %u: %u answers, %u refused%s\n", h, g_answers - a0, g_errors - e0,
                 g_errors - e0 ? " (the cluster refuses this surface)" : "");
            sp_reset(&G);
            hud_vis(&G.c[G.n++], h, 0);
            hud_remove_all(&G.c[G.n++], h);
            for (i = 0; i < (u32)G.n; i++)
                hud_send(&G.c[i], 0, 0, 0);
            usleep(500000);
        }
        g_hud_max = HUD_BUF_B;
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_COLOURS", 0, 0, 1)) { /* each palette index 0..15: a filled block in it (picture 5), its number as the
                                              cluster's own text (zone 2, always readable): which number is white, which
                                              shows NOTHING (= usable as black) */
        static struct sp_hud G;
        u32 each = env_num("SP_EACH", 4, 1, 30), k, t0, i;
        if (clear_hud() != 0) {
            dsi_stop();
            return 1;
        }
        OUTF("hudsport: colour test (%s): each colour %u s\n", g_night == 1 ? "night" : g_night == 0 ? "day" : "day/night unknown", each);
        for (k = 0; k <= 15 && !g_stop; k++) {
            char txt[16];
            sp_reset(&G);
            hud_remove_all(&G.c[G.n++], HUD_BUF_A);
            hud_line_width(&G.c[G.n++], HUD_BUF_A, 0);
            hud_fill(&G.c[G.n++], HUD_BUF_A, (u8)k);
            {
                struct hud_call *c = &G.c[G.n++];
                static const u8 blk[16] = { 0, 10, 0, 10, 0, 110, 0, 10, 0, 110, 0, 62, 0, 10, 0, 62 };
                c->fkt = HUD_ADD_POLYGON;
                c->p[0] = 0;
                c->p[1] = (u8)HUD_BUF_A;
                c->p[2] = 0;
                c->p[3] = 0;
                c->p[4] = 3;
                c->p[5] = 4;
                memcpy(c->p + 6, blk, 16); /* (10,10)..(110,62) */
                c->n = 22;
            }
            if (k == 0) {
                hud_switch(&G.c[G.n++], HUD_BUF_B, HUD_BUF_A);
                hud_vis(&G.c[G.n++], HUD_FRAME, 1);
            }
            snprintf(txt, sizeof txt, "MAU %u", k);
            sp_text(&G.c[G.n++], HUD_STREET, txt);
            hud_vis(&G.c[G.n++], HUD_STREET, 1);
            for (i = 0; i < (u32)G.n; i++)
                hud_send(&G.c[i], 0, 0, 0);
            OUTF("hudsport: MAU %u now\n", k);
            t0 = now_us();
            while (!g_stop && now_us() - t0 < each * 1000000u) {
                g_alive_us = now_us();
                usleep(100000);
            }
        }
        OUTF("hudsport: colour test end, refused %u\n", g_errors);
        clear_hud();
        dsi_stop();
        return 0;
    }
    if (env_num("SP_GRID", 0, 0, 1)) { /* the measuring grid, until SL_SECONDS or Enter / Ctrl-C */
        static struct sp_hud G;
        u32 secs = env_num("SL_SECONDS", 120, 5, 3600), t0;
        sp_init(&G, 0, 0, 126, 77, 6, 8, 7);
        if (clear_hud() != 0) {
            dsi_stop();
            return 1;
        }
        sp_grid(&G, HUD_BUF_A);
        hud_switch(&G.c[G.n++], HUD_BUF_B, HUD_BUF_A);
        hud_vis(&G.c[G.n++], HUD_FRAME, 1);
        for (r = 0; r < G.n; r++)
            hud_send(&G.c[r], 0, 0, 0);
        OUTF("hudsport: grid drawn (%d calls). Photograph the HUD; it stays %u s (Enter ends it)\n", G.n, secs);
        t0 = now_us();
        while (!g_stop && now_us() - t0 < secs * 1000000u) {
            g_alive_us = now_us();
            usleep(100000);
        }
        OUTF("hudsport: grid end, cluster answers %u, refused %u\n", g_answers, g_errors);
        if (g_errors)
            OUTF("hudsport: last refused call: fkt %03x op %x data %02x %02x %02x %02x\n", g_err_fkt, g_err_op, g_err_p[0],
                 g_err_p[1], g_err_p[2], g_err_p[3]);
        clear_hud();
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
        OUTF("hudplus: last refused call: fkt %03x op %x data %02x %02x %02x %02x\n", g_err_fkt, g_err_op, g_err_p[0],
             g_err_p[1], g_err_p[2], g_err_p[3]);
    dsi_stop();
    return r == SV_STOP ? 0 : 1;
}

static const char *f15_hud_wait_reason(int status)
{
    switch (status) {
    case SV_AA: return "Android Auto HUD guidance";
    case SV_AA_PENDING: return "Android Auto route starting";
    case SV_AA_SESSION: return "Android Auto session";
    case SV_NAV: return "factory BMW guidance";
    case SV_ROUTE: return "CarPlay guidance";
    case SV_FOREIGN: return "another HUD client";
    case SV_MODE: return "outside SPORT and SPORT+";
    default: return "cluster surfaces unavailable";
    }
}

static int run_f15_hud_plus(void)
{
    struct svc_cfg cfg;
    int last_status = SV_READY, aa_route_seen = 0;
    int result_code=0;
#ifdef F30_HUD_PLUS_WORKER
    int auto_failures=0;
#endif
#ifdef F15_REV_BAND_RECOVERY
    int failed_rev_rebuilds = 0;
#endif
    const u32 startup_quiet_us = 400000u, unknown_nav_quiet_us = 1000000u, recovery_quiet_us = 5000000u;
    const u32 aa_resume_quiet_us = 1000000u, carplay_resume_quiet_us = 600000u;
    u32 clear_since, foreign_seen = 0, quiet_us = startup_quiet_us;
    char message[128];

    g_dir = env_str("SL_DIR", SLP_DIR);
    if (!svc_claim())
        return 0;
    svc_read(&cfg);
#ifdef F15_REV_BAND_RECOVERY
    cfg.rev_suspended = 0;
#endif
    if (!cfg.on) {
        unlink(SLP_PID);
        return 0;
    }
    dsi_set_listen_all(1);
    if (start_client(1) != 0) {
        unlink(SLP_PID);
        return 10;
    }
#ifdef F15_REV_BAND_RECOVERY
    {
        int sampler;
        if (pthread_create(&sampler, 0, f15_rpm_sampler, 0) != 0) {
            svc_event("HUD Plus could not start independent RPM sampling");
            dsi_stop();
            unlink(SLP_PID);
            return 10;
        }
        svc_event("HUD Plus Rev band recovery: independent RPM sampling, 2 s recovery deadline");
    }
#endif
    clear_since = now_us();
#ifdef F30_HUD_PLUS_WORKER
    svc_event("HUD Plus v" SLP_VERSION " F30 service started");
#else
    svc_event("HUD Plus v" SLP_VERSION " F15 service started");
#endif
    while (!g_stop) {
        int status;
        u32 now = now_us();
        svc_read(&cfg);
        if (!cfg.on)
            break;
        /* Only reset the foreign latch after a continuous quiet period. A
           known route blocks independently of whether it sends more draws. */
        if (g_foreign && g_foreign_last_us != foreign_seen) {
            foreign_seen = g_foreign_last_us;
            clear_since = now;
            quiet_us = recovery_quiet_us;
        }
        if (g_foreign && us_since(foreign_seen, now) >= (cfg.car.v[4] < 0 ? 60000000u : 5000000u)) {
            g_foreign = 0;
            clear_since = now;
        }
        status = f15_hud_status(&cfg);
        if (status == SV_AA || status == SV_AA_PENDING)
            aa_route_seen = 1;
        else if (status == SV_NAV || status == SV_ROUTE)
            aa_route_seen = 0;
        if (status == SV_READY && aa_route_seen) {
            int connecting;
            const int pid = f15_aa_session(&connecting);
            if (cfg.car.v[4] == 0 && pid > 0 && !connecting && f15_aa_guidance(pid) == 0) {
                quiet_us = aa_resume_quiet_us;
                svc_event("HUD Plus: Android Auto guidance ended, resuming after a short quiet period");
            }
            aa_route_seen = 0;
        }
        if (status != SV_READY) {
            clear_since = now;
            if (status != SV_AA_SESSION && status != SV_MODE)
                quiet_us = status == SV_ROUTE ? carplay_resume_quiet_us : recovery_quiet_us;
        } else if (now - clear_since >= (quiet_us == startup_quiet_us && cfg.car.v[4] < 0 ?
                                         unknown_nav_quiet_us : quiet_us)) {
#ifdef F30_HUD_PLUS_WORKER
            status = cfg.minimal ? run_f30_minimal(&cfg) : run_f30_rev_overlay(&cfg);
#else
            status = run_f15_factory_bitmap(&cfg);
#endif
            if (status == SV_STOP || status == SV_OFF)
                break;
            aa_route_seen = status == SV_AA || status == SV_AA_PENDING;
            clear_since = now_us();
            quiet_us = status == SV_ROUTE ? carplay_resume_quiet_us : recovery_quiet_us;
#ifdef F30_HUD_PLUS_WORKER
            if (status == SV_FAIL && getenv("HUDDECK_AUTO")) {
                if (++auto_failures >= 2) {
                    svc_event("HUD-Deck: F30 bitmap renderer did not initialize; selecting M Sport fallback");
                    result_code=23;
                    break;
                }
            } else auto_failures=0;
            if (status == SV_F30_STYLE_CHANGED) {
                quiet_us = startup_quiet_us;
                continue;
            }
#endif
#ifdef F15_REV_BAND_RECOVERY
            if (status == SV_REV_REBUILD) {
                failed_rev_rebuilds = 0;
                quiet_us = startup_quiet_us;
                continue;
            }
            if (status == SV_FAIL && cfg.rev_suspended && !cfg.minimal) {
                if (++failed_rev_rebuilds >= 2) {
                    svc_event("HUD Plus Rev band rebuild failed twice; exiting this worker for the iDrive plugin to restart it");
                    break;
                }
                quiet_us = startup_quiet_us;
            } else {
                failed_rev_rebuilds = 0;
            }
#endif
        }
        if (status != last_status) {
            if (status != SV_READY) {
                snprintf(message, sizeof message, "HUD Plus waiting: %s", f15_hud_wait_reason(status));
                svc_event(message);
            } else if (last_status != SV_FAIL) {
                svc_event("HUD Plus waiting for a quiet HUD before resuming");
            }
            last_status = status;
        }
        if (!svc_sleep(100))
            break;
    }
    svc_event("HUD Plus service stopped");
    dsi_stop();
    unlink(SLP_PID);
    return result_code;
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
                 read_small(sp, sb, sizeof sb) >= 0 ? "on" : "off (shift indicator)");
        svc_log(b);
        if (usb_log_active())
            svc_log("this log goes to the USB stick's hudsport.log too");
    }
    snprintf(b, sizeof b, "service start: shift point %d, only sport %d, only manual %d, guidance %d, pwf %d", cfg.rpm,
             cfg.sport, cfg.manual, cfg.car.v[4], cfg.car.v[5]);
    svc_event(b);
    if (!cfg.on) {
        svc_log("the shift indicator is off: nothing to do");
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
        if (!hud_is_free("shift indicator")) {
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
                bufs_set(0); /* the shift indicator stays on 5/6 */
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
        out("hudplus: HUD cleared (the end-of-route state)\n");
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
    g_trace_hud_only = (int)env_num("SL_HUD_ONLY", 0, 0, 1);
    dsi_set_listen_all((int)env_num("SL_ALL", 1, 0, 1));
    if (g_bad_env)
        return 2;
    OUTF("hudplus: trace for %u s%s\n", secs, rpm_on ? ", with rpm" : "");
    g_trace_on = 1;
    if (start_client(0) != 0)
        return 1;
    if (rpm_on && dsi_tunnel_open(3000) != DSI_UP) {
        OUTF("hudplus: no tunnel (%s): tracing without rpm\n", dsi_why());
        rpm_on = 0;
    }
    t_start = now_us();
    while (!g_stop && now_us() - t_start < secs * 1000000u && dsi_up()) {
        g_alive_us = now_us();
        if (!reg_printed && now_us() - t_start > 1000000u) {
            reg_printed = 1;
            n_reg = (u32)dsi_registry(dev, key, 512);
            OUTF("hudplus: registry, %u entries (device:fblock.inst):", n_reg);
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
                out("hudplus: the tunnel closed: tracing without rpm\n");
                rpm_on = 0;
            }
        } else {
            usleep(50000);
        }
        trace_drain();
    }
    usleep(200000);
    trace_drain();
    OUTF("hudplus: trace done: %u records kept, %u lost (ring full)\n", g_tr_w, g_tr_lost);
    out("hudplus: most frequent (count  src>tgt  fblock.inst  fkt op):\n");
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

__attribute__((constructor)) static void hudplus_main(void)
{
    const char *mode = env_str("SL_MODE", "stages");
    int tid, rc, detach = (int)env_num("SL_DETACH", 0, 0, 1) || streq(mode, "service");
#ifdef F15_FACTORY_WORKER
    if (!streq(mode, "f15factory")) {
        out("F15 factory worker: refusing to start without SL_MODE=f15factory\n");
        _exit(2);
    }
#endif
#ifdef F15_HUD_PLUS_WORKER
#ifdef F30_HUD_LAYOUT_PREVIEW
    if (!streq(mode, "sport") || !env_num("SP_F30_PREVIEW", 0, 0, 6)) {
        out("F30 preview worker requires SL_MODE=sport and SP_F30_PREVIEW=1 through 6\n");
        _exit(2);
    }
#else
    if (streq(mode, "profile-probe")) {
        g_t0 = now_us();
        g_alive_us = g_t0;
        dsi_set_hook(on_msg);
        _exit(run_profile_probe());
    }
    if (!streq(mode, "service")) {
        out("HUD Plus F15 worker: refusing to start without SL_MODE=service\n");
        _exit(2);
    }
#endif
#endif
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
        out("hudplus: could not start a thread\n");
        _exit(1);
    }
    if (detach && !streq(mode, "service"))
        out("hudplus: detached: SSH ending does not stop this run; SIGTERM, time or a route does\n");
    dsi_set_hook(on_msg);
    if (streq(mode, "stages"))
        rc = run_stages();
    else if (streq(mode, "bar"))
        rc = run_bar();
    else if (streq(mode, "clear"))
        rc = run_clear();
    else if (streq(mode, "trace"))
        rc = run_trace();
    else if (streq(mode, "service")) {
#ifdef F15_HUD_PLUS_WORKER
        rc = run_f15_hud_plus();
        (void)run_service;
#else
        rc = run_service();
        (void)run_f15_hud_plus;
#endif
    }
    else if (streq(mode, "sport"))
        rc = run_sport(0);
    else if (streq(mode, "f15factory"))
        rc = run_sport(1);
    else if (streq(mode, "strings"))
        rc = run_strings();
    else {
        out("hudplus: SL_MODE must be stages, bar, clear, trace, service or sport\n");
        rc = 2;
    }
    _exit(rc);
}
