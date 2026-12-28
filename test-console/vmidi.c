/*
 * vmidi.c - Control Map test rig: a virtual ALSA MIDI source + localhost web console.
 *
 * Runs on the MPC (armv7/arm64): creates an ALSA sequencer client
 * "Control Map Test" with an output port "Out". MPC discovers it like any
 * external controller and exposes it as the MIDI input "Control Map Test Out".
 * The Control Map app's monitor/LEARN picks it up, and a controller script
 * generated with input=Control Map Test Out receives the CCs sent from here.
 *
 * HTTP API on 127.0.0.1:6732 (reachable from the PC via SSH tunnel):
 *   GET  /            test console page (page.html next to the binary)
 *   GET  /api/state   current Control Map app state + generated script + counters
 *   POST /api/cc      {"channel":1-16,"cc":0-127,"value":0-127} -> sends CC
 *
 * Build: see build_vmidi.py (zig armv7 + arm64).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HTTP_PORT 6732
#define MAXBUF 65536

#define APP_STATE_PATH "/storage/Launchers/control-map/state.conf"
#define SCRIPT_INI "/storage/MPC Documents/Devices/MVCControlMap/mvccontrolmap.ini"
#define SCRIPT_LUA "/storage/MPC Documents/Devices/MVCControlMap/mvccontrolmap.lua"
#define SCRIPT_BASE "mvccontrolmap"
#define SCRIPT_DIR "MVCControlMap"

static char g_dir[512] = "/storage/control-map-test";
static int read_text(const char *path, char *buf, size_t maxsz);

/* ------------------------------------------------------- debug / event log */
/* ring buffer of recent events (errors, warnings, target switches, reloads);
 * also written to /tmp/cm_vmidi.log and served at GET /api/debug */
typedef struct { time_t t; int level; char msg[200]; } vmidi_ev_t;
#define EV_MAX 80
static vmidi_ev_t g_ev[EV_MAX];
static int g_ev_n, g_ev_head;
static pthread_mutex_t g_ev_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_reloading = 0;
static volatile int g_needs_reload = 0;   /* script/state changed since last MPC reload */
static volatile int g_written_target = -1; /* last target written by this daemon (-1 unknown) */
static volatile int g_reload_target = -1;  /* target written when the reload started */
static volatile int g_loaded_target = -1;  /* target the MPC loaded at the last successful reload */
static unsigned int g_loaded_hash = 0;     /* FNV of the .lua loaded at the last successful reload */
static unsigned int g_reload_hash = 0;     /* .lua hash captured when the reload started */

/* hash of the generated .lua so the UI knows whether the MPC has the current script */
static unsigned int fnv1a(const char *s)
{
    unsigned int h = 2166136261u;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 16777619u; }
    return h;
}

static unsigned int script_hash(void)
{
    char buf[8192];
    if (read_text(SCRIPT_LUA, buf, sizeof buf) <= 0) return 0;
    return fnv1a(buf);
}

static void add_event(int level, const char *fmt, ...)
{
    vmidi_ev_t e;
    memset(&e, 0, sizeof e);
    e.t = time(NULL);
    e.level = level;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e.msg, sizeof e.msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_ev_mu);
    g_ev[g_ev_head] = e;
    g_ev_head = (g_ev_head + 1) % EV_MAX;
    if (g_ev_n < EV_MAX) g_ev_n++;
    pthread_mutex_unlock(&g_ev_mu);
    const char *lv = level == 2 ? "ERROR" : (level == 1 ? "WARN" : "INFO");
    FILE *f = fopen("/tmp/cm_vmidi.log", "a");
    if (f) {
        struct tm tmv;
        localtime_r(&e.t, &tmv);
        fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d %s %s\n", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                tmv.tm_hour, tmv.tm_min, tmv.tm_sec, lv, e.msg);
        fclose(f);
    }
}

/* ------------------------------------------------------------- ALSA seq */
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
typedef struct snd_seq_ev_queue_control { unsigned char queue; unsigned char unused[3];
    union { signed int value; unsigned int tick; struct { unsigned int tv_sec, tv_nsec; } time; unsigned int position;
            snd_seq_queue_skew_t skew; unsigned int d32[2]; unsigned char d8[8]; } param; } snd_seq_ev_queue_control_t;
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

typedef struct {
    int (*open)(snd_seq_t **, const char *, int, int);
    int (*close)(snd_seq_t *);
    int (*set_name)(snd_seq_t *, const char *);
    int (*simple_port)(snd_seq_t *, const char *, unsigned int, unsigned int);
    int (*client_id)(snd_seq_t *);
    int (*out_direct)(snd_seq_t *, snd_seq_event_t *);
    int (*drain)(snd_seq_t *);
    const char *(*strerror_)(int);
} alsa_api_t;

static alsa_api_t A;
static snd_seq_t *g_seq;
static int g_client = -1, g_port = -1;
static unsigned long g_sent = 0;
static int g_last_ch = 0, g_last_cc = 0, g_last_val = 0, g_have_last = 0;
static time_t g_last_t = 0;

static int alsa_open(void)
{
    void *h = dlopen("libasound.so.2", RTLD_NOW);
    if (!h) { add_event(2, "ERROR: dlopen libasound failed: %s", dlerror()); return 0; }
    int ok = 1;
#define DSYM(field, sym) do { *(void **)(&A.field) = dlsym(h, sym); if (!A.field) { add_event(2, "ERROR: libasound missing %s", sym); ok = 0; } } while (0)
    DSYM(open, "snd_seq_open"); DSYM(close, "snd_seq_close"); DSYM(set_name, "snd_seq_set_client_name");
    DSYM(simple_port, "snd_seq_create_simple_port"); DSYM(client_id, "snd_seq_client_id");
    DSYM(out_direct, "snd_seq_event_output_direct"); DSYM(drain, "snd_seq_drain_output");
    DSYM(strerror_, "snd_strerror");
#undef DSYM
    if (!ok) return 0;
    if (A.open(&g_seq, "default", 1, 0) < 0 || !g_seq) { add_event(2, "ERROR: snd_seq_open failed"); return 0; }
    A.set_name(g_seq, "Control Map Test");
    g_port = A.simple_port(g_seq, "Out", (1u << 0) | (1u << 5), (1u << 1) | (1u << 20)); /* READ|SUBS_READ, MIDI|APPLICATION */
    if (g_port < 0) { add_event(2, "ERROR: ALSA create port failed: %d", g_port); return 0; }
    g_client = A.client_id(g_seq);
    add_event(0, "virtual MIDI source ready: client %d 'Control Map Test' port %d 'Out' -> MPC input 'Control Map Test Out'", g_client, g_port);
    return 1;
}

static int send_cc(int ch, int cc, int val)
{
    if (!g_seq) return 0;
    snd_seq_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.type = 10;       /* SND_SEQ_EVENT_CONTROLLER */
    ev.queue = 253;     /* SND_SEQ_QUEUE_DIRECT */
    ev.source.client = (unsigned char)g_client;
    ev.source.port = (unsigned char)g_port;
    ev.dest.client = 254; /* subscribers */
    ev.dest.port = 254;
    ev.data.control.channel = (unsigned char)(ch - 1);
    ev.data.control.param = (unsigned int)cc;
    ev.data.control.value = val;
    int r = A.out_direct(g_seq, &ev);
    if (A.drain) A.drain(g_seq);
    if (r < 0) {
        add_event(2, "ERROR: send MIDI CC failed: %s", A.strerror_ ? A.strerror_(r) : "?");
        return 0;
    }
    g_sent++;
    g_have_last = 1;
    g_last_ch = ch;
    g_last_cc = cc;
    g_last_val = val;
    g_last_t = time(NULL);
    return 1;
}

/* --------------------------------------------------------------- helpers */
static int read_text(const char *path, char *buf, size_t maxsz)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(buf, 1, maxsz - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (int)n;
}

static void json_str(char *out, size_t outsz, size_t *off, const char *s)
{
    if (*off + 2 < outsz) out[(*off)++] = '"';
    for (const char *p = s; *p && *off + 8 < outsz; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[(*off)++] = '\\';
            out[(*off)++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            out[(*off)++] = ' ';
        } else if (c >= 0x20) {
            out[(*off)++] = (char)c;
        }
    }
    if (*off + 1 < outsz) out[(*off)++] = '"';
    out[*off < outsz ? *off : outsz - 1] = '\0';
}

static void append_s(char *out, size_t outsz, size_t *off, const char *s)
{
    size_t l = strlen(s);
    if (*off + l >= outsz) l = outsz > *off + 1 ? outsz - *off - 1 : 0;
    if (l) memcpy(out + *off, s, l);
    *off += l;
    out[*off] = '\0';
}

static void append_i(char *out, size_t outsz, size_t *off, long v)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%ld", v);
    append_s(out, outsz, off, tmp);
}

static int json_int(const char *s, const char *key, int *out)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return 0;
    p += strlen(pat);
    p = strchr(p, ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return 0;
    *out = (int)v;
    return 1;
}

/* read the Control Map app's state.conf (channel, cc, target, port, qlink_base) */
static int g_app_qbase = 22;
static void app_state(char *port, size_t portsz, int *ch, int *cc, int *target)
{
    *ch = 0; *cc = -1; *target = -1;
    g_app_qbase = 22;
    if (portsz) port[0] = '\0';
    char buf[1024];
    if (read_text(APP_STATE_PATH, buf, sizeof buf) <= 0) return;
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *v = eq + 1;
        if (strcmp(line, "channel") == 0) *ch = atoi(v);
        else if (strcmp(line, "cc") == 0) *cc = atoi(v);
        else if (strcmp(line, "target") == 0) *target = atoi(v);
        else if (strcmp(line, "qlink_base") == 0) {
            int x = atoi(v);
            if (x >= 0 && x <= 112) g_app_qbase = x;
        } else if (strcmp(line, "port") == 0) snprintf(port, portsz, "%s", v);
    }
}

/* reads the generated .ini input port, the two CC numbers and a human summary from the .lua */
static void read_script_info(char *input, size_t insz, char *handler, size_t hsz, int *cfcc, int *qbase)
{
    if (insz) input[0] = '\0';
    if (hsz) handler[0] = '\0';
    if (cfcc) *cfcc = -1;
    if (qbase) *qbase = -1;
    char buf[8192];
    if (read_text(SCRIPT_INI, buf, sizeof buf) > 0) {
        char *p = strstr(buf, "input=");
        if (p) {
            p += 6;
            char *e = strpbrk(p, "\r\n");
            size_t l = e ? (size_t)(e - p) : strlen(p);
            if (l >= insz) l = insz - 1;
            memcpy(input, p, l);
            input[l] = '\0';
        }
    }
    if (read_text(SCRIPT_LUA, buf, sizeof buf) > 0) {
        int cf = -1, qb = -1;
        char *p = strstr(buf, "CROSSFADER_CC = ");
        if (p) cf = atoi(p + 16);
        p = strstr(buf, "QLINK_BASE_CC = ");
        if (p) qb = atoi(p + 16);
        if (cfcc) *cfcc = cf;
        if (qbase) *qbase = qb;
        if (hsz && cf >= 0 && qb >= 0)
            snprintf(handler, hsz, "crossfader.Move(CC %d) + qlinks[1..16].SetPosition(CC %d-%d)", cf, qb, qb + 15);
    }
}

/* -------- write state / regenerate script (same output as the Control Map app) -------- */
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
            if (mkdir(tmp, 0775) != 0 && errno != EEXIST) { }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0775) != 0 && errno != EEXIST) return 0;
    return 1;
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

/* writes Devices/MVCControlMap/mvccontrolmap.{ini,lua}; err gets a message on failure */
static int generate_script(int channel, int cc, int target, const char *port, char *err, size_t errsz)
{
    char root[256];
    if (!find_content_root(root, sizeof root)) {
        snprintf(err, errsz, "no MPC Documents folder");
        return 0;
    }
    char dir[700];
    snprintf(dir, sizeof dir, "%s/MPC Documents/Devices/%s", root, SCRIPT_DIR);
    if (!mkdir_p(dir)) {
        snprintf(err, errsz, "cannot create %s", dir);
        return 0;
    }
    char buf[2048];
    snprintf(buf, sizeof buf,
        "[info]\ndevice=MVC Control Map\nmanufacturer=Leirrhea\nscript=%s.lua\nscriptVersion=1.0\ninput=%s\n",
        SCRIPT_BASE, port);
    char path[800];
    snprintf(path, sizeof path, "%s/%s.ini", dir, SCRIPT_BASE);
    if (!write_text(path, buf)) {
        snprintf(err, errsz, "cannot write %s", path);
        return 0;
    }
    snprintf(path, sizeof path, "%s/%s.lua", dir, SCRIPT_BASE);
    FILE *f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot write %s", path);
        return 0;
    }
    (void)target;
    int ch0 = channel - 1;
    /* default CC map: crossfader on the configured CC; Q-Link 1..16 on the state's
     * qlink_base..+15 (falls back to 22..37 / 38..53 when it collides with the crossfader) */
    int qbase = g_app_qbase;
    if (qbase < 0 || qbase > 112 || (cc >= qbase && cc <= qbase + 15))
        qbase = (cc >= 22 && cc <= 37) ? 38 : 22;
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
    return 1;
}

static char g_status_path[600] = "/storage/control-map-test/status.conf";

/* persist the reload tracking across vmidi restarts */
static void save_status(void)
{
    char buf[256];
    snprintf(buf, sizeof buf, "needs_reload=%d\nwritten_target=%d\nloaded_target=%d\nloaded_hash=%u\n",
             g_needs_reload, g_written_target, g_loaded_target, g_loaded_hash);
    FILE *f = fopen(g_status_path, "wb");
    if (f) { fputs(buf, f); fclose(f); }
}

static void load_status(void)
{
    FILE *f = fopen(g_status_path, "rb");
    if (!f) return;
    char buf[256];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        int v = atoi(eq + 1);
        if (strcmp(line, "needs_reload") == 0) g_needs_reload = v ? 1 : 0;
        else if (strcmp(line, "written_target") == 0) g_written_target = v;
        else if (strcmp(line, "loaded_target") == 0) g_loaded_target = v;
        else if (strcmp(line, "loaded_hash") == 0) g_loaded_hash = (unsigned int)strtoul(eq + 1, NULL, 10);
    }
}

/* restart the MPC app in a background thread so the runner reloads controller scripts */
static void *reload_thread(void *arg)
{
    (void)arg;
    usleep(400000);
    int st = system("systemctl restart acvs");
    int code = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    if (code == 0) {
        g_loaded_target = g_reload_target;
        if (g_reload_hash) g_loaded_hash = g_reload_hash;
        g_needs_reload = 0;
        add_event(0, "MPC restart finished (systemctl exit 0) - controller scripts reloaded; Select Project is expected on the MPC");
    } else {
        add_event(2, "ERROR: MPC restart failed (systemctl exit %d)", code);
        g_needs_reload = 1;
    }
    g_reloading = 0;
    save_status();
    return NULL;
}

static int json_strval(const char *s, const char *key, char *out, size_t outsz)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return 0;
    p += strlen(pat);
    p = strchr(p, ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < outsz) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p++;
    }
    out[o] = '\0';
    return 1;
}

/* ------------------------------------------------------------------ HTTP */
static void respond(int fd, int code, const char *ctype, const char *body, size_t len)
{
    char head[256];
    const char *reason = code == 200 ? "OK" : (code == 400 ? "Bad Request" : (code == 404 ? "Not Found" : "Error"));
    int hl = snprintf(head, sizeof head,
                      "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                      code, reason, ctype, len);
    size_t off = 0;
    while (off < (size_t)hl) {
        ssize_t n = send(fd, head + off, (size_t)hl - off, MSG_NOSIGNAL);
        if (n <= 0) return;
        off += (size_t)n;
    }
    off = 0;
    while (off < len) {
        ssize_t n = send(fd, body + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

static void respond_json(int fd, int code, const char *body)
{
    respond(fd, code, "application/json", body, strlen(body));
}

static void serve_file(int fd, const char *name, const char *ctype)
{
    char path[700];
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    char buf[65536];
    int n = read_text(path, buf, sizeof buf);
    if (n < 0) {
        const char *m = "not found";
        respond(fd, 404, "text/plain", m, strlen(m));
        return;
    }
    respond(fd, 200, ctype, buf, (size_t)n);
}

static void handle(int cfd)
{
    char buf[16384];
    size_t len = 0;
    struct timeval tv = { 2, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    while (len < sizeof buf - 1) {
        ssize_t n = recv(cfd, buf + len, sizeof buf - 1 - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        char *hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end && len >= (size_t)(hdr_end - buf) + 4) {
            size_t have = len - (size_t)(hdr_end + 4 - buf);
            size_t want = 0;
            char *cl = strstr(buf, "Content-Length:");
            if (cl && cl < hdr_end) want = (size_t)strtoul(cl + 15, NULL, 10);
            if (have >= want && want < sizeof buf) break;
        }
    }
    if (len == 0) return;
    buf[len] = '\0';
    char *hdr_end = strstr(buf, "\r\n\r\n");
    char *body = hdr_end ? hdr_end + 4 : NULL;
    char *sp = strchr(buf, ' ');
    if (!sp) { respond(cfd, 400, "text/plain", "bad", 3); return; }
    *sp = '\0';
    const char *method = buf;
    const char *path = sp + 1;
    char *sp2 = strchr((char *)path, ' ');
    if (sp2) *sp2 = '\0';

    if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        serve_file(cfd, "page.html", "text/html; charset=utf-8");
        return;
    }
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/state") == 0) {
        char port[128];
        int ch, cc, target;
        app_state(port, sizeof port, &ch, &cc, &target);
        char input[128], handler[256];
        int cfcc = -1, qbase = -1;
        read_script_info(input, sizeof input, handler, sizeof handler, &cfcc, &qbase);
        unsigned int curhash = script_hash();
        int pend = g_reloading ? 0 : (g_loaded_hash ? (curhash != g_loaded_hash) : (g_needs_reload ? 1 : 0));
        char js[2048];
        size_t off = 0;
        js[0] = '\0';
        append_s(js, sizeof js, &off, "{\"ok\":true,\"client\":");
        append_i(js, sizeof js, &off, g_client);
        append_s(js, sizeof js, &off, ",\"port\":");
        append_i(js, sizeof js, &off, g_port);
        append_s(js, sizeof js, &off, ",\"sent\":");
        append_i(js, sizeof js, &off, (long)g_sent);
        append_s(js, sizeof js, &off, ",\"needsReload\":");
        append_s(js, sizeof js, &off, pend ? "true" : "false");
        append_s(js, sizeof js, &off, ",\"reloading\":");
        append_s(js, sizeof js, &off, g_reloading ? "true" : "false");
        append_s(js, sizeof js, &off, ",\"loadedTarget\":");
        append_i(js, sizeof js, &off, g_loaded_target);
        append_s(js, sizeof js, &off, ",\"writtenTarget\":");
        append_i(js, sizeof js, &off, g_written_target);
        append_s(js, sizeof js, &off, ",\"app\":{\"port\":");
        json_str(js, sizeof js, &off, port);
        append_s(js, sizeof js, &off, ",\"channel\":");
        append_i(js, sizeof js, &off, ch);
        append_s(js, sizeof js, &off, ",\"cc\":");
        append_i(js, sizeof js, &off, cc);
        append_s(js, sizeof js, &off, ",\"target\":");
        append_i(js, sizeof js, &off, target);
        append_s(js, sizeof js, &off, ",\"crossfaderCc\":");
        append_i(js, sizeof js, &off, cfcc);
        append_s(js, sizeof js, &off, ",\"qlinkBase\":");
        append_i(js, sizeof js, &off, qbase);
        append_s(js, sizeof js, &off, "},\"script\":{\"input\":");
        json_str(js, sizeof js, &off, input);
        append_s(js, sizeof js, &off, ",\"handler\":");
        json_str(js, sizeof js, &off, handler);
        append_s(js, sizeof js, &off, "},\"last\":");
        if (g_have_last) {
            append_s(js, sizeof js, &off, "{\"channel\":");
            append_i(js, sizeof js, &off, g_last_ch);
            append_s(js, sizeof js, &off, ",\"cc\":");
            append_i(js, sizeof js, &off, g_last_cc);
            append_s(js, sizeof js, &off, ",\"value\":");
            append_i(js, sizeof js, &off, g_last_val);
            append_s(js, sizeof js, &off, ",\"time\":");
            append_i(js, sizeof js, &off, (long)g_last_t);
            append_s(js, sizeof js, &off, "}");
        } else {
            append_s(js, sizeof js, &off, "null");
        }
        append_s(js, sizeof js, &off, "}");
        respond_json(cfd, 200, js);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/cc") == 0) {
        int ch = -1, cc = -1, val = -1;
        if (!body || !json_int(body, "channel", &ch) || !json_int(body, "cc", &cc) || !json_int(body, "value", &val)
            || ch < 1 || ch > 16 || cc < 0 || cc > 127 || val < 0 || val > 127) {
            add_event(2, "ERROR: /api/cc rejected (channel=%d cc=%d value=%d)", ch, cc, val);
            const char *m = "{\"ok\":false,\"error\":\"channel 1-16, cc 0-127, value 0-127 required\"}";
            respond_json(cfd, 400, m);
            return;
        }
        if (!send_cc(ch, cc, val)) {
            const char *m = "{\"ok\":false,\"error\":\"virtual MIDI source is not available\"}";
            respond_json(cfd, 500, m);
            return;
        }
        char js[160];
        snprintf(js, sizeof js, "{\"ok\":true,\"channel\":%d,\"cc\":%d,\"value\":%d,\"sent\":%lu}", ch, cc, val, g_sent);
        respond_json(cfd, 200, js);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/target") == 0) {
        int t = -1;
        if (!body || !json_int(body, "target", &t) || t < 0 || t > 16) {
            add_event(2, "ERROR: /api/target rejected (target=%d)", t);
            const char *m = "{\"ok\":false,\"error\":\"target 0 (crossfader) or 1-16 (Q-Link) required\"}";
            respond_json(cfd, 400, m);
            return;
        }
        char port[128];
        int ch = 0, cc = -1, old = -1;
        app_state(port, sizeof port, &ch, &cc, &old);
        if (port[0] == '\0' || ch < 1 || ch > 16 || cc < 0 || cc > 127) {
            add_event(2, "ERROR: target switch failed - state.conf has no valid mapping (port='%s' ch=%d cc=%d)", port, ch, cc);
            const char *m = "{\"ok\":false,\"error\":\"no saved mapping: set port, channel and CC in the Control Map app and APPLY once\"}";
            respond_json(cfd, 400, m);
            return;
        }
        {
            char lbl[64];
            if (t == 0) snprintf(lbl, sizeof lbl, "Crossfader A/B");
            else snprintf(lbl, sizeof lbl, "Q-Link %d", t);
            if (t == old) {
                /* nothing changed: never rewrite files and never trigger a reload */
                char handler[256] = "";
                char input[128] = "";
                read_script_info(input, sizeof input, handler, sizeof handler, NULL, NULL);
                add_event(0, "target %s is already active - nothing changed, nothing written, no reload", lbl);
                char js[768];
                size_t off = 0;
                js[0] = '\0';
                append_s(js, sizeof js, &off, "{\"ok\":true,\"unchanged\":true,\"target\":");
                append_i(js, sizeof js, &off, t);
                append_s(js, sizeof js, &off, ",\"port\":");
                json_str(js, sizeof js, &off, port);
                append_s(js, sizeof js, &off, ",\"channel\":");
                append_i(js, sizeof js, &off, ch);
                append_s(js, sizeof js, &off, ",\"cc\":");
                append_i(js, sizeof js, &off, cc);
                append_s(js, sizeof js, &off, ",\"handler\":");
                json_str(js, sizeof js, &off, handler);
                append_s(js, sizeof js, &off, "}");
                respond_json(cfd, 200, js);
                return;
            }
        }
        char sbuf[512];
        snprintf(sbuf, sizeof sbuf, "channel=%d\ncc=%d\ntarget=%d\nport=%s\n", ch, cc, t, port);
        if (!write_text(APP_STATE_PATH, sbuf)) {
            add_event(2, "ERROR: cannot write %s", APP_STATE_PATH);
            const char *m = "{\"ok\":false,\"error\":\"cannot write state.conf\"}";
            respond_json(cfd, 500, m);
            return;
        }
        char err[256] = "unknown error";
        if (!generate_script(ch, cc, t, port, err, sizeof err)) {
            add_event(2, "ERROR: target switch failed - %s", err);
            char js[512];
            size_t off = 0;
            js[0] = '\0';
            append_s(js, sizeof js, &off, "{\"ok\":false,\"error\":");
            json_str(js, sizeof js, &off, err);
            append_s(js, sizeof js, &off, "}");
            respond_json(cfd, 500, js);
            return;
        }
        char handler[256] = "";
        char input[128] = "";
        read_script_info(input, sizeof input, handler, sizeof handler, NULL, NULL);
        char js[768];
        size_t off = 0;
        js[0] = '\0';
        append_s(js, sizeof js, &off, "{\"ok\":true,\"target\":");
        append_i(js, sizeof js, &off, t);
        append_s(js, sizeof js, &off, ",\"port\":");
        json_str(js, sizeof js, &off, port);
        append_s(js, sizeof js, &off, ",\"channel\":");
        append_i(js, sizeof js, &off, ch);
        append_s(js, sizeof js, &off, ",\"cc\":");
        append_i(js, sizeof js, &off, cc);
        append_s(js, sizeof js, &off, ",\"handler\":");
        json_str(js, sizeof js, &off, handler);
        append_s(js, sizeof js, &off, "}");
        g_needs_reload = 1;
        g_written_target = t;
        save_status();
        add_event(0, "target changed to %s (target=%d) for %s ch %d CC %d -> script written; reload MPC when you are ready (Reload button), nothing restarts automatically",
                  t == 0 ? "Crossfader A/B" : (t >= 1 && t <= 16 ? "Q-Link (SetPosition)" : "?"), t, port, ch, cc, handler);
        respond_json(cfd, 200, js);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/reload") == 0) {
        if (g_reloading) {
            const char *m = "{\"ok\":true,\"reloading\":true,\"already\":true}";
            respond_json(cfd, 200, m);
            return;
        }
        g_reloading = 1;
        g_needs_reload = 0;
        g_reload_target = g_written_target;
        if (g_reload_target < 0) {
            char p2[128];
            int ch2 = 0, cc2 = -1, tg2 = -1;
            app_state(p2, sizeof p2, &ch2, &cc2, &tg2);
            g_reload_target = tg2;
        }
        g_reload_hash = script_hash();
        save_status();
        add_event(1, "MPC restart requested by user (Reload button / POST /api/reload -> systemctl restart acvs); the MPC screen will return to Select Project, this is expected");
        pthread_t th;
        if (pthread_create(&th, NULL, reload_thread, NULL) == 0) {
            pthread_detach(th);
        } else {
            g_reloading = 0;
            g_needs_reload = 1;
            add_event(2, "ERROR: cannot start reload thread");
            const char *m = "{\"ok\":false,\"error\":\"cannot start reload thread\"}";
            respond_json(cfd, 500, m);
            return;
        }
        const char *m = "{\"ok\":true,\"reloading\":true}";
        respond_json(cfd, 200, m);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/log") == 0) {
        char level[16] = "info", msg[300] = "";
        if (body && json_strval(body, "level", level, sizeof level) && json_strval(body, "message", msg, sizeof msg)) {
            int lv = 0;
            if (strcmp(level, "error") == 0) lv = 2;
            else if (strcmp(level, "warn") == 0) lv = 1;
            add_event(lv, "[ui] %s", msg);
        }
        const char *m = "{\"ok\":true}";
        respond_json(cfd, 200, m);
        return;
    }
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/debug") == 0) {
        vmidi_ev_t evs[EV_MAX];
        int n = 0, head = 0;
        pthread_mutex_lock(&g_ev_mu);
        n = g_ev_n;
        head = g_ev_head;
        memcpy(evs, g_ev, sizeof evs);
        pthread_mutex_unlock(&g_ev_mu);
        char *js = malloc(32768);
        if (!js) { const char *m = "{\"ok\":false,\"error\":\"oom\"}"; respond_json(cfd, 500, m); return; }
        size_t off = 0;
        js[0] = '\0';
        append_s(js, 32768, &off, "{\"ok\":true,\"reloading\":");
        append_s(js, 32768, &off, g_reloading ? "true" : "false");
        append_s(js, 32768, &off, ",\"events\":[");
        /* newest first */
        for (int i = 0; i < n && off + 400 < 32768; i++) {
            int idx = (head - 1 - i + EV_MAX) % EV_MAX;
            vmidi_ev_t *e = &evs[idx];
            struct tm tmv;
            localtime_r(&e->t, &tmv);
            char hhmmss[16];
            snprintf(hhmmss, sizeof hhmmss, "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
            if (i) append_s(js, 32768, &off, ",");
            append_s(js, 32768, &off, "{\"time\":");
            json_str(js, 32768, &off, hhmmss);
            append_s(js, 32768, &off, ",\"epoch\":");
            append_i(js, 32768, &off, (long)e->t);
            append_s(js, 32768, &off, ",\"level\":");
            json_str(js, 32768, &off, e->level == 2 ? "error" : (e->level == 1 ? "warn" : "info"));
            append_s(js, 32768, &off, ",\"msg\":");
            json_str(js, 32768, &off, e->msg);
            append_s(js, 32768, &off, "}");
        }
        append_s(js, 32768, &off, "]}");
        respond(cfd, 200, "application/json", js, strlen(js));
        free(js);
        return;
    }
    {
        const char *m = "{\"ok\":false,\"error\":\"not found\"}";
        respond_json(cfd, 404, m);
    }
}

/* ------------------------------------------------------------------ main */
int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    const char *dir = getenv("CM_VMIDI_DIR");
    if (dir && *dir) snprintf(g_dir, sizeof g_dir, "%s", dir);
    snprintf(g_status_path, sizeof g_status_path, "%s/status.conf", g_dir);
    load_status();
    save_status();
    if (!alsa_open()) {
        fprintf(stderr, "vmidi: cannot open ALSA sequencer\n");
        return 1;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(HTTP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { perror("bind"); return 1; }
    if (listen(s, 16) != 0) { perror("listen"); return 1; }
    add_event(0, "http listening on 127.0.0.1:%d (dir %s)", HTTP_PORT, g_dir);
    fprintf(stderr, "vmidi: client %d port %d, http 127.0.0.1:%d\n", g_client, g_port, HTTP_PORT);
    for (;;) {
        int cfd = accept(s, NULL, NULL);
        if (cfd < 0) continue;
        handle(cfd);
        close(cfd);
    }
}
