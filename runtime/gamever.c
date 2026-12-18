// The game versions this runs and their addresses (runtime/gamever.h).
#include "gamever.h"

#include <stdio.h>
#include <string.h>

#include "rt.h"

const GameVer g_game_versions[GAMEVER_COUNT] = {
    [GAMEVER_122] = {
        "1.2.2", {0x63, 0x5f, 0xe2, 0x5c, 0x7c, 0xb6, 0x98, 0x47}, 0x9c4a90,
        0x6a9c00, 0x6a40d0, 0x6ac640, 0x69c610, 0x6a91f0, 0x6abc10, 0x13e4848,
        0x9701f0, {0x9022e0, 0x9023b4, 0x99e98c},
        {0x96bd40, 0x735e40, 0x418930,
         0x874c10, 0x876b60, 0x876e40, 0x877120, 0x8772c0, 0x877900, 0x877d40, 0x878260, 0x8785c0},
        0x832000, 0x6dac70, 0x6dae20, 0x1a11ee8, {0xda657c, 0xda67d8},
        {0x70b8c0, 0x163ed0, 0x1606a0, 0x1606d0, 0x161830, 0x1613d0, 0x1613c0, 0x163b60, 0x880960, 0x12f0328,
         0x12f0330},
    },
    [GAMEVER_100] = {
        "1.0.0", {0x9f, 0x7e, 0xfc, 0x2f, 0xb9, 0x65, 0x3e, 0x5c}, 0x9bda70,
        0x6a3de0, 0x69e2b0, 0x6a6820, 0x6967f0, 0x6a33d0, 0x6a5df0, 0x13dc848,
        0x969300, {0x8fba70, 0x8fbb44, 0x9979cc},
        {0x964e80, 0x72fff0, 0x412f00,
         0x86ead0, 0x870a20, 0x870d00, 0x870fe0, 0x871180, 0x8717c0, 0x871c60, 0x872180, 0x8724e0},
        0x82c0e0, 0x6d4e50, 0x6d5000, 0x1a09d98, {0xd9ec24, 0xd9ee80},
        {0x705aa0, 0x162e70, 0x15f640, 0x15f670, 0x1607d0, 0x160370, 0x160360, 0x162b00, 0x87a880, 0x12e82f0,
         0x12e82f8},
    },
};
const GameVer *g_ver;

int gamever_of_main(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t id[8] = {0};
    fseek(f, 0x40, SEEK_SET);
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    for (int v = 0; n == 8 && v < GAMEVER_COUNT; v++)
        if (!memcmp(id, g_game_versions[v].build_id, 8)) return v;
    return -1;
}

int gamever_of_dir(const char *game_dir) {
    char p[1100];
    snprintf(p, sizeof p, "%s/exefs/main", game_dir);
    return gamever_of_main(p);
}

void gamever_init(void) {
    const Module *m = NULL;
    for (int i = 0; i < g_nmodules; i++)
        if (!strcmp(g_modules[i].name, "main")) m = &g_modules[i];
    g_ver = NULL;
    for (int v = 0; m && v < GAMEVER_COUNT; v++)
        if (m->text_size == g_game_versions[v].text_size) g_ver = &g_game_versions[v];
    LOG("[game] version %s (main's text %llx)\n", g_ver ? g_ver->name : "not known: nothing of the game is hooked",
        m ? (unsigned long long)m->text_size : 0ull);
}
