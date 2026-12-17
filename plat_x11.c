/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Linux / Unix platform: X11 window, termios serial port
 */
#define _DEFAULT_SOURCE
#include "platform.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/Xft/Xft.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <time.h>
#include <dirent.h>
#include <limits.h>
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

int plat_list_dir(const char *dir, int (*cb)(const char *name, void *ud), void *ud)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (cb(e->d_name, ud)) break;
    }
    closedir(d);
    return 0;
}

/* ================================================================== */
/* serial port list                                                    */
/* ================================================================== */

typedef struct { PlatPort *out; int max, n; const char *dir; int by_id; } PortScan;

static int port_known(const PortScan *ps, const char *dev)
{
    for (int i = 0; i < ps->n; i++) if (!strcmp(ps->out[i].dev, dev)) return 1;
    return 0;
}

static int port_cb(const char *name, void *ud)
{
    PortScan *ps = ud;
    if (ps->n >= ps->max) return 1;
    char path[PATH_MAX], real[PATH_MAX];
    if (!ps->by_id && strncmp(name, "ttyUSB", 6) && strncmp(name, "ttyACM", 6)) return 0;
    snprintf(path, sizeof path, "%s/%s", ps->dir, name);
    if (!realpath(path, real)) return 0;
    const char *dev = strrchr(real, '/');
    dev = dev ? dev + 1 : real;
    if (!ps->by_id && port_known(ps, dev)) return 0;      /* already listed by id */
    if (strlen(path) >= sizeof ps->out[0].path || strlen(dev) >= sizeof ps->out[0].dev) return 0;
    PlatPort *p = &ps->out[ps->n++];
    snprintf(p->path, sizeof p->path, "%.255s", path);
    snprintf(p->label, sizeof p->label, "%.255s", name);
    snprintf(p->dev, sizeof p->dev, "%.63s", dev);
    return 0;
}

static int port_cmp(const void *a, const void *b)
{
    return strcmp(((const PlatPort *)a)->label, ((const PlatPort *)b)->label);
}

/* /dev/serial/by-id first (stable names that survive re-plugging),
 * then any /dev/ttyUSB* or /dev/ttyACM* not covered by them */
int plat_list_ports(PlatPort *out, int max)
{
    PortScan ps = { out, max, 0, "/dev/serial/by-id", 1 };
    plat_list_dir(ps.dir, port_cb, &ps);
    qsort(out, (size_t)ps.n, sizeof *out, port_cmp);
    int nid = ps.n;
    ps.dir = "/dev";
    ps.by_id = 0;
    plat_list_dir(ps.dir, port_cb, &ps);
    qsort(out + nid, (size_t)(ps.n - nid), sizeof *out, port_cmp);
    return ps.n;
}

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
static XIM      xim;
static XIC      xic;
static Pixmap   back;
static GC       gc;
static XFontSet fs[2];
static XFontStruct *fallback_font;
static int      asc[FONT_COUNT] = { 12, 12, 10, 40 };
/* anti-aliased fonts (Xft); the core font sets above are only a fallback */
static XftDraw *xd;
static XftFont *xf[FONT_COUNT];
static XftColor *xcol;
static int     *xcol_ok;
static int      cur_col;
static Visual  *vis;
static Colormap cmap;
static const char **col_names;
static int      ww, wh, depth;
static unsigned long *pix;
static int      npix;

void gfx_color(int idx) { if (idx >= 0 && idx < npix) { XSetForeground(dpy, gc, pix[idx]); cur_col = idx; } }
void gfx_lw(int w)       { XSetLineAttributes(dpy, gc, w, LineSolid, CapButt, JoinMiter); }
void gfx_lw_round(int w) { XSetLineAttributes(dpy, gc, w, LineSolid, CapRound, JoinRound); }
void gfx_dash(void)      { XSetLineAttributes(dpy, gc, 1, LineOnOffDash, CapButt, JoinMiter); }
void gfx_fill_rect(int x, int y, int w, int h) { if (w > 0 && h > 0) XFillRectangle(dpy, back, gc, x, y, w, h); }
void gfx_rect(int x, int y, int w, int h)      { XDrawRectangle(dpy, back, gc, x, y, w, h); }
void gfx_line(int x0, int y0, int x1, int y1)  { XDrawLine(dpy, back, gc, x0, y0, x1, y1); }
void gfx_arc(int x, int y, int w, int h, int a, int e) { XDrawArc(dpy, back, gc, x, y, w, h, a, e); }
void gfx_fill_ellipse(int x, int y, int w, int h) { XFillArc(dpy, back, gc, x, y, w, h, 0, 360 * 64); }

static XFontSet pick(int f) { return (f == FONT_BOLD || f == FONT_LARGE) && fs[1] ? fs[1] : fs[0]; }

static XftColor *xft_color(void)
{
    if (!xcol_ok[cur_col])
        xcol_ok[cur_col] = XftColorAllocName(dpy, vis, cmap, col_names[cur_col], &xcol[cur_col]) ? 1 : -1;
    return xcol_ok[cur_col] > 0 ? &xcol[cur_col] : NULL;
}

void gfx_text(int f, int x, int y, const char *s)
{
    if (f < 0 || f >= FONT_COUNT) f = FONT_NORMAL;
    XftColor *c;
    if (xf[f] && xd && (c = xft_color()) != NULL) {
        XftDrawStringUtf8(xd, c, xf[f], x, y, (const FcChar8 *)s, (int)strlen(s));
        return;
    }
    XFontSet set = pick(f);
    if (set) Xutf8DrawString(dpy, back, set, gc, x, y, s, (int)strlen(s));
    else     XDrawString(dpy, back, gc, x, y, s, (int)strlen(s));
}

int gfx_text_w(int f, const char *s)
{
    if (f < 0 || f >= FONT_COUNT) f = FONT_NORMAL;
    if (xf[f]) {
        XGlyphInfo gi;
        XftTextExtentsUtf8(dpy, xf[f], (const FcChar8 *)s, (int)strlen(s), &gi);
        return gi.xOff;
    }
    XFontSet set = pick(f);
    if (set) return Xutf8TextEscapement(set, s, (int)strlen(s));
    return XTextWidth(fallback_font, s, (int)strlen(s));
}

int gfx_font_ascent(int f) { return (f >= 0 && f < FONT_COUNT) ? asc[f] : asc[0]; }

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

/* UTF-8 -> code points for app_char() */
static void send_text(const char *s, int len)
{
    const unsigned char *p = (const unsigned char *)s, *e = p + len;
    while (p < e) {
        unsigned c = *p++;
        int more = 0;
        if (c >= 0xF0) { c &= 0x07; more = 3; }
        else if (c >= 0xE0) { c &= 0x0F; more = 2; }
        else if (c >= 0xC0) { c &= 0x1F; more = 1; }
        else if (c >= 0x80) continue;                 /* stray continuation byte */
        while (more-- > 0 && p < e && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
        if (c >= 32 && c != 127) app_char(c);
    }
}

static void key_press(XKeyEvent *ke)
{
    char buf[64];
    int len = 0;
    KeySym ks = NoSymbol;
    if (xic) {
        Status st;
        len = Xutf8LookupString(xic, ke, buf, (int)sizeof buf - 1, &ks, &st);
        if (st != XLookupChars && st != XLookupBoth) len = 0;
    } else {
        /* no input method: Latin-1 bytes -> UTF-8 */
        char l1[32];
        int n = XLookupString(ke, l1, (int)sizeof l1, &ks, NULL);
        for (int i = 0; i < n && len < (int)sizeof buf - 3; i++) {
            unsigned char c = (unsigned char)l1[i];
            if (c < 0x80) buf[len++] = (char)c;
            else { buf[len++] = (char)(0xC0 | (c >> 6)); buf[len++] = (char)(0x80 | (c & 0x3F)); }
        }
    }
    if (len < 0) len = 0;
    if (len > 0 && !(ke->state & ControlMask)) send_text(buf, len);

    KeySym k = XLookupKeysym(ke, 0);
    switch (k) {
    case XK_space:        app_key(KEY_SPACE); break;
    case XK_Escape:       app_key(KEY_ESC); break;
    case XK_Return:
    case XK_KP_Enter:     app_key(KEY_ENTER); break;
    case XK_BackSpace:    app_key(KEY_BACKSPACE); break;
    case XK_Tab:          app_key((ke->state & ShiftMask) ? KEY_BACKTAB : KEY_TAB); break;
    case XK_ISO_Left_Tab: app_key(KEY_BACKTAB); break;
    case XK_Left:  case XK_KP_Left:   app_key(KEY_LEFT); break;
    case XK_Right: case XK_KP_Right:  app_key(KEY_RIGHT); break;
    case XK_Up:    case XK_KP_Up:     app_key(KEY_UP); break;
    case XK_Down:  case XK_KP_Down:   app_key(KEY_DOWN); break;
    case XK_Home:  case XK_KP_Home:   app_key(KEY_HOME); break;
    case XK_End:   case XK_KP_End:    app_key(KEY_END); break;
    case XK_Delete: case XK_KP_Delete: app_key(KEY_DELETE); break;
    case XK_Prior: case XK_KP_Prior:  app_key(KEY_PGUP); break;
    case XK_Next:  case XK_KP_Next:   app_key(KEY_PGDN); break;
    default:
        if (k >= XK_a && k <= XK_z) app_key('A' + (int)(k - XK_a));
        else if (k >= XK_A && k <= XK_Z) app_key('A' + (int)(k - XK_A));
    }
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
    asc[2] = asc[0];
    asc[3] = asc[1];

    /* Inter if installed, otherwise whatever sans-serif fontconfig finds */
    static const char *xft_names[FONT_COUNT] = {
        "Inter,DejaVu Sans,sans-serif:pixelsize=14",
        "Inter,DejaVu Sans,sans-serif:pixelsize=15:weight=semibold",
        "Inter,DejaVu Sans,sans-serif:pixelsize=11:weight=semibold",
        "Inter Display,Inter,DejaVu Sans,sans-serif:pixelsize=50:weight=medium" };
    vis = DefaultVisual(dpy, scr);
    cmap = cm;
    col_names = pw->colors;
    xcol = calloc((size_t)npix, sizeof *xcol);
    xcol_ok = calloc((size_t)npix, sizeof *xcol_ok);
    for (int i = 0; i < FONT_COUNT; i++) {
        xf[i] = XftFontOpenName(dpy, scr, xft_names[i]);
        if (xf[i]) asc[i] = xf[i]->ascent;
    }

    ww = pw->width; wh = pw->height;
    win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, ww, wh, 0, pix[pw->bg_color], pix[pw->bg_color]);
    XStoreName(dpy, win, pw->title);
    XSelectInput(dpy, win, ExposureMask | ButtonPressMask | ButtonReleaseMask | KeyPressMask | FocusChangeMask |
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
    xd = XftDrawCreate(dpy, back, vis, cmap);

    /* input method: gives UTF-8 text for typed keys (accents, dead keys) */
    XSetLocaleModifiers("");
    xim = XOpenIM(dpy, NULL, NULL, NULL);
    if (xim) xic = XCreateIC(xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                             XNClientWindow, win, XNFocusWindow, win, (char *)NULL);
    if (xic) XSetICFocus(xic);

    XMapWindow(dpy, win);
    app_resize(ww, wh);
    app_started();

    int xfd = ConnectionNumber(dpy);
    while (!app_should_quit()) {
        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (XFilterEvent(&ev, None)) continue;
            switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0) app_resize(ww, wh);
                break;
            case ConfigureNotify:
                if (ev.xconfigure.width != ww || ev.xconfigure.height != wh) {
                    ww = ev.xconfigure.width; wh = ev.xconfigure.height;
                    XFreePixmap(dpy, back);
                    back = XCreatePixmap(dpy, win, ww, wh, depth);
                    if (xd) XftDrawChange(xd, back);
                    app_resize(ww, wh);
                }
                break;
            case ButtonPress:
                if (ev.xbutton.button == Button1) app_click(ev.xbutton.x, ev.xbutton.y);
                else if (ev.xbutton.button == Button4) app_wheel(ev.xbutton.x, ev.xbutton.y, 1);
                else if (ev.xbutton.button == Button5) app_wheel(ev.xbutton.x, ev.xbutton.y, -1);
                break;
            case ButtonRelease:
                if (ev.xbutton.button == Button1) app_release(ev.xbutton.x, ev.xbutton.y);
                break;
            case FocusIn:
                if (xic) XSetICFocus(xic);
                break;
            case FocusOut:
                if (xic) XUnsetICFocus(xic);
                break;
            case MotionNotify:
                app_motion(ev.xmotion.x, ev.xmotion.y);
                break;
            case LeaveNotify:
                app_leave();
                break;
            case KeyPress:
                key_press(&ev.xkey);
                break;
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

    if (xic) XDestroyIC(xic);
    if (xim) XCloseIM(xim);
    if (xd) XftDrawDestroy(xd);
    for (int i = 0; i < FONT_COUNT; i++) if (xf[i]) XftFontClose(dpy, xf[i]);
    for (int i = 0; i < npix; i++) if (xcol_ok[i] > 0) XftColorFree(dpy, vis, cmap, &xcol[i]);
    free(xcol);
    free(xcol_ok);
    for (int i = 0; i < 2; i++) if (fs[i]) XFreeFontSet(dpy, fs[i]);
    XFreePixmap(dpy, back);
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    free(pix);
    return 0;
}
