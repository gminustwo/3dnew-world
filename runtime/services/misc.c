// Small services: parental control, add-on content, and other mostly-stubbed interfaces.
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

static void ok_logger(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[svc] %s cmd %u (ok)\n", s->name, req->cmd);
    resp_size(resp, 0x10);
}

static uint32_t new_event_handle(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

// ------------------------------------------------------------------ pctl
static void pctl_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1031: case 1035: case 1018: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // restrictions off
    case 1032: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;
    default: LOG("[pctl] IParentalControlService cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

static void pctl_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0 || req->cmd == 1)
        ipc_return_object(resp, service_new("IParentalControlService", pctl_service, NULL));
}
SERVICE("pctl", pctl) { pctl_root(s, req, resp); }
SERVICE("pctl:s", pctl_s) { pctl_root(s, req, resp); }
SERVICE("pctl:a", pctl_a) { pctl_root(s, req, resp); }
SERVICE("pctl:r", pctl_r) { pctl_root(s, req, resp); }

// ------------------------------------------------------------------ aoc:u (no DLC)
SERVICE("aoc:u", aoc_u) {
    (void)s;
    switch (req->cmd) {
    case 2: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;   // CountAddOnContent
    case 3: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;   // ListAddOnContent
    case 5: OUT(uint64_t, 0) = 0x010028600EBDB000ull; resp_size(resp, 8); break;  // GetAddOnContentBaseId
    case 8: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    default: ok_logger(s, req, resp);
    }
}

// ------------------------------------------------------------------ nfp:user (amiibo: no reader)
// 3D World + Bowser's Fury reads amiibo. No NFC reader here: the service starts, lists no devices and never sees a
// tag, so the game's amiibo features find nothing to scan. IUser commands (switchbrew): 0 Initialize, 1 Finalize,
// 2 ListDevices, 17 / 18 AttachActivateEvent / AttachDeactivateEvent, 19 GetState, 20 GetDeviceState, 21 GetNpadId,
// 23 AttachAvailabilityChangeEvent; the rest (detection, mounting, the application area) answer ok with no data.
static int g_nfp_state;  // 0 not initialized, 1 initialized
RT_ON_RESET(nfp_reset) { g_nfp_state = 0; }

static void nfp_user(Service *s, IpcReq *req, IpcResp *resp) {
    switch (req->cmd) {
    case 0: g_nfp_state = 1; LOG("[nfp] amiibo: initialized (no NFC reader: no devices)\n"); break;
    case 1: g_nfp_state = 0; break;
    case 2: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // ListDevices: none
    case 17: case 18: case 23: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    case 19: OUT(uint32_t, 0) = (uint32_t)g_nfp_state; resp_size(resp, 4); break;
    case 20: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetDeviceState: initialized, not searching
    case 21: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;
    default: ok_logger(s, req, resp);
    }
}

SERVICE("nfp:user", nfp_user_manager) {
    if (req->cmd == 0) ipc_return_object(resp, service_new("nfp::IUser", nfp_user, NULL));  // CreateUserInterface
    else ok_logger(s, req, resp);
}
