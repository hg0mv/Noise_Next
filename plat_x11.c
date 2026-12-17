/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Linux / Unix platform: X11 window, termios serial port
 */
#define _DEFAULT_SOURCE
#include "platform.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <time.h>
#include <sys/select.h>
#include <sys/stat.h>

/* ================================================================== */
/* time, files                                                        */
/* ================================================================== */

const char *plat_default_port = "/dev/ttyUSB0";

long plat_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

void plat_sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

void plat_config_dir(char *buf, size_t n)
{
    const char *home = getenv("HOME");
    char dir[600];
    snprintf(dir, sizeof dir, "%s/.config", home ? home : ".");
    mkdir(dir, 0755);
    snprintf(buf, n, "%s/.config/%s", home ? home : ".", plat_app_name);
    mkdir(buf, 0755);
}

void plat_docs_dir(char *buf, size_t n)
{
    const char *home = getenv("HOME");
    snprintf(buf, n, "%s", home ? home : ".");
}

int plat_replace_file(const char *tmp, const char *path) { return rename(tmp, path); }

const char *plat_config_hint(void)
{
    static char h[200];
    snprintf(h, sizeof h, "~/.config/%s/%s.conf", plat_app_name, plat_app_name);
    return h;
}

int plat_mkdir(const char *path) { return (mkdir(path, 0755) == 0 || errno == EEXIST) ? 0 : -1; }

/* ================================================================== */
/* serial port                                                         */
/* ================================================================== */

static int ser_fd = -1;

static speed_t baud_const(int b)
{
    switch (b) {
    case 4800:  return B4800;
    case 9600:  return B9600;
    case 19200: return B19200;
    default:    return B38400;
    }
}

int ser_open(const char *port, int baud, char *err, size_t n)
{
    if (ser_fd >= 0) return 0;
    ser_fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (ser_fd < 0) { snprintf(err, n, "%s", strerror(errno)); return -1; }
    struct termios t;
    if (tcgetattr(ser_fd, &t) < 0) goto fail;
    cfmakeraw(&t);
    cfsetispeed(&t, baud_const(baud));
    cfsetospeed(&t, baud_const(baud));
    t.c_cflag |= CLOCAL | CREAD | CSTOPB;   /* 8N2 send, accepts 1 stop bit too */
    t.c_cflag &= ~CRTSCTS;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(ser_fd, TCSANOW, &t) < 0) goto fail;
    tcflush(ser_fd, TCIOFLUSH);
    return 0;
fail:
    snprintf(err, n, "%s", strerror(errno));
    close(ser_fd);
    ser_fd = -1;
    return -1;
}

int  ser_is_open(void) { return ser_fd >= 0; }
void ser_close(void) { if (ser_fd >= 0) { close(ser_fd); ser_fd = -1; } }
void ser_flush_input(void) { if (ser_fd >= 0) tcflush(ser_fd, TCIFLUSH); }

int ser_write(const char *s)
{
    size_t n = strlen(s), off = 0;
    long deadline = plat_now_ms() + 500;
    while (off < n) {
        ssize_t w = write(ser_fd, s + off, n - off);
        if (w < 0) {
            if ((errno == EAGAIN || errno == EINTR) && plat_now_ms() < deadline) { plat_sleep_ms(1); continue; }
            return -1;
        }
        off += (size_t)w;
    }
    tcdrain(ser_fd);
    return 0;
}

int ser_read_resp(char *buf, size_t n, int timeout_ms)
{
    size_t len = 0;
    long deadline = plat_now_ms() + timeout_ms;
    while (plat_now_ms() < deadline) {
        fd_set fs;
        struct timeval tv = { 0, 10000 };
        FD_ZERO(&fs);
        FD_SET(ser_fd, &fs);
        if (select(ser_fd + 1, &fs, NULL, NULL, &tv) > 0) {
            char c;
            while (read(ser_fd, &c, 1) == 1) {
                if (len < n - 1) buf[len++] = c;
                if (c == ';') { buf[len] = 0; return (int)len; }
            }
        }
    }
    buf[len] = 0;
    return -1;
}

void ser_write_emergency(const char *s)
{
    if (ser_fd >= 0) { ssize_t r = write(ser_fd, s, strlen(s)); (void)r; }
}

/* ================================================================== */
/* drawing                                                             */
/* ================================================================== */

static Display *dpy;
static Window   win;
static Pixmap   back;
static GC       gc;
static XFontSet fs[2];
static XFontStruct *fallback_font;
static int      asc[2] = { 12, 12 };
static int      ww, wh, depth;
static unsigned long *pix;
static int      npix;

void gfx_color(int idx) { if (idx >= 0 && idx < npix) XSetForeground(dpy, gc, pix[idx]); }
void gfx_lw(int w)       { XSetLineAttributes(dpy, gc, w, LineSolid, CapButt, JoinMiter); }
void gfx_lw_round(int w) { XSetLineAttributes(dpy, gc, w, LineSolid, CapRound, JoinRound); }
void gfx_dash(void)      { XSetLineAttributes(dpy, gc, 1, LineOnOffDash, CapButt, JoinMiter); }
void gfx_fill_rect(int x, int y, int w, int h) { if (w > 0 && h > 0) XFillRectangle(dpy, back, gc, x, y, w, h); }
void gfx_rect(int x, int y, int w, int h)      { XDrawRectangle(dpy, back, gc, x, y, w, h); }
void gfx_line(int x0, int y0, int x1, int y1)  { XDrawLine(dpy, back, gc, x0, y0, x1, y1); }
void gfx_arc(int x, int y, int w, int h, int a, int e) { XDrawArc(dpy, back, gc, x, y, w, h, a, e); }
void gfx_fill_ellipse(int x, int y, int w, int h) { XFillArc(dpy, back, gc, x, y, w, h, 0, 360 * 64); }

static XFontSet pick(int f) { return fs[f] ? fs[f] : fs[0]; }

void gfx_text(int f, int x, int y, const char *s)
{
    XFontSet set = pick(f);
    if (set) Xutf8DrawString(dpy, back, set, gc, x, y, s, (int)strlen(s));
    else     XDrawString(dpy, back, gc, x, y, s, (int)strlen(s));
}

int gfx_text_w(int f, const char *s)
{
    XFontSet set = pick(f);
    if (set) return Xutf8TextEscapement(set, s, (int)strlen(s));
    return XTextWidth(fallback_font, s, (int)strlen(s));
}

int gfx_font_ascent(int f) { return asc[f]; }

void gfx_present(void)
{
    XCopyArea(dpy, back, win, gc, 0, 0, ww, wh, 0, 0);
    XFlush(dpy);
}

/* ================================================================== */
/* window + main loop                                                  */
/* ================================================================== */

static int on_xio_error(Display *d)
{
    (void)d;
    app_emergency();
    _exit(1);
    return 0;
}

static XFontSet load_fontset(const char *list)
{
    char **missing; int nmissing; char *def;
    XFontSet s = XCreateFontSet(dpy, list, &missing, &nmissing, &def);
    if (missing) XFreeStringList(missing);
    return s;
}

static int fontset_ascent(XFontSet s, int dflt)
{
    if (!s) return dflt;
    XFontSetExtents *ext = XExtentsOfFontSet(s);
    int a = -ext->max_logical_extent.y;
    return (a <= 0 || a > 36) ? dflt : a;
}

int plat_run(const PlatWindow *pw)
{
    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "Cannot open the X display.\n"); return 1; }
    XSetIOErrorHandler(on_xio_error);

    int scr = DefaultScreen(dpy);
    depth = DefaultDepth(dpy, scr);
    Colormap cm = DefaultColormap(dpy, scr);
    npix = pw->ncolors;
    pix = calloc((size_t)npix, sizeof *pix);
    for (int i = 0; i < npix; i++) {
        XColor c, e;
        pix[i] = XAllocNamedColor(dpy, cm, pw->colors[i], &c, &e) ? c.pixel : WhitePixel(dpy, scr);
    }

    fs[0] = load_fontset("-*-dejavu sans-medium-r-normal--14-*-*-*-*-*-*-*,"
                         "-misc-fixed-medium-r-normal--14-*-*-*-*-*-iso10646-1,"
                         "-*-*-medium-r-normal--14-*-*-*-*-*-*-*,*");
    fs[1] = load_fontset("-*-dejavu sans-bold-r-normal--17-*-*-*-*-*-*-*,"
                         "-*-*-bold-r-normal--17-*-*-*-*-*-iso10646-1,"
                         "-*-*-bold-r-normal--16-*-*-*-*-*-*-*,"
                         "-*-*-bold-r-normal--14-*-*-*-*-*-*-*");
    if (!fs[0]) {
        fallback_font = XLoadQueryFont(dpy, "fixed");
        if (!fallback_font) { fprintf(stderr, "No usable font found.\n"); return 1; }
        asc[0] = fallback_font->ascent;
    } else asc[0] = fontset_ascent(fs[0], 12);
    asc[1] = fontset_ascent(fs[1], asc[0]);

    ww = pw->width; wh = pw->height;
    win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, ww, wh, 0, pix[pw->bg_color], pix[pw->bg_color]);
    XStoreName(dpy, win, pw->title);
    XSelectInput(dpy, win, ExposureMask | ButtonPressMask | KeyPressMask |
                           StructureNotifyMask | PointerMotionMask | LeaveWindowMask);
    Atom wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &wm_delete, 1);
    XSizeHints *sh = XAllocSizeHints();
    sh->flags = PMinSize; sh->min_width = pw->min_width; sh->min_height = pw->min_height;
    XSetWMNormalHints(dpy, win, sh);
    XFree(sh);

    gc = XCreateGC(dpy, win, 0, NULL);
    if (fallback_font) XSetFont(dpy, gc, fallback_font->fid);
    back = XCreatePixmap(dpy, win, ww, wh, depth);
    XMapWindow(dpy, win);
    app_resize(ww, wh);
    app_started();

    int xfd = ConnectionNumber(dpy);
    while (!app_should_quit()) {
        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0) app_resize(ww, wh);
                break;
            case ConfigureNotify:
                if (ev.xconfigure.width != ww || ev.xconfigure.height != wh) {
                    ww = ev.xconfigure.width; wh = ev.xconfigure.height;
                    XFreePixmap(dpy, back);
                    back = XCreatePixmap(dpy, win, ww, wh, depth);
                    app_resize(ww, wh);
                }
                break;
            case ButtonPress:
                if (ev.xbutton.button == Button1) app_click(ev.xbutton.x, ev.xbutton.y);
                break;
            case MotionNotify:
                app_motion(ev.xmotion.x, ev.xmotion.y);
                break;
            case LeaveNotify:
                app_leave();
                break;
            case KeyPress: {
                KeySym k = XLookupKeysym(&ev.xkey, 0);
                if (k == XK_space) app_key(KEY_SPACE);
                else if (k == XK_Escape) app_key(KEY_ESC);
                else if (k >= XK_a && k <= XK_z) app_key('A' + (int)(k - XK_a));
                else if (k >= XK_A && k <= XK_Z) app_key('A' + (int)(k - XK_A));
                break;
            }
            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == wm_delete) app_close_request();
                break;
            }
        }

        app_tick();

        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(xfd, &rf);
        struct timeval tv = { 0, 10000 };
        select(xfd + 1, &rf, NULL, NULL, &tv);
    }

    for (int i = 0; i < 2; i++) if (fs[i]) XFreeFontSet(dpy, fs[i]);
    XFreePixmap(dpy, back);
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    free(pix);
    return 0;
}
