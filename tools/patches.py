"""Hand-written replacements for single guest instructions, keyed by guest address (gen.py applies them while lifting).

Super Mario 3D World + Bowser's Fury, main at 0x7000000000: v1.2.2 (build id 635FE25C7CB69847) and v1.0.0
(9F7EFC2FB9653E5C). Each version's addresses are below (BUILDS: found in 1.2.2, matched in 1.0.0 by their code - every
patched instruction is the same in both); patches_for(build id) gives a version's, gen.py takes main's.

Each entry maps an address to a function (gen, address) -> C statement that runs in place of that instruction. Any
change here changes GAMELIB_ID (Makefile): every player's game code is rebuilt after updating.
"""


def entry_hook(hook):
    """Before a function's first instruction, runtime/hle/smooth.c rt_hook(c, hook) runs: 1 = it ran the function
    itself (or left it out), which then returns at once; 0 = the function runs as it is."""
    def emit(gen, a):
        ins = gen.lift(a)
        assert ins.kind in ('op', 'asm'), f'{a:#x}: an entry hook needs a plain first instruction, not {ins.kind}'
        first = ' '.join(gen.render_single(ins, a, None, set()))
        return f'{{ extern int rt_hook(Cpu *, int); if (rt_hook(c, {hook})) return; }} {first}'
    return emit


BUILDS = {
    '635fe25c7cb69847': dict(  # 1.2.2
        projection_set=0x7000738630, projection_ctor=0x7000738550,
        pane_matrix_stores=(0x700069d310, 0x700069d4d0, 0x700069d57c), layout_projection=0x70009702cc,
        smooth=(0x700096bd40, 0x7000735e40, 0x7000418930,
                0x7000874c10, 0x7000876b60, 0x7000876e40, 0x7000877120, 0x70008772c0, 0x7000877900, 0x7000877d40,
                0x7000878260, 0x70008785c0)),
    '9f7efc2fb9653e5c': dict(  # 1.0.0
        projection_set=0x70007327e0, projection_ctor=0x7000732700,
        pane_matrix_stores=(0x70006974f0, 0x70006976b0, 0x700069775c), layout_projection=0x70009693dc,
        smooth=(0x7000964e80, 0x700072fff0, 0x7000412f00,
                0x700086ead0, 0x7000870a20, 0x7000870d00, 0x7000870fe0, 0x7000871180, 0x70008717c0, 0x7000871c60,
                0x7000872180, 0x70008724e0)),
}


def patches_for(build):
    """The patches for main with this build id (16 hex digits, any case); none for a build not listed."""
    v = BUILDS.get(build.lower()[:16])
    if not v:
        return {}
    p = {}
    # Ultrawide (runtime/hle/game.c rt_projection_aspect: Video tab "Aspect ratio", and the field of view). The
    # perspective projection's set (1.2.2: 0x7000738630; near s0, far s1, vertical field of view s2, aspect s3 - each
    # frame, from 3D World's cameras and Bowser's Fury's) and its constructor with the same four (0x7000738550): a 16:9
    # aspect becomes the window's, before their first instruction (the d8 / d9 saves, done here after it).
    # (Patch code uses cpu.h only - LD64 / ST64, the registers' low halves as (uint64_t)c->v[n] - never simd.h's
    # VS64 / ST128: with --simd asm, the default on arm64 hosts such as Apple's, a chunk without C SIMD code doesn't
    # include it.)
    p[v['projection_set']] = lambda gen, a: ('{ extern void rt_projection_aspect(Cpu *); rt_projection_aspect(c); '
                                             'uint64_t ea = c->sp - 48; ST64(ea, (uint64_t)c->v[9]); '
                                             'ST64(ea + 8, (uint64_t)c->v[8]); c->sp = ea; }')
    p[v['projection_ctor']] = lambda gen, a: ('{ extern void rt_projection_aspect(Cpu *); rt_projection_aspect(c); '
                                              'uint64_t ea = c->sp - 32; ST64(ea, (uint64_t)c->v[8]); c->sp = ea; }')
    # Ultrawide layouts (runtime/hle/layout.c rt_pane_matrix): nn::ui2d's Pane::CalculateGlobalMatrix (1.2.2:
    # 0x700069d130) ends each of its three ways (no rotation, z only, any) storing the pane's global matrix, last row
    # last: after that store the pane is placed for a window wider than 16:9 (moved to a side or stretched).
    for a in v['pane_matrix_stores']:
        p[a] = lambda gen, a: ('{ uint64_t ea = c->x[0] + 0x90ull; '
                               '__builtin_memcpy((void *)(uintptr_t)ea, &c->v[5], 16); '
                               'extern void rt_pane_matrix(Cpu *); rt_pane_matrix(c); }')
    # The layouts' camera (runtime/hle/layout.c rt_layout_projection): 1.2.2's 0x7000970170 makes a 16:9 perspective
    # projection for them once and hands it to nn::ui2d's DrawInfo (x19; SetProjectionMtx keeps it at +0x10). After
    # that call, before its next instruction (add x0, sp, #0x40), the DrawInfo is noted: its projection follows the
    # window's shape from then on.
    p[v['layout_projection']] = lambda gen, a: ('{ extern void rt_layout_projection(Cpu *); rt_layout_projection(c); '
                                                'c->x[0] = c->sp + 0x40ull; }')
    # High frame rates and the options that change the game's step (runtime/hle/smooth.c, after Super3D's
    # games/super3d/game.cpp): the frame (al's procFrame), the controllers' update (sead::ControllerMgr::calc), the
    # game's step (GameSystem::movement) and nine of al::ModelDrawer's draws, in smooth.c's HOOK_* order.
    for i, a in enumerate(v['smooth']):
        p[a] = entry_hook(i)
    return p


PATCHES = patches_for('635fe25c7cb69847')  # (gen.py takes main's own: patches_for)
