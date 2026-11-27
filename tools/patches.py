"""Hand-written replacements for single guest instructions, keyed by guest address (gen.py applies them while lifting).

Super Mario 3D World + Bowser's Fury v1.2.2 (main at 0x7000000000, build id 635FE25C7CB69847).

Each entry maps an address to a function (gen, address) -> C statement that runs in place of that instruction. Any
change here changes GAMELIB_ID (Makefile): every player's game code is rebuilt after updating.
"""

PATCHES = {}

# Ultrawide (runtime/hle/game.c rt_projection_aspect: Video tab "Aspect ratio"). The perspective projection's set
# (0x7000738630: near s0, far s1, vertical field of view s2, aspect s3 - each frame, from 3D World's cameras and Bowser's
# Fury's) and its constructor with the same four (0x7000738550): a 16:9 aspect becomes the window's, before their first
# instruction (the d8 / d9 saves, done here after it).
PATCHES[0x7000738630] = lambda gen, a: ('{ extern void rt_projection_aspect(Cpu *); rt_projection_aspect(c); '
                                        'uint64_t ea = c->sp - 48; ST64(ea, VS64(9)); ST64(ea + 8, VS64(8)); c->sp = ea; }')
PATCHES[0x7000738550] = lambda gen, a: ('{ extern void rt_projection_aspect(Cpu *); rt_projection_aspect(c); '
                                        'uint64_t ea = c->sp - 32; ST64(ea, VS64(8)); c->sp = ea; }')

# Ultrawide layouts (runtime/hle/layout.c rt_pane_matrix): nn::ui2d's Pane::CalculateGlobalMatrix (0x700069d130) ends
# each of its three ways (no rotation, z only, any) storing the pane's global matrix, last row last: after that store
# the pane is placed for a window wider than 16:9 (moved to a side or stretched).
for _a in (0x700069d310, 0x700069d4d0, 0x700069d57c):
    PATCHES[_a] = lambda gen, a: ('{ uint64_t ea = c->x[0] + 0x90ull; ST128(ea, c->v[5]); '
                                  'extern void rt_pane_matrix(Cpu *); rt_pane_matrix(c); }')

# The layouts' camera (runtime/hle/layout.c rt_layout_projection): 0x7000970170 makes a 16:9 perspective projection for
# them once and hands it to nn::ui2d's DrawInfo (x19; SetProjectionMtx, 0x7000690ce0, keeps it at +0x10). After that
# call, before its next instruction (add x0, sp, #0x40), the DrawInfo is noted: its projection follows the window's
# shape from then on.
PATCHES[0x70009702cc] = lambda gen, a: ('{ extern void rt_layout_projection(Cpu *); rt_layout_projection(c); '
                                        'c->x[0] = c->sp + 0x40ull; }')
