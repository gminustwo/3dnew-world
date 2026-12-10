// Standalone parser tests: no SDL, graphics driver or game content required.
#include "launcher_cli.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

int main(int argc, char **argv) {
    assert(argc == 2);  // fixture directory, including spaces and non-ASCII characters
    PrimeLaunchOptions o;
    char *normal[] = {"3dnewworld", "--play"};
    assert(app_cli_parse(2, normal, &o) == 0 && o.play && !o.prepare);
    char *both[] = {"3dnewworld", "--play", "--preload-shaders"};
    assert(app_cli_parse(3, both, &o) == 0 && o.play && o.preload);
    char *split[] = {"3dnewworld", "--prepare", "--game", argv[1]};
    assert(app_cli_parse(4, split, &o) == 0 && o.prepare && o.game[0]);
    char game[8192];
    snprintf(game, sizeof game, "--game=%s", argv[1]);
    char *joined[] = {"3dnewworld", "--prepare", game};
    assert(app_cli_parse(3, joined, &o) == 0 && o.prepare);
    char *help[] = {"3dnewworld", "--help"};
    assert(app_cli_parse(2, help, &o) == 0 && o.help);
    char *missing[] = {"3dnewworld", "--prepare", "--game"};
    assert(app_cli_parse(3, missing, &o) == 2);
    char *empty[] = {"3dnewworld", "--prepare", "--game="};
    assert(app_cli_parse(3, empty, &o) == 2);
    char *duplicate[] = {"3dnewworld", "--prepare", game, game};
    assert(app_cli_parse(4, duplicate, &o) == 2);
    char *conflict[] = {"3dnewworld", "--prepare", game, "--play"};
    assert(app_cli_parse(4, conflict, &o) == 2);
    char *keys_only[] = {"3dnewworld", "--keys=missing.keys"};  // (no keys options: 3DNewWorld takes no keys)
    assert(app_cli_parse(2, keys_only, &o) == 2);
    char *folder_keys[] = {"3dnewworld", "--prepare", game, "--keys", argv[1]};
    assert(app_cli_parse(5, folder_keys, &o) == 2);
    char *title_keys[] = {"3dnewworld", "--prepare", game, "--title-keys", argv[1]};
    assert(app_cli_parse(5, title_keys, &o) == 2);
    char *prepared[] = {"3dnewworld", "--prepare", game, "--done=recompdata/3dnewworld.prepared"};
    assert(app_cli_parse(4, prepared, &o) == 0 && o.prepare && o.done[0]);
    char *play_done[] = {"3dnewworld", "--play", "--done", "recompdata/3dnewworld.prepared"};
    assert(app_cli_parse(4, play_done, &o) == 0 && o.play && o.done[0]);
    char *done_alone[] = {"3dnewworld", "--done=recompdata/3dnewworld.prepared"};  // (only with --prepare or --play)
    assert(app_cli_parse(2, done_alone, &o) == 2);
    char mark[8192];  // (in a folder of its own, made for it as the launcher's {data} is)
    snprintf(mark, sizeof mark, "%s/recompdata/3dnewworld.prepared", argv[1]);
    struct stat st;
    assert(app_cli_mark_done(mark, true, "v0") && stat(mark, &st) == 0 && st.st_size > 0);
    assert(app_cli_mark_done(mark, false, NULL) && stat(mark, &st) != 0);
    char package[8192];  // (a file for --game: a .nup package; what's in it is runtime/nup.c's to judge)
    snprintf(package, sizeof package, "%s/game.nup", argv[1]);
    FILE *pf = fopen(package, "wb");
    assert(pf && fputs("NUP", pf) >= 0 && !fclose(pf));
    char pkg_arg[8200];
    snprintf(pkg_arg, sizeof pkg_arg, "--game=%s", package);
    char *from_package[] = {"3dnewworld", "--prepare", pkg_arg};
    assert(app_cli_parse(3, from_package, &o) == 0 && o.prepare && o.game[0]);
    remove(package);
    char *unknown[] = {"3dnewworld", "--unknown"};
    assert(app_cli_parse(2, unknown, &o) == 2);
    puts("CLI parser tests passed.");
    return 0;
}
