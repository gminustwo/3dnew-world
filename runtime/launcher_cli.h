// Command-line setup shared with the start screen, without initializing a window.
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool prepare, play, preload, help;
    char game[4096], root[4096], data_root[4096];
    char done[4096];  // --done=<file>: RecompLauncher's prepare.done marker (docs/recomplauncher.md), "" without it
} PrimeLaunchOptions;

extern bool app_headless;
// 0 = parsed, 2 = invalid arguments. Input paths become absolute before rt_paths_init changes cwd.
int app_cli_parse(int argc, char **argv, PrimeLaunchOptions *out);
void app_cli_help(void);
// The same preparation used by the start screen; rt_paths_init must have run. stdout is progress only.
int app_prepare(const char *source);
bool app_game_ready(const char *root);
// --done: written once --prepare has the game ready, removed by --play when it isn't any more. The game's own files
// live in a different place on each platform (next to the exe on Windows, ~/.local/share/3dnewworld on Linux), and
// prepare.done takes one list of files for all of them: so RecompLauncher names a file in its own {data} folder.
// false when it can't be written.
bool app_cli_mark_done(const char *path, bool ready, const char *version);
#ifdef __cplusplus
}
#endif
