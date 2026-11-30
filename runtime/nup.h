// .nup game files (github.com/a55uka/nup, SPEC.md v1): one file holding a decrypted game dump - its base program and
// updates (and add-ons), each package an exefs and a romfs tree, every file stored raw or as one zstd frame. Setup
// takes one in place of extracted exefs / romfs folders (runtime/ui/launcher.mm): the newest package this port runs
// (runtime/gamever.h, by its main's build id) is unpacked - an update's romfs laid over the base's - into a game
// folder's exefs/ and romfs/. Plain files only: no keys, no console packages.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Unpacks the .nup at path into <dest>/exefs and <dest>/romfs (dest exists; nothing else in it is touched).
// progress (may be NULL): bytes written so far of the total. Every file's SHA-256 is checked as it's written.
// Returns true when done; else false and why (a sentence for the player). *version: the game version unpacked
// ("1.2.2"), or "" when the file holds none this port runs.
bool nup_unpack(const char *path, const char *dest, void (*progress)(uint64_t done, uint64_t total), char *version,
                size_t version_size, char *why, size_t why_size);

// The game versions a .nup holds, for the log and the start screen ("1.0.0, 1.2.2"; packages this port doesn't run
// left out); false when it isn't a .nup it can read (why says so)
bool nup_versions(const char *path, char *out, size_t out_size, char *why, size_t why_size);

#ifdef __cplusplus
}
#endif
