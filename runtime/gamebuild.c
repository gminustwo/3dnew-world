// Builds the game code library on the player's machine (runtime/gamebuild.h).
#include "gamebuild.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gamelib.h"
#include "gamever.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"

// From the Makefile: the flags the game code is compiled and linked with (as `make` builds it in a source checkout)
#ifndef GAMELIB_CFLAGS
#define GAMELIB_CFLAGS "-O1 -fno-strict-aliasing -fvisibility=hidden"
#endif
#ifndef GAMELIB_SHARED
#define GAMELIB_SHARED "-shared"
#endif
// ... and Android's (gamebuild_run_android): `make PLATFORM=android`'s id and flags, also from the Makefile
#ifndef GAMELIB_ID_ANDROID
#define GAMELIB_ID_ANDROID "dev"
#endif
#ifndef GAMELIB_CFLAGS_ANDROID
#define GAMELIB_CFLAGS_ANDROID "-O1 -fno-strict-aliasing -fvisibility=hidden -DGUEST_WINDOW=0x1000000000ull"
#endif
#define ANDROID_WINDOW 0x1000000000ull  // (rt.h GUEST_WINDOW on Android)
// zig has no headers of Android's C library (bionic): the game code is compiled against its musl ones, which declare
// the same for what it uses (string.h, math.h, fenv.h; no thread-locals, no C library structures - the library's
// imports are checked against the NDK build's: docs/android.md). Outline atomics would need compiler-rt's helpers
// inside the library: off (load / store-exclusive loops, as on any ARMv8). No debug info (zig cc's default has it:
// 500 MB instead of 100 to copy to the phone, and slower to build).
static const char *const ANDROID_CC_FLAGS[] = {"-target", "aarch64-linux-musl", "-fPIC", "-mno-outline-atomics", "-g0"};

// What's built: this machine's own game code (gamebuild_run), or the Android app's (gamebuild_run_android)
typedef struct {
    bool android;
    const char *lib_name, *id;  // the library's file name; its id (-DGAMELIB_ID, the .id file)
    struct { const char *name; uint64_t base; } mods[GAME_NMODULES];
} Target;

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

// ------------------------------------------------------------------ child processes
// Every one running, so that quitting mid-build ends them too (atexit) instead of leaving compilers behind.
#define MAX_PROCS 80
static pthread_mutex_t g_plock = PTHREAD_MUTEX_INITIALIZER;
static PlatProc g_procs[MAX_PROCS];
static int g_nprocs;
static bool g_quitting;

static void end_all(void) {
    pthread_mutex_lock(&g_plock);
    g_quitting = true;
    for (int i = 0; i < g_nprocs; i++) plat_proc_kill(g_procs[i]);
    g_nprocs = 0;
    pthread_mutex_unlock(&g_plock);
}

static PlatProc spawn(char **argv, const char *log) {
    pthread_mutex_lock(&g_plock);
    PlatProc p = g_quitting ? 0 : plat_spawn((const char *const *)argv, log, false);
    if (p && g_nprocs < MAX_PROCS) g_procs[g_nprocs++] = p;
    pthread_mutex_unlock(&g_plock);
    return p;
}

// plat_proc_wait without blocking, then forgotten once it has ended
static int finished(PlatProc p) {
    pthread_mutex_lock(&g_plock);
    int r = plat_proc_wait(p, false);
    if (r >= 0)
        for (int i = 0; i < g_nprocs; i++)
            if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; break; }
    pthread_mutex_unlock(&g_plock);
    return r;
}

static void stop(PlatProc p) {  // ends one that is still running, then forgotten
    pthread_mutex_lock(&g_plock);
    bool ours = false;
    for (int i = 0; i < g_nprocs; i++)
        if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; ours = true; break; }
    pthread_mutex_unlock(&g_plock);
    if (ours) plat_proc_kill(p);
}

static void sleep_ms(int ms) { plat_sleep_until_ns(plat_now_ns() + (uint64_t)ms * 1000000ull); }

static int wait_for(PlatProc p) {
    int r;
    while ((r = finished(p)) < 0) sleep_ms(20);
    return r;
}

// ------------------------------------------------------------------ argument lists
typedef struct { char **v; int n, cap; } Args;
static void add(Args *a, const char *s) {
    if (a->n + 2 > a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->v = (char **)realloc(a->v, sizeof *a->v * a->cap);
    }
    a->v[a->n++] = strdup(s);
    a->v[a->n] = NULL;
}
static void add_split(Args *a, const char *flags) {  // (space-separated, no quoting)
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", flags);
    for (char *t = strtok(buf, " "); t; t = strtok(NULL, " ")) add(a, t);
}
static void args_free(Args *a) {
    for (int i = 0; i < a->n; i++) free(a->v[i]);
    free(a->v);
    memset(a, 0, sizeof *a);
}

// ------------------------------------------------------------------ the tools
typedef struct {
    char gen[1100], gen_script[1100];  // generator: 3dwgen, or (source checkout) the venv's python + tools/gen.py
    char cc[1100];                     // compiler: zig (as `zig cc`), or LARECOMP_CC / clang
    bool zig;
    char inc[1100], entry[1100], hle[1100];  // headers the game code includes, tools/gamelib_entry.c, HLE names
#ifdef _WIN32
    char implib[1100];  // the .exe's import library (the runtime functions the game code calls)
    char zig_rt[1100];  // the release's zig: its runtime built ahead of time (zig/rt, tools/zig_slim.sh), "" = none
#endif
} Tools;

static bool file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static bool find_tools(Tools *t) {
    memset(t, 0, sizeof *t);
    const char *e = getenv("LARECOMP_GEN");
    if (e && *e) snprintf(t->gen, sizeof t->gen, "%s", e);
    // (gen_window.py: gen.py for any guest window - this machine's, as gen.py, or Android's; 3dwgen is frozen from it)
    else if (!rt_resource("3dwgen" SEP "3dwgen" PLAT_EXE_SUFFIX, NULL, t->gen, sizeof t->gen) &&
             !(rt_resource(NULL, "tools/" PLAT_VENV_PYTHON, t->gen, sizeof t->gen) &&
               rt_resource(NULL, "tools/gen_window.py", t->gen_script, sizeof t->gen_script)))
        return false;
    e = getenv("LARECOMP_CC");
    if (e && *e) snprintf(t->cc, sizeof t->cc, "%s", e);
    else if (rt_resource("zig" SEP "zig" PLAT_EXE_SUFFIX, NULL, t->cc, sizeof t->cc)) t->zig = true;
#ifndef _WIN32
    else if (rt_dev_mode() && file_exists("/usr/bin/clang")) snprintf(t->cc, sizeof t->cc, "/usr/bin/clang");
#endif
    else return false;
    if (!rt_resource("gamelib-src" SEP "cpu.h", "runtime/cpu.h", t->inc, sizeof t->inc) ||
        !rt_resource("gamelib-src" SEP "gamelib_entry.c", "tools/gamelib_entry.c", t->entry, sizeof t->entry) ||
        !rt_resource("gamelib-src" SEP "hle_symbols.txt", "runtime/hle/hle_symbols.txt", t->hle, sizeof t->hle))
        return false;
    char *s = strrchr(t->inc, '/'), *b = strrchr(t->inc, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
#ifdef _WIN32
    if (!rt_resource("3dworldrecomp.dll.a", "build/3dworldrecomp.dll.a", t->implib, sizeof t->implib)) return false;
    t->zig_rt[0] = 0;
    if (t->zig && rt_resource("zig" SEP "rt" SEP "link.rsp", NULL, t->zig_rt, sizeof t->zig_rt)) {
        char *s = strrchr(t->zig_rt, '/'), *b = strrchr(t->zig_rt, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        else t->zig_rt[0] = 0;
    }
#endif
    return true;
}

static void compiler(Args *a, const Tools *t) {
    add(a, t->cc);
    if (t->zig) add(a, "cc");
}

// ------------------------------------------------------------------ generator progress (its log)
typedef struct {
    const char *name;
    char log[1100], out[1100];
    PlatProc p;
    int exit;                // -1 while running
    int files;               // chunk files written so far (complete)
    unsigned long long ci, n;  // functions written / all
    // functions written when file k (1-based) was, +1 (0: not seen): file k holds fns_after[k] - fns_after[k - 1] of
    // them - 0 or 1 for a file of one big function (tools/gen.py --big-fn; its count was taken before the file before)
    unsigned fns_after[4096];
} Gen;

static void read_gen_log(Gen *g) {
    FILE *f = fopen(g->log, "rb");
    if (!f) return;
    static char buf[1 << 16];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long from = size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0;
    fseek(f, from, SEEK_SET);
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *last = NULL;
    unsigned long long ci, all;
    int files;
    for (const char *p = strstr(buf, ": progress "); p; p = strstr(p + 1, ": progress ")) {
        last = p;
        if (sscanf(p, ": progress %llu/%llu files %d", &ci, &all, &files) == 3 && files >= 1 && files < 4096)
            g->fns_after[files] = (unsigned)ci + 1;
    }
    if (last && sscanf(last, ": progress %llu/%llu files %d", &ci, &all, &files) == 3) {
        g->ci = ci, g->n = all;
        if (files > g->files) g->files = files;
    }
}

static void log_tail(const char *path, char *out, size_t n) {  // the last line of a log (an error message)
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[4096];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
    size_t k = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[k] = 0;
    while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
    char *nl = strrchr(buf, '\n');
    snprintf(out, n, "%s", nl ? nl + 1 : buf);
}

// The compiler's or linker's own error lines (the first four), after a failure that stays: the last line alone is
// often just "1 error generated." (issue #21: a header missing from the macOS app's compiler). The home folder is
// written ~ (%USERPROFILE% on Windows), so the account's name isn't in the log.
static void log_errors(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    const char *home = getenv("HOME"), *as = "~";
#ifdef _WIN32
    if (getenv("USERPROFILE")) home = getenv("USERPROFILE"), as = "%USERPROFILE%";
#endif
    size_t hl = home ? strlen(home) : 0;
    char line[600], out[800];
    for (int n = 0; n < 4 && fgets(line, sizeof line, f);) {
        if (!strstr(line, "error:")) continue;
        line[strcspn(line, "\r\n")] = 0;
        size_t o = 0;
        for (const char *p = line; *p && o < sizeof out - 16;) {
            if (hl > 1 && strncmp(p, home, hl) == 0) o += (size_t)snprintf(out + o, sizeof out - o, "%s", as), p += hl;
            else out[o++] = *p++;
        }
        out[o] = 0;
        LOG("[gamebuild]   %s\n", out);
        n++;
    }
    fclose(f);
}

// ------------------------------------------------------------------ compiling
typedef struct {
    char src[1100], obj[1100], log[1100];
    unsigned long long bytes;
    int tries;  // compiles started again after a failure
    bool heavy;    // one big function: compiled before the files queued ahead of it (gamebuild_run)
    bool started;  // its compile was started
} Unit;

typedef struct {
    Unit *u;
    int n, cap;
} Units;

static void add_unit(Units *us, const char *src, const char *work, const char *stem) {
    if (us->n == us->cap) {
        us->cap = us->cap ? us->cap * 2 : 64;
        us->u = (Unit *)realloc(us->u, sizeof *us->u * us->cap);
    }
    Unit *u = &us->u[us->n++];
    snprintf(u->src, sizeof u->src, "%s", src);
    snprintf(u->obj, sizeof u->obj, "%s" SEP "%s.o", work, stem);
    snprintf(u->log, sizeof u->log, "%s" SEP "%s.log", work, stem);
    u->tries = 0;
    u->heavy = u->started = false;
    struct stat st;
    u->bytes = stat(src, &st) == 0 ? (unsigned long long)st.st_size : 0;
}

static int unit_by_obj(const void *a, const void *b) {
    return strcmp(((const Unit *)a)->obj, ((const Unit *)b)->obj);
}

int gamebuild_x86_level(void) {
#if defined(__x86_64__)
    static int level;
    if (!level) {
        const char *e = getenv("LARECOMP_CPU_LEVEL");
        __builtin_cpu_init();
        level = e && atoi(e) == 2 ? 2
              : __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi2") ? 3 : 2;
    }
    return level;
#else
    return 0;
#endif
}

const char *gamebuild_expected_id(const char *game_dir) {
    static __thread char id[96];
    int v = game_dir ? gamever_of_dir(game_dir) : GAMEVER_122;
    snprintf(id, sizeof id, "%s%s%s%s", GAMELIB_ID, gamebuild_x86_level() == 2 ? "-v2" : "", v > 0 ? "-g" : "",
             v > 0 ? g_game_versions[v].name : "");
    return id;
}

// The flags the game code was built with (GAMELIB_CFLAGS, part of its id) - on a CPU without AVX2 its x86-64-v3
// becomes x86-64-v2 (gamebuild_x86_level). zig cc reads -march=<cpu> with its own CPU names (x86_64_v3) and takes
// "-<feature>" off the end, so x86-64-v3 would be CPU "x86": the same CPU as -mcpu there.
static void add_cflags(Args *a, const Tools *t) {
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", GAMELIB_CFLAGS);
    for (char *f = strtok(buf, " "); f; f = strtok(NULL, " ")) {
        static char v2[] = "-march=x86-64-v2";
        if (!strcmp(f, "-march=x86-64-v3") && gamebuild_x86_level() == 2) f = v2;
        if (t->zig && !strncmp(f, "-march=", 7)) {
            char cpu[128];
            snprintf(cpu, sizeof cpu, "-mcpu=%s", f + 7);
            for (char *c = cpu + 6; *c; c++) if (*c == '-') *c = '_';
            add(a, cpu);
        } else {
            add(a, f);
        }
    }
}

static PlatProc start_compile(const Tools *t, const Target *tg, const Unit *u) {
    Args a = {0};
    compiler(&a, t);
    if (tg->android) {
        for (size_t i = 0; i < sizeof ANDROID_CC_FLAGS / sizeof *ANDROID_CC_FLAGS; i++) add(&a, ANDROID_CC_FLAGS[i]);
        add_split(&a, GAMELIB_CFLAGS_ANDROID);
    } else {
        add_cflags(&a, t);
        // No debug info (as for Android): zig cc adds it by default (CodeView on Windows, DWARF elsewhere), a sixth of
        // each compile's time and three quarters of its object, all of it dropped or unused (the link keeps none; crash
        // reports name game functions from their own table: runtime/dispatch.c). The machine code is the same (in
        // PrimeRecomp, 2026-12-10: all but one function of 145,000 - debug info nudges clang's register choices).
        add(&a, "-g0");
    }
    char inc[1200], id[64];
    snprintf(inc, sizeof inc, "-I%s", t->inc);
    add(&a, inc);
    snprintf(id, sizeof id, "-DGAMELIB_ID=\"%s\"", tg->id);
    add(&a, id);
    add(&a, "-c");
    static int flaky = -1;  // (test) LARECOMP_GAMEBUILD_FLAKY=1: each file's first compile fails (the retry)
    if (flaky < 0) flaky = getenv("LARECOMP_GAMEBUILD_FLAKY") != NULL;
    add(&a, flaky && u->tries == 0 ? "flaky_test_missing.c" : u->src);
    add(&a, "-o");
    add(&a, u->obj);
    PlatProc p = spawn(a.v, u->log);
    args_free(&a);
    return p;
}

// ------------------------------------------------------------------ linking for Android
// The library is linked by zig's own lld against two empty stand-ins made here: "libmain.so" (the app's runtime -
// `make PLATFORM=android` links the game code against the real one, which is where the runtime functions it calls
// are found when the app loads it) and Android's "libc.so". Only their names go into the library (as what it needs);
// its other symbols are left to be found there when the app loads it.
static bool android_stubs(const Tools *t, const char *work) {
    char src[1100], obj[1100], log[1100];
    snprintf(src, sizeof src, "%s" SEP "stub.c", work);
    snprintf(obj, sizeof obj, "%s" SEP "stub.o", work);
    snprintf(log, sizeof log, "%s" SEP "stub.log", work);
    FILE *f = fopen(src, "wb");
    if (!f) return false;
    fputs("typedef int stub_unused;\n", f);  // (an empty translation unit: an object with no symbols)
    fclose(f);
    Args a = {0};
    compiler(&a, t);
    add(&a, "-target");
    add(&a, ANDROID_CC_FLAGS[1]);
    add(&a, "-c");
    add(&a, src);
    add(&a, "-o");
    add(&a, obj);
    PlatProc p = spawn(a.v, log);
    args_free(&a);
    bool ok = p && wait_for(p) == 0;
    static const char *const names[][2] = {{"libmain.so", "stub_main.so"}, {"libc.so", "stub_c.so"}};
    for (int i = 0; i < 2 && ok; i++) {
        char out[1100];
        snprintf(out, sizeof out, "%s" SEP "%s", work, names[i][1]);
        add(&a, t->cc);
        add(&a, "ld.lld");
        add(&a, "-shared");
        add(&a, "-soname");
        add(&a, names[i][0]);
        add(&a, "-o");
        add(&a, out);
        add(&a, obj);
        p = spawn(a.v, log);
        args_free(&a);
        ok = p && wait_for(p) == 0;
    }
    if (!ok) {
        char last[300];
        log_tail(log, last, sizeof last);
        LOG("[gamebuild] for Android: the stand-in libraries failed: %s\n", last);
        log_errors(log);
    }
    return ok;
}

// The link itself, as the NDK's clang links it for Android 11+ (API 30): bound at load, read-only after relocation,
// GNU hash, 16 KB pages (Android 15's), relative relocations packed (Android's RELR tags, API 28+), the unwind table's
// index (crash backtraces)
static void android_link_args(Args *a, const Tools *t, const char *work, const char *at, const char *tmp) {
    static const char *const flags[] = {"-shared", "-z", "now", "-z", "relro", "-z", "noexecstack",
                                        "--hash-style=gnu", "-z", "max-page-size=16384", "--build-id=sha1",
                                        "--pack-dyn-relocs=relr", "--use-android-relr-tags", "--eh-frame-hdr"};
    add(a, t->cc);
    add(a, "ld.lld");
    for (size_t i = 0; i < sizeof flags / sizeof *flags; i++) add(a, flags[i]);
    add(a, "-o");
    add(a, tmp);
    add(a, at);
    char p[1100];
    snprintf(p, sizeof p, "%s" SEP "stub_main.so", work);
    add(a, p);
    snprintf(p, sizeof p, "%s" SEP "stub_c.so", work);
    add(a, p);
}

// ------------------------------------------------------------------ the build
static bool build(const char *game_dir, const char *out_dir, const Target *tg, const GameBuildOpts *o, char *why,
                  size_t why_size) {
    uint64_t t0 = plat_now_ns();
    static bool registered;
    if (!registered) registered = true, atexit(end_all);
    Tools t;
    if (!find_tools(&t)) {
        snprintf(why, why_size, "the game code builder is missing from this copy of 3DNewWorld");
        return false;
    }
    if (tg->android && !t.zig) {  // (its linker and its musl headers: LARECOMP_CC's compiler has neither)
        snprintf(why, why_size, "building for Android needs 3DNewWorld's own compiler (zig)");
        return false;
    }
    char work[1100], lib[1100], tmp[1100], idname[64];
    snprintf(work, sizeof work, "%s" SEP ".gamebuild", out_dir);
    snprintf(lib, sizeof lib, "%s" SEP "%s", out_dir, tg->lib_name);
    snprintf(tmp, sizeof tmp, "%s" SEP "%s.tmp", work, tg->lib_name);
    snprintf(idname, sizeof idname, "%s.id", tg->lib_name);
    rt_remove_game_file(out_dir, ".gamebuild");
    rt_remove_game_file(out_dir, tg->lib_name);
    rt_remove_game_file(out_dir, idname);
    mkdir(work, 0755);
    if (t.zig) {  // its caches in the work folder too (deleted below), not ~/.cache: hundreds of MB, used once
        char zc[1200];
        snprintf(zc, sizeof zc, "%s" SEP "zig-cache", work);
#ifdef _WIN32
        _putenv_s("ZIG_GLOBAL_CACHE_DIR", zc);
        _putenv_s("ZIG_LOCAL_CACHE_DIR", zc);
#else
        setenv("ZIG_GLOBAL_CACHE_DIR", zc, 1);
        setenv("ZIG_LOCAL_CACHE_DIR", zc, 1);
#endif
    }
    LOG("[gamebuild] %sgenerator %s%s%s, compiler %s%s, %d jobs\n", tg->android ? "for Android (" GAMELIB_ID_ANDROID "): " : "",
        t.gen, t.gen_script[0] ? " " : "", t.gen_script, t.cc, t.zig ? " cc" : "", o->jobs);

    // 1. the generator, every module at once; their finished files are compiled while it goes on
    Gen gens[GAME_NMODULES] = {0};
    char base[GAME_NMODULES][24];
    bool ok = true;
    for (int i = 0; i < GAME_NMODULES && ok; i++) {
        Gen *g = &gens[i];
        g->name = tg->mods[i].name;
        snprintf(base[i], sizeof base[i], "0x%llx", (unsigned long long)tg->mods[i].base);
        g->exit = -1;
        snprintf(g->log, sizeof g->log, "%s" SEP "gen_%s.log", work, g->name);
        snprintf(g->out, sizeof g->out, "%s" SEP "%s", work, g->name);
        char nso[1100];
        snprintf(nso, sizeof nso, "%s" SEP "exefs" SEP "%s", game_dir, g->name);
        Args a = {0};
        add(&a, t.gen);
        if (t.gen_script[0]) add(&a, t.gen_script);
        add(&a, g->name);
        add(&a, nso);
        add(&a, base[i]);
        add(&a, g->out);
        if (!strcmp(g->name, "sdk")) { add(&a, "--hle"); add(&a, t.hle); }
        if (tg->android) { add(&a, "--simd"); add(&a, "asm"); }  // (arm64: the guest's FP / SIMD as inline asm)
        g->p = spawn(a.v, g->log);
        args_free(&a);
        if (!g->p) { snprintf(why, why_size, "the game code builder didn't start"); ok = false; }
    }

    Units units = {0};
    int queued[GAME_NMODULES] = {0};  // chunk files of each module put in units so far
    bool tables[GAME_NMODULES] = {0};
    int next = 0, jobs = o->jobs < 1 ? 1 : o->jobs > 64 ? 64 : o->jobs;
    struct { PlatProc p; int unit; uint64_t t; } run[64];
    int nrun = 0;
    unsigned long long done_bytes = 0;
    // (for the log: when each step ran, in ns since t0)
    uint64_t gen_end[GAME_NMODULES] = {0}, first_compile = 0, last_compile = 0, compile_sum = 0, longest = 0;
    char longest_name[64] = "-";
    int heavy_n = 0;  // files of one big function (compiled first)
    double shown = 0;
    {
        add_unit(&units, t.entry, work, "gamelib_entry");
    }
    while (ok) {
        // generator progress, newly finished files
        bool gens_done = true;
        double gen_frac = 0;
        unsigned long long written = 0;
        for (int i = 0; i < GAME_NMODULES; i++) {
            Gen *g = &gens[i];
            if (g->exit < 0) {
                read_gen_log(g);
                int r = finished(g->p);
                if (r >= 0) {
                    g->exit = r;
                    gen_end[i] = plat_now_ns() - t0;
                    read_gen_log(g);
                    if (r != 0) {
                        char last[300];
                        log_tail(g->log, last, sizeof last);
                        LOG("[gamebuild] generator (%s) failed: %s\n", g->name, last);
                        snprintf(why, why_size, "the game code couldn't be prepared");
                        ok = false;
                    }
                }
            }
            if (g->exit != 0) gens_done = false;
            for (; queued[i] < g->files; queued[i]++) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_%03d", g->name, queued[i]);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem);
                int k = queued[i] + 1;  // (its progress line's file count)
                unsigned before = k == 1 ? 1 : k - 1 < 4096 ? g->fns_after[k - 1] : 0, after = k < 4096 ? g->fns_after[k] : 0;
                if (before && after && after - before <= 1) units.u[units.n - 1].heavy = true, heavy_n++;
            }
            if (g->exit == 0 && !tables[i]) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_table", g->name);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem);
                tables[i] = true;
            }
            gen_frac += (g->exit == 0 ? 1.0 : g->n ? (double)g->ci / (double)g->n : 0) / GAME_NMODULES;
        }
        if (!ok) break;
        for (int k = 0; k < units.n; k++) written += units.u[k].bytes;

        // compiles: files of one big function first, the biggest first, then the rest in order (next: the first not
        // started). One such function can take longer than a file of hundreds: Origami King's main_411.c, 133 s, waited
        // 70 s behind 400 files and was the setup's last two minutes (2026-12-10, 32 compiles at once); taken in order
        // of writing, it still came after 200 others of one function (the generator writes all of main's in 6 s).
        while (nrun < jobs && next < units.n) {
            int pick = next;
            for (int k = next; k < units.n; k++) {
                const Unit *c = &units.u[k], *b = &units.u[pick];
                if (c->heavy && !c->started && (!b->heavy || c->bytes > b->bytes)) pick = k;
            }
            PlatProc p = start_compile(&t, tg, &units.u[pick]);
            if (!p) { snprintf(why, why_size, "the compiler didn't start"); ok = false; break; }
            units.u[pick].started = true;
            run[nrun].p = p, run[nrun].unit = pick, run[nrun].t = plat_now_ns() - t0;
            if (pick > 0 && !first_compile) first_compile = run[nrun].t;  // (the first generated file's)
            nrun++;
            while (next < units.n && units.u[next].started) next++;
        }
        for (int k = 0; k < nrun; k++) {
            int r = finished(run[k].p);
            if (r < 0) continue;
            Unit *u = &units.u[run[k].unit];
            if (r != 0) {
                char last[300];
                log_tail(u->log, last, sizeof last);
                // Four more tries before the setup fails: compilers crash at random on CPUs that are unstable under
                // full load (fresh setups on an i9-14900K, 32 compiles at once: about one compile in a hundred
                // crashed - access violations at random addresses, or clang's crash report, which ends in a row of
                // asterisks - and twice in a row on one file once; every such file then compiled cleanly).
                bool crashed = last[0] == '*' || strstr(last, "<unknown module>");
                if (u->tries < 4) {
                    u->tries++;
                    LOG("[gamebuild] compiling %s failed (%s), trying again (%d of 4)\n", u->src,
                        crashed ? "the compiler crashed" : last, u->tries);
                    PlatProc p = start_compile(&t, tg, u);
                    if (p) { run[k].p = p, run[k].t = plat_now_ns() - t0; continue; }
                }
                LOG("[gamebuild] compiling %s failed: %s\n", u->src, crashed ? "the compiler crashed" : last);
                log_errors(u->log);
                snprintf(why, why_size, "the game code didn't compile");
                ok = false;
            }
            done_bytes += u->bytes;
            uint64_t now = plat_now_ns() - t0, took = now - run[k].t;
            if (run[k].unit > 0) {  // (unit 0 is the shipped entry file: not timed, not removed)
                compile_sum += took, last_compile = now;
                if (took > longest) {
                    const char *b = strrchr(u->src, SEP[0]);
                    longest = took;
                    snprintf(longest_name, sizeof longest_name, "%s", b ? b + 1 : u->src);
                }
                remove(u->src);  // (generated C, done with: not kept)
            }
            run[k--] = run[--nrun];
        }
        if (!ok) break;
        if (gens_done && next == units.n && nrun == 0) break;

        // progress: the generator's share (its functions written), the compiler's (bytes of C compiled, of an
        // estimate of all of it while the generator still writes)
        double est_total = gens_done ? (double)written : gen_frac > 0.02 ? (double)written / gen_frac : 0;
        double comp_frac = est_total > 0 ? (double)done_bytes / est_total : 0;
        if (comp_frac > 1) comp_frac = 1;
        double f = 0.2 * gen_frac + 0.75 * comp_frac;
        double secs = (double)(plat_now_ns() - t0) / 1e9;
        if (gen_frac == 0) f = 0.05 * (secs / (secs + 20));  // (the generator's first pass: no count yet)
        if (f > shown) shown = f;
        if (o->progress) o->progress(shown, gen_frac < 1 && !gens_done ? "Reading the game code..." : "Recompiling...");
        sleep_ms(50);
    }
    for (int k = 0; k < nrun; k++) stop(run[k].p);  // (a failure: the rest is of no use - the failure shows at once)
    for (int i = 0; i < GAME_NMODULES; i++)
        if (gens[i].p && gens[i].exit < 0) stop(gens[i].p);

    // 2. link
    uint64_t link_start = plat_now_ns();
    if (ok) {
        if (o->progress) o->progress(shown > 0.95 ? shown : 0.95, "Finishing...");
        char rsp[1100], log[1100];
        snprintf(rsp, sizeof rsp, "%s" SEP "link.rsp", work);
        snprintf(log, sizeof log, "%s" SEP "link.log", work);
        // in name order, not the order the files were compiled in (which the generators' timing decides): the same
        // game code makes the same library, so a crash's offset in it means the same function in every player's
        qsort(units.u, units.n, sizeof *units.u, unit_by_obj);
        FILE *f = fopen(rsp, "wb");
        if (f) {
            for (int k = 0; k < units.n; k++) {  // (forward slashes: the response file's backslashes are escapes)
                fputc('"', f);
                for (const char *c = units.u[k].obj; *c; c++) fputc(*c == '\\' ? '/' : *c, f);
                fputs("\"\n", f);
            }
            fclose(f);
        }
        Args a = {0};
        char at[1200];
        snprintf(at, sizeof at, "@%s", rsp);
        if (tg->android) {
            android_link_args(&a, &t, work, at, tmp);
        } else
#ifdef _WIN32
        if (t.zig_rt[0]) {  // the linker itself, with the runtime built ahead of time (its flags and libraries: link.rsp)
            char opt[1200];
            add(&a, t.cc);
            add(&a, "lld-link");
            snprintf(opt, sizeof opt, "@%s" SEP "link.rsp", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-LIBPATH:%s", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-OUT:%s", tmp);
            add(&a, opt);
            add(&a, at);
            add(&a, t.implib);
        } else
#endif
        {
            compiler(&a, &t);
            add_split(&a, GAMELIB_SHARED);
            add(&a, "-o");
            add(&a, tmp);
            add(&a, at);
#ifdef _WIN32
            add(&a, t.implib);
#endif
        }
        // (Android: its stand-in libraries first - android_link_args)
        PlatProc p = f && (!tg->android || android_stubs(&t, work)) ? spawn(a.v, log) : 0;
        args_free(&a);
        int r = p ? wait_for(p) : 255;
        if (r != 0) {
            char last[300];
            log_tail(log, last, sizeof last);
            LOG("[gamebuild] linking failed: %s\n", last);
            log_errors(log);
            snprintf(why, why_size, "the game code didn't link");
            ok = false;
        }
    }
    if (ok) {
        remove(lib);
        char idp[1100];
        snprintf(idp, sizeof idp, "%s.id", lib);
        FILE *f = NULL;
        const char *id = tg->android ? gamebuild_android_id(game_dir) : gamebuild_expected_id(game_dir);
        if (rename(tmp, lib) != 0 || !(f = fopen(idp, "wb")) || fprintf(f, "%s\n", id) < 0) {
            snprintf(why, why_size, "the game code couldn't be saved");
            ok = false;
        }
        if (f) fclose(f);
    }
    double link_secs = (double)(plat_now_ns() - link_start) / 1e9;
    rt_remove_game_file(out_dir, ".gamebuild");  // the C, the objects, the logs
    LOG("[gamebuild] %s%s in %.0fs\n", tg->android ? "for Android: " : "", ok ? "done" : "failed",
        (double)(plat_now_ns() - t0) / 1e9);
    if (ok) {  // where the time went (a slow setup's log shows which step)
        char gens_s[200] = "";
        for (int i = 0, n = 0; i < GAME_NMODULES; i++)
            n += snprintf(gens_s + n, sizeof gens_s - n, "%s%s %.1f s", i ? ", " : "", gens[i].name,
                          (double)gen_end[i] / 1e9);
        LOG("[gamebuild] generator done at: %s; %d files compiled from %.1f s to %.1f s (%d of one function first; %.0f s "
            "of compiling, longest %.1f s: %s); linked in %.1f s\n", gens_s, units.n - 1, (double)first_compile / 1e9,
            (double)last_compile / 1e9, heavy_n, (double)compile_sum / 1e9, (double)longest / 1e9, longest_name,
            link_secs);
    }
    free(units.u);
    if (ok && o->progress) o->progress(1, "Finishing...");
    return ok;
}

bool gamebuild_run(const char *game_dir, const GameBuildOpts *o, char *why, size_t why_size) {
    Target tg = {false, GAMELIB_NAME, GAMELIB_ID, GAME_MODULES};
    return build(game_dir, game_dir, &tg, o, why, why_size);
}

bool gamebuild_run_android(const char *game_dir, const char *out_dir, const GameBuildOpts *o, char *why,
                           size_t why_size) {
    Target tg = {true, "3dwgame.so", GAMELIB_ID_ANDROID, {{"main", ANDROID_WINDOW}, {"sdk", ANDROID_WINDOW + 0x6000000ull}}};
    mkdir(out_dir, 0755);
    return build(game_dir, out_dir, &tg, o, why, why_size);
}

// (as gamebuild_expected_id: the game version after it, "-g1.0.0" for 1.0.0's main - what the Android app expects of
// these game files, the same function there)
const char *gamebuild_android_id(const char *game_dir) {
    static __thread char id[96];
    int v = game_dir ? gamever_of_dir(game_dir) : GAMEVER_122;
    snprintf(id, sizeof id, "%s%s%s", GAMELIB_ID_ANDROID, v > 0 ? "-g" : "", v > 0 ? g_game_versions[v].name : "");
    return id;
}
