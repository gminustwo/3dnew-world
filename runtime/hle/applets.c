// System screens a game opens as library applets, answered at once. The am service has no applets (an applet's
// creation waits forever), so the SDK calls that open them are replaced here.
#include "../hle.h"

// nn::hid::ShowControllerSupport(ControllerSupportResultInfo *out, const ControllerSupportArg &arg) -> nn::Result:
// the "connect controllers" screen. 3D World + Bowser's Fury opens it at boot (and for multiplayer); the answer is the
// controllers there are (player 1 on No1, FullKey, and players 2..4 with theirs: runtime/hle/input.c), within the
// game's range.
// ControllerSupportResultInfo = {int8 playerCount; pad[3]; uint32 selectedId}; ControllerSupportArg starts with
// int8 playerCountMin, playerCountMax.
HLE_FUNC("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE",
         hid_show_controller_support) {
    uint64_t out = c->x[0], arg = c->x[1];
    int8_t min = arg ? *(const int8_t *)(uintptr_t)arg : 0, max = arg ? *(const int8_t *)(uintptr_t)(arg + 1) : 0;
    extern int input_player_count(void);
    int n = input_player_count();
    if (max > 0 && n > max) n = max;
    if (n < min) n = min;
    if (n < 1) n = 1;
    if (out) {
        *(int8_t *)(uintptr_t)out = (int8_t)n;
        *(uint32_t *)(uintptr_t)(out + 4) = 0;  // NpadId No1
    }
    static int nlog;
    if (nlog++ < 8) LOG("[applet] controller support (players %d-%d): %d player(s)\n", min, max, n);
    c->x[0] = 0;
}

// nn::swkbd::InlineKeyboard: the keyboard drawn inside the game's own screen (3D World sets one up as a course loads,
// for its online features). Its Initialize launches the keyboard applet - which never comes: the game waited for it
// forever behind a black screen. Here it initializes at once and never appears: Appear and the setters do nothing,
// Calc has nothing to report, GetImage leaves the game's buffer as it is.
static void inline_kbd_ok(Cpu *c) { c->x[0] = 1; }
static void inline_kbd_none(Cpu *c) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard10InitializeEPv", swkbd_inline_init) {
    static int nlog;
    if (nlog++ < 4) LOG("[applet] inline keyboard: initialized (never shown here)\n");
    inline_kbd_ok(c);
}
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard8FinalizeEv", swkbd_inline_fini) { inline_kbd_none(c); }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboardD1Ev", swkbd_inline_dtor) { (void)c; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard4CalcEv", swkbd_inline_calc) { inline_kbd_none(c); }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard6AppearERKNS0_9AppearArgE", swkbd_inline_appear) { inline_kbd_none(c); }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard9DisappearEv", swkbd_inline_disappear) { inline_kbd_none(c); }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard8GetImageEPvm", swkbd_inline_image) { inline_kbd_none(c); }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard12SetCursorPosEi", swkbd_inline_cursor) { (void)c; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard12SetInputTextERKNS0_9InputTextE", swkbd_inline_text) { (void)c; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard22SetMovedCursorCallbackEPFvPKNS0_14MovedCursorArgEE", swkbd_inline_cb1) { (void)c; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard23SetDecidedEnterCallbackEPFvPKNS0_15DecidedEnterArgEE", swkbd_inline_cb2) { (void)c; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard24SetChangedStringCallbackEPFvPKNS0_16ChangedStringArgEE", swkbd_inline_cb3) { (void)c; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard24SetDecidedCancelCallbackEPFvvE", swkbd_inline_cb4) { (void)c; }
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard27SetFinishedKeyboardCallbackEPFvvE", swkbd_inline_cb5) { (void)c; }
HLE_FUNC("_ZNK2nn5swkbd14InlineKeyboard13GetWindowSizeEPiS2_", swkbd_inline_size) {
    if (c->x[1]) *(int32_t *)(uintptr_t)c->x[1] = 1280;
    if (c->x[2]) *(int32_t *)(uintptr_t)c->x[2] = 720;
}
// (the keyboard's image: a 1280 x 720 RGBA picture the applet would draw into; asked of vi's indirect layers, which
// there are none of here - so answered directly. The game allocates it; nothing is ever drawn there)
HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard25GetImageMemoryRequirementEPmS2_", swkbd_inline_image_req) {
    if (c->x[0]) *(uint64_t *)(uintptr_t)c->x[0] = 0x400000;
    if (c->x[1]) *(uint64_t *)(uintptr_t)c->x[1] = 0x1000;
}
