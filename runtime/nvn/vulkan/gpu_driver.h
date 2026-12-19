// The graphics driver the renderer runs on (gpu_driver.c). Android: the phone's own, or one the player added on the
// start screen (Settings > Prelaunch > Graphics driver) - an Adreno driver package as Eden, Azahar and other emulators
// take them. Everywhere else: the system's, and most of this does nothing.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[80];       // its folder's name (settings: gpu_driver)
    char name[160];    // as its meta.json gives it
    char version[96];  // "" if it doesn't say
    char lib[160];     // the driver's library
} GpuDriver;

enum { GPU_DRIVER_IDLE, GPU_DRIVER_PICKING, GPU_DRIVER_INSTALLING };

// ---- the start screen's
bool gpu_driver_offered(void);                  // there's a choice here: Android, an Adreno GPU
int gpu_driver_list(GpuDriver *out, int max);   // the drivers added
void gpu_driver_choose(const char *id);         // from the next start on ("": the phone's own)
void gpu_driver_remove(const char *id);
void gpu_driver_pick(void);                     // the system's file picker, then the package unpacked and chosen
int gpu_driver_busy(void);                      // GPU_DRIVER_*
bool gpu_driver_restart_needed(void);           // the one chosen isn't the one running
void gpu_driver_restart(void);                  // the app again, with it (returns only if it can't)
bool gpu_driver_note(char *out, size_t n, bool *bad);  // what happened last, for the player ("": false); bad: a failure
void gpu_driver_note_clear(void);
void gpu_driver_seen(void);                     // a button was pressed on the start screen: the driver draws
bool gpu_driver_proven(void);                   // the game has run with the one running (the phone's own: always)

// ---- the renderer's (device.c, exec.c)
void gpu_driver_open(void);                     // Vulkan's library, before anything else of Vulkan's
bool gpu_driver_fallback(const char *why);      // it can't be used: true = open again (the phone's own driver now)
bool gpu_driver_custom(void);                   // the player's driver is the one running
bool gpu_driver_test_old(void);                 // (test) as if the phone's own had no Vulkan 1.3
void gpu_driver_game_frame(void);               // the game showed a frame with it
const char *gpu_driver_cache(const char *path); // a cache file's name, of its own for each driver

#ifdef __cplusplus
}
#endif
