// Controllers SDL has no button layout for (runtime/hle/padmap.c, discussion #55): it knows them as plain joysticks -
// numbered buttons and axes - and the game never saw them. The Controls page lists them and asks for each button in turn;
// the answers make a mapping in SDL's own format, kept in gamecontrollerdb.txt in the data folder (a player can put lines
// of the community's file there as well), and the controller works from then on like any other.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union SDL_Event SDL_Event;

#define PADMAP_FILE "gamecontrollerdb.txt"
void padmap_load(void);  // after SDL_Init: that file's mappings

typedef struct {
    uint32_t id;     // SDL_JoystickID
    char name[96];
    bool own;        // it has a layout set up here before (it can be set up again); false: SDL has none for it
} PadmapDevice;
int padmap_devices(PadmapDevice *out, int max);  // the ones that can be set up, unknown ones first

bool padmap_begin(uint32_t id);
void padmap_cancel(void);
void padmap_skip(void);          // the controller has no such button: the next one
void padmap_update(void);        // each frame the page is shown: reads the controller
// the question now: 1-based step and how many there are, what to press; false: no setup is on
bool padmap_step(int *step, int *steps, const char **ask, const char **name, bool *let_go);
// what the last setup came to ("" at first), and whether it worked
const char *padmap_result(bool *ok);
bool padmap_event(const SDL_Event *e);  // true: from the controller being set up, not for the menu

#ifdef __cplusplus
}
#endif
