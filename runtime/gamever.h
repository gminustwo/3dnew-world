// The versions of Super Mario 3D World + Bowser's Fury this runs: 1.2.2 (the update) and 1.0.0 (the cartridge's). The
// game's main has no symbols, so what the runtime hooks or reads in it is at addresses that differ between them: each
// version's are here (found in 1.2.2, matched in 1.0.0 by their code; tools/patches.py has the generator's side).
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { GAMEVER_122, GAMEVER_100, GAMEVER_COUNT };

typedef struct {
    uint64_t op_new, button_ctor, group_add, group_link, group_decided, group_end1, group_end2, button_disable,
        set_nerve, nerve_hoststart, nerve_search;
} NetMenuAddrs;

typedef struct {
    const char *name;            // "1.2.2"
    uint8_t build_id[8];         // main's NSO build id (its first 8 bytes)
    uint64_t text_size;          // main's text segment
    // runtime/hle/layout.c: nn::ui2d's pane classes, by a virtual function of theirs (main offsets), and the capture
    // pane's vtable as objects keep it
    uint64_t ui2d_picture, ui2d_textbox, ui2d_window, ui2d_pane, ui2d_parts, ui2d_bounding, capture_vt;
    // runtime/hle/game.c: where the layouts' projection is set from (a return address), and where 3D World's cameras
    // and Bowser's Fury's set theirs (the field of view)
    uint64_t layout_projection_lr, camera_lr[3];
    // runtime/hle/smooth.c: the hooked functions (tools/patches.py SMOOTH_HOOKS' order), the functions it calls and
    // the data it changes
    uint64_t smooth_hooks[12];
    uint64_t pre_draw_graphics, calc_skeleton, calc_shape;
    uint64_t wiiu_physics;       // .bss: a byte, the game's own switch for the Wii U's movement and physics
    uint64_t stick_snap[2];      // .rodata: the stick's snap angles toward the 8 directions (11.7 and 18 degrees)
    // runtime/hle/netmenu.c: the network menu's (its layout RCS_PauseNetwork) - operator new, a button's constructor,
    // the button group's add / cursor link / "this button picked" / two that end its turn, a button's Disable,
    // setNerve, and the nerves of the password box's appearing and the room list's appearing
    NetMenuAddrs netmenu;
} GameVer;

extern const GameVer g_game_versions[GAMEVER_COUNT];
extern const GameVer *g_ver;  // the running game's (runtime/hle/game.c game_hooks_init); NULL before

// The version of the game files whose exefs main is at `path` (exefs/main): GAMEVER_*, or -1 (no file, another build)
int gamever_of_main(const char *path);
// ... of a game folder (its exefs/main)
int gamever_of_dir(const char *game_dir);
// The running game's, from the loaded main (each boot)
void gamever_init(void);
