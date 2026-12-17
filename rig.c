/* SPDX-License-Identifier: GPL-3.0-or-later */
/* rig.c - radio control through Hamlib rigctld (taken over from SSTV Next,
 * without the PTT parts: Noise Next only receives) */
#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <pthread.h>
#include <time.h>
#define MSG_NOSIGNAL 0
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#include "rig.h"

#define RIG_INT_PORT 14534          /* own rigctld; SSTV Next uses 14533, DigiPan 14532: all can run */

int  rig_cfg_mode = RIGC_OWN, rig_cfg_model = 1036, rig_cfg_baud = 38400, rig_cfg_dtr = 0, rig_cfg_rts = 0;
char rig_cfg_port[256] = "", rig_cfg_server[80] = "", rig_cfg_name[80] = "Yaesu FT-891";
volatile int rig_enabled = 0;
char rig_status[200] = "";
int  rig_lang = 1;
#define L(hu, en) (rig_lang ? (en) : (hu))
RigModel *rig_models = NULL;
int  rig_nmodels = 0;
/* 0 = "Default": no -s, Hamlib uses the model's own rate */
const int rig_bauds[RIG_NBAUDS] = { 0, 4800, 9600, 19200, 38400, 57600, 115200 };

static char rig_host[64] = "127.0.0.1";
static int rig_port = 4532, rig_fd = -1, rig_models_loaded = 0;
#ifndef _WIN32
static pid_t rigd_pid = -1;
#endif
static pthread_mutex_t rig_mutex = PTHREAD_MUTEX_INITIALIZER;

#ifdef _WIN32
static void hamlib_exe(const char *name, const char *env, char *out, size_t n);
static char *run_capture(const char *cmdline);
#endif
static void msleep_ms(int ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }

#ifdef _WIN32
static void rig_close_nl(void) { if (rig_fd >= 0) { closesocket((SOCKET)rig_fd); rig_fd = -1; } }
#else
static void rig_close_nl(void) { if (rig_fd >= 0) { close(rig_fd); rig_fd = -1; } }
#endif
static void rig_close(void) { pthread_mutex_lock(&rig_mutex); rig_close_nl(); pthread_mutex_unlock(&rig_mutex); }

#ifdef _WIN32
static int rig_connect_to(const char *host, int port)
{
    static int wsa;
    if (!wsa) { WSADATA w; if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1; wsa = 1; }
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((u_short)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) return -1;
    SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) return -1;
    u_long nb = 1; ioctlsocket(fd, FIONBIO, &nb);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) == SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) { closesocket(fd); return -1; }
        fd_set wr, ex; FD_ZERO(&wr); FD_ZERO(&ex); FD_SET(fd, &wr); FD_SET(fd, &ex);
        struct timeval tv = { 0, 800000 };
        if (select(0, NULL, &wr, &ex, &tv) <= 0 || FD_ISSET(fd, &ex)) { closesocket(fd); return -1; }
    }
    nb = 0; ioctlsocket(fd, FIONBIO, &nb);
    DWORD to = 1500;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof to);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&to, sizeof to);
    return (int)fd;
}
#else
static int rig_connect_to(const char *host, int port)
{
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        if (errno != EINPROGRESS) { close(fd); return -1; }
        struct pollfd pf; pf.fd = fd; pf.events = POLLOUT; pf.revents = 0;
        if (poll(&pf, 1, 800) <= 0) { close(fd); return -1; }
        int err = 0; socklen_t l = sizeof err;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l);
        if (err) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv; tv.tv_sec = 1; tv.tv_usec = 500000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return fd;
}
#endif

static int rig_connect(void) { return rig_connect_to(rig_host, rig_port); }

/* One request/reply on the rigctld socket; one reconnect attempt. Caller holds rig_mutex.
   A reply ends with a newline; "m" answers in two lines (mode, passband). */
static int rig_xfer(const char *cmd, char *buf, size_t bsz, int lines)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (rig_fd < 0) rig_fd = rig_connect();
        if (rig_fd < 0) continue;
        if (send(rig_fd, cmd, (int)strlen(cmd), MSG_NOSIGNAL) < 0) { rig_close_nl(); continue; }
        int n = 0, nl = 0, k;
        while (n < (int)bsz - 1 && (k = (int)recv(rig_fd, buf + n, (int)bsz - 1 - n, 0)) > 0) {
            for (int i = n; i < n + k; i++) if (buf[i] == '\n') nl++;
            n += k; buf[n] = 0;
            if (nl >= lines || !strncmp(buf, "RPRT", 4)) break;
        }
        if (n <= 0) { rig_close_nl(); continue; }
        buf[n] = 0;
        return n;
    }
    return -1;
}

int rig_cmd(const char *cmd)
{
    char buf[128];
    if (!rig_enabled) return -1;
    pthread_mutex_lock(&rig_mutex);
    int n = rig_xfer(cmd, buf, sizeof buf, 1);
    pthread_mutex_unlock(&rig_mutex);
    if (n < 0) return -1;
    return strstr(buf, "RPRT 0") ? 0 : -2;
}

int rig_query(const char *cmd, char *out, size_t on)
{
    if (!rig_enabled) return -1;
    int lines = cmd[0] == 'm' ? 2 : 1;
    pthread_mutex_lock(&rig_mutex);
    int n = rig_xfer(cmd, out, on, lines);
    pthread_mutex_unlock(&rig_mutex);
    if (n <= 0) return -1;
    return strncmp(out, "RPRT", 4) ? 0 : -2;
}

/* host:port of the running rigctld: rig_cfg_server, or the usual local port */
int rig_server(char *host, size_t hn)
{
    int def = 4532, port = def;
    char h[80]; snprintf(h, sizeof h, "%s", rig_cfg_server[0] ? rig_cfg_server : "127.0.0.1");
    char *c = strrchr(h, ':');
    if (c) { port = atoi(c + 1); *c = 0; if (port <= 0 || port > 65535) port = def; }
    if (!h[0]) snprintf(h, sizeof h, "127.0.0.1");
    if (!strcmp(h, "localhost")) snprintf(h, sizeof h, "127.0.0.1");
    snprintf(host, hn, "%s", h);
    return port;
}

/* something listening on 127.0.0.1:port (a rigctld the user runs) */
int rig_probe(int port)
{
    int fd = rig_connect_to("127.0.0.1", port);
    if (fd < 0) return 0;
#ifdef _WIN32
    closesocket((SOCKET)fd);
#else
    close(fd);
#endif
    return 1;
}

int rig_get_freq(double *hz)
{
    char b[128];
    if (rig_query("f\n", b, sizeof b) != 0) return -1;
    double f = atof(b);
    if (f < 1e5) return -1;
    *hz = f;
    return 0;
}

int rig_get_level(const char *name, double *v)
{
    char cmd[48], b[128];
    snprintf(cmd, sizeof cmd, "l %.40s\n", name);
    int r = rig_query(cmd, b, sizeof b);
    if (r == -1) return -1;
    if (r) return -2;
    char *e; double d = strtod(b, &e);
    if (e == b) return -2;
    *v = d;
    return 0;
}

static void trim_copy(char *dst, size_t n, const char *s, size_t len)
{
    while (len > 0 && (*s == ' ')) { s++; len--; }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\r' || s[len - 1] == '\n')) len--;
    if (len >= n) len = n - 1;
    memcpy(dst, s, len); dst[len] = 0;
}

/* Parse the output of "rigctl -l": fixed columns id(6) 2sp mfg(23) model(24) ... */
void rig_load_models(void)
{
    if (rig_models_loaded) return;
    rig_models_loaded = 1;
#ifdef _WIN32
    char exe[MAX_PATH + 32]; hamlib_exe("rigctl", "NOISENEXT_RIGCTL", exe, sizeof exe);
    char cmd[MAX_PATH + 64]; snprintf(cmd, sizeof cmd, "\"%s\" -l", exe);
    char *out = run_capture(cmd);
    if (!out) return;
    char *save = NULL;
#else
    const char *exe = getenv("NOISENEXT_RIGCTL"); if (!exe) exe = "rigctl";
    char cmd[300]; snprintf(cmd, sizeof cmd, "%s -l 2>/dev/null", exe);
    FILE *p = popen(cmd, "r"); if (!p) return;
#endif
    int cap = 0; char l[512];
#ifdef _WIN32
    for (char *ln = strtok_r(out, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        snprintf(l, sizeof l, "%s", ln);
#else
    while (fgets(l, sizeof l, p)) {
#endif
        int id = atoi(l); size_t L = strlen(l);
        if (id <= 0 || L < 32 || l[6] != ' ') continue;
        char mfg[32], mod[40];
        trim_copy(mfg, sizeof mfg, l + 8, 23);
        trim_copy(mod, sizeof mod, l + 31, L - 31 > 24 ? 24 : L - 31);
        if (rig_nmodels == cap) {
            cap = cap ? cap * 2 : 512;
            RigModel *nm = realloc(rig_models, (size_t)cap * sizeof *nm);
            if (!nm) break;
            rig_models = nm;
        }
        rig_models[rig_nmodels].id = id;
        snprintf(rig_models[rig_nmodels].name, sizeof rig_models[0].name, "%s %s", mfg, mod);
        rig_nmodels++;
    }
#ifdef _WIN32
    free(out);
#else
    pclose(p);
#endif
}

/* rigctld -C for the lines kept high ("dtr_state=ON,rts_state=ON"), e.g. a CAT
   interface powered from DTR */
static void force_conf(char *o, size_t n)
{
    o[0] = 0;
    if (rig_cfg_dtr) snprintf(o, n, "dtr_state=ON");
    if (rig_cfg_rts) snprintf(o + strlen(o), n - strlen(o), "%srts_state=ON", o[0] ? "," : "");
}

#ifdef _WIN32
static HANDLE rigd_proc, rigd_job;

/* Hamlib program: env override, else hamlib\ next to our exe, else the PATH */
static void hamlib_exe(const char *name, const char *env, char *out, size_t n)
{
    const char *e = getenv(env);
    if (e && *e) { snprintf(out, n, "%s", e); return; }
    char me[MAX_PATH];
    DWORD l = GetModuleFileNameA(NULL, me, sizeof me);
    if (l > 0 && l < sizeof me) {
        char *sl = strrchr(me, '\\'); if (sl) *sl = 0;
        snprintf(out, n, "%s\\hamlib\\%s.exe", me, name);
        if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES) return;
    }
    snprintf(out, n, "%s.exe", name);
}

/* runs a console program without a window and returns its output (malloc'd) */
static char *run_capture(const char *cmdline)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return NULL;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = NULL;
    PROCESS_INFORMATION pi;
    char cl[1024]; snprintf(cl, sizeof cl, "%s", cmdline);
    if (!CreateProcessA(NULL, cl, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) { CloseHandle(rd); CloseHandle(wr); return NULL; }
    CloseHandle(wr);
    size_t cap = 65536, n = 0; char *buf = malloc(cap);
    DWORD got;
    while (buf && ReadFile(rd, buf + n, (DWORD)(cap - n - 1), &got, NULL) && got > 0) {
        n += got;
        if (cap - n < 4096) { char *nb = realloc(buf, cap * 2); if (!nb) break; buf = nb; cap *= 2; }
    }
    if (buf) buf[n] = 0;
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, 3000);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return buf;
}

static void rigd_stop(void)
{
    rig_close();
    if (rigd_proc) {
        TerminateProcess(rigd_proc, 0);
        WaitForSingleObject(rigd_proc, 1500);
        CloseHandle(rigd_proc);
        rigd_proc = NULL;
    }
}

static int rigd_start(void)
{
    char exe[MAX_PATH + 32]; hamlib_exe("rigctld", "NOISENEXT_RIGCTLD", exe, sizeof exe);
    /* COM10 and above need the \\.\ prefix */
    char port[300];
    if (!_strnicmp(rig_cfg_port, "COM", 3) && atoi(rig_cfg_port + 3) >= 10) snprintf(port, sizeof port, "\\\\.\\%s", rig_cfg_port);
    else snprintf(port, sizeof port, "%s", rig_cfg_port);
    char cl[1024];
    char sp[24] = ""; if (rig_cfg_baud > 0) snprintf(sp, sizeof sp, " -s %d", rig_cfg_baud);
    char fc[64] = ""; force_conf(fc, sizeof fc);
    char fca[80] = ""; if (fc[0]) snprintf(fca, sizeof fca, " -C %s", fc);
    snprintf(cl, sizeof cl, "\"%s\" -m %d -r %s%s%s -t %d -T 127.0.0.1", exe, rig_cfg_model, port, sp, fca, RIG_INT_PORT);
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { snprintf(rig_status, sizeof rig_status, L("Hamlib: nem hozható létre cső", "Hamlib: cannot create pipe")); return -1; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdError = wr; si.hStdOutput = NULL; si.hStdInput = NULL;
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, cl, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        snprintf(rig_status, sizeof rig_status, L("Hamlib: a rigctld.exe nem található - a hamlib mappában a helye", "Hamlib: rigctld.exe not found - it belongs in the hamlib folder"));
        return -1;
    }
    /* the job kills rigctld when we exit, even after a crash: never a stray rigctld keeping the port */
    if (!rigd_job) {
        rigd_job = CreateJobObjectA(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li; memset(&li, 0, sizeof li);
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (rigd_job) SetInformationJobObject(rigd_job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    if (rigd_job) AssignProcessToJobObject(rigd_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(wr);
    rigd_proc = pi.hProcess;
    int fd = -1;
    for (int i = 0; i < 60; i++) {
        if (WaitForSingleObject(rigd_proc, 0) == WAIT_OBJECT_0) {
            char e[200] = ""; DWORD avail = 0, got = 0;
            if (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail) { ReadFile(rd, e, sizeof e - 1, &got, NULL); e[got] = 0; }
            for (char *q2 = e; *q2; q2++) if (*q2 == '\n' || *q2 == '\r') { *q2 = 0; break; }
            snprintf(rig_status, sizeof rig_status, L("Hamlib: a rigctld leállt: %.110s", "Hamlib: rigctld failed: %.110s"), e[0] ? e : L("ellenőrizd a portot, modellt, sebességet", "check port/model/baud"));
            CloseHandle(rigd_proc); rigd_proc = NULL; CloseHandle(rd);
            return -1;
        }
        fd = rig_connect();
        if (fd >= 0) break;
        msleep_ms(100);
    }
    CloseHandle(rd);
    if (fd < 0) { rigd_stop(); snprintf(rig_status, sizeof rig_status, L("Hamlib: a rigctld nem indult el", "Hamlib: rigctld did not start listening")); return -1; }
    pthread_mutex_lock(&rig_mutex); rig_close_nl(); rig_fd = fd; pthread_mutex_unlock(&rig_mutex);
    return 0;
}
#else
static void rigd_stop(void)
{
    rig_close();
    if (rigd_pid > 0) {
        kill(rigd_pid, SIGTERM);
        int done = 0;
        for (int i = 0; i < 30 && !done; i++) { if (waitpid(rigd_pid, NULL, WNOHANG) == rigd_pid) done = 1; else msleep_ms(50); }
        if (!done) { kill(rigd_pid, SIGKILL); waitpid(rigd_pid, NULL, 0); }
        rigd_pid = -1;
    }
}

/* Start rigctld as a child and wait until it listens. 0 = ok, else message in rig_status. */
static int rigd_start(void)
{
    const char *exe = getenv("NOISENEXT_RIGCTLD"); if (!exe) exe = "rigctld";
    char m[16], b[16], t[16];
    snprintf(m, sizeof m, "%d", rig_cfg_model); snprintf(b, sizeof b, "%d", rig_cfg_baud); snprintf(t, sizeof t, "%d", RIG_INT_PORT);
    char fc[64] = ""; force_conf(fc, sizeof fc);
    int ep[2]; if (pipe(ep) != 0) { snprintf(rig_status, sizeof rig_status, L("Hamlib: nem hozható létre cső", "Hamlib: cannot create pipe")); return -1; }
    pid_t pid = fork();
    if (pid < 0) { close(ep[0]); close(ep[1]); snprintf(rig_status, sizeof rig_status, L("Hamlib: a fork nem sikerült", "Hamlib: fork failed")); return -1; }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);              /* die with us, never leave a stray rigctld */
        if (getppid() == 1) _exit(1);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); }
        dup2(ep[1], 2); close(ep[0]); close(ep[1]);
        const char *av[16]; int ac = 0;
        av[ac++] = exe; av[ac++] = "-m"; av[ac++] = m; av[ac++] = "-r"; av[ac++] = rig_cfg_port;
        if (rig_cfg_baud > 0) { av[ac++] = "-s"; av[ac++] = b; }
        if (fc[0]) { av[ac++] = "-C"; av[ac++] = fc; }
        av[ac++] = "-t"; av[ac++] = t; av[ac++] = "-T"; av[ac++] = "127.0.0.1"; av[ac] = NULL;
        execvp(exe, (char *const *)av);
        dprintf(2, "cannot run %s", exe); _exit(127);
    }
    close(ep[1]); fcntl(ep[0], F_SETFL, fcntl(ep[0], F_GETFL, 0) | O_NONBLOCK);
    rigd_pid = pid;
    int fd = -1;
    for (int i = 0; i < 60; i++) {
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) {
            rigd_pid = -1;
            char e[200] = "";
            ssize_t n = read(ep[0], e, sizeof e - 1); if (n < 0) n = 0; e[n] = 0;
            for (char *q = e; *q; q++) if (*q == '\n' || *q == '\r') { *q = 0; break; }
            if (WIFEXITED(st) && WEXITSTATUS(st) == 127) snprintf(rig_status, sizeof rig_status, L("Hamlib: a rigctld nem található - telepítsd a Hamlibet (libhamlib-utils)", "Hamlib: rigctld not found - install Hamlib (libhamlib-utils)"));
            else snprintf(rig_status, sizeof rig_status, L("Hamlib: a rigctld leállt: %.110s", "Hamlib: rigctld failed: %.110s"), e[0] ? e : L("ellenőrizd a portot, modellt, sebességet", "check port/model/baud"));
            close(ep[0]); return -1;
        }
        fd = rig_connect();
        if (fd >= 0) break;
        msleep_ms(100);
    }
    close(ep[0]);
    if (fd < 0) { rigd_stop(); snprintf(rig_status, sizeof rig_status, L("Hamlib: a rigctld nem indult el", "Hamlib: rigctld did not start listening")); return -1; }
    pthread_mutex_lock(&rig_mutex); rig_close_nl(); rig_fd = fd; pthread_mutex_unlock(&rig_mutex);
    return 0;
}
#endif

int rig_apply(void)
{
    rig_enabled = 0;
    rigd_stop();
    if (rig_cfg_mode == RIGC_EXTERNAL) {             /* a rigctld already running talks to the radio */
        char host[64]; int port = rig_server(host, sizeof host);
        pthread_mutex_lock(&rig_mutex); snprintf(rig_host, sizeof rig_host, "%s", host); rig_port = port; pthread_mutex_unlock(&rig_mutex);
        rig_enabled = 1;
        double hz;
        if (rig_get_freq(&hz) == 0) { snprintf(rig_status, sizeof rig_status, L("rigctld %s:%d - CAT rendben, %.4f MHz", "rigctld %s:%d - CAT OK, %.4f MHz"), host, port, hz / 1e6); return 0; }
        rig_enabled = 0;
        snprintf(rig_status, sizeof rig_status, L("Nincs válasz a rigctld-től (%s:%d) - fut egyáltalán?", "No answer from rigctld on %s:%d - is it running?"), host, port);
        return -1;
    }
    if (rig_cfg_model <= 0) { snprintf(rig_status, sizeof rig_status, L("Előbb válaszd ki a rádió modellt", "Select the radio model first")); return -1; }
    snprintf(rig_status, sizeof rig_status, L("%.40s indítása ...", "Starting %.40s ..."), rig_cfg_name);
    pthread_mutex_lock(&rig_mutex); snprintf(rig_host, sizeof rig_host, "127.0.0.1"); rig_port = RIG_INT_PORT; pthread_mutex_unlock(&rig_mutex);
    if (rigd_start() != 0) {
        if (rig_probe(4532)) snprintf(rig_status, sizeof rig_status, L("A saját rigctld nem indult - a 4532-es porton már fut egy: válaszd a \"rigctld\" módot", "Our rigctld could not start - a rigctld already runs on port 4532: choose \"rigctld\""));
        return -1;
    }
    rig_enabled = 1;
    double hz;
    if (rig_get_freq(&hz) == 0) { snprintf(rig_status, sizeof rig_status, L("%.40s - CAT rendben, %.4f MHz", "%.40s - CAT OK, %.4f MHz"), rig_cfg_name, hz / 1e6); return 0; }
    snprintf(rig_status, sizeof rig_status, L("%.40s - a rigctld fut, de a rádió nem válaszol (kábel? a sebesség egyezik a rádió CAT RATE menüjével?)", "%.40s - rigctld runs but the radio does not answer (cable? Baud = the radio's CAT rate?)"), rig_cfg_name);
    rig_enabled = 0;
    rigd_stop();
    return -1;
}

/* ---- background apply: the window keeps answering meanwhile ---- */
static atomic_int rig_busy_n = 0;
int rig_busy(void) { return atomic_load(&rig_busy_n) > 0; }
static void *apply_worker(void *u) { (void)u; rig_apply(); atomic_fetch_sub(&rig_busy_n, 1); return NULL; }
/* One long-lived worker thread does the background jobs. It must not exit while rigctld
   runs: rigctld is started with PR_SET_PDEATHSIG, and Linux sends that signal when the
   *thread* that forked it ends. */
static pthread_mutex_t job_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_cv = PTHREAD_COND_INITIALIZER;
static void *(*job_fn)(void *);
static void *job_loop(void *u)
{
    (void)u;
    for (;;) {
        pthread_mutex_lock(&job_mx);
        while (!job_fn) pthread_cond_wait(&job_cv, &job_mx);
        void *(*fn)(void *) = job_fn; job_fn = NULL;
        pthread_mutex_unlock(&job_mx);
        fn(NULL);                                    /* clears rig_busy_n when done */
    }
    return NULL;
}
static void run_bg(void *(*fn)(void *))
{
    static int started, ok;
    int expect = 0;
    if (!atomic_compare_exchange_strong(&rig_busy_n, &expect, 1)) return;   /* one at a time */
    if (!started) { started = 1; pthread_t t; ok = pthread_create(&t, NULL, job_loop, NULL) == 0; if (ok) pthread_detach(t); }
    if (!ok) { fn(NULL); return; }                   /* no thread: do it here */
    pthread_mutex_lock(&job_mx); job_fn = fn; pthread_cond_signal(&job_cv); pthread_mutex_unlock(&job_mx);
}
void rig_apply_async(void)
{
    if (rig_cfg_mode == RIGC_OWN) snprintf(rig_status, sizeof rig_status, L("%.40s indítása ...", "Starting %.40s ..."), rig_cfg_name[0] ? rig_cfg_name : "rigctld");
    else snprintf(rig_status, sizeof rig_status, L("Kapcsolódás a rigctld-hez ...", "Connecting to rigctld ..."));
    run_bg(apply_worker);
}

void rig_shutdown(void)
{
    for (int i = 0; i < 100 && rig_busy(); i++) msleep_ms(100);   /* let a running apply finish */
    rig_enabled = 0;
    rigd_stop();
}
