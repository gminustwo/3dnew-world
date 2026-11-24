// Command-line setup shared with the start screen, without initializing a window.
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool prepare, play, preload, help;
    char game[4096], root[4096], data_root[4096];
} PrimeLaunchOptions;

extern bool app_headless;
// 0 = parsed, 2 = invalid arguments. Input paths become absolute before rt_paths_init changes cwd.
int app_cli_parse(int argc, char **argv, PrimeLaunchOptions *out);
void app_cli_help(void);
// The same preparation used by the start screen; rt_paths_init must have run. stdout is progress only.
int app_prepare(const char *source);
bool app_game_ready(const char *root);
#ifdef __cplusplus
}
#endif
