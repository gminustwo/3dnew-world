// Loads the recompiled game code library (runtime/gamelib.h).
#include "gamelib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "gamebuild.h"  // (gamelib_current)
#include "paths.h"
#include "rt.h"

static const GameLibTables *g_tables;
static char g_error[512];  // (the Android messages say what to do: up to ~350 characters)

// The library's id file (<library>.id, written next to it by the build): its GAMELIB_ID, read without loading it - with
// "-v2" after it for one built for x86-64-v2, which a CPU without AVX2 needs, and the game version of the files in
// game_dir (gamebuild_expected_id)
static bool id_matches(const char *lib, const char *game_dir) {
    char path[1100], id[128] = {0};
    snprintf(path, sizeof path, "%s.id", lib);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(id, 1, sizeof id - 1, f);
    fclose(f);
    while (n && (id[n - 1] == '\n' || id[n - 1] == '\r')) id[--n] = 0;
    return !strcmp(id, gamebuild_expected_id(game_dir));
}

static bool exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

// The places to look, in order (gamelib.h). Returns how many were filled.
static int candidates(const char *game_dir, char out[3][1100]) {
    int n = 0;
    const char *env = getenv("LARECOMP_GAME_LIB");
    if (env && *env) snprintf(out[n++], 1100, "%s", env);
    char exe_side[1024];
    if (rt_resource(GAMELIB_NAME, NULL, exe_side, sizeof exe_side) && exists(exe_side))
        snprintf(out[n++], 1100, "%s", exe_side);
    if (game_dir) snprintf(out[n++], 1100, "%s/%s", game_dir, GAMELIB_NAME);
    return n;
}

bool gamelib_current(const char *path) {  // (a library in a game folder: that folder's game files)
    char dir[1100];
    snprintf(dir, sizeof dir, "%s", path);
    char *s = strrchr(dir, '/'), *b = strrchr(dir, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
    return exists(path) && id_matches(path, s ? dir : NULL);
}

bool gamelib_present(const char *game_dir) {
    if (g_tables) return true;
    char c[3][1100];
    int n = candidates(game_dir, c);
    for (int i = 0; i < n; i++)
        if (exists(c[i]) && id_matches(c[i], game_dir)) return true;
    return false;
}

#ifdef __ANDROID__
// Android mounts the shared storage (the data root, Android/data/<package>/files) without exec: the library is loaded
// from a copy in the app's private folder, made again when its size or time differs.
#include <SDL3/SDL_system.h>
#include <sys/stat.h>
static const char *private_copy(const char *path) {
    static char out[1100];
    const char *dir = SDL_GetAndroidInternalStoragePath();
    struct stat a, b;
    if (!dir || stat(path, &a) != 0) return path;
    snprintf(out, sizeof out, "%s/%s", dir, GAMELIB_NAME);
    if (stat(out, &b) == 0 && b.st_size == a.st_size && b.st_mtime >= a.st_mtime) return out;
    FILE *in = fopen(path, "rb"), *o = fopen(out, "wb");
    bool ok = in && o;
    static char buf[1 << 20];
    for (size_t n; ok && (n = fread(buf, 1, sizeof buf, in)) > 0;) ok = fwrite(buf, 1, n, o) == n;
    if (in) fclose(in);
    if (o && fclose(o) != 0) ok = false;
    LOG("[gamelib] %s -> %s: %s\n", path, out, ok ? "copied" : "copy failed");
    return ok ? out : path;
}
#endif

#ifdef _WIN32
// The game library is linked to the program by its file name: "3dworldrecomp.exe", the name of the import library's
// program (Makefile: 3dworldrecomp.dll.a, from the build's 3dworldrecomp.exe). Windows binds those imports to the
// running program only when its file has that name. Started as 3dnewworld.exe (the name since v1.3.1, beside the
// 3dworldrecomp.exe that the rename's bridge keeps), Windows loaded 3dworldrecomp.exe a second time as a library, never
// started, and the game's first call into it crashed at frame 0 (issues #25 #27 #32 #33). So before loading, the name
// the library links to becomes the running program's: written in the file over the old one, whose 18 bytes
// ("3dworldrecomp.exe" and its NUL) hold any name up to 17 characters; the file's times are kept.
#define HOST_NAME_SLOT 18
static DWORD rva_to_offset(const IMAGE_SECTION_HEADER *sec, unsigned nsec, DWORD rva) {  // (0: not in the file)
    for (unsigned s = 0; s < nsec; s++)
        if (rva >= sec[s].VirtualAddress && rva < sec[s].VirtualAddress + sec[s].SizeOfRawData)
            return sec[s].PointerToRawData + (rva - sec[s].VirtualAddress);
    return 0;
}

static bool read_at(HANDLE f, DWORD off, void *buf, DWORD n) {
    LARGE_INTEGER p = {.QuadPart = off};
    DWORD got = 0;
    return off && SetFilePointerEx(f, p, NULL, FILE_BEGIN) && ReadFile(f, buf, n, &got, NULL) && got == n;
}

// The file offset of the name of the program the library imports from (its only .exe import), and that name; 0 if none
static DWORD program_import(HANDLE f, char linked[HOST_NAME_SLOT]) {
    static unsigned char hdr[4096];
    DWORD got = 0;
    if (!ReadFile(f, hdr, sizeof hdr, &got, NULL) || got < sizeof(IMAGE_DOS_HEADER)) return 0;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)hdr;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        (DWORD)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > got)
        return 0;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(hdr + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT)
        return 0;
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    unsigned nsec = nt->FileHeader.NumberOfSections;
    if ((const unsigned char *)(sec + nsec) > hdr + got) return 0;
    DWORD at = rva_to_offset(sec, nsec, nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    IMAGE_IMPORT_DESCRIPTOR d;
    for (int k = 0; k < 64 && read_at(f, at, &d, sizeof d) && d.Name; k++, at += sizeof d) {
        DWORD no = rva_to_offset(sec, nsec, d.Name);
        char nm[HOST_NAME_SLOT + 1] = {0};
        if (!read_at(f, no, nm, HOST_NAME_SLOT)) continue;
        size_t l = strlen(nm);
        if (l > 4 && l < HOST_NAME_SLOT && !_stricmp(nm + l - 4, ".exe")) {
            memcpy(linked, nm, l + 1);
            return no;
        }
    }
    return 0;
}

static bool link_to_this_program(const char *path) {
    wchar_t wself[MAX_PATH];
    DWORD ns = GetModuleFileNameW(NULL, wself, MAX_PATH);
    if (!ns || ns >= MAX_PATH) return true;  // (LoadLibrary decides)
    const wchar_t *wb = wself + ns;
    while (wb > wself && wb[-1] != L'\\' && wb[-1] != L'/') wb--;
    char self[HOST_NAME_SLOT] = {0};  // (the running program's file name, if it is plain ASCII and fits)
    bool fits = true;
    for (size_t i = 0; wb[i] && fits; i++) {
        fits = wb[i] >= 0x20 && wb[i] <= 0x7e && i < HOST_NAME_SLOT - 1;
        if (fits) self[i] = (char)wb[i];
    }

    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return true;
    char linked[HOST_NAME_SLOT] = {0};
    DWORD name_at = program_import(f, linked);
    FILETIME made, used, written;
    bool times = GetFileTime(f, &made, &used, &written);
    CloseHandle(f);
    if (!name_at || (fits && !_stricmp(linked, self))) return true;  // (no program import, or already this one's)
    if (!fits) {
        snprintf(g_error, sizeof g_error, "the game code works with this program only under a file name of at most %d "
                 "plain characters: rename it to 3dnewworld.exe", HOST_NAME_SLOT - 1);
        return false;
    }
    f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER p = {.QuadPart = name_at};
    DWORD put = 0;
    bool ok = f != INVALID_HANDLE_VALUE && SetFilePointerEx(f, p, NULL, FILE_BEGIN) &&
              WriteFile(f, self, HOST_NAME_SLOT, &put, NULL) && put == HOST_NAME_SLOT;  // (NUL-padded)
    DWORD err = ok ? 0 : GetLastError();
    if (f != INVALID_HANDLE_VALUE) {
        if (times) SetFileTime(f, &made, &used, &written);
        CloseHandle(f);
    }
    if (!ok) {
        snprintf(g_error, sizeof g_error, "%s is linked to %s and couldn't be changed for %s (error %lu): close any "
                 "other copy of 3DNewWorld, or start %s", path, linked, self, err, linked);
        return false;
    }
    LOG("[gamelib] %s was linked to %s: now to %s, the running program\n", path, linked, self);
    return true;
}
#endif

static const GameLibTables *open_lib(const char *path) {
#ifdef __ANDROID__
    path = private_copy(path);
#endif
#ifdef _WIN32
    if (!link_to_this_program(path)) return NULL;
    HMODULE h = LoadLibraryA(path);
    if (!h) { snprintf(g_error, sizeof g_error, "can't load %s (error %lu)", path, GetLastError()); return NULL; }
    GameLibEntry entry = (GameLibEntry)(void *)GetProcAddress(h, GAMELIB_ENTRY);
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { snprintf(g_error, sizeof g_error, "%s", dlerror()); return NULL; }
    GameLibEntry entry = (GameLibEntry)dlsym(h, GAMELIB_ENTRY);
#endif
    if (!entry) { snprintf(g_error, sizeof g_error, "%s: not game code", path); return NULL; }
    const GameLibTables *t = entry();
    if (!t || t->abi != GAMELIB_ABI || !t->id || strcmp(t->id, GAMELIB_ID)) {
        snprintf(g_error, sizeof g_error, "%s was built for another version", path);
        return NULL;  // (left loaded: nothing of it runs)
    }
    // generated for this build's guest window (rt.h GUEST_WINDOW): each module's functions start just past its base
    static const struct { const char *name; uint64_t base; } mods[] = GAME_MODULES;
    for (uint32_t m = 0; m < t->nmods && m < GAME_NMODULES; m++)
        if (*t->counts[m] && t->addrs[m][0] - mods[m].base >= 0x1000000) {
            snprintf(g_error, sizeof g_error, "%s was generated for the guest window at %llx, this build's is at %llx",
                     path, (unsigned long long)(t->addrs[m][0] & ~0xFFFFFFFull), (unsigned long long)GUEST_WINDOW);
            return NULL;
        }
    return t;
}

bool gamelib_load(const char *game_dir, char *why, size_t why_size) {
    static bool tried;
    if (!tried) {
        tried = true;
#ifdef __ANDROID__  // (no setup on a phone: the computer version's Build for Android makes it, docs/android.md)
        // (one line: the error box shows the log's last FATAL line - runtime/platform/posix.c plat_fatal_notice)
        snprintf(g_error, sizeof g_error, "the game isn't on this phone yet. On a computer, open 3DNewWorld (the "
                 "same version as this app) with your game set up, and choose Settings > Prelaunch > Build for Android. "
                 "Then copy the \"extracted\" folder it makes into Android/data/io.github.sm3dwrecomp/files on this "
                 "phone, and open 3DNewWorld again.");
#else
        snprintf(g_error, sizeof g_error, "the game code hasn't been built: set up the game files on the start screen");
#endif
        char c[3][1100];
        int n = candidates(game_dir, c);
        const char *env = getenv("LARECOMP_GAME_LIB");
        for (int i = 0; i < n && !g_tables; i++) {
            if (!exists(c[i])) continue;
            bool given = i == 0 && env && *env;  // LARECOMP_GAME_LIB: loaded as given, the library's own id decides
            if (!given && !id_matches(c[i], game_dir)) {
#ifdef __ANDROID__  // (another version of the app's, or game files of the other game version copied over it)
                snprintf(g_error, sizeof g_error, "the game code on this phone doesn't match this app or these game "
                         "files. On a computer, use the same version as this app: Settings > Prelaunch > Build for "
                         "Android, then copy the \"extracted\" folder it makes into "
                         "Android/data/io.github.sm3dwrecomp/files on this phone again.");
#else
                snprintf(g_error, sizeof g_error, "%s was built for another version", c[i]);
#endif
                continue;
            }
            g_tables = open_lib(c[i]);
            if (g_tables) {
                unsigned long long nf = 0;
                for (uint32_t m = 0; m < g_tables->nmods; m++) nf += *g_tables->counts[m];
                LOG("[gamelib] %s (%llu functions in %u modules)%s\n", c[i], nf, g_tables->nmods,
                    gamebuild_x86_level() == 2 ? ", built for x86-64-v2 (this CPU has no AVX2 / FMA: slower)" : "");
            }
        }
    }
    if (!g_tables && why) snprintf(why, why_size, "%s", g_error);
    return g_tables != NULL;
}

const GameLibTables *gamelib_tables(void) { return g_tables; }
