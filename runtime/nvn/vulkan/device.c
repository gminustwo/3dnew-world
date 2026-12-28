// Vulkan device, window, swapchain and presentation.
#ifdef __APPLE__
#include <dlfcn.h>
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../../paths.h"
#include "../../savesync.h"
#include "../../settings.h"
#include "../../ui/menu.h"
#include "vk.h"
#include "gpu_driver.h"
#include "../output_scale.h"
#include "../dlss.h"
#include "../fsr.h"
#include "../renderer.h"
#include "../../log.h"

VkG g_vk;
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;
static size_t pc_saved_size;  // the pipeline cache's size as loaded / last saved (vk_pipeline_cache_save)
// exec.c: the shader record and pre-load
extern _Atomic uint64_t vk_last_build_ns;  // when a pipeline was last built (0: none yet)
extern atomic_bool vk_save_soon;           // pc_saver saves at its next look (the pre-load has finished)
void vk_shader_record_init(void);
void vk_preload_start(void);
void vk_preload_exit(void);
void texmods_init(void);        // texmods.c: Video tab "Texture mods"
void texmods_dump_frame(void);  // ("Dump textures": written between frames)

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    // each kind of message (its id) 3 times, with the frame: a late one isn't lost behind thousands of early repeats
    static struct { int32_t id; int n; } seen[512];
    static int nseen, total;
    if (sev < VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT || total >= 3000) return VK_FALSE;
    int i = 0;
    while (i < nseen && seen[i].id != d->messageIdNumber) i++;
    if (i == nseen) {
        if (nseen == 512) return VK_FALSE;
        seen[nseen].id = d->messageIdNumber, seen[nseen].n = 0, nseen++;
    }
    if (seen[i].n++ >= 3) return VK_FALSE;
    total++;
    extern uint64_t vk_frame_counter(void);
    LOG("[vk] (frame %llu) %s\n", (unsigned long long)vk_frame_counter(), d->pMessage);
    return VK_FALSE;
}

// The window's surface. With the player's own driver (gpu_driver.c) from that driver's Vulkan: SDL has opened the phone's
static bool make_surface(void) {
#ifdef __ANDROID__
    if (gpu_driver_custom()) {
        VkAndroidSurfaceCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL)};
        PFN_vkCreateAndroidSurfaceKHR f = (PFN_vkCreateAndroidSurfaceKHR)vkGetInstanceProcAddr(g_vk.inst, "vkCreateAndroidSurfaceKHR");
        if (!ci.window) return SDL_SetError("the window has no surface yet");
        VkResult r = f ? f(g_vk.inst, &ci, NULL, &g_vk.surface) : VK_ERROR_EXTENSION_NOT_PRESENT;
        return r == VK_SUCCESS || SDL_SetError("vkCreateAndroidSurfaceKHR: %d", r);
    }
#endif
    return SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface);
}

// LARECOMP_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static char g_no_vulkan[200];  // why create_instance or pick_device returned false
static bool create_instance(void) {
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    const char *ext[24];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 14; i++) ext[n_ext++] = sdl_ext[i];
    VkInstanceCreateFlags flags = 0;
#ifdef __APPLE__
    {   // MoltenVK is a portability driver: the loader lists it only to instances that ask for those
        uint32_t n = 0;
        vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
        VkExtensionProperties *ie = calloc(n ? n : 1, sizeof *ie);
        vkEnumerateInstanceExtensionProperties(NULL, &n, ie);
        bool listed = false;  // (SDL may already ask for it)
        for (uint32_t i = 0; i < n_ext; i++) listed |= !strcmp(ext[i], VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        for (uint32_t i = 0; i < n; i++)
            if (!strcmp(ie[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
                if (!listed) ext[n_ext++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
                flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
            }
        free(ie);
    }
#endif
    {   // HDR swapchains (hdr.c): the colour spaces past sRGB
        uint32_t n = 0;
        vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
        VkExtensionProperties *ie = calloc(n ? n : 1, sizeof *ie);
        vkEnumerateInstanceExtensionProperties(NULL, &n, ie);
        for (uint32_t i = 0; i < n; i++)
            if (!strcmp(ie[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) && n_ext < 14) {
                ext[n_ext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
                g_vk.colorspace_ext = true;
            }
        free(ie);
    }
    {   // NVIDIA DLSS (dlss.cpp): the instance extensions NGX asks for, the ones this loader offers
        const char *dl[8];
        uint32_t ndl = dlss_instance_extensions(dl, 8);
        uint32_t n = 0;
        vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
        VkExtensionProperties *ie = calloc(n ? n : 1, sizeof *ie);
        vkEnumerateInstanceExtensionProperties(NULL, &n, ie);
        for (uint32_t k = 0; k < ndl && n_ext < 20; k++) {
            bool have = false, listed = false;
            for (uint32_t i = 0; i < n; i++) have |= !strcmp(ie[i].extensionName, dl[k]);
            for (uint32_t i = 0; i < n_ext; i++) listed |= !strcmp(ext[i], dl[k]);
            if (have && !listed) ext[n_ext++] = dl[k];
        }
        free(ie);
    }
    bool validate = getenv("LARECOMP_VK_VALIDATION") != NULL;
    if (validate) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "3DNewWorld",
                             .pEngineName = "3DNewWorld", .apiVersion = vkc_instance_api()};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .flags = flags, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    VkResult r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        ci.enabledExtensionCount--;
        validate = false;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS) {
        snprintf(g_no_vulkan, sizeof g_no_vulkan, "vkCreateInstance: %d (is a Vulkan driver installed?)", r);
        g_vk.inst = VK_NULL_HANDLE;
        return false;
    }
#ifdef USE_VOLK
    volkLoadInstance(g_vk.inst);
#endif
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
    }
    return true;
}

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Discrete GPU first (LARECOMP_GPU=<index> picks one), needs Vulkan 1.1 (below 1.3: vk_compat.c) and a queue that can
// present.
static bool pick_device(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    if (!n) { snprintf(g_no_vulkan, sizeof g_no_vulkan, "no Vulkan device"); return false; }
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
    int want = getenv("LARECOMP_GPU") ? atoi(getenv("LARECOMP_GPU")) : -1, best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (!vkc_device_api(p.apiVersion) || gpu_driver_test_old()) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        score = score * 2 + (vkc_device_api(p.apiVersion) == VK_API_VERSION_1_3);
        if ((int)i == want) score = 100;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) {
        vkGetPhysicalDeviceProperties(pd[0], &g_vk.props);  // (gpu_driver_offered: whose GPU it is)
        snprintf(g_no_vulkan, sizeof g_no_vulkan, "no Vulkan 1.1 device (%s has Vulkan %u.%u)", g_vk.props.deviceName,
                 VK_API_VERSION_MAJOR(g_vk.props.apiVersion), VK_API_VERSION_MINOR(g_vk.props.apiVersion));
        free(pd);
        return false;
    }
    {   // (tests) LARECOMP_GPU_ONLY=<part of a name>: stop here, before any device is made, unless the chosen GPU is that
        // one - a test that must never run on another GPU (an NVIDIA fault under test on the iGPU, issue #2)
        const char *only = getenv("LARECOMP_GPU_ONLY");
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[best], &p);
        if (only && *only && !strstr(p.deviceName, only)) FATAL("LARECOMP_GPU_ONLY=%s: the chosen GPU is %s\n", only, p.deviceName);
    }
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    vkc_use(&g_vk.props);
    {   // (Mesa's llvmpipe: 2 GB, less than the guest heap the renderer imports in one piece - exec.c gmem_info)
        VkPhysicalDeviceMaintenance4Properties m4 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
        VkPhysicalDeviceMaintenance3Properties m3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES,
                                                     .pNext = g_vkc.legacy ? NULL : &m4};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &m3};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        if (!m4.maxBufferSize) m4.maxBufferSize = m3.maxMemoryAllocationSize;  // (an older driver doesn't say)
        g_vk.max_alloc = m3.maxMemoryAllocationSize < m4.maxBufferSize ? m3.maxMemoryAllocationSize : m4.maxBufferSize;
        const char *e = getenv("LARECOMP_VK_MAX_ALLOC_MB");  // (test: a smaller device's limit - AMD's Windows driver: 2048)
        if (e && atoi(e) > 0 && ((uint64_t)atoi(e) << 20) < g_vk.max_alloc) g_vk.max_alloc = (uint64_t)atoi(e) << 20;
    }
    {   // An integrated GPU whose memory is the computer's own, and little of it: less than 1.5 GB over the guest heap
        // (Intel's Windows driver lets one use half the RAM: 4010 MB in an 8 GB PC, issue #39), or 8 GB of RAM in all (a
        // phone). The whole heap imported would leave too little for the rest: exec.c gmem_parts. Not on macOS, which has
        // its own way (GMEM_WINDOW). LARECOMP_VK_SMALL_MEM=0 / 1 (test)
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        uint64_t local = 0;
        for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
            if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > local)
                local = mp.memoryHeaps[i].size;
        int ram = SDL_GetSystemRAM();  // (MB)
        const char *e = getenv("LARECOMP_VK_SMALL_MEM");
#ifndef __APPLE__
        g_vk.small_mem = e ? atoi(e) != 0 : g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
                                            (local < HEAP_MAX + (1536ull << 20) || (ram > 0 && ram < 9 * 1024));
#else
        (void)e;
#endif
        LOG("[vk] memory: %llu MB for the GPU (its largest heap), %d MB of RAM\n", (unsigned long long)(local >> 20), ram);
    }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) {
            g_vk.qfam = i;
            g_vk.qsparse = (qp[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0;
            break;
        }
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) { snprintf(g_no_vulkan, sizeof g_no_vulkan, "no graphics+present queue"); return false; }
    LOG("[vk] using %s\n", g_vk.props.deviceName);
    {   // (and its driver: Mesa's version for RADV, which differs per GPU generation - issue #53's map on RDNA3)
        VkPhysicalDeviceDriverProperties dp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        uint32_t dv = g_vk.props.driverVersion;  // (Intel's driverInfo says nothing: "Intel driver")
        if (dp.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS)
            LOG("[vk] driver %s: %s, version %u.%u\n", dp.driverName, dp.driverInfo, dv >> 14, dv & 0x3FFF);
        else LOG("[vk] driver %s: %s\n", dp.driverName, dp.driverInfo);
#if defined(__linux__) && !defined(__ANDROID__)
        {   // the kernel's side of it: i915 or xe, amdgpu, nvidia... (every card's, as the kernel numbers them)
            char names[160] = "";
            for (int i = 0; i < 8; i++) {
                char link[64], to[256];
                snprintf(link, sizeof link, "/sys/class/drm/card%d/device/driver", i);
                ssize_t n = readlink(link, to, sizeof to - 1);
                if (n <= 0) continue;
                to[n] = 0;
                const char *base = strrchr(to, '/');
                size_t at = strlen(names);
                snprintf(names + at, sizeof names - at, "%s%s", at ? ", " : "", base ? base + 1 : to);
            }
            if (names[0]) LOG("[vk] kernel driver: %s\n", names);
        }
#endif
        // (RADV names the chip: "(RADV NAVI33)", "(RADV GFX1103_R1)"; RDNA 2 is NAVI2x / VANGOGH, RDNA 4 GFX12xx)
        const char *n = g_vk.props.deviceName;
        g_vk.radv_rdna3 = dp.driverID == VK_DRIVER_ID_MESA_RADV && (strstr(n, "NAVI3") || strstr(n, "GFX11"));
        const char *mesa = dp.driverID == VK_DRIVER_ID_MESA_RADV ? strstr(dp.driverInfo, "Mesa ") : NULL;
        int maj = 0, min = 0;
        if (mesa && sscanf(mesa + 5, "%d.%d", &maj, &min) == 2) g_vk.radv_mesa = maj * 100 + min;
        g_vk.amd_driver = dp.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || dp.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE;
        // Branchy shaders as blocks and loops (translate.c, from TTYDRecomp) rather than a switch in a loop. AMD's and
        // Intel's compilers made the switch slow: Bowser's Fury's deep snow (one draw, a ray march through the snow's
        // height) took 6.2 ms of a Radeon 610M's 10.7 ms frame, 1.2 ms as blocks and loops (issues #20 #23: Intel
        // laptops slowed down there). Not on NVIDIA (its compiler crashed on one of TTYDRecomp's), Apple, phones, or
        // RADV, whose compiler has no trouble with the switch: on a Steam Deck (v1.3.5, two runs each) World 1-1's GPU time
        // was the same and the snow's 7.5 ms went to 7.2, not worth building every shader again. The picture is fine there
        // too. (test) LARECOMP_FLOW_STRUCT=1 / 0: on / off on any driver.
        extern bool maxwell_flow_struct;
        maxwell_flow_struct = dp.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || dp.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE ||
                              dp.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS ||
                              dp.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
        const char *e = getenv("LARECOMP_FLOW_STRUCT");
        if (e) maxwell_flow_struct = atoi(e) != 0;
        LOG("[vk] branchy shaders: %s%s\n", maxwell_flow_struct ? "blocks and loops" : "a switch in a loop",
            e ? " (LARECOMP_FLOW_STRUCT)" : "");
        // NaN and infinity (issue #26): the game's shaders count on the Switch's rule that 0 times infinity is 0 (a glow's
        // pow of a black channel) and on its clamps' dropping a NaN. A UHD Graphics 620 drew big one-color blocks that
        // blinked over the World 2 map: one such pixel with a NaN in its red or green, spread by the bloom's blurs into
        // rectangles where that channel is gone. Vulkan lets a compiler take NaN and infinity as impossible unless the
        // shader asks otherwise, and the tests for them in translate.c's prelude go with that. So on Intel's Windows
        // driver the shaders ask (SignedZeroInfNanPreserve), and the tests go by the bits, which no such compiler drops.
        // (test) LARECOMP_VK_NAN=1 / 0: on / off on any driver.
        extern bool maxwell_nan_bits;
        VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, .pNext = &p13};
        VkPhysicalDeviceProperties2 p3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12};
        if (!g_vkc.legacy) vkGetPhysicalDeviceProperties2(g_vk.phys, &p3);
        e = getenv("LARECOMP_VK_NAN");
        maxwell_nan_bits = e ? atoi(e) != 0 : dp.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
        g_vk.nan_preserve = maxwell_nan_bits && p12.shaderSignedZeroInfNanPreserveFloat32;
        if (maxwell_nan_bits)
            LOG("[vk] NaN and infinity in shaders: checked by their bits%s\n", g_vk.nan_preserve ? ", and the driver asked to keep "
                "them" : " (the driver can't be asked to keep them)");
        // Discards (issue #7: noise over the characters on RX 570 and RX 580 cards, gone with LARECOMP_NO_DISCARD, whether
        // KIL is a discard or a demote). AMD's own driver on GCN cards (RX 400 / 500, Vega and older: 64-wide subgroups
        // only; RDNA has 32 too and draws it right): the pixel dropped at the shader's end, after its texture reads.
        // (test) LARECOMP_VK_KILL_LAST=1 / 0: on / off on any driver.
        e = getenv("LARECOMP_VK_KILL_LAST");
        maxwell_kill_last = e ? atoi(e) != 0 : g_vk.amd_driver && p13.minSubgroupSize == 64;
        if (maxwell_kill_last || g_vk.amd_driver)
            LOG("[vk] discards: %s%s (subgroups of %u to %u)\n", maxwell_kill_last ? "at the shaders' end" : "in place",
                e ? ", LARECOMP_VK_KILL_LAST" : "", p13.minSubgroupSize, p13.maxSubgroupSize);
    }
    return true;
}

// The GPU in use, by its driver's name for it ("" before the device is chosen): the bug report's setup (runtime/report.c)
const char *vk_gpu_name(void) { return g_vk.props.deviceName; }

static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log.
void vk_device_fault_report(void) {
    static int once;
    if (once++ || !g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    if (get(g_vk.dev, &c, &info) != VK_SUCCESS && 0) return;
    LOG("[vk] device fault: %s\n", info.description);
    static const char *const kind[] = {"none", "read invalid", "write invalid", "execute invalid", "ip unknown", "ip invalid", "ip valid"};
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address %s %#llx (precision %#llx)\n", addr[i].addressType < 7 ? kind[addr[i].addressType] : "?",
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

static void create_device(void) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    const char *ext[32];
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    vkc_extensions(ep, ne, ext, &n_ext, 16);
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.memory_budget = has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);  // (asked of the GPU itself: textures.c)
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    g_fault_ext = fault;
#ifdef VK_KHR_portability_subset
    // (MoltenVK) a device that offers it must have it enabled; its features are all asked for as offered
    bool portability = has_ext(ep, ne, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
    if (portability) ext[n_ext++] = VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME;
    VkPhysicalDevicePortabilitySubsetFeaturesKHR port = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR};
#endif

    // features the backend relies on (all present on current desktop drivers)
    VkPhysicalDeviceVulkan13Features have13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features have12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &have13};
    VkPhysicalDeviceVulkan11Features have11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &have12};
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &have11};
    // AMD FSR 3 / 4 (fsr.cpp): what the shaders of AMD's runtime use, where the GPU has it - asked for only when the
    // runtime is next to the executable (FSR 4's shaders: 16-bit types, the Vulkan memory model, compute shader
    // derivatives; its ML models: integer dot products, cooperative matrices, 8-bit floats on the GPUs that have them)
    bool fsr_feat = !g_vkc.legacy && fsr_wants_device_features();
#ifdef VK_KHR_compute_shader_derivatives
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR have_deriv = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    bool fsr_deriv = fsr_feat && has_ext(ep, ne, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    if (fsr_deriv) have_deriv.pNext = have13.pNext, have13.pNext = &have_deriv;
#endif
#ifdef VK_KHR_cooperative_matrix
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR have_coop = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    bool fsr_coop = fsr_feat && has_ext(ep, ne, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    if (fsr_coop) have_coop.pNext = have13.pNext, have13.pNext = &have_coop;
#endif
#ifdef VK_EXT_shader_float8
    VkPhysicalDeviceShaderFloat8FeaturesEXT have_fp8 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    bool fsr_fp8 = fsr_feat && has_ext(ep, ne, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    if (fsr_fp8) have_fp8.pNext = have13.pNext, have13.pNext = &have_fp8;
#endif
#ifdef VK_KHR_portability_subset
    if (portability) port.pNext = have12.pNext, have12.pNext = &port;
#endif
    // (the extensions' features: an extension can be offered without all of them - Adreno's custom border colors want
    // the image's format, issue #24)
    VkPhysicalDeviceCustomBorderColorFeaturesEXT have_cbc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT have_div = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT have_fault = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    if (g_vk.custom_border) have_cbc.pNext = have12.pNext, have12.pNext = &have_cbc;
    if (g_vk.divisor) have_div.pNext = have12.pNext, have12.pNext = &have_div;
    if (fault) have_fault.pNext = have12.pNext, have12.pNext = &have_fault;
    vkc_get_features(g_vk.phys, &have, &have11, &have12, &have13);
    // the guest heap as dma-bufs bound into one sparse buffer (Linux: exec.c gmem_import_dmabuf, platform/linux.c).
    // Not on Intel's GPUs while the host-pointer import is there: issue #22 (Meteor Lake, i915) drew the game's text
    // garbled and its particles as huge haze, as if draws read vertex data from before the CPU's writes reached memory -
    // most likely i915 mapping an imported dma-buf without snooping the CPU's caches (a GPU that shares no last-level
    // cache with the CPU), where its host-pointer imports (userptr) are snooped. The reporter's v1.3.3 test confirmed it
    // (2026-12-10): LARECOMP_VK_NO_DMABUF=1, the same host-pointer import, cleared the text and the haze; turning off the
    // driver's image compression (INTEL_DEBUG=noccs) didn't. LARECOMP_VK_DMABUF=1 uses dma-bufs anyway.
    static int dmabuf_force = -1;
    if (dmabuf_force < 0) dmabuf_force = getenv("LARECOMP_VK_DMABUF") != NULL;
    g_vk.dmabuf_import = have.features.sparseBinding && g_vk.qsparse &&
                         has_ext(ep, ne, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                         has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    if (g_vk.dmabuf_import && g_vk.props.vendorID == 0x8086 && g_vk.host_import && !dmabuf_force) {
        g_vk.dmabuf_import = false;
        LOG("[vk] guest heap as dma-bufs: not on an Intel GPU (not kept coherent with the CPU there): host-pointer import\n");
    }
    if (g_vk.dmabuf_import) g_vk.small_mem = false;  // (Linux: the whole heap, as it always was there)
    if (g_vk.host_import && !g_vk.dmabuf_import && vk_heap_share_hung()) {
        g_vk.host_import = false;
        LOG("[vk] this graphics driver hung sharing the game's memory in an earlier start (cache/heap_share_hung.txt): done "
            "without\n");
    }
    if (!g_vk.host_import && !g_vk.dmabuf_import)  // (Qualcomm's driver on phones, Wine: discussion #36)
        LOG("[vk] no VK_EXT_external_memory_host: the text's data is copied for each draw; what the GPU computes for the game "
            "(some of Bowser's Fury's effects) isn't kept\n");
    // (test) LARECOMP_VK_SPARSE_IMPORT=0: never, the fixed window instead; =1: whatever the driver says (NVIDIA's and AMD's
    // on Windows take it, though they don't say so: 2026-12-12)
    const char *si_env = getenv("LARECOMP_VK_SPARSE_IMPORT");
    if (g_vk.small_mem && g_vk.host_import && !g_vk.dmabuf_import && g_vk.qsparse && have.features.sparseBinding &&
        have.features.sparseResidencyBuffer && (!si_env || atoi(si_env) != 0)) {
        VkPhysicalDeviceExternalBufferInfo bi = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
            .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
        VkExternalBufferProperties bp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(g_vk.phys, &bi, &bp);
        g_vk.sparse_import = si_env || (bp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
    }
    if (g_vk.small_mem && g_vk.host_import)
        LOG("[vk] little memory for the GPU: only part of the guest heap is imported (%s)\n",
            g_vk.sparse_import ? "in pieces, where its memory pools are" : "a fixed window");
    if (g_vk.dmabuf_import) {
        ext[n_ext++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    }
    // NVIDIA DLSS (dlss.cpp): the device extensions NGX asks for; DLSS is left out when this GPU lacks one of them
    bool dlss_exts = false;
    {
        const char *dl[12];
        uint32_t ndl = g_vkc.legacy ? 0 : dlss_device_extensions(g_vk.inst, g_vk.phys, dl, 12);
        bool all = ndl > 0;
        for (uint32_t k = 0; k < ndl; k++) all &= has_ext(ep, ne, dl[k]);
        if (all && n_ext + ndl <= 24) {
            for (uint32_t k = 0; k < ndl; k++) {
                bool listed = false;
                for (uint32_t i = 0; i < n_ext; i++) listed |= !strcmp(ext[i], dl[k]);
                if (!listed) ext[n_ext++] = dl[k];
            }
            dlss_exts = true;
        } else if (ndl) LOG("[dlss] the GPU lacks Vulkan extensions NGX needs: DLSS stays off\n");
    }
    bool eds_offered = has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);  // (RADV's epilogs: below)
    free(ep);
    // gl_Layer from vertex shaders (exec.c: passthrough geometry shaders that only pick the layer)
    g_vk.output_layer = have12.shaderOutputLayer && have12.shaderOutputViewportIndex;
    g_vk.tex_nonuniform = have12.shaderSampledImageArrayNonUniformIndexing;
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE,
                                            .shaderDemoteToHelperInvocation = VK_TRUE, .shaderTerminateInvocation = VK_TRUE,
                                            .maintenance4 = VK_TRUE,
                                            .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL};
    if (fsr_feat) {  // (AMD FSR 3 / 4, above)
        f13.subgroupSizeControl = have13.subgroupSizeControl;
        f13.computeFullSubgroups = have13.computeFullSubgroups;
        f13.shaderIntegerDotProduct = have13.shaderIntegerDotProduct;
#ifdef VK_KHR_compute_shader_derivatives
        if (fsr_deriv && n_ext < 32 && (have_deriv.computeDerivativeGroupQuads || have_deriv.computeDerivativeGroupLinear)) {
            ext[n_ext++] = VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
            have_deriv.pNext = f13.pNext, f13.pNext = &have_deriv;  // (as offered)
        }
#endif
#ifdef VK_KHR_cooperative_matrix
        if (fsr_coop && n_ext < 32 && have_coop.cooperativeMatrix) {
            ext[n_ext++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
            have_coop.cooperativeMatrixRobustBufferAccess = VK_FALSE;
            have_coop.pNext = f13.pNext, f13.pNext = &have_coop;
        }
#endif
#ifdef VK_EXT_shader_float8
        if (fsr_fp8 && n_ext < 32 && have_fp8.shaderFloat8) {
            ext[n_ext++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
            have_fp8.pNext = f13.pNext, f13.pNext = &have_fp8;
        }
#endif
    }
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .timelineSemaphore = VK_TRUE, .shaderInt8 = VK_TRUE, .samplerMirrorClampToEdge = VK_TRUE,
                                            .uniformAndStorageBuffer8BitAccess = VK_TRUE, .storageBuffer8BitAccess = VK_TRUE,
                                            .scalarBlockLayout = VK_TRUE, .shaderOutputLayer = g_vk.output_layer,
                                            .shaderOutputViewportIndex = g_vk.output_layer,
                                            .shaderSampledImageArrayNonUniformIndexing = g_vk.tex_nonuniform,
                                            .bufferDeviceAddress = dlss_exts && have12.bufferDeviceAddress, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .storageBuffer16BitAccess = VK_TRUE, .pNext = &f12};
    if (fsr_feat) {  // (AMD FSR 3 / 4)
        f11.uniformAndStorageBuffer16BitAccess = have11.uniformAndStorageBuffer16BitAccess;
        f12.shaderFloat16 = have12.shaderFloat16;
        f12.vulkanMemoryModel = have12.vulkanMemoryModel;
        f12.vulkanMemoryModelDeviceScope = have12.vulkanMemoryModelDeviceScope;
        f12.shaderSubgroupExtendedTypes = have12.shaderSubgroupExtendedTypes;
    }
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE,
                                           .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&ff : (void *)&f11};
    // RADV from Mesa 26.3 gives a fragment shader that writes depth (or stencil) an epilog when depth (stencil) test
    // enable is dynamic state - ours is, as core Vulkan 1.3 has it - but sets up the cache those epilogs come from
    // only when VK_EXT_extended_dynamic_state's feature (or shader objects, pipeline libraries, ...) was enabled: the
    // shadow pass's first draw called through its null function table inside vkCmdDrawIndexed (radv_bind_ps_epilog >
    // lookup_ps_epilog > radv_shader_part_cache_get; issue #6, RDNA 2 and 3.5, Mesa 26.3.1). Enabling that feature too
    // makes RADV set it up; nothing else in RADV reads it. LARECOMP_VK_EDS=1 / 0 overrides.
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
                                                           .extendedDynamicState = VK_TRUE};
    {
        const char *e = getenv("LARECOMP_VK_EDS");
        bool want = e ? atoi(e) != 0 : g_vk.radv_mesa >= 2603;
        bool listed = false;
        for (uint32_t i = 0; i < n_ext; i++) listed |= !strcmp(ext[i], VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
        if (want && eds_offered && n_ext < 32 && !g_vkc.legacy) {
            if (!listed) ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
            eds.pNext = f.pNext, f.pNext = &eds;
            LOG("[vk] VK_EXT_extended_dynamic_state enabled%s\n", e ? "" : " (RADV from Mesa 26.3 sets up its fragment shader epilogs with it: issue #6)");
        }
    }
#ifdef VK_KHR_portability_subset
    if (portability) port.pNext = f.pNext, f.pNext = &port;
#endif
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    b->textureCompressionBC = h->textureCompressionBC;
    b->shaderInt64 = h->shaderInt64;
    b->depthBiasClamp = h->depthBiasClamp;
    // Depth clamp (issue #3's shadows). (v1.2.0 left it off on RADV from Mesa 26.3 for issue #6's crash, which came
    // with the first depth-clamped draw - but that was the shadow pass's depth-writing shader: see eds below.)
    // LARECOMP_DEPTH_CLAMP=1 / 0 overrides.
    {
        const char *e = getenv("LARECOMP_DEPTH_CLAMP");
        b->depthClamp = h->depthClamp && (!e || atoi(e) != 0);
        g_vk.depth_clamp = b->depthClamp;
    }
    b->largePoints = h->largePoints;
    b->sparseBinding = g_vk.dmabuf_import || g_vk.sparse_import;
    b->sparseResidencyBuffer = g_vk.sparse_import;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    b->occlusionQueryPrecise = h->occlusionQueryPrecise;  // (the game's occlusion queries read sample counts)
    g_vk.occlusion_precise = h->occlusionQueryPrecise;
    b->geometryShader = h->geometryShader;
    g_vk.geometry = h->geometryShader;
    b->shaderClipDistance = h->shaderClipDistance;
    g_vk.clip_distance = h->shaderClipDistance;
    b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;  // (SUST: images of any format)
    if (fsr_feat) {  // (AMD FSR 3 / 4)
        b->shaderInt16 = h->shaderInt16;
        b->shaderStorageImageReadWithoutFormat = h->shaderStorageImageReadWithoutFormat;
    }
    {   // (without them the shaders count in 32-bit halves: shader.h) (test) LARECOMP_VK_NO_INT64=1: as if so
        extern bool maxwell_no_int64;
        if (getenv("LARECOMP_VK_NO_INT64")) b->shaderInt64 = VK_FALSE;
        maxwell_no_int64 = !b->shaderInt64;
        if (maxwell_no_int64) LOG("[vk] no 64-bit integers in shaders (shaderInt64): 32-bit halves instead\n");
    }
    // Each feature asked for above, held against what the GPU offers: vkCreateDevice refuses the whole device for one
    // it lacks (issue #24: Adreno 740 and 830, VK_ERROR_FEATURE_NOT_PRESENT). One the renderer can do without is left
    // off and named in the log; one it can't is named in the FATAL. LARECOMP_VK_HIDE_FEATURES=<name>,<name> (test):
    // those count as not offered.
    {
        const struct { const char *name; VkBool32 *want; VkBool32 have; bool required, asked; } feat[] = {
            {"dynamicRendering", &f13.dynamicRendering, have13.dynamicRendering, true, !g_vkc.legacy},
            {"synchronization2", &f13.synchronization2, have13.synchronization2, true, !g_vkc.legacy},
            {"shaderDemoteToHelperInvocation", &f13.shaderDemoteToHelperInvocation, have13.shaderDemoteToHelperInvocation, !g_vkc.legacy, true},
            {"shaderTerminateInvocation", &f13.shaderTerminateInvocation, have13.shaderTerminateInvocation, false, !g_vkc.legacy},
            {"maintenance4", &f13.maintenance4, have13.maintenance4, false, !g_vkc.legacy},
            {"timelineSemaphore", &f12.timelineSemaphore, have12.timelineSemaphore, !g_vkc.legacy, true},
            {"shaderInt8", &f12.shaderInt8, have12.shaderInt8, false, true},
            {"samplerMirrorClampToEdge", &f12.samplerMirrorClampToEdge, have12.samplerMirrorClampToEdge, false, true},
            {"uniformAndStorageBuffer8BitAccess", &f12.uniformAndStorageBuffer8BitAccess, have12.uniformAndStorageBuffer8BitAccess, false, true},
            {"storageBuffer8BitAccess", &f12.storageBuffer8BitAccess, have12.storageBuffer8BitAccess, false, true},
            {"scalarBlockLayout", &f12.scalarBlockLayout, have12.scalarBlockLayout, false, true},
            {"storageBuffer16BitAccess", &f11.storageBuffer16BitAccess, have11.storageBuffer16BitAccess, false, true},
            {"customBorderColors", &cbc.customBorderColors, have_cbc.customBorderColors, false, g_vk.custom_border},
            {"customBorderColorWithoutFormat", &cbc.customBorderColorWithoutFormat, have_cbc.customBorderColorWithoutFormat, false, g_vk.custom_border},
            {"vertexAttributeInstanceRateDivisor", &div.vertexAttributeInstanceRateDivisor, have_div.vertexAttributeInstanceRateDivisor, false, g_vk.divisor},
            {"deviceFault", &ff.deviceFault, have_fault.deviceFault, false, g_fault_ext},
        };
        const char *hide = getenv("LARECOMP_VK_HIDE_FEATURES");
        char off[512] = "", missing[512] = "";
        for (size_t i = 0; i < sizeof feat / sizeof *feat; i++) {
            size_t ln = strlen(feat[i].name);
            bool hidden = false;
            for (const char *p = hide; p && (p = strstr(p, feat[i].name)); p += ln)
                hidden |= (p == hide || p[-1] == ',') && (p[ln] == ',' || !p[ln]);
            if (!feat[i].asked || !*feat[i].want || (feat[i].have && !hidden)) continue;
            *feat[i].want = VK_FALSE;
            char *list = feat[i].required ? missing : off;
            size_t at = strlen(list);
            snprintf(list + at, 512 - at, "%s%s", at ? ", " : "", feat[i].name);
        }
        // (what the renderer does without them: textures.c - border colors other than black / white drawn transparent
        // black, mirror-clamp sampling as mirrored repeat; exec.c - instance divisors as without the extension)
        if (g_vk.custom_border && !(cbc.customBorderColors && cbc.customBorderColorWithoutFormat)) g_vk.custom_border = false;
        if (g_vk.divisor && !div.vertexAttributeInstanceRateDivisor) g_vk.divisor = false;
        if (g_fault_ext && !ff.deviceFault) g_fault_ext = false;
        g_vk.mirror_clamp = f12.samplerMirrorClampToEdge;
        if (*off) LOG("[vk] features this GPU doesn't offer, left off: %s\n", off);
        if (*missing) FATAL("this GPU's Vulkan driver lacks features 3DNewWorld needs: %s\n", missing);
    }
    {   // (an older driver: vk_compat.c's structures in place of f11 -> f12 -> f13)
        VkBaseOutStructure *p = (VkBaseOutStructure *)&f;
        while (p->pNext != (VkBaseOutStructure *)&f11) p = p->pNext;
        p->pNext = vkc_feature_chain(&f11, &f12, &f13);
        extern bool maxwell_no_demote;
        maxwell_no_demote = !g_vkc.demote;
        // (no demote: a plain discard inside the shader took NVIDIA's driver 70 ms for the world map's scene, and leaves the
        // neighbors' texture levels wrong; dropped at the shader's end instead, as on AMD's older cards)
        if (g_vkc.legacy && !getenv("LARECOMP_VK_KILL_LAST") && (maxwell_no_demote || g_vk.amd_driver)) maxwell_kill_last = true;
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
                                  .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
#ifdef USE_VOLK
    volkLoadDevice(g_vk.dev);
#endif
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    if (dlss_exts) dlss_init(g_vk.inst, g_vk.phys, g_vk.dev, (void *)vkGetInstanceProcAddr, (void *)vkGetDeviceProcAddr);
    if (fsr_feat) fsr_init(g_vk.inst, g_vk.phys, g_vk.dev, (void *)vkGetDeviceProcAddr);

    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = g_vkc.api};
#ifdef USE_VOLK  // (the allocator asks these two for the rest)
    VmaVulkanFunctions vf = {.vkGetInstanceProcAddr = vkGetInstanceProcAddr, .vkGetDeviceProcAddr = vkGetDeviceProcAddr};
    ai.pVulkanFunctions = &vf;
#endif
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));

    g_vk.timeline = vkc_timeline_create(g_vk.dev);
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    // pipeline cache: cache/vk_pipelines.bin (written by vk_pipeline_cache_save; one for each driver: gpu_driver.c)
    size_t sz = 0;
    void *data = NULL;
    FILE *fp = fopen(gpu_driver_cache("cache/vk_pipelines.bin"), "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(sz);
        if (fread(data, 1, sz, fp) != sz) sz = 0;
        fclose(fp);
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
    }
    free(data);
    size_t now = 0;  // (what a save would write now: unchanged, nothing to save)
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &now, NULL) == VK_SUCCESS) pc_saved_size = now;
}

// The driver's pipeline cache to cache/vk_pipelines.bin, when it has grown since it was loaded or last saved. Called
// at exit and by pc_saver (any thread: one save at a time).
void vk_pipeline_cache_save(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) != VK_SUCCESS || !sz || sz == pc_saved_size) {
        pthread_mutex_unlock(&lock);
        return;
    }
    void *data = malloc(sz);
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
        mkdir("cache", 0755);
        FILE *f = fopen("cache/vk_pipelines.bin.tmp", "wb");
        if (f) {
            bool ok = fwrite(data, 1, sz, f) == sz;
            ok = fclose(f) == 0 && ok;
            if (ok && plat_replace_file("cache/vk_pipelines.bin.tmp", gpu_driver_cache("cache/vk_pipelines.bin"))) {
                LOG("[vk] pipeline cache saved: %.1f MB (was %.1f)\n", sz / 1048576.0, pc_saved_size / 1048576.0);
                pc_saved_size = sz;
            }
        }
    }
    free(data);
    pthread_mutex_unlock(&lock);
}

// Saving only at exit lost a whole session's pipelines to a crash, a killed process or a power cut (the SPIR-V cache
// and the shader record are written as they go, but the driver's step had to be done again). This thread saves the
// pipeline cache once the builds have gone quiet: five minutes after the last save at the earliest and 3 s after the
// last build (an area's are all in one save, not half of them), or after fifteen minutes whatever is building; and
// when the shader pre-load is done. Each save writes the whole cache (tens of MB: not more often), off the game's
// threads, and only when it has grown.
static void *pc_saver(void *arg) {
    (void)arg;
    plat_thread_background();
    uint64_t last = plat_now_ns();
    const uint64_t s = 1000000000ull;
    for (;;) {
        plat_sleep_until_ns(plat_now_ns() + 2 * s);
        uint64_t now = plat_now_ns(), built = atomic_load(&vk_last_build_ns);
        bool quiet = built && now - built > 3 * s;
        if (atomic_exchange(&vk_save_soon, false) || (now - last > 300 * s && quiet) || now - last > 900 * s) {
            vk_pipeline_cache_save();
            last = now;
        }
    }
    return NULL;
}

// ================================================================== swapchain
static VkPresentModeKHR present_mode(void) {
    // V-Sync on (Video tab, the default): MAILBOX - the game paces itself (game.c game_pace_present), and with FIFO
    // every submission queued behind the one waiting for a window image, so the game's fence waits followed the
    // presentation engine: a throttled / captured / busy compositor slowed the whole game (4-21 fps with the GPU
    // mostly idle; mailbox: 60). No tearing. V-Sync off: IMMEDIATE, each frame shown when it's done (tearing), else
    // MAILBOX. FIFO where those aren't offered (it always is). LARECOMP_VK_PRESENT=fifo|immediate|mailbox to choose.
    const char *e = getenv("LARECOMP_VK_PRESENT");
    VkPresentModeKHR want = VK_PRESENT_MODE_MAILBOX_KHR, then = VK_PRESENT_MODE_FIFO_KHR;
    if (e) want = !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                                         : VK_PRESENT_MODE_FIFO_KHR;
    else if (g_settings.vsync_mode == VSYNC_OFF || !g_settings.vsync)
        want = VK_PRESENT_MODE_IMMEDIATE_KHR, then = VK_PRESENT_MODE_MAILBOX_KHR;
    else if (g_settings.vsync_mode == VSYNC_FIFO) want = then = VK_PRESENT_MODE_FIFO_KHR;  // (Video tab V-Sync: as Eden offers)
    else if (g_settings.vsync_mode == VSYNC_FIFO_RELAXED) want = VK_PRESENT_MODE_FIFO_RELAXED_KHR, then = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    bool has_want = false, has_then = false;
    for (uint32_t i = 0; i < n; i++) has_want |= m[i] == want, has_then |= m[i] == then;
    VkPresentModeKHR got = has_want ? want : has_then ? then : VK_PRESENT_MODE_FIFO_KHR;
    static int logged = -1;  // (the log says which: FIFO makes the game's fence waits follow the display, see above)
    if ((int)got != logged) {
        static const char *const name[] = {"immediate", "mailbox", "fifo", "fifo relaxed"};
        char offered[128] = "";
        for (uint32_t i = 0; i < n; i++)
            snprintf(offered + strlen(offered), sizeof offered - strlen(offered), "%s%s", i ? ", " : "",
                     m[i] < 4 ? name[m[i]] : "other");
        LOG("[vk] present mode %s (offered: %s)\n", got < 4 ? name[got] : "other", offered);
        logged = (int)got;
    }
    return got;
}

// An HDR swapchain for this frame: a game frame drawn with its targets made for HDR (backend_present asks each frame;
// the start screen's stay SDR)
static bool g_frame_wants_hdr;
static bool hdr_wanted(void) { return g_frame_wants_hdr && g_vk.colorspace_ext; }

// what create_swapchain chose from: V-Sync, HDR (a change makes a new swapchain: vk_frame_begin)
static int present_key(void) { return (g_settings.vsync ? g_settings.vsync_mode : VSYNC_OFF) | hdr_wanted() << 3; }
static int sc_present_key = -1;

// The swapchain's preTransform: IDENTITY when the surface is turned (an Android phone's panel is portrait, so in landscape
// currentTransform is a 90 / 270 degree turn and currentExtent the landscape size): the image is drawn unturned at that
// size and the compositor turns it. Passing currentTransform claimed the image was already turned for the panel, and
// phones showed it tilted and stretched (issue #12). Elsewhere currentTransform is IDENTITY anyway. The surface then
// answers each present with SUBOPTIMAL (it would rather be handed turned images): not a reason to make a new swapchain.
static bool sc_turned_by_compositor;

// Android takes the window's surface away while the app is in the background and gives it a new one when it comes back:
// the Vulkan surface made from the old one is lost (VK_ERROR_SURFACE_LOST_KHR - issue #12: a FATAL in
// vkGetPhysicalDeviceSurfaceCapabilitiesKHR once a phone came back to 3DNewWorld during the shader pre-load). Then the
// swapchain and the surface are made again from the window's current one (vk_frame_begin); until there is one, frames
// are skipped.
static bool g_surface_lost;
static bool surface_lost(VkResult r) {
    if (r != VK_ERROR_SURFACE_LOST_KHR && r != VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) return false;
    if (!g_surface_lost) LOG("[vk] the window's surface is gone (%d): made again when the window has one\n", r);
    g_surface_lost = true;
    return true;
}

static bool remake_surface(void) {
    vkDeviceWaitIdle(g_vk.dev);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    g_vk.sc_count = 0;
    if (g_vk.swapchain) vkDestroySwapchainKHR(g_vk.dev, g_vk.swapchain, NULL);
    g_vk.swapchain = VK_NULL_HANDLE;
    if (g_vk.surface) vkDestroySurfaceKHR(g_vk.inst, g_vk.surface, NULL);
    g_vk.surface = VK_NULL_HANDLE;
    if (!make_surface()) {
        g_vk.surface = VK_NULL_HANDLE;
        return false;  // (no window surface yet: the next frame tries again)
    }
    VkBool32 can = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, g_vk.qfam, g_vk.surface, &can);
    LOG("[vk] window surface made again%s\n", can ? "" : " (the queue says it can't present to it)");
    g_surface_lost = false;
    return true;
}

static void create_swapchain(void) {
    sc_present_key = present_key();
    VkSurfaceCapabilitiesKHR caps;
    VkResult cr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
    if (surface_lost(cr)) return;
    VK_CHECK(cr);
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimised
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    // scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    // HDR (hdr.c): scRGB or HDR10 when the surface lists one (Windows: with HDR on in its display settings)
    VkSurfaceFormatKHR hf;
    int hdr = g_vk.colorspace_ext ? vk_hdr_choose(fmts, nf, &hf) : HDR_OUT_NONE;
    g_vk.hdr_offered = hdr != HDR_OUT_NONE;
    {
        static int logged = -1;
        if (logged != hdr) {
            char offered[512] = "";
            for (uint32_t i = 0; i < nf; i++)
                snprintf(offered + strlen(offered), sizeof offered - strlen(offered), "%s%d/%d", i ? ", " : "",
                         fmts[i].format, fmts[i].colorSpace);
            LOG("[vk] surface formats (format/color space): %s; HDR: %s\n", offered,
                hdr == HDR_OUT_SCRGB ? "scRGB" : hdr == HDR_OUT_PQ ? "HDR10" : hdr == HDR_OUT_TEST ? "test" : "none");
            logged = hdr;
        }
    }
    g_vk.hdr_out = HDR_OUT_NONE;
    if (hdr_wanted() && hdr != HDR_OUT_NONE) sf = hf, g_vk.hdr_out = hdr;
    if (g_vk.hdr_out == HDR_OUT_NONE || g_vk.hdr_out == HDR_OUT_TEST) g_vk.sdr_format = sf.format;
    if (!g_vk.sdr_format) g_vk.sdr_format = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;
    VkSurfaceTransformFlagBitsKHR pre = caps.currentTransform;
    sc_turned_by_compositor = false;
    if (pre != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)) {
        static int told;
        if (!told++) LOG("[vk] the surface is turned (transform %#x): the image is drawn as it is and the system turns it\n",
                         (unsigned)pre);
        pre = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        sc_turned_by_compositor = true;
    }
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = pre,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(), .clipped = VK_TRUE,
        .oldSwapchain = old};
    VkResult sr = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &g_vk.swapchain);
    if (surface_lost(sr)) {
        g_vk.swapchain = old;  // (remake_surface destroys it)
        return;
    }
    VK_CHECK(sr);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    if (old) vkDestroySwapchainKHR(g_vk.dev, old, NULL);
    g_vk.sc_format = sf.format;
    g_vk.sc_colorspace = sf.colorSpace;
    if (g_vk.hdr_out) LOG("[vk] HDR swapchain: %s, paper white %d nits, peak %d, HUD %d%%\n",
                          g_vk.hdr_out == HDR_OUT_SCRGB ? "scRGB" : g_vk.hdr_out == HDR_OUT_PQ ? "HDR10" : "test (SDR)",
                          g_settings.hdr_paper, g_settings.hdr_peak, g_settings.hdr_hud);
    g_vk.sc_extent = ext;
    g_vk.sc_count = 8;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
    // (an SDR frame of the game's HDR targets - the frame HDR goes off: exec.c vk_present_draw - draws with this;
    // made now, outside any rendering: one made inside one crashed the NVIDIA driver)
    if (g_vk.hdr_out == HDR_OUT_NONE && g_vk.hdr_offered) vk_hdr_pipeline("present.vert", "present_hdr.frag", sf.format, false);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
    }
}

static void recreate_swapchain(void) {
    vkDeviceWaitIdle(g_vk.dev);
    create_swapchain();
}

// ================================================================== frames (start screen and game)
// Acquire semaphores rotate per frame in flight; a slot is reused once the submission that waited on it is done.
#define FRAMES 3
static VkSemaphore acquire_sem[FRAMES], done_sem[8];
static uint64_t slot_seq[FRAMES];
static int slot;

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

typedef struct { uint32_t image; VkSemaphore acquired; bool ok, hdr; } Frame;  // (hdr: drawn into hdr.c's composite)
static Frame cur_frame;
// kernel.c: this thread's time blocked. Waiting for the display (FIFO) in the acquire and the present counts too:
// idle, not work (exec.c vk_pace_frame - a 60 Hz display's whole 16.7 ms frames were "too slow")
extern __thread uint64_t g_blocked_ns, g_blocked_acquire_ns, g_blocked_present_ns;

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
bool vk_frame_begin(const float clear[4]) {
    cur_frame.ok = false;
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!w || !h) return false;  // minimised
    extern uint64_t renderer_present_count(void);
    static long long lose_at = -2;  // LARECOMP_SURFACE_LOST_TEST=<frame> (test): the surface counts as lost at that frame
    if (lose_at == -2) lose_at = getenv("LARECOMP_SURFACE_LOST_TEST") ? atoll(getenv("LARECOMP_SURFACE_LOST_TEST")) : -1;
    if (lose_at >= 0 && (long long)renderer_present_count() >= lose_at) lose_at = -1, surface_lost(VK_ERROR_SURFACE_LOST_KHR);
    if (g_surface_lost && !remake_surface()) return false;
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height ||
        present_key() != sc_present_key)
        recreate_swapchain();
    if (!g_vk.swapchain || g_surface_lost) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    vk_wait_seq(slot_seq[slot]);
    uint64_t t_acquire = SDL_GetTicksNS();
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    }
    if (surface_lost(r)) return false;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {  // (a sleeping / locked screen: every frame - logged now and then)
        static uint64_t nfail;
        if (nfail++ % 600 < 3) {
            VkSurfaceCapabilitiesKHR caps = {0};
            vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
            LOG("[vk] acquire failed: %d (%llu times; window %dx%d flags %#llx, surface %ux%u, swapchain %ux%u)\n", r,
                (unsigned long long)nfail, w, h, (unsigned long long)SDL_GetWindowFlags(window), caps.currentExtent.width,
                caps.currentExtent.height, g_vk.sc_extent.width, g_vk.sc_extent.height);
        }
        return false;
    }
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    g_blocked_ns += SDL_GetTicksNS() - t_acquire, g_blocked_acquire_ns += SDL_GetTicksNS() - t_acquire;
    VkCommandBuffer cb = vk_cmd();
    cur_frame.hdr = g_vk.hdr_out != HDR_OUT_NONE;
    if (cur_frame.hdr) {  // the frame goes into hdr.c's composite; the window image is written at vk_frame_end
        vk_hdr_frame_begin(cb, clear);
        cur_frame.ok = true;
        return true;
    }
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkc_pass_formats(&g_vk.sc_format, 1, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, 1);
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    cur_frame.ok = true;
    return true;
}

// Passes of their own between vk_frame_begin and vk_frame_end (exec.c post passes): end the window image's
// rendering, and begin it again keeping what was drawn.
void vk_frame_suspend(void) {
    if (cur_frame.ok) vkCmdEndRendering(vk_cmd());
}
void vk_frame_resume(void) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    if (cur_frame.hdr) { vk_hdr_frame_resume(cb); return; }
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkc_pass_formats(&g_vk.sc_format, 1, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, 1);
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

void *vk_frame_cmd(void) { return (void *)vk_cmd(); }

static void save_window_image(VkCommandBuffer cb, VkSpan *out) {
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    *out = vk_readback((uint64_t)w * h * 4);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

// End rendering into the window image and present it. shot_path: also save the window image as PNG.
// Screenshots (F12, or a controller's Capture / Share button: runtime/hle/input.c): the window as it's shown - the
// game, its HUD, the menu if it's open - as a PNG in screenshots/ in the data folder (the working directory:
// runtime/paths.c). The picture is encoded on a thread of its own: at 5120x2160 that took ~1.5 s, and the game stood
// still meanwhile (F9's frame dump, which players had used for it: GitHub issue #17).
_Atomic int g_screenshot_request;
static bool g_shot_async;  // (vk_frame_end: this frame's picture is a player's screenshot)
typedef struct { char path[300]; uint8_t *px; uint32_t w, h; bool bgr; } ShotJob;
static void shot_finish(ShotJob *j) {
    uint64_t n = (uint64_t)j->w * j->h;
    for (uint64_t i = 0; j->bgr && i < n; i++) { uint8_t t = j->px[i * 4]; j->px[i * 4] = j->px[i * 4 + 2]; j->px[i * 4 + 2] = t; }
    for (uint64_t i = 0; i < n; i++) j->px[i * 4 + 3] = 255;
    vk_save_png(j->path, j->px, j->w, j->h);
    free(j->px);
    free(j);
}
static void *shot_thread(void *arg) { shot_finish(arg); return NULL; }
static void shot_save_async(const char *path, uint8_t *px, uint32_t w, uint32_t h, bool bgr) {  // (px: the job's now)
    ShotJob *j = calloc(1, sizeof *j);
    snprintf(j->path, sizeof j->path, "%s", path);
    j->px = px, j->w = w, j->h = h, j->bgr = bgr;
    pthread_t t;
    if (pthread_create(&t, NULL, shot_thread, j) == 0) pthread_detach(t);
    else shot_finish(j);
}
// screenshots/3DNewWorld_<date>_<time>.png, a number after it for more than one in a second
static bool screenshot_path(char *out, size_t n) {
    if (!SDL_CreateDirectory("screenshots")) return false;
    time_t now = time(NULL);
    struct tm *lt = localtime(&now);
    char stamp[40] = "";
    if (lt) strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", lt);
    for (int k = 1; k < 100; k++) {
        if (k == 1) snprintf(out, n, "screenshots/3DNewWorld_%s.png", stamp);
        else snprintf(out, n, "screenshots/3DNewWorld_%s_%d.png", stamp, k);
        if (!SDL_GetPathInfo(out, NULL)) return true;
    }
    return false;
}

void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    extern void vk_turbo_update(void);  // (turbo.c: Video tab "Force maximum GPU clocks")
    vk_turbo_update();
    VkSpan shot = {0}, sc_check = {0};
    bool hdr = cur_frame.hdr;
    if (hdr) {  // the composite into the window image, in the swapchain's colour space (a shot: the composite)
        uint64_t check = shot_path && g_vk.hdr_out != HDR_OUT_TEST
                             ? (uint64_t)g_vk.sc_extent.width * g_vk.sc_extent.height * (g_vk.sc_format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4) : 0;
        if (shot_path) shot = vk_hdr_shot_copy(cb, check);
        image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        vk_hdr_frame_finish(cb, g_vk.sc_views[cur_frame.image]);
        if (shot_path && g_vk.hdr_out != HDR_OUT_TEST) {  // (and the window image as the display gets it: a check)
            uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
            uint64_t at = (uint64_t)w * h * 8;  // (after the composite's copy, in the same readback)
            sc_check = (VkSpan){shot.buf, shot.off + at, (uint8_t *)shot.ptr + at};
            image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy rg = {.bufferOffset = sc_check.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageExtent = {w, h, 1}};
            vkCmdCopyImageToBuffer(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc_check.buf, 1, &rg);
            image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
    } else if (shot_path) {
        save_window_image(cb, &shot);
    }
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    uint32_t img = cur_frame.image;
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    uint64_t seq = vk_pending_seq();
    vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE);
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    uint64_t t_present = SDL_GetTicksNS();
    VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
    g_blocked_ns += SDL_GetTicksNS() - t_present, g_blocked_present_ns += SDL_GetTicksNS() - t_present;
    if (!surface_lost(r) && (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !sc_turned_by_compositor)))
        recreate_swapchain();
    cur_frame.ok = false;
    if (shot_path && hdr) {
        vk_wait_seq(seq);
        uint32_t w, h;
        uint8_t *px = malloc((uint64_t)g_vk.sc_extent.width * g_vk.sc_extent.height * 4);
        vk_hdr_shot_convert(&shot, px, &w, &h);
        if (g_shot_async) {
            shot_save_async(shot_path, px, w, h, false);
        } else {
            vk_save_png(shot_path, px, w, h);
            free(px);
        }
        if (sc_check.ptr && !g_shot_async) vk_hdr_shot_check(&sc_check, g_vk.sc_extent.width, g_vk.sc_extent.height);
    } else if (shot_path) {
        vk_wait_seq(seq);
        uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
        uint8_t *px = shot.ptr;
        bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
        if (g_shot_async) {  // (a copy: the readback memory is the next frame's)
            uint8_t *c = malloc((uint64_t)w * h * 4);
            if (c) { memcpy(c, px, (uint64_t)w * h * 4); shot_save_async(shot_path, c, w, h, bgr); }
            return;
        }
        for (uint64_t i = 0; bgr && i < (uint64_t)w * h; i++) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
        vk_save_png(shot_path, px, w, h);
    }
}

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    if (!s || !SDL_SavePNG(s, path)) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

// ================================================================== game presentation (backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]);
void renderer_submit(void);
void renderer_set_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

static uint64_t frames, total_frames, g_frame_counter;
uint64_t renderer_present_count(void) { return total_frames; }
uint64_t vk_frame_counter(void) { return g_frame_counter; }
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;
static _Atomic uint32_t g_game_rect_bits[4];  // where the game's image is in the window, 0..1: x, y, width, height

const float *vk_shot_crop(void) { return g_shot_crop; }

// The game's image in the window, as fractions of its size (runtime/hle/menumouse.c: the pointer over the game's menus)
void vk_game_rect(float r[4]) {
    for (int i = 0; i < 4; i++) {
        uint32_t b = g_game_rect_bits[i];
        memcpy(&r[i], &b, 4);
    }
    if (r[2] <= 0 || r[3] <= 0) r[0] = r[1] = 0, r[2] = r[3] = 1;  // (nothing presented yet)
}

void backend_present(NvnTexture *t);
void backend_represent(void) {
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
}

void backend_present(NvnTexture *t) {
    g_last_presented = t;
    gpu_driver_game_frame();
    TexBackend *b = vk_tex(t, true);
    b->presented = b->shown = true;
    vk_end_pass();
    texmods_dump_frame();  // (no pass open here)
    static const float black[4] = {0, 0, 0, 1};
    uint64_t t0 = SDL_GetTicksNS();
    {   // (test) LARECOMP_HDR_TOGGLE_AT=<frame>,...: the Video tab's HDR row flipped at those frames
        static const char *e = (const char *)1;
        if (e == (const char *)1) e = getenv("LARECOMP_HDR_TOGGLE_AT");
        for (const char *p = e; p && *p;) {
            if (strtoull(p, (char **)&p, 10) == total_frames) g_settings.hdr = !g_settings.hdr, LOG("[hdr] test: HDR %s\n", g_settings.hdr ? "on" : "off");
            while (*p == ',') p++;
        }
    }
    // HDR: the swapchain goes by what this frame was drawn with (the game's targets as they were made), the targets
    // by the setting from the next frame on - so a frame drawn for HDR goes out as HDR, and the other way round, also
    // the frame the Video tab's HDR row changes
    static bool targets_hdr;
    g_frame_wants_hdr = targets_hdr;
    bool have = vk_frame_begin(black);
    g_frame_wants_hdr = false;  // (asked for this frame only: the start screen's stay SDR)
    extern void renderer_set_hdr(bool on);  // (textures.c: the game's full-size sRGB targets as RGBA16F from now on)
    targets_hdr = g_settings.hdr && g_vk.colorspace_ext && g_vk.hdr_offered;
    renderer_set_hdr(targets_hdr);
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    if (have) {
        double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
        extern bool widescreen_allowed(void);  // runtime/hle/game.c
        // render scale + placement in the window: runtime/nvn/output_scale.c (Video tab "Internal resolution");
        // the GPU's time with it (dynamic resolution: -1 where it isn't known). The scale is of the presented image's
        // own size (MPR: 1600x900), so Match display renders the 3D at the window's resolution.
        extern void renderer_frame_times(float out[3]);
        float ms[3];
        renderer_frame_times(ms);
        OutScale os;
        output_scale(dw, dh, t->width, t->height, widescreen_allowed(), SDL_GetTicksNS() / 1e9, ms[2] < 0.5f ? -1 : ms[2], &os);
        double sx = os.sx, sy = os.sy, vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh, shape = os.shape;
        float crop[4] = {0, 0, 1, 1};  // uv origin and size (the whole image)
        (void)shape;
        {   // a new window size, game image size or setting: the render size in the log
            static double pdw, pdh, psx, psy;
            static uint32_t pbw, pbh;
            if (dw != pdw || dh != pdh || sx != psx || sy != psy || t->width != pbw || t->height != pbh)
                LOG("[scale] frame %llu window %.0fx%.0f, game image %ux%u -> render %ux%u (scale %.3f)\n",
                    (unsigned long long)total_frames, dw, dh, t->width, t->height, (unsigned)lround(t->width * sx),
                    (unsigned)lround(t->height * sy), sy);
            pdw = dw, pdh = dh, psx = sx, psy = sy, pbw = t->width, pbh = t->height;
        }
        renderer_set_scale((float)sx, (float)sy);
        {
            const float r[4] = {(float)(vx / dw), (float)(vy / dh), (float)(vw / dw), (float)(vh / dh)};
            for (int i = 0; i < 4; i++) {
                uint32_t b;
                memcpy(&b, &r[i], 4);
                g_game_rect_bits[i] = b;
            }
        }
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        memcpy(g_shot_crop, crop, sizeof crop);
        vk_present_draw(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, pv);
        static long menu_at = -1;
        if (menu_at < 0) menu_at = getenv("LARECOMP_MENU_AT") ? atol(getenv("LARECOMP_MENU_AT")) : 0;
        if (menu_at && (long)total_frames + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
        if (cur_frame.hdr) vk_hdr_menu_begin(cb);  // (an HDR frame: the menu as SDR in an image of its own, laid over)
        menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
        if (cur_frame.hdr) vk_hdr_menu_end(cb);
        static long win_shot = -1;
        if (win_shot < 0) win_shot = getenv("LARECOMP_WINDOW_SHOT") ? atol(getenv("LARECOMP_WINDOW_SHOT")) : 0;
        bool shot = win_shot && (long)total_frames + 1 == win_shot;
        extern char g_window_shot_request[256];  // ("shot" in LARECOMP_HOST_INPUT, runtime/hle/input.c: this frame here)
        static char requested[256];
        if (!shot && g_window_shot_request[0]) {
            snprintf(requested, sizeof requested, "%s", g_window_shot_request);
            g_window_shot_request[0] = 0;
        } else {
            requested[0] = 0;
        }
        const char *shot_path = getenv("LARECOMP_SHOT_PATH");  // (parallel test runs: each its own, tools/shot.sh)
        static char player_path[300];  // (a player's screenshot: F12 / Capture, above vk_frame_end)
        bool player = !shot && !requested[0] && atomic_exchange(&g_screenshot_request, 0) &&
                      screenshot_path(player_path, sizeof player_path);
        g_shot_async = player;
        vk_frame_end(shot ? (shot_path ? shot_path : "build/window.png") : requested[0] ? requested : player ? player_path : NULL);
        g_shot_async = false;
        if (player) { extern void menu_screenshot_saved(void); menu_screenshot_saved(); }  // ("Screenshot saved")
        vk_astc_gpu_check_run();  // (LARECOMP_ASTC_CHECK)
        if (shot && getenv("LARECOMP_EXIT_AFTER_SHOT")) { log_finish("test: the shot was taken"); _exit(0); }
    } else {
        renderer_submit();
    }
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    frames++;
    total_frames++;
    g_frame_counter++;
    extern void vk_pace_frame(void);
    vk_pace_frame();  // (exec.c: the game's 30 fps mode when frames don't fit 60)
    extern void vk_readbacks_poll(void);
    vk_readbacks_poll();  // (exec.c: texture -> buffer copies whose submissions are done, into guest memory)
    extern void input_frame(uint64_t frame);
    input_frame(total_frames);
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("LARECOMP_SLOW_FRAME_MS") ? atol(getenv("LARECOMP_SLOW_FRAME_MS")) : 0;
    static long slow_until = -1;  // LARECOMP_SLOW_FRAME_UNTIL=<frame>: the stall ends there (frame pacing recovery tests)
    if (slow_until < 0) slow_until = getenv("LARECOMP_SLOW_FRAME_UNTIL") ? atol(getenv("LARECOMP_SLOW_FRAME_UNTIL")) : 0;
    if (slow_ms > 0 && total_frames > 2600 && (!slow_until || (long)total_frames < slow_until)) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(total_frames);
    extern void reboot_test_frame(uint64_t frame);  // runtime/main.c (LARECOMP_REBOOT_AT)
    reboot_test_frame(total_frames);
    extern void vk_level_change_check(void);
    vk_level_change_check();
    vk_textures_trim();
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) {  // F9: the next frame, into build/f9_<frame>/ (captures don't overwrite each other)
        g_debug_frame_request = 0;
        debug_at = (long)total_frames + 1;
        extern void vk_debug_capture_dir(const char *dir);
        char dir[64];
        snprintf(dir, sizeof dir, "build/f9_%ld", debug_at);
        vk_debug_capture_dir(dir);
    }
    // LARECOMP_DEBUG_FRAMES=<n> (with LARECOMP_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    {   // LARECOMP_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern void vk_gpuprof_report(void);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
        const char *e = getenv("LARECOMP_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
    }
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    {   // LARECOMP_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        // (or LARECOMP_SHOT_DIR/frame_N.png: runs side by side each keep their own)
        static const char *next, *dir;
        static int init;
        if (!init) {
            init = 1;
            next = getenv("LARECOMP_SHOT_AT");
            dir = getenv("LARECOMP_SHOT_DIR") ? getenv("LARECOMP_SHOT_DIR") : "build/frames";
            if (next) mkdir(dir, 0755);
        }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("LARECOMP_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[512];
                snprintf(path, sizeof path, "%s/frame_%05llu.png", dir, (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
            if (*next == ',') next++;
        }
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) mkdir("build/frames", 0755);
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        renderer_save_texture_tex(b, path);
        // a series (SCREENSHOT_FROM) runs on until LARECOMP_WINDOW_SHOT exits
        if (getenv("LARECOMP_EXIT_AFTER_SHOT") && !shot_from) { log_finish("test: the shot was taken"); _exit(0); }
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("LARECOMP_FPS_INTERVAL") ? atof(getenv("LARECOMP_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        extern const char *game_level_name(void);
        uint64_t st0 = SDL_GetTicksNS();
        if (last_fps_time > 0)
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms level %s (%s)\n", now, (unsigned long long)total_frames,
                frames / (now - last_fps_time), max_gap * 1000.0, game_level_name(), renderer_stats());
        static int ntime;
        if (getenv("LARECOMP_TICK_LOG") && ntime++ < 20) LOG("[vk] (stats took %.2f ms)\n", (SDL_GetTicksNS() - st0) / 1e6);
        max_gap = 0;
        frames = 0;
        last_fps_time = now;
    }
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
static void quick_exit_handler(void) {
    static int trace = -1;
    recomp_saves_finish();  // (save sync: a save that changed goes up first - a few seconds at most: runtime/savesync.h)
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] exit: waiting for the GPU\n");
    if (g_vk.dev) {
        vkDeviceWaitIdle(g_vk.dev);
        if (trace) LOG("[vk] exit: saving the pipeline cache\n");
        vk_pipeline_cache_save();
        vk_preload_exit();
    }
    if (trace) LOG("[vk] exit: terminating\n");
    log_finish(NULL);  // (the [exit] line, every line in the file: runtime/log.c)
    fflush(stdout);
    fflush(stderr);
    plat_terminate();
}

void ui_window_init(void) {
    if (window) return;
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#ifdef _WIN32
    // SDL looks at every HID device again whenever one comes or goes, and asks each for its name and serial number:
    // a Bluetooth keyboard or mouse that sleeps and reconnects answers late, and the event loop - the controls
    // with it - stood still 0.2-1 s at each (the 2026-11-30 report; the watchdog's stacks: hid.dll's
    // HidD_GetProductString / GetSerialNumberString under SDL's scan). Only game controllers are looked at. (The
    // gyro reader has its own HID code on Windows: runtime/platform/windows.c plat_hid_*)
    SDL_SetHint(SDL_HINT_HIDAPI_ENUMERATE_ONLY_CONTROLLERS, "1");
#endif
    settings_load();
    { extern void discord_start(void); discord_start(); }  // (the Discord status: runtime/discord.c)
    // 3dnewworld.ini steam_controller_direct = 1: SDL drives a Steam Controller itself (its gyro too: Steam Input's
    // virtual pad has none) - for Steam Input turned off for this game (runtime/hle/motion.c)
    if (g_settings.steam_controller_direct) SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
#ifdef __APPLE__
    {   // SDL opens a Vulkan library of its own by name for the window's surface: make it the loader this program is
        // linked to (Homebrew's or a Vulkan SDK's could come first - two loaders, the surface on the wrong one). The
        // driver: MoltenVK as shipped in the .app (Contents/Resources/vulkan/icd.d, tools/bundle_macos.sh) or in
        // build/deps (`make deps`), unless VK_DRIVER_FILES / VK_ICD_FILENAMES name another
        Dl_info di;
        if (dladdr((void *)vkGetInstanceProcAddr, &di) && di.dli_fname) SDL_SetHint(SDL_HINT_VULKAN_LIBRARY, di.dli_fname);
        char icd[1100];
        if (!getenv("VK_DRIVER_FILES") && !getenv("VK_ICD_FILENAMES") &&
            rt_resource("vulkan/icd.d/MoltenVK_icd.json", "build/deps/share/vulkan/icd.d/MoltenVK_icd.json", icd, sizeof icd))
            setenv("VK_DRIVER_FILES", icd, 1);
    }
#endif
#ifdef __ANDROID__
    // landscape only (either way up), as the manifest says: SDL otherwise turns a resizable window's activity to any
    // orientation, and a phone held upright rendered the game letterboxed in a 1080x2400 swapchain
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    extern void padmap_load(void);  // (runtime/hle/padmap.c: the layouts of controllers SDL doesn't know)
    padmap_load();
    int win_w = 1280, win_h = 720;
    if (getenv("LARECOMP_WINDOW")) sscanf(getenv("LARECOMP_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("LARECOMP_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs (user input ignored: runtime/hle/input.c input_user_blocked) open without taking the
        // keyboard focus from whatever the player is doing
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow("3DNewWorld", win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
    if (g_settings.fullscreen && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) SDL_SetWindowFullscreen(window, true);
    for (;;) {
        gpu_driver_open();
        bool ok = create_instance();
        if (ok && !make_surface()) ok = false, snprintf(g_no_vulkan, sizeof g_no_vulkan, "SDL_Vulkan_CreateSurface: %s", SDL_GetError());
        if (ok && pick_device()) break;
        if (!gpu_driver_fallback(g_no_vulkan)) FATAL("%s\n", g_no_vulkan);
        if (g_vk.surface) vkDestroySurfaceKHR(g_vk.inst, g_vk.surface, NULL);  // (the player's driver: now the phone's own)
        if (g_vk.inst) vkDestroyInstance(g_vk.inst, NULL);
        g_vk.surface = VK_NULL_HANDLE, g_vk.inst = VK_NULL_HANDLE;
    }
    create_device();
    create_swapchain();
    vk_exec_init();
    vk_shaders_init();
    vk_astc_gpu_selftest();  // (LARECOMP_ASTC_SELFTEST only)
    pthread_t t;
    pthread_create(&t, NULL, pc_saver, NULL);
    pthread_detach(t);
    vk_shader_record_init();
    vk_preload_start();  // (the shader pre-load: while the start screen is up; the game waits for it)
    texmods_init();
}

SDL_Window *ui_window(void) { return window; }

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    if (!g_vk.dev) return;
    vkDeviceWaitIdle(g_vk.dev);
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    vk_textures_reset();
    vk_exec_reset();
    g_last_presented = NULL;
}
void backend_guest_memory_reset(void) {}  // (exec.c re-imports the heap on first use)
void backend_clear_window(void) {
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
}

// The event loop's stall watchdog: while SDL_WaitEventTimeout runs over 150 ms (its timeout is 16), the loop's own
// stack is taken (platform.h plat_thread_stack), and the [slow] line names where it was - module+offset - so a
// stall in SDL's controller or window handling can be told apart (the 2026-11-30 report: 0.2-0.8 s stalls every
// few minutes, controls held up meanwhile). The first 12 stalls' stacks are logged.
static void *g_loop_thread;
static _Atomic uint64_t g_wait_since;  // (0: not waiting)
static uint64_t g_stall_pcs[24];
static _Atomic int g_stall_n;          // (frames taken for the wait under way; -1 none yet)
static void *stall_watch(void *arg) {
    (void)arg;
    plat_thread_background();
    for (;;) {
        SDL_Delay(25);
        uint64_t since = atomic_load(&g_wait_since);
        if (!since || atomic_load(&g_stall_n) >= 0 || SDL_GetTicksNS() - since < 150000000ull) continue;
        uint64_t pcs[24];
        int n = plat_thread_stack(g_loop_thread, pcs, 24);
        if (atomic_load(&g_wait_since) != since) continue;  // (the wait ended meanwhile: another place)
        memcpy(g_stall_pcs, pcs, sizeof pcs);
        atomic_store(&g_stall_n, n);
    }
    return NULL;
}
static void log_stall_stack(void) {
    static int said;
    int n = atomic_load(&g_stall_n);
    if (n <= 0 || said >= 12) return;
    said++;
    char line[2048];
    size_t l = 0;
    for (int i = 0; i < n && l + 80 < sizeof line; i++) {
        uint64_t off = 0;
        extern const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);
        const char *m = plat_symbol(g_stall_pcs[i], &off);
        if (!m) m = rt_host_fn_name(g_stall_pcs[i], &off);
        l += (size_t)snprintf(line + l, sizeof line - l, "%s%s+%llx", i ? " < " : "", m ? m : "3dworldrecomp",
                              (unsigned long long)(m ? off : g_stall_pcs[i]));
    }
    LOG("[slow]   where: %s\n", line);
}

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    g_loop_thread = plat_thread_handle();
    atomic_store(&g_stall_n, -1);
    if (g_loop_thread) { pthread_t t; pthread_create(&t, NULL, stall_watch, NULL); pthread_detach(t); }
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();  // (runtime/main.c tears the game down)
        SDL_Event e;
        // the events waiting, then the rest of the loop: a pad streaming events (the Steam Deck's controller) kept a
        // wait-until-quiet loop from ever ending - no reboot (Quit to Start Screen), rumble or mouse capture updates
        int nev = 0;
        // (a step of this loop taking long - SDL's event pump, rumble, the mouse capture - holds up the controls, and
        // with SDL's joystick lock held anything else asking SDL about a controller: the play log says which, and
        // when the window gains or loses focus)
        static int nslow;
        uint64_t t0 = SDL_GetTicksNS();
        atomic_store(&g_stall_n, -1);
        atomic_store(&g_wait_since, t0);
        bool got = SDL_WaitEventTimeout(&e, 16);
        atomic_store(&g_wait_since, 0);
        uint64_t t1 = SDL_GetTicksNS();
        if (t1 - t0 > 100000000ull && nslow++ < 40) {
            LOG("[slow] event loop: SDL took %llu ms to give the next event\n", (unsigned long long)((t1 - t0) / 1000000));
            log_stall_stack();
        }
        if (got) do {
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                log_exit_reason("the window was closed");
                exit(0);
            }
            if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
                LOG("[window] focus %s (frame %llu)\n", e.type == SDL_EVENT_WINDOW_FOCUS_LOST ? "lost" : "gained",
                    (unsigned long long)vk_frame_counter());
            extern bool input_user_blocked(const SDL_Event *e);
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing
            extern void input_pointer_event(const SDL_Event *e);
            input_pointer_event(&e);  // (runtime/hle/input.c: the pointer hidden while a controller is played with)
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        } while (++nev < 256 && SDL_PollEvent(&e));
        uint64_t t2 = SDL_GetTicksNS();
        extern void input_rumble_pump(void);
        input_rumble_pump();
        uint64_t t3 = SDL_GetTicksNS();
        menu_apply_window_requests(window);
        extern void input_mouse_frame(SDL_Window *w);
        input_mouse_frame(window);  // (runtime/hle/input.c: mouse aim captures the mouse while playing)
        uint64_t t4 = SDL_GetTicksNS();
        if ((t2 - t1 > 100000000ull || t3 - t2 > 100000000ull || t4 - t3 > 100000000ull) && nslow++ < 40)
            LOG("[slow] event loop: %d events %llu ms, rumble %llu ms, window and mouse %llu ms\n", nev,
                (unsigned long long)((t2 - t1) / 1000000), (unsigned long long)((t3 - t2) / 1000000),
                (unsigned long long)((t4 - t3) / 1000000));
    }
}
