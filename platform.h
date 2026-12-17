/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Platform layer (shared by the "Next" programs)
 *
 * The application logic and all drawing code use only
 * the functions below. Each operating system has its own implementation:
 *   plat_x11.c   - Linux / Unix (X11 window, termios serial port)
 *   plat_win32.c - Windows (Win32 GDI window, Win32 COM port)
 */
#ifndef NEXT_PLATFORM_H
#define NEXT_PLATFORM_H

#include <stddef.h>

#ifdef _WIN32
#define PATH_SEP "\\"
#else
#define PATH_SEP "/"
#endif

/* ---- time ---- */
long plat_now_ms(void);                 /* monotonic milliseconds */
void plat_sleep_ms(int ms);

/* ---- files ---- */
extern const char *plat_app_name;       /* defined by the application, e.g. "noisenext" */
extern const char *plat_default_port;   /* "/dev/ttyUSB0" or "COM3" */
void plat_config_dir(char *buf, size_t n);  /* creates the directory if needed */
void plat_docs_dir(char *buf, size_t n);    /* where CSV files are saved */
int  plat_replace_file(const char *tmp, const char *path);  /* atomic-ish rename */
const char *plat_config_hint(void);     /* human readable config location */
int  plat_mkdir(const char *path);      /* 0 = created or already exists */
/* Calls cb(name, ud) for every entry of a directory except "." and "..";
 * stops early when cb returns non-zero. Returns -1 if the directory cannot be read. */
int  plat_list_dir(const char *dir, int (*cb)(const char *name, void *ud), void *ud);

/* ---- serial port list ---- */
typedef struct {
    char path[256];     /* what goes into port=, e.g. /dev/serial/by-id/... or COM5 */
    char label[256];    /* friendly name, e.g. "Silicon Labs ... Enhanced COM Port (COM5)" */
    char dev[64];       /* short device name, e.g. ttyUSB0 or COM5 */
} PlatPort;
int  plat_list_ports(PlatPort *out, int max);   /* returns the number found */

/* ---- serial port ---- */
int  ser_open(const char *port, int baud, char *err, size_t n);
int  ser_is_open(void);
void ser_close(void);
int  ser_write(const char *s);
int  ser_read_resp(char *buf, size_t n, int timeout_ms);   /* reads up to ';' */
void ser_flush_input(void);
void ser_write_emergency(const char *s);   /* best effort, safe from signal handlers */

/* ---- drawing (all coordinates in window pixels, y grows downward) ---- */
/* FONT_SMALL: section labels, FONT_LARGE: the big numeric readout */
enum { FONT_NORMAL = 0, FONT_BOLD = 1, FONT_SMALL = 2, FONT_LARGE = 3, FONT_COUNT };

void gfx_color(int idx);                /* index into the app colour table */
void gfx_lw(int width);                 /* solid line, flat caps */
void gfx_lw_round(int width);           /* solid line, round caps */
void gfx_dash(void);                    /* 1 px dashed line */
void gfx_fill_rect(int x, int y, int w, int h);
void gfx_rect(int x, int y, int w, int h);          /* outline, covers w+1 x h+1 (X11 style) */
void gfx_line(int x0, int y0, int x1, int y1);
void gfx_arc(int x, int y, int w, int h, int a64, int e64);   /* angles in 1/64 degree, ccw from 3 o'clock */
void gfx_fill_ellipse(int x, int y, int w, int h);
void gfx_text(int font, int x, int y, const char *utf8);      /* y = baseline */
int  gfx_text_w(int font, const char *utf8);
int  gfx_font_ascent(int font);
void gfx_present(void);                 /* show the finished frame */

/* ---- window + main loop ---- */
/* app_key() gets ' ' for Space, 27 for Esc, 'A'..'Z' for letters (layout
 * independent, unshifted) and the KEY_ codes below for editing keys.
 * app_char() gets the typed text as Unicode code points (no control
 * characters). For one keystroke app_char() comes BEFORE app_key(). */
enum { KEY_SPACE = ' ', KEY_ESC = 27, KEY_ENTER = 13, KEY_BACKSPACE = 8, KEY_TAB = 9,
       KEY_LEFT = 0x100, KEY_RIGHT, KEY_UP, KEY_DOWN, KEY_HOME, KEY_END,
       KEY_DELETE, KEY_PGUP, KEY_PGDN, KEY_BACKTAB };

typedef struct {
    const char  *title;
    int          width, height, min_width, min_height;
    const char **colors;                /* "#rrggbb" strings */
    int          ncolors;
    int          bg_color;              /* index */
} PlatWindow;

/* Opens the window and runs until app_should_quit() returns non-zero.
 * Returns 0 on success, non-zero if the window could not be created. */
int plat_run(const PlatWindow *w);

/* ---- callbacks implemented by the application ---- */
void app_started(void);                 /* window is ready */
void app_resize(int w, int h);
void app_click(int x, int y);           /* left button pressed */
void app_release(int x, int y);         /* left button released */
void app_wheel(int x, int y, int steps);/* mouse wheel: +1 up / away, -1 down */
void app_motion(int x, int y);
void app_leave(void);
void app_key(int key);
void app_char(unsigned codepoint);
void app_close_request(void);
void app_tick(void);                    /* called ~every 10 ms: measuring + redraw */
int  app_should_quit(void);
void app_emergency(void);               /* display lost etc.: stop TX, restore radio */

#endif
