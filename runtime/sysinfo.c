// The machine in the log (runtime/sysinfo.h)
#include <SDL3/SDL_cpuinfo.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform.h"
#include "rt.h"
#include "sysinfo.h"
#include "log.h"

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#else
#include <sys/stat.h>
#include <sys/utsname.h>
#endif
#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <jni.h>
#include <sys/system_properties.h>
#endif
#if defined(__x86_64__) && !defined(__APPLE__)
#include <cpuid.h>
#endif

static void trim(char *s) {
    size_t n = strlen(s), i = 0;
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '"')) s[--n] = 0;
    while (s[i] == ' ' || s[i] == '\t' || s[i] == '"') i++;
    if (i) memmove(s, s + i, n - i + 1);
}

#if defined(__x86_64__) && !defined(__APPLE__)
static void cpu_brand(char *out, size_t n) {  // (the CPUID brand string)
    unsigned r[12] = {0};
    for (unsigned i = 0; i < 3; i++)
        if (!__get_cpuid(0x80000002 + i, &r[i * 4], &r[i * 4 + 1], &r[i * 4 + 2], &r[i * 4 + 3])) return;
    char b[49] = {0};
    memcpy(b, r, 48);
    trim(b);
    snprintf(out, n, "%s", b);
}
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
// the value of "key" in a "key: value" / "key=value" file (/proc/meminfo, /proc/cpuinfo, /etc/os-release)
static int file_value(const char *path, const char *key, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[512];
    size_t kl = strlen(key);
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        if (strncmp(line, key, kl)) continue;
        char *p = line + kl;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != ':' && *p != '=') continue;
        snprintf(out, n, "%s", p + 1);
        trim(out);
        found = 1;
    }
    fclose(f);
    return found;
}

static double meminfo_gb(const char *key) {
    char v[64];
    return file_value("/proc/meminfo", key, v, sizeof v) ? strtod(v, NULL) / 1048576.0 : 0;  // (kB)
}
#endif

#ifdef __ANDROID__
static void prop(const char *name, char *out) {  // (out: PROP_VALUE_MAX)
    out[0] = 0;
    __system_property_get(name, out);
}

static int jex(JNIEnv *env) {
    if (!(*env)->ExceptionCheck(env)) return 0;
    (*env)->ExceptionClear(env);
    return 1;
}

// ApplicationExitInfo (Android 11+) for this app's last process: why it ended. Logged here, and added to the end of
// the session before's log when it is that session's (its time at or after the log's last write), so the log a
// player attaches says it.
static int g_exit_reason = -1, g_exit_status;
static long long g_exit_time;
long long sysinfo_last_exit_time(void) { return g_exit_time; }  // (seconds, as time())
int sysinfo_last_exit(int *status) {  // (its reason, -1: not known - runtime/nvn/vulkan/gpu_driver.c)
    *status = g_exit_status;
    return g_exit_reason;
}
static void last_exit(void) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env || (*env)->PushLocalFrame(env, 32) < 0) return;
    jobject act = (jobject)SDL_GetAndroidActivity();
    jclass ctx = (*env)->FindClass(env, "android/content/Context");
    jclass amc = (*env)->FindClass(env, "android/app/ActivityManager");
    jclass lc = (*env)->FindClass(env, "java/util/List");
    jclass ic = (*env)->FindClass(env, "android/app/ApplicationExitInfo");
    if (jex(env) || !act || !ctx || !amc || !lc || !ic) goto out;
    jmethodID gss = (*env)->GetMethodID(env, ctx, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jmethodID hist = (*env)->GetMethodID(env, amc, "getHistoricalProcessExitReasons", "(Ljava/lang/String;II)Ljava/util/List;");
    jmethodID size = (*env)->GetMethodID(env, lc, "size", "()I"), get = (*env)->GetMethodID(env, lc, "get", "(I)Ljava/lang/Object;");
    jmethodID reason = (*env)->GetMethodID(env, ic, "getReason", "()I"), status = (*env)->GetMethodID(env, ic, "getStatus", "()I");
    jmethodID stamp = (*env)->GetMethodID(env, ic, "getTimestamp", "()J"), rss = (*env)->GetMethodID(env, ic, "getRss", "()J");
    jmethodID imp = (*env)->GetMethodID(env, ic, "getImportance", "()I");
    jmethodID desc = (*env)->GetMethodID(env, ic, "getDescription", "()Ljava/lang/String;");
    if (jex(env)) goto out;
    jobject am = (*env)->CallObjectMethod(env, act, gss, (*env)->NewStringUTF(env, "activity"));
    if (jex(env) || !am) goto out;
    jobject list = (*env)->CallObjectMethod(env, am, hist, NULL, 0, 1);
    if (jex(env) || !list || (*env)->CallIntMethod(env, list, size) < 1) goto out;
    jobject info = (*env)->CallObjectMethod(env, list, get, 0);
    if (jex(env) || !info) goto out;
    int r = (*env)->CallIntMethod(env, info, reason), st = (*env)->CallIntMethod(env, info, status);
    long long ts = (*env)->CallLongMethod(env, info, stamp), kb = (*env)->CallLongMethod(env, info, rss);
    int im = (*env)->CallIntMethod(env, info, imp);
    g_exit_reason = r, g_exit_status = st, g_exit_time = ts / 1000;
    jstring js = (jstring)(*env)->CallObjectMethod(env, info, desc);
    if (jex(env)) goto out;
    char d[200] = "";
    if (js) {
        const char *c = (*env)->GetStringUTFChars(env, js, NULL);
        if (c) snprintf(d, sizeof d, " (%s)", c), (*env)->ReleaseStringUTFChars(env, js, c);
    }
    static const char *const why[] = {"no reason given", "it exited itself", "a signal", "low memory - Android freed it",
                                      "a crash (Java)", "a crash", "not responding (ANR)", "it failed to start",
                                      "a permission change", "using too many resources", "the user (force stop)",
                                      "the user", "something it depends on ended", "other", "frozen",
                                      "an app state change", "an app update"};
    char sig[24] = "";
    if (r == 2) snprintf(sig, sizeof sig, " %d", st);
    time_t t = (time_t)(ts / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    char line[512];
    snprintf(line, sizeof line, "the session before ended at %02d:%02d:%02d on %04d-%02d-%02d: %s%s%s; it was using %.1f GB, %s\n",
             tm.tm_hour, tm.tm_min, tm.tm_sec, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             r >= 0 && r < (int)(sizeof why / sizeof *why) ? why[r] : "reason ?", sig, d, kb / 1048576.0,
             im <= 100 ? "in the foreground" : im <= 230 ? "visible" : "in the background");
    LOG("[last session] %s", line);
    char prev[1100];  // (the session before's log: runtime/log.c)
    if (!log_previous(prev, sizeof prev)) goto out;
    struct stat sb;
    if (stat(prev, &sb) || (long long)sb.st_mtime > ts / 1000 + 5) goto out;  // (an older session's: not that log's)
    FILE *f = fopen(prev, "a");
    if (f) fprintf(f, "[last session] (from Android, at the next start) %s", line), fclose(f);
out:
    jex(env);
    (*env)->PopLocalFrame(env, NULL);
}
#endif

// This process's memory in use and the system's free memory, in GB (0 where unknown): for progress lines that must
// show whether memory ran out (issue #35: a phone's shader pre-load ended by a kill signal at 98%, twice)
void sysinfo_memory(double *proc_gb, double *free_gb) {
    *proc_gb = *free_gb = 0;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pm = {.cb = sizeof pm};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm)) *proc_gb = pm.WorkingSetSize / 1073741824.0;
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) *free_gb = ms.ullAvailPhys / 1073741824.0;
#elif defined(__APPLE__)
    mach_task_basic_info_data_t ti;
    mach_msg_type_number_t cnt = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&ti, &cnt) == KERN_SUCCESS)
        *proc_gb = ti.resident_size / 1073741824.0;
    vm_statistics64_data_t vs;
    cnt = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &cnt) == KERN_SUCCESS)
        *free_gb = (double)(vs.free_count + vs.inactive_count) * vm_page_size / 1073741824.0;
#else
    char v[64];
    if (file_value("/proc/self/status", "VmRSS", v, sizeof v)) *proc_gb = strtod(v, NULL) / 1048576.0;  // (kB)
    *free_gb = meminfo_gb("MemAvailable");
#endif
}

// The environment variables that change what runs: 3DNewWorld's own switches and the graphics drivers' (Mesa, Intel,
// RADV, the Vulkan loader). A report's log then shows whether a variable the player was asked to set reached the game
// (issue #22: a test whose variable never arrived read as "it didn't help"). The home folder is written ~
// (%USERPROFILE% on Windows), so the account's name isn't in the log.
#ifdef _WIN32
#define ENVIRON _environ
#else
extern char **environ;
#define ENVIRON environ
#endif
static void env_log(void) {
    static const char *const prefixes[] = {"LARECOMP_", "MESA_", "INTEL_", "ANV_", "RADV_", "AMD_", "ACO_", "VK_", "DXVK_", "SDL_"};
    const char *home = getenv("HOME"), *as = "~";
#ifdef _WIN32
    if (getenv("USERPROFILE")) home = getenv("USERPROFILE"), as = "%USERPROFILE%";
#endif
    size_t hl = home ? strlen(home) : 0;
    char out[2048];
    size_t o = 0;
    for (char **e = ENVIRON; e && *e && o < sizeof out - 64; e++) {
        bool ours = false;
        for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes && !ours; i++)
            ours = !strncmp(*e, prefixes[i], strlen(prefixes[i]));
        if (!ours) continue;
        if (o) o += (size_t)snprintf(out + o, sizeof out - o, ", ");
        for (const char *p = *e; *p && o < sizeof out - 32;) {
            if (hl > 1 && !strncmp(p, home, hl)) o += (size_t)snprintf(out + o, sizeof out - o, "%s", as), p += hl;
            else out[o++] = *p++;
        }
        out[o] = 0;
    }
    if (o) LOG("[env] %s\n", out);
    else LOG("[env] no 3DNewWorld or graphics driver variables set\n");
}

void sysinfo_log(void) {
    char os[160] = "", cpu[128] = "", dev[200] = "";
    double total = SDL_GetSystemRAM() / 1024.0, avail = 0;
#if defined(_WIN32)
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    RtlGetVersionFn rgv = (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW v = {.dwOSVersionInfoSize = sizeof v};
    if (rgv && !rgv(&v))
        snprintf(os, sizeof os, "Windows %s (%lu.%lu.%lu)", v.dwMajorVersion == 10 && v.dwBuildNumber >= 22000 ? "11" : v.dwMajorVersion == 10 ? "10" : "",
                 v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) total = ms.ullTotalPhys / 1073741824.0, avail = ms.ullAvailPhys / 1073741824.0;
#elif defined(__APPLE__)
    char ver[64] = "", model[64] = "";
    size_t l = sizeof ver;
    sysctlbyname("kern.osproductversion", ver, &l, NULL, 0);
    l = sizeof model;
    sysctlbyname("hw.model", model, &l, NULL, 0);
    l = sizeof cpu;
    sysctlbyname("machdep.cpu.brand_string", cpu, &l, NULL, 0);
    snprintf(os, sizeof os, "macOS %s", ver);
    snprintf(dev, sizeof dev, "%s", model);
    vm_statistics64_data_t vs;
    mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &cnt) == KERN_SUCCESS)
        avail = (double)(vs.free_count + vs.inactive_count) * vm_page_size / 1073741824.0;
#elif defined(__ANDROID__)
    char rel[PROP_VALUE_MAX], sdk[PROP_VALUE_MAX], mfr[PROP_VALUE_MAX], model[PROP_VALUE_MAX], socm[PROP_VALUE_MAX],
        soc[PROP_VALUE_MAX], board[PROP_VALUE_MAX];
    prop("ro.build.version.release", rel), prop("ro.build.version.sdk", sdk);
    prop("ro.product.manufacturer", mfr), prop("ro.product.model", model);
    prop("ro.soc.manufacturer", socm), prop("ro.soc.model", soc), prop("ro.board.platform", board);
    snprintf(os, sizeof os, "Android %s (SDK %s)", rel, sdk);
    snprintf(dev, sizeof dev, "phone or tablet %s %s, chip %s%s%s%s%s", mfr, model, socm, *socm ? " " : "", *soc ? soc : "?",
             *board ? " / " : "", board);
    total = meminfo_gb("MemTotal"), avail = meminfo_gb("MemAvailable");
#else
    char pretty[128] = "", vendor[64] = "", product[64] = "";
    struct utsname u;
    file_value("/etc/os-release", "PRETTY_NAME", pretty, sizeof pretty);
    snprintf(os, sizeof os, "Linux, %s, kernel %s", *pretty ? pretty : "?", uname(&u) ? "?" : u.release);
    file_value("/proc/cpuinfo", "model name", cpu, sizeof cpu);
    FILE *f = fopen("/sys/devices/virtual/dmi/id/board_vendor", "r");
    if (f) { if (fgets(vendor, sizeof vendor, f)) trim(vendor); fclose(f); }
    f = fopen("/sys/devices/virtual/dmi/id/product_name", "r");
    if (f) { if (fgets(product, sizeof product, f)) trim(product); fclose(f); }
    if (!strcmp(vendor, "Valve") && !strcmp(product, "Jupiter")) snprintf(dev, sizeof dev, "Steam Deck (LCD)");
    else if (!strcmp(vendor, "Valve") && !strcmp(product, "Galileo")) snprintf(dev, sizeof dev, "Steam Deck (OLED)");
    total = meminfo_gb("MemTotal"), avail = meminfo_gb("MemAvailable");
#endif
#if defined(__x86_64__) && !defined(__APPLE__)
    if (!*cpu) cpu_brand(cpu, sizeof cpu);
#endif
    LOG("[system] %s%s%s, CPU %s, %d threads%s, RAM %.1f GB (%.1f GB free)\n", os, *dev ? ", " : "", dev, *cpu ? cpu : "?",
        SDL_GetNumLogicalCPUCores(),
#if defined(__x86_64__)
        SDL_HasAVX2() ? ", AVX2" : ", no AVX2",
#else
        "",
#endif
        total, avail);
#ifdef __ANDROID__
    last_exit();
#endif
    env_log();
}
