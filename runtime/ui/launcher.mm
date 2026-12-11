// Start screen, shown before the game boots (from PrimeRecomp's; 3D World's look since 2026-11-28): Play, Settings,
// Quit on a card like the game's own pause menu, game-files status under them. Nothing of the game ships with
// 3DNewWorld: on first launch the user picks the folder with their own game files (v1.0.0 or v1.2.2), we check
// the main module's build id, copy the files and build the game's data image; Play stays disabled until that worked. The
// background is the game's own title pictures (from the user's files): 3D World's and Bowser's Fury's, in turn.
//
// Skipped with --play, LARECOMP_NO_LAUNCHER=1, or any scripted test run (LARECOMP_INPUT): tests boot straight in.
// The in-game menu's "Quit to Start Screen" comes back here without leaving the process (runtime/main.c reboots the game).
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <atomic>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "option_rows.h"
#include "osk.h"
#include "theme.h"
#include "imgui_impl_vulkan.h"
#include "imgui_impl_sdl3.h"

extern "C" {
#include "tegra.h"  // (the title pictures' block-linear layout)
#include "platform.h"
#include "paths.h"
#include "gamever.h"
#include "nup.h"
#include "gamebuild.h"
#include "launcher_cli.h"
#include "gamelib.h"
#include "romfs_build.h"
#include "saveimport.h"
#include "savesync.h"
#include "settings.h"
#include "update.h"
#include "input_bind.h"
void controls_bindings_draw(float scale);  // ui/controls_ui.mm
void ui_window_init(void);
SDL_Window *ui_window(void);
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
void vk_imgui_backend_shutdown(void);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
void vk_imgui_texture_free_all(void);
void vk_preload_start(void);  // runtime/nvn/vulkan/exec.c: Video > Pre-load shaders
bool vk_preload_progress(int *done, int *total);
void vk_preload_seed_progress(int *done, int *total);  // (its first step: the shipped shader list's programs found)
}

// (the game versions it runs: runtime/gamever.c, by main's build id)
// The release tag this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read
// it): v<major>.<minor>.<patch>. (LAS Recomp's start screen asked its GitHub releases for updates; 3DNewWorld has none yet,
// so nothing is asked.)
#define LARECOMP_VERSION "v1.3.4"
extern "C" const char *rt_version(void) { return LARECOMP_VERSION; }  // (the log's first line: runtime/main.c)
extern "C" void input_gamecube_update(void);  // runtime/hle/input.c
// The project's Discord server (the README's invite): the start screen's DISCORD. Chat and news only - bug reports go
// on GitHub Issues (Settings: Report a bug)
#define DISCORD_INVITE "https://discord.gg/CdwFjGCEGf"
// The start screen's Buy Me a Coffee: the page where players can support the project (the README's badge)
#define SUPPORT_URL "https://buymeacoffee.com/rengar"

// "Alpha 1" / "Beta 2" / "Version 1.0.0"
static std::string tag_label(const std::string &t) {
    int n;
    char end;
    if (sscanf(t.c_str(), "alpha_%d%c", &n, &end) == 1) return "Alpha " + std::to_string(n);
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1) return "Beta " + std::to_string(n);
    return "Version " + (t.size() > 1 && t[0] == 'v' ? t.substr(1) : t);
}

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs

static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

// The set-up game files' version ("1.2.2"; "?" when none), for the start screen's status: read again every few seconds
static const char *game_files_version(void) {
    static uint64_t at;
    static const char *name = "?";
    uint64_t now = SDL_GetTicksNS();
    if (!at || now - at > 3000000000ull) {
        at = now;
        int v = gamever_of_dir(g_root.c_str());
        name = v >= 0 ? g_game_versions[v].name : "?";
    }
    return name;
}

// The copied game files alone ("" = there), without the game code built from them
static std::string check_copied_files(const std::string &root) {
    if (!file_exists(root + "/exefs/main")) return "No game files";
    if (gamever_of_dir(root.c_str()) < 0) return "Wrong game version (needs v1.0.0 or v1.2.2)";
    if (!file_exists(root + "/romfs/StageData")) return "Game data missing";
    return "";
}

// The game's own data files all in a romfs folder (runtime/romfs_files.h; 3728 stat calls, so not every frame): "" =
// yes, else how many are missing, with the first few (issue #34: a romfs 20 files short crashed as the game started)
static std::string missing_game_data(const std::string &romfs) {
    struct Ctx { std::string names; int n; } c = {"", 0};
    int ver = gamever_of_dir((romfs + "/..").c_str());
    int missing = romfs_check_files(romfs.c_str(), ver, NULL, [](void *p, const char *path, long long have, unsigned long long) {
        Ctx *c = (Ctx *)p;
        if (have >= 0 || c->n++ >= 3) return;
        c->names += (c->names.empty() ? "" : ", ") + std::string(path);
    }, &c);
    if (!missing) return "";
    return std::to_string(missing) + " of the game's " + std::to_string(romfs_game_file_count_of(ver)) + " files missing: " +
           c.names + (missing > 3 ? "..." : "");
}

static const char *const FILES_INCOMPLETE = "Game files incomplete";  // (check_game_files)

// "" = ready to play, else what is wrong (detail: for FILES_INCOMPLETE, which files)
static std::string check_game_files(const std::string &root, std::string *detail = NULL) {
    std::string why = check_copied_files(root);
    if (why.empty()) {
        std::string m = missing_game_data(root + "/romfs");
        if (!m.empty()) {
            if (detail) *detail = m;
            return FILES_INCOMPLETE;
        }
    }
    if (why.empty() && !gamelib_present(root.c_str())) return "Game code not built yet";
    return why;
}

// v0.0.7 - v0.0.10 could set up from a game package (NSP / XCI), its game data read from the package as the game
// played. That's gone: what such a setup left (romfs.src, which said how to read the package) is deleted, and the start
// screen asks for the extracted folders instead. true: there was one.
static bool remove_package_setup(void) {
    bool had = false;
    for (const char *n : {"romfs.src", "romfs.src.tmp"})
        if (file_exists(g_root + "/" + n)) {
            had = true;
            if (rt_remove_game_file(g_root.c_str(), n)) fprintf(stderr, "[launcher] removed %s (a game package setup)\n", n);
        }
    return had;
}

// Updates keep the game files: in the same data root (macOS, Linux; on Windows a copy unpacked over the earlier one)
// only the game code is built again, by itself on the start screen (an update changes what it's built from); a
// Windows copy unpacked into another folder takes an earlier copy's files instead (paths.h rt_earlier_copies), and
// its saves and settings.
static bool launcher_test_run(void);
static std::string g_earlier;  // that copy's data root ("" = none: this one has game files, or there's none)
static void find_earlier_copy(void) {
    g_earlier.clear();
    if (launcher_test_run()) return;  // (a test run takes nothing from the player's other copies)
    if (check_copied_files(g_root) != "No game files") return;
    char roots[8][1100];
    int n = rt_earlier_copies(roots, 8);
    for (int i = 0; i < n && g_earlier.empty(); i++)
        if (check_copied_files(std::string(roots[i]) + "/extracted").empty()) g_earlier = roots[i];
}

static std::string parent_dir(const std::string &p) {
    size_t i = p.find_last_of("/\\");
    return i == std::string::npos ? "." : p.substr(0, i);
}

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/. They're copied into the data root (APFS
// clones / hard links where the file system allows); the game reads romfs/ in place (runtime/services/fs.c).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// Setup failures: a short headline and what to do next (also LARECOMP_LAUNCHER_SHOT=<f>:fail<1-10>, screenshots);
// detail: which files, after the hint
enum { FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_NO_EXEFS, FAIL_NO_ROMFS,
       FAIL_BUILD_ALL_CORES, FAIL_CUT_SHORT, FAIL_COUNT };
static int g_fail_kind;  // (the last set_failure's: app_prepare tells RecompLauncher a wrong copy apart)
static void set_failure(int k, const std::string &detail = "") {
    g_fail_kind = k;
    static const char *const head[] = {"", "No game files found in that folder", "Those files can't be used",
                                       "Setup didn't finish", "Wrong version of the game", "Game files incomplete",
                                       "The game code didn't build", "Found the romfs, but no exefs",
                                       "Found the exefs, but no romfs", "The game code didn't build",
                                       "Setup didn't finish last time"};
    static const char *const hint[] = {
        "",
        "Choose the folder that holds the game's extracted exefs and romfs folders, or a .nup file of the game.",
        "Game packages (NSP, XCI) can't be used: choose the folder that holds the game's extracted exefs and romfs "
        "folders, or a .nup file.",
        "Make sure there's about 16 GB free and try again.",
        "3DNewWorld needs version 1.0.0 (the cartridge's) or 1.2.2 (updated) of the game.",
        "Some of the game's files are missing. Extract the game's romfs again (in Ryujinx: right-click the game, "
        "Extract Data -> RomFS) and choose that folder.",
        "Make sure there's about 2 GB free and try again. If it keeps happening, report it on GitHub.",
        // (issue #8: a romfs alone chosen, "no game files" didn't say what was missing)
        "The game's code is in its exefs folder (main, main.npdm), extracted apart from the romfs: in Ryujinx, "
        "right-click the game, Extract Data -> ExeFS. Put the exefs and romfs folders side by side and choose either "
        "one, or the folder holding both.",
        "The game's data is in its romfs folder (with StageData inside), extracted apart from the exefs: in Ryujinx, "
        "right-click the game, Extract Data -> RomFS. Put the exefs and romfs folders side by side and choose either "
        "one, or the folder holding both.",
        // (all cores at full load: what an unstable processor fails under - build_game_code)
        "Setup used all of your processor's cores, which some PCs can't keep up. Turn off \"Use all processor cores\" "
        "and set up again: it takes longer but is easier on the processor. If it still fails, make sure there's about "
        "2 GB free, and report it on GitHub.",
        "Setup was cut short while it was using all of your processor's cores. If your PC froze, restarted or shut "
        "down, turn off \"Use all processor cores\" and set up again: it takes longer but is easier on the processor."};
    static_assert(sizeof head / sizeof *head == FAIL_COUNT && sizeof hint / sizeof *hint == FAIL_COUNT, "a line each");
    if (k >= 1 && k < FAIL_COUNT) set_job(head[k], true, detail.empty() ? hint[k] : std::string(hint[k]) + " (" + detail + ")");
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// exefs: the folder with main and main.npdm; romfs: the folder with Worlds (the game's data root). Found
// in the picked folder or a few levels below it (some folder layouts nest them). unusable: game packages there (NSP,
// XCI, NSZ, XCZ, NCA), which 3DNewWorld doesn't read.
// (a .nup game file - runtime/nup.h - in the folders it looks through: the first, in *nup)
static bool is_nup(const std::string &path) {
    std::string ext = path.size() > 4 ? path.substr(path.size() - 4) : "";
    for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
    struct stat st;
    return ext == ".nup" && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, bool &unusable,
                      std::string *nup = NULL) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && is_dir(dir + "/StageData")) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") unusable = true;
        if (nup && nup->empty() && is_nup(dir + "/" + n)) *nup = dir + "/" + n;
        if (n != "StageData" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, unusable, nup);
}

// The ExeFS's own files (main, main.npdm, rtld, sdk, subsdk0-9): an exefs and a romfs extracted into one folder are
// told apart by them (issue #25: setup copied the whole folder as both, 7 GB twice where nothing is shared)
static bool is_exefs_file(const char *n, bool dir) {
    return !dir && (!strcmp(n, "main") || !strcmp(n, "main.npdm") || !strcmp(n, "rtld") || !strcmp(n, "sdk") ||
                    (!strncmp(n, "subsdk", 6) && n[6] >= '0' && n[6] <= '9' && !n[7]));
}
static bool not_exefs_file(const char *n, bool dir) { return !is_exefs_file(n, dir); }

static bool build_id_ok(const std::string &main_path) { return gamever_of_main(main_path.c_str()) >= 0; }

// progress (the overlay's bar): the romfs copy (bytes)
static std::atomic<unsigned long long> g_done, g_total;
// The bar: copying is a tenth, building the game code (runtime/gamebuild.c) the rest (the two can run at once)
static std::atomic<unsigned long long> g_phase_base;
static std::atomic<float> g_build_frac{-1};  // -1: not building
static std::atomic<bool> g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static std::atomic<float> g_copy_share{0.1f};            // (1: an earlier copy's game code is used, nothing to build)
// what the setup does, for the overlay's words: from the player's folder, the game code again after an update, an
// earlier copy's files (find_earlier_copy, or such a folder picked)
enum { SETUP_NEW, SETUP_UPDATE, SETUP_EARLIER };
static std::atomic<int> g_setup_kind{SETUP_NEW};
static void setup_progress(uint64_t done, uint64_t) { g_done = g_phase_base + done; }
static void build_progress(double f, const char *step) {
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
}
static float extract_progress(void) {  // (the copy and the build can run at once: copy_romfs)
    unsigned long long t = g_total, d = g_done;
    float s = g_copy_share, b = g_build_frac < 0 ? 0 : g_build_frac.load();
    float copied = t ? (float)((double)d / (double)t) : g_build_frac >= 0 ? 1 : 0;
    float f = g_copy_skipped ? b : s * copied + (1 - s) * b;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so).
// Compiles at once, a GB of RAM each with 2 left over: with "Use all processor cores" (on by default: the Setup page,
// Settings > Prelaunch) one per logical core else half of them, about
// one per physical core, at most 16: every core at full load for minutes is what brings down a PC with an unstable CPU
// (2026-10-31, an i9-14900K on a 2023 BIOS: 32 compiles, corrected machine-check errors all through, then a fatal one
// and a reboot, twice), and the PC stays usable meanwhile. LARECOMP_BUILD_JOBS=<n> sets it.
// A build on all cores leaves ALL_CORES_MARK until it ends or 3DNewWorld quits: still there at the next start, that
// setup was cut short (a crash, a freeze, a restart), and the start screen says to turn the option off instead of
// setting up again by itself; a headless setup (--prepare) takes half the cores that once.
static const char *const ALL_CORES_MARK = ".3dworldrecomp-setup-all-cores";  // (in the data root)
static void remove_all_cores_mark(void) { remove(ALL_CORES_MARK); }
static bool g_half_cores_once;  // (--prepare after a setup on all cores was cut short)
static std::string g_prepare_source;  // headless setup's validated source
static bool note_setup_source(void) {
    if (g_prepare_source.empty()) return true;
    FILE *f = fopen(".3dworldrecomp-setup-source.tmp", "wb");
    if (!f) return false;
    bool ok = fwrite(g_prepare_source.data(), 1, g_prepare_source.size(), f) == g_prepare_source.size();
    ok = fclose(f) == 0 && ok;
    return ok && plat_replace_file(".3dworldrecomp-setup-source.tmp", ".3dworldrecomp-setup-source");
}

static int build_jobs(bool all) {
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    int jobs = all ? cores : cores / 2 > 16 ? 16 : cores / 2;
    if (jobs > ram_gb - 2) jobs = ram_gb - 2;
    if (const char *e = getenv("LARECOMP_BUILD_JOBS")) jobs = atoi(e);
    return jobs < 1 ? 1 : jobs;
}

static bool build_game_code(void) {
    // Only record a source after its staged files passed validation. A failed pick must never certify old files.
    if (!note_setup_source()) { set_failure(FAIL_COPY); return false; }
    const char *e = getenv("LARECOMP_BUILD_JOBS");
    bool all = g_settings.setup_all_cores && !g_half_cores_once && !e;
    int jobs = build_jobs(all);
    fprintf(stderr, "[launcher] game code: %d compiles at once (%s; %d logical cores, %d GB of RAM)\n", jobs,
            e ? "LARECOMP_BUILD_JOBS" : all ? "all processor cores" : "half the processor cores",
            SDL_GetNumLogicalCPUCores(), SDL_GetSystemRAM() / 1024);
    remove_all_cores_mark();  // (an earlier setup's, cut short: this one is under way)
    if (all) {
        static bool registered;
        if (!registered) registered = true, atexit(remove_all_cores_mark);  // (quitting mid-setup isn't a crash)
        if (FILE *f = fopen(ALL_CORES_MARK, "wb")) fprintf(f, "%d compiles\n", jobs), fclose(f);
    }
    GameBuildOpts o = {build_progress, jobs};
    char why[256] = "";
    g_build_frac = 0;
    bool ok = gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (all) remove_all_cores_mark();
    if (!ok) {
        fprintf(stderr, "[launcher] game code: %s\n", why);
        set_failure(all ? FAIL_BUILD_ALL_CORES : FAIL_BUILD);
    }
    return ok;
}

// A romfs copied into this copy's (the exefs first, by the caller); with build, the game code built meanwhile: the
// generator reads only the exefs, and the copy is disk work while the build is processor work, so a setup takes about as
// long as the build alone (the copy is seconds from an NVMe drive, minutes from a hard disk or an SD card).
// false = failed (the job line says which).
static bool copy_romfs(const std::string &from, bool (*keep)(const char *, bool), bool build) {
    struct Copy {
        std::string from, to;
        bool (*keep)(const char *, bool);
        bool ok;
        std::atomic<bool> done;
    } c{from, g_root + "/romfs", keep, false, {false}};
    auto run = [](void *p) -> void * {
        Copy *c = (Copy *)p;
        uint64_t t0 = plat_now_ns();
        c->ok = romfs_copy_tree_filtered(c->from.c_str(), c->to.c_str(), setup_progress, c->keep);
        fprintf(stderr, "[launcher] romfs %s in %.1f s (%.1f GB)\n", c->ok ? "copied" : "copy failed",
                (double)(plat_now_ns() - t0) / 1e9, (double)g_done / 1e9);
        c->done = true;
        return NULL;
    };
    pthread_t th;
    bool apart = build && pthread_create(&th, NULL, run, &c) == 0;
    if (!apart) run(&c);  // (no thread: one after the other)
    bool built = !build || ((apart || c.ok) && build_game_code());
    if (apart) {
        if (built && !c.done) set_job("Copying the game files...");  // (the build done first: a slow disk)
        pthread_join(th, NULL);
    }
    if (!c.ok) {
        set_failure(FAIL_COPY);
        return false;
    }
    return built;  // (else build_game_code said why)
}

// ------------------------------------------------------------------ Build for Android (Settings > Prelaunch)
// The Android app can't build the game code on the phone (no compiler there): it's built here, from the game files set
// up here, into <data root>/for-android/extracted (paths.h RT_ANDROID_COPY) with links to those game files - the
// phone's extracted/ folder, ready to copy to Android/data/io.github.sm3dwrecomp/files over USB (docs/android.md).
enum { ANDROID_IDLE, ANDROID_BUILDING, ANDROID_FAILED };
static std::atomic<int> g_android{ANDROID_IDLE};
static std::atomic<float> g_android_frac{0};
static std::string g_android_step, g_android_why;  // (g_lock)
static const std::string g_android_dir = std::string(RT_ANDROID_COPY) + "/extracted";  // (from the data root)

static void android_step(const char *s) {
    pthread_mutex_lock(&g_lock);
    g_android_step = s;
    pthread_mutex_unlock(&g_lock);
}
static void android_copy_progress(uint64_t done, uint64_t total) {
    g_android_frac = total ? 0.05f * (float)((double)done / (double)total) : 0;
}
static void android_build_progress(double f, const char *step) {
    g_android_frac = 0.05f + 0.95f * (float)f;
    android_step(step);
}

// A build of this version there, with the game files beside it (what the phone needs)
static bool android_copy_ready(void) {
    FILE *f = fopen((g_android_dir + "/3dwgame.so.id").c_str(), "rb");
    char id[64] = "";
    if (f) {
        if (!fgets(id, sizeof id, f)) id[0] = 0;
        fclose(f);
    }
    id[strcspn(id, "\r\n")] = 0;
    return !strcmp(id, gamebuild_android_id(g_root.c_str())) && file_exists(g_android_dir + "/3dwgame.so") &&
           file_exists(g_android_dir + "/exefs/main") && file_exists(g_android_dir + "/romfs");
}

static void *android_thread(void *) {
    uint64_t t0 = plat_now_ns();
    std::string why;
    fprintf(stderr, "[launcher] Build for Android: %s/%s\n", rt_data_root(), g_android_dir.c_str());
    // the game files first: links to this copy's (no second copy where the file system allows), then the game code
    rt_remove_game_files(g_android_dir.c_str());  // (an earlier one's: only what this makes)
    mkdir(RT_ANDROID_COPY, 0755);
    mkdir(g_android_dir.c_str(), 0755);
    android_step("Bringing the game files over...");
    if (!romfs_copy_tree((g_root + "/exefs").c_str(), (g_android_dir + "/exefs").c_str(), NULL) ||
        !romfs_copy_tree((g_root + "/romfs").c_str(), (g_android_dir + "/romfs").c_str(), android_copy_progress)) {
        why = "the game files couldn't be copied next to it (is the disk full?)";
    } else {
        GameBuildOpts o = {android_build_progress, build_jobs(g_settings.setup_all_cores)};
        char w[256] = "";
        if (!gamebuild_run_android(g_root.c_str(), g_android_dir.c_str(), &o, w, sizeof w)) why = w;
    }
    double secs = (double)(plat_now_ns() - t0) / 1e9;
    fprintf(stderr, "[launcher] Build for Android: %s (%.0f s)\n", why.empty() ? "done" : why.c_str(), secs);
    pthread_mutex_lock(&g_lock);
    g_android_why = why;
    pthread_mutex_unlock(&g_lock);
    g_android = why.empty() ? ANDROID_IDLE : ANDROID_FAILED;
    return NULL;
}

static void android_build_start(void) {
    if (g_android == ANDROID_BUILDING) return;
    g_android_frac = 0;
    android_step("Starting...");
    g_android = ANDROID_BUILDING;
    pthread_t th;
    pthread_create(&th, NULL, android_thread, NULL);
    pthread_detach(th);
}

// The game files of another copy (an earlier version's game dir, `from`) as they were set up there: hard links where
// the file system allows (no second copy; that copy stays as it was), and its game code when this build can load it.
// (Not an older version's romfs.bin: the game reads romfs/ itself.)
static bool take_copy(const std::string &from) {
    g_setup_kind = SETUP_EARLIER;
    std::string lib = from + "/" GAMELIB_NAME;
    bool reuse_code = gamelib_current(lib.c_str());
    g_copy_share = reuse_code ? 1.0f : 0.1f;
    rt_remove_game_files(g_root.c_str());  // (an interrupted setup's)
    mkdir(g_root.c_str(), 0755);
    unsigned long long rbytes = romfs_dir_bytes((from + "/romfs").c_str());
    g_total = rbytes;
    set_job("Bringing over your game files...");
    fprintf(stderr, "[launcher] game files from %s%s\n", from.c_str(), reuse_code ? " (game code too)" : "");
    if (!romfs_copy_tree((from + "/exefs").c_str(), (g_root + "/exefs").c_str(), NULL)) {
        set_failure(FAIL_COPY);
        return false;
    }
    if (!copy_romfs(from + "/romfs", NULL, !reuse_code)) return false;
    g_phase_base = rbytes, g_done = rbytes;
    if (!reuse_code) return true;  // (built meanwhile)
    if (romfs_copy_file(lib.c_str(), (g_root + "/" GAMELIB_NAME).c_str(), NULL) &&
        romfs_copy_file((lib + ".id").c_str(), (g_root + "/" GAMELIB_NAME ".id").c_str(), NULL))
        return true;
    g_copy_share = 0.1f;
    return build_game_code();
}

// A .nup game file (runtime/nup.h): the newest game version in it this port runs, unpacked into the game folder
// (an update's romfs over the base's), then the game code built from it as from copied files
static void nup_progress(uint64_t done, uint64_t total) { g_total = total, g_done = done; }
static bool unpack_nup(const std::string &nup) {
    rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
    mkdir(g_root.c_str(), 0755);
    set_job("Unpacking the game files...");
    fprintf(stderr, "[launcher] game files from the .nup %s\n", nup.c_str());
    char ver[16], why[512] = "";
    if (!nup_unpack(nup.c_str(), g_root.c_str(), nup_progress, ver, sizeof ver, why, sizeof why)) {
        fprintf(stderr, "[launcher] .nup: %s\n", why);
        set_failure(!ver[0] && strstr(why, "no version") ? FAIL_VERSION : FAIL_UNUSABLE, why);
        return false;
    }
    std::string m = missing_game_data(g_root + "/romfs");
    if (!m.empty()) { set_failure(FAIL_MISSING, m); return false; }
    g_phase_base = g_total.load(), g_done = g_total.load();
    return build_game_code();
}

static void prepare_game(void) {
    std::string src;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    pthread_mutex_unlock(&g_lock);
    g_done = 0, g_total = 0, g_phase_base = 0, g_build_frac = -1, g_copy_skipped = false, g_copy_share = 0.1f;
    g_setup_kind = SETUP_NEW;
    std::string exefs, romfs;
    bool unusable = false;  // (game packages rather than its files)
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        {
            std::string detail;  // (short of files: no use building the game code for them)
            if (check_game_files(g_root, &detail) == FILES_INCOMPLETE) { set_failure(FAIL_MISSING, detail); goto done; }
        }
        g_copy_skipped = true;
        if (file_exists(g_root + "/" GAMELIB_NAME ".id")) g_setup_kind = SETUP_UPDATE;  // (else a first setup cut short)
        if (!build_game_code()) goto done;
        goto check;
    }
    if (src.empty() && !g_earlier.empty()) {  // none here, an earlier copy's (find_earlier_copy)
        if (!take_copy(g_earlier + "/extracted")) goto done;
        goto check;
    }
    set_job("Looking for the game files...");
    {
        std::string nup;
        if (is_nup(src)) nup = src;
        else find_game(src, 0, exefs, romfs, unusable, &nup);
        if (!nup.empty() && (exefs.empty() || romfs.empty())) {  // (a .nup: unpacked, instead of copied)
            if (!unpack_nup(nup)) goto done;
            goto check;
        }
    }
    // one of the two chosen itself (romfs/ or exefs/): the other is usually beside it (not another game's beside it)
    if (exefs.empty() != romfs.empty()) {
        std::string e = exefs, r = romfs;
        bool u = false;
        find_game(parent_dir(src), 3, e, r, u);
        if (exefs.empty() && !e.empty() && build_id_ok(e + "/main")) exefs = e;
        if (romfs.empty()) romfs = r;
    }
    if (exefs.empty() || romfs.empty()) {
        set_failure(unusable && exefs.empty() && romfs.empty() ? FAIL_UNUSABLE : exefs.empty() && !romfs.empty() ? FAIL_NO_EXEFS :
                    romfs.empty() && !exefs.empty() ? FAIL_NO_ROMFS : FAIL_NOT_FOUND);
        goto done;
    }
    if (!build_id_ok(exefs + "/main")) { set_failure(FAIL_VERSION); goto done; }
    {
        std::string m = missing_game_data(romfs);  // (the chosen romfs short of files: said before copying any)
        if (!m.empty()) { set_failure(FAIL_MISSING, m); goto done; }
    }
    {
        // (the picked folder can't be 3DNewWorld's own copy: setting up again deletes that first)
        char a[4096], b[4096];
        mkdir(g_root.c_str(), 0755);
        if (realpath(exefs.c_str(), a) && realpath(g_root.c_str(), b) && !strncmp(a, b, strlen(b)) &&
            (a[strlen(b)] == '/' || a[strlen(b)] == '\\' || !a[strlen(b)])) {
            set_failure(FAIL_NOT_FOUND);
            goto done;
        }
        // another 3DNewWorld's folder picked (an earlier version unpacked elsewhere): its files as set up there, and its
        // saves where this copy has none (its settings were read already: the window's)
        std::string dir = parent_dir(exefs);
        if (parent_dir(romfs) == dir && check_copied_files(dir).empty()) {
            if (!take_copy(dir)) goto done;
            rt_copy_saves(parent_dir(dir).c_str(), false);
            goto check;
        }
        rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
        mkdir(g_root.c_str(), 0755);
        unsigned long long rbytes = romfs_dir_bytes(romfs.c_str());
        g_total = rbytes;
        set_job("Copying the game files...");
        char re[4096], rr[4096];  // (the exefs and romfs extracted into one folder: each copy only its own files)
        bool one = realpath(exefs.c_str(), re) && realpath(romfs.c_str(), rr) && !strcmp(re, rr);
        if (one) fprintf(stderr, "[launcher] the exefs and romfs are one folder: copied apart\n");
        if (!romfs_copy_tree_filtered(exefs.c_str(), (g_root + "/exefs").c_str(), NULL, one ? is_exefs_file : NULL)) {
            set_failure(FAIL_COPY);
            goto done;
        }
        if (!copy_romfs(romfs, one ? not_exefs_file : NULL, true)) goto done;  // (and the game code built meanwhile)
        g_phase_base = rbytes, g_done = rbytes;
    }
check:
    {
        std::string detail, why = check_game_files(g_root, &detail);
        if (why.empty()) {
            set_job("Game files ready.");
            if (!launcher_test_run()) rt_note_copy();  // (a test run isn't one of the player's copies)
        }
        else set_failure(why.find("version") != std::string::npos ? FAIL_VERSION : FAIL_MISSING, detail);
    }
done:
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
}

static void *extract_thread(void *) {
    prepare_game();
    return NULL;
}

extern "C" bool app_game_ready(const char *root) { return check_game_files(root).empty(); }

// Reuse the UI's setup state and progress, but never initialize its SDL window, Vulkan, audio or dialogs.
static std::string setup_source(const char *source) {
    std::string path = source ? source : "", result = std::to_string(path.size()) + ":" + path + "\n";
    struct stat st;
    const char *names[] = {"", "/exefs/main", "/exefs/sdk", "/exefs/main.npdm", "/main", "/sdk", "/main.npdm"};
    for (const char *name : names)
        if (!path.empty() && !stat((path + name).c_str(), &st))
            result += std::string(name) + ":" + std::to_string((long long)st.st_size) + ":" +
                      std::to_string((long long)st.st_mtime) + "\n";
    return result + "0:\n0:\n";  // (two empty fields: a stamp written by an earlier version still matches)
}

extern "C" int app_prepare(const char *source) {
    g_root = "extracted";
    g_src = source ? source : "";
    g_job_failed = false;
    g_fail_kind = 0;
    g_job.clear();
    g_job_hint.clear();
    remove_package_setup();
    if (file_exists(ALL_CORES_MARK)) {  // (no one to ask here: half of them, once - build_game_code)
        remove_all_cores_mark();
        g_half_cores_once = true;
        fprintf(stderr, "[launcher] the last setup, on all processor cores, didn't finish: this one uses half of them\n");
    }
    std::string stamp = setup_source(source), previous;
    if (FILE *f = fopen(".3dworldrecomp-setup-source", "rb")) {
        char buf[1024]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, f))) previous.append(buf, n);
        fclose(f);
    }
    if (previous == stamp && check_copied_files(g_root).empty() &&
        (!is_dir(g_root + "/romfs") || missing_game_data(g_root + "/romfs").empty())) {
        if (app_game_ready(g_root.c_str())) {
            const char *ini = getenv("LARECOMP_SETTINGS");
            if (!ini || !*ini) ini = "3dnewworld.ini";
            if (!file_exists(ini)) { settings_load(); settings_save(); }
            if (!file_exists(ini)) return 1;
            return printf("progress 1.0000 Game files ready.\n") < 0 || fflush(stdout) ? 1 : 0;
        }
        g_src.clear();  // retry/rebuild game code from the already validated files
    }
    g_prepare_source = stamp;
    g_busy = true;
    pthread_t worker;
    if (pthread_create(&worker, NULL, extract_thread, NULL)) return 1;
    float last = -1;
    std::string last_job;
    uint64_t last_time = 0;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy, failed = g_job_failed;
        std::string job = g_job, hint = g_job_hint;
        pthread_mutex_unlock(&g_lock);
        float progress = extract_progress();
        uint64_t now = plat_now_ns();
        if (progress > last + 0.001f || job != last_job || now - last_time > 1000000000ull || !busy) {
            if (progress < last) progress = last;
            // A disconnected launcher's pipe means cancellation too (Linux SIGPIPE is ignored in main).
            if (printf("progress %.4f %s\n", progress, job.c_str()) < 0 || fflush(stdout))
                exit(130);  // gamebuild's atexit handler ends its subprocess groups
            last = progress, last_job = job, last_time = now;
        }
        if (!busy) {
            pthread_join(worker, NULL);
            if (failed) {
                fprintf(stderr, "[setup] %s: %s\n", job.c_str(), hint.c_str());
                // the reason, last (RecompLauncher shows a failed step's last lines); a copy that can't be this game's
                // as "wrong-input game", so its Easy Setup asks for another (docs/recomplauncher.md)
                bool wrong = g_fail_kind == FAIL_NOT_FOUND || g_fail_kind == FAIL_UNUSABLE || g_fail_kind == FAIL_VERSION ||
                             g_fail_kind == FAIL_MISSING || g_fail_kind == FAIL_NO_EXEFS || g_fail_kind == FAIL_NO_ROMFS;
                printf("%s%s. %s\n", wrong ? "wrong-input game " : "", job.c_str(), hint.c_str());
                fflush(stdout);
            }
            if (failed || !app_game_ready(g_root.c_str()) || !note_setup_source()) return 1;
            const char *ini = getenv("LARECOMP_SETTINGS");
            if (!ini || !*ini) ini = "3dnewworld.ini";
            if (!file_exists(ini)) { settings_load(); settings_save(); }
            if (!file_exists(ini)) return 1;
            return printf("progress 1.0000 Game files ready.\n") < 0 || fflush(stdout) ? 1 : 0;
        }
        plat_sleep_until_ns(now + 100000000ull);
    }
}

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_src = files[0];
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ background: the game's own title pictures
// 3D World + Bowser's Fury has no movies (romfs: layouts, models, effects, sound). Its title screen's archive,
// romfs/LayoutData/RCS_TopMenu.szs, holds a picture of each game, as the game shows them: Super Mario 3D World's key
// art (its logo in it, 1920 x 1080) and Bowser's Fury's (1920 x 1818, panned), with Bowser's Fury's logo (684 x 432)
// laid over it. Read from the player's own files once they're set up: Yaz0 -> SARC -> layout.lyarc (SARC) -> its BNTX,
// whose textures are RGBA8 in the GPU's block-linear layout. Decoded on a thread (about a tenth of a second), then the
// start screen shows them in turn, each slowly zooming or panning, crossfading - after PrimeRecomp's Tallon IV movie.
enum { ART_3DW, ART_BF, ART_BF_LOGO, ART_N };
static const char *const ART_NAMES[ART_N] = {"SKPTitle3DWorld01", "SKPTitleSingleMode", "SKPTitleSingleModeLogo"};
struct ArtPic { std::vector<uint8_t> rgba; int w = 0, h = 0; uint64_t tex = 0; };
static struct {
    std::atomic<int> state{0};  // 0 not asked, 1 decoding, 2 decoded (pixels here), 3 none (missing / unreadable)
    ArtPic pic[ART_N];
    bool shown;                 // drawn (game files set up); cleared when they're gone
    double t0;                  // when the textures were made (the fade-in and the turns start there)
    pthread_t th;
} g_art;

static uint32_t rd16(const uint8_t *p, bool le) { return le ? p[0] | p[1] << 8 : p[0] << 8 | p[1]; }
static uint32_t rd32(const uint8_t *p, bool le) {
    return le ? p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24 : (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}
static uint64_t rd64le(const uint8_t *p) { return rd32(p, true) | (uint64_t)rd32(p + 4, true) << 32; }

// Yaz0 (Nintendo's LZ77): in -> out, false if it's not Yaz0 or is cut short
static bool yaz0_decode(const std::vector<uint8_t> &in, std::vector<uint8_t> &out) {
    if (in.size() < 16 || memcmp(in.data(), "Yaz0", 4)) return false;
    size_t n = rd32(&in[4], false), s = 16, o = 0;
    if (n > (256u << 20)) return false;
    out.assign(n, 0);
    while (o < n) {
        if (s >= in.size()) return false;
        uint8_t code = in[s++];
        for (int b = 0; b < 8 && o < n; b++, code <<= 1) {
            if (code & 0x80) {  // (a literal byte)
                if (s >= in.size()) return false;
                out[o++] = in[s++];
                continue;
            }
            if (s + 1 >= in.size()) return false;  // (a copy: distance 1..4096, length 3..273)
            uint32_t b1 = in[s], b2 = in[s + 1];
            s += 2;
            size_t dist = ((b1 & 0xF) << 8 | b2) + 1, len = b1 >> 4;
            if (!len) {
                if (s >= in.size()) return false;
                len = in[s++] + 0x12;
            } else len += 2;
            if (dist > o || len > n - o) return false;
            for (size_t i = 0; i < len; i++, o++) out[o] = out[o - dist];
        }
    }
    return true;
}

// A SARC archive's file: the one named want, or (want "*.ext") the first ending in .ext; its bytes' offset and size
static bool sarc_find(const uint8_t *d, size_t n, const char *want, size_t *at, size_t *len) {
    if (n < 0x14 || memcmp(d, "SARC", 4)) return false;
    bool le = d[6] == 0xFF && d[7] == 0xFE;
    size_t sfat = rd16(d + 4, le), data = rd32(d + 0xC, le);
    if (sfat + 12 > n || memcmp(d + sfat, "SFAT", 4)) return false;
    size_t nodes = rd16(d + sfat + 6, le), names = sfat + 12 + nodes * 16 + 8;  // (the SFNT header: 8 bytes)
    if (names > n) return false;
    bool suffix = want[0] == '*';
    size_t wl = strlen(want + suffix);
    for (size_t i = 0; i < nodes; i++) {
        const uint8_t *e = d + sfat + 12 + i * 16;
        uint32_t attr = rd32(e + 4, le), b = rd32(e + 8, le), end = rd32(e + 12, le);
        if (!(attr & 0x01000000)) continue;  // (no name)
        size_t no = names + (size_t)(attr & 0xFFFF) * 4;
        if (no >= n) continue;
        const char *nm = (const char *)d + no;
        size_t nl = strnlen(nm, n - no);
        bool match = suffix ? nl >= wl && !memcmp(nm + nl - wl, want + 1, wl) : nl == wl && !memcmp(nm, want, wl);
        if (!match || b > end || data + end > n) continue;
        *at = data + b, *len = end - b;
        return true;
    }
    return false;
}

// A BNTX's RGBA8 texture by name (the part before its '^'), deswizzled into pic; false if it isn't there or isn't RGBA8
static bool bntx_rgba(const uint8_t *d, size_t n, const char *name, ArtPic *pic) {
    for (size_t i = 0; i + 0x78 <= n; i++) {
        if (memcmp(d + i, "BRTI", 4)) continue;
        const uint8_t *t = d + i;
        uint32_t fmt = rd32(t + 0x1C, true), w = rd32(t + 0x24, true), h = rd32(t + 0x28, true), blk = rd32(t + 0x34, true);
        uint64_t name_off = rd64le(t + 0x60), ptrs = rd64le(t + 0x70);
        if (name_off + 2 > n || ptrs + 8 > n) continue;
        size_t nl = rd16(d + name_off, true);
        if (name_off + 2 + nl > n) continue;
        std::string nm((const char *)d + name_off + 2, nl);
        if (nm.substr(0, nm.find('^')) != name) continue;
        uint64_t at = rd64le(d + ptrs);
        // (RGBA8: 0x0b01 / 0x0b06 sRGB - the bytes go to the screen as they are, like the game's sRGB sampling)
        if ((fmt >> 8) != 0x0b || !w || !h || w > 4096 || h > 4096 || blk > 5) return false;
        uint64_t rows = 8ull << blk, pitch = ((uint64_t)w * 4 + 63) / 64 * 64;  // (GOBs: 64 bytes x 8 rows)
        if (at + pitch * ((h + rows - 1) / rows * rows) > n) return false;
        pic->rgba.resize((size_t)w * h * 4);
        tegra_deswizzle(d + at, pic->rgba.data(), w, h, 1, 4, blk, 0);
        pic->w = (int)w, pic->h = (int)h;
        return true;
    }
    return false;
}

static void *art_thread(void *arg) {
    std::string path = *(std::string *)arg + "/romfs/LayoutData/RCS_TopMenu.szs";
    delete (std::string *)arg;
    std::vector<uint8_t> szs, sarc;
    if (FILE *f = fopen(path.c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && n < (64l << 20)) {
            szs.resize((size_t)n);
            if (fread(szs.data(), 1, szs.size(), f) != szs.size()) szs.clear();
        }
        fclose(f);
    }
    size_t at, len, bat, blen;
    int got = 0;
    if (yaz0_decode(szs, sarc) && sarc_find(sarc.data(), sarc.size(), "layout.lyarc", &at, &len) &&
        sarc_find(sarc.data() + at, len, "*.bntx", &bat, &blen))
        for (int i = 0; i < ART_N; i++) got += bntx_rgba(sarc.data() + at + bat, blen, ART_NAMES[i], &g_art.pic[i]);
    fprintf(stderr, "[launcher] title pictures: %d of %d from RCS_TopMenu.szs%s\n", got, ART_N,
            szs.empty() ? " (not found)" : "");
    g_art.state = g_art.pic[ART_3DW].w || g_art.pic[ART_BF].w ? 2 : 3;
    return NULL;
}

// Game files set up: show the title pictures (decoded the first time, on a thread)
static void load_background(void) {
    g_art.shown = true;
    int idle = 0;
    if (!g_art.state.compare_exchange_strong(idle, 1)) return;
    if (pthread_create(&g_art.th, NULL, art_thread, new std::string(g_root)) == 0) pthread_detach(g_art.th);
    else g_art.state = 3;
}

// Game files gone: back to the plain backdrop
static void bg_close(void) { g_art.shown = false; }

// Each start-screen frame: the decoded pictures into textures (once)
static void bg_update(void) {
    if (g_art.state != 2) return;
    for (ArtPic &p : g_art.pic)
        if (p.w && !p.tex) {
            p.tex = vk_imgui_texture_rgba(p.rgba.data(), p.w, p.h);
            std::vector<uint8_t>().swap(p.rgba);
        }
    if (!g_art.t0) {  // (test: LARECOMP_LAUNCHER_ART_T=<seconds> - start that far into the turns)
        const char *e = getenv("LARECOMP_LAUNCHER_ART_T");
        g_art.t0 = SDL_GetTicksNS() / 1e9 - (e ? atof(e) : 0);
    }
}

// The start screen handing the window to the game: textures gone with the backend (next time: made again)
static void bg_release(void) {
    vk_imgui_texture_free_all();
    if (g_art.state == 1) return;  // (still decoding: the thread fills pic, bg_update makes the textures later)
    for (ArtPic &p : g_art.pic) p = ArtPic();
    g_art.state = 0, g_art.t0 = 0, g_art.shown = false;
}

// The part of a w x h picture covering the window (cropped, never stretched) at zoom z >= 1, centred on (fx, fy)
// (0..1 of the picture), kept inside it
static void cover_uv(float w, float h, ImVec2 ds, float z, float fx, float fy, ImVec2 *uv0, ImVec2 *uv1) {
    float ia = w / h, wa = ds.x / ds.y, uw = 1, vh = 1;
    if (wa > ia) vh = ia / wa;
    else uw = wa / ia;
    uw /= z, vh /= z;
    float u0 = fminf(fmaxf(fx - uw / 2, 0), 1 - uw), v0 = fminf(fmaxf(fy - vh / 2, 0), 1 - vh);
    *uv0 = ImVec2(u0, v0), *uv1 = ImVec2(u0 + uw, v0 + vh);
}
static float smooth01(float x) { x = fminf(fmaxf(x, 0), 1); return x * x * (3 - 2 * x); }

// The backdrop: the title pictures in turn (12 s each, 1.8 s crossfades; 3D World's slowly zooming in, Bowser's Fury's
// panning down from the lightning to Mario and Bowser Jr., its logo top right), or - no game files - the sky blue of the
// game's menus with rows of soft dots
static void backdrop_draw(ImDrawList *bg, ImVec2 o, ImVec2 ds) {
    ImVec2 e(o.x + ds.x, o.y + ds.y);
    bg->AddRectFilledMultiColor(o, e, IM_COL32(40, 132, 222, 255), IM_COL32(40, 132, 222, 255), IM_COL32(150, 210, 255, 255),
                                IM_COL32(150, 210, 255, 255));
    float step = ds.y / 14, r = step * 0.16f;
    for (int row = 0; o.y + row * step < e.y + step; row++)
        for (float x = o.x + (row & 1) * step * 0.5f; x < e.x + step; x += step)
            bg->AddCircleFilled(ImVec2(x, o.y + row * step), r, IM_COL32(255, 255, 255, 26), 12);
    ArtPic &a = g_art.pic[ART_3DW], &b = g_art.pic[ART_BF];
    if (!g_art.shown || !g_art.t0 || (!a.tex && !b.tex)) return;
    double t = SDL_GetTicksNS() / 1e9 - g_art.t0;
    const double hold = 12, fade = 1.8, turn = hold + fade;
    int n = (a.tex ? 1 : 0) + (b.tex ? 1 : 0);
    ArtPic *order[2] = {a.tex ? &a : &b, &b};
    float in = smooth01((float)(t / 0.8));  // (the first one fades in over the plain backdrop)
    auto draw = [&](ArtPic *p, double since, float alpha) {  // since: seconds since it began coming in
        float prog = (float)(since / (hold + 2 * fade)), z, fx = 0.5f, fy;
        if (p == &a) z = 1.0f + 0.07f * smooth01(prog), fy = 0.45f;   // (in on the logo and Cat Mario)
        else z = 1.03f, fy = 0.05f + 0.9f * smooth01(prog);           // (the tall picture: top to bottom)
        ImVec2 uv0, uv1;
        cover_uv((float)p->w, (float)p->h, ds, z, fx, fy, &uv0, &uv1);
        bg->AddImage((ImTextureID)p->tex, o, e, uv0, uv1, IM_COL32(255, 255, 255, (int)(alpha * 255)));
        ArtPic &logo = g_art.pic[ART_BF_LOGO];
        if (p == &b && logo.tex) {  // (as the game lays it on the picture: top right, a little shadow under)
            float lh = ds.y * 0.27f, lw = lh * logo.w / logo.h, m = ds.y * 0.05f;
            ImVec2 la(e.x - m - lw, o.y + m * 0.8f), lb(e.x - m, o.y + m * 0.8f + lh);
            bg->AddImage((ImTextureID)logo.tex, la, lb, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, (int)(alpha * 255)));
        }
    };
    if (n == 1) {  // (one picture: it just zooms in and out)
        double c = fmod(t, 2 * hold);
        draw(order[0], c < hold ? c : 2 * hold - c, in);
        return;
    }
    long k = (long)(t / turn);
    double u = t - k * turn;
    ArtPic *cur = order[k & 1], *next = order[(k + 1) & 1];
    draw(cur, u + (k ? fade : 0), in);
    if (u > hold) draw(next, u - hold, smooth01((float)((u - hold) / fade)));
}

// ------------------------------------------------------------------ screen
static ImFont *g_font_title, *g_font_menu, *g_font_small;
enum Page { MAIN, SETTINGS, SETUP };  // SETTINGS: the in-game menu's tabs (runtime/ui/menu.mm)
static int g_refocus = MAIN;  // back on the main page: select the item of the page we came from (controllers)

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
bool menu_window_header(float scale, ImFont *title_font, const char *title);  // menu.mm
bool menu_key_event(const SDL_Event *e, void (*emit)(ImGuiKey key, bool down, void *ctx), void *ctx);  // menu.mm
void menu_tabs_focus(bool first_tab);
extern int g_tab_request_ext;
extern "C" void menu_apply_window_requests(void *sdl_window);
extern "C" int g_start_screen;
// --play / --preload-shaders (runtime/main.c): the start screen plays by itself, once the shaders are built
extern "C" { bool g_cli_play; }  // runtime/hle/game.c: the start screen is up (no game loaded: don't read its memory)

// ---- the start screen's look: 3D World's pause menu (theme.h w3d). k: the scale, 1 at 1080 lines.
static float ui_k(void) { return ImGui::GetIO().DisplaySize.y / 1080.0f; }
// The loaded font for text px tall: the smallest at least about that size (text drawn far from its font's own size
// goes thin when much smaller, blurry when larger - the 5120 x 2160 window's header)
static ImFont *font_at(float px) {
    for (ImFont *f : {g_font_small, g_font_menu, g_font_title})
        if (f && f->FontSize >= px * 0.9f) return f;
    return g_font_title;
}

// A pill button at the cursor, w x h, its label in the menu font at size fs. Lit (red, crescents) while it has the
// keyboard / controller focus; moving the mouse over one moves the focus there, so only one is ever lit. True when
// pressed (click, Enter, the controller's confirm button).
static bool pill_button(const char *label, float w, float h, float fs, bool enabled = true) {
    float k = ui_k();
    ImGui::BeginDisabled(!enabled);
    ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);
    // (EnableNav: otherwise an InvisibleButton can't be reached with the d-pad / arrow keys - ImGui 1.91)
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the pill shows the selection, not ImGui's box)
    bool clicked = ImGui::InvisibleButton("##b", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    ImGuiIO &io = ImGui::GetIO();
    bool lit = ImGui::IsItemFocused();
    if (!lit && ImGui::IsItemHovered() && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0))
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow()), lit = true;
    ImGui::PopID();
    float pulse = 0.5f + 0.5f * sinf((float)ImGui::GetTime() * 4.5f);
    w3d::pill(ImGui::GetWindowDrawList(), at, ImVec2(at.x + w, at.y + h), lit, !enabled, pulse, k, font_at(fs), fs, label);
    ImGui::EndDisabled();
    return clicked;
}

// A popup in that look: white with round corners, a navy header with the title, gray text. popup_begin: true when
// open (then popup_end after its contents).
static bool popup_begin(const char *id, const char *title, float width) {
    float k = ui_k();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.9f, width * k), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(48 * k, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 30 * k);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(1, 1, 1, 1));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    if (!open) return false;
    ImGui::PushFont(g_font_small);
    ImGui::SetWindowFontScale(1.05f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(w3d::ink));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImGui::ColorConvertU32ToFloat4(w3d::gray));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetWindowPos();
    float w = ImGui::GetWindowWidth(), hh = 96 * k, fs = 50 * k;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + hh), w3d::navy, 30 * k, ImDrawFlags_RoundCornersTop);
    w3d::zigzag(dl, p.x + 9 * k, p.x + w - 9 * k, p.y + hh, w3d::navy, k);
    ImFont *tf = font_at(fs);
    ImVec2 ts = tf->CalcTextSizeA(fs, FLT_MAX, 0, title);
    w3d::title_text(dl, tf, fs, ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (hh - ts.y) * 0.5f), title, k);
    ImGui::Dummy(ImVec2(0, hh + 22 * k));
    return true;
}
static void popup_end(void) {
    ImGui::Dummy(ImVec2(0, 34 * ui_k()));
    ImGui::PopStyleColor(2);
    ImGui::SetWindowFontScale(1);
    ImGui::PopFont();
    ImGui::EndPopup();
}
// buttons side by side in a popup, centered (n of them, each w wide)
static void popup_buttons_at(int n, float w) {
    float k = ui_k(), gap = 34 * k, total = n * w + (n - 1) * gap;
    ImGui::SetCursorPosX((ImGui::GetWindowWidth() - total) * 0.5f);
}

// The first Play ever (settings.menu_tip_seen): a note on opening the 3DNewWorld menu in game (it isn't obvious),
// OK starts the game. Returns true once OK is pressed. (LAS Recomp asked "authentic 16:9 or unlocked?" first; the
// Aspect ratio setting only matters on windows wider than 16:9, so that isn't asked.)
static bool g_tip_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:tip)
static bool g_update_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:update)
static bool menu_tip(float) {
    bool go = false;
    if (!popup_begin("##menutip", "Before you play", 860)) return false;
    float k = ui_k();
    // both sticks pressed in first (Steam keeps the home button for its overlay), then the home button
    static const char *const home[] = {"Home button", "Xbox button", "PlayStation button"};  // (bind_label_family)
    static const char *const sticks[] = {"both sticks pressed in", "LS + RS pressed in", "L3 + R3"};
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted("3DNewWorld has its own menu: field of view, gyro aiming, resolution, controls and more.");
    ImGui::Spacing();
    int fam = bind_label_family() % 3;
    ImGui::Text("Open it in game with F1, or on a controller with %s (or the %s).", sticks[fam], home[fam]);
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 26 * k));
    popup_buttons_at(1, 260 * k);
    bool ok = pill_button("OK", 260 * k, 64 * k, 34 * k);
    ImGui::SetItemDefaultFocus();  // (the last item: OK)
    if (ok || ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
        g_settings.menu_tip_seen = true;
        settings_save();
        ImGui::CloseCurrentPopup();
        go = true;
    }
    popup_end();
    return go;
}

// The start screen's Update item (issue #36, runtime/update.c): what's new, then Update now (installed here, then
// restarted) or, where this copy can't install it, the release page
static void update_popup(float) {
    UpdateInfo u;
    char msg[300], title[80];
    int st = update_state(&u, NULL, msg, sizeof msg);
    snprintf(title, sizeof title, "3DNewWorld %s", u.tag[0] == 'v' ? u.tag + 1 : u.tag);
    if (!popup_begin("##update", title, 980)) return;
    float k = ui_k();
    ImGui::PushTextWrapPos(0);
    if (u.name[0]) ImGui::TextUnformatted(u.name);
    ImGui::Spacing();
    if (st == UPD_FAILED) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(w3d::warn), "%s", msg);
        ImGui::TextDisabled("3DNewWorld is as it was. The release page has the download.");
    } else {
        for (int i = 0; i < u.nnews; i++) ImGui::BulletText("%s", u.news[i]);
        ImGui::Spacing();
        ImGui::TextDisabled(u.installs ? "Your game files, saves and settings stay. 3DNewWorld restarts by itself."
                                       : "Download it from the release page (this copy can't update itself).");
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 26 * k));
    float bw = 250 * k, bh = 64 * k, fs = 32 * k;
    bool install = st == UPD_AVAILABLE && u.installs;
    popup_buttons_at(install ? 3 : 2, bw);
    if (install) {
        bool now = pill_button("Update now", bw, bh, fs);
        ImGui::SetItemDefaultFocus();  // (the last item: Update now)
        if (now) update_install_start(), ImGui::CloseCurrentPopup();
        ImGui::SameLine(0, 34 * k);
    }
    if (pill_button(u.installs && st != UPD_FAILED ? "Release notes" : "Release page", bw, bh, fs)) SDL_OpenURL(u.page);
    ImGui::SameLine(0, 34 * k);
    if (pill_button("Not now", bw, bh, fs) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        ImGui::CloseCurrentPopup();
    popup_end();
}

// Save sync (runtime/savesync.h), when it's on: where it stands and, when this device and another both changed the
// save, the choice - this device's save or the server's, each asked again before it's done. Opened by the start
// screen's Choose a Save (by itself the first time a conflict shows) and from Settings > Prelaunch > Saves.
static void sync_popup(float) {
    static int ask, focus = -1, focus_frames;  // ask: 0 the choices; 1 keep this device's?; 2 use the server's?
    if (!popup_begin("##savesync", "Save sync", 980)) {
        ask = 0, focus = -1;
        return;
    }
    float k = ui_k(), bw = 640 * k, bh = 64 * k, fs = 32 * k;
    RecompSavesStatus st;
    recomp_saves_status(&st);
    bool conflict = st.phase == RECOMP_SAVES_CONFLICT;
    if (!conflict) ask = 0;
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(st.text);
    if (conflict) {
        char sides[640];
        savesync_sides(&st, sides, sizeof sides);
        ImGui::Spacing();
        ImGui::TextDisabled("%s", sides);
        ImGui::Spacing();
        if (ask == 1) ImGui::Text("Keep this device's save? It goes to the server; the server's stays in its history.");
        if (ask == 2) ImGui::Text("Use the server's save? It replaces this device's, which is kept as a backup.");
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 20 * k));
    bool back = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    int step = conflict ? ask : 3;
    auto pill = [&](const char *label, bool focus_here) {  // (stacked, centered; each step's selection on focus_here's)
        popup_buttons_at(1, bw);
        bool pressed = pill_button(label, bw, bh, fs);
        if (focus_here && focus != step) focus = step, focus_frames = 0;
        if (focus_here && focus_frames < 3) {  // (a step's first frames: the controller's cursor here, shown - ImGui's own
            ImGui::SetItemDefaultFocus();      //  pick for a popup that just opened comes later in the frame)
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::SetNavCursorVisible(true);
            focus_frames++;
        }
        return pressed;
    };
    if (step == 0) {
        if (pill("Keep this device's save", true)) ask = 1;
        if (pill("Use the server's save", false)) ask = 2;
        if (pill("Not now", false) || back) ImGui::CloseCurrentPopup();
    } else if (step <= 2) {
        if (pill(step == 1 ? "Yes, keep this device's save" : "Yes, use the server's save", false)) {
            if (step == 1) recomp_saves_keep_local();
            else recomp_saves_use_server();
            ask = 0;
        }
        if (pill("Cancel", true) || back) ask = 0;
    } else {
        bool again = st.phase == RECOMP_SAVES_OFFLINE || st.phase == RECOMP_SAVES_FAILED;
        if (again && pill("Try again", true)) recomp_saves_retry();
        if (pill("OK", !again) || back) ImGui::CloseCurrentPopup();
    }
    popup_end();
}

// The confirm prompt, as the game's control bar shows one, for the controller in use (or the keyboard's Enter): a
// round button with its letter (PlayStation: a cross), then the word. right: where it ends; returns where it starts.
static float prompt_draw(ImDrawList *dl, float right, float cy, const char *word) {
    float k = ui_k(), fs = 31 * k, r = 18 * k;
    ImFont *f = font_at(fs);
    ImVec2 ws = f->CalcTextSizeA(fs, FLT_MAX, 0, word);
    float x = right - ws.x;
    dl->AddText(f, fs, ImVec2(x, cy - ws.y * 0.5f), w3d::white, word);
    x -= 12 * k;
    int npads = 0, fam = 0;
    if (const char *t = getenv("LARECOMP_LAUNCHER_PAD")) npads = 1, fam = atoi(t);  // (test: as if that family's)
    else if (!launcher_test_run()) SDL_free(SDL_GetGamepads(&npads)), fam = bind_label_family();
    if (npads <= 0) {  // (no controller: Enter on a key cap)
        float ks = fs * 0.78f;
        ImVec2 ts = f->CalcTextSizeA(ks, FLT_MAX, 0, "Enter");
        float kw = ts.x + 22 * k;
        dl->AddRectFilled(ImVec2(x - kw, cy - r), ImVec2(x, cy + r), IM_COL32(248, 248, 248, 255), 8 * k);
        dl->AddText(f, ks, ImVec2(x - kw + 11 * k, cy - ts.y * 0.5f), w3d::ink, "Enter");
        return x - kw;
    }
    // (fam: 0 Nintendo, 1 Xbox, 2 PlayStation, 3 GameCube - A confirms, on PlayStation the cross)
    ImVec2 c(x - r, cy);
    dl->AddCircleFilled(c, r, fam == 1 ? IM_COL32(92, 168, 38, 255) : fam == 3 ? IM_COL32(0, 166, 136, 255) : IM_COL32(248, 248, 248, 255), 28);
    if (fam == 2) {
        float a = r * 0.42f;
        ImU32 blue = IM_COL32(96, 140, 226, 255);
        dl->AddLine(ImVec2(c.x - a, c.y - a), ImVec2(c.x + a, c.y + a), blue, 3.4f * k);
        dl->AddLine(ImVec2(c.x + a, c.y - a), ImVec2(c.x - a, c.y + a), blue, 3.4f * k);
    } else {
        ImVec2 as = f->CalcTextSizeA(fs * 0.82f, FLT_MAX, 0, "A");
        dl->AddText(f, fs * 0.82f, ImVec2(c.x - as.x * 0.5f, c.y - as.y * 0.52f), fam == 0 ? w3d::ink : w3d::white, "A");
    }
    return x - 2 * r;
}

// Controllers, as in the in-game menu (runtime/ui/menu.mm): read straight from SDL; A confirms, B goes back (the face
// buttons as the Face buttons setting has them: bind_face_label); d-pad / left stick move.
// (ImGui's own SDL gamepad handling is switched off: it used the Xbox layout and, per the user, didn't work on the
// start screen.)
static ImGuiKey launcher_pad_key(SDL_JoystickID which, Uint8 b) {
    switch (bind_face_label(which, b)) {
    case BIND_A: return ImGuiKey_GamepadFaceDown;   // activate
    case BIND_B: return ImGuiKey_GamepadFaceRight;  // back
    case BIND_X: return ImGuiKey_GamepadFaceUp;
    case BIND_Y: return ImGuiKey_GamepadR3;  // (not FaceLeft: ImGui's window-switching key - menu.mm key_from_pad)
    default: break;
    }
    switch (b) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// A test run (hidden window, or a start-screen picture): the user's controllers are left alone - none opened, their
// buttons ignored
static bool launcher_test_run(void) {
    static int t = -1;
    if (t < 0) t = getenv("LARECOMP_HIDDEN") || getenv("LARECOMP_LAUNCHER_SHOT");
    return t;
}

static void launcher_pad_open_all(void) {
    if (launcher_test_run()) return;
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
}

// true when the event was a controller event (handled here)
static bool launcher_pad_event(const SDL_Event &e) {
    ImGuiIO &io = ImGui::GetIO();
    if (launcher_test_run())
        return e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
               e.type == SDL_EVENT_GAMEPAD_BUTTON_UP || e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION;
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        SDL_OpenGamepad(e.gdevice.which);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        ImGuiKey k = launcher_pad_key(e.gbutton.which, e.gbutton.button);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only; the stick scrolls):
        // pressed past half way, released under 0.3
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            static bool held[4];  // left, right, up, down
            bool x = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX;
            int neg = x ? 0 : 2, pos = neg + 1;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            for (int i : {neg, pos}) {
                float m = i == neg ? -v : v;
                bool now = held[i] ? m > 0.3f : m > 0.5f;
                if (now != held[i]) { held[i] = now; io.AddKeyEvent(keys[i], now); }
            }
        }
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, v > 0.3f, v > 0.3f ? v : 0);
        } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, v > 0.3f, v > 0.3f ? v : 0);
        }
        return true;
    }
    default: return false;
    }
}

// Returns when PLAY is chosen; QUIT exits.
// Settings' first tab, on the start screen only: the extracted game files (size, delete) and the user's own Switch
// fonts (import / back to the substitute)
// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory)
static void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

// Prelaunch, "Android": Build for Android (android_thread), and once it's built, what to copy where
static void android_section(float sc) {
    (void)sc;
    int st = g_android;
    static int ready = -1, last = -1;  // (android_copy_ready: looked at again when a build ends)
    static double gb = 0;
    if (st != last) ready = -1, last = st;
    if (ready < 0) {
        ready = st == ANDROID_IDLE && android_copy_ready();
        gb = ready ? rt_game_files_size(g_android_dir.c_str()) / 1e9 : 0;
    }
    bool files = file_exists(g_root + "/exefs/main") && file_exists(g_root + "/romfs");
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("3DNewWorld's Android app (experimental) can't build the game code on a phone. Build it here, "
                        "from the game files set up on this computer, then copy one folder to the phone.");
    ImGui::BeginDisabled(!files || st == ANDROID_BUILDING);
    if (w3d::button(ready ? "Build for Android again" : "Build for Android")) android_build_start();
    ImGui::EndDisabled();
    std::string dir = std::string(rt_data_root()) + "/" RT_ANDROID_COPY;
#ifdef _WIN32
    for (char &c : dir) if (c == '/') c = '\\';
#endif
    if (ready) {
        ImGui::SameLine();
#ifdef _WIN32
        if (w3d::button("Show in Explorer##android")) reveal_folder(dir);
#elif defined(__linux__)
        if (w3d::button("Open folder##android")) reveal_folder(dir);
#else
        if (w3d::button("Show in Finder##android")) reveal_folder(dir);
#endif
    }
    if (!files) {
        ImGui::TextDisabled("Set up the game files first.");
    } else if (st == ANDROID_FAILED) {
        pthread_mutex_lock(&g_lock);
        std::string why = g_android_why;
        pthread_mutex_unlock(&g_lock);
        ImGui::TextColored(theme::warn, "Couldn't build for Android: %s. The log has the details.", why.c_str());
    } else if (ready) {
        ImGui::TextColored(theme::good, "Ready to copy: the \"extracted\" folder in %s", dir.c_str());
        ImGui::Text("1. Install 3DNewWorld-%s-android.apk (from the same release as this 3DNewWorld) on the phone, "
                    "and open it once.", LARECOMP_VERSION);
        ImGui::Text("2. Connect the phone to this computer with a USB cable, and choose File transfer on the phone.");
        ImGui::Text("3. Copy the \"extracted\" folder into Android > data > io.github.sm3dwrecomp > files on the phone "
                    "(%.1f GB).", gb);
        ImGui::Text("4. Open 3DNewWorld on the phone.");
    }
    ImGui::PopTextWrapPos();
}

static SDL_Window *g_launcher_win;
static bool g_files_deleted;  // set here: the start screen goes back to setting the game files up
// Prelaunch, "Saves": where 3DNewWorld's save is, and a save imported from a Switch emulator or a folder
// (runtime/saveimport.c) - the current one moved aside as a backup, listed with the others to go back to.
// LARECOMP_LAUNCHER_SHOT=<frame>:askimport (test): the list; :askimport<n> the question for its n-th; :import<n> that
// one imported, as if Import was chosen.
static std::string g_save_pick;  // (the folder dialog's pick: SDL calls back on any thread - under g_lock)
static void SDLCALL picked_save_folder(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_save_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}

static std::string when(long long t) {  // "Feb 6, 2026, 23:00"
    time_t tt = (time_t)t;
    struct tm *tm = localtime(&tt);
    char b[64];
    if (!tm || !strftime(b, sizeof b, "%b %d, %Y, %H:%M", tm)) return "?";
    if (b[4] == '0') memmove(b + 4, b + 5, strlen(b + 5) + 1);  // (Feb 6, not Feb 06)
    return b;
}

static std::string save_label(const FoundSave &s) {  // "Eden (joe) - Feb 6, 2026, 23:00 - 266 KB"
    std::string l = !strcmp(s.from, "Backup") ? "Your save before an import" : s.from;
    if (s.user[0]) l += std::string(" (") + s.user + ")";
    char sz[32];
    snprintf(sz, sizeof sz, "%.0f KB", s.bytes / 1024.0 < 1 ? 1 : s.bytes / 1024.0);
    return l + " - " + when(s.mtime) + " - " + sz;
}

static bool own_save(void) {  // (3DNewWorld has a save: what an import moves aside)
    std::string d = std::string(saves_dir()) + "/save_0";
    DIR *dir = opendir(d.c_str());
    bool any = false;
    struct dirent *e;
    while (dir && !any && (e = readdir(dir))) any = e->d_name[0] != '.';
    if (dir) closedir(dir);
    return any;
}

static void saves_section(float sc) {
    static FoundSave found[24], chosen;
    static int nfound;
    static std::string result;
    static bool result_failed, ask, has_own;
    static const char *shot = getenv("LARECOMP_LAUNCHER_SHOT") ? strchr(getenv("LARECOMP_LAUNCHER_SHOT"), ':') : NULL;
    static bool shot_list = shot && !strcmp(shot, ":askimport");
    static int shot_ask = shot && !strncmp(shot, ":askimport", 10) && shot[10] ? atoi(shot + 10) + 1 : 0;
    static int shot_import = shot && !strncmp(shot, ":import", 7) ? atoi(shot + 7) + 1 : 0;
    auto do_import = [&] {
        char backup[1200], msg[600];
        bool ok = saves_import(&chosen, backup, sizeof backup, msg, sizeof msg);
        result = msg, result_failed = !ok;
        if (ok) recomp_saves_saved();  // (save sync: the imported save goes up once the game has started)
        if (ok && backup[0]) {
            const char *base = strrchr(backup, '/');
            result += std::string(" The save you had is kept (") + (base ? base + 1 : backup) +
                      "): Import a save lists it as \"Your save before an import\".";
        }
    };
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("3DNewWorld's save is in %s", saves_dir());
    ImGui::PopTextWrapPos();
    if (w3d::button("Show save folder")) {
        mkdir(saves_dir(), 0755);
        reveal_folder(saves_dir());
    }
    ImGui::SameLine();
    if (w3d::button("Import a save...") || shot_list || shot_ask || shot_import) {
        nfound = saves_find(found, 24);
        if (shot_ask || shot_import) {  // (test: the n-th found)
            int k = (shot_ask ? shot_ask : shot_import) - 1;
            if (k < nfound) {
                chosen = found[k], has_own = own_save();
                if (shot_import) do_import();
                else ask = true;
            }
        } else {
            ImGui::OpenPopup("##importsave");
        }
        shot_list = false, shot_ask = shot_import = 0;
    }
    {   // a folder picked (Choose a folder): its save, then the question
        pthread_mutex_lock(&g_lock);
        std::string pick = g_save_pick;
        g_save_pick.clear();
        pthread_mutex_unlock(&g_lock);
        if (!pick.empty()) {
            if (saves_from_folder(pick.c_str(), &chosen)) ask = true, has_own = own_save();
            else result = "No Super Mario 3D World + Bowser's Fury save in " + pick + " (its GameData.bin).", result_failed = true;
        }
    }
    if (!result.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(result_failed ? theme::warn : theme::accent, "%s", result.c_str());
        ImGui::PopTextWrapPos();
    }
    // (the dialogs: the start screen's popups - a white card, the title in its navy header, pill buttons)
    float bw = 260 * sc, bh = 64 * sc, bfs = 32 * sc;
    if (popup_begin("##importsave", "Import a save", 980)) {
        ImGui::PushTextWrapPos(0);
        if (!nfound)
            ImGui::TextDisabled("No Super Mario 3D World + Bowser's Fury saves found in Ryujinx, yuzu, suyu, Sudachi, Citron, Eden or "
                                "torzu.");
        else
            ImGui::TextDisabled("Super Mario 3D World + Bowser's Fury saves found on this computer, latest first:");
        ImGui::Spacing();
        for (int i = 0; i < nfound; i++) {
            ImGui::PushID(i);
            if (ImGui::Selectable(save_label(found[i]).c_str())) {
                chosen = found[i], ask = true, has_own = own_save();
                ImGui::CloseCurrentPopup();
            }
            if (i == 0) ImGui::SetItemDefaultFocus();
            if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) ImGui::SetItemTooltip("%s", found[i].dir);
            ImGui::PopID();
        }
        ImGui::Spacing();
        ImGui::TextDisabled("From a Switch (a save backup, such as JKSV's) or a portable emulator: choose its folder.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 20 * sc));
        popup_buttons_at(2, bw);
        if (pill_button("Choose a folder...", bw, bh, bfs)) {
            SDL_ShowOpenFolderDialog(picked_save_folder, NULL, g_launcher_win, NULL, false);
            ImGui::CloseCurrentPopup();
        }
        if (!nfound) ImGui::SetItemDefaultFocus();
        ImGui::SameLine(0, 34 * sc);
        if (pill_button("Cancel", bw, bh, bfs) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        popup_end();
    }
    if (ask) ImGui::OpenPopup("##importask"), ask = false;
    if (popup_begin("##importask", "Import this save?", 980)) {
        ImGui::PushTextWrapPos(0);
        ImGui::Text("%s", save_label(chosen).c_str());
        ImGui::TextDisabled("%s", chosen.dir);
        ImGui::Spacing();
        if (has_own) {
            ImGui::Text("It replaces 3DNewWorld's save - every slot in it.");
            ImGui::TextDisabled("Yours is kept: moved aside, and listed under Import a save to go back to.");
        } else {
            ImGui::Text("3DNewWorld has no save yet: this becomes it.");
        }
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 20 * sc));
        popup_buttons_at(2, bw);
        if (pill_button("Import", bw, bh, bfs)) {
            do_import();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, 34 * sc);
        bool cancel = pill_button("Cancel", bw, bh, bfs);
        ImGui::SetItemDefaultFocus();
        if (cancel || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        popup_end();
    }
}

static void prelaunch_tab(float sc) {
    auto heading = [&](const char *t) {  // (navy, a light line on from it: the option rows' section headings)
        w3d::heading(t);
        ImGui::Spacing();
    };
    heading("Game files");
    static double gb = -1;
    if (gb < 0) gb = rt_game_files_size(g_root.c_str()) / 1e9;
#ifdef _WIN32
    if (w3d::button("Show in Explorer")) reveal_folder(g_root);
#elif defined(__linux__)
    if (w3d::button("Open folder")) reveal_folder(g_root);
#else
    if (w3d::button("Show in Finder")) reveal_folder(g_root);
#endif
    ImGui::SameLine();
    static bool shot_del = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askdelete");
    if (w3d::button("Delete game files") || shot_del) ImGui::OpenPopup("##delfiles"), shot_del = false;  // (test: :askdelete)
    if (popup_begin("##delfiles", "Delete the game files?", 980)) {
        float bw = 260 * sc, bh = 64 * sc, bfs = 32 * sc;
        ImGui::PushTextWrapPos(0);
        ImGui::Text("This deletes 3DNewWorld's copy of the game files (%.1f GB).", gb);
        ImGui::TextDisabled("Saves and settings are kept. Your own game files aren't touched.");
        if (rt_dev_mode()) {  // (a source checkout: the files are the project's own extracted/)
            bool abs = !g_root.empty() && (g_root[0] == '/' || (g_root.size() > 1 && g_root[1] == ':'));
            std::string where = abs ? g_root : std::string(rt_data_root()) + "/" + g_root;
            ImGui::TextColored(theme::bad, "Dev checkout: this is %s", where.c_str());
        }
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 20 * sc));
        popup_buttons_at(2, bw);
        if (pill_button("Delete", bw, bh, bfs)) {
            bool ok = rt_remove_game_files(g_root.c_str());  // (runtime/paths.c: only what the extraction made)
            if (file_exists(g_android_dir)) {  // (Build for Android's copy for the phone: links to those)
                rt_remove_game_files(g_android_dir.c_str());
                rmdir(RT_ANDROID_COPY);  // (only if empty)
            }
            set_job(ok ? "Game files deleted." : "Could not delete the game files (not in 3DNewWorld's data folder?).", !ok);
            g_files_deleted = true, gb = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, 34 * sc);
        bool cancel = pill_button("Cancel", bw, bh, bfs);
        ImGui::SetItemDefaultFocus();
        if (cancel || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        popup_end();
    }
    {
        bool on = g_settings.setup_all_cores;
        if (w3d::checkbox("Use all processor cores to set up", &on)) g_settings.setup_all_cores = on, settings_save();
        ImGui::TextDisabled("Setup finishes sooner. Turn it off if setup fails, or your PC freezes or restarts during it.");
    }
#ifndef __ANDROID__
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Android");
    android_section(sc);
#endif
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Saves");
    saves_section(sc);
    {   // save sync (runtime/savesync.h), when it's on
        RecompSavesStatus st;
        recomp_saves_status(&st);
        if (st.phase != RECOMP_SAVES_OFF) {
            bool trouble = st.phase == RECOMP_SAVES_CONFLICT || st.phase == RECOMP_SAVES_OFFLINE || st.phase == RECOMP_SAVES_FAILED;
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0);
            if (trouble) ImGui::TextColored(theme::warn, "Save sync: %s", st.text);
            else ImGui::TextDisabled("Save sync: %s", st.text);
            ImGui::PopTextWrapPos();
            if (st.phase == RECOMP_SAVES_CONFLICT && w3d::button("Choose a save...")) ImGui::OpenPopup("##savesync");
            if ((st.phase == RECOMP_SAVES_OFFLINE || st.phase == RECOMP_SAVES_FAILED) && w3d::button("Try again"))
                recomp_saves_retry();
        }
        sync_popup(sc);
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Updates");  // (runtime/update.c)
    {
        UpdateInfo u;
        char msg[300];
        int st = update_state(&u, NULL, msg, sizeof msg);
        bool on = g_settings.check_updates;
        if (w3d::checkbox("Check for updates when 3DNewWorld starts", &on)) {
            g_settings.check_updates = on;
            settings_save();
            if (on) update_check_start(false);
        }
        ImGui::TextDisabled("Asks GitHub for the latest release; nothing else is sent.");
        ImGui::PushTextWrapPos(0);
        if (st == UPD_CHECKING) ImGui::Text("Checking...");
        else if (st == UPD_AVAILABLE) ImGui::TextColored(theme::accent, "%s is out: %s", tag_label(u.tag).c_str(), u.name);
        else if (st == UPD_NONE && u.tag[0]) ImGui::Text("3DNewWorld is up to date (the latest is %s).", tag_label(u.tag).c_str());
        else if (st == UPD_FAILED) ImGui::TextColored(theme::warn, "%s", msg);
        ImGui::PopTextWrapPos();
        if (st != UPD_CHECKING && st != UPD_DOWNLOADING && st != UPD_INSTALLING) {
            if (w3d::button("Check now")) update_check_start(true);
            if (st == UPD_AVAILABLE) {
                ImGui::SameLine();
                if (w3d::button(u.installs ? "Update now" : "Open the download page")) {
                    if (u.installs) update_install_start();
                    else SDL_OpenURL(u.page);
                }
            }
        }
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("About");
    ImGui::PushTextWrapPos(0);
    ImGui::Text("3DNewWorld %s - Super Mario 3D World + Bowser's Fury, recompiled to run natively on this computer.",
                tag_label(LARECOMP_VERSION).c_str());
    ImGui::TextDisabled("Built from your own copy of the game (Nintendo Switch, v1.0.0 or v1.2.2); nothing of the game is "
                        "included.");
    ImGui::PopTextWrapPos();
}

// Everything dimmed, a card in front (theme.h w3d): the title in its navy header, a progress bar (f: 0..1), a line
// under it and notes under that
static void progress_panel(ImVec2 ds, float sc, const char *title, const char *line, const char *const *notes, int nnotes,
                           float f) {
    ImDrawList *fg = ImGui::GetForegroundDrawList();
    ImVec2 o = ImGui::GetMainViewport()->Pos;
    fg->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), IM_COL32(0, 14, 32, 150));
    float k = sc, tfs = 50 * k, sfs = 30 * k, hh = 96 * k, bar_h = 26 * k;
    ImFont *tf = font_at(tfs), *sf = font_at(sfs);
    ImVec2 ts = tf->CalcTextSizeA(tfs, FLT_MAX, 0, title);
    float line_h = sf->CalcTextSizeA(sfs, FLT_MAX, 0, "A").y;
    float pw = fminf(ds.x * 0.6f, 900 * k);
    for (int i = 0; i < nnotes; i++)  // (wide enough for its text, within the window)
        pw = fmaxf(pw, sf->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]).x + 112 * k);
    pw = fminf(fmaxf(pw, ts.x + 112 * k), ds.x - 32 * k);
    float bar_y = hh + 46 * k, ph = bar_y + bar_h + 28 * k + line_h + (nnotes ? 16 * k + nnotes * line_h : 0) + 46 * k;
    ImVec2 a(o.x + (ds.x - pw) * 0.5f, o.y + (ds.y - ph) * 0.5f), b(a.x + pw, a.y + ph);
    w3d::card(fg, a, b, hh, k);
    w3d::title_text(fg, tf, tfs, ImVec2((a.x + b.x - ts.x) * 0.5f, a.y + (hh - ts.y) * 0.5f), title, k);
    ImVec2 ba(a.x + 56 * k, a.y + bar_y), bb(b.x - 56 * k, a.y + bar_y + bar_h);
    fg->AddRectFilled(ba, bb, w3d::edge, bar_h * 0.5f);
    if (f > 0) fg->AddRectFilled(ba, ImVec2(fmaxf(ba.x + (bb.x - ba.x) * fminf(f, 1), ba.x + bar_h), bb.y), w3d::red, bar_h * 0.5f);
    ImVec2 ls = sf->CalcTextSizeA(sfs, FLT_MAX, 0, line);
    fg->AddText(sf, sfs, ImVec2((a.x + b.x - ls.x) * 0.5f, bb.y + 28 * k), w3d::ink, line);
    for (int i = 0; i < nnotes; i++) {
        ImVec2 ns = sf->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]);
        fg->AddText(sf, sfs, ImVec2((a.x + b.x - ns.x) * 0.5f, bb.y + 28 * k + (i + 1) * line_h + 16 * k), w3d::gray, notes[i]);
    }
}

// The start screen's fonts, in the current ImGui context. Fonts belong to a context: back on the start screen via "Quit
// to Start Screen" (in-place reboot) the previous run's are gone with its context, so they're loaded again (a stale
// pointer here aborted in PushFont - user, 0.1 RC)
static void start_screen_fonts(void) {
    ImGuiIO &io = ImGui::GetIO();
    g_font_small = g_font_menu = g_font_title = NULL;
    // Baloo 2 SemiBold (OFL, shipped: third_party/fonts/Baloo2) - rounded, game-like; it runs small, hence the sizes
    char baloo[1024];
    std::string own = rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo) ? baloo : "";
    const char *fonts[] = {getenv("LARECOMP_LAUNCHER_FONT") ? getenv("LARECOMP_LAUNCHER_FONT") : "",  // (test)
                           own.c_str(), "/System/Library/Fonts/Avenir Next.ttc",
                           "/System/Library/Fonts/Helvetica.ttc", "C:/Windows/Fonts/segoeui.ttf"};
    static const ImWchar ranges[] = {0x20, 0xFF, 0x2039, 0x203A, 0x2192, 0x2192, 0x2713, 0x2713, 0x25B8, 0x25B8, 0};  // + ‹ › → ✓ ▸
    for (const char *p : fonts) {
        if (g_font_menu || !*p || !file_exists(p)) continue;
        bool b2 = p == own.c_str() || getenv("LARECOMP_LAUNCHER_FONT");
        g_font_small = io.Fonts->AddFontFromFileTTF(p, 30 * (b2 ? 1.75f : 1), NULL, ranges);
        g_font_menu = io.Fonts->AddFontFromFileTTF(p, 52 * (b2 ? 1.85f : 1), NULL, ranges);
        g_font_title = io.Fonts->AddFontFromFileTTF(p, 92 * (b2 ? 2.3f : 1), NULL, ranges);
    }
    if (!g_font_menu) g_font_small = g_font_menu = g_font_title = io.Fonts->AddFontDefault();
}

// "Loading shaders": the shader pre-load's progress (runtime/nvn/vulkan/exec.c vk_preload_start), done of total
static void shaders_panel(ImVec2 ds, int done, int total) {
    char line[160];
    int sdone, stotal;
    vk_preload_seed_progress(&sdone, &stotal);
    if (total) snprintf(line, sizeof line, "%d of %d   %d%%", done, total, (int)(100.0 * done / total));
    else if (stotal) snprintf(line, sizeof line, "Finding the game's shaders: %d of %d", sdone, stotal);
    else snprintf(line, sizeof line, "Reading the shader record...");
    const char *notes[] = {"Every shader you've seen before, so nothing pops in or hitches in the game.",
                           "The game starts when they're done."};
    progress_panel(ds, ds.y / 1080.0f, "Loading shaders", line, notes, 2, total ? (float)done / total : 0);
}

// The window's frame pace on the start screen: one frame per refresh of its display (the swapchain presents without
// waiting - mailbox, for the game's own pacing: device.c -, so the start screen alone would draw as fast as the GPU
// goes)
static void start_screen_pace(SDL_Window *win) {
    static uint64_t next_frame;
    const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
    uint64_t period = (uint64_t)(1e9 / (dm && dm->refresh_rate > 1 ? dm->refresh_rate : 60.0f)), now = plat_now_ns();
    bool on_time = next_frame > now && next_frame - now <= period;  // (else late, or the rate changed: start over)
    if (on_time) plat_sleep_until_ns(next_frame);
    next_frame = (on_time ? next_frame : now) + period;
}

// Without the start screen (Android, for now: runtime/main.c) the game waits for the shader pre-load all the same: the
// start screen's "Loading shaders" panel alone, over the title pictures, until it's done; then the window is the
// game's. Before it, the game started beside the pre-load and drew nothing whose shaders weren't built yet - on a
// phone for minutes: a black world, silhouettes (GitHub issue #12). Returns at once when there is nothing to wait for.
// LARECOMP_SHADER_WAIT=1 makes other platforms' test runs that boot straight in (LARECOMP_NO_LAUNCHER) take it too;
// LARECOMP_SHADER_WAIT_SHOT=<png> saves a frame (once the pictures are up) and goes on; LARECOMP_SHADER_WAIT_HOLD=<s>
// keeps the screen up at least that long.
extern "C" void launcher_wait_shaders(const char *root) {
    g_root = root;
    ui_window_init();  // (the window and the device: the pre-load starts with them)
    int done = 0, total = 0;
    if (!vk_preload_progress(&done, &total)) return;
    SDL_Window *win = ui_window();
    uint64_t t0 = plat_now_ns();
    fprintf(stderr, "[launcher] waiting for the shader pre-load before the game starts\n");
    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL;
    start_screen_fonts();
    theme::apply(ImGui::GetStyle());
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
    load_background();
    const char *shot = getenv("LARECOMP_SHADER_WAIT_SHOT");
    uint64_t hold = getenv("LARECOMP_SHADER_WAIT_HOLD") ? (uint64_t)(atof(getenv("LARECOMP_SHADER_WAIT_HOLD")) * 1e9) : 0;
    while (vk_preload_progress(&done, &total) || plat_now_ns() - t0 < hold) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) exit(0);
        }
        start_screen_pace(win);
        static const float clear_col[4] = {0.0f, 0.02f, 0.04f, 1};
        if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }  // (the app in the background: no surface)
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        ImVec2 ds = io.DisplaySize;
        io.FontGlobalScale = ds.y / 720.0f * 0.5f;
        bg_update();
        backdrop_draw(ImGui::GetBackgroundDrawList(), ImVec2(0, 0), ds);  // (the title pictures, or the backdrop)
        shaders_panel(ds, done, total);
        ImGui::Render();
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
        bool save = shot && g_art.t0 && SDL_GetTicksNS() / 1e9 - g_art.t0 > 1.5;  // (the pictures faded in)
        vk_frame_end(save ? shot : NULL);
        if (save) shot = NULL;
    }
    fprintf(stderr, "[launcher] shader pre-load done after %.1f s: the game starts\n", (plat_now_ns() - t0) / 1e9);
    vk_imgui_backend_shutdown();
    bg_release();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
}

extern "C" void launcher_run(const char *root) {
    g_root = root;
    g_start_screen = 1;
    if (getenv("LARECOMP_LAUNCHER_ANDROID")) {  // (test) Build for Android from the game files set up here (no window);
        g_android = ANDROID_BUILDING;           // log, exit
        android_thread(NULL);
        fprintf(stderr, "[launcher] Build for Android -> %s\n", android_copy_ready() ? "READY" : "NOT READY");
        exit(g_android == ANDROID_FAILED);
    }
    find_earlier_copy();
    if (!g_earlier.empty()) rt_copy_saves(g_earlier.c_str(), true);  // (before the window reads the settings)
    ui_window_init();
    SDL_Window *win = ui_window();
    g_launcher_win = win;

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    start_screen_fonts();
    ImGuiStyle &st = ImGui::GetStyle();
    theme::apply(st);  // (theme.h: 3D World's look - popups, their dimming, the widgets in them)
    st.WindowRounding = 30;
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

    update_cleanup();               // (an update's old program files: runtime/update.c)
    // a newer release: the UPDATE item (not in screenshot tests, unless they pretend an older version)
    if (!getenv("LARECOMP_LAUNCHER_SHOT") || getenv("LARECOMP_UPDATE_FROM")) update_check_start(false);
    // an older version's game data image: the game reads the romfs/ folder itself now - 6.8 GB back (issues #11, #15)
    if (check_copied_files(g_root).empty() && file_exists(g_root + "/romfs.bin") &&
        rt_remove_game_file(g_root.c_str(), "romfs.bin"))
        fprintf(stderr, "[launcher] removed the old game data image (romfs.bin)\n");
    bool was_package = remove_package_setup();
    std::string incomplete, status = check_game_files(g_root, &incomplete);
    if (status.empty()) {
        load_background();
        if (!launcher_test_run()) rt_note_copy();  // (a test run isn't one of the player's copies)
    }
    Page page = status.empty() ? MAIN : SETUP;
    if (was_package && !status.empty())
        set_job("Game packages can't be used anymore", true, "3DNewWorld takes the game's extracted exefs and romfs "
                "folders now: choose the folder that holds them, then Set up. Your saves and settings stay.");
    if (status == FILES_INCOMPLETE) set_failure(FAIL_MISSING, incomplete);  // (not set up by itself: it'd fail the same)
    // the last setup on all processor cores was cut short (build_game_code's mark, kept until a setup starts again):
    // said, and not set up by itself again (a PC that restarted under full load would restart again)
    bool cut_short = file_exists(ALL_CORES_MARK);
    if (cut_short && status.empty()) remove_all_cores_mark(), cut_short = false;  // (set up since: stale)
    if (cut_short) {
        fprintf(stderr, "[launcher] the last setup, on all processor cores, didn't finish: not started again by itself\n");
        set_failure(FAIL_CUT_SHORT);
    }
    bool play = false;
    // LARECOMP_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page: settings[:<tab>] / askdelete / setup
    long shot_at = getenv("LARECOMP_LAUNCHER_SHOT") ? atol(getenv("LARECOMP_LAUNCHER_SHOT")) : 0, frame = 0;
    if (shot_at) {
        const char *pg = strchr(getenv("LARECOMP_LAUNCHER_SHOT"), ':');
        if (pg && (!strncmp(pg + 1, "settings", 8) || !strcmp(pg + 1, "askdelete") || !strncmp(pg + 1, "askimport", 9) ||
                   !strncmp(pg + 1, "import", 6)))
            page = SETTINGS, menu_tabs_focus(true);
        if (pg && !strcmp(pg + 1, "setup")) page = SETUP;
        if (const char *p = getenv("LARECOMP_LAUNCHER_PICK")) g_src = p;  // (as if chosen)
        if (pg && !strncmp(pg + 1, "fail", 4)) page = SETUP, set_failure(atoi(pg + 5));  // (the failure messages)
        if (pg && !strncmp(pg + 1, "settings", 8) && pg[9] == ':') g_tab_request_ext = atoi(pg + 10);  // settings:<tab>
        if (pg && !strcmp(pg + 1, "delete")) page = SETUP, g_confirm_delete = true;
        if (pg && !strcmp(pg + 1, "tip")) g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strcmp(pg + 1, "update")) g_update_test = true;  // (the UPDATE dialog, once the check has found one)
    }
    // PLAY chosen while the shader pre-load runs (always: exec.c vk_preload_start): its progress until it's done, then
    // the game
    bool wait_shaders = false;
    bool wait_test = shot_at && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":shaders");  // (test: that panel)

    static int runs;  // (test: =once - only the first time, so a "Quit to Start Screen" reboot lands here)
    const char *ap = getenv("LARECOMP_LAUNCHER_AUTOPLAY");
    // (test: PLAY at once - in the first frame, so it waits for the shader pre-load as PLAY does; --play, runtime/main.c:
    // so too, the first time only - a "Quit to Start Screen" lands on the start screen as it is)
    bool autoplay = (ap || (g_cli_play && !runs)) && status.empty() && !(runs && ap && !strcmp(ap, "once"));
    runs++;
    // an update (game files there, the game code not built for this version) or an earlier copy found: set up by itself
    bool auto_setup = !cut_short && ((check_copied_files(g_root).empty() && !status.empty() && status != FILES_INCOMPLETE) ||
                                     !g_earlier.empty());
    if (const char *t = getenv("LARECOMP_LAUNCHER_EXTRACT")) {  // (test) <folder>, or auto: what the start screen
        g_src = strcmp(t, "auto") ? t : "";                     // starts by itself; set the game files up, log, exit
        g_busy = true;
        extract_thread(NULL);
        fprintf(stderr, "[launcher] setup: %s -> %s\n", g_job.c_str(), check_game_files(g_root).empty() ? "READY" : "NOT READY");
        exit(0);
    }
    const char *setup_env = getenv("LARECOMP_LAUNCHER_SETUP");  // (test) <folder>: Set up started on the start screen
    if (setup_env || auto_setup) {
        g_src = setup_env ? setup_env : "";
        g_busy = true;
        page = SETUP;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
    if (getenv("LARECOMP_LAUNCHER_DELETE")) {  // (test) what DELETE GAME FILES does, logged; then the start screen
        double gb = rt_game_files_size(g_root.c_str()) / 1e9;
        bool ok = rt_remove_game_files(g_root.c_str());
        status = check_game_files(g_root);
        fprintf(stderr, "[launcher] delete %.1f GB: %s -> %s\n", gb, ok ? "ok" : "refused", status.c_str());
        if (!status.empty()) { bg_close(); page = SETUP; }
    }
    while (!play) {
        menu_apply_window_requests(win);  // (the Video tab's Fullscreen)
        vk_preload_start();  // (started with the device already: once)
        if (g_files_deleted) {  // (Settings > Prelaunch deleted them)
            g_files_deleted = false;
            status = check_game_files(g_root);
            if (!status.empty()) { bg_close(); bind_capture_cancel(); settings_save(); page = SETUP; }
        }
        SDL_Event e;
        input_gamecube_update();  // (the GameCube layout for a GameCube controller here too: its Controls page)
        while (SDL_PollEvent(&e)) {
            if (page == SETTINGS && bind_capture_event(&e)) continue;  // (waiting for a new binding: controls_ui.mm)
            // the keyboard's menu keys as bound (Space accepts, Left Alt goes back: menu.mm), not while typing
            if (!io.WantTextInput && menu_key_event(&e, [](ImGuiKey k, bool down, void *) { ImGui::GetIO().AddKeyEvent(k, down); }, NULL))
                continue;
            if (!launcher_pad_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) exit(0);
        }
        // extraction finished: re-check, load the background
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        pthread_mutex_unlock(&g_lock);
        static bool was_busy;
        if (was_busy && !busy) {
            status = check_game_files(g_root);
            if (status.empty()) { load_background(); page = MAIN; }
        }
        was_busy = busy;

        {
            start_screen_pace(win);
            static const float clear_col[4] = {0.0f, 0.02f, 0.04f, 1};
            if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }
            ImGui_ImplVulkan_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            // the backend (manual mode, no gamepads of its own) clears HasGamepad every frame, and ImGui then drops the
            // controller presses launcher_pad_event fed in and turns gamepad navigation off: set it again while a
            // controller is connected
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            {   // (test) LARECOMP_LAUNCHER_KEYS=<frame>:<key>[,...]: a controller press at that start-screen frame,
                // let go the frame after (key: up, down, left, right, a, b, l1, r1); or a keyboard key as SDL events
                // (space, lalt, enter, esc: through the event loop, as typed)
                static struct { long at; ImGuiKey k; int sc; } tk[32];
                static int ntk = -1;
                static long tframe;
                static ImGuiKey held = ImGuiKey_None;
                static int held_sc;
                auto key_ev = [win](int sc, bool down) {  // (the window's: ImGui's backend drops other windows' keys)
                    SDL_Event ev = {};
                    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
                    ev.key.scancode = (SDL_Scancode)sc, ev.key.down = down, ev.key.windowID = SDL_GetWindowID(win);
                    ev.key.key = SDL_GetKeyFromScancode((SDL_Scancode)sc, SDL_KMOD_NONE, false);
                    SDL_PushEvent(&ev);
                };
                if (ntk < 0) {
                    ntk = 0;
                    for (const char *e = getenv("LARECOMP_LAUNCHER_KEYS"); e && *e && ntk < 32;) {
                        char name[16] = "";
                        long at = 0;
                        if (sscanf(e, "%ld:%15[a-z0-9]", &at, name) == 2) {
                            static const struct { const char *n; ImGuiKey k; } map[] = {
                                {"up", ImGuiKey_GamepadDpadUp}, {"down", ImGuiKey_GamepadDpadDown},
                                {"left", ImGuiKey_GamepadDpadLeft}, {"right", ImGuiKey_GamepadDpadRight},
                                {"a", ImGuiKey_GamepadFaceDown}, {"b", ImGuiKey_GamepadFaceRight},
                                {"l1", ImGuiKey_GamepadL1}, {"r1", ImGuiKey_GamepadR1}};
                            static const struct { const char *n; int sc; } kmap[] = {
                                {"space", SDL_SCANCODE_SPACE}, {"lalt", SDL_SCANCODE_LALT}, {"enter", SDL_SCANCODE_RETURN},
                                {"esc", SDL_SCANCODE_ESCAPE}};
                            for (auto &m : map) if (!strcmp(name, m.n)) tk[ntk].at = at, tk[ntk].sc = 0, tk[ntk++].k = m.k;
                            for (auto &m : kmap) if (!strcmp(name, m.n)) tk[ntk].at = at, tk[ntk].k = ImGuiKey_None, tk[ntk++].sc = m.sc;
                        }
                        e = strchr(e, ',');
                        e = e ? e + 1 : NULL;
                    }
                }
                tframe++;
                if (held != ImGuiKey_None) io.AddKeyEvent(held, false), held = ImGuiKey_None;
                if (held_sc) key_ev(held_sc, false), held_sc = 0;
                for (int i = 0; i < ntk; i++)
                    if (tk[i].at == tframe) {
                        if (tk[i].sc) key_ev(tk[i].sc, true), held_sc = tk[i].sc;
                        else io.AddKeyEvent(tk[i].k, true), held = tk[i].k;
                    }
                if (ntk > 0) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            }
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            float s = ds.y / 720.0f;  // layout scale (fonts are built for ~2x)
            ImGui::GetIO().FontGlobalScale = s * 0.5f;
            ImDrawList *bg = ImGui::GetBackgroundDrawList();
            bg_update();
            backdrop_draw(bg, ImVec2(0, 0), ds);  // (the title pictures, or the sky-blue backdrop)

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
            ImGui::SetScrollX(0);  // (the start screen never scrolls: a stray nav move mustn't shift it)
            ImGui::SetScrollY(0);
            // typing in a text field / the on-screen keyboard (osk.h): B / Esc are for it, not "back" (from the frame
            // before too, so the Esc that ends the typing doesn't also leave the page)
            static bool typed_before;
            bool typing = typed_before || ui_text_busy();

            UpdateInfo upd;  // (runtime/update.c: a newer release, or one being installed)
            float upd_f = 0;
            int upd_s = update_state(&upd, &upd_f, NULL, 0);
            bool updating = upd_s == UPD_DOWNLOADING || upd_s == UPD_INSTALLING || upd_s == UPD_DONE;
            if (page == MAIN) {
                // the menu on a card like the game's pause menu (theme.h w3d): 3DNewWorld in its navy header, a
                // pill per item (Play first; Choose a Save, Set Up Game Files and Update when there's reason; then
                // Settings, Discord, Buy Me a Coffee, Quit), the game files' state under them; along the bottom, the
                // game's controls bar: the version, and how to choose
                float k = ds.y / 1080.0f, fs = 41 * k, sfs = 30 * k;
                ImFont *sf = font_at(sfs);
                ImVec2 wp = ImGui::GetWindowPos();
                ImDrawList *dl = ImGui::GetWindowDrawList();
                bool upd_item = upd_s == UPD_AVAILABLE || (upd_s == UPD_FAILED && upd.tag[0]);
                bool setup_item = !status.empty() || busy;
                RecompSavesStatus sync;  // (save sync, when on: a line under the game files' state; Choose a Save
                recomp_saves_status(&sync);  // when this device and another both changed the save)
                bool sync_item = sync.phase == RECOMP_SAVES_CONFLICT;
                int n = 5 + upd_item + setup_item + sync_item;
                float bar_h = 76 * k, hh = 118 * k, ph = 72 * k, gap = 18 * k, pad = 50 * k;
                float cw = fminf(540 * k, ds.x - 80 * k), cx = fminf(92 * k, (ds.x - cw) * 0.5f), pw = cw - 2 * pad;
                std::string st1 = status.empty() ? "Game files ready" : busy ? "Setting up the game files..." : status;
                std::string st2s = "Nintendo Switch  \xc2\xb7  v" + std::string(game_files_version());
                const char *st2 = status.empty() ? st2s.c_str() : "Set up the game files to play.";
                float tick = status.empty() ? sfs * 1.15f : 0;  // (the drawn check mark before "ready")
                float st1_h = sf->CalcTextSizeA(sfs, FLT_MAX, pw - tick, st1.c_str()).y;
                float st2_h = sf->CalcTextSizeA(sfs * 0.9f, FLT_MAX, pw, st2).y;
                std::string st3 = sync.phase != RECOMP_SAVES_OFF ? std::string("Save sync: ") + savesync_word(&sync) : "";
                float st3_h = st3.empty() ? 0 : 8 * k + sf->CalcTextSizeA(sfs * 0.9f, FLT_MAX, pw, st3.c_str()).y;
                float st_h = st1_h + 8 * k + st2_h + st3_h;
                float ch = hh + 46 * k + n * ph + (n - 1) * gap + 34 * k + st_h + 40 * k;
                {   // (every optional item at once: the pills and the gaps between them close up so that the card
                    // still ends above the controls bar)
                    float room = ds.y - bar_h - 2 * 24 * k, pills = n * ph + (n - 1) * gap;
                    if (ch > room) {
                        float f = fmaxf(0.8f, 1 - (ch - room) / pills);
                        ch -= pills * (1 - f), ph *= f, gap *= f;
                    }
                }
                float cy = fmaxf(24 * k, (ds.y - bar_h - ch) * 0.5f);
                ImVec2 ca(wp.x + cx, wp.y + cy), cb(ca.x + cw, ca.y + ch);
                w3d::card(dl, ca, cb, hh, k);
                {
                    const char *t = "3DNewWorld";
                    float tfs = 64 * k;
                    ImFont *tf = font_at(tfs);
                    ImVec2 ts = tf->CalcTextSizeA(tfs, FLT_MAX, 0, t);
                    w3d::title_text(dl, tf, tfs, ImVec2(ca.x + (cw - ts.x) * 0.5f, ca.y + (hh - ts.y) * 0.5f - 2 * k), t, k);
                }
                float py = cy + hh + 46 * k;
                auto next = [&]() { ImGui::SetCursorPos(ImVec2(cx + pad, py)); py += ph + gap; };
                // (waiting for the shaders or an update: the panel in front has the input)
                ImGui::BeginDisabled(wait_shaders || updating);
                static bool ready_before, setup_focused;  // (the selection starts on Play, or on Set Up Game Files)
                next();
                if (status.empty() && !ready_before) ImGui::SetKeyboardFocusHere();
                ready_before = status.empty();
                if (pill_button("Play", pw, ph, fs, status.empty())) {
                    if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");  // (first Play ever: how to reach
                    else play = true;                                               //  our menu, then the game)
                }
                if (g_tip_test) ImGui::OpenPopup("##menutip"), g_tip_test = false;
                if (menu_tip(s)) play = true;
                if (sync_item) {  // (the question opens by itself the first time; the item opens it again)
                    static bool asked;
                    next();
                    if (pill_button("Choose a Save", pw, ph, fs) || (!asked && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)))
                        ImGui::OpenPopup("##savesync"), asked = true;
                }
                sync_popup(s);
                if (setup_item) {  // (once set up, the game files are kept up in Settings > Prelaunch)
                    next();
                    if (!setup_focused || g_refocus == SETUP) ImGui::SetKeyboardFocusHere(), g_refocus = MAIN, setup_focused = true;
                    if (pill_button("Set Up Game Files", pw, ph, fs, !busy)) page = SETUP;
                }
                if (upd_item) {  // (a newer release: issue #36)
                    next();
                    std::string l = std::string("Update to ") + (upd.tag[0] == 'v' ? upd.tag + 1 : upd.tag);
                    if (pill_button(l.c_str(), pw, ph, fs) || g_update_test) ImGui::OpenPopup("##update"), g_update_test = false;
                }
                {   // (an install that failed: the dialog again, saying so)
                    static int was = UPD_IDLE;
                    if (upd_s == UPD_FAILED && (was == UPD_DOWNLOADING || was == UPD_INSTALLING)) ImGui::OpenPopup("##update");
                    was = upd_s;
                }
                update_popup(s);
                next();
                if (g_refocus == SETTINGS) ImGui::SetKeyboardFocusHere(), g_refocus = MAIN;  // (back from Settings: it stays selected)
                if (pill_button("Settings", pw, ph, fs)) {
                    static bool opened;
                    menu_tabs_focus(!opened);  // (first time this session: Prelaunch; later: the selected tab)
                    opened = true;
                    page = SETTINGS;
                }
                next();
                if (pill_button("Discord", pw, ph, fs)) {  // (the project's server, as the README links it: chat and news)
                    fprintf(stderr, "[launcher] opening the Discord invite\n");
                    SDL_OpenURL(DISCORD_INVITE);
                }
                next();
                if (pill_button("Buy Me a Coffee", pw, ph, fs)) {  // (supporting the project, as the README's badge links it)
                    fprintf(stderr, "[launcher] opening Buy Me a Coffee\n");
                    SDL_OpenURL(SUPPORT_URL);
                }
                next();
                if (pill_button("Quit", pw, ph, fs)) exit(0);
                ImGui::EndDisabled();

                // the game files' state, under the buttons
                float sx = ca.x + pad, sy = wp.y + py - gap + 34 * k;
                if (status.empty()) {  // (a drawn check mark: the font has no ✓)
                    float u = sfs;
                    ImVec2 p(sx, sy + u * 0.08f);
                    dl->AddLine(ImVec2(p.x + u * 0.1f, p.y + u * 0.55f), ImVec2(p.x + u * 0.38f, p.y + u * 0.82f), w3d::green, u * 0.14f);
                    dl->AddLine(ImVec2(p.x + u * 0.38f, p.y + u * 0.82f), ImVec2(p.x + u * 0.9f, p.y + u * 0.22f), w3d::green, u * 0.14f);
                }
                dl->AddText(sf, sfs, ImVec2(sx + tick, sy), status.empty() ? w3d::green : w3d::warn, st1.c_str(), NULL, pw - tick);
                dl->AddText(sf, sfs * 0.9f, ImVec2(sx, sy + st1_h + 8 * k), w3d::gray, st2, NULL, pw);
                if (!st3.empty()) {
                    bool trouble = sync_item || sync.phase == RECOMP_SAVES_OFFLINE || sync.phase == RECOMP_SAVES_FAILED;
                    dl->AddText(sf, sfs * 0.9f, ImVec2(sx, sy + st1_h + 8 * k + st2_h + 8 * k), trouble ? w3d::warn : w3d::gray,
                                st3.c_str(), NULL, pw);
                }

                // the controls bar: 3DNewWorld and its version at the left, the confirm button at the right
                float by = wp.y + ds.y - bar_h, bmid = by + bar_h * 0.5f;
                dl->AddRectFilled(ImVec2(wp.x, by), ImVec2(wp.x + ds.x, wp.y + ds.y), IM_COL32(8, 30, 58, 178));
                dl->AddLine(ImVec2(wp.x, by), ImVec2(wp.x + ds.x, by), IM_COL32(255, 255, 255, 40), 1.5f * k);
                const char *name = "3DNewWorld";
                std::string ver = tag_label(LARECOMP_VERSION);
                ImVec2 ns = sf->CalcTextSizeA(sfs, FLT_MAX, 0, name);
                dl->AddText(sf, sfs, ImVec2(wp.x + 44 * k, bmid - ns.y * 0.5f), w3d::white, name);
                dl->AddText(sf, sfs * 0.9f, ImVec2(wp.x + 44 * k + ns.x + 18 * k, bmid - ns.y * 0.45f),
                            IM_COL32(190, 210, 230, 255), ver.c_str());
                prompt_draw(dl, wp.x + ds.x - 44 * k, bmid, "OK");
                if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) {  // (test) which typeface this window shows
                    const char *b = strrchr(f, '/');
                    dl->AddText(ImVec2(wp.x + 20 * k, wp.y + 16 * k), IM_COL32(255, 255, 255, 255), b ? b + 1 : f);
                }
            } else if (page == SETTINGS) {
                // the in-game menu's tabs (runtime/ui/menu.mm), in a window like the in-game one; tabs that need a
                // loaded game say so
                float sc = ds.y / 1080.0f, w = fminf(ds.x * 0.9f, 1500 * sc), h = ds.y - 2 * 18 * sc;  // (all the height: a slim margin)
                ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ds.x,
                                                          ImGui::GetWindowPos().y + ds.y), IM_COL32(0, 18, 44, 130));
                ImVec2 wp = ImGui::GetWindowPos();
                ImGui::SetCursorScreenPos(ImVec2(wp.x + (ds.x - w) * 0.5f, wp.y + (ds.y - h) * 0.5f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));  // (menu_window_header draws the card)
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 24 * sc));
                ImGui::BeginChild("##settings", ImVec2(w, h), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                // the in-game menu's look: the card, the title in its header and a close button (B / Esc too)
                // (Build for Android running: everything waits under its progress panel, as the setup's does)
                static bool test_android = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":androidbuilding");
                bool android_busy = g_android == ANDROID_BUILDING || test_android;
                ImGui::BeginDisabled(android_busy);
                bool back = menu_window_header(sc, g_font_menu, "Settings");
                bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);  // (before the pages run, like the menu)
                menu_tabs_draw(sc, g_font_small, g_font_menu, false, prelaunch_tab);
                ImGui::EndDisabled();
                int cap_dev;
                bind_capture_active(&cap_dev, NULL, NULL);
                if (!popup && !typing && cap_dev < 0 && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                    (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    back = true;
                ImGui::PopFont();
                ImGui::EndChild();
                if (android_busy) {
                    back = false;
                    float f = test_android ? 0.42f : g_android_frac.load();
                    pthread_mutex_lock(&g_lock);
                    std::string step = test_android ? "Recompiling..." : g_android_step;
                    pthread_mutex_unlock(&g_lock);
                    char line[200];
                    snprintf(line, sizeof line, "%s   %d%%", step.c_str(), (int)(f * 100));
                    const char *notes[] = {"The game code for 3DNewWorld's Android app, from your game files here. "
                                           "It takes about as long as the setup did."};
                    progress_panel(ds, sc, "Building for Android", line, notes, 1, f);
                }
                if (back) {
                    bind_capture_cancel();
                    settings_save();
                    page = MAIN, g_refocus = SETTINGS;
                }
            } else {
                // SETUP: the game files, in a window like Settings (option rows: runtime/ui/option_rows.h) - choose the
                // folder with the game files, set up; once set up, delete. Each row's explanation on the right.
                float sc = ds.y / 1080.0f, w = fminf(ds.x * 0.9f, 1500 * sc), h = ds.y - 2 * 18 * sc;
                ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ds.x,
                                                          ImGui::GetWindowPos().y + ds.y), IM_COL32(0, 18, 44, 130));
                ImVec2 wp = ImGui::GetWindowPos();
                ImGui::SetCursorScreenPos(ImVec2(wp.x + (ds.x - w) * 0.5f, wp.y + (ds.y - h) * 0.5f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));  // (menu_window_header draws the card)
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 24 * sc));
                ImGui::BeginChild("##setup", ImVec2(w, h), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                // Settings' look: the card, the title in its header, the close button (not while setting up; B / Esc too)
                bool back = menu_window_header(sc, g_font_menu, "Game Files") && !busy;

                pthread_mutex_lock(&g_lock);
                std::string src = g_src, job = g_job, job_hint = g_job_hint;
                bool failed = g_job_failed;
                pthread_mutex_unlock(&g_lock);
                bool ready = status.empty() && !busy;  // (set up: the window offers to delete them)
                static double files_gb = -1;
                // chosen: "Selected" with a green check (long paths ran over the label); the path is in the
                // explanation, and choosing again opens the picker again
                std::string src_v = src.empty() ? "Choose..." : "Selected";
                auto check_left_of_value = [&](const std::string &v) {
                    if (v != "Selected") return;
                    ImVec2 rb = ImGui::GetItemRectMax(), ra = ImGui::GetItemRectMin();
                    float fs = ImGui::GetFontSize(), vw = ImGui::CalcTextSize(v.c_str()).x;
                    float x = rb.x - (rb.y - ra.y) * 0.4f - vw - fs * 0.95f, cy = (ra.y + rb.y) * 0.5f, u = fs * 0.62f;
                    ImU32 g = w3d::green;
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    dl->AddLine(ImVec2(x, cy), ImVec2(x + u * 0.35f, cy + u * 0.35f), g, fs * 0.11f);
                    dl->AddLine(ImVec2(x + u * 0.35f, cy + u * 0.35f), ImVec2(x + u, cy - u * 0.4f), g, fs * 0.11f);
                };
                std::string src_d = "The folder with your own game folders (exefs/romfs) of Super Mario 3D World + Bowser's "
                                    "Fury for Nintendo Switch: version 1.0.0 (the cartridge's) or 1.2.2 (updated). The game isn't "
                                    "included with 3DNewWorld.";
                if (!src.empty()) src_d += "\n\nChosen: " + src;
                // the step that's running / its result, under the rows and in the Set up row's explanation
                const std::string &job_line = job;
                std::string ex_d = "Copies the game files 3DNewWorld needs and recompiles the game from them. This only "
                                   "needs to be done once and may take a while. Your own files aren't changed.";
                if (src.empty() && !g_earlier.empty())
                    ex_d = "Uses the game files of your earlier copy of 3DNewWorld, in " + g_earlier + " (that copy stays "
                           "as it is), and brings over its saves and settings.";
                else if (src.empty() && status == FILES_INCOMPLETE)
                    ex_d = "Choose your game files folder above first: some of the game's files are missing from "
                           "3DNewWorld's copy.";
                else if (src.empty() && check_copied_files(g_root).empty())
                    ex_d = "Recompiles the game for this version of 3DNewWorld. Your game files and saves stay as they are.";
                if (!job.empty()) ex_d += "\n\n" + job + (job_hint.empty() ? "" : ".\n" + job_hint);

                // the controller's cursor starts on the first row (not the X), a few frames while the window lays out
                static int seen_frame = -10, focus_first;  // (not drawn last frame: the window has just opened)
                if (seen_frame != ImGui::GetFrameCount() - 1) focus_first = 4;
                seen_frame = ImGui::GetFrameCount();
                auto first_row = [&] {
                    if (focus_first > 0 && focus_first--) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                };
                opt_begin("##files", sc);
                if (!ready) {
                    opt_section("Your copy of the game");
                    if (busy) opt_disable_next();
                    if (opt_action("Game files folder", src_v.c_str(), src_d.c_str(), true))
                        SDL_ShowOpenFolderDialog(picked, NULL, win, NULL, false);
                    check_left_of_value(src_v);
                    first_row();
                    {   // (runtime/nup.h: one file holding the game, its updates and add-ons)
                        static const SDL_DialogFileFilter nup_filter[] = {{".nup game file", "nup"}};
                        if (busy) opt_disable_next();
                        if (opt_action("Game file (.nup)", "", "Or a .nup file of the game: one file holding a dump "
                                       "of it with its updates. 3DNewWorld unpacks the newest version in it that "
                                       "it runs (1.2.2, else 1.0.0).", true))
                            SDL_ShowOpenFileDialog(picked, NULL, win, nup_filter, 1, NULL, false);
                    }
                    opt_section("Set up");
                    if (busy) opt_disable_next();
                    if (opt_toggle("Use all processor cores", &g_settings.setup_all_cores, true,
                                   "Recompiles on every core of your processor, so setup finishes sooner.\n\nTurn it off "
                                   "if setup fails, or your PC freezes or restarts during it: half the cores, slower but "
                                   "easier on the processor."))
                        settings_save();
                    if (busy || (src.empty() && g_earlier.empty() &&
                                 (!check_copied_files(g_root).empty() || status == FILES_INCOMPLETE)))
                        opt_disable_next();
                    if (opt_action("Set up game files", busy ? "Working..." : "", ex_d.c_str(), true)) {
                        pthread_mutex_lock(&g_lock);
                        g_busy = true;
                        pthread_mutex_unlock(&g_lock);
                        pthread_t t;
                        pthread_create(&t, NULL, extract_thread, NULL);
                        pthread_detach(t);
                    }
                    files_gb = -1;  // (re-measured after a setup)
                } else {
                    // DELETE: frees 3DNewWorld's copy (runtime/paths.c removes only what the setup made, only inside
                    // the data root). Saves, settings and the user's own files stay.
                    if (files_gb < 0) files_gb = rt_game_files_size(g_root.c_str()) / 1e9;
                    char gb[32];
                    snprintf(gb, sizeof gb, "%.1f GB", files_gb);
                    opt_section("Game files");
                    if (!g_confirm_delete) {
                        if (opt_action("Delete game files", gb, "Frees the space 3DNewWorld's copy of the game files takes. "
                                       "Saves and settings are kept, and your own game files aren't touched: you can "
                                       "set the game files up again from them.", true))
                            g_confirm_delete = true;
                        first_row();
                    } else {
                        if (opt_action("Yes, delete them", gb, "Deletes the extracted game files now.", true)) {
                            bool ok = rt_remove_game_files(g_root.c_str());
                            status = check_game_files(g_root);
                            if (ok) set_job("Game files deleted.");
                            else set_job("Couldn't delete the game files", true, "They aren't in 3DNewWorld's data folder, "
                                         "so they were left alone.");
                            if (!status.empty()) bg_close();
                            g_confirm_delete = false, files_gb = -1;
                        }
                        if (opt_action("Cancel", "", "Keeps the game files.", true)) g_confirm_delete = false;
                    }
                }
                if (!job_line.empty()) {  // the current step / result
                    ImGui::Dummy(ImVec2(0, 14 * sc));
                    ImGui::PushTextWrapPos(0);
                    ImGui::TextColored(failed ? theme::bad : busy ? theme::accent : theme::good, "%s", job_line.c_str());
                    if (failed && !job_hint.empty())  // (what to do next, in the rows' own text colour)
                        ImGui::TextColored(theme::text, "%s", job_hint.c_str());
                    ImGui::PopTextWrapPos();
                }
                opt_end();
                if (g_confirm_delete && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                         ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    g_confirm_delete = false;  // (B / Esc: back out of the question first)
                else if (!busy && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                              ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    back = true;
                ImGui::PopFont();
                ImGui::EndChild();
                if (back && !busy) {
                    settings_save();
                    g_confirm_delete = false;
                    page = MAIN, g_refocus = SETUP;
                }
                static bool test_busy = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":extracting");
                if (busy || test_busy) {  // extracting: everything dimmed, a progress bar in front (input waits)
                    float f = test_busy ? 0.42f : extract_progress();
                    // (while the game code is built: what's happening, on whose files - runtime/gamebuild.c)
                    bool recompiling = g_build_frac >= 0;
                    int kind = test_busy ? SETUP_NEW : (int)g_setup_kind;
                    const char *title = recompiling ? (kind == SETUP_NEW ? "Recompiling the game" : "Updating the game")
                                        : kind == SETUP_EARLIER ? "Bringing over your game files" : "Setting up the game files";
                    const char *notes[] = {
                        !recompiling ? "From your earlier copy of 3DNewWorld, which stays as it is."
                        : kind == SETUP_NEW ? "This only needs to be done once and may take a while."
                                            : "Once for this version; it may take a while. Your game files and saves stay."};
                    char line[200];
                    snprintf(line, sizeof line, "%s   %d%%", test_busy ? "Setting up the game files..." : job.c_str(),
                             (int)(f * 100));
                    progress_panel(ds, sc, title, line, notes, recompiling || kind == SETUP_EARLIER ? 1 : 0, f);
                }
            }

            ImGui::End();
            ImGui::PopStyleColor();
            osk_draw(g_font_menu, s * 0.7f);  // (a text field activated with the controller)
            typed_before = ui_text_busy();

            {   // PLAY while the shader pre-load runs: wait for it - mandatory, no skipping (2026-11-28)
                int done = 0, total = 0;
                bool loading = vk_preload_progress(&done, &total);
                if (autoplay) {  // (save sync, when on: its check first - a few seconds at most; a conflict waits here
                    RecompSavesStatus ss;  // for the player's choice)
                    recomp_saves_status(&ss);
                    if (ss.phase == RECOMP_SAVES_CONFLICT) {
                        autoplay = false;
                        fprintf(stderr, "[sync] this device and another both changed the save: the start screen waits for the player\n");
                    } else if (ss.phase != RECOMP_SAVES_CHECKING || ImGui::GetTime() > 4) {
                        play = true, autoplay = false;
                    }
                }
                if (play && loading) play = false, wait_shaders = true;
                if (wait_shaders && !loading) play = true, wait_shaders = false;
                if (wait_shaders || wait_test) {
                    if (wait_test) done = 1234, total = 2900;
                    shaders_panel(ds, done, total);
                }
            }

            {   // an update being installed (runtime/update.c): its progress in front
                if (updating) {
                    char line[160], title[80];
                    snprintf(title, sizeof title, "Updating to %s", upd.tag[0] == 'v' ? upd.tag + 1 : upd.tag);
                    if (upd_s == UPD_DOWNLOADING && upd.size)
                        snprintf(line, sizeof line, "Downloading: %.0f of %.0f MB", upd_f * upd.size / 1e6, upd.size / 1e6);
                    else snprintf(line, sizeof line, upd_s == UPD_DOWNLOADING ? "Downloading..." :
                                                     upd_s == UPD_INSTALLING ? "Installing..." : "Restarting...");
                    const char *notes[] = {"Your game files, saves and settings stay."};
                    progress_panel(ds, ds.y / 1080.0f, title, line, notes, 1, upd_s == UPD_DOWNLOADING ? upd_f : 1);
                }
            }

            ImGui::Render();
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
            bool shot = shot_at && ++frame == shot_at;
            vk_frame_end(shot ? getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png" : NULL);
            if (shot) exit(0);
            static int restart_in = 3;  // (installed: "Restarting..." on screen, then the new version)
            if (upd_s == UPD_DONE && --restart_in <= 0) {
                settings_save();
                update_restart();
            }
        }
    }
    // play: hand the window to the game
    settings_save();
    vk_imgui_backend_shutdown();
    bg_release();  // (the pictures' video memory, now the GPU is idle)
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
    g_start_screen = 0;
}
