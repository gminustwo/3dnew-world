// The log (2026-12-10, after msr2ds' native/runtime/log.c): one file for each session, logs/3dnewworld_<date>_<time>.log
// in the data folder (next to the program on Windows), the newest 10 kept - until then each start renamed the last
// 3dnewworld.log to 3dnewworld.previous.log, so a second start lost the log of a problem (issue #34's log was a later
// start's), and a start from a terminal wrote none at all (issue #22's tests). Everything the program writes to stderr
// (and to stdout, when nothing else takes it) goes through a pipe to a writer thread, which
//   - starts each line with the clock time and the seconds since the session began: "[19:30:05.123 +12.345] [vk] ...",
//   - writes the player's home folder as %USERPROFILE% (Windows) or ~, so a player can attach the log as it is,
//   - stops at 10 MB, after which only errors, crash reports and the last line are written,
//   - passes the lines on, as they were, to wherever stderr went before (a terminal, a test's redirection,
//     RecompLauncher's capture).
// stderr stays unbuffered (runtime/main.c): each line reaches the pipe as it's written, and the writer hands each batch
// it reads to the file at once. A crash report waits for the writer to have written everything before it (a numbered
// mark sent down the pipe: asking the pipe whether it's empty hangs on Windows, where PeekNamedPipe waits behind the
// writer's ReadFile - msr2ds, 2026-11-19), and so does the end: the [exit] line with the session's length. A log that
// ends without one ended in a crash, or its process was ended (killed, or the system ended it).
// A process started in this one's place (plat_exec: the updater's restart) goes on in the same file
// (SM3DW_LOG_FILE, SM3DW_LOG_T0); the old 3dnewworld.log / .previous.log (3dworldrecomp.* before v1.3.1) join the
// others in logs/ once, named by when they were last written.
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "log.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#ifndef RT_BUILD_COMMIT
#define RT_BUILD_COMMIT "?"
#endif

#define LOG_KEEP 10               // sessions kept, this one included
#define LOG_CAP (10u << 20)       // a session's lines; then only errors, crash reports and the end
#define LOG_HARD_CAP (12u << 20)  // not even those past this
#define LOG_PREFIX "3dnewworld_"
#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

static char g_path[1024], g_dir[1024];
static long long g_t0_ms;  // when the session began (the wall clock, ms): the process before's, when this one goes on
static volatile int g_on, g_direct, g_finished, g_stdout_too, g_tee_kind, g_handed, g_continued;
static volatile unsigned g_sync_asked, g_sync_seen;  // (sync_writer)
static unsigned long long g_written;
static int g_capped;
static char g_reason[160];
static char g_home[2][512];
static size_t g_home_n[2];
static const char *g_home_as = "~";
#ifdef _WIN32
static HANDLE g_file = INVALID_HANDLE_VALUE, g_read, g_tee, g_orig_err, g_orig_out;
static int g_errfd = 2, g_outfd = 1;
#else
static int g_file = -1, g_read = -1, g_tee = -1, g_pipe_w = -1, g_orig_err = -1, g_orig_out = -1;
#endif

const char *log_path(void) { return g_path; }
const char *log_dir(void) { return g_on ? g_dir : ""; }
const char *plat_log_path(void) { return g_path; }  // (platform.h)
int log_tee_kind(void) { return g_tee_kind; }

static long long now_ms(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (long long)(t / 10000 - 11644473600000ull);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}
static void clock_text(char *out, size_t n) {  // 19:30:05.123, the computer's own time
#ifdef _WIN32
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(out, n, "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    time_t s = ts.tv_sec;
    localtime_r(&s, &tm);
    snprintf(out, n, "%02d:%02d:%02d.%03ld", tm.tm_hour, tm.tm_min, tm.tm_sec, (long)(ts.tv_nsec / 1000000));
#endif
}
static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}
static int my_pid(void) {
#ifdef _WIN32
    return (int)GetCurrentProcessId();
#else
    return (int)getpid();
#endif
}
static void set_env(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

// ---- writing
static void file_write(const char *s, size_t n) {
#ifdef _WIN32
    DWORD w;
    while (n) {
        if (!WriteFile(g_file, s, (DWORD)n, &w, NULL) || !w) return;
        s += w, n -= w;
    }
#else
    while (n) {
        ssize_t w = write(g_file, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        s += w, n -= (size_t)w;
    }
#endif
}
static void tee_write(const char *s, size_t n) {
#ifdef _WIN32
    DWORD w;
    if (!g_tee) return;
    while (n) {
        if (!WriteFile(g_tee, s, (DWORD)n, &w, NULL) || !w) { g_tee = NULL; return; }
        s += w, n -= w;
    }
#else
    if (g_tee < 0) return;
    while (n) {
        ssize_t w = write(g_tee, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { g_tee = -1; return; }
        s += w, n -= (size_t)w;
    }
#endif
}
static char tee_buf[1 << 16];  // the lines as given, for whatever stderr was before
static size_t tee_n;
static void tee_flush(void) {
    if (tee_n) tee_write(tee_buf, tee_n), tee_n = 0;
}
static void tee_put(const char *s, size_t n) {
#ifdef _WIN32
    if (!g_tee) return;
#else
    if (g_tee < 0) return;
#endif
    if (tee_n + n > sizeof tee_buf) tee_flush();
    if (n > sizeof tee_buf) { tee_write(s, n); return; }
    memcpy(tee_buf + tee_n, s, n);
    tee_n += n;
}

static char out_buf[1 << 18];
static size_t out_n;
static void out_flush(void) {
    if (out_n) file_write(out_buf, out_n), g_written += out_n, out_n = 0;
}
static void out_put(const char *s, size_t n) {
    if (out_n + n > sizeof out_buf) out_flush();
    if (n > sizeof out_buf) { file_write(s, n), g_written += n; return; }
    memcpy(out_buf + out_n, s, n);
    out_n += n;
}

// the player's home folder, as Windows (both slashes) or the system writes it, unless followed by more of a name
static void home_init(void) {
#ifdef _WIN32
    const char *h = getenv("USERPROFILE");
    g_home_as = "%USERPROFILE%";
#else
    const char *h = getenv("HOME");
    g_home_as = "~";
#endif
    if (!h || strlen(h) < 4 || strlen(h) >= sizeof g_home[0]) return;  // ("/", "/" + a short name: nothing to hide)
    snprintf(g_home[0], sizeof g_home[0], "%s", h);
    size_t n = strlen(g_home[0]);
    while (n > 1 && (g_home[0][n - 1] == '/' || g_home[0][n - 1] == '\\')) g_home[0][--n] = 0;
    g_home_n[0] = n;
    memcpy(g_home[1], g_home[0], n + 1);
    for (size_t i = 0; i < n; i++)
        if (g_home[1][i] == '\\') g_home[1][i] = '/';
    g_home_n[1] = strcmp(g_home[0], g_home[1]) ? n : 0;
}
static size_t home_at(const char *s, size_t left) {
    for (int k = 0; k < 2; k++) {
        size_t n = g_home_n[k];
        if (!n || n > left) continue;
#ifdef _WIN32
        if (_strnicmp(s, g_home[k], n)) continue;
#else
        if (strncmp(s, g_home[k], n)) continue;
#endif
        unsigned char c = n < left ? (unsigned char)s[n] : 0;
        if (isalnum(c) || c == '.' || c == '_' || c == '-') continue;  // (/home/jo is not /home/joe)
        return n;
    }
    return 0;
}

// after the cap: the lines that still count
static int important(const char *s, size_t n) {
    static const char *const words[] = {"crash", "error", "fail", "fatal", "lost", "exception", "abort", "[exit]", "hang",
                                        "watchdog", "***", "[log]"};
    char low[512];
    size_t m = n < sizeof low - 1 ? n : sizeof low - 1;
    for (size_t i = 0; i < m; i++) low[i] = (char)tolower((unsigned char)s[i]);
    low[m] = 0;
    for (size_t w = 0; w < sizeof words / sizeof *words; w++)
        if (strstr(low, words[w])) return 1;
    return 0;
}

static void emit_line(const char *s, size_t n) {
    while (n && (s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    if (g_capped) {
        if (g_written >= LOG_HARD_CAP || !important(s, n)) return;
    } else if (g_written + out_n + n + 64 > LOG_CAP) {
        g_capped = 1;
        static const char note[] = "[log] this session's log reached 10 MB: from here on only errors, crash reports and its "
                                   "last line";
        emit_line(note, sizeof note - 1);
        if (!important(s, n)) return;
    }
    char head[48], ts[16];
    clock_text(ts, sizeof ts);
    int hn = snprintf(head, sizeof head, "[%s +%.3f] ", ts, (now_ms() - g_t0_ms) / 1000.0);
    out_put(head, hn > 0 ? (size_t)hn : 0);
    size_t from = 0;
    for (size_t i = 0; i < n;) {
        size_t h = home_at(s + i, n - i);
        if (h) out_put(s + from, i - from), out_put(g_home_as, strlen(g_home_as)), i += h, from = i;
        else i++;
    }
    out_put(s + from, n - from);
    out_put("\n", 1);
}

#define SYNC_MARK "\001log-sync "  // (sync_writer: a line of its own, neither written nor passed on)
static void line_done(const char *s, size_t n) {
    if (n > sizeof SYNC_MARK - 1 && !memcmp(s, SYNC_MARK, sizeof SYNC_MARK - 1)) {
        g_sync_seen = (unsigned)strtoul(s + sizeof SYNC_MARK - 1, NULL, 10);
        return;
    }
    tee_put(s, n), tee_put("\n", 1);
    emit_line(s, n);
}
static void *writer(void *arg) {
    (void)arg;
#ifndef _WIN32
    sigset_t pipe_sig;  // (a terminal or pipe that went away ends the passing on, not the game: tee_write sees EPIPE)
    sigemptyset(&pipe_sig), sigaddset(&pipe_sig, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_sig, NULL);
#endif
    static char in[65536];
    size_t have = 0;
    for (;;) {
#ifdef _WIN32
        DWORD got = 0;
        if (!ReadFile(g_read, in + have, (DWORD)(sizeof in - have), &got, NULL) || !got) break;
        size_t n = got;
#else
        ssize_t r = read(g_read, in + have, sizeof in - have);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        size_t n = (size_t)r;
#endif
        size_t start = 0;
        for (size_t i = have; i < have + n; i++)
            if (in[i] == '\n') line_done(in + start, i - start), start = i + 1;
        have += n;
        if (!start && have == sizeof in) line_done(in, have), have = 0;  // (a line longer than the buffer)
        else if (start) memmove(in, in + start, have - start), have -= start;
        out_flush(), tee_flush();
    }
    if (have) line_done(in, have);
    out_flush(), tee_flush();
    return NULL;
}

// Everything written so far is in the file once this returns 1 (0: `ms` passed first - a writer that can't go on, or
// the crashing thread is the writer). A numbered mark goes down the pipe after it, and the writer says when it reaches
// it. Safe in a signal handler on Linux (write, nanosleep); on Windows, as safe as the crash report's own fprintf.
static int sync_writer(int ms) {
    unsigned n = ++g_sync_asked;
    char mark[32];
    int k = snprintf(mark, sizeof mark, SYNC_MARK "%u\n", n);
    fflush(stderr);
    if (g_stdout_too) fflush(stdout);
#ifdef _WIN32
    _write(g_errfd, mark, (unsigned)k);
#else
    for (const char *p = mark; k > 0;) {
        ssize_t w = write(2, p, (size_t)k);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        p += w, k -= (int)w;
    }
#endif
    for (int waited = 0; waited < ms && g_sync_seen < n; waited += 2) sleep_ms(2);
    return g_sync_seen >= n;
}

// stderr (and stdout, if it went to the pipe) straight to the file
static void go_direct(void) {
    if (g_direct) return;
#ifdef _WIN32
    HANDLE d;
    if (!DuplicateHandle(GetCurrentProcess(), g_file, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
    int fd = _open_osfhandle((intptr_t)d, _O_WRONLY | _O_BINARY);
    if (fd < 0) { CloseHandle(d); return; }
    _dup2(fd, g_errfd);
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(g_errfd));
    if (g_stdout_too) _dup2(fd, g_outfd), SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(g_outfd));
    _close(fd);
#else
    dup2(g_file, 2);
    if (g_stdout_too) dup2(g_file, 1);
#endif
    g_direct = 1;
}

void log_crash_sync(void) {
    if (!g_on || g_direct) return;
    if (sync_writer(500)) return;
    go_direct();
    char line[160], ts[16];
    clock_text(ts, sizeof ts);
    int n = snprintf(line, sizeof line, "[%s +%.3f] [log] the log's writer didn't answer: from here on written straight "
                     "to the file\n", ts, (now_ms() - g_t0_ms) / 1000.0);
    if (n > 0) file_write(line, (size_t)n);
}

void log_exit_reason(const char *how) { snprintf(g_reason, sizeof g_reason, "%s", how ? how : ""); }

void log_finish(const char *how) {
    if (!g_on || g_finished || g_direct || g_handed) return;
    g_finished = 1;
    if (!how || !*how) how = g_reason[0] ? g_reason : "the program ended";
    long long s = (now_ms() - g_t0_ms) / 1000;
    fprintf(stderr, "[exit] the session ended (%s) after %lld:%02lld:%02lld\n", how, s / 3600, s / 60 % 60, s % 60);
    sync_writer(1000);
}
static void log_at_exit(void) { log_finish(NULL); }

void log_handover(void) {
    if (!g_on || g_direct || g_handed) return;
    fprintf(stderr, "[log] process %d hands over to the one it starts in its place: this log goes on\n", my_pid());
    sync_writer(1000);
    g_handed = 1;
    // the next process gets the standard streams this one was given (a terminal, RecompLauncher's capture), not the pipe
#ifdef _WIN32
    if (g_orig_err) SetHandleInformation(g_orig_err, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (g_orig_out) SetHandleInformation(g_orig_out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetStdHandle(STD_ERROR_HANDLE, g_orig_err);
    if (g_stdout_too) SetStdHandle(STD_OUTPUT_HANDLE, g_orig_out);
#else
    int nul = open("/dev/null", O_WRONLY);
    dup2(g_orig_err >= 0 ? g_orig_err : nul, 2);  // (none: not the pipe, which has no reader once this one is gone)
    if (g_stdout_too) dup2(g_orig_out >= 0 ? g_orig_out : nul, 1);
    if (nul >= 0) close(nul);
#endif
}

void log_resume(void) {
    if (!g_handed) return;
#ifdef _WIN32
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(g_errfd));
    if (g_stdout_too) SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(g_outfd));
#else
    dup2(g_pipe_w, 2);
    if (g_stdout_too) dup2(g_pipe_w, 1);
#endif
    g_handed = 0;
    fprintf(stderr, "[log] the process to go on in its place didn't start: process %d goes on\n", my_pid());
}

// ---- the session's file
static void make_dirs(const char *dir) {
    char p[1024];
    snprintf(p, sizeof p, "%s", dir);
    for (char *c = p + 1;; c++) {
        char k = *c;
        if (k == '/' || k == '\\' || !k) {
            *c = 0;
#ifdef _WIN32
            _mkdir(p);
#else
            mkdir(p, 0755);
#endif
            if (!k) break;
            *c = k;
        }
    }
}
static void stamp_name(char *out, size_t n, time_t when, const char *dir, const char *suffix) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
#ifdef _WIN32
    const struct tm *p = localtime(&when);  // (the start's thread only)
    if (p) tm = *p;
#else
    localtime_r(&when, &tm);
#endif
    snprintf(out, n, "%s" SEP LOG_PREFIX "%04d-%02d-%02d_%02d-%02d-%02d%s.log", dir, tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, suffix);
}
// an earlier version's log (3dnewworld.log, .previous.log) joins the others, named by when it was last written
static void adopt_old(const char *old, const char *dir) {
    struct stat st;
    char to[1100];
    if (stat(old, &st) || st.st_size <= 0) { remove(old); return; }
    stamp_name(to, sizeof to, st.st_mtime, dir, "");
    if (!stat(to, &st)) stamp_name(to, sizeof to, st.st_mtime, dir, "_2");
    if (stat(to, &st)) rename(old, to);
}

typedef struct {
    char name[96];
    long long size, modified;
} Found;
static int found_cmp(const void *a, const void *b) {  // newest first (the names are their times)
    return strcmp(((const Found *)b)->name, ((const Found *)a)->name);
}
static int list_logs(const char *dir, Found *out, int max) {
    int n = 0;
#ifdef _WIN32
    char pat[1100];
    snprintf(pat, sizeof pat, "%s" SEP LOG_PREFIX "*.log", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || n >= max || strlen(fd.cFileName) >= sizeof out->name) continue;
        snprintf(out[n].name, sizeof out[n].name, "%s", fd.cFileName);
        out[n].size = ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        unsigned long long t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        out[n].modified = (long long)(t / 10000000 - 11644473600ull);
        n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) return 0;
    while ((e = readdir(d)) && n < max) {
        size_t l = strlen(e->d_name);
        if (strncmp(e->d_name, LOG_PREFIX, sizeof LOG_PREFIX - 1) || l <= 4 || strcmp(e->d_name + l - 4, ".log") ||
            l >= sizeof out->name)
            continue;
        char p[1200];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (stat(p, &st)) continue;
        snprintf(out[n].name, sizeof out[n].name, "%s", e->d_name);
        out[n].size = st.st_size, out[n].modified = st.st_mtime;
        n++;
    }
    closedir(d);
#endif
    qsort(out, (size_t)n, sizeof *out, found_cmp);
    return n;
}
static void prune(const char *dir, int keep) {  // the newest `keep` stay
    static Found f[512];
    int n = list_logs(dir, f, 512);
    for (int i = keep; i < n; i++) {
        char p[1200];
        snprintf(p, sizeof p, "%s" SEP "%s", dir, f[i].name);
        remove(p);
    }
}

int log_files(LogFile *out, int max) {
    if (!g_dir[0]) return 0;
    static Found f[64];
    int n = list_logs(g_dir, f, 64), k = 0;
    const char *mine = strrchr(g_path, SEP[0]);
    mine = mine ? mine + 1 : g_path;
    for (int pass = 0; pass < 2; pass++)  // (this session's first)
        for (int i = 0; i < n && k < max; i++) {
            bool this_run = g_on && !strcmp(f[i].name, mine);
            if (this_run != (pass == 0) || f[i].size <= 0) continue;
            snprintf(out[k].path, sizeof out[k].path, "%s" SEP "%s", g_dir, f[i].name);
            snprintf(out[k].name, sizeof out[k].name, "%s", f[i].name);
            out[k].this_run = this_run, out[k].size = f[i].size, out[k].modified = f[i].modified;
            k++;
        }
    return k;
}

int log_previous(char *out, size_t n) {
    LogFile f[2];
    int k = log_files(f, 2);
    for (int i = 0; i < k; i++)
        if (!f[i].this_run) return snprintf(out, n, "%s", f[i].path), 1;
    if (n) out[0] = 0;
    return 0;
}

#ifdef _WIN32
static void quiet_iph(const wchar_t *e, const wchar_t *f, const wchar_t *file, unsigned line, uintptr_t r) {
    (void)e, (void)f, (void)file, (void)line, (void)r;
}
static int win_useful(HANDLE h) {  // a file, a pipe or a console: worth the same lines; not NUL, not none
    if (!h || h == INVALID_HANDLE_VALUE || h == (HANDLE)(intptr_t)-2) return 0;
    DWORD t = GetFileType(h), mode;
    return t == FILE_TYPE_DISK || t == FILE_TYPE_PIPE || (t == FILE_TYPE_CHAR && GetConsoleMode(h, &mode));
}
static HANDLE stream_handle(FILE *f) {
    int fd = _fileno(f);
    return fd >= 0 ? (HANDLE)_get_osfhandle(fd) : INVALID_HANDLE_VALUE;
}
#else
static int fd_useful(int fd) {
    struct stat st, nul;
    if (fstat(fd, &st)) return 0;
    return !(S_ISCHR(st.st_mode) && !stat("/dev/null", &nul) && st.st_rdev == nul.st_rdev);
}
#endif

static int open_file(const char *path, int create) {
#ifdef _WIN32
    g_file = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         create ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_file == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    if (GetFileSizeEx(g_file, &sz)) g_written = (unsigned long long)sz.QuadPart;
#else
    g_file = open(path, O_WRONLY | O_APPEND | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0644);
    if (g_file < 0) return 0;
    struct stat st;
    if (!fstat(g_file, &st)) g_written = (unsigned long long)st.st_size;
#endif
    return 1;
}

int log_start(const char *dir) {
    if (g_on) return 0;
    home_init();
    const char *cont = getenv("SM3DW_LOG_FILE"), *t0 = getenv("SM3DW_LOG_T0");
    struct stat st;
    if (cont && *cont && !stat(cont, &st) && open_file(cont, 0)) {  // (the process before this one's: go on in it)
        g_continued = 1;
        snprintf(g_path, sizeof g_path, "%s", cont);
        snprintf(g_dir, sizeof g_dir, "%s", cont);
        char *s = strrchr(g_dir, '/'), *b = strrchr(g_dir, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        g_t0_ms = t0 ? strtoll(t0, NULL, 10) : 0;
    }
    if (!g_t0_ms) g_t0_ms = now_ms();
    if (!g_continued) {
        snprintf(g_dir, sizeof g_dir, "%s", dir);
        make_dirs(dir);
        char parent[1024], old[1100];  // (the folder above: the logs of versions before this one)
        snprintf(parent, sizeof parent, "%s", dir);
        char *s = strrchr(parent, '/'), *b = strrchr(parent, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        else snprintf(parent, sizeof parent, ".");
        static const char *const olds[] = {"3dnewworld.previous.log", "3dnewworld.log", "3dworldrecomp.previous.log",
                                           "3dworldrecomp.log"};
        for (size_t i = 0; i < sizeof olds / sizeof *olds; i++) snprintf(old, sizeof old, "%s" SEP "%s", parent, olds[i]), adopt_old(old, g_dir);
        prune(g_dir, LOG_KEEP - 1);
        time_t now = (time_t)(g_t0_ms / 1000);
        for (int i = 1; i < 10 && !g_path[0]; i++) {  // (two starts in the same second: _2, _3...)
            char suffix[8] = "";
            if (i > 1) snprintf(suffix, sizeof suffix, "_%d", i);
            char p[1100];
            stamp_name(p, sizeof p, now, g_dir, suffix);
            if (open_file(p, 1)) snprintf(g_path, sizeof g_path, "%s", p);
        }
        if (!g_path[0]) { g_dir[0] = 0; return -1; }
    }
#ifdef _WIN32
    _invalid_parameter_handler iph = _set_invalid_parameter_handler(quiet_iph);
    HANDLE r = NULL, w = NULL;
    if (!CreatePipe(&r, &w, NULL, 1 << 20)) {
        _set_invalid_parameter_handler(iph);
        CloseHandle(g_file), g_file = INVALID_HANDLE_VALUE, g_path[0] = 0, g_dir[0] = 0;
        return -1;
    }
    fflush(stdout), fflush(stderr);
    // the standard streams as given, for a process started in this one's place (log_handover): copies, as _dup2 below
    // closes the handles it replaces
    for (int i = 0; i < 2; i++) {
        HANDLE h = GetStdHandle(i ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE), *to = i ? &g_orig_out : &g_orig_err;
        if (!h || h == INVALID_HANDLE_VALUE || !DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), to, 0, FALSE, DUPLICATE_SAME_ACCESS))
            *to = NULL;
    }
    HANDLE cur = stream_handle(stderr);
    if (win_useful(cur) && DuplicateHandle(GetCurrentProcess(), cur, GetCurrentProcess(), &g_tee, 0, FALSE, DUPLICATE_SAME_ACCESS))
        g_tee_kind = GetFileType(cur) == FILE_TYPE_CHAR ? 1 : 2;
    if (cur == INVALID_HANDLE_VALUE || cur == (HANDLE)(intptr_t)-2) freopen("NUL", "w", stderr);  // (a window program: none)
    HANDLE out = stream_handle(stdout);
    g_stdout_too = !win_useful(out);
    if (g_stdout_too && (out == INVALID_HANDLE_VALUE || out == (HANDLE)(intptr_t)-2)) freopen("NUL", "w", stdout);
    int wfd = _open_osfhandle((intptr_t)w, _O_WRONLY | _O_BINARY);
    g_errfd = _fileno(stderr), g_outfd = _fileno(stdout);
    if (wfd < 0 || g_errfd < 0 || _dup2(wfd, g_errfd)) {
        if (wfd >= 0) _close(wfd);
        else CloseHandle(w);
        CloseHandle(r);
        if (g_tee) CloseHandle(g_tee);
        g_tee = NULL, g_tee_kind = 0;
        _set_invalid_parameter_handler(iph);
        CloseHandle(g_file), g_file = INVALID_HANDLE_VALUE, g_path[0] = 0, g_dir[0] = 0;
        return -1;
    }
    if (g_stdout_too && (g_outfd < 0 || _dup2(wfd, g_outfd))) g_stdout_too = 0;
    _close(wfd);
    _setmode(g_errfd, _O_BINARY);
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(g_errfd));
    if (g_stdout_too) _setmode(g_outfd, _O_BINARY), SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(g_outfd));
    _set_invalid_parameter_handler(iph);
    g_read = r;
#else
    int fds[2];
    if (pipe(fds)) {
        close(g_file), g_file = -1, g_path[0] = 0, g_dir[0] = 0;
        return -1;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC), fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#ifdef F_SETPIPE_SZ
    fcntl(fds[1], F_SETPIPE_SZ, 1 << 20);  // (Linux: room for bursts while the writer waits for the disk)
#endif
    fflush(stdout), fflush(stderr);
    g_orig_err = fcntl(2, F_DUPFD_CLOEXEC, 3), g_orig_out = fcntl(1, F_DUPFD_CLOEXEC, 3);  // (log_handover)
    if (fd_useful(2)) {
        g_tee = fcntl(2, F_DUPFD_CLOEXEC, 3);
        if (g_tee >= 0) g_tee_kind = isatty(2) ? 1 : 2;
    }
    g_stdout_too = !fd_useful(1);
    dup2(fds[1], 2);
    if (g_stdout_too) dup2(fds[1], 1);
    g_pipe_w = fds[1];
    g_read = fds[0];
#endif
    char v[1100];
    set_env("SM3DW_LOG_FILE", g_path);  // (a process started in this one's place goes on in this log)
    snprintf(v, sizeof v, "%lld", g_t0_ms);
    set_env("SM3DW_LOG_T0", v);
    pthread_t th;
    if (pthread_create(&th, NULL, writer, NULL)) {  // (straight to the file, without the times)
        go_direct();
        g_on = 1;
        return 0;
    }
    pthread_detach(th);
    g_on = 1;
    atexit(log_at_exit);
    return 0;
}

// ---- the start's lines
void log_start_lines(void) {
    extern const char *rt_version(void);  // (runtime/ui/launcher.mm)
    char how[200];
    const char *rl = getenv("RECOMPLAUNCHER"), *rlv = getenv("RECOMPLAUNCHER_VERSION");
    static const char *const steam_vars[] = {"SteamGameId", "SteamOverlayGameId", "SteamClientLaunch", "SteamAppId", "SteamEnv"};
    int steam = 0;
    for (size_t i = 0; i < sizeof steam_vars / sizeof *steam_vars; i++) steam |= getenv(steam_vars[i]) != NULL;
    snprintf(how, sizeof how, "%s%s%s%s%s", steam ? "through Steam" : "not through Steam",
             rl ? ", through RecompLauncher" : "", rl && rlv ? " " : "", rl && rlv ? rlv : "",
             g_tee_kind == 1 ? ", from a terminal" : g_tee_kind == 2 && !rl ? ", its output also sent elsewhere" : "");
    const char *package =
#if defined(__ANDROID__)
        "the APK";
#elif defined(__APPLE__)
        "the macOS app";
#elif defined(_WIN32)
        "a Windows build";
#else
        getenv("APPIMAGE") ? "the AppImage" : "a Linux build (not the AppImage)";
#endif
    fprintf(stderr, "[start] 3DNewWorld %s, build %s (%s), %s; started %s; process %d\n", rt_version(), RT_BUILD_COMMIT,
            __DATE__, package, how, my_pid());
    if (!g_on) fprintf(stderr, "[log] no log file this session (its folder couldn't be written): these lines go only "
                               "where stderr goes\n");
    else if (g_continued) fprintf(stderr, "[log] this process goes on in the log of the one it replaced: %s\n", g_path);
    else fprintf(stderr, "[log] this session's log: %s (one file for each session, the newest %d kept; a log without an "
                         "[exit] line at its end ended in a crash, or its process was ended)\n", g_path, LOG_KEEP);
}
