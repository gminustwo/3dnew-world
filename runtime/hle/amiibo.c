// Virtual amiibo (Settings > Cheats > amiibo): a figure picked in the menu is touched to player 1's controller, as on
// the Switch's NFC reader (the right stick), and the game reads it. Only what the game asks is answered - the tag's
// id and the figure's model (which character, series): 3D World + Bowser's Fury reads no amiibo data, so no figure
// dumps and no keys. What each figure does (Nintendo's news post of 2021-02-19): Cat Mario summons an Invincibility
// Bell (White Cat), Cat Peach a random power-up, Bowser Jr. a Super Star (Bowser's Fury: destroys everything around),
// Bowser summons Fury Bowser (Bowser's Fury), other Super Mario figures a Super Star, any other amiibo a 1-Up
// Mushroom (Bowser's Fury: a Super Mushroom).
//
// The game reads amiibo only while its amiibo button is held - Left on the d-pad, in a course or Bowser's Fury, as its
// own hint says ("Hold [Left], and place an amiibo on the NFC touchpoint") - so a figure picked in the menu waits on
// the reader until then.
//
// nn::nfp is answered by name (main imports it from the SDK, whose versions talk to the nfp:user service: in
// runtime/services/misc.c, a reader with no devices). One device, player 1's controller. Each touch is a new tag
// (its own random id), lifted a second after the game read it.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../kernel.h"
#include "../platform.h"

// amiibo ids (16 hex digits: character 4, variant 2, figure type 2, model number 4, series 2, "02")
typedef struct { const char *name, *id, *what; } Figure;
static const Figure k_fig[] = {
    {"Cat Mario", "0000030003a60102", "Summons an Invincibility Bell: a White Cat, invincible for a while."},
    {"Cat Peach", "0002010003a70102",
     "Summons a random power-up: Super Bell, Fire Flower, Boomerang Flower, Super Leaf, Super Mushroom, Lucky Bell, "
     "Super Star, Invincibility Leaf or Invincibility Bell."},
    {"Bowser Jr.", "0006000000150002",
     "Super Mario 3D World: summons a Super Star. Bowser's Fury: destroys everything in the area."},
    {"Bowser", "0005000000140002", "Bowser's Fury: summons Fury Bowser."},
    {"Mario", "0000000000340102", "Any other Super Mario figure: summons a Super Star."},
    {"Link", "0100000000040002",
     "Any other amiibo: summons a 1-Up Mushroom (Bowser's Fury: a Super Mushroom)."},
};
enum { NFIG = sizeof k_fig / sizeof k_fig[0] };

enum { DS_INITIALIZED, DS_SEARCHING, DS_TAG_FOUND, DS_TAG_REMOVED, DS_TAG_MOUNTED, DS_UNAVAILABLE, DS_FINALIZED };
#define NFP_RESULT(d) (115u | ((uint32_t)(d) << 9))

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool initialized;
    int state;              // DS_*
    KEvent *activate, *deactivate;
    int tag;                // the figure on the reader, -1 none
    int pending;            // a figure picked in the menu, waiting for the game to look (-1 none)
    uint64_t pending_ns, read_ns;
    uint8_t uid[7];
    char status[96];
} A = {.tag = -1, .pending = -1};

static void signal_ev(KEvent *e) {
    if (!e) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal((KObject *)e);
    pthread_mutex_unlock(&g_klock);
}
static unsigned hexv(const char *s, int n) {
    unsigned v = 0;
    for (int i = 0; i < n; i++) v = v * 16 + (unsigned)(s[i] <= '9' ? s[i] - '0' : (s[i] | 32) - 'a' + 10);
    return v;
}

// A figure on the reader (under g_lock): a fresh tag id each touch
static void tag_on(int fig) {
    A.tag = fig, A.pending = -1, A.read_ns = 0;
    uint64_t s = plat_now_ns() ^ (uint64_t)fig * 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 7; i++) s ^= s << 13, s ^= s >> 7, s ^= s << 17, A.uid[i] = (uint8_t)(s >> 24);
    A.uid[0] = 0x04;  // (NXP's manufacturer byte, as an NTAG215's id starts)
    A.state = DS_TAG_FOUND;
    snprintf(A.status, sizeof A.status, "%s on the reader", k_fig[fig].name);
    LOG("[amiibo] %s touched to player 1's controller\n", k_fig[fig].name);
    signal_ev(A.activate);
}
// Time passes (under g_lock): a figure read a second ago is lifted; a pick the game never looked for is dropped
static void tick(void) {
    uint64_t now = plat_now_ns();
    if (A.tag >= 0 && A.read_ns && now - A.read_ns > 1000000000ull) {
        LOG("[amiibo] %s lifted\n", k_fig[A.tag].name);
        A.tag = -1, A.state = DS_TAG_REMOVED;
        snprintf(A.status, sizeof A.status, "Read by the game");
        signal_ev(A.deactivate);
    }
}

// ---- the menu (runtime/ui/menu.mm)
int amiibo_count(void) { return NFIG; }
const char *amiibo_name(int i) { return i >= 0 && i < NFIG ? k_fig[i].name : ""; }
const char *amiibo_what(int i) { return i >= 0 && i < NFIG ? k_fig[i].what : ""; }
void amiibo_touch(int i) {
    if (i < 0 || i >= NFIG) return;
    pthread_mutex_lock(&g_lock);
    if (A.state == DS_SEARCHING) tag_on(i);
    else {
        A.pending = i, A.pending_ns = plat_now_ns();
        snprintf(A.status, sizeof A.status, "%s ready: hold Left on the d-pad in a course", k_fig[i].name);
        LOG("[amiibo] %s picked: read when the game looks for amiibo (Left on the d-pad held in a course)\n",
            k_fig[i].name);
    }
    pthread_mutex_unlock(&g_lock);
}
void amiibo_status(char *out, size_t n) {
    pthread_mutex_lock(&g_lock);
    tick();
    snprintf(out, n, "%s", A.status[0] ? A.status : (A.state == DS_SEARCHING ? "The game is looking for amiibo" : "Nothing on the reader"));
    pthread_mutex_unlock(&g_lock);
}

// ---- nn::nfp
static void calls_log(const char *fn) {  // (the first calls of each, for the log)
    static const char *seen[24];
    static int count[24], n;
    int i = 0;
    while (i < n && seen[i] != fn) i++;
    if (i == n && n < 24) seen[n++] = fn;
    extern uint64_t vk_frame_counter(void);
    if (i < 24 && count[i]++ < 3)
        LOG("[amiibo] the game calls %s (frame %llu)\n", fn, (unsigned long long)vk_frame_counter());
}
static void attach(Cpu *c, uint64_t target, KEvent **slot) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    if (slot) *slot = ev;
    c->x[0] = target, c->x[1] = r, c->x[2] = 0, c->x[3] = 1;  // (auto clear)
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
}

HLE_FUNC("_ZN2nn3nfp10InitializeEv", nfp_init) {
    calls_log("Initialize");
    pthread_mutex_lock(&g_lock);
    A.initialized = true, A.state = DS_INITIALIZED;
    pthread_mutex_unlock(&g_lock);
    static int nlog;
    if (!nlog++) LOG("[amiibo] reader ready (virtual: Settings > Cheats > amiibo)\n");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3nfp8FinalizeEv", nfp_fini) {
    calls_log("Finalize");
    pthread_mutex_lock(&g_lock);
    A.initialized = false, A.state = DS_FINALIZED, A.tag = -1;
    pthread_mutex_unlock(&g_lock);
    c->x[0] = 0;
}
// ListDevices(DeviceHandle *out, int *count, int max): player 1's controller
HLE_FUNC("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", nfp_list) {
    calls_log("ListDevices");
    int max = (int)c->x[2];
    if (c->x[0] && max > 0) memset((void *)(uintptr_t)c->x[0], 0, 8);  // (handle: id 0, npad No1)
    if (c->x[1]) *(int *)(uintptr_t)c->x[1] = max > 0 ? 1 : 0;
    c->x[0] = 0;
}
// (the reader's availability: the game lists its devices only once this is signaled - as the Switch does when the
// reader comes up; never signaled, the game never looked for a figure)
HLE_FUNC("_ZN2nn3nfp29AttachAvailabilityChangeEventEPNS_2os15SystemEventTypeE", nfp_avail_ev) {
    calls_log("AttachAvailabilityChangeEvent");
    KEvent *e = NULL;
    attach(c, c->x[0], &e);
    signal_ev(e);
}
HLE_FUNC("_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", nfp_activate_ev) {
    calls_log("AttachActivateEvent");
    KEvent *e = NULL;
    attach(c, c->x[0], &e);
    pthread_mutex_lock(&g_lock);
    A.activate = e;
    pthread_mutex_unlock(&g_lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3nfp21AttachDeactivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", nfp_deactivate_ev) {
    calls_log("AttachDeactivateEvent");
    KEvent *e = NULL;
    attach(c, c->x[0], &e);
    pthread_mutex_lock(&g_lock);
    A.deactivate = e;
    pthread_mutex_unlock(&g_lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3nfp9GetNpadIdEPjRKNS0_12DeviceHandleE", nfp_npad) {
    calls_log("GetNpadId");
    if (c->x[0]) *(uint32_t *)(uintptr_t)c->x[0] = 0;
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", nfp_start) {
    calls_log("StartDetection");
    pthread_mutex_lock(&g_lock);
    tick();
    if (A.tag < 0) A.state = DS_SEARCHING;
    static int nlog;
    if (nlog++ < 4) LOG("[amiibo] the game looks for amiibo\n");
    if (A.pending >= 0) tag_on(A.pending);
    pthread_mutex_unlock(&g_lock);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3nfp13StopDetectionERKNS0_12DeviceHandleE", nfp_stop) {
    calls_log("StopDetection");
    pthread_mutex_lock(&g_lock);
    A.state = DS_INITIALIZED, A.tag = -1;
    pthread_mutex_unlock(&g_lock);
    c->x[0] = 0;
}
// (test) LARECOMP_AMIIBO=<frame>:<figure index>,...: touched at those frames (indexes: k_fig's order)
static void test_touch(void) {
    static char spec[256];
    static int init, next;
    if (!init) { init = 1; const char *e = getenv("LARECOMP_AMIIBO"); snprintf(spec, sizeof spec, "%s", e ? e : ""); }
    if (!spec[0]) return;
    extern uint64_t vk_frame_counter(void);
    uint64_t f = vk_frame_counter();
    int i = 0;
    for (char *p = spec; *p; i++) {
        unsigned long at = strtoul(p, &p, 10);
        int fig = *p == ':' ? (int)strtol(p + 1, &p, 10) : 0;
        if (i == next && f >= at) { next++; amiibo_touch(fig); }
        while (*p && *p != ',') p++;
        if (*p == ',') p++;
    }
}

HLE_FUNC("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", nfp_state) {
    calls_log("GetDeviceState");
    test_touch();
    pthread_mutex_lock(&g_lock);
    tick();
    c->x[0] = (uint64_t)A.state;
    pthread_mutex_unlock(&g_lock);
}
// TagInfo (0x58): uid[10], uid length, reserved[0x15], protocol u32, tag type u32, reserved[0x30]
HLE_FUNC("_ZN2nn3nfp10GetTagInfoEPNS0_7TagInfoERKNS0_12DeviceHandleE", nfp_tag_info) {
    calls_log("GetTagInfo");
    pthread_mutex_lock(&g_lock);
    uint32_t r = 0;
    if (A.tag >= 0 && (A.state == DS_TAG_FOUND || A.state == DS_TAG_MOUNTED) && c->x[0]) {
        uint8_t *t = (uint8_t *)(uintptr_t)c->x[0];
        memset(t, 0, 0x58);
        memcpy(t, A.uid, 7);
        t[10] = 7;
        uint32_t proto = 1, type = 2;  // (type A; NFC Forum type 2, as an NTAG215)
        memcpy(t + 0x20, &proto, 4), memcpy(t + 0x24, &type, 4);
    } else r = NFP_RESULT(97);  // (no tag)
    pthread_mutex_unlock(&g_lock);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", nfp_mount) {
    calls_log("Mount");
    pthread_mutex_lock(&g_lock);
    uint32_t r = 0;
    if (A.tag >= 0 && A.state == DS_TAG_FOUND) A.state = DS_TAG_MOUNTED;
    else if (A.state != DS_TAG_MOUNTED) r = NFP_RESULT(97);
    pthread_mutex_unlock(&g_lock);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3nfp7UnmountERKNS0_12DeviceHandleE", nfp_unmount) {
    calls_log("Unmount");
    pthread_mutex_lock(&g_lock);
    if (A.state == DS_TAG_MOUNTED) A.state = DS_TAG_FOUND;
    pthread_mutex_unlock(&g_lock);
    c->x[0] = 0;
}
// ModelInfo (0x40): character id (big-endian, as on the figure), variant, series, model number, figure type
HLE_FUNC("_ZN2nn3nfp12GetModelInfoEPNS0_9ModelInfoERKNS0_12DeviceHandleE", nfp_model_info) {
    calls_log("GetModelInfo");
    pthread_mutex_lock(&g_lock);
    uint32_t r = 0;
    if (A.tag >= 0 && c->x[0]) {
        const char *id = k_fig[A.tag].id;
        uint8_t *m = (uint8_t *)(uintptr_t)c->x[0];
        memset(m, 0, 0x40);
        unsigned ch = hexv(id, 4), var = hexv(id + 4, 2), type = hexv(id + 6, 2), num = hexv(id + 8, 4), ser = hexv(id + 12, 2);
        m[0] = (uint8_t)(ch >> 8), m[1] = (uint8_t)ch, m[2] = (uint8_t)var, m[3] = (uint8_t)ser;
        m[4] = (uint8_t)num, m[5] = (uint8_t)(num >> 8), m[6] = (uint8_t)type;
        if (!A.read_ns) {
            A.read_ns = plat_now_ns();
            LOG("[amiibo] the game read %s\n", k_fig[A.tag].name);
        }
    } else r = NFP_RESULT(97);
    pthread_mutex_unlock(&g_lock);
    c->x[0] = r;
}

RT_ON_RESET(amiibo_reset) {
    pthread_mutex_lock(&g_lock);
    memset(&A, 0, sizeof A);
    A.tag = A.pending = -1;
    pthread_mutex_unlock(&g_lock);
}
