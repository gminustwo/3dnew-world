// Save sync with the player's own save server (runtime/savesync.c; the shared engine in runtime/sync/, its C side
// recomp_saves_c.h). On only when the data root has save_server.json ({"url", "token", "device"}): the save
// (save/save_0) is checked with the server before the game reads it, goes up after the game commits it and at quit, and
// the start screen and the in-game menu (Quit tab) show where it stands. Off in test runs (their switches; a test of
// the sync itself against a local server sets RECOMP_SAVES_TEST=1) and for one run with RECOMP_SAVES_OFF=1.
#pragma once
#include <stddef.h>

#include "sync/recomp_saves_c.h"

#ifdef __cplusplus
extern "C" {
#endif

void savesync_start(void);  // runtime/main.c, once the data root is known
// For the menus: the status in a word or two ("Up to date", "Choose a save"), and a conflict's two saves in words
const char *savesync_word(const RecompSavesStatus *st);
void savesync_sides(const RecompSavesStatus *st, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
