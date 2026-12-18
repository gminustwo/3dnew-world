// The game's own Connect and Play menu as the online one (runtime/hle/netmenu.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// What the player picked in the game's menu; runtime/hle/netplay.c takes it over the Online tab's settings
extern volatile int g_netmenu_public;  // the room being made: 1 open (listed for everyone), 0 closed; -1 not picked
extern volatile int g_netmenu_join;    // joining: 1 any open room, 2 the room g_netmenu_code; 0 not picked
extern char g_netmenu_code[8];

// Startup, once the game files are known (g_romfs_dir): the changed game files, built from the player's own into
// cache/netmenu/romfs when they aren't there yet
void netmenu_build(void);
// runtime/services/fs.c, as the game opens its RomFS: those files' folder (served after every mod's), NULL if none
const char *netmenu_romfs_root(void);
// ... and how many of them it served, and how many a mod's file covered (a mod with these files: the menu as it was)
void netmenu_served(int replaced, int covered);
// The menu is the online one (the files built and served): the Online tab leaves the choices to it
bool netmenu_active(void);

// A note over the game (a white card, its first line in red) for `ms`: runtime/ui/menu.mm draws it
void net_note_show(const char *head, const char *body, int ms);
void net_note_quiet(const char *head, const char *body, int ms);  // (not logged: a room code - the caller logs it)
bool net_note(char *out, size_t n);  // the note to draw now, if any

#ifdef __cplusplus
}
#endif
