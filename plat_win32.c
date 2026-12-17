/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Windows platform: Win32 window with GDI drawing, Win32 COM port
 *
 * Build on Ubuntu with mingw-w64:   make windows
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <windowsx.h>
#include <setupapi.h>
#include <direct.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "platform.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ================================================================== */
/* time, files                                                        */
/* ================================================================== */

const char *plat_default_port = "COM3";

long plat_now_ms(void)
{
    static ULONGLONG t0;
    ULONGLONG t = GetTickCount64();
    if (!t0) t0 = t;
    return (long)(t - t0);            /* relative to program start: no 32-bit overflow */
}

void plat_sleep_ms(int ms) { Sleep((DWORD)ms); }

void plat_config_dir(char *buf, size_t n)
{
    const char *app = getenv("APPDATA");
    snprintf(buf, n, "%s\\%s", app ? app : ".", plat_app_name);
    _mkdir(buf);
}

void plat_docs_dir(char *buf, size_t n)
{
    const char *home = getenv("USERPROFILE");
    if (!home) { snprintf(buf, n, "."); return; }
    snprintf(buf, n, "%s\\Documents", home);
    DWORD a = GetFileAttributesA(buf);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) snprintf(buf, n, "%s", home);
}

int plat_replace_file(const char *tmp, const char *path)
{
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}

const char *plat_config_hint(void)
{
    static char h[200];
    snprintf(h, sizeof h, "%%APPDATA%%\\%s\\%s.conf", plat_app_name, plat_app_name);
    return h;
}

int plat_mkdir(const char *path)
{
    if (_mkdir(path) == 0) return 0;
    DWORD a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? 0 : -1;
}

int plat_list_dir(const char *dir, int (*cb)(const char *name, void *ud), void *ud)
{
    char pat[MAX_PATH + 4];
    WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        if (cb(fd.cFileName, ud)) break;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 0;
}

/* ================================================================== */
/* serial port list (SetupAPI, "Ports (COM & LPT)" class)              */
/* ================================================================== */

static const GUID guid_ports = { 0x4D36E978, 0xE325, 0x11CE, { 0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18 } };

static int com_number(const char *s) { return (!strncmp(s, "COM", 3)) ? atoi(s + 3) : 9999; }

static int port_cmp(const void *a, const void *b)
{
    return com_number(((const PlatPort *)a)->dev) - com_number(((const PlatPort *)b)->dev);
}

static void wide_to_utf8(const wchar_t *w, char *buf, int n)
{
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, n, NULL, NULL) <= 0) buf[0] = 0;
}

int plat_list_ports(PlatPort *out, int max)
{
    int n = 0;
    HDEVINFO di = SetupDiGetClassDevsW(&guid_ports, NULL, NULL, DIGCF_PRESENT);
    if (di == INVALID_HANDLE_VALUE) return 0;
    SP_DEVINFO_DATA dd;
    dd.cbSize = sizeof dd;
    for (DWORD i = 0; n < max && SetupDiEnumDeviceInfo(di, i, &dd); i++) {
        wchar_t wname[64] = L"", wfriendly[256] = L"";
        HKEY k = SetupDiOpenDevRegKey(di, &dd, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (k == INVALID_HANDLE_VALUE) continue;
        DWORD type = 0, sz = sizeof wname - sizeof(wchar_t);
        LONG r = RegQueryValueExW(k, L"PortName", NULL, &type, (BYTE *)wname, &sz);
        RegCloseKey(k);
        if (r != ERROR_SUCCESS || type != REG_SZ) continue;
        wname[63] = 0;
        char name[64];
        wide_to_utf8(wname, name, sizeof name);
        if (strncmp(name, "COM", 3)) continue;              /* skip LPT ports */
        if (!SetupDiGetDeviceRegistryPropertyW(di, &dd, SPDRP_FRIENDLYNAME, NULL, (BYTE *)wfriendly,
                                               sizeof wfriendly - sizeof(wchar_t), NULL))
            wfriendly[0] = 0;
        wfriendly[255] = 0;
        PlatPort *p = &out[n++];
        snprintf(p->path, sizeof p->path, "%s", name);
        snprintf(p->dev, sizeof p->dev, "%s", name);
        wide_to_utf8(wfriendly, p->label, sizeof p->label);
        if (!p->label[0]) snprintf(p->label, sizeof p->label, "%s", name);
    }
    SetupDiDestroyDeviceInfoList(di);
    qsort(out, (size_t)n, sizeof *out, port_cmp);
    return n;
}

/* ================================================================== */
/* serial port                                                         */
/* ================================================================== */

static HANDLE ser_h = INVALID_HANDLE_VALUE;

static void last_error(char *err, size_t n)
{
    DWORD e = GetLastError();
    if (!FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                        NULL, e, 0, err, (DWORD)n, NULL))
        snprintf(err, n, "error %lu", (unsigned long)e);
    size_t l = strlen(err);
    while (l > 0 && (err[l-1] == '\r' || err[l-1] == '\n' || err[l-1] == ' ' || err[l-1] == '.')) err[--l] = 0;
}

int ser_open(const char *port, int baud, char *err, size_t n)
{
    char path[300];
    if (ser_h != INVALID_HANDLE_VALUE) return 0;
    /* "\\.\COMn" kell COM10 fölött, de minden porttal működik */
    if (!strncmp(port, "\\\\.\\", 4)) snprintf(path, sizeof path, "%s", port);
    else snprintf(path, sizeof path, "\\\\.\\%s", port);

    ser_h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (ser_h == INVALID_HANDLE_VALUE) { last_error(err, n); return -1; }

    DCB d;
    memset(&d, 0, sizeof d);
    d.DCBlength = sizeof d;
    if (!GetCommState(ser_h, &d)) goto fail;
    d.BaudRate = (DWORD)baud;
    d.ByteSize = 8;
    d.Parity = NOPARITY;
    d.StopBits = TWOSTOPBITS;          /* mint Linuxon: 8N2 küldés */
    d.fBinary = TRUE;
    d.fParity = FALSE;
    d.fOutxCtsFlow = FALSE;
    d.fOutxDsrFlow = FALSE;
    d.fDtrControl = DTR_CONTROL_ENABLE;
    d.fRtsControl = RTS_CONTROL_ENABLE;
    d.fDsrSensitivity = FALSE;
    d.fOutX = FALSE;
    d.fInX = FALSE;
    d.fNull = FALSE;
    d.fAbortOnError = FALSE;
    if (!SetCommState(ser_h, &d)) goto fail;

    COMMTIMEOUTS to;
    memset(&to, 0, sizeof to);
    to.ReadIntervalTimeout = MAXDWORD;     /* ReadFile azonnal visszatér */
    to.ReadTotalTimeoutMultiplier = 0;
    to.ReadTotalTimeoutConstant = 0;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant = 500;
    if (!SetCommTimeouts(ser_h, &to)) goto fail;
    PurgeComm(ser_h, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return 0;
fail:
    last_error(err, n);
    CloseHandle(ser_h);
    ser_h = INVALID_HANDLE_VALUE;
    return -1;
}

int  ser_is_open(void) { return ser_h != INVALID_HANDLE_VALUE; }

void ser_close(void)
{
    if (ser_h != INVALID_HANDLE_VALUE) { CloseHandle(ser_h); ser_h = INVALID_HANDLE_VALUE; }
}

void ser_flush_input(void) { if (ser_h != INVALID_HANDLE_VALUE) PurgeComm(ser_h, PURGE_RXCLEAR); }

int ser_write(const char *s)
{
    DWORD len = (DWORD)strlen(s), w = 0;
    if (!WriteFile(ser_h, s, len, &w, NULL) || w != len) return -1;
    FlushFileBuffers(ser_h);
    return 0;
}

int ser_read_resp(char *buf, size_t n, int timeout_ms)
{
    size_t len = 0;
    long deadline = plat_now_ms() + timeout_ms;
    while (plat_now_ms() < deadline) {
        char c;
        DWORD r = 0;
        if (ReadFile(ser_h, &c, 1, &r, NULL) && r == 1) {
            if (len < n - 1) buf[len++] = c;
            if (c == ';') { buf[len] = 0; return (int)len; }
        } else {
            Sleep(1);
        }
    }
    buf[len] = 0;
    return -1;
}

void ser_write_emergency(const char *s)
{
    if (ser_h != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(ser_h, s, (DWORD)strlen(s), &w, NULL);
    }
}

/* ================================================================== */
/* drawing (GDI into a memory bitmap)                                 */
/* ================================================================== */

static HWND     hwnd;
static HDC      memdc;
static HBITMAP  membmp;
static HGDIOBJ  oldbmp;
static int      ww, wh, min_w, min_h;
static COLORREF *cols;
static HBRUSH   *brushes;
static int      ncols, cur_col;
static int      pen_w = 1, pen_style;    /* 0 = flat, 1 = round, 2 = dash */
static int      pen_dirty = 1;
static HPEN     cur_pen;
static HFONT    fonts[FONT_COUNT];
static int      asc[FONT_COUNT] = { 12, 12, 10, 40 };

static COLORREF parse_color(const char *s)
{
    unsigned r = 255, g = 255, b = 255;
    if (s && s[0] == '#' && strlen(s) >= 7) sscanf(s + 1, "%2x%2x%2x", &r, &g, &b);
    return RGB(r, g, b);
}

static void ensure_pen(void)
{
    if (!pen_dirty) return;
    HPEN np;
    if (pen_style == 2) {
        np = CreatePen(PS_DASH, 1, cols[cur_col]);
    } else {
        LOGBRUSH lb;
        lb.lbStyle = BS_SOLID;
        lb.lbColor = cols[cur_col];
        lb.lbHatch = 0;
        DWORD style = PS_GEOMETRIC | PS_SOLID |
                      (pen_style == 1 ? (PS_ENDCAP_ROUND | PS_JOIN_ROUND) : (PS_ENDCAP_FLAT | PS_JOIN_MITER));
        np = ExtCreatePen(style, (DWORD)pen_w, &lb, 0, NULL);
    }
    SelectObject(memdc, np);
    if (cur_pen) DeleteObject(cur_pen);
    cur_pen = np;
    pen_dirty = 0;
}

void gfx_color(int idx)
{
    if (idx < 0 || idx >= ncols) return;
    if (idx != cur_col) { cur_col = idx; pen_dirty = 1; }
    SetTextColor(memdc, cols[idx]);
}

void gfx_lw(int w)       { pen_w = w < 1 ? 1 : w; pen_style = 0; pen_dirty = 1; }
void gfx_lw_round(int w) { pen_w = w < 1 ? 1 : w; pen_style = 1; pen_dirty = 1; }
void gfx_dash(void)      { pen_w = 1; pen_style = 2; pen_dirty = 1; }

void gfx_fill_rect(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    RECT r = { x, y, x + w, y + h };
    FillRect(memdc, &r, brushes[cur_col]);
}

void gfx_rect(int x, int y, int w, int h)
{
    RECT r = { x, y, x + w + 1, y + h + 1 };   /* X11: a keret w+1 x h+1 pixel */
    FrameRect(memdc, &r, brushes[cur_col]);
}

void gfx_line(int x0, int y0, int x1, int y1)
{
    ensure_pen();
    MoveToEx(memdc, x0, y0, NULL);
    LineTo(memdc, x1, y1);
    if (pen_w == 1 && pen_style != 2) SetPixelV(memdc, x1, y1, cols[cur_col]);  /* GDI kihagyja a végpontot */
}

void gfx_arc(int x, int y, int w, int h, int a64, int e64)
{
    if (e64 == 0) return;
    if (e64 < 0) { a64 += e64; e64 = -e64; }
    double a0 = a64 / 64.0 * M_PI / 180.0, a1 = (a64 + e64) / 64.0 * M_PI / 180.0;
    double cx = x + w / 2.0, cy = y + h / 2.0;
    int xs = (int)lround(cx + 1000.0 * cos(a0)), ys = (int)lround(cy - 1000.0 * sin(a0));
    int xe = (int)lround(cx + 1000.0 * cos(a1)), ye = (int)lround(cy - 1000.0 * sin(a1));
    ensure_pen();
    SetArcDirection(memdc, AD_COUNTERCLOCKWISE);
    Arc(memdc, x, y, x + w, y + h, xs, ys, xe, ye);
}

void gfx_fill_ellipse(int x, int y, int w, int h)
{
    HGDIOBJ ob = SelectObject(memdc, brushes[cur_col]);
    HGDIOBJ op = SelectObject(memdc, GetStockObject(NULL_PEN));
    Ellipse(memdc, x, y, x + w + 1, y + h + 1);
    SelectObject(memdc, op);
    SelectObject(memdc, ob);
}

static int to_wide(const char *s, wchar_t *buf, int n)
{
    int k = MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, n);
    if (k <= 0) { buf[0] = 0; return 0; }
    return k - 1;    /* a lezáró nulla nélkül */
}

void gfx_text(int f, int x, int y, const char *s)
{
    wchar_t buf[512];
    if (f < 0 || f >= FONT_COUNT) f = FONT_NORMAL;
    int len = to_wide(s, buf, 512);
    SelectObject(memdc, fonts[f] ? fonts[f] : fonts[0]);
    TextOutW(memdc, x, y, buf, len);
}

int gfx_text_w(int f, const char *s)
{
    wchar_t buf[512];
    SIZE sz = { 0, 0 };
    if (f < 0 || f >= FONT_COUNT) f = FONT_NORMAL;
    int len = to_wide(s, buf, 512);
    SelectObject(memdc, fonts[f] ? fonts[f] : fonts[0]);
    GetTextExtentPoint32W(memdc, buf, len, &sz);
    return (int)sz.cx;
}

int gfx_font_ascent(int f) { return (f >= 0 && f < FONT_COUNT) ? asc[f] : asc[0]; }

void gfx_present(void)
{
    HDC dc = GetDC(hwnd);
    BitBlt(dc, 0, 0, ww, wh, memdc, 0, 0, SRCCOPY);
    ReleaseDC(hwnd, dc);
}

/* ================================================================== */
/* window + main loop                                                  */
/* ================================================================== */

static void resize_backbuffer(int w, int h)
{
    if (!memdc || w <= 0 || h <= 0) return;
    HDC dc = GetDC(hwnd);
    HBITMAP nb = CreateCompatibleBitmap(dc, w, h);
    ReleaseDC(hwnd, dc);
    HGDIOBJ prevbmp = SelectObject(memdc, nb);
    if (membmp) DeleteObject(membmp);
    else oldbmp = prevbmp;
    membmp = nb;
    ww = w; wh = h;
}

static void window_size_for_client(int cw, int ch, int *w, int *h)
{
    RECT r = { 0, 0, cw, ch };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}

/* WM_CHAR (UTF-16, surrogate pairs arrive as two messages) -> app_char() */
static void char_message(WPARAM wp)
{
    static unsigned hi;
    unsigned c = (unsigned)wp;
    if (c >= 0xD800 && c < 0xDC00) { hi = c; return; }
    if (c >= 0xDC00 && c < 0xE000) {
        if (!hi) return;
        c = 0x10000 + ((hi - 0xD800) << 10) + (c - 0xDC00);
    }
    hi = 0;
    if (GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0) return;   /* Ctrl+key, not AltGr */
    if (c >= 32 && c != 127) app_char(c);
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static int tracking;
    switch (msg) {
    case WM_SIZE: {
        int w = LOWORD(lp), hh = HIWORD(lp);
        if (w > 0 && hh > 0 && memdc) { resize_backbuffer(w, hh); app_resize(w, hh); }
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (memdc) BitBlt(dc, 0, 0, ww, wh, memdc, 0, 0, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN:
        SetCapture(h);
        app_click(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        app_release(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_MOUSEWHEEL: {
        static int acc;
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(h, &p);
        acc += GET_WHEEL_DELTA_WPARAM(wp);
        while (acc >= WHEEL_DELTA)  { app_wheel(p.x, p.y, 1);  acc -= WHEEL_DELTA; }
        while (acc <= -WHEEL_DELTA) { app_wheel(p.x, p.y, -1); acc += WHEEL_DELTA; }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (!tracking) {
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof tme;
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = h;
            tme.dwHoverTime = 0;
            TrackMouseEvent(&tme);
            tracking = 1;
        }
        app_motion(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_MOUSELEAVE:
        tracking = 0;
        app_leave();
        return 0;
    case WM_KEYDOWN: {
        /* TranslateMessage has already queued the WM_CHAR of this key:
         * deliver the text first, then the key (same order as on X11) */
        MSG cm;
        while (PeekMessageW(&cm, h, WM_CHAR, WM_CHAR, PM_REMOVE)) char_message(cm.wParam);
        int shift = GetKeyState(VK_SHIFT) < 0;
        switch (wp) {
        case VK_SPACE:  app_key(KEY_SPACE); break;
        case VK_ESCAPE: app_key(KEY_ESC); break;
        case VK_RETURN: app_key(KEY_ENTER); break;
        case VK_BACK:   app_key(KEY_BACKSPACE); break;
        case VK_TAB:    app_key(shift ? KEY_BACKTAB : KEY_TAB); break;
        case VK_LEFT:   app_key(KEY_LEFT); break;
        case VK_RIGHT:  app_key(KEY_RIGHT); break;
        case VK_UP:     app_key(KEY_UP); break;
        case VK_DOWN:   app_key(KEY_DOWN); break;
        case VK_HOME:   app_key(KEY_HOME); break;
        case VK_END:    app_key(KEY_END); break;
        case VK_DELETE: app_key(KEY_DELETE); break;
        case VK_PRIOR:  app_key(KEY_PGUP); break;
        case VK_NEXT:   app_key(KEY_PGDN); break;
        default:
            if (wp >= 'A' && wp <= 'Z') app_key((int)wp);
        }
        return 0;
    }
    case WM_CHAR:
        char_message(wp);
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        int w, hh;
        window_size_for_client(min_w, min_h, &w, &hh);
        mm->ptMinTrackSize.x = w;
        mm->ptMinTrackSize.y = hh;
        return 0;
    }
    case WM_CLOSE:
        app_close_request();          /* a főciklus áll le, előtte TX ki + visszaállítás */
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void make_dpi_aware(void)
{
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (!u) return;
    typedef BOOL (WINAPI *SetAwareFn)(void);
    SetAwareFn fn = (SetAwareFn)(void *)GetProcAddress(u, "SetProcessDPIAware");
    if (fn) fn();
}

static HFONT make_font(int px, int weight, const wchar_t *face)
{
    return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_SWISS, face);
}

int plat_run(const PlatWindow *pw)
{
    HINSTANCE inst = GetModuleHandleW(NULL);
    make_dpi_aware();

    ncols = pw->ncolors;
    cols = calloc((size_t)ncols, sizeof *cols);
    brushes = calloc((size_t)ncols, sizeof *brushes);
    for (int i = 0; i < ncols; i++) {
        cols[i] = parse_color(pw->colors[i]);
        brushes[i] = CreateSolidBrush(cols[i]);
    }
    min_w = pw->min_width;
    min_h = pw->min_height;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"NextAppWindow";
    if (!RegisterClassExW(&wc)) return 1;

    wchar_t title[200];
    to_wide(pw->title, title, 200);
    int w, h;
    window_size_for_client(pw->width, pw->height, &w, &h);
    hwnd = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW,
                           CW_USEDEFAULT, CW_USEDEFAULT, w, h, NULL, NULL, inst, NULL);
    if (!hwnd) return 1;

    HDC dc = GetDC(hwnd);
    memdc = CreateCompatibleDC(dc);
    ReleaseDC(hwnd, dc);
    SetBkMode(memdc, TRANSPARENT);
    SetTextAlign(memdc, TA_BASELINE | TA_LEFT);

    fonts[FONT_NORMAL] = make_font(15, FW_NORMAL, L"Segoe UI");
    fonts[FONT_BOLD]   = make_font(16, FW_SEMIBOLD, L"Segoe UI");
    fonts[FONT_SMALL]  = make_font(12, FW_SEMIBOLD, L"Segoe UI");
    fonts[FONT_LARGE]  = make_font(54, FW_NORMAL, L"Bahnschrift");   /* Windows 10+, DIN-like digits */
    for (int i = 0; i < FONT_COUNT; i++) {
        TEXTMETRICW tm;
        SelectObject(memdc, fonts[i]);
        if (GetTextMetricsW(memdc, &tm)) asc[i] = (int)tm.tmAscent;
    }

    RECT cr;
    GetClientRect(hwnd, &cr);
    resize_backbuffer(cr.right - cr.left, cr.bottom - cr.top);
    app_resize(ww, wh);
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    app_started();

    while (!app_should_quit()) {
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { app_close_request(); break; }
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        app_tick();
        MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
    }

    DestroyWindow(hwnd);
    if (cur_pen) { SelectObject(memdc, GetStockObject(BLACK_PEN)); DeleteObject(cur_pen); }
    if (oldbmp) SelectObject(memdc, oldbmp);
    if (membmp) DeleteObject(membmp);
    for (int i = 0; i < FONT_COUNT; i++) if (fonts[i]) DeleteObject(fonts[i]);
    for (int i = 0; i < ncols; i++) DeleteObject(brushes[i]);
    DeleteDC(memdc);
    free(cols);
    free(brushes);
    return 0;
}
