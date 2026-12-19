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


# The network menu (runtime/hle/netmenu.c rt_netmenu: the game's Connect and Play menu as the online one). Each hook
# calls rt_netmenu(c, what, arg) around one instruction; the numbers are netmenu.c's NM_* (keep them in step).
NM_LOCAL_BUTTON, NM_SELF_LINK, NM_ADD_CLOSED, NM_MAIN_SHOWN, NM_FRIEND_MODE, NM_HOST_PICK, NM_JOIN_PICK, NM_JOIN_HOW = range(1, 9)
_NM = 'extern int rt_netmenu(Cpu *, int, uint64_t); '


def _plain(gen, a):
    ins = gen.lift(a)
    assert ins.kind in ('op', 'asm'), f'{a:#x}: a network menu hook needs a plain instruction, not {ins.kind}'
    return ' '.join(gen.render_single(ins, a, None, set()))


def nm_before(what, arg='0'):
    """rt_netmenu, then the instruction"""
    return lambda gen, a: f'{{ {_NM}rt_netmenu(c, {what}, {arg}); }} {_plain(gen, a)}'


def nm_after(what):
    """the instruction, then rt_netmenu (it may change the registers the instruction set)"""
    return lambda gen, a: f'{_plain(gen, a)} {{ {_NM}rt_netmenu(c, {what}, 0); }}'


def nm_before_call(what):
    """rt_netmenu (it may change the arguments), then the bl"""
    def emit(gen, a):
        ins = gen.lift(a)
        assert ins.kind == 'bl', f'{a:#x}: not a bl'
        return (f'{{ {_NM}rt_netmenu(c, {what}, 0); }} c->x[30] = {a + 4:#x}ull; c->pc = {ins.target:#x}ull; '
                f'rt_dispatch(c);')
    return emit


def nm_tail_call(what):
    """a tail call (b) that rt_netmenu may do itself (1: the function returns)"""
    def emit(gen, a):
        ins = gen.lift(a)
        assert ins.kind == 'b', f'{a:#x}: not a b'
        return (f'{{ {_NM}if (rt_netmenu(c, {what}, 0)) return; }} '
                f'c->pc = {ins.target:#x}ull; __attribute__((musttail)) return rt_dispatch(c);')
    return emit


BUILDS = {
    '635fe25c7cb69847': dict(  # 1.2.2
        projection_set=0x7000738630, projection_ctor=0x7000738550,
        pane_matrix_stores=(0x700069d310, 0x700069d4d0, 0x700069d57c), layout_projection=0x70009702cc,
        clip_frustum=0x70009335a8, star_kept=0x70004217fc, stamp_kept=0x7000421814,
        smooth=(0x700096bd40, 0x7000735e40, 0x7000418930,
                0x7000874c10, 0x7000876b60, 0x7000876e40, 0x7000877120, 0x70008772c0, 0x7000877900, 0x7000877d40,
                0x7000878260, 0x70008785c0),
        netmenu=dict(local_button=0x700018dd5c, online_link=0x700018dd78, add_closed=0x700018de84,
                     main_shown=(0x700018e650, 0x700018e748), friend_mode=0x700018e964, host_pick=0x700018f5c4,
                     join_pick=0x700018f6f0, join_how=0x700018fa20)),
    '9f7efc2fb9653e5c': dict(  # 1.0.0
        projection_set=0x70007327e0, projection_ctor=0x7000732700,
        pane_matrix_stores=(0x70006974f0, 0x70006976b0, 0x700069775c), layout_projection=0x70009693dc,
        clip_frustum=0x700092cab8, star_kept=0x700041bcbc, stamp_kept=0x700041bcd4,
        smooth=(0x7000964e80, 0x700072fff0, 0x7000412f00,
                0x700086ead0, 0x7000870a20, 0x7000870d00, 0x7000870fe0, 0x7000871180, 0x70008717c0, 0x7000871c60,
                0x7000872180, 0x70008724e0),
        netmenu=dict(local_button=0x700018c94c, online_link=0x700018c968, add_closed=0x700018ca74,
                     main_shown=(0x700018d0c0, 0x700018d1b4), friend_mode=0x700018d2dc, host_pick=0x700018d854,
                     join_pick=0x700018d980, join_how=0x700018dc90)),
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
    # The game's off-screen test (runtime/hle/smooth.c rt_clip_frustum): each frame 1.2.2's 0x70009334d0 takes the view's
    # half height and width from the camera's projection into x20's frustum, which decides what's far enough off the
    # screen to stand still. After its last store.
    p[v['clip_frustum']] = lambda gen, a: (f'{_plain(gen, a)} {{ extern void rt_clip_frustum(Cpu *); '
                                           'rt_clip_frustum(c); }')
    # A green star or stamp taken in a course (runtime/hle/smooth.c rt_star_kept): the game notes it twice, as taken and
    # as of the last checkpoint, which is what losing a life goes back to. Before the second note.
    for what, a in enumerate(('star_kept', 'stamp_kept')):
        p[v[a]] = lambda gen, a, what=what: (f'{{ extern void rt_star_kept(Cpu *, int); rt_star_kept(c, {what}); }} '
                                             f'{_plain(gen, a)}')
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
    # The game's Connect and Play menu as the online one (runtime/hle/netmenu.c). Its setup (1.2.2: 0x700018dbc0)
    # makes each button and links the cursor between them: after Local Wireless Play is made (x25: it), Online Play's
    # link (up and down to itself: the cursor stays on it - with no link at all the game's cursor code fails), after
    # the Online Play box's two buttons (the third one added). Connect and Play's appearing (after its cursor is set) and its wait's first frame (Local
    # Wireless Play grayed out); Online Play picked: its mode, `mov w8, #1` (0 makes it Local Wireless Play's). The
    # Online Play box's wait: the Create buttons' check (add x1 = "Host": Create Closed Room's name instead when it's
    # the one) and Join Game's next nerve (add x1 = the room list's: the Join Game box's instead). The Join Game box
    # (the game's password box) picked: its tail call to start hosting (b), done by rt_netmenu instead.
    m = v['netmenu']
    p[m['local_button']] = nm_before(NM_LOCAL_BUTTON, 'c->x[25]')
    p[m['online_link']] = nm_before_call(NM_SELF_LINK)
    p[m['add_closed']] = nm_before(NM_ADD_CLOSED)
    for a in m['main_shown']:
        p[a] = nm_before(NM_MAIN_SHOWN)
    p[m['friend_mode']] = lambda gen, a: f'{{ {_NM}c->x[8] = (uint32_t)rt_netmenu(c, {NM_FRIEND_MODE}, 0); }}'
    p[m['host_pick']] = nm_after(NM_HOST_PICK)
    p[m['join_pick']] = nm_after(NM_JOIN_PICK)
    p[m['join_how']] = nm_tail_call(NM_JOIN_HOW)
    return p


PATCHES = patches_for('635fe25c7cb69847')  # (gen.py takes main's own: patches_for)
