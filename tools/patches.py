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
