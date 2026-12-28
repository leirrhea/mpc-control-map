/*
 * cm_page.c - MPC Control Map launcher app page daemon (prototype 0.2)
 *
 * Draws the Control Map page into the shared page frame used by the Open MPC
 * "display swap" addin (openmpc-pm-shim.so) and receives touches on input.sock,
 * the same page protocol as the Plugin Manager app:
 *   /run/openmpc-page/frame.raw   pm_raw_file_t (see pmframe.h), RGB 1280x800
 *   /run/openmpc-page/input.sock  AF_UNIX SOCK_DGRAM: "down x y", "drag x y",
 *                                 "up x y", "leave", "size W H raw"
 *   /run/openmpc-page/open        our heartbeat; the shim shows the page while
 *                                 it is fresh. The shim removes it on EXIT.
 *
 * The page is a front-end for the mpc-control-map addin HTTP API
 * (127.0.0.1:6731): GET /api/state and POST /api/apply. Apply regenerates the
 * MVCControlMap controller script in MPC Documents/Devices.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "pmframe.h"
/* TrueType text (Titillium Web, the Open MPC / MPC 3.x UI font). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#pragma GCC diagnostic pop

#define PAGE_W 1280
#define PAGE_H 800
#define PAGE_DIR "/run/openmpc-page"
#define MAX_PORTS 64
#define PORT_LEN 96
#define SCRIPT_BASE "mvccontrolmap"
#define SCRIPT_DIR "MVCControlMap"
#define STATE_PATH_FALLBACK "/storage/Launchers/control-map/state.conf"

static uint8_t g_fb[PAGE_W * PAGE_H * 3];
static uint8_t g_was[PAGE_W * PAGE_H * 3];

static char g_ports[MAX_PORTS][PORT_LEN];
static int g_nports;
/* live MIDI input devices discovered by the ALSA monitor (MPC client input ports) */
static char g_live_ports[MAX_PORTS][PORT_LEN];
static int g_live_nports;
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_port[PORT_LEN] = "Pitch to MIDI";
static int g_channel = 1;
static int g_cc = 20;
static int g_target = 0;   /* legacy field kept in state.conf (target switching is gone) */
static int g_qlink_base = 22; /* Q-Link 1..16 default CCs start here */
static char g_status[512] = "Loading...";
static int g_status_ok = 0;
static volatile int g_dirty = 1;
static int g_all = 1;

/* local state (no addin): written to state.conf next to the launcher */
static char g_state_path[512] = STATE_PATH_FALLBACK;
/* LEARN + MIDI monitor (ALSA sequencer thread) */
static int g_learn = 0;
static volatile int g_monitor_state = 0;   /* 0 starting, 1 ready, -1 unavailable */
static volatile int g_stop_monitor = 0;
static volatile int g_live_ch = 1, g_live_cc = 0, g_live_val = 0;
static volatile int g_live_seq = 0;
static int g_live_seen = 0;
static int g_show_valid = 0, g_show_ch = 0, g_show_cc = 0, g_show_val = 0;

static void dlog(const char *fmt, ...)
{
    FILE *f = fopen("/run/openmpc-page/cm.log", "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* pm_raw_map uses fstat(), which on this Zig armv7 build returns EINVAL; open/ftruncate/mmap alone are enough. */
static pm_raw_file_t *raw_open(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)sizeof(pm_raw_file_t)) != 0) { close(fd); return NULL; }
    void *p = mmap(NULL, sizeof(pm_raw_file_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    return p;
}

/* --------------------------------------------------------------- drawing */
static void put_px(int x, int y, uint32_t rgb)
{
    if (x < 0 || y < 0 || x >= PAGE_W || y >= PAGE_H) return;
    uint8_t *p = g_fb + ((size_t)y * PAGE_W + x) * 3;
    p[0] = (uint8_t)(rgb >> 16);
    p[1] = (uint8_t)(rgb >> 8);
    p[2] = (uint8_t)rgb;
}

static void blend_px(int x, int y, uint32_t rgb, int cov)
{
    if (x < 0 || y < 0 || x >= PAGE_W || y >= PAGE_H || cov <= 0) return;
    uint8_t *p = g_fb + ((size_t)y * PAGE_W + x) * 3;
    int r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    p[0] = (uint8_t)((p[0] * (255 - cov) + r * cov) / 255);
    p[1] = (uint8_t)((p[1] * (255 - cov) + g * cov) / 255);
    p[2] = (uint8_t)((p[2] * (255 - cov) + b * cov) / 255);
}

static void fill_rect(int x, int y, int w, int h, uint32_t rgb)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++) put_px(i, j, rgb);
}

static void fill_round_rect(int x, int y, int w, int h, int r, uint32_t rgb)
{
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r == 0) { fill_rect(x, y, w, h, rgb); return; }
    for (int j = 0; j < h; j++) {
        float dy = -1.0f;
        if (j < r) dy = (float)r - (j + 0.5f);
        else if (j >= h - r) dy = (j + 0.5f) - (float)(h - r);
        int inset = 0;
        if (dy > 0.0f) {
            float dx = sqrtf((float)r * (float)r - dy * dy);
            float lim = (float)r - dx - 0.5f;
            if (lim > 0.0f) inset = (int)ceilf(lim);
        }
        if (inset > w / 2) inset = w / 2;
        fill_rect(x + inset, y + j, w - 2 * inset, 1, rgb);
    }
}

/* rounded panel with a 1-2 px border */
static void round_rect(int x, int y, int w, int h, int r, uint32_t fill, uint32_t border)
{
    fill_round_rect(x, y, w, h, r, border);
    fill_round_rect(x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : 0, fill);
}

/* ------------------------------------------------------------ TrueType text */
/* slot 0: Titillium Web SemiBold (body)  slot 1: Titillium Web Bold (display) */
static unsigned char *g_font_mem[2];
static stbtt_fontinfo g_font[2];
static int g_font_ok;

static unsigned char *read_file_all(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0 || n > 8 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    unsigned char *buf = malloc((size_t)n);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *len = n;
    return buf;
}

static int load_font_slot(int slot, const char *f1, const char *f2, const char *f3)
{
    const char *cands[3] = { f1, f2, f3 };
    for (int i = 0; i < 3; i++) {
        if (!cands[i] || !cands[i][0]) continue;
        long n = 0;
        unsigned char *mem = read_file_all(cands[i], &n);
        if (!mem) continue;
        int off = stbtt_GetFontOffsetForIndex(mem, 0);
        if (off >= 0 && stbtt_InitFont(&g_font[slot], mem, off)) {
            g_font_mem[slot] = mem;
            dlog("font %d: %s (%ld bytes)", slot, cands[i], n);
            return 1;
        }
        free(mem);
    }
    dlog("font %d: not found", slot);
    return 0;
}

static void load_fonts(void)
{
    const char *dir = getenv("CM_FONT_DIR");
    char a[512], b[512];
    a[0] = b[0] = '\0';
    if (dir && *dir) {
        snprintf(a, sizeof a, "%s/TitilliumWeb-SemiBold.ttf", dir);
        snprintf(b, sizeof b, "%s/TitilliumWeb-Bold.ttf", dir);
    }
    int ok0 = load_font_slot(0, a[0] ? a : NULL,
                            "/storage/Launchers/plugin-manager/TitilliumWeb-SemiBold.ttf",
                            "/usr/share/fonts/ttf/LiberationSans-Regular.ttf");
    int ok1 = load_font_slot(1, b[0] ? b : NULL,
                            "/storage/Launchers/plugin-manager/TitilliumWeb-Bold.ttf",
                            "/usr/share/fonts/ttf/LiberationSans-Bold.ttf");
    g_font_ok = ok0 && ok1;
}

static int utf8_next(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    int c = *p++;
    if (c >= 0xC2 && c <= 0xDF && (p[0] & 0xC0) == 0x80) { c = ((c & 0x1F) << 6) | (p[0] & 0x3F); p += 1; }
    else if (c >= 0xE0 && c <= 0xEF && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80) { c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2; }
    else if (c >= 0xF0 && c <= 0xF4 && (p[0] & 0xC0) == 0x80 && (p[1] & 0x80) && (p[2] & 0x80)) { c = ((c & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
    *pp = (const char *)p;
    return c;
}

static float font_scale(int bold, float px) { return stbtt_ScaleForPixelHeight(&g_font[bold ? 1 : 0], px); }
static float font_ascent(int bold, float px) { int a, d, g; stbtt_GetFontVMetrics(&g_font[bold ? 1 : 0], &a, &d, &g); return a * font_scale(bold, px); }

static int ttf_w(const char *s, float px, int bold)
{
    if (!s || !g_font_ok) return 0;
    const stbtt_fontinfo *f = &g_font[bold ? 1 : 0];
    float sc = font_scale(bold, px);
    float w = 0.0f;
    int prev = 0;
    while (*s) {
        int cp = utf8_next(&s);
        int adv, lsb;
        stbtt_GetCodepointHMetrics(f, cp, &adv, &lsb);
        if (prev) w += (float)stbtt_GetCodepointKernAdvance(f, prev, cp) * sc;
        w += (float)adv * sc;
        prev = cp;
    }
    return (int)(w + 0.5f);
}

/* baseline is the text baseline; returns the advance width */
static int ttf_draw(int x, int baseline, const char *s, float px, uint32_t color, int bold)
{
    if (!s || !g_font_ok) return 0;
    const stbtt_fontinfo *f = &g_font[bold ? 1 : 0];
    float sc = font_scale(bold, px);
    float fx = (float)x;
    int prev = 0;
    while (*s) {
        int cp = utf8_next(&s);
        int adv, lsb;
        stbtt_GetCodepointHMetrics(f, cp, &adv, &lsb);
        if (prev) fx += (float)stbtt_GetCodepointKernAdvance(f, prev, cp) * sc;
        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(f, cp, sc, sc, &x0, &y0, &x1, &y1);
        int gw = x1 - x0, gh = y1 - y0;
        if (gw > 0 && gh > 0 && gw < 512 && gh < 512) {
            uint8_t *bmp = malloc((size_t)gw * (size_t)gh);
            if (bmp) {
                stbtt_MakeCodepointBitmap(f, bmp, gw, gh, gw, sc, sc, cp);
                int dx = (int)(fx + 0.5f) + x0, dy = baseline + y0;
                for (int j = 0; j < gh; j++)
                    for (int i = 0; i < gw; i++) {
                        uint8_t a = bmp[j * gw + i];
                        if (a) blend_px(dx + i, dy + j, color, a);
                    }
                free(bmp);
            }
        }
        fx += (float)adv * sc;
        prev = cp;
    }
    return (int)(fx - (float)x + 0.5f);
}

/* draw with the top of the line box at ytop (ascent from the top) */
static int ttf_text(int x, int ytop, const char *s, float px, uint32_t color, int bold)
{
    return ttf_draw(x, (int)lroundf((float)ytop + font_ascent(bold, px)), s, px, color, bold);
}

/* draw truncated with an ellipsis so it fits maxw */
static int ttf_clip(int x, int ytop, int maxw, const char *s, float px, uint32_t color, int bold)
{
    if (!s || !g_font_ok) return 0;
    if (ttf_w(s, px, bold) <= maxw) return ttf_text(x, ytop, s, px, color, bold);
    char tmp[512];
    size_t n = strlen(s);
    if (n >= sizeof tmp) n = sizeof tmp - 1;
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    /* remove whole UTF-8 characters from the end */
    do {
        size_t l = strlen(tmp);
        if (l == 0) break;
        do { l--; } while (l > 0 && ((unsigned char)tmp[l] & 0xC0) == 0x80);
        tmp[l] = '\0';
    } while (strlen(tmp) > 0 && ttf_w(tmp, px, bold) + ttf_w("...", px, bold) > maxw);
    size_t l = strlen(tmp);
    if (l + 4 < sizeof tmp) { memcpy(tmp + l, "...", 4); }
    return ttf_text(x, ytop, tmp, px, color, bold);
}

/* horizontal + vertical centring using the glyph ink bounds */
static void ttf_center(int cx, int cy, const char *s, float px, uint32_t color, int bold)
{
    if (!s || !g_font_ok) return;
    const stbtt_fontinfo *f = &g_font[bold ? 1 : 0];
    float sc = font_scale(bold, px);
    float w = 0.0f;
    int miny = 0, maxy = 0, prev = 0, first = 1;
    const char *p = s;
    while (*p) {
        int cp = utf8_next(&p);
        int adv, lsb;
        stbtt_GetCodepointHMetrics(f, cp, &adv, &lsb);
        if (prev) w += (float)stbtt_GetCodepointKernAdvance(f, prev, cp) * sc;
        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(f, cp, sc, sc, &x0, &y0, &x1, &y1);
        if (y1 > y0) {
            if (first) { miny = y0; maxy = y1; first = 0; }
            else { if (y0 < miny) miny = y0; if (y1 > maxy) maxy = y1; }
        }
        w += (float)adv * sc;
        prev = cp;
    }
    int baseline = first ? cy + (int)(0.34f * px) : cy - (miny + maxy) / 2;
    ttf_draw((int)lroundf((float)cx - w * 0.5f), baseline, s, px, color, bold);
}

/* --------------------------------------------------------------- buttons */
typedef enum {
    BTN_NONE = 0, BTN_PORT_PREV, BTN_PORT_NEXT,
    BTN_CH_MINUS, BTN_CH_PLUS, BTN_CC_MINUS, BTN_CC_PLUS,
    BTN_QLB_MINUS, BTN_QLB_PLUS, BTN_APPLY, BTN_REFRESH, BTN_LEARN
} btn_t;

typedef struct { btn_t id; int x, y, w, h; const char *label; } btn_geom_t;

static btn_geom_t g_btns[] = {
    { BTN_PORT_PREV, 340, 230, 148, 68, "PREV" },
    { BTN_PORT_NEXT, 1072, 230, 148, 68, "NEXT" },
    { BTN_CH_MINUS, 400, 356, 68, 68, "-" },
    { BTN_CH_PLUS, 652, 356, 68, 68, "+" },
    { BTN_CC_MINUS, 840, 356, 68, 68, "-" },
    { BTN_CC_PLUS, 1092, 356, 68, 68, "+" },
    { BTN_QLB_MINUS, 340, 478, 68, 68, "-" },
    { BTN_QLB_PLUS, 560, 478, 68, 68, "+" },
    { BTN_APPLY, 340, 568, 220, 72, "APPLY" },
    { BTN_REFRESH, 576, 568, 170, 72, "REFRESH" },
    { BTN_LEARN, 762, 568, 170, 72, "LEARN" },
    { BTN_NONE, 0, 0, 0, 0, NULL }
};

/* Q-Link base CC helpers: base..base+15, must not include the Crossfader CC */
static int qbase_ok(int base)
{
    if (base < 0 || base > 112) return 0;
    if (g_cc >= base && g_cc <= base + 15) return 0;
    return 1;
}

static int effective_qbase(void)
{
    if (qbase_ok(g_qlink_base)) return g_qlink_base;
    static const int cands[] = {22, 38, 54, 70, 86, 102, 6, 112, 0};
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++)
        if (qbase_ok(cands[i])) return cands[i];
    return 22;
}

static void cycle_qbase(int dir)
{
    int b = effective_qbase();
    for (int i = 0; i < 112; i++) {
        b = (b + dir + 113) % 113;
        if (qbase_ok(b)) { g_qlink_base = b; return; }
    }
}

/* value centred between the arrow buttons, clipped with an ellipsis if too long */
static void value_centered(int cx, int cy, int maxw, const char *s, float px, uint32_t color, int bold)
{
    int w = ttf_w(s, px, bold);
    if (w <= maxw) {
        ttf_center(cx, cy, s, px, color, bold);
    } else {
        ttf_clip(cx - maxw / 2, cy - (int)lroundf(0.42f * px), maxw, s, px, color, bold);
    }
}

/* Open MPC dark palette (tools/catalog_proto/app.css) rendered with Titillium Web. */
static void render(void)
{
    const uint32_t BG = 0x131416, PANEL = 0x1d1e21, PANEL2 = 0x25262a, TILE = 0x2a2b2f,
                   INK = 0xecebe7, MUTED = 0xa3a5ab, LINE = 0x34363b,
                   ACCENT = 0xd63a30, ACCENT_INK = 0xff7a72, GOOD = 0x5cc58a,
                   SIDE = 0x1c1d20, SIDE_INK = 0xf1f0ec, SIDE_MUTED = 0xa4a6ab, SIDE_LINE = 0x34363b,
                   SIDE_ON = 0x2a2b2f, TILE_LINE = 0x3e4046, WARN = 0xe0a100;
    fill_rect(0, 0, PAGE_W, PAGE_H, BG);

    /* ---- sidebar ---- */
    fill_rect(0, 0, 280, PAGE_H, SIDE);
    fill_rect(279, 0, 1, PAGE_H, SIDE_LINE);
    for (int dy = -9; dy <= 9; dy++)
        for (int dx = -9; dx <= 9; dx++)
            if (dx * dx + dy * dy <= 81) put_px(42 + dx, 46 + dy, ACCENT);
    ttf_text(62, 30, "CONTROL MAP", 25, SIDE_INK, 1);
    ttf_text(62, 64, "OPEN MPC", 16, SIDE_MUTED, 0);
    fill_rect(32, 98, 216, 1, SIDE_LINE);
    ttf_text(32, 126, "SETUP", 18, SIDE_MUTED, 0);
    round_rect(24, 154, 232, 54, 10, SIDE_ON, SIDE_ON);
    fill_round_rect(24, 154, 4, 54, 2, ACCENT);
    ttf_text(46, 168, "Control Map", 23, SIDE_INK, 1);
    ttf_text(32, 238, "HOW IT WORKS", 18, SIDE_MUTED, 0);
    ttf_text(32, 270, "1  Pick input port", 20, SIDE_MUTED, 0);
    ttf_text(32, 301, "2  Pick channel / CC", 20, SIDE_MUTED, 0);
    ttf_text(32, 332, "3  Q-Link base CC", 20, SIDE_MUTED, 0);
    ttf_text(32, 363, "4  Press APPLY", 20, SIDE_MUTED, 0);
    ttf_text(32, 394, "5  Reload scripts", 20, SIDE_MUTED, 0);
    ttf_clip(32, 431, 216, "Toggle UNVERIFIED", 19, SIDE_MUTED, 0);
    ttf_clip(32, 459, 216, "CONTROLLER SCRIPTS off", 19, SIDE_MUTED, 0);
    ttf_clip(32, 487, 216, "and on, or restart MPC.", 19, SIDE_MUTED, 0);
    ttf_text(32, 534, "LEARN", 18, SIDE_MUTED, 0);
    ttf_clip(32, 563, 216, "Press LEARN, then move", 20, SIDE_MUTED, 0);
    ttf_clip(32, 591, 216, "a knob or fader. The", 20, SIDE_MUTED, 0);
    ttf_clip(32, 619, 216, "next CC sets channel.", 20, SIDE_MUTED, 0);
    ttf_clip(32, 648, 216, "Reload restarts MPC:", 16, WARN, 1);
    ttf_clip(32, 672, 216, "save your project first!", 16, WARN, 1);
    ttf_clip(32, 696, 216, "Unsaved work is lost.", 16, WARN, 1);
    fill_rect(32, 720, 216, 1, SIDE_LINE);
    ttf_text(32, 738, "MPC OS 3.11+", 17, SIDE_MUTED, 0);
    ttf_text(32, 764, "by Leirrhea", 17, SIDE_MUTED, 0);

    /* ---- main area ---- */
    ttf_text(312, 34, "Control Map", 54, INK, 1);
    ttf_clip(312, 114, 936, "Drive the MPC Project Crossfader and Q-Link 1-16 with MIDI CCs.", 23, MUTED, 0);
    ttf_clip(312, 146, 936, "Apply writes the script into MPC Documents/Devices/MVCControlMap.", 20, MUTED, 0);

    round_rect(312, 186, 936, 464, 12, PANEL, LINE);

    /* port row */
    ttf_text(340, 202, "MIDI INPUT PORT", 20, MUTED, 0);
    value_centered(780, 264, 584, g_port, 34, INK, 0);

    /* channel + CC columns */
    ttf_text(400, 326, "MIDI CHANNEL", 20, MUTED, 0);
    ttf_text(840, 326, "CC NUMBER", 20, MUTED, 0);
    { char v[16]; snprintf(v, sizeof v, "%d", g_channel); ttf_center(560, 390, v, 46, INK, 1); }
    { char v[16]; snprintf(v, sizeof v, "%d", g_cc); ttf_center(1000, 390, v, 46, INK, 1); }

    /* target row */
    ttf_text(340, 448, "QLINK BASE CC", 20, MUTED, 0);
    {
        int qb = effective_qbase();
        char v[16];
        snprintf(v, sizeof v, "%d", qb);
        ttf_center(484, 512, v, 46, INK, 1);
        char info[64];
        snprintf(info, sizeof info, "Q-Links 1-16 = CC %d-%d", qb, qb + 15);
        ttf_text(660, 495, info, 26, INK, 0);
    }

    for (btn_geom_t *b = g_btns; b->label; b++) {
        int apply = b->id == BTN_APPLY;
        int refresh = b->id == BTN_REFRESH;
        int learn = b->id == BTN_LEARN;
        uint32_t fill = apply ? ACCENT : ((refresh || learn) ? PANEL2 : TILE);
        uint32_t border = apply ? ACCENT : (learn && g_learn ? ACCENT : (refresh ? LINE : TILE_LINE));
        round_rect(b->x, b->y, b->w, b->h, 10, fill, border);
        float px = apply ? 28.0f : ((refresh || learn) ? 25.0f : (strlen(b->label) == 1 ? 38.0f : 26.0f));
        ttf_center(b->x + b->w / 2, b->y + b->h / 2, b->label, px,
                   (learn && g_learn) ? ACCENT_INK : INK, 1);
    }

    /* status panel */
    round_rect(312, 672, 700, 92, 10, PANEL2, LINE);
    {
        char line[160];
        const char *p = g_status;
        int y = 688;
        for (int line_no = 0; line_no < 2 && *p; line_no++) {
            const char *nl = strchr(p, '\n');
            size_t take = nl ? (size_t)(nl - p) : strlen(p);
            if (take > sizeof line - 1) take = sizeof line - 1;
            memcpy(line, p, take);
            line[take] = '\0';
            ttf_clip(336, y, 652, line, 21, g_status_ok ? GOOD : ACCENT_INK, 0);
            p += take;
            if (*p == '\n') p++;
            y += 33;
        }
    }

    /* live MIDI input panel (right of the status panel) */
    round_rect(1028, 672, 220, 60, 10, PANEL2, LINE);
    ttf_text(1040, 675, "MIDI INPUT", 16, MUTED, 0);
    if (g_monitor_state < 0) {
        ttf_text(1040, 696, "monitor off", 20, MUTED, 0);
    } else if (g_show_valid) {
        char lv[48];
        snprintf(lv, sizeof lv, "ch %d  CC %d  %d", g_show_ch, g_show_cc, g_show_val);
        ttf_clip(1040, 694, 198, lv, 20, INK, 1);
        fill_rect(1040, 719, 196, 6, LINE);
        int bw = g_show_val * 196 / 127;
        if (bw > 0) fill_rect(1040, 719, bw, 6, g_show_val >= 127 ? GOOD : ACCENT);
    } else {
        ttf_text(1040, 696, "waiting...", 20, MUTED, 0);
    }

    /* EXIT is the shim's own button area: x >= 1065, y >= 738 */
    round_rect(1076, 736, 172, 48, 12, PANEL2, ACCENT);
    ttf_center(1162, 760, "EXIT", 25, ACCENT_INK, 1);
}

/* ------------------------------------------- local state, ports and script */
static void path_join(char *out, size_t outsz, const char *a, const char *b)
{
    snprintf(out, outsz, "%s/%s", a, b);
}

static int write_text(const char *path, const char *data)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t n = strlen(data);
    int ok = (fwrite(data, 1, n, f) == n);
    fclose(f);
    return ok;
}

static int mkdir_p(const char *path)
{
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0775) != 0 && errno != EEXIST) { /* keep trying below */ }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0775) != 0 && errno != EEXIST) return 0;
    return 1;
}

static void load_state_file(void)
{
    FILE *f = fopen(g_state_path, "rb");
    if (!f) return;
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *v = eq + 1;
        size_t l = strlen(v);
        while (l > 0 && (v[l - 1] == '\r' || v[l - 1] == ' ')) l--;
        char val[PORT_LEN];
        size_t cp = l < sizeof val - 1 ? l : sizeof val - 1;
        memcpy(val, v, cp);
        val[cp] = '\0';
        if (strcmp(line, "channel") == 0) {
            int x = atoi(val);
            if (x >= 1 && x <= 16) g_channel = x;
        } else if (strcmp(line, "cc") == 0) {
            int x = atoi(val);
            if (x >= 0 && x <= 127) g_cc = x;
        } else if (strcmp(line, "target") == 0) {
            int x = atoi(val);
            if (x >= 0 && x <= 16) g_target = x;
        } else if (strcmp(line, "qlink_base") == 0) {
            int x = atoi(val);
            if (x >= 0 && x <= 112) g_qlink_base = x;
        } else if (strcmp(line, "port") == 0 && val[0]) {
            snprintf(g_port, sizeof g_port, "%s", val);
        }
    }
}

static void save_state_file(void)
{
    char buf[512];
    snprintf(buf, sizeof buf, "channel=%d\ncc=%d\ntarget=%d\nqlink_base=%d\nport=%s\n", g_channel, g_cc, g_target, g_qlink_base, g_port);
    write_text(g_state_path, buf);
}

static void unescape_xml(char *dst, size_t dstsz, const char *src, size_t srclen)
{
    size_t o = 0;
    for (size_t i = 0; i < srclen && o + 1 < dstsz; ) {
        if (src[i] == '&') {
            if (strncmp(src + i, "&quot;", 6) == 0) { dst[o++] = '"'; i += 6; continue; }
            if (strncmp(src + i, "&#10;", 5) == 0) { dst[o++] = '\n'; i += 5; continue; }
            if (strncmp(src + i, "&#13;", 5) == 0) { dst[o++] = '\r'; i += 5; continue; }
            if (strncmp(src + i, "&#9;", 4) == 0) { dst[o++] = '\t'; i += 4; continue; }
            if (strncmp(src + i, "&amp;", 5) == 0) { dst[o++] = '&'; i += 5; continue; }
            if (strncmp(src + i, "&lt;", 4) == 0) { dst[o++] = '<'; i += 4; continue; }
            if (strncmp(src + i, "&gt;", 4) == 0) { dst[o++] = '>'; i += 4; continue; }
        }
        dst[o++] = src[i++];
    }
    dst[o] = '\0';
}

static void add_port(const char *name)
{
    char tmp[PORT_LEN];
    size_t j = 0;
    for (const char *p = name; *p && j + 1 < sizeof tmp; p++) {
        if (*p == '\n' || *p == '\r' || *p == '=') continue;
        tmp[j++] = *p;
    }
    while (j > 0 && tmp[j - 1] == ' ') j--;
    tmp[j] = '\0';
    if (j == 0) return;
    for (int i = 0; i < g_nports && i < MAX_PORTS; i++)
        if (strcmp(g_ports[i], tmp) == 0) return;
    if (g_nports < MAX_PORTS) {
        snprintf(g_ports[g_nports], PORT_LEN, "%s", tmp);
        g_nports++;
    }
}

/* MIDI input ports: names from MPC.settings (MidiDevices.Table) + known fallbacks */
static void read_settings_ports(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 8 * 1024 * 1024) { fclose(f); return; }
    char *raw = malloc((size_t)sz + 1);
    if (!raw) { fclose(f); return; }
    fseek(f, 0, SEEK_SET);
    size_t got = fread(raw, 1, (size_t)sz, f);
    fclose(f);
    raw[got] = '\0';
    char *key = strstr(raw, "MidiDevices.Table");
    if (key) {
        char *v = strstr(key, "val=\"");
        if (v) {
            v += 5;
            char *end = strchr(v, '"');
            if (end) {
                size_t ulen = (size_t)(end - v);
                char *un = malloc(ulen + 1);
                if (un) {
                    unescape_xml(un, ulen + 1, v, ulen);
                    for (char *p = un; (p = strstr(p, "\"deviceName\"")) != NULL; ) {
                        p += 12;
                        p = strchr(p, ':');
                        if (!p) break;
                        p++;
                        while (*p == ' ' || *p == '\t') p++;
                        if (*p != '"') break;
                        p++;
                        char *e = strchr(p, '"');
                        if (!e) break;
                        char nm[PORT_LEN];
                        size_t l = (size_t)(e - p);
                        if (l >= sizeof nm) l = sizeof nm - 1;
                        memcpy(nm, p, l);
                        nm[l] = '\0';
                        add_port(nm);
                        p = e + 1;
                    }
                    free(un);
                }
            }
        }
    }
    free(raw);
}

static void collect_ports(void)
{
    static const char *fallbacks[] = {
        "Pitch to MIDI",
        "MPC One + MPC Studio Live MIDI Port",
        "MPC One MIDI MPC Studio Live MIDI Port",
        "Control Map Test Out",
        "MPC Live II MPC MIDI Port A",
        "MPC Live II MPC MIDI Port B",
        "MPC Key 37 MPC MIDI Port A",
        "MPC Key 61 MPC MIDI Port A",
        "MPC Live Controller MPC MIDI Port A",
        "MPC Live Controller MPC MIDI Port B",
        "MPC X Controller MPC MIDI Port A",
        "MPC X Controller MPC MIDI Port B",
        "MPC X Controller MPC MIDI Port C",
        "MPC X Controller MPC MIDI Port D",
        "Akai Pro Force MIDI Port",
        NULL
    };
    static const char *settings_paths[] = {
        "/data/Settings/MPC/MPC.settings",
        "/media/az01-internal/Settings/MPC/MPC.settings",
        "/nvme/Settings/MPC/MPC.settings",
        "/sdcard/Settings/MPC/MPC.settings",
        NULL
    };
    g_nports = 0;
    add_port("Pitch to MIDI");
    for (int i = 0; settings_paths[i]; i++) {
        FILE *probe = fopen(settings_paths[i], "rb");
        if (!probe) continue;
        fclose(probe);
        read_settings_ports(settings_paths[i]);
        break;
    }
    /* live devices MPC has discovered at runtime (newly plugged controllers etc.) */
    pthread_mutex_lock(&g_live_mu);
    for (int i = 0; i < g_live_nports && i < MAX_PORTS; i++) add_port(g_live_ports[i]);
    pthread_mutex_unlock(&g_live_mu);
    for (int i = 0; fallbacks[i]; i++) add_port(fallbacks[i]);
}

static int find_content_root(char *out, size_t outsz)
{
    static const char *roots[] = {"/storage", "/nvme", "/sdcard", "/data", "/media/az01-internal", NULL};
    for (int i = 0; roots[i]; i++) {
        char p[256];
        snprintf(p, sizeof p, "%s/MPC Documents", roots[i]);
        DIR *d = opendir(p);
        if (d) {
            closedir(d);
            snprintf(out, outsz, "%s", roots[i]);
            return 1;
        }
    }
    return 0;
}

/* Writes the generated controller script into Devices/MVCControlMap. */
static int generate_script(int channel, int cc, int target, const char *port_name, char *dir_out, size_t dir_sz, char *err, size_t errsz)
{
    char root[256];
    if (!find_content_root(root, sizeof root)) {
        snprintf(err, errsz, "no 'MPC Documents' folder found");
        return 0;
    }
    char dir[600];
    snprintf(dir, sizeof dir, "%s/MPC Documents/Devices/%s", root, SCRIPT_DIR);
    if (!mkdir_p(dir)) {
        snprintf(err, errsz, "cannot create %s", dir);
        return 0;
    }
    collect_ports();
    int found = 0;
    for (int i = 0; i < g_nports && i < MAX_PORTS; i++)
        if (strcmp(g_ports[i], port_name) == 0) found = 1;
    if (!found) {
        snprintf(err, errsz, "input port not found: %s", port_name);
        return 0;
    }

    char buf[2048];
    snprintf(buf, sizeof buf,
        "[info]\ndevice=MVC Control Map\nmanufacturer=Leirrhea\nscript=%s.lua\nscriptVersion=1.0\ninput=%s\n",
        SCRIPT_BASE, port_name);
    char ini_path[700];
    path_join(ini_path, sizeof ini_path, dir, SCRIPT_BASE ".ini");
    if (!write_text(ini_path, buf)) {
        snprintf(err, errsz, "cannot write %s", ini_path);
        return 0;
    }
    char lua_path[700];
    path_join(lua_path, sizeof lua_path, dir, SCRIPT_BASE ".lua");
    FILE *f = fopen(lua_path, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot write %s", lua_path);
        return 0;
    }
    (void)target;
    int ch0 = channel - 1;
    /* default CC map: crossfader on the configured CC; Q-Link 1..16 on CC 22..37
     * (or 38..53 if the crossfader CC falls inside 22..37) */
    int qbase = effective_qbase();
    fprintf(f,
        "-- %s.lua - generated by MPC Control Map\n"
        "-- Crossfader: script CC (CROSSFADER_CC); Q-Link 1-16: native absolute-CC mapping (QLINK_BASE_CC .. +15).\n"
        "local DEVICE = \"%s\"\n"
        "local CHANNEL0 = %d\n"
        "local CROSSFADER_CC = %d\n"
        "local QLINK_BASE_CC = %d\n"
        "local function log(s) print(\"%s: \" .. tostring(s)) end\n"
        "function %s.OnLoad()\n"
        "    %s.mappings.script.AddCCToScript(CHANNEL0, CROSSFADER_CC)\n"
        "    local ql = %s.mappings.controlSurface.qlinks\n"
        "    for i = 0, 15 do ql.AddAbsoluteCCToQLink(CHANNEL0, QLINK_BASE_CC + i, i) end\n"
        "    log(string.format(\"ready channel=%%d crossfader=CC%%d qlinks=CC%%d-%%d\", CHANNEL0 + 1, CROSSFADER_CC, QLINK_BASE_CC, QLINK_BASE_CC + 15))\n"
        "    pcall(function() mpc.ui.ShowTUIFeedback(\"Control Map: ch \" .. (CHANNEL0 + 1) .. \" | Crossfader CC\" .. CROSSFADER_CC .. \" | Q-Links CC\" .. QLINK_BASE_CC .. \"-\" .. (QLINK_BASE_CC + 15)) end)\n"
        "end\n"
        "function %s.OnUnload()\n"
        "    pcall(function()\n"
        "        %s.mappings.script.RemoveCCToScript(CHANNEL0, CROSSFADER_CC)\n"
        "        local ql = %s.mappings.controlSurface.qlinks\n"
        "        for i = 0, 15 do pcall(function() ql.RemoveAbsoluteCCToQLink(CHANNEL0, QLINK_BASE_CC + i, i) end) end\n"
        "    end)\n"
        "end\n"
        "function %s.HandleMIDICC(channel, cc, value)\n"
        "    if channel == CHANNEL0 and cc == CROSSFADER_CC then\n"
        "        local ok, err = pcall(function()\n"
        "            mpc.force.crossfader.Move(value / 127.0)\n"
        "        end)\n"
        "        if not ok then log(err) end\n"
        "    end\n"
        "end\n"
        "function %s.HandleMIDINoteOn(channel, note, velocity) end\n"
        "function %s.HandleMIDINoteOff(channel, note, velocity) end\n"
        "function %s.HandleMIDISysex(sysexChars) end\n"
        "function %s.HandleTimer() end\n",
        SCRIPT_BASE, SCRIPT_BASE, ch0, cc, qbase, SCRIPT_BASE,
        SCRIPT_BASE, SCRIPT_BASE, SCRIPT_BASE, SCRIPT_BASE,
        SCRIPT_BASE, SCRIPT_BASE, SCRIPT_BASE, SCRIPT_BASE, SCRIPT_BASE, SCRIPT_BASE, SCRIPT_BASE);
    fclose(f);
    snprintf(dir_out, dir_sz, "%s", dir);
    return 1;
}

static void refresh_state(void)
{
    collect_ports();
    load_state_file();
    int found = 0;
    for (int i = 0; i < g_nports; i++) if (strcmp(g_ports[i], g_port) == 0) found = 1;
    if (!found && g_nports > 0) snprintf(g_port, sizeof g_port, "%s", g_ports[0]);
    g_learn = 0;
    g_qlink_base = effective_qbase();
    int qbase = effective_qbase();
    snprintf(g_status, sizeof g_status, "Ready. %d input ports found. Crossfader CC %d, Q-Links CC %d-%d.\nPress APPLY to save, then reload scripts.", g_nports, g_cc, qbase, qbase + 15);
    g_status_ok = 1;
}

static void apply_state(void)
{
    g_learn = 0;
    save_state_file();
    char err[256] = "unknown error";
    char dir[700];
    if (!generate_script(g_channel, g_cc, g_target, g_port, dir, sizeof dir, err, sizeof err)) {
        snprintf(g_status, sizeof g_status, "Error: %s", err);
        g_status_ok = 0;
        return;
    }
    int qbase = effective_qbase();
    snprintf(g_status, sizeof g_status, "Saved. Crossfader CC %d, Q-Links CC %d-%d.\nNow toggle UNVERIFIED CONTROLLER SCRIPTS or restart MPC.",
             g_cc, qbase, qbase + 15);
    g_status_ok = 1;
    dlog("apply: port=%s ch=%d cc=%d target=%d dir=%s", g_port, g_channel, g_cc, g_target, dir);
}

/* ------------------------------------------------------------- MIDI monitor */
/* Minimal ALSA sequencer ABI (from alsa/seq.h + seq_event.h, libasound 1.2.11),
 * loaded with dlopen("libasound.so.2") so there is no link-time dependency. */
typedef struct snd_seq snd_seq_t;
typedef struct snd_seq_addr { unsigned char client, port; } snd_seq_addr_t;
typedef struct snd_seq_ev_note { unsigned char channel, note, velocity, off_velocity; unsigned int duration; } snd_seq_ev_note_t;
typedef struct snd_seq_ev_ctrl { unsigned char channel; unsigned char unused[3]; unsigned int param; signed int value; } snd_seq_ev_ctrl_t;
typedef struct snd_seq_ev_raw8 { unsigned char d[12]; } snd_seq_ev_raw8_t;
typedef struct snd_seq_ev_raw32 { unsigned int d[3]; } snd_seq_ev_raw32_t;
struct snd_seq_ev_ext { unsigned int len; void *ptr; } __attribute__((packed));
typedef struct snd_seq_ev_ext snd_seq_ev_ext_t;
typedef struct snd_seq_result { int event, result; } snd_seq_result_t;
typedef struct snd_seq_queue_skew { unsigned int value, base; } snd_seq_queue_skew_t;
typedef struct snd_seq_ev_queue_control {
    unsigned char queue;
    unsigned char unused[3];
    union { signed int value; unsigned int tick; struct { unsigned int tv_sec, tv_nsec; } time;
            unsigned int position; snd_seq_queue_skew_t skew; unsigned int d32[2]; unsigned char d8[8]; } param;
} snd_seq_ev_queue_control_t;
typedef struct snd_seq_connect { snd_seq_addr_t sender, dest; } snd_seq_connect_t;
typedef union snd_seq_event_data {
    snd_seq_ev_note_t note; snd_seq_ev_ctrl_t control; snd_seq_ev_raw8_t raw8; snd_seq_ev_raw32_t raw32;
    snd_seq_ev_ext_t ext; snd_seq_ev_queue_control_t queue; unsigned int tick;
    struct { unsigned int tv_sec, tv_nsec; } time; snd_seq_addr_t addr; snd_seq_connect_t connect; snd_seq_result_t result;
} snd_seq_event_data_t;
typedef struct snd_seq_event {
    unsigned char type, flags, tag, queue;
    union { unsigned int tick; struct { unsigned int tv_sec, tv_nsec; } time; } time;
    snd_seq_addr_t source, dest;
    snd_seq_event_data_t data;
} snd_seq_event_t;

#define SEQ_OPEN_INPUT 2
#define SEQ_CAP_READ (1u << 0)
#define SEQ_CAP_WRITE (1u << 1)
#define SEQ_CAP_SUBS_READ (1u << 5)
#define SEQ_CAP_SUBS_WRITE (1u << 6)
#define SEQ_TYPE_MIDI_GENERIC (1u << 1)
#define SEQ_TYPE_APPLICATION (1u << 20)
#define SEQ_EVENT_CONTROLLER 10
#define MON_MAX_SUBS 64

typedef struct {
    int (*open)(snd_seq_t **, const char *, int, int);
    int (*close)(snd_seq_t *);
    int (*set_name)(snd_seq_t *, const char *);
    int (*simple_port)(snd_seq_t *, const char *, unsigned int, unsigned int);
    int (*connect_from)(snd_seq_t *, int, int, int);
    int (*event_input)(snd_seq_t *, snd_seq_event_t **);
    int (*input_pending)(snd_seq_t *, int);
    int (*client_id)(snd_seq_t *);
    int (*cinfo_malloc)(void **);
    void (*cinfo_free)(void *);
    int (*cinfo_client)(const void *);
    const char *(*cinfo_name)(const void *);
    void (*cinfo_set_client)(void *, int);
    int (*next_client)(snd_seq_t *, void *);
    int (*pinfo_malloc)(void **);
    void (*pinfo_free)(void *);
    void (*pinfo_set_client)(void *, int);
    void (*pinfo_set_port)(void *, int);
    const char *(*pinfo_name)(const void *);
    unsigned int (*pinfo_caps)(const void *);
    int (*pinfo_client)(const void *);
    int (*pinfo_port)(const void *);
    int (*next_port)(snd_seq_t *, void *);
    int (*polldesc)(snd_seq_t *, struct pollfd *, unsigned int, short);
} seq_api_t;

static snd_seq_addr_t g_subs[MON_MAX_SUBS];
static int g_nsubs = 0;

static void mon_scan(seq_api_t *a, snd_seq_t *seq, int myport, int me)
{
    void *ci = NULL, *pi = NULL;
    if (a->cinfo_malloc(&ci) < 0 || a->pinfo_malloc(&pi) < 0) return;
    /* Rebuild the source list every scan: client ids can be reused after a
     * controller is unplugged/replugged, so stale entries must not block a
     * fresh connect_from. Duplicate connect_from is harmless. */
    snd_seq_addr_t old[MON_MAX_SUBS];
    int old_n = g_nsubs;
    memcpy(old, g_subs, sizeof(snd_seq_addr_t) * (size_t)old_n);
    g_nsubs = 0;
    /* collect the MIDI input device names MPC exposes as its own client ports
     * (client name "MPC <version>"; caps WRITE only = device input) */
    char live[MAX_PORTS][PORT_LEN];
    int nlive = 0;
    a->cinfo_set_client(ci, -1);
    while (a->next_client(seq, ci) >= 0) {
        int cl = a->cinfo_client(ci);
        if (cl == 0 || cl == me) continue;
        const char *cname = a->cinfo_name ? a->cinfo_name(ci) : NULL;
        int is_mpc_app = cname && strncmp(cname, "MPC ", 4) == 0 && cname[4] >= '0' && cname[4] <= '9';
        a->pinfo_set_client(pi, cl);
        a->pinfo_set_port(pi, -1);
        while (a->next_port(seq, pi) >= 0) {
            int pc = a->pinfo_client(pi), pp = a->pinfo_port(pi);
            unsigned int caps = a->pinfo_caps(pi);
            if (is_mpc_app && (caps & SEQ_CAP_WRITE) && !(caps & SEQ_CAP_READ) && nlive < MAX_PORTS) {
                const char *nm = a->pinfo_name(pi);
                if (nm && *nm) {
                    int dup = 0;
                    for (int i = 0; i < nlive; i++) if (strcmp(live[i], nm) == 0) dup = 1;
                    if (!dup) snprintf(live[nlive++], PORT_LEN, "%s", nm);
                }
            }
            if (!((caps & SEQ_CAP_READ) && (caps & SEQ_CAP_SUBS_READ))) continue;
            if (pc == me || pc == 0) continue;
            int rc = a->connect_from(seq, myport, pc, pp);
            int was_old = 0;
            for (int i = 0; i < old_n; i++)
                if (old[i].client == pc && old[i].port == pp) was_old = 1;
            if (rc == 0 && !was_old) {
                const char *nm = a->pinfo_name(pi);
                dlog("monitor: subscribed %d:%d '%s'", pc, pp, nm ? nm : "");
            }
            if (g_nsubs < MON_MAX_SUBS) {
                g_subs[g_nsubs].client = (unsigned char)pc;
                g_subs[g_nsubs].port = (unsigned char)pp;
                g_nsubs++;
            }
        }
    }
    pthread_mutex_lock(&g_live_mu);
    int changed = nlive != g_live_nports;
    if (!changed) {
        for (int i = 0; i < nlive; i++) if (strcmp(live[i], g_live_ports[i]) != 0) changed = 1;
    }
    if (changed) {
        memcpy(g_live_ports, live, sizeof(g_live_ports));
        g_live_nports = nlive;
        dlog("monitor: live MPC input ports=%d (new list for port picker)", nlive);
    }
    pthread_mutex_unlock(&g_live_mu);
    a->cinfo_free(ci);
    a->pinfo_free(pi);
}

static void *midi_monitor(void *arg)
{
    (void)arg;
    seq_api_t api;
    memset(&api, 0, sizeof api);
    void *h = dlopen("libasound.so.2", RTLD_NOW);
    if (!h) {
        dlog("monitor: dlopen(libasound.so.2) failed: %s", dlerror());
        g_monitor_state = -1;
        g_dirty = 1;
        return NULL;
    }
#define DSYM(field, sym) do { *(void **)(&api.field) = dlsym(h, sym); if (!api.field) { dlog("monitor: missing %s", sym); ok = 0; } } while (0)
    int ok = 1;
    DSYM(open, "snd_seq_open"); DSYM(close, "snd_seq_close"); DSYM(set_name, "snd_seq_set_client_name");
    DSYM(simple_port, "snd_seq_create_simple_port"); DSYM(connect_from, "snd_seq_connect_from");
    DSYM(event_input, "snd_seq_event_input"); DSYM(input_pending, "snd_seq_event_input_pending");
    DSYM(client_id, "snd_seq_client_id"); DSYM(cinfo_malloc, "snd_seq_client_info_malloc");
    DSYM(cinfo_free, "snd_seq_client_info_free"); DSYM(cinfo_client, "snd_seq_client_info_get_client");
    DSYM(cinfo_name, "snd_seq_client_info_get_name");
    DSYM(cinfo_set_client, "snd_seq_client_info_set_client"); DSYM(next_client, "snd_seq_query_next_client");
    DSYM(pinfo_malloc, "snd_seq_port_info_malloc"); DSYM(pinfo_free, "snd_seq_port_info_free");
    DSYM(pinfo_set_client, "snd_seq_port_info_set_client"); DSYM(pinfo_set_port, "snd_seq_port_info_set_port");
    DSYM(pinfo_name, "snd_seq_port_info_get_name"); DSYM(pinfo_caps, "snd_seq_port_info_get_capability");
    DSYM(pinfo_client, "snd_seq_port_info_get_client"); DSYM(pinfo_port, "snd_seq_port_info_get_port");
    DSYM(next_port, "snd_seq_query_next_port"); DSYM(polldesc, "snd_seq_poll_descriptors");
#undef DSYM
    if (!ok) { dlclose(h); g_monitor_state = -1; g_dirty = 1; return NULL; }

    snd_seq_t *seq = NULL;
    if (api.open(&seq, "default", SEQ_OPEN_INPUT, 0) < 0 || !seq) {
        dlog("monitor: snd_seq_open failed");
        dlclose(h);
        g_monitor_state = -1;
        g_dirty = 1;
        return NULL;
    }
    api.set_name(seq, "Control Map");
    int myport = api.simple_port(seq, "In", SEQ_CAP_WRITE | SEQ_CAP_SUBS_WRITE,
                                 SEQ_TYPE_APPLICATION | SEQ_TYPE_MIDI_GENERIC);
    int me = api.client_id(seq);
    if (myport < 0) {
        dlog("monitor: create port failed");
        api.close(seq);
        dlclose(h);
        g_monitor_state = -1;
        g_dirty = 1;
        return NULL;
    }
    g_nsubs = 0;
    mon_scan(&api, seq, myport, me);
    dlog("monitor: ready client=%d port=%d subs=%d", me, myport, g_nsubs);
    g_monitor_state = 1;
    g_dirty = 1;

    time_t last_scan = time(NULL);
    while (!g_stop_monitor) {
        struct pollfd pfds[4];
        int n = api.polldesc(seq, pfds, 4, POLLIN);
        if (n > 4) n = 4;
        if (n > 0) poll(pfds, (nfds_t)n, 250);
        else usleep(250000);
        while (api.input_pending(seq, 1) > 0) {
            snd_seq_event_t *ev = NULL;
            int er = api.event_input(seq, &ev);
            if (er < 0 || !ev) break;
            if (ev->type == SEQ_EVENT_CONTROLLER) {
                /* only count events coming from a source we monitor (not MPC's own outbound feed) */
                int from_sub = 0;
                for (int i = 0; i < g_nsubs; i++)
                    if (g_subs[i].client == ev->source.client && g_subs[i].port == ev->source.port) from_sub = 1;
                if (!from_sub) continue;
                int ch = (int)ev->data.control.channel + 1;
                int cc = (int)ev->data.control.param;
                int val = (int)ev->data.control.value;
                if (ch >= 1 && ch <= 16 && cc >= 0 && cc <= 127) {
                    g_live_ch = ch;
                    g_live_cc = cc;
                    g_live_val = val;
                    g_live_seq = g_live_seq + 1;
                }
            }
        }
        time_t now = time(NULL);
        if (now != last_scan) {
            last_scan = now;
            if ((now & 1) == 0) mon_scan(&api, seq, myport, me);
        }
    }
    api.close(seq);
    dlclose(h);
    return NULL;
}


static void cycle_port(int dir)
{
    if (g_nports <= 0) return;
    int idx = 0;
    for (int i = 0; i < g_nports; i++) if (strcmp(g_ports[i], g_port) == 0) { idx = i; break; }
    idx = (idx + dir + g_nports) % g_nports;
    snprintf(g_port, sizeof g_port, "%s", g_ports[idx]);
}

static void on_tap(int x, int y)
{
    for (btn_geom_t *b = g_btns; b->label; b++) {
        if (x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h) {
            switch (b->id) {
            case BTN_PORT_PREV: g_learn = 0; cycle_port(-1); break;
            case BTN_PORT_NEXT: g_learn = 0; cycle_port(1); break;
            case BTN_CH_MINUS: g_learn = 0; if (g_channel > 1) g_channel--; break;
            case BTN_CH_PLUS: g_learn = 0; if (g_channel < 16) g_channel++; break;
            case BTN_CC_MINUS: g_learn = 0; if (g_cc > 0) g_cc--; g_qlink_base = effective_qbase(); break;
            case BTN_CC_PLUS: g_learn = 0; if (g_cc < 127) g_cc++; g_qlink_base = effective_qbase(); break;
            case BTN_QLB_MINUS: g_learn = 0; cycle_qbase(-1); break;
            case BTN_QLB_PLUS: g_learn = 0; cycle_qbase(1); break;
            case BTN_APPLY: apply_state(); break;
            case BTN_REFRESH: refresh_state(); break;
            case BTN_LEARN:
                if (g_learn) {
                    g_learn = 0;
                    snprintf(g_status, sizeof g_status, "Learn cancelled.");
                    g_status_ok = 0;
                } else if (g_monitor_state != 1) {
                    snprintf(g_status, sizeof g_status, "MIDI monitor is unavailable (libasound / ALSA sequencer).");
                    g_status_ok = 0;
                } else {
                    g_learn = 1;
                    snprintf(g_status, sizeof g_status, "LEARN: move a knob or fader on the selected input.\nThe next CC sets channel and CC number.");
                    g_status_ok = 1;
                }
                break;
            default: break;
            }
            g_dirty = 1;
            return;
        }
    }
}

/* --------------------------------------------------------------------- main */
int main(void)
{
    mkdir(PAGE_DIR, 0755);
    const char *gate = PAGE_DIR "/open";
    const char *sock_path = PAGE_DIR "/input.sock";
    const char *raw_path = PAGE_DIR "/frame.raw";
    unlink(PAGE_DIR "/frame.png");

    load_fonts();
    if (!g_font_ok) {
        dlog("cannot load Titillium Web fonts (set CM_FONT_DIR)");
        remove(gate);
        return 1;
    }
    const char *sp = getenv("CM_STATE");
    if (sp && *sp) snprintf(g_state_path, sizeof g_state_path, "%s", sp);
    dlog("state file %s", g_state_path);
    refresh_state();
    render();

    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    unlink(sock_path);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { close(s); return 1; }

    dlog("start, port=%s ch=%d cc=%d target=%d ports=%d", g_port, g_channel, g_cc, g_target, g_nports);
    pm_raw_file_t *raw = raw_open(raw_path);
    dlog("raw=%p errno=%d size=%zu", (void *)raw, errno, sizeof(pm_raw_file_t));

    int g = open(gate, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (g >= 0) close(g);

    if (raw) { int n = pm_raw_put(raw, g_fb, g_was, PAGE_W, PAGE_H, 1); dlog("first put cells=%d", n); g_all = 0; g_dirty = 0; }

    pthread_t mon_th;
    if (pthread_create(&mon_th, NULL, midi_monitor, NULL) == 0) pthread_detach(mon_th);
    else dlog("monitor: pthread_create failed");

    time_t last_hb = 0;
    for (;;) {
        struct pollfd p = { .fd = s, .events = POLLIN };
        int r = poll(&p, 1, 250);
        if (r > 0 && (p.revents & POLLIN)) {
            char buf[128];
            for (;;) {
                ssize_t n = recv(s, buf, sizeof buf - 1, MSG_DONTWAIT);
                if (n <= 0) break;
                buf[n] = '\0';
                int x, y;
                if (sscanf(buf, "down %d %d", &x, &y) == 2) on_tap(x, y);
                else if (!strcmp(buf, "leave")) { g_dirty = -1; break; }
                else if (sscanf(buf, "size %d %d", &x, &y) == 2) { /* page shown */ }
            }
        }
        /* MIDI monitor -> live panel + LEARN capture */
        int ls = g_live_seq;
        if (ls != g_live_seen) {
            g_live_seen = ls;
            int ch = g_live_ch, cc = g_live_cc, val = g_live_val;
            g_show_valid = 1;
            g_show_ch = ch;
            g_show_cc = cc;
            g_show_val = val;
            if (g_learn) {
                g_learn = 0;
                g_channel = ch;
                g_cc = cc;
                snprintf(g_status, sizeof g_status, "Learned: MIDI channel %d, CC %d (last value %d).\nPress APPLY to save the mapping.", ch, cc, val);
                g_status_ok = 1;
                dlog("learned ch=%d cc=%d val=%d", ch, cc, val);
            }
            g_dirty = 1;
        }
        if (g_dirty == -1) break;
        time_t now = time(NULL);
        if (now != last_hb) {
            last_hb = now;
            if (access(gate, F_OK) != 0) break;   /* EXIT on the page: the shim removed the gate */
            utimensat(AT_FDCWD, gate, NULL, 0);
        }
        if (g_dirty) {
            g_dirty = 0;
            render();
            if (raw) { int n = pm_raw_put(raw, g_fb, g_was, PAGE_W, PAGE_H, g_all); g_all = 0; dlog("put cells=%d", n); }
        }
    }
    g_stop_monitor = 1;
    unlink(gate);
    unlink(sock_path);
    if (raw) munmap(raw, sizeof(*raw));
    close(s);
    return 0;
}
