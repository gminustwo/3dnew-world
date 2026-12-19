// The game's own lettering for the menus (menu_look.h), read from the player's own game files (romfs LocalizedData/<language>/
// LayoutData/FontData.szs) into an ImGui font atlas. Nothing of the game is shipped; without the game files (the start screen
// before setup) the shipped Baloo 2 stands in, and it fills in the characters the game's fonts lack.
#pragma once
#include "imgui.h"

enum { GAME_FONT_TITLES = 3, GAME_FONT_BODIES = 2 };
struct GameFonts {
    ImFont *title[GAME_FONT_TITLES] = {};  // MarioFont, built at three sizes (smallest first); FontSize = a line's height
    ImFont *body[GAME_FONT_BODIES] = {};   // the font of the game's menus and messages, at two
    bool from_game = false;
};
// Call after the atlas's other fonts are added: it adds these, builds the atlas and puts the game's glyphs in.
// romfs_dir: the game's romfs (NULL or not there: Baloo 2 alone).
GameFonts game_fonts_load(ImFontAtlas *atlas, const char *romfs_dir);
// Reads the game's fonts on a thread ahead of the first game_fonts_load (unpacking them takes a moment: without this the
// menu's first opening in play would hitch). Once; later calls do nothing.
void game_fonts_prefetch(const char *romfs_dir);
