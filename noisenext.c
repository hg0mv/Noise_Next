/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Noise Next - HF noise floor logger for the Yaesu FT-891 (other radios through Hamlib)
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
 *   rig.c, rig.h  - Hamlib rigctld control (taken over from SSTV Next)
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
#include <ctype.h>
#ifndef _WIN32
#include <langinfo.h>
#endif
#include "rig.h"
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define VERSION   "0.2-beta"
#define MAXCH     16
#define HIST_MAX  20160          /* points per channel: 14 days at 60 s */
#define MAXMARK   400
#define MAXCAL    32
#define MAXSAMP   64
#define DB_MIN    (-60.0)        /* graph range, dB relative to S9 */
#define DB_MAX    (30.0)
#define S9_DBM    (-73.0)        /* HF: S9 = -73 dBm */
#define RECONNECT_MS 10000       /* lost connection: reopen the port this often */
#define CMP_WIN   1800           /* marker comparison: +-30 minutes */

const char *plat_app_name = "noisenext";

/* ================================================================== */
/* Settings                                                           */
/* ================================================================== */

enum { BK_NATIVE, BK_HAMLIB, BK_RIGCTLD };   /* built-in FT-891 CAT, own rigctld, a running rigctld */

static struct {
    char port[256];
    int  baud;
    int  backend;
    int  rig_model;
    char rig_name[80];   /* "Yaesu FT-891" from the Hamlib model list */
    char server[80];     /* host:port of a running rigctld ("" = 127.0.0.1:4532) */
    int  dtr_on, rts_on; /* Hamlib: keep DTR / RTS high (interface powered from the port) */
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
} cfg = { "", 38400, BK_NATIVE, 1036, "Yaesu FT-891", "", 0, 0, 1, 0, "USB", 60, 400, 10, 100, 20, 10, 0, 0, 3, 0 };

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

/* marker kinds, stored in the "automatic" column of events_*.csv */
enum { MK_MANUAL = 0, MK_ALARM = 1, MK_LOST = 2, MK_RESTORED = 3 };
typedef struct { time_t t; int num; int automatic; char text[64]; } Marker;
static Marker mark[MAXMARK];
static int    nmark, mark_counter;
static int    msel = -1;          /* selected marker (comparison), -1 = none */

/* ================================================================== */
/* Texts                                                              */
/* ================================================================== */

enum { T_START, T_STOP, T_TIMELINE, T_HEATMAP, T_RANGE, T_MARK, T_LANG,
       T_READY, T_LOGGING, T_STOPPED, T_NORADIO, T_NOPORT, T_CATERR,
       T_CHANNELS, T_NOW, T_BASE, T_DELTA, T_MINMAX, T_SAMPLES, T_NEXT,
       T_CYCLE, T_ALARM, T_NODATA, T_LOGDIR, T_MARKED, T_HINT, T_HEAT_TITLE,
       T_TIME_TITLE, T_LEGEND, T_RX_ONLY, T_RIG_BUSY, T_RADIO, T_RADIO_BTN,
       T_HL_NOSTR, T_ENABLED, T_DISABLED, T_SEC, T_LOGERR, T_DEMO_NOTE, T_EST,
       T_VIEW, T_PROFILE, T_PROF_TITLE, T_SAMPLES_N,
       T_LINK_LOST, T_LINK_OK, T_RECONN_FMT, T_NOT_RESTORED,
       T_MARK_HINT, T_BEFORE, T_AFTER, T_MDIFF, T_MCOLLECT, T_OK,
       T_SETTINGS, T_SET_PORT, T_REFRESH, T_NOPORTS, T_BAUD, T_INTERVAL, T_ALARMDB, T_MODE,
       T_PREAMP, T_ATT, T_AGC, T_NB, T_KEEP, T_FAST, T_MID, T_SLOW,
       T_ON_CH, T_NAME, T_FREQ, T_ADD, T_DEFAULTS, T_SAVE, T_CANCEL,
       T_ERR_NAME, T_ERR_FREQ, T_ERR_NOCH, T_ERR_NUM, T_ERR_PORT, T_SAVED, T_SAVE_ERR,
       T_NOSET_LOG, T_DEMO_DROP, T_SET_KEYS,
       T_CTRL, T_BK_NATIVE, T_BK_HAMLIB, T_BK_RIGCTLD, T_MODEL_FMT, T_NOMODELS, T_SELECTED,
       T_NATIVE_NOTE, T_EXT_NOTE, T_OWN_NOTE, T_PORT, T_LIST, T_BAUD_DEF, T_TEST, T_SERVER,
       T_KEEPON, T_APPLY, T_CLOSE, T_RDLG_KEYS, T_TESTING, T_NAT_OK, T_RIG_SAVED, T_SEL_MODEL,
       T_KEEPON_NOTE, T_SETTLE, T_NSAMP, T_SAMPMS, T_LASTCYC, T_CYC_HINT, T_DROPPED, T_SLOWCAT, T_FASTCAT, T_SKIPPED,
       T_COUNT };

static const char *txt[2][T_COUNT] = {
  { "Naplózás", "Stop", "Idővonal", "Hőtérkép", "Tartomány", "Jelölő", "English",
    "Kész. Indítás: Naplózás (szóköz).", "Naplózás", "Naplózás leállítva, a rádió visszaállítva.",
    "Nincs válasz a rádiótól – ellenőrizd a portot és a CAT sebességet.",
    "Nem nyitható meg a soros port", "CAT hiba – naplózás leállítva.",
    "Csatornák", "Most", "Alapszint (24 ó medián)", "Eltérés", "Min / max (24 ó)",
    "Minták (24 ó)", "Következő ciklus", "ciklus", "RIASZTÁS", "nincs adat",
    "Naplók", "Jelölő elhelyezve", "Szóköz: start/stop  M: jelölő  V: nézet  R: tartomány  E: csatorna be/ki  S: beállítások  C: rádió  Q: kilépés",
    "Hőtérkép – zajszint csatornánként az idő függvényében", "Idővonal – zajszint",
    "S-skála", "A program csak vesz, nem ad.",
    "A rádió kapcsolat épp indul – próbáld újra egy pillanat múlva.",
    "Rádió / CAT", "Rádió / CAT…",
    "Ez a rádió a Hamlibben nem tud S-mérőt olvasni.",
    "be", "ki", "mp", "Naplófájl nem írható:", "Demó: az elmúlt 24 óra szimulált adat.",
    "becsült",
    "Nézet", "Napi profil", "Napi profil – óránkénti medián, helyi idő", "minta",
    "Kapcsolat megszakadt", "Kapcsolat helyreállt",
    "%s  ·  újrapróbálás %ld mp múlva  ·  %d. kísérlet",
    "A rádió nem érhető el – a beállításait nem sikerült visszaállítani.",
    "Írd be, mi történt (pl. hűtő kikapcsolva).   Enter: mentés   Esc: szöveg nélkül",
    "Előtte", "Utána", "Különbség", "még gyűlik", "OK",
    "Beállítások", "Soros port (CAT)", "Frissítés", "Nem található soros port.", "CAT sebesség",
    "Ciklusidő (mp)", "Riasztási küszöb (dB)", "Mód",
    "Előerősítő", "Csillapító (ATT)", "AGC", "Zajzár + NR", "marad", "gyors", "közép", "lassú",
    "Be", "Név", "Frekvencia (kHz)", "+ Csatorna", "Alapértékek", "Mentés", "Mégse",
    "Hibás csatornanév: 1–7 karakter, vessző nélkül, egyedi.",
    "Hibás frekvencia: 100 kHz és 56 MHz között.", "Legalább egy csatorna kell.",
    "Ciklusidő: 1–3600 mp, riasztás: 1–60 dB, várakozás: 50–5000 ms, mérések: 1–64, köztük: 20–5000 ms.", "Add meg a soros portot.",
    "Beállítások mentve.", "A beállítások nem menthetők:",
    "Naplózás közben a beállítások nem nyithatók meg.",
    "Demó: kapcsolatvesztés szimulálva (D: vissza).",
    "Tab: következő mező   Enter: mentés   Esc: mégse",
    "Vezérlés", "FT-891 (beépített)", "Hamlib", "rigctld (futó)",
    "Rádió modell – gépelj a kereséshez   (%d / %d)",
    "Nincs modell lista: a Hamlib rigctl nem található. Linuxon: sudo apt install libhamlib-utils",
    "Kiválasztva", "csak FT-891, Hamlib nélkül",
    "modell: a rigctld-ben", "saját rigctld, bármely rádió",
    "Port", "Lista", "Alap", "Teszt", "Szerver",
    "Folyamatosan be", "Mentés és teszt", "Bezár",
    "Tab: mező   ↑↓: modell   Enter: mentés és teszt   Esc: bezár",
    "Kapcsolódás…", "FT-891 rendben – %.4f MHz, S-mérő: %s",
    "Rádió beállítások mentve.", "Válassz rádió modellt a listából.",
    "DTR/RTS vonalról táplált CAT illesztőhöz",
    "Beállási idő (ms)", "Mérés / csatorna", "Mérésköz (ms)",
    "Utolsó ciklus", "minden csatorna, kb. %d mp kell", "Eldobott olvasás", "Lassú CAT", "Alap", "Nem hangolt át" },
  { "Start logging", "Stop", "Timeline", "Heatmap", "Range", "Mark", "Magyar",
    "Ready. Start: Start logging (Space).", "Logging", "Logging stopped, radio restored.",
    "No answer from the radio - check the port and CAT rate.",
    "Cannot open serial port", "CAT error - logging stopped.",
    "Channels", "Now", "Baseline (24 h median)", "Difference", "Min / max (24 h)",
    "Samples (24 h)", "Next cycle", "cycle", "ALARM", "no data",
    "Logs", "Marker placed", "Space: start/stop  M: mark  V: view  R: range  E: channel on/off  S: settings  C: radio  Q: quit",
    "Heatmap - noise floor per channel over time", "Timeline - noise floor",
    "S scale", "The program only receives, it never transmits.",
    "The radio link is starting - try again in a moment.",
    "Radio / CAT", "Radio / CAT…",
    "This radio cannot read the S-meter through Hamlib.",
    "on", "off", "s", "Cannot write log file:", "Demo: the last 24 hours are simulated data.",
    "estimate",
    "View", "Daily profile", "Daily profile - hourly median, local time", "samples",
    "Connection lost", "Connection restored",
    "%s  ·  retry in %ld s  ·  attempt %d",
    "Radio not reachable - its settings could not be restored.",
    "Describe what happened (e.g. fridge switched off).   Enter: save   Esc: no text",
    "Before", "After", "Difference", "collecting", "OK",
    "Settings", "Serial port (CAT)", "Refresh", "No serial ports found.", "CAT rate",
    "Cycle time (s)", "Alarm threshold (dB)", "Mode",
    "Preamp", "Attenuator", "AGC", "Noise blanker + NR", "keep", "fast", "mid", "slow",
    "On", "Name", "Frequency (kHz)", "+ Channel", "Defaults", "Save", "Cancel",
    "Bad channel name: 1-7 characters, no comma, unique.",
    "Bad frequency: between 100 kHz and 56 MHz.", "At least one channel is needed.",
    "Cycle time: 1-3600 s, alarm: 1-60 dB, wait: 50-5000 ms, readings: 1-64, apart: 20-5000 ms.", "Enter the serial port.",
    "Settings saved.", "Cannot save the settings:",
    "Settings cannot be opened while logging.",
    "Demo: simulated connection loss (D: restore).",
    "Tab: next field   Enter: save   Esc: cancel",
    "Control", "FT-891 (built-in)", "Hamlib", "rigctld (running)",
    "Radio model - type to search   (%d of %d)",
    "No model list: Hamlib rigctl not found. Linux: sudo apt install libhamlib-utils",
    "Selected", "FT-891 only, no Hamlib needed",
    "the model is set in that rigctld", "own rigctld, any radio",
    "Port", "List", "Default", "Test", "Server",
    "Keep on", "Save and test", "Close",
    "Tab: next field   ↑↓: model   Enter: save and test   Esc: close",
    "Connecting…", "FT-891 OK - %.4f MHz, S-meter: %s",
    "Radio settings saved.", "Select a radio model from the list.",
    "for a CAT interface powered from DTR/RTS",
    "Settle time (ms)", "Readings / channel", "Reading interval (ms)",
    "Last cycle", "all channels, needs about %d s", "Dropped readings", "Slow CAT", "Default", "Did not tune" }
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

typedef struct { char name[8]; long freq; int enabled; } ChanDef;

static const char *onoff_str(int v) { return v < 0 ? "keep" : v ? "on" : "off"; }
static const char *agc_str(int v)   { return v < 0 ? "keep" : v == 1 ? "fast" : v == 2 ? "mid" : "slow"; }

/* Writes the whole config from cfg and the given channel list.
 * scal_lines: the user's "scal=" lines to keep (n_scal = 0: commented examples).
 * Written to a temporary file first, then renamed over the old one. */
static int write_config(const char *path, const ChanDef *cd, int n, char (*scal_lines)[128], int n_scal)
{
    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f,
        "# Noise Next settings\n"
        "# CAT port (Linux: /dev/ttyUSB0 or /dev/serial/by-id/..., Windows: e.g. COM3 - the Enhanced port of the FT-891)\n"
        "port=%s\n"
        "# CAT speed (FT-891 menu 05-06 CAT RATE); with Hamlib 0 = the model's default\n"
        "baud=%d\n"
        "# Language: en or hu\n"
        "lang=%s\n"
        "# Radio control: native = built-in FT-891 CAT, hamlib = Hamlib rigctld started by the program,\n"
        "# rigctld = a rigctld that already runs (rig_server=host:port, empty = 127.0.0.1:4532)\n"
        "backend=%s\n"
        "rig_model=%d\n"
        "rig_name=%s\n"
        "rig_server=%s\n"
        "# Hamlib: keep DTR / RTS on (+V), e.g. for an interface powered from the port\n"
        "dtr_on=%d\n"
        "rts_on=%d\n"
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
        "preamp=%s\n"
        "att=%s\n"
        "agc=%s\n"
        "nb=%s\n"
        "\n"
        "# Channels: name,frequency in Hz[,0 = disabled]. Pick a QUIET frequency on each band.\n",
        cfg.port, cfg.baud, cfg.lang ? "en" : "hu",
        cfg.backend == BK_HAMLIB ? "hamlib" : cfg.backend == BK_RIGCTLD ? "rigctld" : "native",
        cfg.rig_model, cfg.rig_name, cfg.server, cfg.dtr_on, cfg.rts_on, cfg.mode, cfg.interval_s, cfg.settle_ms, cfg.samples, cfg.sample_ms,
        cfg.percentile, cfg.alarm_db, onoff_str(cfg.preamp), onoff_str(cfg.att), agc_str(cfg.agc),
        onoff_str(cfg.nb));
    for (int i = 0; i < n; i++) {
        if (cd[i].enabled) fprintf(f, "channel=%s,%ld\n", cd[i].name, cd[i].freq);
        else fprintf(f, "channel=%s,%ld,0\n", cd[i].name, cd[i].freq);
    }
    fprintf(f, "\n# S-meter calibration: raw value (0-255),dB relative to S9. Default is an estimate.\n");
    if (n_scal == 0) fprintf(f, "# scal=0,-54\n# scal=130,0\n# scal=255,60\n");
    for (int i = 0; i < n_scal; i++) fprintf(f, "%s\n", scal_lines[i]);
    int bad = ferror(f);
    if (fclose(f) != 0 || bad) { remove(tmp); return -1; }
    if (plat_replace_file(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}

static void write_default_config(const char *path)
{
    ChanDef cd[MAXCH];
    int n = 0;
    for (size_t i = 0; i < sizeof default_channels / sizeof default_channels[0] && n < MAXCH; i++, n++) {
        snprintf(cd[n].name, sizeof cd[n].name, "%s", default_channels[i].name);
        cd[n].freq = default_channels[i].f;
        cd[n].enabled = 1;
    }
    write_config(path, cd, n, NULL, 0);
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
        else if (!strcmp(k, "backend")) cfg.backend = !strcasecmp(v, "hamlib") ? BK_HAMLIB : !strcasecmp(v, "rigctld") ? BK_RIGCTLD : BK_NATIVE;
        else if (!strcmp(k, "rig_model")) cfg.rig_model = atoi(v);
        else if (!strcmp(k, "rig_name")) snprintf(cfg.rig_name, sizeof cfg.rig_name, "%.79s", v);
        else if (!strcmp(k, "rig_server")) snprintf(cfg.server, sizeof cfg.server, "%.79s", v);
        else if (!strcmp(k, "dtr_on")) cfg.dtr_on = atoi(v) != 0;
        else if (!strcmp(k, "rts_on")) cfg.rts_on = atoi(v) != 0;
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
    if (cfg.baud < 0 || (cfg.baud == 0 && cfg.backend == BK_NATIVE)) cfg.baud = 38400;   /* "default" is Hamlib's only */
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

/* Adds a marker in time order and appends it to events_*.csv.
 * Manual markers get the next number; an empty text becomes "M<number>".
 * Returns the marker's index in mark[]. */
static int add_marker(time_t t, int kind, const char *text)
{
    if (nmark >= MAXMARK) {
        memmove(mark, mark + 1, sizeof mark[0] * (MAXMARK - 1));
        nmark--;
        if (msel >= 0) msel--;
    }
    int pos = nmark;
    while (pos > 0 && mark[pos - 1].t > t) pos--;
    memmove(mark + pos + 1, mark + pos, sizeof mark[0] * (size_t)(nmark - pos));
    nmark++;
    if (msel >= pos) msel++;
    Marker *m = &mark[pos];
    m->t = t;
    m->automatic = kind;
    m->num = kind == MK_MANUAL ? ++mark_counter : 0;
    if (text && *text) snprintf(m->text, sizeof m->text, "%s", text);
    else snprintf(m->text, sizeof m->text, "M%d", m->num);
    for (char *c = m->text; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
    char iso[40], line[200];
    iso_utc(iso, sizeof iso, t);
    snprintf(line, sizeof line, "%s,%lld,%d,%d,%s", iso, (long long)t, m->num, m->automatic, m->text);
    log_append("events", "utc,epoch,number,automatic,text", line, t);
    return pos;
}

/* ================================================================== */
/* Radio: demo simulation                                             */
/* ================================================================== */

static struct { long fa; char md; } sim = { 7100000, '2' };
static int sim_fail;              /* demo: D key simulates a lost connection */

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
    if (sim_fail) return -1;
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
    if (cfg.demo) { if (sim_fail) return -1; sim_set(cmd); return 0; }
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
    if (cfg.demo) {
        if (!sim_fail) return 0;
        snprintf(err, n, "%s: %s", T(T_NOPORT), "demo");
        return -1;
    }
    if (ser_open(cfg.port, cfg.baud, e, sizeof e) == 0) return 0;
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

/* Hamlib runs as rigctld: the program's own (started with the model, port and
 * speed of the Radio dialog) or one the user already runs. Same code on Linux
 * and Windows; the Windows package carries rigctld.exe in its hamlib folder. */
/* Hamlib knows no per-band memory: only the frequency and mode at Start are restored */
static struct { int ok; double f; char mode[16]; int width; } hsaved;

static void rig_take_cfg(void)
{
    rig_cfg_mode = cfg.backend == BK_RIGCTLD ? RIGC_EXTERNAL : RIGC_OWN;
    rig_cfg_model = cfg.rig_model;
    rig_cfg_baud = cfg.baud;
    rig_cfg_dtr = cfg.dtr_on;
    rig_cfg_rts = cfg.rts_on;
    snprintf(rig_cfg_port, sizeof rig_cfg_port, "%s", cfg.port);
    snprintf(rig_cfg_server, sizeof rig_cfg_server, "%s", cfg.server);
    snprintf(rig_cfg_name, sizeof rig_cfg_name, "%s", cfg.rig_name[0] ? cfg.rig_name : "Hamlib");
    rig_lang = cfg.lang;
}

static int hl_open(char *err, size_t n)
{
    if (rig_busy()) { snprintf(err, n, "%s", T(T_RIG_BUSY)); return -1; }
    if (rig_enabled) return 0;
    rig_take_cfg();
    if (rig_apply() != 0) { snprintf(err, n, "%s", rig_status); return -1; }
    return 0;
}

static int hl_get_mode(char *mode, size_t mn, int *width)
{
    char b[96];
    if (rig_query("m\n", b, sizeof b) != 0) return -1;
    char *nl = strchr(b, '\n');
    if (!nl) return -1;
    *nl = 0;
    snprintf(mode, mn, "%.15s", b);
    *width = atoi(nl + 1);
    return 0;
}

static void hl_set_mode(const char *mode, int width)
{
    char cmd[48];
    snprintf(cmd, sizeof cmd, "M %.15s %d\n", mode, width);
    rig_cmd(cmd);
}

static void hl_set_freq(double f)
{
    char cmd[48];
    snprintf(cmd, sizeof cmd, "F %.0f\n", f);
    rig_cmd(cmd);
}

static int hl_begin(char *err, size_t n)
{
    double v;
    memset(&hsaved, 0, sizeof hsaved);
    if (rig_get_freq(&hsaved.f) != 0) { snprintf(err, n, "%s", T(T_NORADIO)); return -1; }
    if (rig_get_level("STRENGTH", &v) == -2) { snprintf(err, n, "%s", T(T_HL_NOSTR)); return -1; }
    if (hl_get_mode(hsaved.mode, sizeof hsaved.mode, &hsaved.width) != 0) hsaved.mode[0] = 0;
    hsaved.ok = 1;
    return 0;
}

static int next_enabled(int from);
static int hl_enter(int c)
{
    char cmd[48];
    snprintf(cmd, sizeof cmd, "F %ld\n", ch[c].freq);
    if (rig_cmd(cmd) == -1) return -1;
    /* the mode once per cycle (first channel): every extra CAT command costs time
       on slow radios (FT-857 at 9600 baud) */
    if (c == next_enabled(0)) { sleep_ms(80); hl_set_mode(cfg.mode, 0); }   /* 0: the normal passband */
    return 0;
}

static int hl_read(int *raw, double *db)
{
    double v;
    if (rig_get_level("STRENGTH", &v) != 0) return -1;
    *raw = -1;
    *db = v;                                 /* Hamlib STRENGTH: dB relative to S9 */
    return 0;
}

static void hl_restore(void)
{
    if (!hsaved.ok) return;
    hl_set_freq(hsaved.f);
    sleep_ms(80);
    if (hsaved.mode[0]) hl_set_mode(hsaved.mode, hsaved.width);
    hsaved.ok = 0;
}

/* ---- common interface ---- */

static int using_hamlib(void) { return cfg.backend != BK_NATIVE && !cfg.demo; }

static int radio_open(char *err, size_t n)
{
    if (!using_hamlib()) return nat_open(err, n);
    return hl_open(err, n);
}

static int radio_begin(char *err, size_t n)
{
    if (using_hamlib()) return hl_begin(err, n);
    return nat_begin(err, n);
}

static int radio_enter(int c)
{
    if (using_hamlib()) return hl_enter(c);
    return nat_enter(c);
}

static int radio_read(int *raw, double *db)
{
    if (using_hamlib()) return hl_read(raw, db);
    return nat_read(raw, db);
}

static void radio_restore(void)
{
    if (using_hamlib()) { hl_restore(); return; }
    nat_restore();
}

/* is the radio answering? (after a reconnect: the saved settings stay as they are) */
static int radio_probe(void)
{
    if (using_hamlib()) { double f; return rig_get_freq(&f); }
    char r[32];
    return cat_get("FA;", r, sizeof r);
}

static void radio_close(void)
{
    if (rig_enabled && !rig_busy()) rig_shutdown();
    ser_close();
}

static int radio_connected(void)
{
    if (using_hamlib()) return rig_enabled;
    return cfg.demo ? !sim_fail : ser_is_open();
}

/* ================================================================== */
/* Scheduler                                                           */
/* ================================================================== */

enum { R_IDLE, R_WAIT, R_SETTLE, R_SAMPLE, R_LOST };
static int    rstate = R_IDLE;
static long   t_next, next_cycle, retry_at;
static int    cur_ch = -1, nsamp, read_errors, cycles, retries;
static long   cyc_start, last_cycle_ms;   /* how long the last full cycle took */
/* slow CAT links: extra wait learnt while logging (read errors and empty S0
   readings make it longer, a long run of good readings shorter again) */
#define ADAPT_MAX 600
static int    adapt_ms, susp_tries, n_dropped, last_dropped;   /* dropped: in this / the last cycle */
static int    n_skipped, last_skipped;   /* channels the radio did not tune to */
static char   skip_names[80], last_skip_names[80];
static int    prof_dirty = 1;       /* daily profile must be recomputed */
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
    if (rstate == R_LOST) {
        /* one last try to reach the radio, so its settings can be restored */
        char err[600];
        if (radio_open(err, sizeof err) == 0 && radio_probe() == 0) radio_restore();
        else if (!msg) msg = T(T_NOT_RESTORED);
    } else radio_restore();
    radio_close();
    rstate = R_IDLE;
    cur_ch = -1;
    set_status(msg ? msg : error ? T(T_CATERR) : T(T_STOPPED));
}

/* The radio stopped answering (cable pulled, radio switched off, USB reset).
 * Logging goes on: the port is closed and reopened every RECONNECT_MS.
 * The radio settings saved at Start (saved, bsave) are kept, so Stop
 * still restores the original state. */
static void link_lost(void)
{
    radio_close();
    add_marker(time(NULL), MK_LOST, T(T_LINK_LOST));
    rstate = R_LOST;
    cur_ch = -1;
    retries = 0;
    retry_at = now_ms() + RECONNECT_MS;
    need_redraw = 1;
}

static void try_reconnect(void)
{
    char err[600];
    retries++;
    if (radio_open(err, sizeof err) == 0 && radio_probe() == 0) {
        add_marker(time(NULL), MK_RESTORED, T(T_LINK_OK));
        rstate = R_WAIT;
        next_cycle = now_ms();
        read_errors = 0;
        set_status(T(T_LINK_OK));
    } else {
        radio_close();
        retry_at = now_ms() + RECONNECT_MS;
    }
    need_redraw = 1;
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
    adapt_ms = susp_tries = n_dropped = last_dropped = n_skipped = last_skipped = 0;
    skip_names[0] = last_skip_names[0] = 0;
    last_cycle_ms = 0;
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
    prof_dirty = 1;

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

/* the frequency the radio is on now (read back after tuning) */
static int radio_get_freq(double *hz)
{
    if (using_hamlib()) return rig_get_freq(hz);
    char r[32];
    if (cat_get("FA;", r, sizeof r) < 0 || strlen(r) < 4) return -1;
    *hz = atof(r + 2);
    return 0;
}

/* Tune to channel c and check that the radio really went there; some radios
 * (or slow interfaces) miss a command now and then. Up to 3 tries, a little
 * longer wait each time. 0 = on the channel, 1 = it did not go (skip it this
 * cycle), -1 = no answer at all (link lost). */
static int tune(int c)
{
    for (int a = 0; a < 3; a++) {
        if (radio_enter(c) < 0) return -1;
        sleep_ms(100 + adapt_ms / 2 + a * 200);
        double f;
        if (radio_get_freq(&f) == 0 && fabs(f - (double)ch[c].freq) <= 20) return 0;
        adapt_ms = adapt_ms + 50 > ADAPT_MAX ? ADAPT_MAX : adapt_ms + 50;
    }
    return 1;
}

/* the next channel from "from" that the radio tunes to; -1 = end of cycle, -2 = link lost */
static int goto_channel(int from)
{
    for (int c = next_enabled(from); c >= 0; c = next_enabled(c + 1)) {
        int r = tune(c);
        if (r < 0) return -2;
        if (r == 0) return c;
        n_skipped++;
        size_t l = strlen(skip_names);
        snprintf(skip_names + l, sizeof skip_names - l, "%s%s m", l ? ", " : "", ch[c].name);
    }
    return -1;
}

static void end_cycle(void)
{
    last_cycle_ms = now_ms() - cyc_start;
    last_dropped = n_dropped; n_dropped = 0;
    last_skipped = n_skipped; n_skipped = 0;
    snprintf(last_skip_names, sizeof last_skip_names, "%s", skip_names); skip_names[0] = 0;
    cur_ch = -1;
    rstate = R_WAIT;
    need_redraw = 1;
}

/* the bottom of the S-meter: raw 0 (built-in CAT) or S0 = -54 dB (Hamlib) */
static int is_floor(int raw, double db) { return raw >= 0 ? raw == 0 : db <= -53.5; }

static void step_logging(void)
{
    if (rstate == R_IDLE) return;
    long t = now_ms();
    switch (rstate) {
    case R_WAIT:
        if (t < next_cycle) return;
        next_cycle = t + cfg.interval_s * 1000L;
        cyc_start = t;
        cycles++;
        if (next_enabled(0) < 0) { stop_logging(1, NULL); return; }
        cur_ch = goto_channel(0);
        if (cur_ch == -2) { link_lost(); return; }
        if (cur_ch < 0) { end_cycle(); return; }
        t_next = now_ms() + cfg.settle_ms + adapt_ms;
        rstate = R_SETTLE;
        need_redraw = 1;
        break;
    case R_SETTLE:
        if (t < t_next) return;
        nsamp = 0;
        susp_tries = 0;
        rstate = R_SAMPLE;
        t_next = t;
        break;
    case R_SAMPLE: {
        if (t < t_next) return;
        int raw; double db;
        if (radio_read(&raw, &db) < 0) {
            if (++read_errors >= 3) { link_lost(); return; }
            adapt_ms = adapt_ms + 100 > ADAPT_MAX ? ADAPT_MAX : adapt_ms + 100;
            t_next = now_ms() + cfg.sample_ms + adapt_ms;
            return;
        }
        read_errors = 0;
        /* an S0 / empty reading while the channel is clearly louder: slow
           interfaces sometimes answer before the meter is read. Asked again
           (twice at most), and the radio gets a little more time from now on. */
        if (is_floor(raw, db) && susp_tries < 2) {
            double ref = -1e9;
            if (nsamp > 0) { double tmp[MAXSAMP]; memcpy(tmp, samp_db, sizeof(double) * nsamp); ref = percentile(tmp, nsamp, 50); }
            else if (ch[cur_ch].has_last) ref = ch[cur_ch].last;
            if (ref >= db + 12) {
                susp_tries++;
                n_dropped++;
                adapt_ms = adapt_ms + 40 > ADAPT_MAX ? ADAPT_MAX : adapt_ms + 40;
                t_next = now_ms() + cfg.sample_ms + adapt_ms;
                return;
            }
        }
        susp_tries = 0;
        adapt_ms = adapt_ms > 15 ? adapt_ms - 15 : 0;   /* a good reading: a little faster again */
        samp_db[nsamp] = db;
        samp_raw[nsamp] = raw;
        nsamp++;
        t_next = now_ms() + cfg.sample_ms + adapt_ms;
        if (nsamp < cfg.samples) return;
        record(cur_ch);
        cur_ch = goto_channel(cur_ch + 1);
        if (cur_ch == -2) { link_lost(); return; }
        if (cur_ch < 0) { end_cycle(); return; }
        t_next = now_ms() + cfg.settle_ms + adapt_ms;
        rstate = R_SETTLE;
        need_redraw = 1;
        break;
    }
    case R_LOST:
        if (t >= retry_at) try_reconnect();
        break;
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
    /* a sample marker: the simulated 40 m evening RFI stops at 22:30 local time */
    struct tm lt = *localtime(&now);
    lt.tm_hour = 22; lt.tm_min = 30; lt.tm_sec = 0; lt.tm_isdst = -1;
    time_t mt = mktime(&lt);
    if (mt > now - 1800) mt -= 86400;
    mark[nmark].t = mt;
    mark[nmark].num = ++mark_counter;
    mark[nmark].automatic = MK_MANUAL;
    snprintf(mark[nmark].text, sizeof mark[nmark].text, "%s", cfg.lang ? "inverter switched off" : "inverter kikapcsolva");
    nmark++;
}

/* ================================================================== */
/* Graphics                                                            */
/* ================================================================== */

static int ww = 1180, wh = 740;
static int font_asc = 12, font_b_asc = 16, font_s_asc = 9, font_l_asc = 40;
static int hover_x = -1, hover_y = -1;

enum { V_TIME, V_HEAT, V_PROF, V_COUNT };
static int view = V_TIME;
static int prof_days = 7;           /* daily profile: 7 or 14 days */
static const int ranges[] = { 3600, 6 * 3600, 24 * 3600, 7 * 86400 };
static const char *range_lbl[] = { "1 h", "6 h", "24 h", "7 d" };
static int range_i = 2;

enum { C_BG, C_PANEL, C_BEZ_HI, C_BEZ_LO, C_FG, C_DIM, C_SCOPE, C_GRID, C_GRID2,
       C_KEY, C_KEY_HI, C_KEY_LO, C_KEY_SEL, C_KEY_DIS, C_KEY_GO, C_KEY_STOP,
       C_GREEN, C_YELLOW, C_ORANGE, C_RED, C_AMBER, C_BLUE, C_ROWALT, C_SEGOFF,
       C_LEDOFF, C_OUTAGE, C_BEFORE, C_AFTER, C_SHADE, C_ACCENT, C_NBASE };
/* modern instrument look: graphite panels, near-black trace area, cyan accent.
 * Amber stays reserved for markers and the baseline, green/yellow/red for levels. */
static const char *base_colors[C_NBASE] = {
    "#0b0d10", "#13161b", "#252a32", "#07080a", "#e7eaef", "#7d8693",   /* bg panel border shadow fg dim */
    "#06080a", "#131a20", "#202c36",                                     /* trace area, grid, major grid */
    "#1a1e25", "#2b313a", "#0b0d10", "#11303d", "#14171c", "#1b6b47", "#7a2b30",
    "#38d996", "#ffd23f", "#ff9a2e", "#ff5a4f", "#ffb020", "#3fb6ff", "#171b21", "#1a1f26",
    "#2a3038", "#2a1215", "#0d2133", "#2e230b", "#050607", "#2ec5e8" };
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
enum { B_START = 100, B_STOP, B_VIEW, B_RANGE, B_MARK, B_LANG, B_SETUP };

#define TOP_H   46
#define SIDE_W  150
#define RIGHT_W 270
#define CTRL_H  36

static int sb_x, sb_y, cx0, cy0, cx1, cy1, rx0, ry0, rx1, ry1, px0, px1, py0, py1;

/* small upper-case label (section titles, readout captions) */
static void caps(const char *in, char *out, size_t n)
{
    const unsigned char *p = (const unsigned char *)in;
    size_t k = 0;
    while (*p && k + 3 < n) {
        if (*p < 0x80) { out[k++] = (char)((*p >= 'a' && *p <= 'z') ? *p - 32 : *p); p++; continue; }
        if ((*p & 0xE0) == 0xC0 && p[1]) {
            unsigned c = ((p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu);
            if ((c >= 0xE0 && c <= 0xFE && c != 0xF7) || c == 0x151 || c == 0x171) c -= (c >= 0x100) ? 1 : 0x20;
            out[k++] = (char)(0xC0 | (c >> 6));
            out[k++] = (char)(0x80 | (c & 0x3F));
            p += 2;
            continue;
        }
        out[k++] = (char)*p++;
    }
    out[k] = 0;
}

static void draw_caps(int x, int y, const char *s)
{
    char b[300];
    caps(s, b, sizeof b);
    gfx_text(FONT_SMALL, x, y, b);
}

static int caps_w(const char *s)
{
    char b[300];
    caps(s, b, sizeof b);
    return gfx_text_w(FONT_SMALL, b);
}

static void draw_frame(int x, int y, int w, int h, int color)
{
    fg(color);
    gfx_fill_rect(x, y, w, 1);
    gfx_fill_rect(x, y + h - 1, w, 1);
    gfx_fill_rect(x, y, 1, h);
    gfx_fill_rect(x + w - 1, y, 1, h);
}

static void draw_panel(int x0, int y0, int x1, int y1, const char *title)
{
    fg(C_PANEL);
    gfx_fill_rect(x0, y0, x1 - x0, y1 - y0);
    draw_frame(x0, y0, x1 - x0, y1 - y0, C_BEZ_HI);
    if (title && *title) { fg(C_DIM); draw_caps(x0 + 14, y0 + font_s_asc + 12, title); }
}

/* title of the graph panel: caption + value chip (range) */
static void view_title(const char *title, const char *range)
{
    fg(C_ACCENT);
    gfx_fill_rect(cx0 + 14, cy0 + 14, 3, font_s_asc + 4);
    fg(C_FG);
    draw_caps(cx0 + 24, cy0 + 16 + font_s_asc, title);
    int x = cx0 + 24 + caps_w(title) + 14, w = bold_w(range) + 16;
    draw_frame(x, cy0 + 10, w, font_b_asc + 10, C_BEZ_HI);
    fg(C_ACCENT);
    draw_bold(x + 8, cy0 + 14 + font_b_asc - 1, range);
}

/* tooltip / info box background */
static void tip_box(int x, int y, int w, int h)
{
    fg(C_PANEL);
    gfx_fill_rect(x, y, w, h);
    draw_frame(x, y, w, h, C_KEY_HI);
}

/* flat key: 1 px outline, filled face; led = colour of a small square light or -1 */
static void draw_key(int x, int y, int w, int h, int face, int enabled, const char *lbl, int led, int center)
{
    int sel = face == C_KEY_SEL;
    fg(enabled ? face : C_KEY_DIS);
    gfx_fill_rect(x, y, w, h);
    draw_frame(x, y, w, h, !enabled ? C_KEY_DIS : sel ? C_ACCENT : face == C_KEY ? C_KEY_HI : face);
    int tx = center ? x + (w - text_w(lbl)) / 2 : x + 12;
    if (led >= 0) {
        fg(led);
        gfx_fill_rect(center && *lbl ? x + 10 : center ? x + (w - 7) / 2 : x + 10, y + h / 2 - 3, 7, 7);
        if (center && *lbl) tx += 8; else if (!center) tx = x + 25;
    }
    fg(enabled ? C_FG : C_DIM);
    draw_text(tx, y + (h + font_asc) / 2 - 1, lbl);
}

/* status chip in the top bar: outlined, light + small caps label; returns its width */
static int chip_w(const char *lbl) { return caps_w(lbl) + 30; }

static void draw_indicator(int x, int y, const char *lbl, int on, int color)
{
    int w = chip_w(lbl), h = 22;
    draw_frame(x, y, w, h, on ? color : C_BEZ_HI);
    fg(on ? color : C_LEDOFF);
    gfx_fill_rect(x + 9, y + h / 2 - 3, 7, 7);
    fg(on ? C_FG : C_DIM);
    draw_caps(x + 21, y + (h + font_s_asc) / 2, lbl);
}

/* horizontal bar-graph S-meter, S0 .. S9+40 in 2 dB segments */
static void draw_bar_meter(int x, int y, int w, double db, int has, double base, int has_base)
{
    const double lo = -54, hi = 40;
    const int nseg = 47, gap = 2, h = 16;
    double sw = (w - (nseg - 1) * gap) / (double)nseg;
    for (int i = 0; i < nseg; i++) {
        double d0 = lo + i * 2.0;
        int col = d0 < -30 ? C_GREEN : d0 < -12 ? C_YELLOW : d0 < 0 ? C_ORANGE : C_RED;
        int sx = x + (int)(i * (sw + gap)), ex = x + (int)(i * (sw + gap) + sw);
        fg(has && d0 < db ? col : C_SEGOFF);
        gfx_fill_rect(sx, y, ex - sx, h);
    }
    static const double tk[] = { -48, -36, -24, -12, 0, 20, 40 };
    static const char *tl[] = { "1", "3", "5", "7", "9", "+20", "+40" };
    for (int i = 0; i < 7; i++) {
        int tx = x + (int)((tk[i] - lo) / (hi - lo) * w);
        if (tx > x + w - 1) tx = x + w - 1;
        fg(C_DIM);
        gfx_fill_rect(tx, y + h + 3, 1, 4);
        int lw_ = gfx_text_w(FONT_SMALL, tl[i]), lx = tx - lw_ / 2;
        if (lx + lw_ > x + w) lx = x + w - lw_;
        gfx_text(FONT_SMALL, lx, y + h + 9 + font_s_asc, tl[i]);
    }
    if (has_base) {                                     /* baseline: amber mark through the bar */
        int bx = x + (int)((base - lo) / (hi - lo) * w);
        fg(C_AMBER);
        gfx_fill_rect(bx - 1, y - 5, 3, h + 10);
    }
}

/* ---- layout ---- */

static const char *view_name(int v)
{
    return v == V_TIME ? T(T_TIMELINE) : v == V_HEAT ? T(T_HEATMAP) : T(T_PROFILE);
}

static const char *btn_label(int id, char *buf, size_t n)
{
    if (id < 100) {
        snprintf(buf, n, "%-4s %.3f", ch[id].name, ch[id].freq / 1e6);
        return buf;
    }
    switch (id) {
    case B_START: return T(T_START);
    case B_STOP:  return T(T_STOP);
    case B_VIEW:  snprintf(buf, n, "%s: %s", T(T_VIEW), view_name(view)); return buf;
    case B_RANGE:
        if (view == V_PROF) snprintf(buf, n, "%s: %d d", T(T_RANGE), prof_days);
        else snprintf(buf, n, "%s: %s", T(T_RANGE), range_lbl[range_i]);
        return buf;
    case B_MARK:  return T(T_MARK);
    case B_LANG:  return T(T_LANG);
    case B_SETUP: return T(T_SETTINGS);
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
        if (ids[i] == B_VIEW) {
            w = 0;
            for (int v = 0; v < V_COUNT; v++) {
                int a = text_w(T(T_VIEW)) + text_w(": ") + text_w(view_name(v)) + 30;
                if (a > w) w = a;
            }
        }
        if (ids[i] == B_START && w < 120) w = 120;
        add_btn(x, y, w, CTRL_H, ids[i]);
        x += w + 8;
    }
    int lwid = text_w(T(T_LANG)) + 30;
    add_btn(ww - 12 - lwid, y, lwid, CTRL_H, B_LANG);
    int swid = text_w(T(T_SETTINGS)) + 30;
    add_btn(ww - 12 - lwid - 8 - swid, y, swid, CTRL_H, B_SETUP);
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
    if (id == B_SETUP) return rstate == R_IDLE;
    return 1;
}

static void draw_button(Button *b)
{
    char buf[80];
    int face = C_KEY, led = -1, center = 1, en = btn_enabled(b->id);
    if (b->id < 100) {                                  /* channel row */
        Channel *c = &ch[b->id];
        int is_sel = b->id == sel, on = c->enabled || is_sel;
        led = c->enabled ? status_led(c) : C_LEDOFF;
        if (rstate != R_IDLE && b->id == cur_ch) led = C_AMBER;
        fg(is_sel ? C_KEY_SEL : C_KEY);
        gfx_fill_rect(b->x, b->y, b->w, b->h);
        draw_frame(b->x, b->y, b->w, b->h, is_sel ? C_ACCENT : C_KEY_HI);
        fg(C_CH0 + b->id % NCHCOL);                     /* graph colour */
        gfx_fill_rect(b->x + 1, b->y + 1, 3, b->h - 2);
        fg(led);
        gfx_fill_rect(b->x + 11, b->y + b->h / 2 - 3, 7, 7);
        int ty = b->y + (b->h + font_asc) / 2 - 1;
        fg(on ? C_FG : C_DIM);
        if (is_sel) draw_bold(b->x + 25, ty, c->name); else draw_text(b->x + 25, ty, c->name);
        snprintf(buf, sizeof buf, "%.3f", c->freq / 1e6);
        fg(on ? (is_sel ? C_FG : C_DIM) : C_KEY_HI);
        draw_text(b->x + b->w - 10 - text_w(buf), ty, buf);
        return;
    }
    if (b->id == B_START) face = C_KEY_GO;
    if (b->id == B_STOP) face = C_KEY_STOP;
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

static int  mdlg_open(void);
static time_t mdlg_time(void);
static int  mdlg_num(void);

static void draw_markers(time_t t0, int range)
{
    char lbl[16];
    for (int i = 0; i < nmark; i++) {
        if (mark[i].t < t0 || mark[i].t > t0 + range) continue;
        int x = (int)tx_of(mark[i].t, t0, range);
        int k = mark[i].automatic;
        fg(k == MK_MANUAL ? C_AMBER : k == MK_RESTORED ? C_GREEN : C_RED);
        if (i == msel) lw(2); else gfx_dash();
        gfx_line(x, py0, x, py1);
        lw(1);
        if (k == MK_MANUAL) snprintf(lbl, sizeof lbl, "M%d", mark[i].num);
        else snprintf(lbl, sizeof lbl, "%s", k == MK_ALARM ? "!" : k == MK_LOST ? "×" : "OK");
        int lx = (x + 4 + (i == msel ? bold_w(lbl) : text_w(lbl)) > px1) ? x - 4 - (i == msel ? bold_w(lbl) : text_w(lbl)) : x + 4;
        if (i == msel) draw_bold(lx, py0 + font_b_asc + 2, lbl);
        else draw_text(lx, py0 + font_asc + 2, lbl);
    }
    if (mdlg_open() && mdlg_time() >= t0) {          /* marker being named */
        int x = (int)tx_of(mdlg_time(), t0, range);
        fg(C_AMBER);
        lw(2);
        gfx_line(x, py0, x, py1);
        lw(1);
        snprintf(lbl, sizeof lbl, "M%d", mdlg_num());
        draw_bold(x + 4 + bold_w(lbl) > px1 ? x - 4 - bold_w(lbl) : x + 4, py0 + font_b_asc + 2, lbl);
    }
}

/* nearest visible marker within 5 px of x, -1 if none */
static int marker_at(int x, time_t t0, int range)
{
    int best = -1, bd = 6;
    for (int i = 0; i < nmark; i++) {
        if (mark[i].t < t0 || mark[i].t > t0 + range) continue;
        int d = abs((int)tx_of(mark[i].t, t0, range) - x);
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}

/* end of the outage that starts at the MK_LOST marker i (0 = unknown) */
static time_t outage_end(int i)
{
    for (int j = i + 1; j < nmark; j++) {
        if (mark[j].automatic == MK_RESTORED) return mark[j].t;
        if (mark[j].automatic == MK_LOST) return 0;     /* program was closed meanwhile */
    }
    return rstate == R_LOST ? time(NULL) : 0;
}

/* ---- marker comparison: median before / after on one channel ---- */

typedef struct {
    time_t b0, a1;              /* windows: [b0, t) and (t, a1] */
    double before, after;
    int    nb, na, done;        /* done: the after window is complete */
} Cmp;

static double median_between(const Channel *k, time_t from, time_t to, int incl_from, int *n)
{
    static double tmp[HIST_MAX];
    int m = 0;
    for (int i = 0; i < k->n; i++) {
        int j = hist_idx(k, i);
        time_t t = k->t[j];
        if ((incl_from ? t >= from : t > from) && (incl_from ? t < to : t <= to)) tmp[m++] = k->v[j];
    }
    *n = m;
    return m ? percentile(tmp, m, 50) : 0;
}

static void compare_marker(int mi, int c, Cmp *r)
{
    time_t t = mark[mi].t, prev = t - CMP_WIN, next = t + CMP_WIN;
    for (int i = 0; i < nmark; i++) {               /* stop at the neighbouring manual markers */
        if (i == mi || mark[i].automatic != MK_MANUAL) continue;
        if (mark[i].t < t && mark[i].t > prev) prev = mark[i].t;
        if (mark[i].t > t && mark[i].t < next) next = mark[i].t;
    }
    r->b0 = prev;
    r->a1 = next;
    r->before = median_between(&ch[c], prev, t, 1, &r->nb);
    r->after = median_between(&ch[c], t, next, 0, &r->na);
    r->done = time(NULL) >= next;
}

/* cuts a UTF-8 string so that it fits into maxw pixels, adding "..." */
static void fit_text(int font, const char *s, int maxw, char *out, size_t n)
{
    snprintf(out, n, "%s", s);
    if (gfx_text_w(font, out) <= maxw) return;
    int len = (int)strlen(out);
    while (len > 0) {
        len--;
        while (len > 0 && ((unsigned char)out[len] & 0xC0) == 0x80) len--;
        if ((size_t)len + 4 > n) continue;
        memcpy(out + len, "...", 4);
        if (gfx_text_w(font, out) <= maxw) return;
    }
    snprintf(out, n, "...");
}

static int dy_of(double db)
{
    if (db < DB_MIN) db = DB_MIN;
    if (db > DB_MAX) db = DB_MAX;
    return py1 - (int)((db - DB_MIN) / (DB_MAX - DB_MIN) * (py1 - py0));
}

static void draw_cmp_box(int mi)
{
    char s[300], line[4][300], st[16];
    Marker *m = &mark[mi];
    Channel *k = &ch[sel];
    Cmp r;
    compare_marker(mi, sel, &r);
    char tm_s[40];
    strftime(tm_s, sizeof tm_s, "%m-%d %H:%M", localtime(&m->t));
    char mn[16];
    snprintf(mn, sizeof mn, "M%d", m->num);
    if (m->automatic == MK_MANUAL && strcmp(mn, m->text)) snprintf(line[0], sizeof line[0], "%s  ·  %s  ·  %s", mn, tm_s, m->text);
    else if (m->automatic == MK_MANUAL) snprintf(line[0], sizeof line[0], "%s  ·  %s", mn, tm_s);
    else snprintf(line[0], sizeof line[0], "%s  ·  %s", tm_s, m->text);
    if (r.nb) { s_text(r.before, st, sizeof st); snprintf(line[1], sizeof line[1], "%s:  %s  (%.1f dB)   %d %s", T(T_BEFORE), st, r.before, r.nb, T(T_SAMPLES_N)); }
    else snprintf(line[1], sizeof line[1], "%s:  %s", T(T_BEFORE), T(T_NODATA));
    if (r.na) { s_text(r.after, st, sizeof st); snprintf(line[2], sizeof line[2], "%s:  %s  (%.1f dB)   %d %s%s%s", T(T_AFTER), st, r.after, r.na, T(T_SAMPLES_N), r.done ? "" : "  ·  ", r.done ? "" : T(T_MCOLLECT)); }
    else snprintf(line[2], sizeof line[2], "%s:  %s", T(T_AFTER), r.done ? T(T_NODATA) : T(T_MCOLLECT));
    int dcol = C_FG;
    if (r.nb && r.na) {
        double d = r.after - r.before;
        snprintf(line[3], sizeof line[3], "%s (%s m):  %+.1f dB", T(T_MDIFF), k->name, d);
        dcol = d <= -3 ? C_GREEN : d >= 3 ? C_RED : C_FG;
    } else snprintf(line[3], sizeof line[3], "%s (%s m):  –", T(T_MDIFF), k->name);

    /* the two windows and their medians */
    int range = ranges[range_i];
    time_t t0 = time(NULL) - range;
    int xb0 = (int)tx_of(r.b0 < t0 ? t0 : r.b0, t0, range), xm = (int)tx_of(m->t, t0, range);
    int xa1 = (int)tx_of(r.a1, t0, range);
    if (xa1 > px1) xa1 = px1;
    if (m->t >= t0) {
        if (r.nb) { fg(C_BLUE); lw(2); gfx_line(xb0, dy_of(r.before), xm, dy_of(r.before)); }
        if (r.na) { fg(C_AMBER); lw(2); gfx_line(xm, dy_of(r.after), xa1, dy_of(r.after)); }
        lw(1);
    }

    int maxw = px1 - px0 - 40, bw = 0;
    for (int i = 0; i < 4; i++) {
        int ind = (i == 1 || i == 2) ? 8 : 0;          /* lines 1 and 2 have a colour tag */
        fit_text(i == 0 ? FONT_BOLD : FONT_NORMAL, line[i], maxw - ind, s, sizeof s);
        snprintf(line[i], sizeof line[i], "%s", s);
        int w = (i == 0 ? bold_w(line[i]) : text_w(line[i])) + ind;
        if (w > bw) bw = w;
    }
    bw += 4;
    int lh = font_asc + 8, bh = font_b_asc + 10 + 3 * lh + 6;
    int bx = px0 + 8, by = py1 - bh - 8;
    tip_box(bx, by, bw + 20, bh);
    fg(m->automatic == MK_MANUAL ? C_AMBER : m->automatic == MK_RESTORED ? C_GREEN : C_RED);
    gfx_fill_rect(bx, by, 3, bh);
    fg(C_FG);
    draw_bold(bx + 12, by + font_b_asc + 6, line[0]);
    int y = by + font_b_asc + 10 + font_asc + 2;
    fg(C_BLUE);  gfx_fill_rect(bx + 12, y - font_asc + 2, 3, font_asc - 2);
    fg(C_FG);    draw_text(bx + 20, y, line[1]); y += lh;
    fg(C_AMBER); gfx_fill_rect(bx + 12, y - font_asc + 2, 3, font_asc - 2);
    fg(C_FG);    draw_text(bx + 20, y, line[2]); y += lh;
    fg(dcol);    draw_text(bx + 12, y, line[3]);
}

static void draw_timeline(void)
{
    char s[200];
    time_t now = time(NULL);
    int range = ranges[range_i];
    time_t t0 = now - range;

    draw_panel(cx0, cy0, cx1, cy1, NULL);
    view_title(T(T_TIME_TITLE), range_lbl[range_i]);

    fg(C_SCOPE);
    gfx_fill_rect(px0, py0, px1 - px0, py1 - py0);
    draw_frame(px0 - 1, py0 - 1, px1 - px0 + 2, py1 - py0 + 2, C_GRID2);

    /* connection outages */
    time_t lost[MAXMARK];
    int nlost = 0;
    for (int i = 0; i < nmark; i++) {
        if (mark[i].automatic != MK_LOST) continue;
        lost[nlost++] = mark[i].t;
        time_t e = outage_end(i);
        if (!e || e < t0 || mark[i].t > now) continue;
        int x0 = (int)tx_of(mark[i].t < t0 ? t0 : mark[i].t, t0, range);
        int x1 = (int)tx_of(e > now ? now : e, t0, range);
        fg(C_OUTAGE);
        gfx_fill_rect(x0, py0, x1 - x0 + 1, py1 - py0);
    }
    /* marker comparison windows */
    if (msel >= 0 && msel < nmark && sel >= 0) {
        Cmp r;
        compare_marker(msel, sel, &r);
        time_t mt = mark[msel].t;
        if (mt >= t0) {
            int xb = (int)tx_of(r.b0 < t0 ? t0 : r.b0, t0, range), xm = (int)tx_of(mt, t0, range);
            int xa = (int)tx_of(r.a1 > now ? now : r.a1, t0, range);
            fg(C_BEFORE); gfx_fill_rect(xb, py0, xm - xb, py1 - py0);
            fg(C_AFTER);  gfx_fill_rect(xm, py0, xa - xm, py1 - py0);
        }
    }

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

    /* the line breaks where data is missing: a long gap or a lost connection */
    int gap = 2 * cfg.interval_s + 60;
    for (int pass = 0; pass < 2; pass++)          /* others first, selected on top */
        for (int c = 0; c < nch; c++) {
            if ((pass == 0) == (c == sel)) continue;
            Channel *k = &ch[c];
            if (!k->enabled && c != sel) continue;
            fg(C_CH0 + c % NCHCOL);
            if (c == sel) gfx_lw_round(2); else lw(1);
            int have = 0, lx = 0, ly = 0, li = 0;
            time_t lt = 0;
            for (int i = 0; i < k->n; i++) {
                int j = hist_idx(k, i);
                if (k->t[j] < t0) continue;
                int x = (int)tx_of(k->t[j], t0, range), y = dy_of(k->v[j]);
                int brk = 0;
                while (li < nlost && lost[li] <= k->t[j]) { if (have && lost[li] > lt) brk = 1; li++; }
                if (have && !brk && k->t[j] - lt <= gap) gfx_line(lx, ly, x, y);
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

    if (msel >= 0 && msel < nmark && sel >= 0) draw_cmp_box(msel);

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
            tip_box(tx - 6, py0 + 22, tw + 12, font_asc + 10);
            fg(C_FG);
            draw_text(tx, py0 + 26 + font_asc, s);
        }
    }
}

/* colour scale legend, bottom right under the time axis */
static void draw_legend(int ly)
{
    int lwd = 200, lx = px1 - lwd - text_w("S9+20") - 8;
    for (int i = 0; i < NGRAD; i++) {
        fg(C_GRAD0 + i);
        gfx_fill_rect(lx + i * lwd / NGRAD, ly, lwd / NGRAD + 1, 10);
    }
    fg(C_DIM);
    draw_text(lx - text_w("S0") - 6, ly + 9, "S0");
    draw_text(lx + lwd + 6, ly + 9, "S9+20");
}

/* rows of the heatmap and the daily profile: enabled channels + the selected one */
static int view_rows(int *rows)
{
    int nr = 0;
    for (int c = 0; c < nch; c++) if (ch[c].enabled || c == sel) rows[nr++] = c;
    return nr;
}

static void draw_heatmap(void)
{
    char s[200];
    time_t now = time(NULL);
    int range = ranges[range_i];
    time_t t0 = now - range;
    int rows[MAXCH], nr = view_rows(rows);

    draw_panel(cx0, cy0, cx1, cy1, NULL);
    view_title(T(T_HEAT_TITLE), range_lbl[range_i]);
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
        if (rows[r] == sel) { fg(C_ACCENT); gfx_fill_rect(px0 - 6, y0 + 2, 3, y1 - y0 - 3); }
    }
    draw_markers(t0, range);

    draw_legend(cy1 - 12);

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
            tip_box(tx - 6, hover_y - font_asc - 14, tw + 12, font_asc + 10);
            fg(C_FG);
            draw_text(tx, hover_y - 10, s);
        }
    }
}

/* ---- daily profile: median per channel and local hour over the last N days ---- */

static float prof_med[MAXCH][24];
static int   prof_cnt[MAXCH][24];
static long  prof_at;

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static void compute_profile(void)
{
    static float vals[HIST_MAX];
    static signed char hr[HIST_MAX];
    time_t from = time(NULL) - (time_t)prof_days * 86400;
    for (int c = 0; c < nch; c++) {
        Channel *k = &ch[c];
        int cnt[24] = { 0 }, off[25], pos[24];
        long last_q = -1;
        int lh = 0;
        for (int i = 0; i < k->n; i++) {
            int j = hist_idx(k, i);
            hr[i] = -1;
            if (k->t[j] < from) continue;
            long q = (long)(k->t[j] / 900);        /* local hour per quarter hour: DST and +x:30 zones */
            if (q != last_q) { time_t qt = (time_t)q * 900; lh = localtime(&qt)->tm_hour; last_q = q; }
            hr[i] = (signed char)lh;
            cnt[lh]++;
        }
        off[0] = 0;
        for (int h = 0; h < 24; h++) { off[h + 1] = off[h] + cnt[h]; pos[h] = off[h]; }
        for (int i = 0; i < k->n; i++)
            if (hr[i] >= 0) vals[pos[(int)hr[i]]++] = k->v[hist_idx(k, i)];
        for (int h = 0; h < 24; h++) {
            prof_cnt[c][h] = cnt[h];
            if (!cnt[h]) continue;
            qsort(vals + off[h], (size_t)cnt[h], sizeof vals[0], cmp_float);
            int m = cnt[h] / 2;
            prof_med[c][h] = (cnt[h] % 2) ? vals[off[h] + m] : 0.5f * (vals[off[h] + m - 1] + vals[off[h] + m]);
        }
    }
    prof_dirty = 0;
    prof_at = now_ms();
}

static void draw_profile(void)
{
    char s[200];
    int rows[MAXCH], nr = view_rows(rows);

    draw_panel(cx0, cy0, cx1, cy1, NULL);
    snprintf(s, sizeof s, "%d d", prof_days);
    view_title(T(T_PROF_TITLE), s);
    if (nr == 0) return;
    if (prof_dirty || now_ms() - prof_at > 60000) compute_profile();

    fg(C_SCOPE);
    gfx_fill_rect(px0, py0, px1 - px0, py1 - py0);
    double cw = (px1 - px0) / 24.0, rh = (double)(py1 - py0) / nr;

    /* hour labels; the current local hour is marked */
    time_t now = time(NULL);
    int cur_h = localtime(&now)->tm_hour;
    int every = cw < text_w("00") + 8 ? 2 : 1;
    for (int h = 0; h < 24; h++) {
        int x0 = px0 + (int)(h * cw), x1 = px0 + (int)((h + 1) * cw);
        if (h == cur_h) { fg(C_ACCENT); gfx_fill_rect(x0 + 1, py0 - 5, x1 - x0 - 1, 3); }
        if (h % every) continue;
        snprintf(s, sizeof s, "%02d", h);
        fg(h == cur_h ? C_FG : C_DIM);
        draw_text((x0 + x1) / 2 - text_w(s) / 2, py1 + font_asc + 4, s);
    }
    for (int r = 0; r < nr; r++) {
        int c = rows[r];
        int y0 = py0 + (int)(r * rh), y1 = py0 + (int)((r + 1) * rh);
        for (int h = 0; h < 24; h++) {
            if (!prof_cnt[c][h]) continue;
            int x0 = px0 + (int)(h * cw), x1 = px0 + (int)((h + 1) * cw);
            fg(grad_col(prof_med[c][h]));
            gfx_fill_rect(x0 + 1, y0 + 1, x1 - x0 - 1, y1 - y0 - 1);
        }
        fg(c == sel ? C_FG : C_DIM);
        snprintf(s, sizeof s, "%s m", ch[c].name);
        draw_text(px0 - 10 - text_w(s), (y0 + y1) / 2 + font_asc / 2 - 1, s);
        if (c == sel) { fg(C_ACCENT); gfx_fill_rect(px0 - 6, y0 + 2, 3, y1 - y0 - 3); }
    }
    fg(C_GRID2);                                   /* 6-hour guides between the cells */
    for (int h = 6; h < 24; h += 6) { int x = px0 + (int)(h * cw); gfx_line(x, py0, x, py1 - 1); }
    draw_legend(cy1 - 12);

    if (hover_x >= px0 && hover_x < px1 && hover_y >= py0 && hover_y < py1) {
        int r = (int)((hover_y - py0) / rh), h = (int)((hover_x - px0) / cw);
        if (r >= 0 && r < nr && h >= 0 && h < 24) {
            int c = rows[r];
            char st[16];
            if (prof_cnt[c][h]) {
                s_text(prof_med[c][h], st, sizeof st);
                snprintf(s, sizeof s, "%s m   %02d:00–%02d:00   %s  (%.1f dB)   %d %s", ch[c].name, h, (h + 1) % 24,
                         st, prof_med[c][h], prof_cnt[c][h], T(T_SAMPLES_N));
            } else snprintf(s, sizeof s, "%s m   %02d:00–%02d:00   %s", ch[c].name, h, (h + 1) % 24, T(T_NODATA));
            int tw = text_w(s), tx = hover_x + 12;
            if (tx + tw > px1 - 6) tx = hover_x - 12 - tw;
            tip_box(tx - 6, hover_y - font_asc - 14, tw + 12, font_asc + 10);
            fg(C_FG);
            draw_text(tx, hover_y - 10, s);
        }
    }
}

static void draw_right(void)
{
    char s[120], st[16], v[80];
    draw_panel(rx0, ry0, rx1, ry1, NULL);
    int w = rx1 - rx0;
    if (sel < 0 || sel >= nch) return;
    Channel *k = &ch[sel];

    /* header: channel and frequency */
    fg(C_CH0 + sel % NCHCOL);
    gfx_fill_rect(rx0 + 14, ry0 + 14, 3, font_b_asc + 2);
    fg(C_FG);
    snprintf(s, sizeof s, "%s m", k->name);
    draw_bold(rx0 + 24, ry0 + 14 + font_b_asc, s);
    snprintf(s, sizeof s, "%.3f MHz", k->freq / 1e6);
    fg(C_DIM);
    draw_text(rx0 + 24 + bold_w(k->name) + bold_w(" m") + 10, ry0 + 14 + font_b_asc, s);
    if (k->alarm) {
        int aw = caps_w(T(T_ALARM)) + 16;
        fg(C_RED);
        gfx_fill_rect(rx1 - 14 - aw, ry0 + 12, aw, font_b_asc + 6);
        fg(C_BG);
        draw_caps(rx1 - 14 - aw + 8, ry0 + 12 + (font_b_asc + 6 + font_s_asc) / 2, T(T_ALARM));
    }

    /* numeric readout */
    int dx0 = rx0 + 14, dy0 = ry0 + 46, dw = w - 28, dh = font_l_asc + 50;
    fg(C_SCOPE);
    gfx_fill_rect(dx0, dy0, dw, dh);
    draw_frame(dx0, dy0, dw, dh, C_BEZ_HI);
    fg(C_DIM);
    draw_caps(dx0 + 10, dy0 + 10 + font_s_asc, T(T_NOW));
    int col = k->has_last ? status_led(k) : C_DIM;
    fg(col);
    gfx_fill_rect(dx0 + 1, dy0 + 1, 3, dh - 2);
    if (k->has_last) snprintf(s, sizeof s, "%.0f", S9_DBM + k->last); else snprintf(s, sizeof s, "---");
    for (char *c = s; *c; c++) if (*c == '-') { memmove(c + 3, c + 1, strlen(c)); memcpy(c, "\xe2\x88\x92", 3); break; }
    int uw = bold_w("dBm"), vy = dy0 + dh - 12;
    fg(k->has_last ? C_FG : C_DIM);
    gfx_text(FONT_LARGE, dx0 + dw - 16 - uw - 8 - gfx_text_w(FONT_LARGE, s), vy, s);
    fg(C_DIM);
    draw_bold(dx0 + dw - 16 - uw, vy, "dBm");
    if (k->has_last) {
        s_text(k->last, st, sizeof st);
        fg(col);
        draw_bold(dx0 + 10, vy, st);
    }

    /* bar-graph S-meter */
    int my = dy0 + dh + 22;
    fg(C_DIM);
    draw_caps(dx0, my - 8, T(T_LEGEND));
    draw_bar_meter(dx0, my, dw, k->last, k->has_last, k->base, k->has_base);

    /* value table */
    int y = my + 16 + 9 + font_s_asc + 18, rh = font_asc + 18;
    for (int i = 0; i < 8; i++) {
        if (y + rh > ry1 - 6) break;
        if (i >= 5 && !last_cycle_ms) break;
        if (i == 6 && !last_dropped) continue;
        if (i == 7 && !last_skipped) continue;
        int lbl = i == 0 ? T_BASE : i == 1 ? T_DELTA : i == 2 ? T_MINMAX : i == 3 ? T_SAMPLES : i == 4 ? T_NEXT :
                  i == 5 ? T_LASTCYC : i == 6 ? T_DROPPED : T_SKIPPED;
        int vc = C_FG;
        if (i == 0) { if (k->has_base) { s_text(k->base, st, sizeof st); snprintf(v, sizeof v, "%s  ·  %.0f dBm", st, S9_DBM + k->base); } else snprintf(v, sizeof v, "–"); }
        else if (i == 1) {
            if (k->has_base && k->has_last) {
                double d = k->last - k->base;
                snprintf(v, sizeof v, "%+.1f dB", d);
                vc = d >= cfg.alarm_db ? C_RED : d >= 6 ? C_YELLOW : C_GREEN;
            } else snprintf(v, sizeof v, "–");
        }
        else if (i == 2) { if (k->n24) { char a[16], b[16]; s_text(k->min24, a, sizeof a); s_text(k->max24, b, sizeof b); snprintf(v, sizeof v, "%s / %s", a, b); } else snprintf(v, sizeof v, "–"); }
        else if (i == 3) snprintf(v, sizeof v, "%d", k->n24);
        else if (i == 5) {                    /* longer than the cycle time: the next one starts at once */
            int o = snprintf(v, sizeof v, "%.0f %s", last_cycle_ms / 1000.0, T(T_SEC));
            if (adapt_ms) snprintf(v + o, sizeof v - o, " · +%d ms", adapt_ms);
            if (last_cycle_ms > cfg.interval_s * 1000L) vc = C_AMBER;
        }
        else if (i == 6) snprintf(v, sizeof v, "%d", last_dropped);
        else if (i == 7) {                    /* the radio did not tune there, even after 3 tries */
            fit_text(FONT_NORMAL, last_skip_names, dw / 2, v, sizeof v);
            vc = C_AMBER;
        }
        else {
            if (rstate == R_IDLE) snprintf(v, sizeof v, "–");
            else if (rstate == R_WAIT) { long r = (next_cycle - now_ms()) / 1000; snprintf(v, sizeof v, "%ld %s", r < 0 ? 0 : r, T(T_SEC)); }
            else if (rstate == R_LOST || cur_ch < 0) { snprintf(v, sizeof v, "%s", T(T_LINK_LOST)); vc = C_RED; }
            else snprintf(v, sizeof v, "%s m ...", ch[cur_ch].name);
        }
        fg(C_BEZ_HI);
        gfx_fill_rect(dx0, y, dw, 1);
        int ty = y + (rh + font_asc) / 2;
        fg(C_DIM);
        fit_text(FONT_SMALL, T(lbl), dw - text_w(v) - 14, s, sizeof s);
        draw_caps(dx0, y + (rh + font_s_asc) / 2 + 1, s);
        fg(vc);
        draw_text(dx0 + dw - text_w(v), ty, v);
        y += rh;
    }
}

/* ================================================================== */
/* Dialogs: text fields, marker text, settings                         */
/* ================================================================== */

/* clickable areas of the open dialog, collected while drawing */
typedef struct { int x, y, w, h, id; } Region;
#define MAXREG 320
static Region reg[MAXREG];
static int    nreg;

enum { RG_DIALOG = 1, RG_RADIO, RG_SLOW, RG_FAST, RG_ADD, RG_DEF, RG_SAVE, RG_CANCEL, RG_MK_OK,
       RG_FIELD = 1000, RG_CHEN = 3000, RG_CHDEL = 4000, RG_OPT = 5000,
       RG_RD = 6000, RG_RD_MODEL = 7000, RG_RD_PORT = 8000 };

static void add_reg(int x, int y, int w, int h, int id)
{
    if (nreg < MAXREG) reg[nreg++] = (Region){ x, y, w, h, id };
}

static int reg_at(int x, int y)
{
    for (int i = nreg - 1; i >= 0; i--)
        if (x >= reg[i].x && x < reg[i].x + reg[i].w && y >= reg[i].y && y < reg[i].y + reg[i].h) return i;
    return -1;
}

/* ---- single line text field (UTF-8) ---- */

enum { FK_TEXT, FK_DIGITS, FK_FREQ, FK_NAME };
typedef struct { char s[256]; int cur, off, max, kind; } Field;

static int u8_prev(const char *s, int i)
{
    if (i <= 0) return 0;
    i--;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}

static int u8_next(const char *s, int i)
{
    if (!s[i]) return i;
    i++;
    while (s[i] && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i;
}

static void field_set(Field *f, const char *v, int max, int kind)
{
    if (max > (int)sizeof f->s - 1) max = (int)sizeof f->s - 1;
    snprintf(f->s, sizeof f->s, "%s", v);
    f->s[max] = 0;
    int len = (int)strlen(f->s), i = u8_prev(f->s, len);       /* drop a cut last character */
    unsigned char lead = (unsigned char)f->s[i];
    int need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
    if (len > 0 && i + need > len) f->s[i] = 0;
    f->max = max;
    f->kind = kind;
    f->cur = (int)strlen(f->s);
    f->off = 0;
}

static void field_char(Field *f, unsigned c)
{
    if (f->kind == FK_DIGITS && !(c >= '0' && c <= '9')) return;
    if (f->kind == FK_FREQ && !((c >= '0' && c <= '9') || c == '.' || c == ',')) return;
    if (f->kind == FK_NAME && c == ',') return;
    char u[4];
    int n;
    if (c < 0x80) { u[0] = (char)c; n = 1; }
    else if (c < 0x800) { u[0] = (char)(0xC0 | (c >> 6)); u[1] = (char)(0x80 | (c & 0x3F)); n = 2; }
    else if (c < 0x10000) { u[0] = (char)(0xE0 | (c >> 12)); u[1] = (char)(0x80 | ((c >> 6) & 0x3F));
                            u[2] = (char)(0x80 | (c & 0x3F)); n = 3; }
    else if (c < 0x110000) { u[0] = (char)(0xF0 | (c >> 18)); u[1] = (char)(0x80 | ((c >> 12) & 0x3F));
                             u[2] = (char)(0x80 | ((c >> 6) & 0x3F)); u[3] = (char)(0x80 | (c & 0x3F)); n = 4; }
    else return;
    int len = (int)strlen(f->s);
    if (len + n > f->max) return;
    memmove(f->s + f->cur + n, f->s + f->cur, (size_t)(len - f->cur + 1));
    memcpy(f->s + f->cur, u, (size_t)n);
    f->cur += n;
}

static void field_key(Field *f, int k)
{
    int len = (int)strlen(f->s);
    switch (k) {
    case KEY_LEFT:  f->cur = u8_prev(f->s, f->cur); break;
    case KEY_RIGHT: f->cur = u8_next(f->s, f->cur); break;
    case KEY_HOME:  f->cur = 0; break;
    case KEY_END:   f->cur = len; break;
    case KEY_BACKSPACE:
        if (f->cur > 0) {
            int p = u8_prev(f->s, f->cur);
            memmove(f->s + p, f->s + f->cur, (size_t)(len - f->cur + 1));
            f->cur = p;
        }
        break;
    case KEY_DELETE:
        if (f->s[f->cur]) {
            int nx = u8_next(f->s, f->cur);
            memmove(f->s + f->cur, f->s + nx, (size_t)(len - nx + 1));
        }
        break;
    }
}

static int span_w(const char *s, int from, int to)
{
    char b[256];
    int n = to - from;
    if (n <= 0) return 0;
    if (n > 255) n = 255;
    memcpy(b, s + from, (size_t)n);
    b[n] = 0;
    return text_w(b);
}

static void draw_field(Field *f, int x, int y, int w, int h, int focus)
{
    int avail = w - 12;
    fg(C_SCOPE);
    gfx_fill_rect(x, y, w, h);
    draw_frame(x, y, w, h, focus ? C_ACCENT : C_KEY_HI);
    if (f->cur > (int)strlen(f->s)) f->cur = (int)strlen(f->s);
    if (text_w(f->s) <= avail) f->off = 0;
    if (f->off > f->cur) f->off = f->cur;
    while (f->off < f->cur && span_w(f->s, f->off, f->cur) > avail) f->off = u8_next(f->s, f->off);
    int e = f->off;
    while (f->s[e]) {
        int nx = u8_next(f->s, e);
        if (span_w(f->s, f->off, nx) > avail) break;
        e = nx;
    }
    char b[300];
    int n = e - f->off;
    memcpy(b, f->s + f->off, (size_t)n);
    b[n] = 0;
    if (!focus) { f->off = 0; fit_text(FONT_NORMAL, f->s, avail, b, sizeof b); }   /* from the start */
    int ty = y + (h + font_asc) / 2 - 1;
    fg(C_FG);
    draw_text(x + 6, ty, b);
    if (focus) {
        fg(C_ACCENT);
        gfx_fill_rect(x + 6 + span_w(f->s, f->off, f->cur), y + 5, 2, h - 10);
    }
}

static void field_click(Field *f, int x, int fx)
{
    int rel = x - (fx + 6), best = f->off, bd = 1 << 30;
    for (int i = f->off;; i = u8_next(f->s, i)) {
        int d = abs(span_w(f->s, f->off, i) - rel);
        if (d < bd) { bd = d; best = i; }
        if (!f->s[i]) break;
    }
    f->cur = best;
}

static void trim(char *s)
{
    size_t a = strspn(s, " \t"), l = strlen(s);
    while (l > a && (s[l - 1] == ' ' || s[l - 1] == '\t')) l--;
    memmove(s, s + a, l - a);
    s[l - a] = 0;
}

static void draw_dialog_frame(int x, int y, int w, int h, const char *title)
{
    fg(C_SHADE);
    gfx_fill_rect(x + 6, y + 6, w, h);
    fg(C_PANEL);
    gfx_fill_rect(x, y, w, h);
    draw_frame(x, y, w, h, C_KEY_HI);
    fg(C_ACCENT);
    gfx_fill_rect(x, y, w, 2);
    gfx_fill_rect(x + 16, y + 16, 3, font_b_asc + 2);
    fg(C_FG);
    draw_bold(x + 28, y + 16 + font_b_asc, title);
    fg(C_BEZ_HI);
    gfx_fill_rect(x + 1, y + 45, w - 2, 1);
    add_reg(x, y, w, h, RG_DIALOG);
}

/* ---- marker text dialog ---- */

static struct { int open; time_t t; int num; Field f; } mdlg;

static int    mdlg_open(void) { return mdlg.open; }
static time_t mdlg_time(void) { return mdlg.t; }
static int    mdlg_num(void)  { return mdlg.num; }

/* M: the moment is taken now, the marker is written when the text is confirmed */
static void open_mark_dialog(void)
{
    mdlg.open = 1;
    mdlg.t = time(NULL);
    mdlg.num = mark_counter + 1;
    field_set(&mdlg.f, "", (int)sizeof mark[0].text - 1, FK_TEXT);
    need_redraw = 1;
}

static void close_mark_dialog(int with_text)
{
    char text[64];
    snprintf(text, sizeof text, "%.63s", with_text ? mdlg.f.s : "");
    trim(text);
    msel = add_marker(mdlg.t, MK_MANUAL, text);
    mdlg.open = 0;
    char msg[160];
    snprintf(msg, sizeof msg, "%s: %s", T(T_MARKED), mark[msel].text);
    set_status(msg);
}

static void draw_mark_dialog(void)
{
    char s[300], tm_s[32];
    int w = ww - 80 < 640 ? ww - 80 : 640, h = 168;
    int x = (ww - w) / 2, y = (wh - h) / 2 - 40;
    strftime(tm_s, sizeof tm_s, "%H:%M:%S", localtime(&mdlg.t));
    snprintf(s, sizeof s, "%s M%d   ·   %s", T(T_MARK), mdlg.num, tm_s);
    draw_dialog_frame(x, y, w, h, s);
    int okw = text_w(T(T_OK)) + 40;
    draw_field(&mdlg.f, x + 20, y + 62, w - 40 - okw - 10, 32, 1);
    add_reg(x + 20, y + 62, w - 40 - okw - 10, 32, RG_FIELD);
    draw_key(x + w - 20 - okw, y + 62, okw, 32, C_KEY_GO, 1, T(T_OK), -1, 1);
    add_reg(x + w - 20 - okw, y + 62, okw, 32, RG_MK_OK);
    fit_text(FONT_NORMAL, T(T_MARK_HINT), w - 40, s, sizeof s);
    fg(C_DIM);
    draw_text(x + 20, y + 126, s);
}

static void mark_dialog_click(int x, int y)
{
    int r = reg_at(x, y);
    if (r < 0) return;
    if (reg[r].id == RG_FIELD) field_click(&mdlg.f, x, reg[r].x);
    else if (reg[r].id == RG_MK_OK) close_mark_dialog(1);
}

static void mark_dialog_key(int k)
{
    if (k == KEY_ENTER) close_mark_dialog(1);
    else if (k == KEY_ESC) close_mark_dialog(0);     /* no text: stored as "M<n>" */
    else field_key(&mdlg.f, k);
}

/* ---- settings dialog ---- */

/* ---- Radio / CAT dialog (taken over from SSTV Next) ----
 * Built-in FT-891 CAT, Hamlib (the program's own rigctld, any radio of its
 * model list) or a rigctld that already runs; port list, speed, DTR/RTS kept
 * high, and "Save and test" that connects right away. */

static int index_of(const int *v, int n, int x)
{
    for (int i = 0; i < n; i++) if (v[i] == x) return i;
    return -1;
}

#define RD_ROWS 8
#define RD_ROWH 24
#define MAXPORTS 32
static const int nat_bauds[4] = { 4800, 9600, 19200, 38400 };

static struct {
    int      open;
    int      backend, model, baud, dtr, rts;
    char     model_name[80];
    Field    filter, port, server;
    int      focus;                  /* 0 model search, 1 port, 2 server */
    int     *vis, nvis, scroll, sb_drag;
    int      port_menu;              /* the port list is open */
    PlatPort ports[MAXPORTS];
    int      nports;
    int      lx, ly, lw, lh;         /* model list (wheel, scroll bar) */
    char     msg[300];
    int      state;                  /* 0 hint, 1 ok, 2 error, 3 Hamlib test running */
} rd;

static int scal_lines_read(const char *path, char (*out)[128], int max)
{
    char line[512];
    int n = 0;
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *p = line + strspn(line, " \t");
        p[strcspn(p, "\r\n")] = 0;
        if (!strncmp(p, "scal=", 5) && n < max) snprintf(out[n++], sizeof out[0], "%.127s", p);
    }
    if (f) fclose(f);
    return n;
}

/* one line about the radio for the Settings window; part 0: what, 1: where */
static void radio_summary(char *s, size_t n, int part)
{
    if (part == 0) {
        if (cfg.backend == BK_NATIVE) snprintf(s, n, "Yaesu FT-891  ·  %s", T(T_BK_NATIVE));
        else if (cfg.backend == BK_HAMLIB) snprintf(s, n, "%s  ·  Hamlib", cfg.rig_name[0] ? cfg.rig_name : "?");
        else snprintf(s, n, "rigctld  ·  %s", cfg.server[0] ? cfg.server : "127.0.0.1:4532");
        return;
    }
    if (cfg.backend == BK_RIGCTLD) { snprintf(s, n, "%s", T(T_EXT_NOTE)); return; }
    char b[16];
    if (cfg.baud > 0) snprintf(b, sizeof b, "%d", cfg.baud); else snprintf(b, sizeof b, "%s", T(T_BAUD_DEF));
    snprintf(s, n, "%s %.200s  ·  %s %s%s%s", T(T_PORT), cfg.port, T(T_BAUD), b,
             cfg.backend == BK_HAMLIB && cfg.dtr_on ? "  ·  DTR +V" : "",
             cfg.backend == BK_HAMLIB && cfg.rts_on ? "  ·  RTS +V" : "");
}

static void rd_refilter(void)
{
    free(rd.vis);
    rd.vis = malloc((size_t)(rig_nmodels + 1) * sizeof *rd.vis);
    rd.nvis = 0;
    if (!rd.vis) return;
    char toks[6][48];
    int nt = 0;
    const char *s = rd.filter.s;
    while (*s && nt < 6) {
        while (*s == ' ') s++;
        if (!*s) break;
        int k = 0;
        while (*s && *s != ' ' && k < 47) { toks[nt][k++] = (char)tolower((unsigned char)*s); s++; }
        toks[nt][k] = 0;
        nt++;
    }
    for (int i = 0; i < rig_nmodels; i++) {
        char hay[120];
        snprintf(hay, sizeof hay, "%d %s", rig_models[i].id, rig_models[i].name);
        for (char *q = hay; *q; q++) *q = (char)tolower((unsigned char)*q);
        int ok = 1;
        for (int t = 0; t < nt && ok; t++) if (!strstr(hay, toks[t])) ok = 0;
        if (ok) rd.vis[rd.nvis++] = i;
    }
    if (rd.scroll > rd.nvis - RD_ROWS) rd.scroll = rd.nvis - RD_ROWS;
    if (rd.scroll < 0) rd.scroll = 0;
}

static int rd_vis_index(void)
{
    for (int i = 0; i < rd.nvis; i++) if (rig_models[rd.vis[i]].id == rd.model) return i;
    return -1;
}

static void rd_select_vis(int i)
{
    if (i < 0) i = 0;
    if (i >= rd.nvis) i = rd.nvis - 1;
    if (i < 0) return;
    rd.model = rig_models[rd.vis[i]].id;
    snprintf(rd.model_name, sizeof rd.model_name, "%s", rig_models[rd.vis[i]].name);
    if (rd.backend == BK_NATIVE) {           /* a model from the list: through Hamlib */
        rd.backend = BK_HAMLIB;
        if (rd.baud != 0 && index_of(rig_bauds, RIG_NBAUDS, rd.baud) < 0) rd.baud = 0;
    }
    if (i < rd.scroll) rd.scroll = i;
    if (i >= rd.scroll + RD_ROWS) rd.scroll = i - RD_ROWS + 1;
    rd.state = 0;
}

static void rd_set_backend(int b)
{
    rd.backend = b;
    if (b == BK_NATIVE && index_of(nat_bauds, 4, rd.baud) < 0) rd.baud = 38400;
    rd.focus = b == BK_RIGCTLD ? 2 : rd.focus == 2 ? 0 : rd.focus;
    rd.state = 0;
}

static int rd_thumb(void)
{
    int th = rd.lh * RD_ROWS / (rd.nvis > 0 ? rd.nvis : 1);
    return th < 14 ? 14 : th;
}

static void rd_sb_set(int y)
{
    if (rd.nvis <= RD_ROWS) return;
    int th = rd_thumb(), span = rd.lh - 4 - th;
    int pos = y - (rd.ly + 2) - th / 2;
    if (pos < 0) pos = 0;
    if (pos > span) pos = span;
    rd.scroll = span > 0 ? (pos * (rd.nvis - RD_ROWS) + span / 2) / span : 0;
}

static void open_radio_dialog(void)
{
    if (rstate != R_IDLE) { set_status(T(T_NOSET_LOG)); return; }
    rig_lang = cfg.lang;
    rig_load_models();
    memset(&rd.filter, 0, sizeof rd.filter);
    rd.backend = cfg.backend;
    rd.model = cfg.rig_model;
    snprintf(rd.model_name, sizeof rd.model_name, "%s", cfg.rig_name);
    rd.baud = cfg.baud;
    rd.dtr = cfg.dtr_on;
    rd.rts = cfg.rts_on;
    field_set(&rd.filter, "", 40, FK_TEXT);
    field_set(&rd.port, cfg.port, 255, FK_TEXT);
    field_set(&rd.server, cfg.server, 79, FK_TEXT);
    rd_refilter();
    int i = rd_vis_index();
    rd.scroll = i >= 0 ? (i > 3 ? i - 3 : 0) : 0;
    if (rd.scroll > rd.nvis - RD_ROWS) rd.scroll = rd.nvis - RD_ROWS;
    if (rd.scroll < 0) rd.scroll = 0;
    rd.focus = rd.backend == BK_RIGCTLD ? 2 : 0;
    rd.sb_drag = rd.port_menu = 0;
    rd.nports = plat_list_ports(rd.ports, MAXPORTS);
    rd.msg[0] = 0;
    rd.state = 0;
    if (rd.backend != BK_RIGCTLD && rig_probe(4532)) {   /* the user's own rigctld: offer it */
        snprintf(rd.msg, sizeof rd.msg, "%s", cfg.lang ? "A rigctld is running on port 4532: choose \"rigctld (running)\" to use it"
                                                       : "A 4532-es porton fut egy rigctld: a \"rigctld (futó)\" móddal használhatod");
    }
    rd.open = 1;
    need_redraw = 1;
}

static void close_radio_dialog(void) { rd.open = 0; rd.port_menu = 0; rd.sb_drag = 0; }

static void rd_error(const char *m, int focus)
{
    snprintf(rd.msg, sizeof rd.msg, "%.299s", m);
    rd.state = 2;
    if (focus >= 0) rd.focus = focus;
}

/* writes the radio part to the config (channels and calibration as they are) and tests the link */
static void radio_apply(void)
{
    char port[256];
    rd.port_menu = 0;
    if (rig_busy()) { rd_error(T(T_RIG_BUSY), -1); return; }
    snprintf(port, sizeof port, "%s", rd.port.s);
    trim(port);
    if (rd.backend != BK_RIGCTLD && !port[0]) { rd_error(T(T_ERR_PORT), 1); return; }
    if (rd.backend == BK_HAMLIB && rd.model <= 0) { rd_error(T(T_SEL_MODEL), 0); return; }

    rig_shutdown();                          /* the old link: settings change now */
    cfg.backend = rd.backend;
    snprintf(cfg.port, sizeof cfg.port, "%s", port);
    cfg.baud = rd.baud;
    if (rd.backend == BK_HAMLIB) {
        cfg.rig_model = rd.model;
        snprintf(cfg.rig_name, sizeof cfg.rig_name, "%s", rd.model_name);
    }
    snprintf(cfg.server, sizeof cfg.server, "%.79s", rd.server.s);
    trim(cfg.server);
    cfg.dtr_on = rd.dtr;
    cfg.rts_on = rd.rts;

    char path[600];
    static char scal_lines[MAXCAL * 2][128];
    config_path(path, sizeof path);
    int n_scal = scal_lines_read(path, scal_lines, MAXCAL * 2);
    ChanDef cd[MAXCH];
    for (int i = 0; i < nch; i++) {
        snprintf(cd[i].name, sizeof cd[i].name, "%.7s", ch[i].name);
        cd[i].freq = ch[i].freq;
        cd[i].enabled = ch[i].enabled;
    }
    if (write_config(path, cd, nch, scal_lines, n_scal) != 0) {
        snprintf(rd.msg, sizeof rd.msg, "%s %.200s", T(T_SAVE_ERR), path);
        rd.state = 2;
        return;
    }
    set_status(T(T_RIG_SAVED));

    if (using_hamlib()) {                    /* in the background: the window keeps answering */
        rig_take_cfg();
        rig_apply_async();
        snprintf(rd.msg, sizeof rd.msg, "%s", rig_status);
        rd.state = 3;
        return;
    }
    /* built-in CAT: open, read the frequency and the S-meter, close */
    char err[600], r[32];
    if (nat_open(err, sizeof err) != 0) { rd_error(err, -1); return; }
    if (cat_get("FA;", r, sizeof r) < 0) { ser_close(); rd_error(T(T_NORADIO), -1); return; }
    double f = atof(r + 2);
    int raw;
    double db;
    char sm[16] = "?";
    if (nat_read(&raw, &db) == 0) s_text(db, sm, sizeof sm);
    ser_close();
    snprintf(rd.msg, sizeof rd.msg, T(T_NAT_OK), f / 1e6, sm);
    rd.state = 1;
}

/* the Hamlib test running in the background has finished */
static void radio_dialog_poll(void)
{
    if (!rd.open || rd.state != 3) return;
    if (rig_busy()) {
        if (strcmp(rd.msg, rig_status)) { snprintf(rd.msg, sizeof rd.msg, "%s", rig_status); need_redraw = 1; }
        return;
    }
    snprintf(rd.msg, sizeof rd.msg, "%s", rig_status);
    rd.state = rig_enabled ? 1 : 2;
    need_redraw = 1;
}

static void rd_geom(int *dx, int *dy, int *dw, int *dh)
{
    *dw = ww - 60 > 760 ? 760 : ww - 60;
    *dh = wh - 40 > 560 ? 560 : wh - 40;
    *dx = (ww - *dw) / 2;
    *dy = (wh - *dh) / 2;
}

static void draw_radio_dialog(void)
{
    char s[400];
    int dx, dy, dw, dh;
    rd_geom(&dx, &dy, &dw, &dh);
    draw_dialog_frame(dx, dy, dw, dh, T(T_RADIO));
    int lx = dx + 22, lw = dw - 44;
    int labw = 0;
    int labs[] = { T_CTRL, T_PORT, T_SERVER, T_KEEPON, T_SELECTED };
    for (int i = 0; i < 5; i++) if (caps_w(T(labs[i])) > labw) labw = caps_w(T(labs[i]));
    labw += 16;
    int y = dy + 62;

    /* control: built-in FT-891 / Hamlib / a running rigctld */
    fg(C_DIM);
    draw_caps(lx, y + (30 + font_s_asc) / 2, T(T_CTRL));
    {
        int bk[3] = { BK_NATIVE, BK_HAMLIB, BK_RIGCTLD }, tx[3] = { T_BK_NATIVE, T_BK_HAMLIB, T_BK_RIGCTLD };
        int x = lx + labw;
        for (int i = 0; i < 3; i++) {
            int w = text_w(T(tx[i])) + 44, on = rd.backend == bk[i];
            draw_key(x, y, w, 30, on ? C_KEY_SEL : C_KEY, 1, T(tx[i]), on ? C_ACCENT : -1, 1);
            add_reg(x, y, w, 30, RG_RD + 10 + i);
            x += w + 6;
        }
        fg(C_DIM);
        fit_text(FONT_NORMAL, rd.backend == BK_NATIVE ? T(T_NATIVE_NOTE) : rd.backend == BK_HAMLIB ? T(T_OWN_NOTE) : T(T_EXT_NOTE),
                 dx + dw - 22 - x - 8, s, sizeof s);
        draw_text(x + 8, y + (30 + font_asc) / 2 - 1, s);
    }
    y += 30 + 18;

    /* model search + list */
    snprintf(s, sizeof s, T(T_MODEL_FMT), rd.nvis, rig_nmodels);
    fg(C_DIM);
    draw_caps(lx, y + font_s_asc, s);
    y += font_s_asc + 8;
    draw_field(&rd.filter, lx, y, lw, 30, rd.focus == 0);
    add_reg(lx, y, lw, 30, RG_RD + 1);
    y += 30 + 6;
    rd.lx = lx; rd.ly = y; rd.lw = lw; rd.lh = RD_ROWS * RD_ROWH + 4;
    fg(C_SCOPE);
    gfx_fill_rect(lx, y, lw, rd.lh);
    draw_frame(lx, y, lw, rd.lh, C_BEZ_HI);
    if (rig_nmodels == 0) {
        fg(C_YELLOW);
        fit_text(FONT_NORMAL, T(T_NOMODELS), lw - 24, s, sizeof s);
        draw_text(lx + 12, y + 2 + (RD_ROWH + font_asc) / 2 - 1, s);
    }
    int idw = text_w("00000");
    for (int r = 0; r < RD_ROWS; r++) {
        int i = rd.scroll + r;
        if (i >= rd.nvis) break;
        const RigModel *m = &rig_models[rd.vis[i]];
        int ry = y + 2 + r * RD_ROWH, on = rd.backend == BK_HAMLIB && m->id == rd.model;
        if (on) { fg(C_KEY_SEL); gfx_fill_rect(lx + 2, ry, lw - 18, RD_ROWH); fg(C_ACCENT); gfx_fill_rect(lx + 2, ry, 2, RD_ROWH); }
        char id[16];
        snprintf(id, sizeof id, "%d", m->id);
        fg(on ? C_ACCENT : C_DIM);
        draw_text(lx + 12 + idw - text_w(id), ry + (RD_ROWH + font_asc) / 2 - 1, id);
        fg(rd.backend == BK_RIGCTLD ? C_DIM : C_FG);
        fit_text(FONT_NORMAL, m->name, lw - idw - 60, s, sizeof s);
        draw_text(lx + 24 + idw, ry + (RD_ROWH + font_asc) / 2 - 1, s);
        add_reg(lx + 2, ry, lw - 18, RD_ROWH, RG_RD_MODEL + r);
    }
    if (rd.nvis > RD_ROWS) {                 /* scroll bar: the thumb can be dragged, a click on the track jumps */
        int th = rd_thumb(), ty = y + 2 + (rd.lh - 4 - th) * rd.scroll / (rd.nvis - RD_ROWS);
        fg(C_GRID2); gfx_fill_rect(lx + lw - 10, y + 2, 4, rd.lh - 4);
        fg(rd.sb_drag ? C_ACCENT : C_KEY_HI); gfx_fill_rect(lx + lw - 11, ty, 6, th);
        add_reg(lx + lw - 16, y, 16, rd.lh, RG_RD + 2);
    }
    y += rd.lh + 12;

    /* selected */
    fg(C_DIM);
    draw_caps(lx, y + font_b_asc - 1, T(T_SELECTED));
    fg(C_ACCENT);
    const char *sel_name = rd.backend == BK_NATIVE ? "Yaesu FT-891" : rd.backend == BK_RIGCTLD ? "rigctld" :
                           rd.model > 0 ? rd.model_name : "—";
    fit_text(FONT_BOLD, sel_name, lw - labw, s, sizeof s);
    draw_bold(lx + labw, y + font_b_asc, s);
    y += font_b_asc + 18;

    /* port + list + speed, or the server of a running rigctld */
    int portfy = y;
    if (rd.backend == BK_RIGCTLD) {
        fg(C_DIM);
        draw_caps(lx, y + (30 + font_s_asc) / 2, T(T_SERVER));
        draw_field(&rd.server, lx + labw, y, 260, 30, rd.focus == 2);
        add_reg(lx + labw, y, 260, 30, RG_RD + 6);
        if (!rd.server.s[0] && rd.focus != 2) { fg(C_DIM); draw_text(lx + labw + 6, y + (30 + font_asc) / 2 - 1, "127.0.0.1:4532"); }
        fg(C_DIM);
        fit_text(FONT_NORMAL, "host:port", lw - labw - 280, s, sizeof s);
        draw_text(lx + labw + 276, y + (30 + font_asc) / 2 - 1, s);
    } else {
        fg(C_DIM);
        draw_caps(lx, y + (30 + font_s_asc) / 2, T(T_PORT));
        int bdw = 120, lsw = text_w(T(T_LIST)) + 30, baudlw = caps_w(T(T_BAUD)) + 12;
        int pfw = lw - labw - lsw - 6 - 18 - baudlw - bdw;
        draw_field(&rd.port, lx + labw, y, pfw, 30, rd.focus == 1);
        add_reg(lx + labw, y, pfw, 30, RG_RD + 3);
        int x = lx + labw + pfw + 6;
        draw_key(x, y, lsw, 30, rd.port_menu ? C_KEY_SEL : C_KEY, 1, T(T_LIST), -1, 1);
        add_reg(x, y, lsw, 30, RG_RD + 4);
        x += lsw + 18;
        fg(C_DIM);
        draw_caps(x, y + (30 + font_s_asc) / 2, T(T_BAUD));
        if (rd.baud > 0) snprintf(s, sizeof s, "%d", rd.baud); else snprintf(s, sizeof s, "%s", T(T_BAUD_DEF));
        draw_key(x + baudlw, y, bdw, 30, C_KEY, 1, s, -1, 1);
        add_reg(x + baudlw, y, bdw, 30, RG_RD + 5);
    }
    y += 30 + 10;

    /* lines kept high (Hamlib's own rigctld only) */
    int hl = rd.backend == BK_HAMLIB;
    fg(hl ? C_DIM : C_KEY_DIS);
    draw_caps(lx, y + (30 + font_s_asc) / 2, T(T_KEEPON));
    draw_key(lx + labw, y, 110, 30, hl && rd.dtr ? C_KEY_SEL : C_KEY, hl, "DTR +V", hl && rd.dtr ? C_ACCENT : -1, 1);
    add_reg(lx + labw, y, 110, 30, RG_RD + 7);
    draw_key(lx + labw + 116, y, 110, 30, hl && rd.rts ? C_KEY_SEL : C_KEY, hl, "RTS +V", hl && rd.rts ? C_ACCENT : -1, 1);
    add_reg(lx + labw + 116, y, 110, 30, RG_RD + 8);
    fg(C_DIM);
    fit_text(FONT_NORMAL, T(T_KEEPON_NOTE), lw - labw - 240, s, sizeof s);
    draw_text(lx + labw + 240, y + (30 + font_asc) / 2 - 1, s);

    /* bottom bar: status, Close, Save and test */
    int bb = dy + dh - 52;
    fg(C_BEZ_LO);
    gfx_line(dx + 1, bb - 10, dx + dw - 2, bb - 10);
    int sw = text_w(T(T_APPLY)) + 40, cw = text_w(T(T_CLOSE)) + 40;
    if (cw < 110) cw = 110;
    int sx = dx + dw - 22 - sw, cxx = sx - 8 - cw;
    draw_key(cxx, bb, cw, 34, C_KEY, 1, T(T_CLOSE), -1, 1);
    add_reg(cxx, bb, cw, 34, RG_RD + 21);
    draw_key(sx, bb, sw, 34, C_KEY_GO, !rig_busy(), T(T_APPLY), -1, 1);
    add_reg(sx, bb, sw, 34, RG_RD + 20);
    int col = rd.state == 1 ? C_GREEN : rd.state == 2 ? C_RED : rd.state == 3 ? C_AMBER : C_DIM;
    const char *m = rd.msg[0] ? rd.msg : T(T_RDLG_KEYS);
    int tx0 = lx;
    if (rd.msg[0]) { fg(col); gfx_fill_rect(lx, bb + 17 - 3, 7, 7); tx0 = lx + 16; }
    fit_text(FONT_NORMAL, m, cxx - tx0 - 16, s, sizeof s);
    fg(col);
    draw_text(tx0, bb + (34 + font_asc) / 2 - 1, s);

    /* the serial ports found, over the dialog below the Port field */
    if (rd.port_menu) {
        int rowh = 26, n = rd.nports ? rd.nports : 1, mw = lw - labw;
        if (n > 10) n = 10;
        int my = portfy + 32, mh = n * rowh + 6;
        if (my + mh > dy + dh - 8) my = portfy - 2 - mh;
        fg(C_SHADE);
        gfx_fill_rect(lx + labw + 5, my + 5, mw, mh);
        tip_box(lx + labw, my, mw, mh);
        add_reg(lx + labw, my, mw, mh, RG_RD + 9);
        if (!rd.nports) { fg(C_DIM); draw_text(lx + labw + 12, my + 3 + (rowh + font_asc) / 2 - 1, T(T_NOPORTS)); }
        for (int i = 0; i < rd.nports && i < 10; i++) {
            int ry = my + 3 + i * rowh, on = !strcmp(rd.ports[i].path, rd.port.s);
            if (on) { fg(C_KEY_SEL); gfx_fill_rect(lx + labw + 3, ry, mw - 6, rowh); }
            int dvw = text_w(rd.ports[i].dev);
            fg(C_DIM);
            draw_text(lx + labw + mw - 14 - dvw, ry + (rowh + font_asc) / 2 - 1, rd.ports[i].dev);
            fit_text(FONT_NORMAL, rd.ports[i].label, mw - dvw - 44, s, sizeof s);
            fg(C_FG);
            draw_text(lx + labw + 12, ry + (rowh + font_asc) / 2 - 1, s);
            add_reg(lx + labw + 3, ry, mw - 6, rowh, RG_RD_PORT + i);
        }
    }
}

static void radio_click(int x, int y)
{
    int r = reg_at(x, y);
    int id = r >= 0 ? reg[r].id : 0;
    if (rd.port_menu) {                      /* a port from the list, or a click away closes it */
        rd.port_menu = 0;
        if (id >= RG_RD_PORT && id - RG_RD_PORT < rd.nports) { field_set(&rd.port, rd.ports[id - RG_RD_PORT].path, 255, FK_TEXT); rd.state = 0; }
        if (id == RG_RD + 4 || (id >= RG_RD_PORT) || id == RG_RD + 9) return;
    }
    if (r < 0) return;
    if (id >= RG_RD_MODEL && id < RG_RD_MODEL + RD_ROWS) {
        if (rd.backend != BK_RIGCTLD) rd_select_vis(rd.scroll + id - RG_RD_MODEL);
        return;
    }
    switch (id) {
    case RG_RD + 1: rd.focus = 0; field_click(&rd.filter, x, reg[r].x); break;
    case RG_RD + 2: rd.sb_drag = 1; rd_sb_set(y); break;
    case RG_RD + 3: if (rd.backend != BK_RIGCTLD) { rd.focus = 1; field_click(&rd.port, x, reg[r].x); } break;
    case RG_RD + 4:
        if (rd.backend == BK_RIGCTLD) break;
        rd.nports = plat_list_ports(rd.ports, MAXPORTS);   /* fresh: a cable may just have been plugged in */
        rd.port_menu = 1;
        break;
    case RG_RD + 5:
        if (rd.backend == BK_RIGCTLD) break;
        if (rd.backend == BK_NATIVE) { int k = index_of(nat_bauds, 4, rd.baud); rd.baud = nat_bauds[(k + 1) % 4]; }
        else { int k = index_of(rig_bauds, RIG_NBAUDS, rd.baud); rd.baud = rig_bauds[(k + 1) % RIG_NBAUDS]; }
        rd.state = 0;
        break;
    case RG_RD + 6: rd.focus = 2; field_click(&rd.server, x, reg[r].x); break;
    case RG_RD + 7: if (rd.backend == BK_HAMLIB) { rd.dtr = !rd.dtr; rd.state = 0; } break;
    case RG_RD + 8: if (rd.backend == BK_HAMLIB) { rd.rts = !rd.rts; rd.state = 0; } break;
    case RG_RD + 10: case RG_RD + 11: case RG_RD + 12:
        rd_set_backend(id == RG_RD + 10 ? BK_NATIVE : id == RG_RD + 11 ? BK_HAMLIB : BK_RIGCTLD);
        break;
    case RG_RD + 20: if (!rig_busy()) radio_apply(); break;
    case RG_RD + 21: close_radio_dialog(); break;
    }
}

static Field *rd_field(void)
{
    return rd.focus == 0 ? &rd.filter : rd.focus == 1 ? &rd.port : &rd.server;
}

static void radio_key(int k)
{
    if (k == KEY_ESC) { if (rd.port_menu) rd.port_menu = 0; else close_radio_dialog(); return; }
    rd.port_menu = 0;
    if (k == KEY_TAB || k == KEY_BACKTAB) {
        if (rd.backend == BK_RIGCTLD) rd.focus = rd.focus == 0 ? 2 : 0;
        else rd.focus = rd.focus == 0 ? 1 : 0;
        return;
    }
    if (k == KEY_ENTER) { if (!rig_busy()) radio_apply(); return; }
    if ((k == KEY_UP || k == KEY_DOWN || k == KEY_PGUP || k == KEY_PGDN) && rd.backend != BK_RIGCTLD) {
        int i = rd.backend == BK_HAMLIB ? rd_vis_index() : -1;
        int d = k == KEY_UP ? -1 : k == KEY_DOWN ? 1 : k == KEY_PGUP ? -RD_ROWS : RD_ROWS;
        rd_select_vis(i < 0 ? (d > 0 ? 0 : rd.nvis - 1) : i + d);
        return;
    }
    Field *f = rd_field();
    char old[256];
    snprintf(old, sizeof old, "%s", f->s);
    field_key(f, k);
    if (f == &rd.filter && strcmp(old, f->s)) { rd.scroll = 0; rd_refilter(); }
}

static void radio_char(unsigned c)
{
    rd.port_menu = 0;
    Field *f = rd_field();
    field_char(f, c);
    if (f == &rd.filter) { rd.scroll = 0; rd_refilter(); }
    else rd.state = 0;
}

static void radio_wheel(int x, int y, int d)
{
    if (x >= rd.lx && x < rd.lx + rd.lw && y >= rd.ly && y < rd.ly + rd.lh) {
        rd.scroll -= d * 3;
        if (rd.scroll > rd.nvis - RD_ROWS) rd.scroll = rd.nvis - RD_ROWS;
        if (rd.scroll < 0) rd.scroll = 0;
    }
}

static const char *mode_opt[4] = { "USB", "LSB", "CW", "AM" };
static const int   onoff_val[3] = { 0, 1, -1 };
static const int   agc_val[4] = { 1, 2, 3, -1 };
enum { OG_MODE, OG_PRE, OG_ATT, OG_AGC, OG_NB, OG_N };

static struct {
    int      open;
    Field    interval, alarm, settle, nsamp, sampms;
    int      opt[OG_N];              /* selected index per option group, -1 = none */
    int      n, en[MAXCH];
    Field    name[MAXCH], freq[MAXCH];
    int      cscroll, cvis;
    int      focus;                  /* 0 cycle, 1 alarm, 2 wait, 3 readings, 4 apart, SF+2i name, SF+1+2i frequency; -1 none */
    int      tx, ty, tw, th;         /* channel table (mouse wheel) */
    char     err[300];
} st;

#define SF 5                         /* fields before the channel table */
static int nfields(void) { return SF + 2 * st.n; }

static Field *sfield(int id)
{
    if (id == 0) return &st.interval;
    if (id == 1) return &st.alarm;
    if (id == 2) return &st.settle;
    if (id == 3) return &st.nsamp;
    if (id == 4) return &st.sampms;
    id -= SF;
    if (id < 0 || id >= 2 * st.n) return NULL;
    return id % 2 ? &st.freq[id / 2] : &st.name[id / 2];
}

static void khz_text(long hz, char *b, size_t n)
{
    if (hz % 1000 == 0) { snprintf(b, n, "%ld", hz / 1000); return; }
    snprintf(b, n, "%.3f", hz / 1000.0);
    size_t l = strlen(b);
    while (l > 0 && b[l - 1] == '0') b[--l] = 0;
}

static long parse_khz(const char *s)
{
    char b[64], *end;
    snprintf(b, sizeof b, "%s", s);
    trim(b);
    for (char *p = b; *p; p++) if (*p == ',') *p = '.';
    if (!b[0]) return -1;
    double v = strtod(b, &end);
    if (*end) return -1;
    return (long)llround(v * 1000.0);
}

static void set_row(int i, const char *name, long hz, int en)
{
    char kb[32];
    field_set(&st.name[i], name, 7, FK_NAME);
    if (hz > 0) khz_text(hz, kb, sizeof kb); else kb[0] = 0;
    field_set(&st.freq[i], kb, 12, FK_FREQ);
    st.en[i] = en;
}

static void settings_defaults(void)
{
    st.n = 0;
    for (size_t i = 0; i < sizeof default_channels / sizeof default_channels[0] && st.n < MAXCH; i++, st.n++)
        set_row(st.n, default_channels[i].name, default_channels[i].f, 1);
    st.cscroll = 0;
    st.focus = -1;
}

static void open_settings(void)
{
    char b[32];
    if (rstate != R_IDLE) { set_status(T(T_NOSET_LOG)); return; }
    memset(&st, 0, sizeof st);
    snprintf(b, sizeof b, "%d", cfg.interval_s);
    field_set(&st.interval, b, 4, FK_DIGITS);
    snprintf(b, sizeof b, "%d", cfg.alarm_db);
    field_set(&st.alarm, b, 2, FK_DIGITS);
    snprintf(b, sizeof b, "%d", cfg.settle_ms);
    field_set(&st.settle, b, 4, FK_DIGITS);
    snprintf(b, sizeof b, "%d", cfg.samples);
    field_set(&st.nsamp, b, 2, FK_DIGITS);
    snprintf(b, sizeof b, "%d", cfg.sample_ms);
    field_set(&st.sampms, b, 4, FK_DIGITS);
    st.opt[OG_MODE] = 0;
    for (int i = 0; i < 4; i++) if (!strcasecmp(cfg.mode, mode_opt[i])) st.opt[OG_MODE] = i;
    st.opt[OG_PRE] = index_of(onoff_val, 3, cfg.preamp);
    st.opt[OG_ATT] = index_of(onoff_val, 3, cfg.att);
    st.opt[OG_AGC] = index_of(agc_val, 4, cfg.agc);
    st.opt[OG_NB]  = index_of(onoff_val, 3, cfg.nb);
    st.n = nch;
    for (int i = 0; i < nch; i++) set_row(i, ch[i].name, ch[i].freq, ch[i].enabled);
    st.focus = -1;
    st.open = 1;
    need_redraw = 1;
}

/* reload channels, history and markers after the config changed */
static void reload_all(void)
{
    for (int c = 0; c < nch; c++) { free(ch[c].t); free(ch[c].v); ch[c].t = NULL; ch[c].v = NULL; }
    nmark = 0;
    mark_counter = 0;
    msel = -1;
    load_config();
    for (int i = 0; i < nch; i++) hist_alloc(&ch[i]);
    if (sel >= nch) sel = 0;
    if (cfg.demo) demo_prefill(); else load_history();
    prof_dirty = 1;
    need_layout = need_redraw = 1;
}

static void settings_error(int text, int focus)
{
    snprintf(st.err, sizeof st.err, "%s", T(text));
    if (focus >= 0) {
        st.focus = focus;
        int row = (focus - SF) / 2;
        if (focus >= SF && (row < st.cscroll || row >= st.cscroll + st.cvis)) st.cscroll = row;
    }
}

static void settings_save(void)
{
    int iv = atoi(st.interval.s), al = atoi(st.alarm.s);
    if (iv < 1 || iv > 3600) { settings_error(T_ERR_NUM, 0); return; }
    if (al < 1 || al > 60) { settings_error(T_ERR_NUM, 1); return; }
    int se = atoi(st.settle.s), ns = atoi(st.nsamp.s), sm = atoi(st.sampms.s);
    if (se < 50 || se > 5000) { settings_error(T_ERR_NUM, 2); return; }
    if (ns < 1 || ns > MAXSAMP) { settings_error(T_ERR_NUM, 3); return; }
    if (sm < 20 || sm > 5000) { settings_error(T_ERR_NUM, 4); return; }
    if (st.n < 1) { settings_error(T_ERR_NOCH, -1); return; }
    ChanDef cd[MAXCH];
    for (int i = 0; i < st.n; i++) {
        snprintf(cd[i].name, sizeof cd[i].name, "%.7s", st.name[i].s);
        trim(cd[i].name);
        if (!cd[i].name[0] || strchr(cd[i].name, ',')) { settings_error(T_ERR_NAME, SF + 2 * i); return; }
        for (int j = 0; j < i; j++)
            if (!strcmp(cd[j].name, cd[i].name)) { settings_error(T_ERR_NAME, SF + 2 * i); return; }
        cd[i].freq = parse_khz(st.freq[i].s);
        if (cd[i].freq <= 100000 || cd[i].freq > 56000000) { settings_error(T_ERR_FREQ, SF + 1 + 2 * i); return; }
        cd[i].enabled = st.en[i];
    }

    /* keep the user's S-meter calibration lines */
    char path[600];
    static char scal_lines[MAXCAL * 2][128];
    config_path(path, sizeof path);
    int n_scal = scal_lines_read(path, scal_lines, MAXCAL * 2);

    snprintf(cfg.mode, sizeof cfg.mode, "%s", mode_opt[st.opt[OG_MODE] >= 0 ? st.opt[OG_MODE] : 0]);
    cfg.interval_s = iv;
    cfg.alarm_db = al;
    cfg.settle_ms = se;
    cfg.samples = ns;
    cfg.sample_ms = sm;
    if (st.opt[OG_PRE] >= 0) cfg.preamp = onoff_val[st.opt[OG_PRE]];
    if (st.opt[OG_ATT] >= 0) cfg.att = onoff_val[st.opt[OG_ATT]];
    if (st.opt[OG_AGC] >= 0) cfg.agc = agc_val[st.opt[OG_AGC]];
    if (st.opt[OG_NB] >= 0)  cfg.nb = onoff_val[st.opt[OG_NB]];

    if (write_config(path, cd, st.n, scal_lines, n_scal) != 0) {
        snprintf(st.err, sizeof st.err, "%s %.200s", T(T_SAVE_ERR), path);
        return;
    }
    st.open = 0;
    reload_all();
    set_status(T(T_SAVED));
}

static void delete_row(int i)
{
    for (int j = i; j < st.n - 1; j++) {
        st.name[j] = st.name[j + 1];
        st.freq[j] = st.freq[j + 1];
        st.en[j] = st.en[j + 1];
    }
    st.n--;
    st.focus = -1;
    if (st.cscroll > 0 && st.cscroll > st.n - st.cvis) st.cscroll--;
}

static void option_row(int x, int y, int labw, int w, const char *label, int group, const char **labels, int n)
{
    fg(C_DIM);
    draw_text(x, y + (30 + font_asc) / 2 - 1, label);
    int kx = x + labw, kw = (w - labw - (n - 1) * 6) / n;
    for (int i = 0; i < n; i++) {
        int on = st.opt[group] == i;
        draw_key(kx, y, kw, 30, on ? C_KEY_SEL : C_KEY, 1, labels[i], on ? C_ACCENT : -1, 1);
        add_reg(kx, y, kw, 30, RG_OPT + group * 16 + i);
        kx += kw + 6;
    }
}

static void draw_settings(void)
{
    char s[400];
    int dw = ww - 60 > 1060 ? 1060 : ww - 60, dh = wh - 40 > 650 ? 650 : wh - 40;
    int dx = (ww - dw) / 2, dy = (wh - dh) / 2;
    draw_dialog_frame(dx, dy, dw, dh, T(T_SETTINGS));

    int lx = dx + 22, lwid = (dw - 66) * 46 / 100;
    int rx = lx + lwid + 22, rwid = dx + dw - 22 - rx;
    int y = dy + 62;

    /* radio: summary + the Radio / CAT dialog */
    fg(C_DIM);
    draw_caps(lx, y + font_asc, T(T_RADIO));
    y += font_asc + 8;
    {
        int bh = 70;
        fg(C_SCOPE);
        gfx_fill_rect(lx, y, lwid, bh);
        draw_frame(lx, y, lwid, bh, C_BEZ_HI);
        char sum[400];
        radio_summary(sum, sizeof sum, 0);
        fg(C_FG);
        fit_text(FONT_BOLD, sum, lwid - 24, s, sizeof s);
        draw_bold(lx + 12, y + 12 + font_b_asc, s);
        radio_summary(sum, sizeof sum, 1);
        fit_text(FONT_NORMAL, sum, lwid - 24, s, sizeof s);
        fg(C_DIM);
        draw_text(lx + 12, y + 40 + font_asc, s);
        y += bh + 8;
    }
    int rbw = text_w(T(T_RADIO_BTN)) + 30;
    draw_key(lx, y, rbw, 30, C_KEY, 1, T(T_RADIO_BTN), -1, 1);
    add_reg(lx, y, rbw, 30, RG_RADIO);
    y += 30 + 16;

    /* measuring options */
    const char *oo_l[3] = { T(T_DISABLED), T(T_ENABLED), T(T_KEEP) };
    const char *agc_l[4] = { T(T_FAST), T(T_MID), T(T_SLOW), T(T_KEEP) };
    int labels[] = { T_INTERVAL, T_ALARMDB, T_SETTLE, T_NSAMP, T_SAMPMS, T_MODE, T_PREAMP, T_ATT, T_AGC, T_NB };
    int labw = 0;
    for (int i = 0; i < 10; i++) if (text_w(T(labels[i])) > labw) labw = text_w(T(labels[i]));
    labw += 18;
    int rs = 35;
    {
        Field *nf[5] = { &st.interval, &st.alarm, &st.settle, &st.nsamp, &st.sampms };
        int nl[5] = { T_INTERVAL, T_ALARMDB, T_SETTLE, T_NSAMP, T_SAMPMS };
        for (int f = 0; f < 5; f++) {
            fg(C_DIM);
            draw_text(lx, y + (30 + font_asc) / 2 - 1, T(nl[f]));
            draw_field(nf[f], lx + labw, y, 80, 30, st.focus == f);
            add_reg(lx + labw, y, 80, 30, RG_FIELD + f);
            if (f == 0) {                     /* what one cycle takes with these numbers */
                int en = 0;
                for (int c = 0; c < st.n; c++) en += st.en[c];
                long ms = (long)en * (atoi(st.settle.s) + 150 + (long)atoi(st.nsamp.s) * (atoi(st.sampms.s) + 60));
                if (last_cycle_ms > ms) ms = last_cycle_ms;   /* measured: the radio may be slower */
                char h[80];
                snprintf(h, sizeof h, T(T_CYC_HINT), (int)((ms + 500) / 1000));
                fit_text(FONT_NORMAL, h, lwid - labw - 92, s, sizeof s);
                fg(atoi(st.interval.s) * 1000L < ms ? C_AMBER : C_DIM);
                draw_text(lx + labw + 92, y + (30 + font_asc) / 2 - 1, s);
            }
            if (f == 2) {                     /* presets: a slow interface / the defaults */
                int kx = lx + labw + 92, kw = (lwid - labw - 92 - 6) / 2;
                draw_key(kx, y, kw, 30, C_KEY, 1, T(T_SLOWCAT), -1, 1);
                add_reg(kx, y, kw, 30, RG_SLOW);
                draw_key(kx + kw + 6, y, kw, 30, C_KEY, 1, T(T_FASTCAT), -1, 1);
                add_reg(kx + kw + 6, y, kw, 30, RG_FAST);
            }
            y += rs;
        }
    }
    option_row(lx, y, labw, lwid, T(T_MODE), OG_MODE, mode_opt, 4); y += rs;
    option_row(lx, y, labw, lwid, T(T_PREAMP), OG_PRE, oo_l, 3); y += rs;
    option_row(lx, y, labw, lwid, T(T_ATT), OG_ATT, oo_l, 3); y += rs;
    option_row(lx, y, labw, lwid, T(T_AGC), OG_AGC, agc_l, 4); y += rs;
    option_row(lx, y, labw, lwid, T(T_NB), OG_NB, oo_l, 3);

    /* channel table */
    y = dy + 62;
    fg(C_DIM);
    draw_caps(rx, y + font_asc, T(T_CHANNELS));
    y += font_asc + 8;
    int enw = 36, delw = 32, namew = rwid * 32 / 100, freqw = rwid - enw - namew - delw - 18;
    int xn = rx + enw + 6, xf = xn + namew + 6, xd = xf + freqw + 6;
    fg(C_DIM);
    draw_caps(rx, y + font_asc, T(T_ON_CH));
    draw_caps(xn, y + font_asc, T(T_NAME));
    draw_caps(xf, y + font_asc, T(T_FREQ));
    y += font_asc + 8;
    int crow = 32, bottom = dy + dh - 64 - 44;
    st.cvis = (bottom - y) / crow;
    if (st.cvis < 1) st.cvis = 1;
    if (st.cscroll > st.n - st.cvis) st.cscroll = st.n - st.cvis;
    if (st.cscroll < 0) st.cscroll = 0;
    st.tx = rx; st.ty = y; st.tw = rwid; st.th = st.cvis * crow;
    if (st.n > st.cvis) {
        snprintf(s, sizeof s, "%d–%d / %d", st.cscroll + 1, st.cscroll + st.cvis, st.n);
        fg(C_DIM);
        draw_text(rx + rwid - text_w(s), y - 8, s);
    }
    for (int i = st.cscroll; i < st.n && i < st.cscroll + st.cvis; i++) {
        int ry = y + (i - st.cscroll) * crow;
        draw_key(rx, ry, enw, 26, C_KEY, 1, "", st.en[i] ? C_GREEN : C_LEDOFF, 1);
        add_reg(rx, ry, enw, 26, RG_CHEN + i);
        fg(C_CH0 + i % NCHCOL);
        gfx_fill_rect(xn - 4, ry + 4, 2, 18);
        draw_field(&st.name[i], xn, ry, namew, 26, st.focus == SF + 2 * i);
        add_reg(xn, ry, namew, 26, RG_FIELD + SF + 2 * i);
        draw_field(&st.freq[i], xf, ry, freqw, 26, st.focus == SF + 1 + 2 * i);
        add_reg(xf, ry, freqw, 26, RG_FIELD + SF + 1 + 2 * i);
        draw_key(xd, ry, delw, 26, C_KEY_STOP, 1, "×", -1, 1);
        add_reg(xd, ry, delw, 26, RG_CHDEL + i);
    }
    int by = bottom + 6, aw = text_w(T(T_ADD)) + 30, dfw = text_w(T(T_DEFAULTS)) + 30;
    draw_key(rx, by, aw, 30, C_KEY, st.n < MAXCH, T(T_ADD), -1, 1);
    add_reg(rx, by, aw, 30, RG_ADD);
    draw_key(rx + aw + 8, by, dfw, 30, C_KEY, 1, T(T_DEFAULTS), -1, 1);
    add_reg(rx + aw + 8, by, dfw, 30, RG_DEF);

    /* bottom bar: message, Save, Cancel */
    int bb = dy + dh - 52;
    fg(C_BEZ_LO);
    gfx_line(dx + 1, bb - 10, dx + dw - 2, bb - 10);
    int sw = text_w(T(T_SAVE)) + 40, cw = text_w(T(T_CANCEL)) + 40;
    if (sw < 110) sw = 110;
    if (cw < 110) cw = 110;
    int sx = dx + dw - 22 - sw, cxx = sx - 8 - cw;
    draw_key(cxx, bb, cw, 34, C_KEY, 1, T(T_CANCEL), -1, 1);
    add_reg(cxx, bb, cw, 34, RG_CANCEL);
    draw_key(sx, bb, sw, 34, C_KEY_GO, 1, T(T_SAVE), -1, 1);
    add_reg(sx, bb, sw, 34, RG_SAVE);
    fit_text(FONT_NORMAL, st.err[0] ? st.err : T(T_SET_KEYS), cxx - lx - 16, s, sizeof s);
    fg(st.err[0] ? C_RED : C_DIM);
    draw_text(lx, bb + (34 + font_asc) / 2 - 1, s);
}

static void settings_focus(int id)
{
    st.focus = id;
    if (id >= SF) {
        int row = (id - SF) / 2;
        if (row < st.cscroll) st.cscroll = row;
        if (row >= st.cscroll + st.cvis) st.cscroll = row - st.cvis + 1;
    }
}

static void settings_click(int x, int y)
{
    int r = reg_at(x, y);
    if (r < 0) return;
    int id = reg[r].id;
    st.err[0] = 0;
    if (id >= RG_OPT) {
        int g = (id - RG_OPT) / 16, k = (id - RG_OPT) % 16;
        if (g < OG_N) st.opt[g] = k;
    } else if (id >= RG_CHDEL) { if (id - RG_CHDEL < st.n) delete_row(id - RG_CHDEL); }
    else if (id >= RG_CHEN) { if (id - RG_CHEN < st.n) st.en[id - RG_CHEN] = !st.en[id - RG_CHEN]; }
    else if (id >= RG_FIELD) {
        Field *f = sfield(id - RG_FIELD);
        if (f) { settings_focus(id - RG_FIELD); field_click(f, x, reg[r].x); }
    } else switch (id) {
    case RG_RADIO: open_radio_dialog(); break;
    case RG_SLOW:                            /* slow CAT interface: more time, fewer readings */
        field_set(&st.settle, "800", 4, FK_DIGITS);
        field_set(&st.nsamp, "6", 2, FK_DIGITS);
        field_set(&st.sampms, "400", 4, FK_DIGITS);
        break;
    case RG_FAST:
        field_set(&st.settle, "400", 4, FK_DIGITS);
        field_set(&st.nsamp, "10", 2, FK_DIGITS);
        field_set(&st.sampms, "100", 4, FK_DIGITS);
        break;
    case RG_ADD:
        if (st.n < MAXCH) { set_row(st.n, "", 0, 1); st.n++; settings_focus(SF + 2 * (st.n - 1)); }
        break;
    case RG_DEF:    settings_defaults(); break;
    case RG_SAVE:   settings_save(); break;
    case RG_CANCEL: st.open = 0; break;
    }
}

static void settings_key(int k)
{
    int nf = nfields();
    if (k == KEY_ESC) { st.open = 0; return; }
    if (k == KEY_ENTER) { settings_save(); return; }
    if (k == KEY_TAB) { settings_focus(st.focus < 0 ? 0 : (st.focus + 1) % nf); return; }
    if (k == KEY_BACKTAB) { settings_focus(st.focus <= 0 ? nf - 1 : st.focus - 1); return; }
    if ((k == KEY_UP || k == KEY_DOWN) && st.focus >= SF) {
        int id = st.focus + (k == KEY_UP ? -2 : 2);
        if (id >= SF && id < nf) settings_focus(id);
        return;
    }
    Field *f = st.focus >= 0 ? sfield(st.focus) : NULL;
    if (f) field_key(f, k);
}

static void settings_char(unsigned c)
{
    Field *f = st.focus >= 0 ? sfield(st.focus) : NULL;
    if (f) { field_char(f, c); st.err[0] = 0; }
}

static void settings_wheel(int x, int y, int d)
{
    if (x >= st.tx && x < st.tx + st.tw && y >= st.ty && y < st.ty + st.th) st.cscroll -= d;
}

static int modal_open(void) { return mdlg.open || st.open || rd.open; }

static void redraw(void)
{
    char s[900];
    if (need_layout) { layout(); need_layout = 0; }
    nreg = 0;
    fg(C_BG);
    gfx_fill_rect(0, 0, ww, wh);

    /* top bar */
    fg(C_PANEL);
    gfx_fill_rect(0, 0, ww, TOP_H);
    fg(C_BEZ_HI);
    gfx_fill_rect(0, TOP_H - 1, ww, 1);
    fg(C_ACCENT);
    gfx_fill_rect(14, TOP_H / 2 - 7, 14, 14);
    fg(C_PANEL);
    gfx_fill_rect(18, TOP_H / 2 - 3, 6, 6);
    fg(C_FG);
    int tb = TOP_H / 2 + font_b_asc / 2 - 1;
    draw_bold(38, tb, "NOISE NEXT");
    int x = 38 + bold_w("NOISE NEXT") + 12;
    snprintf(s, sizeof s, "v%s", VERSION);
    draw_frame(x, TOP_H / 2 - 10, caps_w(s) + 14, 20, C_BEZ_HI);
    fg(C_DIM);
    draw_caps(x + 7, TOP_H / 2 + font_s_asc / 2, s);
    x += caps_w(s) + 14 + 18;
    draw_text(x, TOP_H / 2 + font_asc / 2 - 1, T(T_RX_ONLY));

    int ix = ww - 14, iy = TOP_H / 2 - 11;
    const char *l_rec = "REC", *l_rx = "RX", *l_cat = using_hamlib() ? "HAMLIB" : "CAT";
    ix -= chip_w(l_rec); draw_indicator(ix, iy, l_rec, rstate != R_IDLE, C_RED);
    ix -= chip_w(l_rx) + 6; draw_indicator(ix, iy, l_rx, rstate == R_SETTLE || rstate == R_SAMPLE, C_AMBER);
    ix -= chip_w(l_cat) + 6;
    if (rstate == R_LOST) draw_indicator(ix, iy, l_cat, 1, C_RED);
    else draw_indicator(ix, iy, l_cat, radio_connected() && rstate != R_IDLE, C_GREEN);
    if (cfg.demo) {
        int dw = caps_w("DEMO") + 16;
        ix -= dw + 6;
        fg(C_AMBER);
        gfx_fill_rect(ix, iy, dw, 22);
        fg(C_BG);
        draw_caps(ix + 8, iy + (22 + font_s_asc) / 2, "DEMO");
    }

    draw_panel(sb_x, sb_y, sb_x + SIDE_W, cy1, T(T_CHANNELS));
    if (view == V_TIME) draw_timeline();
    else if (view == V_HEAT) draw_heatmap();
    else draw_profile();
    draw_right();
    for (int i = 0; i < nbtn; i++) draw_button(&btn[i]);

    int sy = wh - 10;
    if (rstate == R_LOST) {
        long r = (retry_at - now_ms() + 999) / 1000;
        snprintf(s, sizeof s, T(T_RECONN_FMT), T(T_LINK_LOST), r < 0 ? 0 : r, retries + 1);
        fg(C_RED);
        draw_text(14, sy, s);
    } else if (rstate != R_IDLE) {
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
    if (mdlg.open) draw_mark_dialog();
    if (st.open) draw_settings();
    if (rd.open) draw_radio_dialog();
    gfx_present();
}

/* ================================================================== */
/* Input                                                               */
/* ================================================================== */

static volatile sig_atomic_t quit_flag = 0;
static long last_second;

static void next_view(void)
{
    view = (view + 1) % V_COUNT;
    need_layout = 1;
}

static void next_range(void)
{
    if (view == V_PROF) { prof_days = prof_days == 7 ? 14 : 7; prof_dirty = 1; }
    else range_i = (range_i + 1) % 4;
    need_layout = 1;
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
        case B_VIEW:  next_view(); break;
        case B_RANGE: next_range(); break;
        case B_MARK:  open_mark_dialog(); break;
        case B_LANG:  cfg.lang = !cfg.lang; need_layout = 1; set_status(T(T_READY)); break;
        case B_SETUP: open_settings(); break;
        }
        need_redraw = 1;
        return;
    }
    if (x < px0 || x > px1 || y < py0 || y >= py1) return;
    /* timeline and heatmap: a click on a marker selects it (before / after comparison) */
    if (view != V_PROF) {
        int range = ranges[range_i];
        int mi = marker_at(x, time(NULL) - range, range);
        if (mi >= 0 || view == V_TIME) { msel = mi; need_redraw = 1; return; }
    }
    /* heatmap and daily profile: click on a row selects the channel */
    int rows[MAXCH], nr = view_rows(rows);
    if (nr) { int r = (y - py0) * nr / (py1 - py0); if (r >= 0 && r < nr) { sel = rows[r]; need_redraw = 1; } }
}

static void on_signal(int sig) { (void)sig; quit_flag = 1; }

void app_started(void)
{
    font_asc = gfx_font_ascent(FONT_NORMAL);
    font_b_asc = gfx_font_ascent(FONT_BOLD);
    font_s_asc = gfx_font_ascent(FONT_SMALL);
    font_l_asc = gfx_font_ascent(FONT_LARGE);
    need_layout = need_redraw = 1;
#ifdef TEST_HOOK
    TEST_HOOK
#endif
}

void app_resize(int w, int h) { ww = w; wh = h; need_layout = need_redraw = 1; }
void app_click(int x, int y)
{
    if (need_layout || need_redraw) { redraw(); need_redraw = 0; }   /* layout and regions up to date */
    if (mdlg.open) mark_dialog_click(x, y);
    else if (rd.open) radio_click(x, y);
    else if (st.open) settings_click(x, y);
    else click(x, y);
    need_redraw = 1;
}

void app_release(int x, int y) { (void)x; (void)y; if (rd.sb_drag) { rd.sb_drag = 0; need_redraw = 1; } }

void app_wheel(int x, int y, int steps)
{
    if (rd.open) { radio_wheel(x, y, steps); need_redraw = 1; }
    else if (st.open) { settings_wheel(x, y, steps); need_redraw = 1; }
}

void app_char(unsigned c)
{
    if (mdlg.open) field_char(&mdlg.f, c);
    else if (rd.open) radio_char(c);
    else if (st.open) settings_char(c);
    else return;
    need_redraw = 1;
}

void app_motion(int x, int y)
{
    if (rd.open && rd.sb_drag) { rd_sb_set(y); need_redraw = 1; }
    if (modal_open()) x = y = -1;            /* no tooltips under a dialog */
    hover_x = x; hover_y = y; need_redraw = 1;
}
void app_leave(void) { hover_x = hover_y = -1; need_redraw = 1; }

void app_key(int k)
{
    need_redraw = 1;
    if (mdlg.open) { mark_dialog_key(k); return; }
    if (rd.open) { radio_key(k); return; }
    if (st.open) { settings_key(k); return; }
    if (k == KEY_SPACE) { if (rstate == R_IDLE) start_logging(); else stop_logging(0, NULL); }
    else if (k == KEY_ESC) { if (rstate != R_IDLE) stop_logging(0, NULL); else msel = -1; }
    else if (k == 'M') open_mark_dialog();
    else if (k == 'V') next_view();
    else if (k == 'R') next_range();
    else if (k == 'S') open_settings();
    else if (k == 'C') open_radio_dialog();
    else if (k == 'E' && rstate == R_IDLE && sel >= 0) { ch[sel].enabled = !ch[sel].enabled; prof_dirty = 1; }
    else if (k == 'D' && cfg.demo) {         /* demo: simulate pulling the CAT cable */
        sim_fail = !sim_fail;
        if (rstate == R_IDLE) set_status(sim_fail ? T(T_DEMO_DROP) : T(T_DEMO_NOTE));
    }
    else if (k == 'Q') quit_flag = 1;
}

void app_close_request(void) { quit_flag = 1; }

void app_tick(void)
{
    step_logging();
    radio_dialog_poll();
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
    rig_shutdown();
    return rc;
}
