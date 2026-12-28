// The graphics driver (gpu_driver.h). On Android every Vulkan function is a pointer loaded at run time (USE_VOLK:
// third_party/volk, which vk.h brings in place of the Vulkan library's functions), from the phone's libvulkan.so or from
// a driver the player added: Mesa's Turnip or another Qualcomm release for an Adreno GPU, whose own driver is often years
// old and the reason a phone shows wrong colors, a black screen or no Vulkan 1.3 - slower and less tried, vk_compat.h - (issues #35 #42, discussion #37). The
// packages are the emulators': a .zip with meta.json and the driver's libraries, which GpuDrivers.java unpacks into the
// app's private folder (files/gpu_drivers/<id>/ - Android loads code only from there) and libadrenotools
// (third_party/libadrenotools) loads in place of the phone's.
//
// A driver can fail in ways nothing here can catch (a crash inside it, a phone that won't draw). So:
// - one that doesn't load or has no Vulkan 1.1 is left for the phone's own at once;
// - cache/gpu_driver.trying is there from the moment a driver is loaded until the game has shown 300 frames with it or
//   the program ends properly. A start that finds it, and hears from Android that the last session crashed or hung, goes
//   back to the phone's own and says so. The same when the player closed it without pressing a button on the start
//   screen: a driver that draws nothing looks like that ("seen" in the file: one was pressed);
// - a phone whose own driver can't start the program at all gets the choice in a system message box.
// Tests (adb): setprop debug.sm3dw.adreno 1 = take any GPU for an Adreno; 2 = and "load" a driver by opening the phone's own
// Vulkan as if it were that one (an emulator can't load a real one); 3 = and the phone's own can't be used.
#include "gpu_driver.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "settings.h"
#include "../../log.h"

#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include <dirent.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "platform.h"

#define TRYING "cache/gpu_driver.trying"  // "<id> new" or "<id> seen"
#define PROVEN "cache/gpu_driver.ok"      // "<id>": the last one the game ran with
#define VENDOR_QUALCOMM 0x5143

extern int sysinfo_last_exit(int *status);  // (runtime/sysinfo.c: Android's ApplicationExitInfo reason; -1 unknown)

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_running[80];   // the player's driver that is loaded ("": the phone's own)
static char g_note[400];     // (g_lock)
static bool g_note_bad;
static int g_busy;           // GPU_DRIVER_* (g_lock)
static bool g_trying;        // TRYING is there
static int g_frames;

static void note(bool bad, const char *fmt, ...) {
    char t[sizeof g_note];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_lock);
    snprintf(g_note, sizeof g_note, "%s", t), g_note_bad = bad;
    pthread_mutex_unlock(&g_lock);
    if (t[0]) LOG("[driver] %s\n", t);
}
bool gpu_driver_note(char *out, size_t n, bool *bad) {
    pthread_mutex_lock(&g_lock);
    snprintf(out, n, "%s", g_note);
    *bad = g_note_bad;
    pthread_mutex_unlock(&g_lock);
    return out[0] != 0;
}
void gpu_driver_note_clear(void) {
    pthread_mutex_lock(&g_lock);
    g_note[0] = 0;
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ the drivers added
static const char *root(void) {
    static char dir[600];
    const char *in = SDL_GetAndroidInternalStoragePath();
    if (!dir[0] && in) snprintf(dir, sizeof dir, "%s/gpu_drivers", in);
    return dir;
}

static bool good_id(const char *id) {  // a folder's name, as GpuDrivers.java makes them
    if (!id[0] || id[0] == '.' || strlen(id) >= sizeof((GpuDriver *)0)->id) return false;
    for (const char *c = id; *c; c++)
        if (!(SDL_isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == '_')) return false;
    return true;
}

// A string of meta.json's (a flat object of strings and numbers)
static void meta_str(const char *json, const char *key, char *out, size_t n) {
    char q[64];
    snprintf(q, sizeof q, "\"%s\"", key);
    out[0] = 0;
    const char *p = strstr(json, q);
    if (!p) return;
    p += strlen(q);
    p += strspn(p, " \t\r\n");
    if (*p++ != ':') return;
    p += strspn(p, " \t\r\n");
    if (*p++ != '"') return;
    size_t k = 0;
    for (; *p && *p != '"' && k + 1 < n; p++) {
        if (*p == '\\' && p[1]) p++;
        out[k++] = *p >= 0 && *p < ' ' ? ' ' : *p;
    }
    out[k] = 0;
}

static bool read_driver(const char *id, GpuDriver *d) {
    char path[900], json[16384];
    struct stat st;
    if (!good_id(id)) return false;
    snprintf(path, sizeof path, "%s/%s/meta.json", root(), id);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(json, 1, sizeof json - 1, f);
    fclose(f);
    json[n] = 0;
    memset(d, 0, sizeof *d);
    snprintf(d->id, sizeof d->id, "%s", id);
    meta_str(json, "name", d->name, sizeof d->name);
    meta_str(json, "driverVersion", d->version, sizeof d->version);
    meta_str(json, "libraryName", d->lib, sizeof d->lib);
    if (!d->name[0]) snprintf(d->name, sizeof d->name, "%s", id);
    if (!d->lib[0] || strchr(d->lib, '/')) return false;
    snprintf(path, sizeof path, "%s/%s/%s", root(), id, d->lib);
    return stat(path, &st) == 0;
}

static int by_name(const void *a, const void *b) { return strcasecmp(((const GpuDriver *)a)->name, ((const GpuDriver *)b)->name); }
int gpu_driver_list(GpuDriver *out, int max) {
    int n = 0;
    DIR *dir = opendir(root());
    struct dirent *e;
    while (dir && n < max && (e = readdir(dir))) n += read_driver(e->d_name, &out[n]);
    if (dir) closedir(dir);
    qsort(out, (size_t)n, sizeof *out, by_name);
    return n;
}

static void write_line(const char *path, const char *id, const char *state) {
    FILE *f = fopen(path, "w");
    if (f) fprintf(f, "%s %s\n", id, state), fclose(f);
}
static void read_line(const char *path, char id[80], char state[16]) {
    id[0] = state[0] = 0;
    FILE *f = fopen(path, "r");
    if (f && fscanf(f, "%79s %15s", id, state) < 1) id[0] = 0;
    if (f) fclose(f);
}
static void trying(bool on) {
    if (on) write_line(TRYING, g_running, "new"), g_trying = true;
    else if (g_trying) g_trying = false, remove(TRYING);
}
static void ended_properly(void) { trying(false); }
void gpu_driver_seen(void) {
    static bool said;
    if (g_trying && !said) said = true, write_line(TRYING, g_running, "seen");
}
bool gpu_driver_proven(void) {
    char id[80], st[16];
    if (!g_running[0]) return true;
    read_line(PROVEN, id, st);
    return !strcmp(id, g_running);
}

void gpu_driver_choose(const char *id) {
    if (!strcmp(g_settings.gpu_driver, id)) return;
    snprintf(g_settings.gpu_driver, sizeof g_settings.gpu_driver, "%s", id);
    settings_save();
    LOG("[driver] chosen: %s\n", id[0] ? id : "the phone's own");
}

void gpu_driver_remove(const char *id) {
    GpuDriver d;
    char dir[700];
    if (!read_driver(id, &d)) return;
    snprintf(dir, sizeof dir, "%s/%s", root(), id);
    if (!strcmp(g_settings.gpu_driver, id)) gpu_driver_choose("");
    bool ok = plat_remove_tree(dir);
    note(!ok, ok ? "Removed %s." : "Couldn't remove %s.", d.name);
}

static int test_mode(void) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.sm3dw.adreno", v);
    return atoi(v);
}
bool gpu_driver_offered(void) {
    return g_vk.props.vendorID == VENDOR_QUALCOMM || access("/dev/kgsl-3d0", F_OK) == 0 || test_mode() > 0;
}
bool gpu_driver_test_old(void) { return test_mode() == 3 && !g_running[0]; }
bool gpu_driver_custom(void) { return g_running[0] != 0; }
bool gpu_driver_restart_needed(void) { return strcmp(g_settings.gpu_driver, g_running) != 0; }

const char *gpu_driver_cache(const char *path) {
    static _Thread_local char buf[4][200];
    static _Thread_local int k;
    if (!g_running[0]) return path;
    char *b = buf[k++ & 3];
    snprintf(b, sizeof buf[0], "%s.%s", path, g_running);
    return b;
}

// ------------------------------------------------------------------ Java's part (GpuDrivers.java, RecompActivity.java)
// A static String method of the activity's class taking two strings; its result in out ("" if it failed)
static void java_call(const char *method, const char *a, const char *b, char *out, size_t n) {
    out[0] = 0;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env || (*env)->PushLocalFrame(env, 16) < 0) return;
    jobject act = (jobject)SDL_GetAndroidActivity();
    jclass c = act ? (*env)->GetObjectClass(env, act) : NULL;
    jmethodID m = c ? (*env)->GetStaticMethodID(env, c, method, "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;") : NULL;
    jstring r = m ? (jstring)(*env)->CallStaticObjectMethod(env, c, m, (*env)->NewStringUTF(env, a), (*env)->NewStringUTF(env, b)) : NULL;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionDescribe(env), (*env)->ExceptionClear(env), r = NULL;
    const char *t = r ? (*env)->GetStringUTFChars(env, r, NULL) : NULL;
    if (t) snprintf(out, n, "%s", t), (*env)->ReleaseStringUTFChars(env, r, t);
    (*env)->PopLocalFrame(env, NULL);
}

static void set_busy(int b) {
    pthread_mutex_lock(&g_lock);
    g_busy = b;
    pthread_mutex_unlock(&g_lock);
}
int gpu_driver_busy(void) {
    pthread_mutex_lock(&g_lock);
    int b = g_busy;
    pthread_mutex_unlock(&g_lock);
    return b;
}

static void *install_thread(void *uri) {
    char r[400];
    java_call("installDriver", uri, root(), r, sizeof r);
    free(uri);
    GpuDriver d;
    if (r[0] == '!') note(true, "%s", r + 1);  // ("!why")
    else if (!read_driver(r, &d)) note(true, "That driver couldn't be read after it was unpacked.");
    else {
        gpu_driver_choose(d.id);
        note(false, "Added %s%s%s. 3DNewWorld uses it once it starts again.", d.name, d.version[0] ? " " : "", d.version);
    }
    set_busy(GPU_DRIVER_IDLE);
    return NULL;
}
static void SDLCALL picked(void *ud, const char *const *files, int filter) {  // (on Java's thread: nothing slow here)
    (void)ud, (void)filter;
    pthread_t t;
    char *uri = files && files[0] ? strdup(files[0]) : NULL;
    if (!files) note(true, "The file picker couldn't be opened: %s.", SDL_GetError());
    if (uri && pthread_create(&t, NULL, install_thread, uri) == 0) { set_busy(GPU_DRIVER_INSTALLING); pthread_detach(t); return; }
    free(uri);
    set_busy(GPU_DRIVER_IDLE);
}
void gpu_driver_pick(void) {
    static const SDL_DialogFileFilter zip[] = {{"Driver package", "zip"}};
    if (gpu_driver_busy()) return;
    gpu_driver_note_clear();
    set_busy(GPU_DRIVER_PICKING);
    extern SDL_Window *ui_window(void);
    SDL_ShowOpenFileDialog(picked, NULL, ui_window(), zip, 1, NULL, false);
}

void gpu_driver_restart(void) {
    char r[16];
    settings_save();
    trying(false);
    LOG("[driver] starting 3DNewWorld again\n");
    log_exit_reason("starting again for another graphics driver");
    java_call("restart", "", "", r, sizeof r);
    note(true, "Close 3DNewWorld and open it again to use the driver.");
}

// ------------------------------------------------------------------ the loading
typedef void *(*OpenLibvulkan)(int dlopen_mode, int features, const char *tmp_dir, const char *hook_dir, const char *driver_dir,
                               const char *driver_name, const char *redirect_dir, void **mapping);
#define ADRENOTOOLS_DRIVER_CUSTOM 1

static bool load_custom(const GpuDriver *d, char *why, size_t n) {
    if (test_mode() >= 2) {
        void *own = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        PFN_vkGetInstanceProcAddr f = own ? (PFN_vkGetInstanceProcAddr)dlsym(own, "vkGetInstanceProcAddr") : NULL;
        if (f) volkInitializeCustom(f);
        return f != NULL;
    }
    Dl_info me;  // (the app's native libraries, unpacked - android/app/build.gradle: libadrenotools' hooks are beside this one)
    char hooks[700] = "", dir[700];
    if (dladdr((void *)gpu_driver_open, &me) && me.dli_fname) snprintf(hooks, sizeof hooks, "%s", me.dli_fname);
    char *slash = strrchr(hooks, '/');
    if (!slash || strstr(hooks, ".apk!")) { snprintf(why, n, "the app's library folder isn't known"); return false; }
    slash[1] = 0;
    snprintf(dir, sizeof dir, "%s/%s/", root(), d->id);
    void *tools = dlopen("libsm3dw_adrenotools.so", RTLD_NOW | RTLD_LOCAL);
    OpenLibvulkan open = tools ? (OpenLibvulkan)dlsym(tools, "adrenotools_open_libvulkan") : NULL;
    if (!open) { const char *e = dlerror(); snprintf(why, n, "libadrenotools: %s", e ? e : "not there"); return false; }
    void *vk = open(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, NULL, hooks, dir, d->lib, NULL, NULL);
    PFN_vkGetInstanceProcAddr gipa = vk ? (PFN_vkGetInstanceProcAddr)dlsym(vk, "vkGetInstanceProcAddr") : NULL;
    if (!gipa) { snprintf(why, n, "it couldn't be loaded on this phone"); return false; }
    volkInitializeCustom(gipa);
    return true;
}

// The last session had TRYING there: what became of it, as Android tells it
static void check_last_session(void) {
    char id[80], state[16];
    read_line(TRYING, id, state);
    if (!id[0]) return;
    remove(TRYING);
    int status = 0, why = sysinfo_last_exit(&status);
    // (1 ended itself: with an error; 2 a signal - 9 is Android or the player ending it -; 4, 5 a crash; 6 not responding;
    // 7 it couldn't start; 10, 11 the player ended it)
    bool failed = (why == 1 && status != 0) || (why == 2 && status != 9) || (why >= 4 && why <= 7);
    bool unseen = !failed && (why == 10 || why == 11) && strcmp(state, "seen");
    LOG("[driver] the last session ended (reason %d, status %d) before the game ran properly with %s (%s)\n", why, status, id, state);
    if ((!failed && !unseen) || strcmp(id, g_settings.gpu_driver)) return;
    GpuDriver d;
    bool known = read_driver(id, &d);
    gpu_driver_choose("");
    if (failed) note(true, "3DNewWorld stopped while it was starting with %s, so it's back on this phone's own driver.", known ? d.name : id);
    else note(true, "3DNewWorld was closed on %s before a button was pressed. In case the screen stayed black, it's back on this "
              "phone's own driver.", known ? d.name : id);
}

// The cache files (gpu_driver_cache) of drivers that aren't there any more: a pipeline cache alone is over 100 MB
static void sweep_caches(void) {
    static const char *const kinds[] = {"vk_pipelines.bin.", "preload.skip2.", "preload.inflight."};
    DIR *dir = opendir("cache");
    struct dirent *e;
    while (dir && (e = readdir(dir)))
        for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++) {
            size_t l = strlen(kinds[i]);
            GpuDriver d;
            if (strncmp(e->d_name, kinds[i], l) || !strcmp(e->d_name + l, "tmp") || read_driver(e->d_name + l, &d)) continue;
            char p[400];
            snprintf(p, sizeof p, "cache/%s", e->d_name);
            if (remove(p) == 0) LOG("[driver] %s: deleted, its driver is gone\n", p);
        }
    if (dir) closedir(dir);
}

void gpu_driver_open(void) {
    static bool checked;
    if (!checked) checked = true, sweep_caches(), check_last_session();
    if (g_settings.gpu_driver[0]) {
        GpuDriver d;
        char why[300] = "it isn't there any more";
        bool known = read_driver(g_settings.gpu_driver, &d);
        if (known) {  // (noted before: a driver can crash as it loads)
            snprintf(g_running, sizeof g_running, "%s", d.id);
            static bool once;
            if (!once) once = true, atexit(ended_properly);
            trying(true);
            if (load_custom(&d, why, sizeof why)) {
                LOG("[driver] the player's graphics driver: %s %s (%s, %s)\n", d.name, d.version, d.id, d.lib);
                return;
            }
            trying(false);
            g_running[0] = 0;
        }
        note(true, "3DNewWorld couldn't use %s (%s), so it's back on this phone's own driver.", known ? d.name : g_settings.gpu_driver, why);
        gpu_driver_choose("");
    }
    if (volkInitialize() != VK_SUCCESS) FATAL("this phone has no Vulkan graphics driver\n");
}

// The phone's own driver can't start the program: nothing can be drawn, so a system message box offers the choice.
static void offer(const char *why) {
    for (char last[400] = "";;) {
        static GpuDriver all[16];
        int n = gpu_driver_list(all, 16);
        char text[1200];
        snprintf(text, sizeof text, "%s%sThis phone's own graphics driver can't run 3DNewWorld: %s.\n\nA newer driver made for its "
                 "Adreno graphics chip may. Choose its .zip file, the kind Eden and other emulators use.", last, last[0] ? "\n\n" : "", why);
        SDL_MessageBoxButtonData b[3] = {{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Close"},
                                         {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Choose a .zip"}};
        char use[200];
        if (n) snprintf(use, sizeof use, "Use %s", all[0].name), b[2] = (SDL_MessageBoxButtonData){0, 2, use};
        SDL_MessageBoxData m = {SDL_MESSAGEBOX_WARNING, NULL, "3DNewWorld", text, n ? 3 : 2, b, NULL};
        int hit = 0;
        if (!SDL_ShowMessageBox(&m, &hit) || hit <= 0) return;
        if (hit == 2) gpu_driver_choose(all[0].id), gpu_driver_restart();
        gpu_driver_pick();
        while (gpu_driver_busy()) { SDL_PumpEvents(); SDL_Delay(30); }
        if (g_settings.gpu_driver[0]) gpu_driver_restart();
        bool bad;
        gpu_driver_note(last, sizeof last, &bad);
    }
}

bool gpu_driver_fallback(const char *why) {
    if (g_running[0]) {
        GpuDriver d;
        bool known = read_driver(g_running, &d);
        note(true, "3DNewWorld couldn't use %s (%s), so it's back on this phone's own driver.", known ? d.name : g_running, why);
        trying(false);
        g_running[0] = 0;
        gpu_driver_choose("");
        return true;
    }
    LOG("[driver] the phone's own graphics driver: %s\n", why);
    if (gpu_driver_offered()) {
        offer(why);
        log_exit_reason("the phone's own graphics driver can't run it, and no other was chosen");
        exit(0);  // (the box has said it all)
    }
    return false;
}

void gpu_driver_game_frame(void) {
    if (g_trying && ++g_frames >= 300) {
        LOG("[driver] the game runs with it\n");
        trying(false);
        write_line(PROVEN, g_running, "ok");
    }
}

#else  // ---- not Android: the system's driver
void gpu_driver_open(void) {
#ifdef USE_VOLK  // (make VOLK=1: Android's way of calling Vulkan, checked on a computer)
    if (volkInitialize() != VK_SUCCESS) FATAL("no Vulkan library\n");
#endif
}
bool gpu_driver_fallback(const char *why) { (void)why; return false; }
bool gpu_driver_custom(void) { return false; }
bool gpu_driver_test_old(void) { return false; }
void gpu_driver_game_frame(void) {}
void gpu_driver_seen(void) {}
bool gpu_driver_proven(void) { return true; }
const char *gpu_driver_cache(const char *path) { return path; }
bool gpu_driver_offered(void) { return false; }
int gpu_driver_list(GpuDriver *out, int max) { (void)out, (void)max; return 0; }
void gpu_driver_choose(const char *id) { (void)id; }
void gpu_driver_remove(const char *id) { (void)id; }
void gpu_driver_pick(void) {}
int gpu_driver_busy(void) { return GPU_DRIVER_IDLE; }
bool gpu_driver_restart_needed(void) { return false; }
void gpu_driver_restart(void) {}
bool gpu_driver_note(char *out, size_t n, bool *bad) { if (n) out[0] = 0; *bad = false; return false; }
void gpu_driver_note_clear(void) {}
#endif
