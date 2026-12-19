// Linux host layer (runtime/platform.h). x86-64 and aarch64; Android (aarch64) too, where noted.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#ifdef __ANDROID__
#include <SDL3/SDL_system.h>  // (the app's folders)
#include <sys/system_properties.h>
#include <unwind.h>           // (bionic's backtrace() is API 33+)
#else
#include <execinfo.h>
#endif
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include "../platform.h"
#include "../log.h"
#include "../launcher_cli.h"
#include "posix.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// ---- guest address space
// Everything readable/writable from the start, like macOS: the guest maps at 4K granularity, and untouched pages
// cost nothing (MAP_NORESERVE: the 12 GB window doesn't count against overcommit).
bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)lo) { munmap(p, hi - lo); return false; }  // (kernels before 4.17: just a hint)
    return true;
}

// Fresh zero pages over the whole window (the old ones are released at once).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    return mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                -1, 0) == (void *)(uintptr_t)lo;
}

void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

// The guest heap as dma-bufs (exec.c gmem_import_dmabuf). A host-pointer import of it is an amdgpu userptr buffer, and
// the kernel walks every page of every userptr buffer a submission uses, at each submission: ~5 ms for the 3.3 GB heap
// on a Steam Deck, three times a frame. udmabuf makes dma-bufs of memfd pages, which the driver imports as ordinary
// GPU memory. (udmabuf caps each at size_limit_mb, 64 MB by default: the importer asks for pieces.)
// LARECOMP_NO_DMABUF=1: private memory as before.
#ifndef UDMABUF_CREATE
struct udmabuf_create { uint32_t memfd, flags; uint64_t offset, size; };
#define UDMABUF_FLAGS_CLOEXEC 0x01
#define UDMABUF_CREATE _IOW('u', 0x42, struct udmabuf_create)
#endif
static int g_shared_fd = -1;
static uint64_t g_shared_lo, g_shared_hi;

// Write tracking over the shared memory (plat_written_pages), as Windows' MEM_WRITE_WATCH: userfaultfd's asynchronous
// write protection (the kernel lifts it at the first write, no handler) and PAGEMAP_SCAN to read and re-arm it (both
// Linux 6.7; Wine's GetWriteWatch uses the same). Only over memory the GPU holds as dma-bufs: changing the protection of
// pages under a userptr import makes amdgpu wait for the GPU (its MMU notifier), so a host-pointer import turns it off
// (plat_guest_untrack). LARECOMP_NO_WRITE_WATCH=1: none.
struct uffd_api_ { uint64_t api, features, ioctls; };
struct uffd_range_ { uint64_t start, len; };
struct uffd_register_ { struct uffd_range_ range; uint64_t mode, ioctls; };
#define UFFD_API_ 0xAAull
#define UFFD_USER_MODE_ONLY_ 1
#define UFFD_FEATURE_WP_HUGETLBFS_SHMEM_ (1ull << 12)
#define UFFD_FEATURE_WP_UNPOPULATED_ (1ull << 13)
#define UFFD_FEATURE_WP_ASYNC_ (1ull << 15)
#define UFFDIO_API_ _IOWR(0xAA, 0x3F, struct uffd_api_)
#define UFFDIO_REGISTER_ _IOWR(0xAA, 0x00, struct uffd_register_)
#define UFFDIO_REGISTER_MODE_WP_ (1ull << 1)
struct page_region_ { uint64_t start, end, categories; };
struct pm_scan_arg_ {
    uint64_t size, flags, start, end, walk_end, vec, vec_len, max_pages, category_inverted, category_mask,
        category_anyof_mask, return_mask;
};
#define PAGEMAP_SCAN_ _IOWR('f', 16, struct pm_scan_arg_)
#define PM_SCAN_WP_MATCHING_ (1ull << 0)
#define PM_SCAN_CHECK_WPASYNC_ (1ull << 1)
#define PAGE_IS_WRITTEN_ (1ull << 1)
static int g_uffd = -1, g_pagemap = -1;

static void track_stop(void) {
    if (g_uffd >= 0) close(g_uffd), g_uffd = -1;  // (closing it lifts the protection)
    if (g_pagemap >= 0) close(g_pagemap), g_pagemap = -1;
}

static void track_start(void) {
    track_stop();
    if (getenv("LARECOMP_NO_WRITE_WATCH")) return;
    int u = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY_);
    if (u < 0) return;
    struct uffd_api_ api = {.api = UFFD_API_,
                            .features = UFFD_FEATURE_WP_ASYNC_ | UFFD_FEATURE_WP_HUGETLBFS_SHMEM_ | UFFD_FEATURE_WP_UNPOPULATED_};
    struct uffd_register_ reg = {.range = {g_shared_lo, g_shared_hi - g_shared_lo}, .mode = UFFDIO_REGISTER_MODE_WP_};
    int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pm < 0 || ioctl(u, UFFDIO_API_, &api) != 0 || ioctl(u, UFFDIO_REGISTER_, &reg) != 0) {
        if (pm >= 0) close(pm);
        close(u);
        return;
    }
    g_uffd = u, g_pagemap = pm;  // (nothing protected yet: every page counts as written until its first query)
}

void plat_guest_untrack(void) { track_stop(); }

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    if (g_uffd < 0 || addr < g_shared_lo || addr + size > g_shared_hi || max <= 0) return -1;
    *page = 4096;
    struct page_region_ rg[256];
    struct pm_scan_arg_ a = {.size = sizeof a, .flags = PM_SCAN_WP_MATCHING_ | PM_SCAN_CHECK_WPASYNC_, .start = addr & ~0xFFFull,
                             .end = (addr + size + 0xFFF) & ~0xFFFull, .vec = (uintptr_t)rg, .vec_len = 256,
                             .category_mask = PAGE_IS_WRITTEN_, .return_mask = PAGE_IS_WRITTEN_};
    int n = 0;
    for (;;) {
        a.max_pages = (uint64_t)(max - n);  // (more than fit: the rest stays unprotected, reported next time)
        a.walk_end = 0;
        int r = ioctl(g_pagemap, PAGEMAP_SCAN_, &a);
        if (r < 0) return -1;
        for (int i = 0; i < r; i++)
            for (uint64_t p = rg[i].start; p < rg[i].end && n < max; p += 4096) pages[n++] = p;
        if (n >= max || !a.walk_end || a.walk_end >= a.end) break;
        a.start = a.walk_end;
    }
    return n;
}

bool plat_guest_shared(uint64_t lo, uint64_t hi) {
    track_stop();
    if (g_shared_fd >= 0) close(g_shared_fd), g_shared_fd = -1;  // (after a reset: its pages are gone from the window)
    if (getenv("LARECOMP_NO_DMABUF") || access("/dev/udmabuf", R_OK | W_OK) != 0) return false;
    int fd = memfd_create("3dworldrecomp-heap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return false;
    // (udmabuf wants the size sealed)
    if (ftruncate(fd, (off_t)(hi - lo)) != 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) != 0 ||
        mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, fd, 0) !=
            (void *)(uintptr_t)lo) {
        mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        close(fd);
        return false;
    }
    g_shared_fd = fd, g_shared_lo = lo, g_shared_hi = hi;
    track_start();
    return true;
}

int plat_guest_dmabuf(uint64_t addr, uint64_t size) {
    if (g_shared_fd < 0 || addr < g_shared_lo || addr + size > g_shared_hi || ((addr | size) & 0xFFF) || !size) return -1;
    int dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (dev < 0) return -1;
    struct udmabuf_create c = {.memfd = (uint32_t)g_shared_fd, .flags = UDMABUF_FLAGS_CLOEXEC, .offset = addr - g_shared_lo,
                               .size = size};
    int fd = ioctl(dev, UDMABUF_CREATE, &c);
    close(dev);
    return fd;
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)(uintptr_t)addr, size, p);
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

// Real-time scheduling where the user may have it (rtkit / limits.conf), else just a higher priority: keeps the
// vsync thread on time while the guest threads load every core.
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    struct sched_param sp = {.sched_priority = 1};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -10);  // (per thread on Linux; fails quietly without CAP_SYS_NICE)
}

// A lower priority (per thread on Linux; raising one's nice needs no privileges): shader builds after entering a room
// shared a Steam Deck's 8 hardware threads with the game's at equal weight.

// ---- performance cores (as windows.c's; not on Android, whose scheduler places an app's threads itself)
// On a hybrid Intel CPU (performance + efficiency cores) the kernel may leave the game's update, graphics and vsync
// threads on efficiency cores, where they run far slower (Windows got this from LAS Recomp's f7731d3, Linux had nothing).
// Issue #23: a Core Ultra 9 185H (6 + 10 cores), its graphics thread at 15-23 ms a frame in Bowser's Fury's fight -
// whether it sat on the slow cores isn't known.
// Each of those threads is kept to the performance cores' logical CPUs (all of them: the kernel picks) that the process
// may use; a thread it starts inherits that, so the shader builds go back to every CPU (plat_thread_background). The
// kernel names both kinds in /sys/devices/cpu_core/cpus and cpu_atom/cpus, on such CPUs only. LARECOMP_PCORE=0: off;
// (test) LARECOMP_PCORE_LIST=<cpus, "0-3,8">: those are the performance ones.
#ifndef __ANDROID__
static pthread_once_t pcore_once = PTHREAD_ONCE_INIT;
static cpu_set_t pcore_all, pcore_set;  // what the process may use; the performance ones among them
static bool pcore_on;

static int cpu_list(const char *s, cpu_set_t *out) {  // "0-11,16": how many
    CPU_ZERO(out);
    while (*s >= '0' && *s <= '9') {
        char *e;
        long a = strtol(s, &e, 10), b = a;
        if (*e == '-') b = strtol(e + 1, &e, 10);
        for (; a <= b && a < CPU_SETSIZE; a++) CPU_SET((int)a, out);
        s = *e == ',' ? e + 1 : e;
    }
    return CPU_COUNT(out);
}

static void pcore_init(void) {
    const char *e = getenv("LARECOMP_PCORE"), *list = getenv("LARECOMP_PCORE_LIST");
    if (e && *e && atoi(e) == 0) {
        fprintf(stderr, "[pcore] off (LARECOMP_PCORE=0): default scheduling\n");
        return;
    }
    char buf[256] = "";
    FILE *f = list ? NULL : fopen("/sys/devices/cpu_core/cpus", "r");
    if (f) {
        if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
        fclose(f);
    }
    cpu_set_t perf;
    int np = cpu_list(list ? list : buf, &perf);
    if (!np || sched_getaffinity(0, sizeof pcore_all, &pcore_all)) {
        fprintf(stderr, "[pcore] CPU not hybrid (%ld logical processors): default scheduling\n", sysconf(_SC_NPROCESSORS_ONLN));
        return;
    }
    CPU_AND(&pcore_set, &pcore_all, &perf);
    int all = CPU_COUNT(&pcore_all), ok = CPU_COUNT(&pcore_set);
    pcore_on = ok >= 4 && ok < all;  // (fewer, or no choice: the affinity it was started with decides)
    fprintf(stderr, "[pcore] hybrid CPU: %d performance logical processors, %d of the %d this process may use%s\n", np, ok, all,
            pcore_on ? "; game/graphics/vsync threads run on them" : ": default scheduling");
}

void plat_thread_perf_core(int role) {
    pthread_once(&pcore_once, pcore_init);
    if (!pcore_on) return;
    bool ok = sched_setaffinity(0, sizeof pcore_set, &pcore_set) == 0;
    static _Atomic int logged;  // (once per role)
    static const char *const names[] = {"game update", "graphics", "vsync"};
    if (role < 0 || role > 2 || (atomic_fetch_or(&logged, 1 << role) & (1 << role))) return;
    fprintf(stderr, "[pcore] %s thread: %s\n", names[role], ok ? "on the performance cores" : "affinity refused");
}
#endif

void plat_thread_background(void) {
    setpriority(PRIO_PROCESS, (id_t)gettid(), 10);
#ifndef __ANDROID__
    if (pcore_on) sched_setaffinity(0, sizeof pcore_all, &pcore_all);  // (started by a thread kept to the performance cores)
#endif
}

// ---- process
#if defined(__x86_64__)
// The recompiled game code is built for x86-64-v3 (Makefile GENARCH: AVX2, FMA, BMI2), or for x86-64-v2 on a CPU
// without those (runtime/gamebuild.c gamebuild_x86_level, issue #28): say so instead of crashing with an illegal
// instruction on a CPU older still.
static void require_cpu(void) {
    __builtin_cpu_init();
    if (__builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("popcnt") && __builtin_cpu_supports("ssse3")) return;
    fprintf(stderr, "FATAL: 3DNewWorld needs a CPU with SSE4.2 (Intel Nehalem / 2008 or newer, AMD Bulldozer / 2011 "
                    "or newer).\n");
    exit(1);
}
#else
static void require_cpu(void) {}
#endif

void plat_init(void) {
    if (app_headless) return;  // stdout must remain the launcher's progress pipe; no dialogs
#ifdef __ANDROID__
    // The data root: the app's folder on the shared storage (Android/data/<package>/files) - game files, saves,
    // settings, the log - which adb and file managers reach over USB, where the app's private folder isn't. (runtime/
    // paths.c takes it from LARECOMP_DATA_ROOT; the game code library is loaded from a copy in the private folder:
    // runtime/gamelib.c.)
    const char *ext = SDL_GetAndroidExternalStoragePath();
    if (ext && *ext) {
        setenv("LARECOMP_DATA_ROOT", ext, 0);
        posix_log_to_file(getenv("LARECOMP_DATA_ROOT"));
    }
    {   // (tests) the LARECOMP_* switches: adb shell setprop debug.sm3dw.env "K=V K=V" (only adb can set those)
        char v[PROP_VALUE_MAX] = "", *save = NULL;
        __system_property_get("debug.sm3dw.env", v);
        for (char *t = strtok_r(v, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
            char *eq = strchr(t, '=');
            if (eq && !strncmp(t, "LARECOMP_", 9)) *eq = 0, setenv(t, eq + 1, 1);
        }
    }
    return;
#endif
    // A folder set up beside the AppImage (its extracted/: Setup's --prepare run there, or a set-up folder moved over)
    // is the data root - game files, saves, settings, the log - wherever the AppImage is started from: a Steam shortcut
    // with no start folder started it in another, and the start screen asked for the game files (2026-11-30). Taken
    // from LARECOMP_DATA_ROOT by the log (posix_log_to_file) and by runtime/paths.c; also by a re-executed process.
    const char *ai = getenv("APPIMAGE"), *ai_end = ai ? strrchr(ai, '/') : NULL;
    if (ai_end && ai_end > ai && !getenv("LARECOMP_DATA_ROOT")) {
        char beside[900];
        struct stat st;
        snprintf(beside, sizeof beside, "%.*s/extracted", (int)(ai_end - ai), ai);
        if (stat(beside, &st) == 0 && S_ISDIR(st.st_mode)) {
            beside[ai_end - ai] = 0;
            setenv("LARECOMP_DATA_ROOT", beside, 1);
        }
    }
    // (else, the AppImage being read-only: $XDG_DATA_HOME/3dnewworld, ~/.local/share/3dnewworld by default -
    // runtime/paths.c. Until v1.3.1, when 3DWorldRecomp became 3DNewWorld, it was .../3dworldrecomp: moved to the new
    // name once, with a link left at the old one, so an earlier version started again still finds it.)
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    char dir[900], old[900];
    const char *base = xdg && *xdg == '/' ? xdg : NULL;
    if (base) snprintf(dir, sizeof dir, "%s/3dnewworld", base), snprintf(old, sizeof old, "%s/3dworldrecomp", base);
    else {
        snprintf(dir, sizeof dir, "%s/.local/share/3dnewworld", home && *home ? home : "/tmp");
        snprintf(old, sizeof old, "%s/.local/share/3dworldrecomp", home && *home ? home : "/tmp");
    }
    // (old may itself be a link - docs/linux.md: the data on the SD card -: then it's that link that moves, still
    // pointing where it did, also while it leads nowhere - the card not in at this start: a new, empty folder here
    // would have left the data on the card behind for good)
    struct stat ns, os;
    bool moved = !getenv("LARECOMP_DATA_ROOT") && lstat(dir, &ns) != 0 && lstat(old, &os) == 0 &&
                 (S_ISDIR(os.st_mode) || S_ISLNK(os.st_mode)) && rename(old, dir) == 0;
    if (moved && symlink("3dnewworld", old) != 0) {}  // (the link: relative, in the same folder)
    posix_log_to_file(dir);
    if (moved) fprintf(stderr, "[paths] the data folder %s is now %s (3DWorldRecomp became 3DNewWorld)\n", old, dir);
    require_cpu();
}

// (inside an AppImage: the binary in its mount, which stays mounted while this process lives - re-exec included)
bool plat_exe_path(char *buf, size_t size) {
#ifdef __ANDROID__
    // (the process is the system's app_process: the "program folder", where shipped resources are looked for
    // (rt_resource), is the data root, which the app fills from the APK's assets - runtime/paths.c)
    const char *root = getenv("LARECOMP_DATA_ROOT");
    return root && (size_t)snprintf(buf, size, "%s/3dworldrecomp", root) < size;
#endif
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n <= 0) return false;
    buf[n] = 0;
    return true;
}

// Our own command line, from /proc/self/cmdline (NUL-separated).
static char **self_argv(void) {
    static char buf[32768];
    static char *argv[256];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return NULL;
    buf[n] = 0;
    int k = 0;
    for (char *p = buf; p < buf + n && k < 255; p += strlen(p) + 1) argv[k++] = p;
    argv[k] = NULL;
    return argv;
}

void plat_exec(char *const argv[]) {
#ifdef __ANDROID__
    (void)argv;  // (an app's process is forked from the zygote: there is no command line to start again)
    return;
#endif
    log_handover();  // (the new program goes on in this session's log: runtime/log.c)
    if (argv) { execv(argv[0], argv); log_resume(); return; }
    char path[4096];
    char **av = self_argv();
    if (av && plat_exe_path(path, sizeof path)) execv(path, av);
    log_resume();
}

// ---- diagnostics

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

// Static runtime functions come out as the nearest guest function (plat_symbol knows exported ones only: the Makefile
// links with -rdynamic), so backtrace lines also give the offset in the executable (addr2line -fe 3dworldrecomp <offset>).
#ifdef __ANDROID__
typedef struct { void **bt; int n, max; } UnwindState;
static _Unwind_Reason_Code unwind_one(struct _Unwind_Context *ctx, void *arg) {
    UnwindState *s = arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc && s->n < s->max) s->bt[s->n++] = (void *)pc;
    return s->n < s->max ? _URC_NO_REASON : _URC_END_OF_STACK;
}
static int backtrace(void **bt, int max) {
    UnwindState s = {bt, 0, max};
    _Unwind_Backtrace(unwind_one, &s);
    return s.n;
}
#endif

void plat_print_backtrace(void) {
    void *bt[64];
    int n = backtrace(bt, 64);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    for (int i = 0; i < n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *s = plat_symbol(pc, &off);
        if (!s && ours) s = rt_host_fn_name(pc, &off);
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s && ours) fprintf(stderr, "  #%-2d %016llx %s+%llx (3dworldrecomp+%llx)\n", i, (unsigned long long)pc, s,
                               (unsigned long long)off, (unsigned long long)moff);
        else if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (%s)\n", i, (unsigned long long)pc, s, (unsigned long long)off, mod);
        else fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }  // (nested: just die)
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
#if defined(__aarch64__)
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
#else
    // x86-64 has no link register: report the return address on top of the stack (valid at function entry)
    uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP], sp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP], lr = 0;
    if (sig != SIGSEGV || (fa & ~0xFFFull) != (sp & ~0xFFFull)) lr = *(uint64_t *)(uintptr_t)sp;
#endif
    if (rt_fault_watch(fa, pc)) return;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

bool plat_guarded(void (*fn)(void *), void *arg) { fn(arg); return true; }  // (platform.h: Windows only)
