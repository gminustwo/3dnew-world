// Online co-op (runtime/hle/netplay.c), for the menu and the in-game players panel (runtime/ui/menu.mm)
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// One player of the room, as this copy sees it
typedef struct {
    int node;            // 0: the host; the game's "player N" is node + 1
    bool me;             // this copy
    bool linked;         // (a member's view) a direct link to that player, not through the host
    char name[33];       // the name the player gave (Settings > Online > Your name)
    float fps;           // frames shown a second; < 0: not known (an older version, or not reported yet)
    int speed;           // its game's speed, % of full (100: full speed); -1: not known
    int load;            // how busy its rendering or GPU is, % of real time (near 100: it can't go faster); -1: not known
    int ping;            // ms there and back between this copy and that player; -1: not known (or this copy)
    const char *route;   // that link: "direct", "relay", "own port", "through the host" or ""
} NetPlayer;

int netplay_players(NetPlayer *out, int cap);  // the room's players (0 outside a room)
bool netplay_overlay_on(void);                 // the players panel shows now (the setting and the lag watch)
void netplay_status(char *out, size_t n);      // where things stand, one line
void netplay_room_code(char *out, size_t n);   // the code of the room this copy hosts ("" otherwise)
bool netplay_has_service(void);                // built with the room service (else only Host on my own port)

#ifdef __cplusplus
}
#endif
