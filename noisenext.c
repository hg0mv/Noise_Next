/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Noise Next - HF noise floor logger for the Yaesu FT-891 (optional Hamlib)
 *
 * Working principle: the program steps through a list of quiet channels
 * (usually one per band), takes several S-meter readings on each and
 * stores a low percentile of them as the noise floor. A busy channel
 * therefore does not spoil the result. The radio only RECEIVES.
 * Every reading goes into a daily CSV file; at start-up the last days are
 * loaded back, so long-term patterns show up on the timeline and heatmap.
 *
 * Copyright (C) 2026  Noise Next authors
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version. It is distributed WITHOUT ANY WARRANTY; see
 * the LICENSE file for details.
 *
 * Files:
 *   noisenext.c   - logic and user interface (platform independent)
 *   platform.h    - platform layer
 *   plat_x11.c    - Linux: X11 + termios
 *   plat_win32.c  - Windows: Win32 GDI + COM port
 */
#define _DEFAULT_SOURCE
#include "platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <signal.h>
#include <time.h>
#include <locale.h>
#ifndef _WIN32
#include <langinfo.h>
#endif
#ifdef USE_HAMLIB
#include <hamlib/rig.h>
#endif
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define VERSION   "0.1-beta"
#define MAXCH     16
#define HIST_MAX  20160          /* points per channel: 14 days at 60 s */
#define MAXMARK   400
#define MAXCAL    32
#define MAXSAMP   64
#define DB_MIN    (-60.0)        /* graph range, dB relative to S9 */
#define DB_MAX    (30.0)
#define S9_DBM    (-73.0)        /* HF: S9 = -73 dBm */

const char *plat_app_name = "noisenext";

/* ================================================================== */
/* Settings                                                           */
/* ================================================================== */

enum { BK_NATIVE, BK_HAMLIB };

static struct {
    char port[256];
    int  baud;
    int  backend;
    int  rig_model;
    int  lang;           /* 0 = Hungarian, 1 = English (default) */
    int  demo;
    char mode[8];        /* USB, LSB, CW, AM */
    int  interval_s;     /* one full cycle starts every N seconds */
    int  settle_ms;      /* wait after tuning (AGC) */
    int  samples;        /* readings per channel and cycle */
    int  sample_ms;      /* time between readings */
    int  percentile;     /* noise floor = this percentile of the readings */
    int  alarm_db;       /* alarm above baseline + N dB */
    int  preamp;         /* -1 keep, 0 IPO, 1 AMP */
    int  att;            /* -1 keep, 0 off, 1 on */
    int  agc;            /* -1 keep, 1 fast, 2 mid, 3 slow */
    int  nb;             /* -1 keep, 0 off, 1 on (also NR) */
} cfg = { "", 38400, BK_NATIVE, 1036, 1, 0, "USB", 60, 400, 10, 100, 20, 10, 0, 0, 3, 0 };

typedef struct {
    char   name[8];
    long   freq;
    int    enabled;
    /* history (ring buffer) */
    time_t *t;
    float  *v;
    int    n, head;
    /* derived */
    double last;  int has_last;  time_t last_t;
    double base;  int has_base;
    double min24, max24; int n24;
    int    alarm;
} Channel;

static Channel ch[MAXCH];
static int     nch;

static const struct { const char *name; long f; } default_channels[] = {
    { "160", 1950000 }, { "80", 3630000 }, { "60", 5360000 }, { "40", 7075000 },
    { "30", 10125000 }, { "20", 14105000 }, { "17", 18090000 }, { "15", 21125000 },
    { "12", 24910000 }, { "10", 28900000 }, { "6", 50400000 },
};

/* raw S-meter (0-255) -> dB relative to S9. Estimate, can be replaced with scal= lines */
static const int    def_scal_raw[] = { 0,  12,  27,  40,  55,  65,  80,  95, 112, 130, 150, 172, 190, 220, 240, 255 };
static const double def_scal_db[]  = { -54, -48, -42, -36, -30, -24, -18, -12, -6, 0, 10, 20, 30, 40, 50, 60 };
#define DEF_NSCAL 16
static int    scal_raw[MAXCAL];
static double scal_db[MAXCAL];
static int    nscal;

typedef struct { time_t t; int num; int automatic; char text[64]; } Marker;
static Marker mark[MAXMARK];
static int    nmark, mark_counter;

/* ================================================================== */
/* Texts                                                              */
/* ================================================================== */

enum { T_START, T_STOP, T_TIMELINE, T_HEATMAP, T_RANGE, T_MARK, T_LANG,
       T_READY, T_LOGGING, T_STOPPED, T_NORADIO, T_NOPORT, T_CATERR,
       T_CHANNELS, T_NOW, T_BASE, T_DELTA, T_MINMAX, T_SAMPLES, T_NEXT,
       T_CYCLE, T_ALARM, T_NODATA, T_LOGDIR, T_MARKED, T_HINT, T_HEAT_TITLE,
       T_TIME_TITLE, T_LEGEND, T_RX_ONLY, T_HL_NOTBUILT, T_HL_MODEL, T_HL_OPEN,
       T_HL_NOSTR, T_ENABLED, T_DISABLED, T_SEC, T_LOGERR, T_DEMO_NOTE, T_EST,
       T_COUNT };

static const char *txt[2][T_COUNT] = {
  { "Naplózás", "Stop", "Idővonal", "Hőtérkép", "Tartomány", "Jelölő", "English",
    "Kész. Indítás: Naplózás (szóköz).", "Naplózás", "Naplózás leállítva, a rádió visszaállítva.",
    "Nincs válasz a rádiótól – ellenőrizd a portot és a CAT sebességet.",
    "Nem nyitható meg a soros port", "CAT hiba – naplózás leállítva.",
    "Csatornák", "Most", "Alapszint (24 ó medián)", "Eltérés", "Min / max (24 ó)",
    "Minták (24 ó)", "Következő ciklus", "ciklus", "RIASZTÁS", "nincs adat",
    "Naplók", "Jelölő elhelyezve", "Szóköz: start/stop  M: jelölő  V: nézet  R: tartomány  E: csatorna be/ki  Q: kilépés",
    "Hőtérkép – zajszint csatornánként az idő függvényében", "Idővonal – zajszint",
    "S-skála", "A program csak vesz, nem ad.",
    "Ez a változat Hamlib nélkül készült. Fordítsd így: make HAMLIB=1",
    "Hamlib: ismeretlen rádió modell", "Hamlib: nem nyitható meg a rádió",
    "Ez a rádió a Hamlibben nem tud S-mérőt olvasni.",
    "be", "ki", "mp", "Naplófájl nem írható:", "Demó: az elmúlt 24 óra szimulált adat.",
    "becsült" },
  { "Start logging", "Stop", "Timeline", "Heatmap", "Range", "Mark", "Magyar",
    "Ready. Start: Start logging (Space).", "Logging", "Logging stopped, radio restored.",
    "No answer from the radio - check the port and CAT rate.",
    "Cannot open serial port", "CAT error - logging stopped.",
    "Channels", "Now", "Baseline (24 h median)", "Difference", "Min / max (24 h)",
    "Samples (24 h)", "Next cycle", "cycle", "ALARM", "no data",
    "Logs", "Marker placed", "Space: start/stop  M: mark  V: view  R: range  E: channel on/off  Q: quit",
    "Heatmap - noise floor per channel over time", "Timeline - noise floor",
    "S scale", "The program only receives, it never transmits.",
    "This build has no Hamlib. Build with: make HAMLIB=1",
    "Hamlib: unknown rig model", "Hamlib: cannot open the radio",
    "This radio cannot read the S-meter through Hamlib.",
    "on", "off", "s", "Cannot write log file:", "Demo: the last 24 hours are simulated data.",
    "estimate" }
};
#define T(i) txt[cfg.lang][i]

/* ================================================================== */
/* Helpers                                                            */
/* ================================================================== */

static long now_ms(void) { return plat_now_ms(); }
static void sleep_ms(int ms) { plat_sleep_ms(ms); }

static double raw_to_db(int raw)
{
    if (raw <= scal_raw[0]) return scal_db[0];
    for (int i = 1; i < nscal; i++)
        if (raw <= scal_raw[i]) {
            double f = (double)(raw - scal_raw[i-1]) / (scal_raw[i] - scal_raw[i-1]);
            return scal_db[i-1] + f * (scal_db[i] - scal_db[i-1]);
        }
    return scal_db[nscal-1];
}

static int db_to_raw(double db)   /* demo only */
{
    if (db <= def_scal_db[0]) return 0;
    for (int i = 1; i < DEF_NSCAL; i++)
        if (db <= def_scal_db[i]) {
            double f = (db - def_scal_db[i-1]) / (def_scal_db[i] - def_scal_db[i-1]);
            return (int)lround(def_scal_raw[i-1] + f * (def_scal_raw[i] - def_scal_raw[i-1]));
        }
    return 255;
}

/* "S7", "S9+12" */
static void s_text(double db, char *buf, size_t n)
{
    if (db > 0.5) snprintf(buf, n, "S9+%.0f", db);
    else {
        int s = (int)lround(9.0 + db / 6.0);
        if (s < 0) s = 0;
        snprintf(buf, n, "S%d", s);
    }
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double percentile(double *v, int n, int p)
{
    qsort(v, n, sizeof v[0], cmp_double);
    int i = (int)lround((n - 1) * p / 100.0);
    if (i < 0) i = 0;
    if (i >= n) i = n - 1;
    return v[i];
}

/* ---- history ---- */

static void hist_alloc(Channel *c)
{
    c->t = calloc(HIST_MAX, sizeof *c->t);
    c->v = calloc(HIST_MAX, sizeof *c->v);
    c->n = c->head = 0;
}

static void hist_add(Channel *c, time_t t, double v)
{
    c->t[c->head] = t;
    c->v[c->head] = (float)v;
    c->head = (c->head + 1) % HIST_MAX;
    if (c->n < HIST_MAX) c->n++;
}

/* i = 0 is the oldest */
static int hist_idx(const Channel *c, int i) { return (c->head - c->n + i + HIST_MAX) % HIST_MAX; }

static void update_stats(Channel *c)
{
    static double tmp[HIST_MAX];
    time_t now = time(NULL), from = now - 24 * 3600;
    int k = 0;
    c->min24 = 1e9; c->max24 = -1e9;
    for (int i = c->n - 1; i >= 0; i--) {
        int j = hist_idx(c, i);
        if (c->t[j] < from) break;
        tmp[k++] = c->v[j];
        if (c->v[j] < c->min24) c->min24 = c->v[j];
        if (c->v[j] > c->max24) c->max24 = c->v[j];
    }
    c->n24 = k;
    c->has_base = k >= 10;
    if (c->has_base) c->base = percentile(tmp, k, 50);
    if (c->n > 0) {
        int j = hist_idx(c, c->n - 1);
        c->last = c->v[j]; c->last_t = c->t[j]; c->has_last = 1;
    }
}

/* ================================================================== */
/* Config file                                                         */
/* ================================================================== */

static void config_path(char *buf, size_t n)
{
    char dir[480];
    plat_config_dir(dir, sizeof dir);
    snprintf(buf, n, "%s" PATH_SEP "%s.conf", dir, plat_app_name);
}

static void write_default_config(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
        "# Noise Next settings\n"
        "# CAT port (Linux: /dev/ttyUSB0, Windows: e.g. COM3 - the Enhanced port of the FT-891)\n"
        "port=%s\n"
        "# CAT speed (FT-891 menu 05-06 CAT RATE)\n"
        "baud=%d\n"
        "# Language: en or hu\n"
        "lang=en\n"
        "# Radio control: native = built-in FT-891 CAT, hamlib = Hamlib ('make HAMLIB=1' build)\n"
        "backend=native\n"
        "rig_model=1036\n"
        "\n"
        "# Receive mode while measuring: USB, LSB, CW, AM\n"
        "mode=%s\n"
        "# A full cycle over all channels starts every N seconds\n"
        "interval_s=%d\n"
        "# Wait after tuning before reading (ms), readings per channel, time between readings (ms)\n"
        "settle_ms=%d\n"
        "samples=%d\n"
        "sample_ms=%d\n"
        "# Noise floor = this percentile of the readings (low value ignores signals)\n"
        "percentile=%d\n"
        "# Alarm when the noise is this many dB above the 24 h baseline\n"
        "alarm_db=%d\n"
        "\n"
        "# Receiver settings during measuring (keep = do not touch)\n"
        "# preamp: off (IPO), on (AMP), keep   att: off, on, keep\n"
        "# agc: fast, mid, slow, keep          nb: off, on, keep (also DSP NR)\n"
        "preamp=off\n"
        "att=off\n"
        "agc=slow\n"
        "nb=off\n"
        "\n"
        "# Channels: name,frequency in Hz[,0 = disabled]. Pick a QUIET frequency on each band.\n",
        cfg.port, cfg.baud, cfg.mode, cfg.interval_s, cfg.settle_ms, cfg.samples,
        cfg.sample_ms, cfg.percentile, cfg.alarm_db);
    for (size_t i = 0; i < sizeof default_channels / sizeof default_channels[0]; i++)
        fprintf(f, "channel=%s,%ld\n", default_channels[i].name, default_channels[i].f);
    fprintf(f,
        "\n"
        "# S-meter calibration: raw value (0-255),dB relative to S9. Default is an estimate.\n"
        "# scal=0,-54\n# scal=130,0\n# scal=255,60\n");
    fclose(f);
}

static int parse_onoff(const char *v)
{
    if (!strcasecmp(v, "keep")) return -1;
    if (!strcasecmp(v, "on") || !strcasecmp(v, "amp") || !strcmp(v, "1")) return 1;
    return 0;
}

static void load_config(void)
{
    char path[600];
    config_path(path, sizeof path);
    memcpy(scal_raw, def_scal_raw, sizeof def_scal_raw);
    memcpy(scal_db, def_scal_db, sizeof def_scal_db);
    nscal = DEF_NSCAL;

    FILE *f = fopen(path, "r");
    if (!f) { write_default_config(path); f = fopen(path, "r"); }

    int user_scal = 0;
    nch = 0;
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == 0) continue;
        p[strcspn(p, "\r\n")] = 0;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = p, *v = eq + 1;
        if (!strcmp(k, "port")) snprintf(cfg.port, sizeof cfg.port, "%s", v);
        else if (!strcmp(k, "baud")) cfg.baud = atoi(v);
        else if (!strcmp(k, "lang")) cfg.lang = strcmp(v, "hu") != 0;
        else if (!strcmp(k, "backend")) cfg.backend = !strcasecmp(v, "hamlib") ? BK_HAMLIB : BK_NATIVE;
        else if (!strcmp(k, "rig_model")) cfg.rig_model = atoi(v);
        else if (!strcmp(k, "mode")) snprintf(cfg.mode, sizeof cfg.mode, "%s", v);
        else if (!strcmp(k, "interval_s")) cfg.interval_s = atoi(v);
        else if (!strcmp(k, "settle_ms")) cfg.settle_ms = atoi(v);
        else if (!strcmp(k, "samples")) cfg.samples = atoi(v);
        else if (!strcmp(k, "sample_ms")) cfg.sample_ms = atoi(v);
        else if (!strcmp(k, "percentile")) cfg.percentile = atoi(v);
        else if (!strcmp(k, "alarm_db")) cfg.alarm_db = atoi(v);
        else if (!strcmp(k, "preamp")) cfg.preamp = parse_onoff(v);
        else if (!strcmp(k, "att")) cfg.att = parse_onoff(v);
        else if (!strcmp(k, "nb")) cfg.nb = parse_onoff(v);
        else if (!strcmp(k, "agc")) cfg.agc = !strcasecmp(v, "keep") ? -1 : !strcasecmp(v, "fast") ? 1 :
                                          !strcasecmp(v, "mid") ? 2 : 3;
        else if (!strcmp(k, "channel")) {
            char name[8]; long fr; int en = 1;
            int got = sscanf(v, "%7[^,],%ld,%d", name, &fr, &en);
            if (got >= 2 && fr > 100000 && nch < MAXCH) {
                memset(&ch[nch], 0, sizeof ch[nch]);
                snprintf(ch[nch].name, sizeof ch[nch].name, "%s", name);
                ch[nch].freq = fr;
                ch[nch].enabled = (got == 3) ? (en != 0) : 1;
                nch++;
            }
        } else if (!strcmp(k, "scal")) {
            int r; double d;
            if (sscanf(v, "%d,%lf", &r, &d) == 2) {
                if (!user_scal) { nscal = 0; user_scal = 1; }
                if (nscal < MAXCAL && (nscal == 0 || r > scal_raw[nscal-1])) {
                    scal_raw[nscal] = r; scal_db[nscal] = d; nscal++;
                }
            }
        }
    }
    if (f) fclose(f);
    if (nscal < 2) {
        memcpy(scal_raw, def_scal_raw, sizeof def_scal_raw);
        memcpy(scal_db, def_scal_db, sizeof def_scal_db);
        nscal = DEF_NSCAL;
    }
    if (nch == 0)
        for (size_t i = 0; i < sizeof default_channels / sizeof default_channels[0]; i++) {
            memset(&ch[nch], 0, sizeof ch[nch]);
            snprintf(ch[nch].name, sizeof ch[nch].name, "%s", default_channels[i].name);
            ch[nch].freq = default_channels[i].f;
            ch[nch].enabled = 1;
            nch++;
        }
    if (cfg.interval_s < 1) cfg.interval_s = 1;
    if (cfg.samples < 1) cfg.samples = 1;
    if (cfg.samples > MAXSAMP) cfg.samples = MAXSAMP;
    if (cfg.sample_ms < 20) cfg.sample_ms = 20;
    if (cfg.settle_ms < 50) cfg.settle_ms = 50;
    if (cfg.percentile < 0) cfg.percentile = 0;
    if (cfg.percentile > 100) cfg.percentile = 100;
    if (cfg.alarm_db < 1) cfg.alarm_db = 1;
}

/* ================================================================== */
/* Log files: <docs>/noisenext-logs/noise_YYYYMMDD.csv, events_...    */
/* ================================================================== */

static char logdir[600];
static int  log_ok = 1;

static void init_logdir(void)
{
    char docs[480];
    plat_docs_dir(docs, sizeof docs);
    snprintf(logdir, sizeof logdir, "%s" PATH_SEP "noisenext-logs", docs);
    plat_mkdir(logdir);
}

static void day_file(char *buf, size_t n, const char *prefix, time_t t)
{
    char d[16];
    struct tm *g = gmtime(&t);
    strftime(d, sizeof d, "%Y%m%d", g);
    snprintf(buf, n, "%s" PATH_SEP "%s_%s.csv", logdir, prefix, d);
}

static void iso_utc(char *buf, size_t n, time_t t)
{
    struct tm *g = gmtime(&t);
    strftime(buf, n, "%Y-%m-%dT%H:%M:%SZ", g);
}

static void set_status(const char *s);

static void log_append(const char *prefix, const char *header, const char *line, time_t t)
{
    if (cfg.demo) return;
    char path[700];
    day_file(path, sizeof path, prefix, t);
    FILE *f = fopen(path, "r");
    int is_new = (f == NULL);
    if (f) fclose(f);
    f = fopen(path, "a");
    if (!f) {
        if (log_ok) {
            char msg[800];
            snprintf(msg, sizeof msg, "%s %s", T(T_LOGERR), path);
            set_status(msg);
        }
        log_ok = 0;
        return;
    }
    log_ok = 1;
    if (is_new) fprintf(f, "%s\n", header);
    fprintf(f, "%s\n", line);
    fclose(f);
}

static int find_channel(const char *name)
{
    for (int i = 0; i < nch; i++) if (!strcmp(ch[i].name, name)) return i;
    return -1;
}

/* the last 14 days back into memory */
static void load_history(void)
{
    time_t now = time(NULL);
    for (int d = 14; d >= 0; d--) {
        time_t day = now - (time_t)d * 86400;
        char path[700], line[400];
        day_file(path, sizeof path, "noise", day);
        FILE *f = fopen(path, "r");
        if (f) {
            while (fgets(line, sizeof line, f)) {
                char iso[40], name[16]; long long ep; long fr; int raw; double db;
                if (sscanf(line, "%39[^,],%lld,%15[^,],%ld,%d,%lf", iso, &ep, name, &fr, &raw, &db) != 6) continue;
                int c = find_channel(name);
                if (c < 0) continue;
                if (ch[c].n > 0 && ch[c].t[hist_idx(&ch[c], ch[c].n - 1)] >= (time_t)ep) continue;
                hist_add(&ch[c], (time_t)ep, db);
            }
            fclose(f);
        }
        day_file(path, sizeof path, "events", day);
        f = fopen(path, "r");
        if (f) {
            while (fgets(line, sizeof line, f) && nmark < MAXMARK) {
                char iso[40], text[64]; long long ep; int num, aut;
                line[strcspn(line, "\r\n")] = 0;
                if (sscanf(line, "%39[^,],%lld,%d,%d,%63[^\n]", iso, &ep, &num, &aut, text) != 5) continue;
                mark[nmark].t = (time_t)ep;
                mark[nmark].num = num;
                mark[nmark].automatic = aut;
                snprintf(mark[nmark].text, sizeof mark[nmark].text, "%s", text);
                if (!aut && num > mark_counter) mark_counter = num;
                nmark++;
            }
            fclose(f);
        }
    }
    for (int i = 0; i < nch; i++) update_stats(&ch[i]);
}

static void add_marker(time_t t, int automatic, const char *text)
{
    if (nmark >= MAXMARK) { memmove(mark, mark + 1, sizeof mark[0] * (MAXMARK - 1)); nmark--; }
    Marker *m = &mark[nmark++];
    m->t = t;
    m->automatic = automatic;
    m->num = automatic ? 0 : ++mark_counter;
    if (automatic) snprintf(m->text, sizeof m->text, "%s", text);
    else snprintf(m->text, sizeof m->text, "M%d", m->num);
    char iso[40], line[200];
    iso_utc(iso, sizeof iso, t);
    snprintf(line, sizeof line, "%s,%lld,%d,%d,%s", iso, (long long)t, m->num, m->automatic, m->text);
    log_append("events", "utc,epoch,number,automatic,text", line, t);
}

/* ================================================================== */
/* Radio: demo simulation                                             */
/* ================================================================== */

static struct { long fa; char md; } sim = { 7100000, '2' };

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2.0 * log(u)) * cos(2 * M_PI * v);
}

/* invented but plausible noise: low bands louder at night, 40 m evening RFI */
static double sim_noise(long f, time_t t)
{
    struct tm *lt = localtime(&t);
    double h = lt->tm_hour + lt->tm_min / 60.0;
    double base = f < 2.5e6 ? -24 : f < 4.5e6 ? -27 : f < 8e6 ? -30 : f < 11e6 ? -36 :
                  f < 15e6 ? -38 : f < 22e6 ? -44 : f < 30e6 ? -47 : -50;
    double night = (f < 10e6) ? 5.0 * cos(2 * M_PI * (h - 1.0) / 24.0) : 0.0;
    double rfi = 0;
    if (f > 6.9e6 && f < 7.3e6 && h >= 18.0 && h < 22.5) rfi = 14.0;           /* evening RFI */
    if (f > 3.4e6 && f < 3.9e6 && ((int)(h * 4) % 7) == 0) rfi += 6.0;         /* switching PSU */
    return base + night + rfi + 1.5 * gauss();
}

static void sim_set(const char *c)
{
    if (!strncmp(c, "FA", 2)) sim.fa = atol(c + 2);
    else if (!strncmp(c, "MD0", 3)) sim.md = c[3];
}

static int sim_get(const char *c, char *r, size_t n)
{
    if (!strcmp(c, "FA;")) snprintf(r, n, "FA%09ld;", sim.fa);
    else if (!strcmp(c, "MD0;")) snprintf(r, n, "MD0%c;", sim.md);
    else if (!strcmp(c, "PA0;")) snprintf(r, n, "PA01;");
    else if (!strcmp(c, "RA0;")) snprintf(r, n, "RA00;");
    else if (!strcmp(c, "NB0;")) snprintf(r, n, "NB00;");
    else if (!strcmp(c, "NR0;")) snprintf(r, n, "NR00;");
    else if (!strcmp(c, "GT0;")) snprintf(r, n, "GT04;");
    else if (!strcmp(c, "SM0;")) {
        double db = sim_noise(sim.fa, time(NULL));
        if (rand() % 6 == 0) db += 10 + rand() % 25;        /* a signal now and then */
        snprintf(r, n, "SM0%03d;", db_to_raw(db));
    } else return -1;
    return 0;
}

/* ================================================================== */
/* Radio: native FT-891 CAT                                           */
/* ================================================================== */

static int cat_set(const char *cmd)
{
    if (cfg.demo) { sim_set(cmd); return 0; }
    if (!ser_is_open()) return -1;
    int r = ser_write(cmd);
    sleep_ms(20);
    return r;
}

static int cat_get(const char *cmd, char *resp, size_t n)
{
    if (cfg.demo) return sim_get(cmd, resp, n);
    if (!ser_is_open()) return -1;
    char prefix[16];
    snprintf(prefix, sizeof prefix, "%s", cmd);
    prefix[strcspn(prefix, ";")] = 0;
    size_t plen = strlen(prefix);
    for (int attempt = 0; attempt < 2; attempt++) {
        ser_flush_input();
        if (ser_write(cmd) < 0) return -1;
        for (int k = 0; k < 4; k++) {
            if (ser_read_resp(resp, n, 300) < 0) break;
            if (!strncmp(resp, prefix, plen)) return 0;
            if (!strcmp(resp, "?;")) break;
        }
    }
    return -1;
}

/* settings saved per channel (the FT-891 keeps them per band) */
enum { SV_MD, SV_PA, SV_RA, SV_NB, SV_NR, SV_GT, SV_N };
static const char *sv_cmd[SV_N] = { "MD0;", "PA0;", "RA0;", "NB0;", "NR0;", "GT0;" };
static struct { int ok; char fa[32]; char v[SV_N][32]; } saved;
static struct { int have; long f; char v[SV_N][32]; } bsave[MAXCH];

static char mode_code(void)
{
    if (!strcasecmp(cfg.mode, "LSB")) return '1';
    if (!strcasecmp(cfg.mode, "CW"))  return '3';
    if (!strcasecmp(cfg.mode, "AM"))  return '5';
    return '2';  /* USB */
}

static void read_settings(char v[SV_N][32])
{
    char r[32];
    for (int i = 0; i < SV_N; i++) {
        v[i][0] = 0;
        if (cat_get(sv_cmd[i], r, sizeof r) == 0) snprintf(v[i], 32, "%s", r);
    }
}

static void write_settings(char v[SV_N][32])
{
    for (int i = 0; i < SV_N; i++)
        if (v[i][0]) { cat_set(v[i]); if (i == SV_MD) sleep_ms(80); }
}

static int nat_open(char *err, size_t n)
{
    char e[300];
    if (cfg.demo || ser_open(cfg.port, cfg.baud, e, sizeof e) == 0) return 0;
    snprintf(err, n, "%s: %s (%s)", T(T_NOPORT), cfg.port, e);
    return -1;
}

static int nat_begin(char *err, size_t n)
{
    char r[32];
    memset(&saved, 0, sizeof saved);
    memset(bsave, 0, sizeof bsave);
    if (cat_get("FA;", r, sizeof r) < 0) { snprintf(err, n, "%s", T(T_NORADIO)); return -1; }
    snprintf(saved.fa, sizeof saved.fa, "%s", r);
    read_settings(saved.v);
    saved.ok = 1;
    return 0;
}

static int nat_enter(int c)
{
    char cmd[32];
    snprintf(cmd, sizeof cmd, "FA%09ld;", ch[c].freq);
    if (cat_set(cmd) < 0) return -1;
    sleep_ms(80);
    if (!bsave[c].have) {
        bsave[c].f = ch[c].freq;
        read_settings(bsave[c].v);
        bsave[c].have = 1;
    }
    snprintf(cmd, sizeof cmd, "MD0%c;", mode_code());
    cat_set(cmd);
    sleep_ms(80);
    if (cfg.preamp >= 0) { snprintf(cmd, sizeof cmd, "PA0%d;", cfg.preamp); cat_set(cmd); }
    if (cfg.att >= 0)    { snprintf(cmd, sizeof cmd, "RA0%d;", cfg.att);    cat_set(cmd); }
    if (cfg.nb >= 0)     { snprintf(cmd, sizeof cmd, "NB0%d;", cfg.nb);     cat_set(cmd);
                           snprintf(cmd, sizeof cmd, "NR0%d;", cfg.nb);     cat_set(cmd); }
    if (cfg.agc >= 0)    { snprintf(cmd, sizeof cmd, "GT0%d;", cfg.agc);    cat_set(cmd); }
    return 0;
}

static int nat_read(int *raw, double *db)
{
    char r[32];
    if (cat_get("SM0;", r, sizeof r) < 0 || strlen(r) < 7) return -1;
    *raw = atoi(r + 3);
    *db = raw_to_db(*raw);
    return 0;
}

static void nat_restore(void)
{
    if (!saved.ok) return;
    char cmd[32];
    for (int c = 0; c < MAXCH; c++) {
        if (!bsave[c].have) continue;
        snprintf(cmd, sizeof cmd, "FA%09ld;", bsave[c].f);
        cat_set(cmd);
        sleep_ms(80);
        write_settings(bsave[c].v);
        bsave[c].have = 0;
    }
    if (saved.fa[0]) { cat_set(saved.fa); sleep_ms(80); }
    write_settings(saved.v);
    saved.ok = 0;
}

/* ================================================================== */
/* Radio: Hamlib                                                       */
/* ================================================================== */

#ifdef USE_HAMLIB
static RIG *rig;
static struct { int ok; freq_t f; rmode_t mode; pbwidth_t width; } hsaved;
static struct { int have; freq_t f; rmode_t mode; pbwidth_t width; } hbsave[MAXCH];

static int hl_open(char *err, size_t n)
{
    if (rig) return 0;
    rig_set_debug(RIG_DEBUG_NONE);
    rig = rig_init(cfg.rig_model);
    if (!rig) { snprintf(err, n, "%s %d", T(T_HL_MODEL), cfg.rig_model); return -1; }
    char sp[16];
    snprintf(sp, sizeof sp, "%d", cfg.baud);
    rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"), cfg.port);
    rig_set_conf(rig, rig_token_lookup(rig, "serial_speed"), sp);
    int r = rig_open(rig);
    if (r != RIG_OK) {
        snprintf(err, n, "%s: %s (%s)", T(T_HL_OPEN), cfg.port, rigerror(r));
        rig_cleanup(rig);
        rig = NULL;
        return -1;
    }
    return 0;
}

static int hl_begin(char *err, size_t n)
{
    memset(&hsaved, 0, sizeof hsaved);
    memset(hbsave, 0, sizeof hbsave);
    if (!rig_has_get_level(rig, RIG_LEVEL_STRENGTH)) { snprintf(err, n, "%s", T(T_HL_NOSTR)); return -1; }
    if (rig_get_freq(rig, RIG_VFO_CURR, &hsaved.f) != RIG_OK) { snprintf(err, n, "%s", T(T_NORADIO)); return -1; }
    rig_get_mode(rig, RIG_VFO_CURR, &hsaved.mode, &hsaved.width);
    hsaved.ok = 1;
    return 0;
}

static int hl_enter(int c)
{
    if (rig_set_freq(rig, RIG_VFO_CURR, (freq_t)ch[c].freq) != RIG_OK) return -1;
    sleep_ms(80);
    if (!hbsave[c].have) {
        hbsave[c].f = ch[c].freq;
        rig_get_mode(rig, RIG_VFO_CURR, &hbsave[c].mode, &hbsave[c].width);
        hbsave[c].have = 1;
    }
    rmode_t m = rig_parse_mode(cfg.mode);
    if (m != RIG_MODE_NONE) rig_set_mode(rig, RIG_VFO_CURR, m, RIG_PASSBAND_NORMAL);
    sleep_ms(80);
    return 0;
}

static int hl_read(int *raw, double *db)
{
    value_t v;
    if (rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_STRENGTH, &v) != RIG_OK) return -1;
    *raw = -1;
    *db = v.i;
    return 0;
}

static void hl_restore(void)
{
    if (!hsaved.ok) return;
    for (int c = 0; c < MAXCH; c++) {
        if (!hbsave[c].have) continue;
        rig_set_freq(rig, RIG_VFO_CURR, hbsave[c].f);
        sleep_ms(80);
        rig_set_mode(rig, RIG_VFO_CURR, hbsave[c].mode, hbsave[c].width);
        hbsave[c].have = 0;
    }
    rig_set_freq(rig, RIG_VFO_CURR, hsaved.f);
    sleep_ms(80);
    rig_set_mode(rig, RIG_VFO_CURR, hsaved.mode, hsaved.width);
    hsaved.ok = 0;
}
#endif

/* ---- common interface ---- */

static int using_hamlib(void) { return cfg.backend == BK_HAMLIB && !cfg.demo; }

static int radio_open(char *err, size_t n)
{
    if (!using_hamlib()) return nat_open(err, n);
#ifdef USE_HAMLIB
    return hl_open(err, n);
#else
    snprintf(err, n, "%s", T(T_HL_NOTBUILT));
    return -1;
#endif
}

static int radio_begin(char *err, size_t n)
{
#ifdef USE_HAMLIB
    if (using_hamlib()) return hl_begin(err, n);
#endif
    return nat_begin(err, n);
}

static int radio_enter(int c)
{
#ifdef USE_HAMLIB
    if (using_hamlib()) return hl_enter(c);
#endif
    return nat_enter(c);
}

static int radio_read(int *raw, double *db)
{
#ifdef USE_HAMLIB
    if (using_hamlib()) return hl_read(raw, db);
#endif
    return nat_read(raw, db);
}

static void radio_restore(void)
{
#ifdef USE_HAMLIB
    if (using_hamlib()) { hl_restore(); return; }
#endif
    nat_restore();
}

static void radio_close(void)
{
#ifdef USE_HAMLIB
    if (rig) { rig_close(rig); rig_cleanup(rig); rig = NULL; }
#endif
    ser_close();
}

static int radio_connected(void)
{
#ifdef USE_HAMLIB
    if (rig) return 1;
#endif
    return cfg.demo || ser_is_open();
}

/* ================================================================== */
/* Scheduler                                                           */
/* ================================================================== */

enum { R_IDLE, R_WAIT, R_SETTLE, R_SAMPLE };
static int    rstate = R_IDLE;
static long   t_next, next_cycle;
static int    cur_ch = -1, nsamp, read_errors, cycles;
static double samp_db[MAXSAMP];
static int    samp_raw[MAXSAMP];
static int    need_redraw = 1, need_layout = 1;
static char   status[800];
static int    sel = 3;              /* selected channel */

static void set_status(const char *s) { snprintf(status, sizeof status, "%s", s); need_redraw = 1; }

static int next_enabled(int from)
{
    for (int i = from; i < nch; i++) if (ch[i].enabled) return i;
    return -1;
}

static void stop_logging(int error, const char *msg)
{
    if (rstate == R_IDLE) return;
    radio_restore();
    radio_close();
    rstate = R_IDLE;
    cur_ch = -1;
    set_status(msg ? msg : error ? T(T_CATERR) : T(T_STOPPED));
}

static void start_logging(void)
{
    char err[600];
    if (rstate != R_IDLE) return;
    if (next_enabled(0) < 0) return;
    if (radio_open(err, sizeof err) < 0) { set_status(err); return; }
    if (radio_begin(err, sizeof err) < 0) { radio_close(); set_status(err); return; }
    rstate = R_WAIT;
    next_cycle = now_ms();
    read_errors = 0;
    set_status(T(T_LOGGING));
}

static void record(int c)
{
    Channel *k = &ch[c];
    double db = percentile(samp_db, nsamp, cfg.percentile);
    int raw = -1;
    if (samp_raw[0] >= 0) {
        int tmp[MAXSAMP];
        memcpy(tmp, samp_raw, sizeof(int) * nsamp);
        double d[MAXSAMP];
        for (int i = 0; i < nsamp; i++) d[i] = tmp[i];
        raw = (int)percentile(d, nsamp, cfg.percentile);
    }
    time_t now = time(NULL);
    hist_add(k, now, db);
    update_stats(k);

    char iso[40], s[16], line[200];
    iso_utc(iso, sizeof iso, now);
    s_text(db, s, sizeof s);
    snprintf(line, sizeof line, "%s,%lld,%s,%ld,%d,%.1f,%s", iso, (long long)now, k->name, k->freq, raw, db, s);
    log_append("noise", "utc,epoch,channel,freq_hz,raw,db_rel_s9,s_units", line, now);

    /* alarm */
    if (k->has_base) {
        double d = db - k->base;
        if (!k->alarm && d >= cfg.alarm_db) {
            char text[64];
            k->alarm = 1;
            snprintf(text, sizeof text, "%s %s m +%.0f dB", T(T_ALARM), k->name, d);
            add_marker(now, 1, text);
        } else if (k->alarm && d < cfg.alarm_db - 3) k->alarm = 0;
    }
    need_redraw = 1;
}

static void step_logging(void)
{
    if (rstate == R_IDLE) return;
    long t = now_ms();
    switch (rstate) {
    case R_WAIT:
        if (t < next_cycle) return;
        next_cycle = t + cfg.interval_s * 1000L;
        cycles++;
        cur_ch = next_enabled(0);
        if (cur_ch < 0 || radio_enter(cur_ch) < 0) { stop_logging(1, NULL); return; }
        t_next = now_ms() + cfg.settle_ms;
        rstate = R_SETTLE;
        need_redraw = 1;
        break;
    case R_SETTLE:
        if (t < t_next) return;
        nsamp = 0;
        rstate = R_SAMPLE;
        t_next = t;
        break;
    case R_SAMPLE: {
        if (t < t_next) return;
        int raw; double db;
        if (radio_read(&raw, &db) < 0) {
            if (++read_errors >= 3) { stop_logging(1, NULL); return; }
            t_next = t + cfg.sample_ms;
            return;
        }
        read_errors = 0;
        samp_db[nsamp] = db;
        samp_raw[nsamp] = raw;
        nsamp++;
        t_next = t + cfg.sample_ms;
        if (nsamp < cfg.samples) return;
        record(cur_ch);
        cur_ch = next_enabled(cur_ch + 1);
        if (cur_ch < 0) { rstate = R_WAIT; need_redraw = 1; return; }
        if (radio_enter(cur_ch) < 0) { stop_logging(1, NULL); return; }
        t_next = now_ms() + cfg.settle_ms;
        rstate = R_SETTLE;
        need_redraw = 1;
        break;
    }
    }
}

/* demo: fill the last 24 hours with simulated history */
static void demo_prefill(void)
{
    time_t now = time(NULL);
    int step = cfg.interval_s < 60 ? 60 : cfg.interval_s;
    for (time_t t = now - 24 * 3600; t < now; t += step)
        for (int c = 0; c < nch; c++) {
            if (!ch[c].enabled) continue;
            double v[MAXSAMP];
            for (int i = 0; i < cfg.samples; i++) {
                v[i] = sim_noise(ch[c].freq, t);
                if (rand() % 6 == 0) v[i] += 10 + rand() % 25;
            }
            hist_add(&ch[c], t, percentile(v, cfg.samples, cfg.percentile));
        }
    for (int c = 0; c < nch; c++) update_stats(&ch[c]);
    /* a sample marker */
    mark[nmark].t = now - 5 * 3600;
    mark[nmark].num = ++mark_counter;
    snprintf(mark[nmark].text, sizeof mark[nmark].text, "M%d", mark[nmark].num);
    nmark++;
}

/* ================================================================== */
/* Graphics                                                            */
/* ================================================================== */

static int ww = 1180, wh = 740;
static int font_asc = 12, font_b_asc = 16;
static int hover_x = -1, hover_y = -1;

enum { V_TIME, V_HEAT };
static int view = V_TIME;
static const int ranges[] = { 3600, 6 * 3600, 24 * 3600, 7 * 86400 };
static const char *range_lbl[] = { "1 h", "6 h", "24 h", "7 d" };
static int range_i = 2;

enum { C_BG, C_PANEL, C_BEZ_HI, C_BEZ_LO, C_FG, C_DIM, C_SCOPE, C_GRID, C_GRID2,
       C_KEY, C_KEY_HI, C_KEY_LO, C_KEY_SEL, C_KEY_DIS, C_KEY_GO, C_KEY_STOP,
       C_GREEN, C_YELLOW, C_ORANGE, C_RED, C_AMBER, C_BLUE, C_ROWALT, C_SEGOFF,
       C_LEDOFF, C_NBASE };
static const char *base_colors[C_NBASE] = {
    "#111316", "#1a1e23", "#3a424b", "#08090b", "#d8dde3", "#7d8792",
    "#0b120e", "#18261d", "#22382a",
    "#2a3036", "#434c55", "#0e1013", "#3a4552", "#1d2125", "#1f4a2c", "#5a2224",
    "#3fdc6a", "#ffd23f", "#ff9a2e", "#ff4a3d", "#ffb000", "#4aa3ff", "#1f242a", "#1d2227",
    "#2a2f34" };
#define NCHCOL 16
static const char *ch_colors[NCHCOL] = {
    "#ff6b6b", "#ffa94d", "#ffd43b", "#69db7c", "#38d9a9", "#4dabf7", "#748ffc", "#b197fc",
    "#f783ac", "#a9e34b", "#66d9e8", "#e599f7", "#ffc078", "#8ce99a", "#91a7ff", "#ced4da" };
#define C_CH0   C_NBASE
#define NGRAD   32
#define C_GRAD0 (C_CH0 + NCHCOL)
#define C_TOTAL (C_GRAD0 + NGRAD)
static char        grad_names[NGRAD][8];
static const char *colname[C_TOTAL];

/* heatmap colour scale, dB relative to S9 */
static const struct { double db; int r, g, b; } gstop[] = {
    { -54, 10, 22, 40 }, { -42, 19, 64, 110 }, { -30, 31, 138, 112 }, { -18, 143, 209, 79 },
    { -6, 255, 210, 63 }, { 6, 255, 140, 46 }, { 20, 255, 59, 48 } };
#define NGSTOP 7
#define GRAD_LO (-54.0)
#define GRAD_HI (20.0)

static void build_colors(void)
{
    for (int i = 0; i < C_NBASE; i++) colname[i] = base_colors[i];
    for (int i = 0; i < NCHCOL; i++) colname[C_CH0 + i] = ch_colors[i];
    for (int i = 0; i < NGRAD; i++) {
        double db = GRAD_LO + (GRAD_HI - GRAD_LO) * i / (NGRAD - 1);
        int k = 0;
        while (k < NGSTOP - 2 && db > gstop[k + 1].db) k++;
        double f = (db - gstop[k].db) / (gstop[k + 1].db - gstop[k].db);
        if (f < 0) f = 0;
        if (f > 1) f = 1;
        int r = (int)lround(gstop[k].r + f * (gstop[k + 1].r - gstop[k].r));
        int g = (int)lround(gstop[k].g + f * (gstop[k + 1].g - gstop[k].g));
        int b = (int)lround(gstop[k].b + f * (gstop[k + 1].b - gstop[k].b));
        snprintf(grad_names[i], sizeof grad_names[i], "#%02x%02x%02x", r, g, b);
        colname[C_GRAD0 + i] = grad_names[i];
    }
}

static int grad_col(double db)
{
    int i = (int)lround((db - GRAD_LO) / (GRAD_HI - GRAD_LO) * (NGRAD - 1));
    if (i < 0) i = 0;
    if (i >= NGRAD) i = NGRAD - 1;
    return C_GRAD0 + i;
}

static void draw_text(int x, int y, const char *s) { gfx_text(FONT_NORMAL, x, y, s); }
static int  text_w(const char *s) { return gfx_text_w(FONT_NORMAL, s); }
static void draw_bold(int x, int y, const char *s) { gfx_text(FONT_BOLD, x, y, s); }
static int  bold_w(const char *s) { return gfx_text_w(FONT_BOLD, s); }
static void fg(int c) { gfx_color(c); }
static void lw(int w) { gfx_lw(w); }

typedef struct { int x, y, w, h, id; } Button;
#define MAXBTN 48
static Button btn[MAXBTN];
static int    nbtn;
enum { B_START = 100, B_STOP, B_VIEW, B_RANGE, B_MARK, B_LANG };

#define TOP_H   46
#define SIDE_W  150
#define RIGHT_W 270
#define CTRL_H  36

static int sb_x, sb_y, cx0, cy0, cx1, cy1, rx0, ry0, rx1, ry1, px0, px1, py0, py1;

static void draw_panel(int x0, int y0, int x1, int y1, const char *title)
{
    fg(C_PANEL);
    gfx_fill_rect(x0, y0, x1 - x0, y1 - y0);
    lw(1);
    fg(C_BEZ_LO);
    gfx_line(x0, y0, x1 - 1, y0);
    gfx_line(x0, y0, x0, y1 - 1);
    fg(C_BEZ_HI);
    gfx_line(x0, y1 - 1, x1 - 1, y1 - 1);
    gfx_line(x1 - 1, y0, x1 - 1, y1 - 1);
    if (title && *title) { fg(C_DIM); draw_text(x0 + 12, y0 + font_asc + 8, title); }
}

static void draw_key(int x, int y, int w, int h, int face, int enabled, const char *lbl, int led, int center)
{
    fg(enabled ? face : C_KEY_DIS);
    gfx_fill_rect(x, y, w, h);
    lw(1);
    fg(enabled ? C_KEY_HI : C_KEY_DIS);
    gfx_line(x, y, x + w - 1, y);
    gfx_line(x, y, x, y + h - 1);
    fg(C_KEY_LO);
    gfx_line(x, y + h - 1, x + w - 1, y + h - 1);
    gfx_line(x + w - 1, y, x + w - 1, y + h - 1);
    gfx_line(x + 1, y + h, x + w, y + h);
    int tx = center ? x + (w - text_w(lbl)) / 2 : x + 12;
    if (led >= 0) {
        fg(led);
        gfx_fill_rect(x + 9, y + h / 2 - 2, 9, 5);
        if (center) tx += 8; else tx = x + 26;
    }
    fg(enabled ? C_FG : C_DIM);
    draw_text(tx, y + (h + font_asc) / 2 - 1, lbl);
}

static int draw_indicator(int x, int y, const char *lbl, int on, int color)
{
    fg(on ? color : C_LEDOFF);
    gfx_fill_ellipse(x, y - 9, 10, 10);
    fg(on ? C_FG : C_DIM);
    draw_text(x + 15, y, lbl);
    return 15 + text_w(lbl) + 18;
}

/* ---- 7 segment ---- */
static void seg_digit(int x, int y, int w, int h, int bits, int color)
{
    int t = w / 5; if (t < 3) t = 3;
    int hh = h / 2;
    struct { int x, y, w, h; } sg[7] = {
        { x + t, y, w - 2 * t, t }, { x + w - t, y + t, t, hh - t - 1 }, { x + w - t, y + hh + 1, t, hh - t - 1 },
        { x + t, y + h - t, w - 2 * t, t }, { x, y + hh + 1, t, hh - t - 1 }, { x, y + t, t, hh - t - 1 },
        { x + t, y + hh - t / 2, w - 2 * t, t } };
    for (int i = 0; i < 7; i++) {
        fg((bits >> (6 - i)) & 1 ? color : C_SEGOFF);
        gfx_fill_rect(sg[i].x + 1, sg[i].y + 1, sg[i].w - 2 > 0 ? sg[i].w - 2 : 1, sg[i].h - 2 > 0 ? sg[i].h - 2 : 1);
    }
}

static int seg_bits(char c)
{
    static const int dig[10] = { 0x7E, 0x30, 0x6D, 0x79, 0x33, 0x5B, 0x5F, 0x70, 0x7F, 0x7B };
    if (c >= '0' && c <= '9') return dig[c - '0'];
    if (c == '-') return 0x01;
    return 0;
}

static int seg_width(const char *s, int w)
{
    int x = 0;
    for (; *s; s++) x += (*s == '.') ? w / 5 + w / 4 : w + w / 4;
    return x - w / 4;
}

static void seg_string(int x, int y, int w, int h, const char *s, int color)
{
    for (; *s; s++) {
        if (*s == '.') { fg(color); gfx_fill_rect(x, y + h - w / 5, w / 5, w / 5); x += w / 5 + w / 4; }
        else { seg_digit(x, y, w, h, seg_bits(*s), color); x += w + w / 4; }
    }
}

/* ---- analogue S-meter: S0 .. S9+40 ---- */
static double meter_frac(double db)
{
    double f = (db - (-54.0)) / (40.0 - (-54.0));
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

static void meter_point(int cx, int cy, int r, double frac, int *x, int *y)
{
    double a = (150.0 - frac * 120.0) * M_PI / 180.0;
    *x = cx + (int)lround(r * cos(a));
    *y = cy - (int)lround(r * sin(a));
}

static void draw_meter(int cx, int cy, int r, double db, int has, double base, int has_base)
{
    static const double lim[] = { -54, -30, -12, 0, 40 };
    static const int lc[] = { C_GREEN, C_YELLOW, C_ORANGE, C_RED };
    gfx_lw(6);
    for (int i = 0; i < 4; i++) {
        double a0 = 150.0 - meter_frac(lim[i]) * 120.0, a1 = 150.0 - meter_frac(lim[i + 1]) * 120.0;
        fg(lc[i]);
        gfx_arc(cx - r, cy - r, 2 * r, 2 * r, (int)(a1 * 64), (int)((a0 - a1) * 64));
    }
    static const double tk[] = { -48, -36, -24, -12, 0, 20, 40 };
    static const char *tl[] = { "1", "3", "5", "7", "9", "+20", "+40" };
    lw(1);
    for (int s = 0; s <= 9; s++) {
        int x0, y0, x1, y1;
        meter_point(cx, cy, r - 7, meter_frac(-54 + 6 * s), &x0, &y0);
        meter_point(cx, cy, r - 3, meter_frac(-54 + 6 * s), &x1, &y1);
        fg(C_DIM);
        gfx_line(x0, y0, x1, y1);
    }
    lw(2);
    for (int i = 0; i < 7; i++) {
        int x0, y0, x1, y1, lx, ly;
        double f = meter_frac(tk[i]);
        meter_point(cx, cy, r - 12, f, &x0, &y0);
        meter_point(cx, cy, r - 3, f, &x1, &y1);
        fg(C_FG);
        gfx_line(x0, y0, x1, y1);
        meter_point(cx, cy, r - 26, f, &lx, &ly);
        fg(C_DIM);
        draw_text(lx - text_w(tl[i]) / 2, ly + font_asc / 2, tl[i]);
    }
    if (has_base) {                     /* baseline: small amber mark on the scale */
        int x0, y0, x1, y1;
        meter_point(cx, cy, r + 3, meter_frac(base), &x0, &y0);
        meter_point(cx, cy, r + 11, meter_frac(base), &x1, &y1);
        gfx_lw(3);
        fg(C_AMBER);
        gfx_line(x0, y0, x1, y1);
    }
    if (has) {
        int nx, ny;
        meter_point(cx, cy, r - 6, meter_frac(db), &nx, &ny);
        gfx_lw_round(2);
        fg(C_FG);
        gfx_line(cx, cy, nx, ny);
    }
    fg(C_KEY_HI);
    gfx_fill_ellipse(cx - 6, cy - 6, 12, 12);
    lw(1);
}

/* ---- layout ---- */

static const char *btn_label(int id, char *buf, size_t n)
{
    if (id < 100) {
        snprintf(buf, n, "%-4s %.3f", ch[id].name, ch[id].freq / 1e6);
        return buf;
    }
    switch (id) {
    case B_START: return T(T_START);
    case B_STOP:  return T(T_STOP);
    case B_VIEW:  return view == V_TIME ? T(T_HEATMAP) : T(T_TIMELINE);
    case B_RANGE: snprintf(buf, n, "%s: %s", T(T_RANGE), range_lbl[range_i]); return buf;
    case B_MARK:  return T(T_MARK);
    case B_LANG:  return T(T_LANG);
    }
    return "?";
}

static void add_btn(int x, int y, int w, int h, int id) { if (nbtn < MAXBTN) btn[nbtn++] = (Button){ x, y, w, h, id }; }

static void layout(void)
{
    char buf[80];
    nbtn = 0;
    sb_x = 12; sb_y = TOP_H + 10;
    cx0 = sb_x + SIDE_W + 10; cx1 = ww - RIGHT_W - 22;
    cy0 = TOP_H + 10; cy1 = wh - CTRL_H - 40;
    rx0 = cx1 + 10; rx1 = ww - 12; ry0 = cy0; ry1 = cy1;
    px0 = cx0 + 64; px1 = cx1 - 16; py0 = cy0 + 54; py1 = cy1 - 42;

    int kh = 30, gap = 6, avail = cy1 - (sb_y + 32) - 10;
    if (nch * (kh + gap) > avail) { kh = avail / (nch ? nch : 1) - gap; if (kh < 18) kh = 18; }
    for (int i = 0; i < nch; i++) add_btn(sb_x + 10, sb_y + 32 + i * (kh + gap), SIDE_W - 20, kh, i);

    int x = 12, y = wh - CTRL_H - 28;
    int ids[] = { B_START, B_STOP, 0, B_VIEW, B_RANGE, B_MARK };
    for (int i = 0; i < 6; i++) {
        if (!ids[i]) { x += 14; continue; }
        int w = text_w(btn_label(ids[i], buf, sizeof buf)) + 30;
        if (ids[i] == B_VIEW) { int a = text_w(T(T_HEATMAP)) + 30, b = text_w(T(T_TIMELINE)) + 30; w = a > b ? a : b; }
        if (ids[i] == B_START && w < 120) w = 120;
        add_btn(x, y, w, CTRL_H, ids[i]);
        x += w + 8;
    }
    int lwid = text_w(T(T_LANG)) + 30;
    add_btn(ww - 12 - lwid, y, lwid, CTRL_H, B_LANG);
}

static int status_led(const Channel *c)
{
    if (!c->has_last) return C_LEDOFF;
    if (!c->has_base) return C_GREEN;
    double d = c->last - c->base;
    if (d >= cfg.alarm_db) return C_RED;
    if (d >= 6) return C_YELLOW;
    return C_GREEN;
}

static int btn_enabled(int id)
{
    if (id == B_START) return rstate == R_IDLE && next_enabled(0) >= 0;
    if (id == B_STOP) return rstate != R_IDLE;
    if (id == B_LANG) return 1;
    return 1;
}

static void draw_button(Button *b)
{
    char buf[80];
    int face = C_KEY, led = -1, center = 1, en = btn_enabled(b->id);
    if (b->id < 100) {
        Channel *c = &ch[b->id];
        led = c->enabled ? status_led(c) : C_LEDOFF;
        if (rstate != R_IDLE && b->id == cur_ch) led = C_AMBER;
        if (b->id == sel) face = C_KEY_SEL;
        center = 0;
        en = 1;
        draw_key(b->x, b->y, b->w, b->h, face, c->enabled || b->id == sel, btn_label(b->id, buf, sizeof buf), led, center);
        fg(C_CH0 + b->id % NCHCOL);                     /* graph colour swatch */
        gfx_fill_rect(b->x + b->w - 10, b->y + 6, 4, b->h - 12);
        return;
    }
    if (b->id == B_START) face = C_KEY_GO;
    if (b->id == B_STOP) face = C_KEY_STOP;
    if (b->id == B_MARK) face = C_KEY;
    draw_key(b->x, b->y, b->w, b->h, face, en, btn_label(b->id, buf, sizeof buf), led, center);
}

/* ---- time axis ---- */

static double tx_of(time_t t, time_t t0, int range) { return px0 + (double)(t - t0) / range * (px1 - px0); }

static void draw_time_axis(time_t t0, int range)
{
    static const int steps[] = { 600, 1800, 3600, 3 * 3600, 6 * 3600, 86400 };
    int step = 86400;
    for (int i = 0; i < 6; i++) if (range / steps[i] <= 8) { step = steps[i]; break; }
    /* local-time aligned ticks: start from local midnight of the first day */
    struct tm lt = *localtime(&t0);
    lt.tm_hour = 0; lt.tm_min = 0; lt.tm_sec = 0; lt.tm_isdst = -1;
    time_t t = mktime(&lt);
    char s[32];
    for (; t <= t0 + range; t += step) {
        if (t < t0) continue;
        int x = (int)tx_of(t, t0, range);
        fg(C_GRID);
        gfx_line(x, py0, x, py1);
        strftime(s, sizeof s, step >= 86400 ? "%m-%d" : "%H:%M", localtime(&t));
        fg(C_DIM);
        draw_text(x - text_w(s) / 2, py1 + font_asc + 8, s);
    }
}

static void draw_markers(time_t t0, int range)
{
    for (int i = 0; i < nmark; i++) {
        if (mark[i].t < t0 || mark[i].t > t0 + range) continue;
        int x = (int)tx_of(mark[i].t, t0, range);
        fg(mark[i].automatic ? C_RED : C_AMBER);
        gfx_dash();
        gfx_line(x, py0, x, py1);
        lw(1);
        const char *lbl = mark[i].automatic ? "!" : mark[i].text;
        draw_text(x + 3, py0 + font_asc + 2, lbl);
    }
}

static int dy_of(double db)
{
    if (db < DB_MIN) db = DB_MIN;
    if (db > DB_MAX) db = DB_MAX;
    return py1 - (int)((db - DB_MIN) / (DB_MAX - DB_MIN) * (py1 - py0));
}

static void draw_timeline(void)
{
    char s[200];
    time_t now = time(NULL);
    int range = ranges[range_i];
    time_t t0 = now - range;

    draw_panel(cx0, cy0, cx1, cy1, NULL);
    fg(C_FG);
    snprintf(s, sizeof s, "%s   ·   %s", T(T_TIME_TITLE), range_lbl[range_i]);
    draw_bold(cx0 + 14, cy0 + font_b_asc + 8, s);

    fg(C_SCOPE);
    gfx_fill_rect(px0, py0, px1 - px0, py1 - py0);
    fg(C_BEZ_LO);
    gfx_rect(px0 - 1, py0 - 1, px1 - px0 + 1, py1 - py0 + 1);

    for (int sv = 0; sv <= 9; sv++) {
        double db = -54 + 6 * sv;
        int y = dy_of(db);
        fg(sv == 9 ? C_GRID2 : C_GRID);
        gfx_line(px0, y, px1, y);
        snprintf(s, sizeof s, "S%d", sv);
        fg(C_DIM);
        draw_text(px0 - 10 - text_w(s), y + font_asc / 2 - 1, s);
    }
    for (int p = 10; p <= 30; p += 10) {
        int y = dy_of(p);
        fg(C_GRID);
        gfx_line(px0, y, px1, y);
        snprintf(s, sizeof s, "+%d", p);
        fg(C_DIM);
        draw_text(px0 - 10 - text_w(s), y + font_asc / 2 - 1, s);
    }
    draw_time_axis(t0, range);
    draw_markers(t0, range);

    int gap = 2 * cfg.interval_s + 60;
    for (int pass = 0; pass < 2; pass++)          /* others first, selected on top */
        for (int c = 0; c < nch; c++) {
            if ((pass == 0) == (c == sel)) continue;
            Channel *k = &ch[c];
            if (!k->enabled && c != sel) continue;
            fg(C_CH0 + c % NCHCOL);
            if (c == sel) gfx_lw_round(2); else lw(1);
            int have = 0, lx = 0, ly = 0;
            time_t lt = 0;
            for (int i = 0; i < k->n; i++) {
                int j = hist_idx(k, i);
                if (k->t[j] < t0) continue;
                int x = (int)tx_of(k->t[j], t0, range), y = dy_of(k->v[j]);
                if (have && k->t[j] - lt <= gap) gfx_line(lx, ly, x, y);
                lx = x; ly = y; lt = k->t[j]; have = 1;
            }
        }
    lw(1);

    /* baseline of the selected channel */
    if (sel >= 0 && ch[sel].has_base) {
        int y = dy_of(ch[sel].base);
        fg(C_AMBER);
        gfx_dash();
        gfx_line(px0, y, px1, y);
        lw(1);
    }

    /* hover */
    if (hover_x >= px0 && hover_x <= px1 && sel >= 0) {
        time_t ht = t0 + (time_t)((double)(hover_x - px0) / (px1 - px0) * range);
        Channel *k = &ch[sel];
        int best = -1; long bd = 1L << 30;
        for (int i = 0; i < k->n; i++) {
            int j = hist_idx(k, i);
            long d = labs((long)(k->t[j] - ht));
            if (d < bd) { bd = d; best = j; }
        }
        fg(C_DIM);
        gfx_dash();
        gfx_line(hover_x, py0, hover_x, py1);
        lw(1);
        if (best >= 0 && bd <= range / 50 + cfg.interval_s) {
            char tm_s[32], st[16];
            strftime(tm_s, sizeof tm_s, range >= 86400 * 2 ? "%m-%d %H:%M" : "%H:%M", localtime(&k->t[best]));
            s_text(k->v[best], st, sizeof st);
            snprintf(s, sizeof s, "%s   %s m   %s  (%.1f dB, %.0f dBm)", tm_s, k->name, st, k->v[best], S9_DBM + k->v[best]);
            int tw = text_w(s), tx = hover_x + 10;
            if (tx + tw > px1 - 6) tx = hover_x - 10 - tw;
            fg(C_PANEL);
            gfx_fill_rect(tx - 6, py0 + 22, tw + 12, font_asc + 10);
            fg(C_FG);
            draw_text(tx, py0 + 26 + font_asc, s);
        }
    }
}

static void draw_heatmap(void)
{
    char s[200];
    time_t now = time(NULL);
    int range = ranges[range_i];
    time_t t0 = now - range;
    int rows[MAXCH], nr = 0;
    for (int c = 0; c < nch; c++) if (ch[c].enabled || c == sel) rows[nr++] = c;

    draw_panel(cx0, cy0, cx1, cy1, NULL);
    fg(C_FG);
    snprintf(s, sizeof s, "%s   ·   %s", T(T_HEAT_TITLE), range_lbl[range_i]);
    draw_bold(cx0 + 14, cy0 + font_b_asc + 8, s);
    if (nr == 0) return;

    fg(C_SCOPE);
    gfx_fill_rect(px0, py0, px1 - px0, py1 - py0);
    draw_time_axis(t0, range);

    int cellw = 4;
    int nb = (px1 - px0) / cellw;
    if (nb > 1200) nb = 1200;
    static float sum[1200];
    static int cnt[1200];
    double rh = (double)(py1 - py0) / nr;
    for (int r = 0; r < nr; r++) {
        Channel *k = &ch[rows[r]];
        memset(sum, 0, sizeof(float) * nb);
        memset(cnt, 0, sizeof(int) * nb);
        for (int i = 0; i < k->n; i++) {
            int j = hist_idx(k, i);
            if (k->t[j] < t0) continue;
            int b = (int)((double)(k->t[j] - t0) / range * nb);
            if (b < 0 || b >= nb) continue;
            sum[b] += k->v[j];
            cnt[b]++;
        }
        int y0 = py0 + (int)(r * rh), y1 = py0 + (int)((r + 1) * rh);
        for (int b = 0; b < nb; b++) {
            if (!cnt[b]) continue;
            fg(grad_col(sum[b] / cnt[b]));
            gfx_fill_rect(px0 + b * cellw, y0 + 1, cellw, y1 - y0 - 1);
        }
        fg(rows[r] == sel ? C_FG : C_DIM);
        snprintf(s, sizeof s, "%s m", k->name);
        draw_text(px0 - 10 - text_w(s), (y0 + y1) / 2 + font_asc / 2 - 1, s);
        if (rows[r] == sel) { fg(C_AMBER); gfx_fill_rect(px0 - 6, y0 + 2, 3, y1 - y0 - 3); }
    }
    draw_markers(t0, range);

    /* legend, bottom right under the time axis */
    int lwd = 200, lx = px1 - lwd - text_w("S9+20") - 8, ly = cy1 - 16;
    for (int i = 0; i < NGRAD; i++) {
        fg(C_GRAD0 + i);
        gfx_fill_rect(lx + i * lwd / NGRAD, ly, lwd / NGRAD + 1, 10);
    }
    fg(C_DIM);
    draw_text(lx - text_w("S0") - 6, ly + 9, "S0");
    draw_text(lx + lwd + 6, ly + 9, "S9+20");

    /* hover */
    if (hover_x >= px0 && hover_x < px0 + nb * cellw && hover_y >= py0 && hover_y < py1) {
        int r = (int)((hover_y - py0) / rh), b = (hover_x - px0) / cellw;
        if (r >= 0 && r < nr) {
            Channel *k = &ch[rows[r]];
            time_t b0 = t0 + (time_t)((double)b / nb * range), b1 = t0 + (time_t)((double)(b + 1) / nb * range);
            double su = 0; int n = 0;
            for (int i = 0; i < k->n; i++) {
                int j = hist_idx(k, i);
                if (k->t[j] >= b0 && k->t[j] < b1) { su += k->v[j]; n++; }
            }
            char tm_s[32], st[16];
            strftime(tm_s, sizeof tm_s, range >= 86400 * 2 ? "%m-%d %H:%M" : "%H:%M", localtime(&b0));
            if (n) { s_text(su / n, st, sizeof st); snprintf(s, sizeof s, "%s   %s m   %s  (%.1f dB)", tm_s, k->name, st, su / n); }
            else snprintf(s, sizeof s, "%s   %s m   %s", tm_s, k->name, T(T_NODATA));
            int tw = text_w(s), tx = hover_x + 12;
            if (tx + tw > px1 - 6) tx = hover_x - 12 - tw;
            fg(C_PANEL);
            gfx_fill_rect(tx - 6, hover_y - font_asc - 14, tw + 12, font_asc + 10);
            fg(C_FG);
            draw_text(tx, hover_y - 10, s);
        }
    }
}

static void draw_right(void)
{
    char s[120], st[16];
    draw_panel(rx0, ry0, rx1, ry1, NULL);
    int w = rx1 - rx0;
    if (sel < 0 || sel >= nch) return;
    Channel *k = &ch[sel];

    fg(C_DIM);
    snprintf(s, sizeof s, "%s m  ·  %.3f MHz", k->name, k->freq / 1e6);
    draw_text(rx0 + 14, ry0 + font_asc + 10, s);
    if (k->alarm) { fg(C_RED); draw_bold(rx1 - 14 - bold_w(T(T_ALARM)), ry0 + font_asc + 10, T(T_ALARM)); }

    /* 7 segment dBm readout */
    int dx0 = rx0 + 14, dy0 = ry0 + 34, dw = w - 28, dh = 92;
    fg(C_SCOPE);
    gfx_fill_rect(dx0, dy0, dw, dh);
    fg(C_BEZ_LO);
    gfx_rect(dx0, dy0, dw - 1, dh - 1);
    int col = k->has_last ? status_led(k) : C_SEGOFF;
    if (k->has_last) snprintf(s, sizeof s, "%.0f", S9_DBM + k->last); else snprintf(s, sizeof s, "---");
    int sw = 30, sh = 56;
    seg_string(dx0 + (dw - seg_width(s, sw)) / 2 - 10, dy0 + 14, sw, sh, s, col);
    fg(C_DIM);
    draw_text(dx0 + dw - 10 - text_w("dBm"), dy0 + dh - 8, "dBm");
    if (k->has_last) {
        s_text(k->last, st, sizeof st);
        fg(C_FG);
        draw_bold(rx0 + (w - bold_w(st)) / 2, dy0 + dh + font_b_asc + 10, st);
    }

    int mr = (w - 60) / 2; if (mr > 105) mr = 105;
    int mcx = rx0 + w / 2, mcy = dy0 + dh + 50 + mr;
    draw_meter(mcx, mcy, mr, k->last, k->has_last, k->base, k->has_base);

    int y = mcy + 32;
    char v[80];
    for (int i = 0; i < 5; i++) {
        if (y + font_asc > ry1 - 6) break;
        int lbl = i == 0 ? T_BASE : i == 1 ? T_DELTA : i == 2 ? T_MINMAX : i == 3 ? T_SAMPLES : T_NEXT;
        int vc = C_FG;
        if (i == 0) { if (k->has_base) { s_text(k->base, st, sizeof st); snprintf(v, sizeof v, "%s  (%.0f dBm)", st, S9_DBM + k->base); } else snprintf(v, sizeof v, "–"); }
        else if (i == 1) {
            if (k->has_base && k->has_last) {
                double d = k->last - k->base;
                snprintf(v, sizeof v, "%+.1f dB", d);
                vc = d >= cfg.alarm_db ? C_RED : d >= 6 ? C_YELLOW : C_GREEN;
            } else snprintf(v, sizeof v, "–");
        }
        else if (i == 2) { if (k->n24) { char a[16], b[16]; s_text(k->min24, a, sizeof a); s_text(k->max24, b, sizeof b); snprintf(v, sizeof v, "%s / %s", a, b); } else snprintf(v, sizeof v, "–"); }
        else if (i == 3) snprintf(v, sizeof v, "%d", k->n24);
        else {
            if (rstate == R_IDLE) snprintf(v, sizeof v, "–");
            else if (rstate == R_WAIT) { long r = (next_cycle - now_ms()) / 1000; snprintf(v, sizeof v, "%ld %s", r < 0 ? 0 : r, T(T_SEC)); }
            else snprintf(v, sizeof v, "%s m ...", ch[cur_ch].name);
        }
        fg(C_DIM);
        draw_text(rx0 + 14, y, T(lbl));
        fg(vc);
        draw_text(rx0 + 14, y + font_asc + 4, v);
        y += 2 * font_asc + 12;
    }
}

static void redraw(void)
{
    char s[900];
    if (need_layout) { layout(); need_layout = 0; }
    fg(C_BG);
    gfx_fill_rect(0, 0, ww, wh);

    /* top bar */
    fg(C_PANEL);
    gfx_fill_rect(0, 0, ww, TOP_H);
    fg(C_BEZ_LO);
    gfx_line(0, TOP_H, ww, TOP_H);
    fg(C_AMBER);
    gfx_fill_rect(14, 14, 4, TOP_H - 28);
    fg(C_FG);
    draw_bold(26, TOP_H / 2 + font_b_asc / 2 - 2, "NOISE NEXT");
    fg(C_DIM);
    snprintf(s, sizeof s, "v%s", VERSION);
    draw_text(26 + bold_w("NOISE NEXT") + 12, TOP_H / 2 + font_asc / 2 - 1, s);
    draw_text(26 + bold_w("NOISE NEXT") + 12 + text_w(s) + 24, TOP_H / 2 + font_asc / 2 - 1, T(T_RX_ONLY));

    int ix = ww - 14, iy = TOP_H / 2 + font_asc / 2 - 1;
    const char *l_rec = "REC", *l_rx = "RX", *l_cat = using_hamlib() ? "HAMLIB" : "CAT";
    ix -= 15 + text_w(l_rec) + 18; draw_indicator(ix, iy, l_rec, rstate != R_IDLE, C_RED);
    ix -= 15 + text_w(l_rx) + 18;  draw_indicator(ix, iy, l_rx, rstate == R_SETTLE || rstate == R_SAMPLE, C_AMBER);
    ix -= 15 + text_w(l_cat) + 18; draw_indicator(ix, iy, l_cat, radio_connected() && rstate != R_IDLE, C_GREEN);
    if (cfg.demo) {
        ix -= text_w("DEMO") + 22;
        fg(C_AMBER);
        gfx_rect(ix - 6, iy - font_asc - 2, text_w("DEMO") + 12, font_asc + 8);
        draw_text(ix, iy, "DEMO");
    }

    draw_panel(sb_x, sb_y, sb_x + SIDE_W, cy1, T(T_CHANNELS));
    if (view == V_TIME) draw_timeline(); else draw_heatmap();
    draw_right();
    for (int i = 0; i < nbtn; i++) draw_button(&btn[i]);

    int sy = wh - 10;
    if (rstate != R_IDLE) {
        if (rstate == R_WAIT) {
            long r = (next_cycle - now_ms()) / 1000;
            snprintf(s, sizeof s, "%s  ·  %s %d  ·  %s %ld %s  ·  %s: %s", T(T_LOGGING), T(T_CYCLE), cycles,
                     T(T_NEXT), r < 0 ? 0 : r, T(T_SEC), T(T_LOGDIR), cfg.demo ? "-" : logdir);
        } else
            snprintf(s, sizeof s, "%s  ·  %s %d  ·  %s m  %.3f MHz", T(T_LOGGING), T(T_CYCLE), cycles,
                     ch[cur_ch].name, ch[cur_ch].freq / 1e6);
        fg(C_AMBER);
        draw_text(14, sy, s);
    } else {
        fg(C_DIM);
        draw_text(14, sy, status);
        if (14 + text_w(status) + 30 < ww - text_w(T(T_HINT)) - 14)
            draw_text(ww - text_w(T(T_HINT)) - 14, sy, T(T_HINT));
    }
    gfx_present();
}

/* ================================================================== */
/* Input                                                               */
/* ================================================================== */

static volatile sig_atomic_t quit_flag = 0;
static long last_second;

static void do_mark(void)
{
    add_marker(time(NULL), 0, NULL);
    char msg[100];
    snprintf(msg, sizeof msg, "%s: M%d", T(T_MARKED), mark_counter);
    set_status(msg);
}

static void click(int x, int y)
{
    for (int i = 0; i < nbtn; i++) {
        Button *b = &btn[i];
        if (x < b->x || x >= b->x + b->w || y < b->y || y >= b->y + b->h) continue;
        if (b->id < 100) { sel = b->id; need_redraw = 1; return; }
        if (!btn_enabled(b->id)) return;
        switch (b->id) {
        case B_START: start_logging(); break;
        case B_STOP:  stop_logging(0, NULL); break;
        case B_VIEW:  view = view == V_TIME ? V_HEAT : V_TIME; need_layout = 1; break;
        case B_RANGE: range_i = (range_i + 1) % 4; need_layout = 1; break;
        case B_MARK:  do_mark(); break;
        case B_LANG:  cfg.lang = !cfg.lang; need_layout = 1; set_status(T(T_READY)); break;
        }
        need_redraw = 1;
        return;
    }
    /* heatmap: click on a row selects the channel */
    if (view == V_HEAT && x >= px0 && x <= px1 && y >= py0 && y < py1) {
        int rows[MAXCH], nr = 0;
        for (int c = 0; c < nch; c++) if (ch[c].enabled || c == sel) rows[nr++] = c;
        if (nr) { int r = (y - py0) * nr / (py1 - py0); if (r >= 0 && r < nr) { sel = rows[r]; need_redraw = 1; } }
    }
}

static void on_signal(int sig) { (void)sig; quit_flag = 1; }

void app_started(void)
{
    font_asc = gfx_font_ascent(FONT_NORMAL);
    font_b_asc = gfx_font_ascent(FONT_BOLD);
    need_layout = need_redraw = 1;
#ifdef TEST_HOOK
    TEST_HOOK
#endif
}

void app_resize(int w, int h) { ww = w; wh = h; need_layout = need_redraw = 1; }
void app_click(int x, int y) { if (need_layout) { layout(); need_layout = 0; } click(x, y); }
void app_motion(int x, int y) { hover_x = x; hover_y = y; need_redraw = 1; }
void app_leave(void) { hover_x = hover_y = -1; need_redraw = 1; }

void app_key(int k)
{
    if (k == KEY_SPACE) { if (rstate == R_IDLE) start_logging(); else stop_logging(0, NULL); }
    else if (k == KEY_ESC) stop_logging(0, NULL);
    else if (k == 'M') do_mark();
    else if (k == 'V') { view = view == V_TIME ? V_HEAT : V_TIME; need_layout = 1; }
    else if (k == 'R') { range_i = (range_i + 1) % 4; need_layout = 1; }
    else if (k == 'E' && rstate == R_IDLE && sel >= 0) ch[sel].enabled = !ch[sel].enabled;
    else if (k == 'Q') quit_flag = 1;
    need_redraw = 1;
}

void app_close_request(void) { quit_flag = 1; }

void app_tick(void)
{
    step_logging();
    long s = now_ms() / 1000;               /* countdown refresh */
    if (s != last_second) { last_second = s; need_redraw = 1; }
    if (need_redraw) { redraw(); need_redraw = 0; }
}

int app_should_quit(void) { return quit_flag; }

void app_emergency(void) { radio_restore(); }

static void usage(const char *p)
{
    printf("Noise Next %s - HF noise floor logger for the Yaesu FT-891\n\n"
           "Usage: %s [options]\n"
           "  -p PORT    serial port (default: from config, e.g. %s)\n"
           "  -b BAUD    CAT speed (4800/9600/19200/38400)\n"
           "  -i SEC     cycle interval in seconds\n"
           "  --start    start logging immediately\n"
           "  --demo     try it without a radio (simulated data)\n"
           "  -h         help\n\n"
           "Settings: %s\n", VERSION, p, plat_default_port, plat_config_hint());
}

int main(int argc, char **argv)
{
    int autostart = 0;
    setlocale(LC_ALL, "");
#ifndef _WIN32
    if (strcmp(nl_langinfo(CODESET), "UTF-8") != 0)
        if (!setlocale(LC_CTYPE, "C.UTF-8")) setlocale(LC_CTYPE, "en_US.UTF-8");
#endif
    setlocale(LC_NUMERIC, "C");
    snprintf(cfg.port, sizeof cfg.port, "%s", plat_default_port);
    load_config();

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) snprintf(cfg.port, sizeof cfg.port, "%s", argv[++i]);
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) cfg.baud = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-i") && i + 1 < argc) { cfg.interval_s = atoi(argv[++i]); if (cfg.interval_s < 1) cfg.interval_s = 1; }
        else if (!strcmp(argv[i], "--start")) autostart = 1;
        else if (!strcmp(argv[i], "--demo")) cfg.demo = 1;
        else { usage(argv[0]); return !strcmp(argv[i], "-h") ? 0 : 1; }
    }
    for (int i = 0; i < nch; i++) hist_alloc(&ch[i]);
    if (sel >= nch) sel = 0;
    srand((unsigned)time(NULL));
    init_logdir();
    if (cfg.demo) demo_prefill(); else load_history();

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifdef SIGHUP
    signal(SIGHUP, on_signal);
#endif
    set_status(cfg.demo ? T(T_DEMO_NOTE) : T(T_READY));
    if (autostart) start_logging();

    build_colors();
    PlatWindow pw = { "Noise Next " VERSION, ww, wh, 1100, 700, colname, C_TOTAL, C_BG };
    int rc = plat_run(&pw);

    stop_logging(0, NULL);
    radio_close();
    return rc;
}
