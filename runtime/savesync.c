// Save sync's start and its words for the menus (runtime/savesync.h).
#include "savesync.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "paths.h"
#include "rt.h"
#include "saveimport.h"

#ifdef _WIN32
#define ENVIRON _environ
#else
extern char **environ;
#define ENVIRON environ
#endif

const char *rt_version(void);                                               // runtime/ui/launcher.mm
bool game_presence(char *details, size_t dcap, char *state, size_t scap);  // runtime/hle/presence.c

static void sync_log(const char *line) { LOG("[sync] %s\n", line); }

// where the player is, sent with each upload ("World 1-3: Mount Beanpole", "Lake Lapcat"); worker thread
static const char *sync_note(void) {
    static char details[128];
    char state[128];
    if (!game_presence(details, sizeof details, state, sizeof state)) details[0] = 0;
    return details;
}

static bool env_on(const char *name) {
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

// A test run (scripted input, hidden window, screenshots, scratch saves, the online tests' switches): never synced
static bool test_run(void) {
    static const char *const marks[] = {
        "LARECOMP_INPUT", "LARECOMP_HOST_INPUT", "LARECOMP_BIND_TEST", "LARECOMP_NO_USER_INPUT", "LARECOMP_HIDDEN",
        "LARECOMP_NO_LAUNCHER", "LARECOMP_SAVE_DIR", "LARECOMP_LAUNCHER_SHOT", "LARECOMP_LAUNCHER_KEYS", "LARECOMP_LAUNCHER_AUTOPLAY",
        "LARECOMP_LAUNCHER_EXTRACT", "LARECOMP_LAUNCHER_SETUP", "LARECOMP_LAUNCHER_DELETE", "LARECOMP_LAUNCHER_ANDROID",
        "LARECOMP_SHOT_AT", "LARECOMP_EXIT_AFTER_SHOT", "LARECOMP_REBOOT_AT", "LARECOMP_REPORT_TEST", NULL};
    for (int i = 0; marks[i]; i++)
        if (env_on(marks[i])) return true;
    for (char **e = ENVIRON; e && *e; e++)
        if (!strncmp(*e, "LARECOMP_NX_", 12) || !strncmp(*e, "LARECOMP_NET_", 13)) return true;
    return false;
}

void savesync_start(void) {
    char cfg[1300];
    snprintf(cfg, sizeof cfg, "%s/save_server.json", rt_data_root());
    FILE *f = fopen(cfg, "rb");
    if (!f) return;  // (no server: nothing changes, the menus show nothing of it)
    fclose(f);
    if (test_run() && !env_on("RECOMP_SAVES_TEST")) {
        LOG("[sync] off in test runs\n");
        return;
    }
    char save[1300], version[64];
    snprintf(save, sizeof save, "%s/save_0", saves_dir());  // (the game's save mount: runtime/services/fs.c)
    snprintf(version, sizeof version, "3DNewWorld %s", rt_version());
    static const char *const skip[] = {"*.pending", NULL};  // (a save being written: fs.c's working copies)
    RecompSavesSetup s = {0};
    s.game = "3dnewworld";
    s.user_dir = rt_data_root();
    s.save_dir = save;
    s.skip = skip;
    s.port_version = version;
    s.log = sync_log;
    s.note = sync_note;
    recomp_saves_start(&s);
}

const char *savesync_word(const RecompSavesStatus *st) {
    switch (st->phase) {
    case RECOMP_SAVES_CHECKING: return "Checking...";
    case RECOMP_SAVES_SYNCED: return "Up to date";
    case RECOMP_SAVES_UPLOADING: return "Uploading...";
    case RECOMP_SAVES_DOWNLOADING: return "Downloading...";
    case RECOMP_SAVES_CONFLICT: return "Choose a save";
    case RECOMP_SAVES_OFFLINE: return "Server not reachable";
    case RECOMP_SAVES_FAILED: return "Not working";
    default: return "Off";
    }
}

void savesync_sides(const RecompSavesStatus *st, char *out, size_t cap) {
    snprintf(out, cap, "This device's save: changed %s.\nThe server's save: from %s at %s%s%s.",
             st->local_when[0] ? st->local_when : "(time not known)", st->server_device[0] ? st->server_device : "another device",
             st->server_when, st->server_note[0] ? ", " : "", st->server_note);
}
