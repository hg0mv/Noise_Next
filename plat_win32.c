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
static HFONT    fonts[2];
static int      asc[2] = { 12, 12 };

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
    int len = to_wide(s, buf, 512);
    SelectObject(memdc, fonts[f] ? fonts[f] : fonts[0]);
    TextOutW(memdc, x, y, buf, len);
}

int gfx_text_w(int f, const char *s)
{
    wchar_t buf[512];
    SIZE sz = { 0, 0 };
    int len = to_wide(s, buf, 512);
    SelectObject(memdc, fonts[f] ? fonts[f] : fonts[0]);
    GetTextExtentPoint32W(memdc, buf, len, &sz);
    return (int)sz.cx;
}

int gfx_font_ascent(int f) { return asc[f]; }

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
        app_click(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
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
    case WM_KEYDOWN:
        if (wp == VK_SPACE) app_key(KEY_SPACE);
        else if (wp == VK_ESCAPE) app_key(KEY_ESC);
        else if (wp >= 'A' && wp <= 'Z') app_key((int)wp);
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

static HFONT make_font(int px, int weight)
{
    return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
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

    fonts[0] = make_font(15, FW_NORMAL);
    fonts[1] = make_font(18, FW_BOLD);
    for (int i = 0; i < 2; i++) {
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
    for (int i = 0; i < 2; i++) if (fonts[i]) DeleteObject(fonts[i]);
    for (int i = 0; i < ncols; i++) DeleteObject(brushes[i]);
    DeleteDC(memdc);
    free(cols);
    free(brushes);
    return 0;
}
