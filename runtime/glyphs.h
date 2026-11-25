// Button prompt icons for the controller in use (runtime/hle/glyphs.c; Controls tab "Button icons").
#pragma once
#include <stdbool.h>
#include <stdint.h>

// g_settings.button_icons
enum { ICONS_AUTO, ICONS_SWITCH, ICONS_XBOX, ICONS_PLAYSTATION, ICONS_KEYBOARD, ICONS_WII, ICONS_GAMECUBE, ICONS_COUNT };
extern const char *const g_icons_names[ICONS_COUNT];  // 3dworldrecomp.ini's: "auto", "switch", ... "wii", "gamecube"
enum { GLYPH_DEV_PAD, GLYPH_DEV_KEYS, GLYPH_DEV_WII };

// runtime/hle/input.c: what the player used last (Auto follows it)
void glyphs_note_device(int dev);
int glyphs_last_device(void);  // GLYPH_DEV_*, -1: nothing used yet (runtime/hle/rumble.c: none while on keys)
// Once a frame (input.c): the icons to show worked out again; a change bumps the generation
void glyphs_frame(void);
// The set shown now (Auto resolved: ICONS_SWITCH .. ICONS_GAMECUBE), for the menu
int glyphs_current(void);

// runtime/nvn/vulkan/textures.c, as a texture's level 0 is uploaded (lin: its texels as linear blocks):
// one of the game's prompt icons (an id: a 36 x 36 button, or a 128 x 36 image of two), or -1
int glyph_match(uint32_t w, uint32_t h, uint32_t format, uint32_t levels, const uint8_t *lin, uint64_t size);
// that icon redrawn in place for the controller in use (false: the game's own stays)
bool glyph_redraw(int id, uint8_t *lin, uint32_t w, uint32_t h);
// changes whenever the icons to show do: an icon uploaded at an older one is uploaded again
uint32_t glyph_generation(void);

// The game's fonts with button glyphs (3D World's message font): as a texture is uploaded (base: its texels in guest
// memory), whether it's a font's glyph sheets -> an id (-1: not one) ...
int glyph_font_match(const uint8_t *base, uint32_t w, uint32_t h, uint32_t format, uint32_t layers);
// ... and a sheet of it (layer), as linear BC4 blocks: its button glyphs redrawn for the controller in use
void glyph_font_redraw(int id, uint32_t layer, uint8_t *lin, uint32_t w, uint32_t h);
