// Graphics drivers with Vulkan 1.1 or 1.2: what the renderer asks of Vulkan 1.3, done the older way (vk_compat.h).
//
// Tests on a computer: LARECOMP_VK11=1 takes the GPU as a bare Vulkan 1.1 one (no extension that stands in for something
// newer), =2 as a 1.1 one with the extensions it offers, =3 as a 1.2 one, =4 as Intel's old driver (old_intel). With
// LARECOMP_VK_VALIDATION=1 the validation layer holds the calls against that version.
#define VKC_IMPL
#include "vk.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../../platform.h"

VkCompat g_vkc = {.api = VK_API_VERSION_1_3};

static int test_mode(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("LARECOMP_VK11"); m = e ? atoi(e) : 0; }
    return m;
}

// ================================================================== the device
uint32_t vkc_instance_api(void) {
    int m = test_mode();
    return m == 3 ? VK_API_VERSION_1_2 : m == 1 || m == 2 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3;
}

uint32_t vkc_device_api(uint32_t have) {
    if (have > vkc_instance_api()) have = vkc_instance_api();
    return have >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : have >= VK_API_VERSION_1_2 ? VK_API_VERSION_1_2 :
           have >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : 0;
}

// Intel's last Windows driver for the 6th to 10th generation's graphics (HD 520 and on: 101.2xxx) says Vulkan 1.3 but
// crashed in its vkCmdBeginRendering at the first 3D scene, with every version of the port (issue #39: four logs, the
// same call): render passes there, which it has had all along. LARECOMP_VK11=4 (test): a 1.3 driver taken like that.
static bool old_intel(const VkPhysicalDeviceProperties *p) {
    if (test_mode() == 4) return true;
#ifdef _WIN32
    return !getenv("LARECOMP_VK11") && p->vendorID == 0x8086 && p->driverVersion >> 14 == 101 && (p->driverVersion & 0x3FFF) < 3000;
#else
    return false;
#endif
}

void vkc_use(const VkPhysicalDeviceProperties *p) {
    uint32_t api = vkc_device_api(p->apiVersion);
    if (api == VK_API_VERSION_1_3 && old_intel(p)) {
        LOG("[vk] this driver's Vulkan 1.3 way of drawing crashes: taken as Vulkan 1.2\n");
        api = VK_API_VERSION_1_2;
    }
    g_vkc.api = api;
    g_vkc.legacy = api < VK_API_VERSION_1_3;
    g_vkc.timeline = g_vkc.demote = !g_vkc.legacy;
    if (g_vkc.legacy)
        LOG("[vk] a graphics driver with Vulkan 1.%u: the renderer's older way (render passes, a pipeline for each state)%s\n",
            VK_API_VERSION_MINOR(api), test_mode() ? " (LARECOMP_VK11)" : "");
}

// The extensions a 1.1 (1.2) driver may have for what newer versions have built in
enum { X_EDS, X_DEMOTE, X_TIMELINE, X_INT8, X_8BIT, X_SCALAR, X_MIRROR, X_LAYER, X_INDEXING, NX };
static const char *const X_NAME[NX] = {
    VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME,
    VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME, VK_KHR_8BIT_STORAGE_EXTENSION_NAME,
    VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME,
    VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME};
static bool x_on[NX];

void vkc_extensions(const VkExtensionProperties *offered, uint32_t n, const char **ext, uint32_t *n_ext, uint32_t max) {
    if (!g_vkc.legacy || test_mode() == 1) return;
    for (int x = 0; x < NX; x++) {
        if (g_vkc.api >= VK_API_VERSION_1_2 && x > X_DEMOTE) break;  // (1.2 has the rest built in)
        const char *no = getenv("LARECOMP_VK11_NO");  // (a test: without the extensions whose names are in it)
        if (no && strstr(no, X_NAME[x])) continue;
        for (uint32_t i = 0; i < n && !x_on[x]; i++) x_on[x] = !strcmp(offered[i].extensionName, X_NAME[x]);
        if (x_on[x] && *n_ext < max) ext[(*n_ext)++] = X_NAME[x];
        else x_on[x] = false;
    }
}

// Their features, as structures a 1.1 driver knows. The same ones are asked about and then turned on.
static struct {
    VkPhysicalDevice16BitStorageFeatures s16;
    VkPhysicalDeviceShaderFloat16Int8Features i8;
    VkPhysicalDevice8BitStorageFeatures s8;
    VkPhysicalDeviceScalarBlockLayoutFeatures scalar;
    VkPhysicalDeviceTimelineSemaphoreFeatures tl;
    VkPhysicalDeviceDescriptorIndexingFeatures di;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds;
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures demote;
} xf;

static void *chain_x(void *tail) {
    void *p = tail;
#define LINK(s, type) (xf.s.sType = type, xf.s.pNext = p, p = &xf.s)
    if (x_on[X_EDS]) LINK(eds, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT);
    if (x_on[X_DEMOTE]) LINK(demote, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES);
    if (g_vkc.api < VK_API_VERSION_1_2) {
        LINK(s16, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES);
        if (x_on[X_INT8]) LINK(i8, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES);
        if (x_on[X_8BIT]) LINK(s8, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES);
        if (x_on[X_SCALAR]) LINK(scalar, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES);
        if (x_on[X_TIMELINE]) LINK(tl, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
        if (x_on[X_INDEXING]) LINK(di, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES);
    }
#undef LINK
    return p;
}

void vkc_get_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *have, VkPhysicalDeviceVulkan11Features *have11,
                      VkPhysicalDeviceVulkan12Features *have12, VkPhysicalDeviceVulkan13Features *have13) {
    if (!g_vkc.legacy) { vkGetPhysicalDeviceFeatures2(phys, have); return; }
    // the extensions' structures between have12 and have13 stay in the chain, have13 doesn't
    VkBaseOutStructure *p = (VkBaseOutStructure *)have12;
    while (p->pNext && p->pNext != (VkBaseOutStructure *)have13) p = p->pNext;
    p->pNext = NULL;
    memset(&xf, 0, sizeof xf);
    if (g_vkc.api >= VK_API_VERSION_1_2) {
        void *rest = have12->pNext;
        have12->pNext = chain_x(rest);
        vkGetPhysicalDeviceFeatures2(phys, have);
        have12->pNext = rest;
    } else {
        have->pNext = chain_x(have12->pNext);
        vkGetPhysicalDeviceFeatures2(phys, have);
        have->pNext = have11;
        have11->storageBuffer16BitAccess = xf.s16.storageBuffer16BitAccess;
        have12->shaderInt8 = xf.i8.shaderInt8;
        have12->uniformAndStorageBuffer8BitAccess = xf.s8.uniformAndStorageBuffer8BitAccess;
        have12->storageBuffer8BitAccess = xf.s8.storageBuffer8BitAccess;
        have12->scalarBlockLayout = xf.scalar.scalarBlockLayout;
        have12->timelineSemaphore = xf.tl.timelineSemaphore;
        have12->samplerMirrorClampToEdge = x_on[X_MIRROR];
        have12->shaderOutputLayer = have12->shaderOutputViewportIndex = x_on[X_LAYER];
        have12->shaderSampledImageArrayNonUniformIndexing = xf.di.shaderSampledImageArrayNonUniformIndexing;
    }
    have13->shaderDemoteToHelperInvocation = xf.demote.shaderDemoteToHelperInvocation;
    g_vkc.eds = xf.eds.extendedDynamicState;
}

void *vkc_feature_chain(VkPhysicalDeviceVulkan11Features *f11, VkPhysicalDeviceVulkan12Features *f12,
                        VkPhysicalDeviceVulkan13Features *f13) {
    if (!g_vkc.legacy) return f11;
    g_vkc.timeline = f12->timelineSemaphore;
    g_vkc.demote = f13->shaderDemoteToHelperInvocation;
    memset(&xf, 0, sizeof xf);
    void *rest = chain_x(f13->pNext);
    xf.eds.extendedDynamicState = g_vkc.eds;
    xf.demote.shaderDemoteToHelperInvocation = g_vkc.demote;
    LOG("[vk] older way: %s, state between draws %s, %s\n",
        g_vkc.timeline ? "timeline semaphores" : "a fence for each submission",
        g_vkc.eds ? "mostly dynamic (VK_EXT_extended_dynamic_state)" : "in pipelines",
        g_vkc.demote ? "demote" : "plain discards");
    if (g_vkc.api >= VK_API_VERSION_1_2) { f12->pNext = rest; return f11; }
    xf.s16.storageBuffer16BitAccess = f11->storageBuffer16BitAccess;
    xf.i8.shaderInt8 = f12->shaderInt8;
    xf.s8.uniformAndStorageBuffer8BitAccess = f12->uniformAndStorageBuffer8BitAccess;
    xf.s8.storageBuffer8BitAccess = f12->storageBuffer8BitAccess;
    xf.scalar.scalarBlockLayout = f12->scalarBlockLayout;
    xf.tl.timelineSemaphore = f12->timelineSemaphore;
    xf.di.shaderSampledImageArrayNonUniformIndexing = f12->shaderSampledImageArrayNonUniformIndexing;
    return rest;
}

// The functions that came with an extension: by the name the device has them under
static struct {
    PFN_vkCmdSetCullMode cull;
    PFN_vkCmdSetFrontFace front;
    PFN_vkCmdSetPrimitiveTopology topo;
    PFN_vkCmdSetDepthTestEnable dt;
    PFN_vkCmdSetDepthWriteEnable dw;
    PFN_vkCmdSetDepthCompareOp dop;
    PFN_vkCmdSetStencilTestEnable sten;
    PFN_vkCmdSetStencilOp sop;
    PFN_vkGetSemaphoreCounterValue counter;
    PFN_vkWaitSemaphores wait;
} fn;

VkSemaphore vkc_timeline_create(VkDevice dev) {
    if (g_vkc.legacy) {
#define GET(m, name) fn.m = (void *)vkGetDeviceProcAddr(dev, name)
        if (g_vkc.eds) {
            GET(cull, "vkCmdSetCullModeEXT"), GET(front, "vkCmdSetFrontFaceEXT"), GET(topo, "vkCmdSetPrimitiveTopologyEXT");
            GET(dt, "vkCmdSetDepthTestEnableEXT"), GET(dw, "vkCmdSetDepthWriteEnableEXT"), GET(dop, "vkCmdSetDepthCompareOpEXT");
            GET(sten, "vkCmdSetStencilTestEnableEXT"), GET(sop, "vkCmdSetStencilOpEXT");
            g_vkc.eds = fn.cull && fn.front && fn.topo && fn.dt && fn.dw && fn.dop && fn.sten && fn.sop;
        }
        if (g_vkc.timeline) {
            bool core = g_vkc.api >= VK_API_VERSION_1_2;
            GET(counter, core ? "vkGetSemaphoreCounterValue" : "vkGetSemaphoreCounterValueKHR");
            GET(wait, core ? "vkWaitSemaphores" : "vkWaitSemaphoresKHR");
            g_vkc.timeline = fn.counter && fn.wait;
        }
#undef GET
        if (!g_vkc.timeline) return VK_NULL_HANDLE;
    }
    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(dev, &si, NULL, &s));
    return s;
}

// ================================================================== barriers, timestamps
static VkPipelineStageFlags stage1(VkPipelineStageFlags2 s, bool src) {
    VkPipelineStageFlags o = (VkPipelineStageFlags)(s & 0x1FFFF);  // (the first version's, at the same bits)
    if (s & (VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT))
        o |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (s & (VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT))
        o |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if (s & VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT) o |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    return o ? o : src ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
}
static VkAccessFlags access1(VkAccessFlags2 a) {
    VkAccessFlags o = (VkAccessFlags)(a & 0x1FFFF);
    if (a & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT)) o |= VK_ACCESS_SHADER_READ_BIT;
    if (a & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT) o |= VK_ACCESS_SHADER_WRITE_BIT;
    return o;
}

void vkc_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    VkMemoryBarrier mb[8];
    VkBufferMemoryBarrier bb[8];
    VkImageMemoryBarrier ib[32];
    uint32_t nm = 0, nb = 0, ni = 0;
    VkPipelineStageFlags src = 0, dst = 0;
    for (uint32_t i = 0; i < di->memoryBarrierCount && nm < 8; i++) {
        const VkMemoryBarrier2 *b = &di->pMemoryBarriers[i];
        src |= stage1(b->srcStageMask, true), dst |= stage1(b->dstStageMask, false);
        mb[nm++] = (VkMemoryBarrier){VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, access1(b->srcAccessMask), access1(b->dstAccessMask)};
    }
    for (uint32_t i = 0; i < di->bufferMemoryBarrierCount && nb < 8; i++) {
        const VkBufferMemoryBarrier2 *b = &di->pBufferMemoryBarriers[i];
        src |= stage1(b->srcStageMask, true), dst |= stage1(b->dstStageMask, false);
        bb[nb++] = (VkBufferMemoryBarrier){VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL, access1(b->srcAccessMask), access1(b->dstAccessMask),
                                           b->srcQueueFamilyIndex, b->dstQueueFamilyIndex, b->buffer, b->offset, b->size};
    }
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount; i++) {
        const VkImageMemoryBarrier2 *b = &di->pImageMemoryBarriers[i];
        VkPipelineStageFlags s = stage1(b->srcStageMask, true), d = stage1(b->dstStageMask, false);
        if (ni == 32) {  // (never so many: the rest in a call of its own)
            vkCmdPipelineBarrier(cb, src, dst, di->dependencyFlags, 0, NULL, 0, NULL, ni, ib);
            ni = 0;
        }
        src |= s, dst |= d;
        ib[ni++] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, access1(b->srcAccessMask), access1(b->dstAccessMask),
                                          b->oldLayout, b->newLayout, b->srcQueueFamilyIndex, b->dstQueueFamilyIndex, b->image,
                                          b->subresourceRange};
    }
    if (nm || nb || ni) vkCmdPipelineBarrier(cb, src, dst, di->dependencyFlags, nm, mb, nb, bb, ni, ib);
}

void vkc_CmdWriteTimestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 stage, VkQueryPool pool, uint32_t query) {
    vkCmdWriteTimestamp(cb, stage ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, query);
}

// ================================================================== submissions
// Numbered as the timeline semaphore counts them. Without one: a fence each, in a ring. A fence's signal comes after
// everything submitted before it, so one that has signaled answers for the ones before it too.
#define NFENCE 64  // (at most SUBS submissions run at a time: exec.c)
static struct { VkFence f; uint64_t seq; int waiters; } fence[NFENCE];
static uint64_t f_done, f_sub;  // the last known finished, the last submitted
static pthread_mutex_t f_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t f_cond = PTHREAD_COND_INITIALIZER;

static VkResult fence_wait(uint64_t seq, uint64_t timeout) {
    uint64_t end = plat_now_ns() + timeout;
    VkResult r = VK_SUCCESS;
    pthread_mutex_lock(&f_lock);
    while (f_done < seq && r == VK_SUCCESS) {
        uint64_t now = plat_now_ns(), left = end > now ? end - now : 0;
        if (seq > f_sub) {  // (not submitted yet: another thread will)
            if (!left) { r = VK_TIMEOUT; break; }
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t nap = left < 100000000ull ? left : 100000000ull, ns = (uint64_t)ts.tv_nsec + nap;
            ts.tv_sec += (time_t)(ns / 1000000000ull), ts.tv_nsec = (long)(ns % 1000000000ull);
            pthread_cond_timedwait(&f_cond, &f_lock, &ts);
            continue;
        }
        int i = (int)(seq % NFENCE);
        fence[i].waiters++;
        pthread_mutex_unlock(&f_lock);
        r = vkWaitForFences(g_vk.dev, 1, &fence[i].f, VK_TRUE, left);
        pthread_mutex_lock(&f_lock);
        fence[i].waiters--;
        if (r == VK_SUCCESS && f_done < seq) f_done = seq;
        pthread_cond_broadcast(&f_cond);
    }
    pthread_mutex_unlock(&f_lock);
    return r;
}

VkResult vkc_GetSemaphoreCounterValue(VkDevice dev, VkSemaphore s, uint64_t *v) {
    if (g_vkc.timeline) return fn.counter(dev, s, v);
    VkResult r = VK_SUCCESS;
    pthread_mutex_lock(&f_lock);
    while (f_done < f_sub) {
        r = vkGetFenceStatus(dev, fence[(f_done + 1) % NFENCE].f);
        if (r != VK_SUCCESS) break;
        f_done++;
    }
    *v = f_done;
    pthread_mutex_unlock(&f_lock);
    return r == VK_NOT_READY ? VK_SUCCESS : r;
}

VkResult vkc_WaitSemaphores(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout) {
    return g_vkc.timeline ? fn.wait(dev, wi, timeout) : fence_wait(wi->pValues[0], timeout);
}

VkResult vkc_QueueSubmit2(VkQueue q, const VkSubmitInfo2 *si) {
    VkCommandBuffer cbs[8];
    VkSemaphore wait[4], sig[4];
    VkPipelineStageFlags at[4];
    uint64_t wv[4] = {0}, sv[4] = {0}, seq = 0;
    uint32_t nc = 0, nw = 0, ns = 0;
    for (uint32_t i = 0; i < si->commandBufferInfoCount && nc < 8; i++) cbs[nc++] = si->pCommandBufferInfos[i].commandBuffer;
    for (uint32_t i = 0; i < si->waitSemaphoreInfoCount && nw < 4; i++) {
        wait[nw] = si->pWaitSemaphoreInfos[i].semaphore;
        wv[nw] = si->pWaitSemaphoreInfos[i].value;
        at[nw++] = stage1(si->pWaitSemaphoreInfos[i].stageMask, false);
    }
    for (uint32_t i = 0; i < si->signalSemaphoreInfoCount && ns < 4; i++) {
        const VkSemaphoreSubmitInfo *s = &si->pSignalSemaphoreInfos[i];
        if (s->semaphore == g_vk.timeline && s->value) {  // (the submission's number)
            seq = s->value;
            if (!g_vkc.timeline) continue;
        }
        sig[ns] = s->semaphore, sv[ns++] = s->value;
    }
    VkTimelineSemaphoreSubmitInfo tl = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = nw,
                                        .pWaitSemaphoreValues = wv, .signalSemaphoreValueCount = ns, .pSignalSemaphoreValues = sv};
    VkSubmitInfo s1 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = g_vkc.timeline ? &tl : NULL, .waitSemaphoreCount = nw,
                       .pWaitSemaphores = wait, .pWaitDstStageMask = at, .commandBufferCount = nc, .pCommandBuffers = cbs,
                       .signalSemaphoreCount = ns, .pSignalSemaphores = sig};
    if (g_vkc.timeline || !seq) return vkQueueSubmit(q, 1, &s1, VK_NULL_HANDLE);
    int i = (int)(seq % NFENCE);
    if (fence[i].f) {
        VkResult r = fence_wait(fence[i].seq, 10ull * 1000000000ull);
        if (r != VK_SUCCESS) return r;
        pthread_mutex_lock(&f_lock);
        while (fence[i].waiters) pthread_cond_wait(&f_cond, &f_lock);  // (a thread just coming back from it)
        r = vkResetFences(g_vk.dev, 1, &fence[i].f);
        pthread_mutex_unlock(&f_lock);
        if (r != VK_SUCCESS) return r;
    } else {
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkResult r = vkCreateFence(g_vk.dev, &fi, NULL, &fence[i].f);
        if (r != VK_SUCCESS) return r;
    }
    VkResult r = vkQueueSubmit(q, 1, &s1, fence[i].f);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&f_lock);
    fence[i].seq = f_sub = seq;
    pthread_cond_broadcast(&f_cond);
    pthread_mutex_unlock(&f_lock);
    return VK_SUCCESS;
}

// ================================================================== render passes, framebuffers
typedef struct {
    VkFormat color[8], ds;
    uint8_t ncolor, samples;
    uint8_t load[8], store[8], dload, dstore, sload, sstore;  // (0 in the one pipelines are made with: they don't care)
    uint32_t layout[9];
} PassKey;
static struct { PassKey k; VkRenderPass rp; } *pass_tab;
static int npass, cap_pass;
static pthread_mutex_t pass_lock = PTHREAD_MUTEX_INITIALIZER;  // (pipelines are built on several threads)

static VkRenderPass pass_get(const PassKey *k) {
    pthread_mutex_lock(&pass_lock);
    for (int i = 0; i < npass; i++)
        if (!memcmp(&pass_tab[i].k, k, sizeof *k)) {
            VkRenderPass rp = pass_tab[i].rp;
            pthread_mutex_unlock(&pass_lock);
            return rp;
        }
    VkAttachmentDescription a[9];
    VkAttachmentReference cr[8], dr = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_GENERAL};
    uint32_t n = 0;
    for (int i = 0; i < k->ncolor; i++) {
        cr[i] = (VkAttachmentReference){VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_GENERAL};
        if (!k->color[i]) continue;
        VkImageLayout l = (VkImageLayout)k->layout[i];
        cr[i] = (VkAttachmentReference){n, l};
        a[n++] = (VkAttachmentDescription){.format = k->color[i], .samples = (VkSampleCountFlagBits)k->samples,
                                           .loadOp = (VkAttachmentLoadOp)k->load[i], .storeOp = (VkAttachmentStoreOp)k->store[i],
                                           .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                           .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = l, .finalLayout = l};
    }
    if (k->ds) {
        VkImageLayout l = (VkImageLayout)k->layout[8];
        dr = (VkAttachmentReference){n, l};
        a[n++] = (VkAttachmentDescription){.format = k->ds, .samples = (VkSampleCountFlagBits)k->samples,
                                           .loadOp = (VkAttachmentLoadOp)k->dload, .storeOp = (VkAttachmentStoreOp)k->dstore,
                                           .stencilLoadOp = (VkAttachmentLoadOp)k->sload,
                                           .stencilStoreOp = (VkAttachmentStoreOp)k->sstore, .initialLayout = l, .finalLayout = l};
    }
    VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = k->ncolor,
                               .pColorAttachments = cr, .pDepthStencilAttachment = &dr};
    // (what comes before and after a pass is kept apart by the renderer's own barriers: vk.h)
    VkRenderPassCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = n, .pAttachments = a,
                                 .subpassCount = 1, .pSubpasses = &sp};
    VkRenderPass rp = VK_NULL_HANDLE;
    VK_CHECK(vkCreateRenderPass(g_vk.dev, &ci, NULL, &rp));
    if (npass == cap_pass) pass_tab = realloc(pass_tab, (size_t)(cap_pass = cap_pass ? cap_pass * 2 : 64) * sizeof *pass_tab);
    pass_tab[npass].k = *k;
    pass_tab[npass++].rp = rp;
    pthread_mutex_unlock(&pass_lock);
    return rp;
}

static VkRenderPass pass_for_pipeline(const VkFormat *color, uint32_t n, VkFormat depth, VkFormat stencil, uint32_t samples) {
    PassKey k;
    memset(&k, 0, sizeof k);
    k.ncolor = (uint8_t)n, k.samples = (uint8_t)(samples ? samples : 1), k.ds = depth ? depth : stencil;
    for (uint32_t i = 0; i < n && i < 8; i++) k.color[i] = color[i];
    for (int i = 0; i < 9; i++) k.layout[i] = VK_IMAGE_LAYOUT_GENERAL;
    return pass_get(&k);
}
VkRenderPass vkc_render_pass(VkFormat color) { return pass_for_pipeline(&color, 1, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, 1); }

static struct { VkFormat color[8], ds; uint32_t n, samples; } next_pass;  // (render thread)
void vkc_pass_formats(const VkFormat *color, uint32_t n, VkFormat depth, VkFormat stencil, uint32_t samples) {
    if (!g_vkc.legacy) return;
    memset(&next_pass, 0, sizeof next_pass);
    for (uint32_t i = 0; i < n && i < 8; i++) next_pass.color[i] = color[i];
    next_pass.n = n, next_pass.ds = depth ? depth : stencil, next_pass.samples = samples ? samples : 1;
}

typedef struct { VkRenderPass rp; VkImageView v[9]; uint32_t n, w, h, layers; } FbKey;
static struct { FbKey k; VkFramebuffer fb; uint64_t hash; } *fb_tab;
static int nfb, cap_fb;

static uint64_t hash_of(const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

static VkFramebuffer fb_get(const FbKey *k) {
    uint64_t h = hash_of(k, sizeof *k);
    for (int i = 0; i < nfb; i++) if (fb_tab[i].hash == h && !memcmp(&fb_tab[i].k, k, sizeof *k)) return fb_tab[i].fb;
    VkFramebufferCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = k->rp, .attachmentCount = k->n,
                                  .pAttachments = k->v, .width = k->w, .height = k->h, .layers = k->layers};
    VkFramebuffer fb;
    VK_CHECK(vkCreateFramebuffer(g_vk.dev, &ci, NULL, &fb));
    if (nfb == cap_fb) fb_tab = realloc(fb_tab, (size_t)(cap_fb = cap_fb ? cap_fb * 2 : 128) * sizeof *fb_tab);
    fb_tab[nfb].k = *k, fb_tab[nfb].hash = h, fb_tab[nfb++].fb = fb;
    return fb;
}

void vkc_DestroyImageView(VkDevice dev, VkImageView v) {  // (called once the GPU is done with the view)
    for (int i = 0; v && i < nfb;) {
        bool has = false;
        for (uint32_t j = 0; j < fb_tab[i].k.n; j++) has |= fb_tab[i].k.v[j] == v;
        if (!has) { i++; continue; }
        vkDestroyFramebuffer(dev, fb_tab[i].fb, NULL);
        fb_tab[i] = fb_tab[--nfb];
    }
    vkDestroyImageView(dev, v, NULL);
}

void vkc_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    PassKey k;
    FbKey f;
    memset(&k, 0, sizeof k);
    memset(&f, 0, sizeof f);
    VkClearValue cv[9];
    memset(cv, 0, sizeof cv);
    k.ncolor = (uint8_t)ri->colorAttachmentCount, k.samples = (uint8_t)next_pass.samples;
    for (int i = 0; i < 9; i++) k.layout[i] = VK_IMAGE_LAYOUT_GENERAL;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) {
        const VkRenderingAttachmentInfo *a = &ri->pColorAttachments[i];
        if (!a->imageView) continue;
        k.color[i] = next_pass.color[i], k.load[i] = (uint8_t)a->loadOp, k.store[i] = (uint8_t)a->storeOp, k.layout[i] = a->imageLayout;
        cv[f.n] = a->clearValue;
        f.v[f.n++] = a->imageView;
    }
    const VkRenderingAttachmentInfo *d = ri->pDepthAttachment, *s = ri->pStencilAttachment;
    if (d && !d->imageView) d = NULL;
    if (s && !s->imageView) s = NULL;
    if (d || s) {
        const VkRenderingAttachmentInfo *a = d ? d : s;
        k.ds = next_pass.ds, k.layout[8] = a->imageLayout;
        k.dload = (uint8_t)(d ? d->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD), k.dstore = (uint8_t)(d ? d->storeOp : VK_ATTACHMENT_STORE_OP_STORE);
        k.sload = (uint8_t)(s ? s->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD), k.sstore = (uint8_t)(s ? s->storeOp : VK_ATTACHMENT_STORE_OP_STORE);
        if (d) cv[f.n].depthStencil.depth = d->clearValue.depthStencil.depth;
        if (s) cv[f.n].depthStencil.stencil = s->clearValue.depthStencil.stencil;
        f.v[f.n++] = a->imageView;
    }
    f.rp = pass_get(&k);
    f.w = ri->renderArea.offset.x + ri->renderArea.extent.width, f.h = ri->renderArea.offset.y + ri->renderArea.extent.height;
    f.layers = ri->layerCount ? ri->layerCount : 1;
    VkRenderPassBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = f.rp, .framebuffer = fb_get(&f),
                                .renderArea = ri->renderArea, .clearValueCount = f.n, .pClearValues = cv};
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
}

// ================================================================== pipelines
// A graphics pipeline here is a recipe: its create info, copied, and the pipelines made of it so far, one for each
// combination of the state that isn't dynamic on this driver. Which ones a pipeline came to need is written down
// (cache/variants.txt), and the pre-load of a later start builds them all.
typedef struct { uint64_t key; VkPipeline p; } Variant;
typedef struct {
    VkGraphicsPipelineCreateInfo ci;
    uint32_t emu;  // the VKC_ states (and the stencil operations: bit VKC_NSTATE) that come from the pipeline here
    uint64_t id;
    VkPipelineCache cache;
    Variant *var;
    int nvar, cap;
    void *mem;
} Recipe;

static __thread uint64_t note_id;
static __thread bool note_all;
void vkc_pipeline_note(uint64_t id, bool all) { note_id = id, note_all = all; }

typedef struct { uint32_t v[VKC_NSTATE]; uint32_t ops[2]; } State;

// fields of a key: cull 2, front 1, topology 4, depth test / write 2, depth op 3, stencil 1, its operations 24, bias, restart,
// discard 3. A state that means nothing beside the others is 0, and what the driver takes as dynamic state is too.
static uint64_t key_of(const Recipe *r, const State *s) {
    uint32_t e = r->emu;
    const uint32_t *v = s->v;
    uint64_t k = 0;
    if (e & 1u << VKC_CULL) k |= v[VKC_CULL] & 3;
    if (e & 1u << VKC_FRONT) k |= (uint64_t)(v[VKC_FRONT] & 1) << 2;
    if (e & 1u << VKC_TOPO) k |= (uint64_t)(v[VKC_TOPO] & 15) << 3;
    if ((e & 1u << VKC_DT) && v[VKC_DT]) k |= 1ull << 7 | (uint64_t)(v[VKC_DW] & 1) << 8 | (uint64_t)(v[VKC_DOP] & 7) << 9;
    if ((e & 1u << VKC_STEN) && v[VKC_STEN]) k |= 1ull << 12 | (uint64_t)(s->ops[0] & 0xFFF) << 13 | (uint64_t)(s->ops[1] & 0xFFF) << 25;
    if (e & 1u << VKC_DBE) k |= (uint64_t)(v[VKC_DBE] & 1) << 37;
    if (e & 1u << VKC_PRE) k |= (uint64_t)(v[VKC_PRE] & 1) << 38;
    if (e & 1u << VKC_RD) k |= (uint64_t)(v[VKC_RD] & 1) << 39;
    return k;
}

static VkResult variant_build(Recipe *r, uint64_t k, VkPipeline *out) {
    VkGraphicsPipelineCreateInfo ci = r->ci;
    VkPipelineInputAssemblyStateCreateInfo ia = *ci.pInputAssemblyState;
    VkPipelineRasterizationStateCreateInfo rs = *ci.pRasterizationState;
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (ci.pDepthStencilState) ds = *ci.pDepthStencilState;
    uint32_t e = r->emu;
    if (e & 1u << VKC_CULL) rs.cullMode = (VkCullModeFlags)(k & 3);
    if (e & 1u << VKC_FRONT) rs.frontFace = (VkFrontFace)(k >> 2 & 1);
    if (e & 1u << VKC_TOPO) ia.topology = (VkPrimitiveTopology)(k >> 3 & 15);
    if (e & 1u << VKC_DT) {
        ds.depthTestEnable = (VkBool32)(k >> 7 & 1), ds.depthWriteEnable = (VkBool32)(k >> 8 & 1);
        ds.depthCompareOp = k >> 7 & 1 ? (VkCompareOp)(k >> 9 & 7) : VK_COMPARE_OP_ALWAYS;
    }
    if (e & 1u << VKC_STEN) {
        ds.stencilTestEnable = (VkBool32)(k >> 12 & 1);
        for (int f = 0; f < 2; f++) {
            uint32_t o = (uint32_t)(k >> (f ? 25 : 13)) & 0xFFF;
            VkStencilOpState so = {(VkStencilOp)(o & 7), (VkStencilOp)(o >> 3 & 7), (VkStencilOp)(o >> 6 & 7), (VkCompareOp)(o >> 9 & 7),
                                   0xFF, 0xFF, 0};
            if (f) ds.back = so;
            else ds.front = so;
        }
    }
    if (e & 1u << VKC_DBE) rs.depthBiasEnable = (VkBool32)(k >> 37 & 1);
    if (e & 1u << VKC_PRE) ia.primitiveRestartEnable = (VkBool32)(k >> 38 & 1);
    if (e & 1u << VKC_RD) rs.rasterizerDiscardEnable = (VkBool32)(k >> 39 & 1);
    ci.pInputAssemblyState = &ia, ci.pRasterizationState = &rs, ci.pDepthStencilState = &ds;
    return vkCreateGraphicsPipelines(g_vk.dev, r->cache, 1, &ci, NULL, out);
}

static void variant_add(Recipe *r, uint64_t k, VkPipeline p) {
    if (r->nvar == r->cap) r->var = realloc(r->var, (size_t)(r->cap = r->cap ? r->cap * 2 : 2) * sizeof *r->var);
    r->var[r->nvar++] = (Variant){k, p};
}

// ---- the combinations seen: cache/variants.txt, "<pipeline> <key>" a line; how much of the state is in the key goes by
// the driver, so the file says which kind it is
#define SEEN_PATH "cache/variants.txt"
typedef struct { uint64_t id, key; } Seen;
static Seen *seen;  // open addressing by id and key
static uint32_t seen_n, seen_cap;
static FILE *seen_f;
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t seen_slot(uint64_t id, int nth) { return (uint32_t)((id * 0x9E3779B97F4A7C15ull >> 32) + (uint32_t)nth) & (seen_cap - 1); }
static bool seen_put(uint64_t id, uint64_t key) {  // (the lock held) false: there already
    if ((seen_n + 1) * 2 > seen_cap) {
        Seen *old = seen;
        uint32_t oc = seen_cap;
        seen_cap = oc ? oc * 2 : 8192;
        seen = calloc(seen_cap, sizeof *seen);
        for (uint32_t i = 0; i < oc; i++) {
            if (!old[i].id) continue;
            int n = 0;
            while (seen[seen_slot(old[i].id, n)].id) n++;
            seen[seen_slot(old[i].id, n)] = old[i];
        }
        free(old);
    }
    int n = 0;
    for (Seen *s; (s = &seen[seen_slot(id, n)])->id; n++) if (s->id == id && s->key == key) return false;
    seen[seen_slot(id, n)] = (Seen){id, key};
    seen_n++;
    return true;
}
static void seen_open(void) {  // (the lock held)
    static bool opened;
    if (opened) return;
    opened = true;
    char want[32], line[96];
    snprintf(want, sizeof want, "variants %d\n", g_vkc.eds ? 2 : 1);
    FILE *f = fopen(SEEN_PATH, "r");
    bool ok = f && fgets(line, sizeof line, f) && !strcmp(line, want);
    unsigned long long id, key;
    while (ok && fgets(line, sizeof line, f))
        if (sscanf(line, "%llx %llx", &id, &key) == 2 && id) seen_put(id, key);
    if (f) fclose(f);
    mkdir("cache", 0755);
    seen_f = fopen(SEEN_PATH, ok ? "a" : "w");
    if (seen_f && !ok) fputs(want, seen_f), fflush(seen_f);
    if (seen_n) LOG("[shader] pipeline variants known from earlier sessions: %u\n", seen_n);
}
static void seen_note(uint64_t id, uint64_t key) {
    if (!id) return;
    pthread_mutex_lock(&seen_lock);
    seen_open();
    if (seen_put(id, key) && seen_f) fprintf(seen_f, "%llx %llx\n", (unsigned long long)id, (unsigned long long)key), fflush(seen_f);
    pthread_mutex_unlock(&seen_lock);
}
static int seen_list(uint64_t id, uint64_t *key, int max) {
    int n = 0;
    if (!id) return 0;
    pthread_mutex_lock(&seen_lock);
    seen_open();
    for (int i = 0; seen_cap && seen[seen_slot(id, i)].id && n < max; i++)
        if (seen[seen_slot(id, i)].id == id) key[n++] = seen[seen_slot(id, i)].key;
    pthread_mutex_unlock(&seen_lock);
    return n;
}

static void *put(uint8_t **at, const void *p, size_t n) {
    void *o = *at;
    if (!n) return NULL;
    memcpy(o, p, n);
    *at += (n + 15) & ~(size_t)15;
    return o;
}

VkResult vkc_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, VkPipeline *out) {
    (void)dev;
    Recipe *r = calloc(1, sizeof *r);
    const VkPipelineRenderingCreateInfo *ri = NULL;
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) ri = (const void *)p;
    // the state this pipeline leaves open: what Vulkan 1.0 has as dynamic state stays (and what the extension adds)
    VkDynamicState dyn[32];
    uint32_t nd = 0;
    for (uint32_t i = 0; ci->pDynamicState && i < ci->pDynamicState->dynamicStateCount; i++) {
        VkDynamicState s = ci->pDynamicState->pDynamicStates[i];
        int w = s == VK_DYNAMIC_STATE_CULL_MODE ? VKC_CULL : s == VK_DYNAMIC_STATE_FRONT_FACE ? VKC_FRONT :
                s == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY ? VKC_TOPO : s == VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE ? VKC_DT :
                s == VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE ? VKC_DW : s == VK_DYNAMIC_STATE_DEPTH_COMPARE_OP ? VKC_DOP :
                s == VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE ? VKC_STEN : s == VK_DYNAMIC_STATE_STENCIL_OP ? VKC_NSTATE :
                s == VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE ? VKC_DBE : s == VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE ? VKC_PRE :
                s == VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE ? VKC_RD : -1;
        bool second = w == VKC_DBE || w == VKC_PRE || w == VKC_RD;  // (VK_EXT_extended_dynamic_state2's: not asked for)
        if (w < 0 || (g_vkc.eds && !second)) dyn[nd++] = s;
        else r->emu |= 1u << w;
    }
    size_t size = 4096 + ci->stageCount * sizeof *ci->pStages +
                  ci->pVertexInputState->vertexBindingDescriptionCount * sizeof(VkVertexInputBindingDescription) +
                  ci->pVertexInputState->vertexAttributeDescriptionCount * sizeof(VkVertexInputAttributeDescription) +
                  ci->pColorBlendState->attachmentCount * sizeof(VkPipelineColorBlendAttachmentState);
    uint8_t *at = r->mem = calloc(1, size);
    r->ci = *ci;
    r->ci.pNext = NULL;
    r->ci.pStages = put(&at, ci->pStages, ci->stageCount * sizeof *ci->pStages);  // (their names are literals)
    VkPipelineVertexInputStateCreateInfo vi = *ci->pVertexInputState;
    vi.pVertexBindingDescriptions = put(&at, vi.pVertexBindingDescriptions, vi.vertexBindingDescriptionCount * sizeof *vi.pVertexBindingDescriptions);
    vi.pVertexAttributeDescriptions = put(&at, vi.pVertexAttributeDescriptions, vi.vertexAttributeDescriptionCount * sizeof *vi.pVertexAttributeDescriptions);
    if (vi.pNext) {  // (only ever the instance divisors: exec.c)
        VkPipelineVertexInputDivisorStateCreateInfoEXT dv = *(const VkPipelineVertexInputDivisorStateCreateInfoEXT *)vi.pNext;
        dv.pVertexBindingDivisors = put(&at, dv.pVertexBindingDivisors, dv.vertexBindingDivisorCount * sizeof *dv.pVertexBindingDivisors);
        vi.pNext = put(&at, &dv, sizeof dv);
    }
    r->ci.pVertexInputState = put(&at, &vi, sizeof vi);
    r->ci.pInputAssemblyState = put(&at, ci->pInputAssemblyState, sizeof *ci->pInputAssemblyState);
    r->ci.pViewportState = put(&at, ci->pViewportState, sizeof *ci->pViewportState);
    r->ci.pRasterizationState = put(&at, ci->pRasterizationState, sizeof *ci->pRasterizationState);
    r->ci.pMultisampleState = put(&at, ci->pMultisampleState, sizeof *ci->pMultisampleState);
    if (ci->pDepthStencilState) r->ci.pDepthStencilState = put(&at, ci->pDepthStencilState, sizeof *ci->pDepthStencilState);
    VkPipelineColorBlendStateCreateInfo bl = *ci->pColorBlendState;
    bl.pAttachments = put(&at, bl.pAttachments, bl.attachmentCount * sizeof *bl.pAttachments);
    r->ci.pColorBlendState = put(&at, &bl, sizeof bl);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = nd,
                                           .pDynamicStates = put(&at, dyn, nd * sizeof *dyn)};
    r->ci.pDynamicState = put(&at, &dy, sizeof dy);
    r->ci.renderPass = ri ? pass_for_pipeline(ri->pColorAttachmentFormats, ri->colorAttachmentCount, ri->depthAttachmentFormat,
                                              ri->stencilAttachmentFormat, ci->pMultisampleState->rasterizationSamples) : VK_NULL_HANDLE;
    r->cache = cache;
    r->id = note_id;
    bool all = note_all;
    note_id = 0, note_all = false;
    // one now: what the driver makes of the shaders shows here, off the render thread. The combinations it was drawn with
    // before; never drawn, the likeliest one.
    uint64_t key[16];
    int n = r->emu ? seen_list(r->id, key, 16) : 0;
    if (!n) {
        State s = {{0}, {0}};
        bool blend = false;
        for (uint32_t i = 0; i < bl.attachmentCount; i++) blend |= bl.pAttachments[i].blendEnable;
        s.v[VKC_TOPO] = ci->pInputAssemblyState->topology;
        s.v[VKC_CULL] = blend || !ri || !ri->depthAttachmentFormat ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
        s.v[VKC_DT] = ri && ri->depthAttachmentFormat, s.v[VKC_DW] = !blend, s.v[VKC_DOP] = VK_COMPARE_OP_LESS_OR_EQUAL;
        s.v[VKC_FRONT] = VK_FRONT_FACE_CLOCKWISE;
        key[n++] = key_of(r, &s);
    }
    if (!all) n = 1;
    VkResult res = VK_SUCCESS;
    for (int i = 0; i < n; i++) {
        VkPipeline p = VK_NULL_HANDLE;
        res = variant_build(r, key[i], &p);
        if (res != VK_SUCCESS) break;
        variant_add(r, key[i], p);
    }
    if (!r->nvar) { free(r->var); free(r->mem); free(r); return res; }
    *out = (VkPipeline)(uintptr_t)r;
    return VK_SUCCESS;
}

void vkc_pipeline_destroy(VkPipeline p) {
    if (!p) return;
    if (!g_vkc.legacy) { vkDestroyPipeline(g_vk.dev, p, NULL); return; }
    Recipe *r = (Recipe *)(uintptr_t)p;
    for (int i = 0; i < r->nvar; i++) vkDestroyPipeline(g_vk.dev, r->var[i].p, NULL);
    free(r->var), free(r->mem), free(r);
}

// ---- recording (render thread, one command buffer at a time)
static struct { Recipe *r; VkPipeline bound; bool dirty; State s; } rec;

void vkc_CmdBindPipeline(VkCommandBuffer cb, VkPipeline p) {
    (void)cb;
    rec.r = (Recipe *)(uintptr_t)p, rec.bound = VK_NULL_HANDLE, rec.dirty = true;  // (bound for real by the draw)
}

void vkc_state(VkCommandBuffer cb, int what, uint32_t v) {
    if (g_vkc.eds) {
        switch (what) {
        case VKC_CULL: fn.cull(cb, v); return;
        case VKC_FRONT: fn.front(cb, (VkFrontFace)v); return;
        case VKC_TOPO: fn.topo(cb, (VkPrimitiveTopology)v); return;
        case VKC_DT: fn.dt(cb, v); return;
        case VKC_DW: fn.dw(cb, v); return;
        case VKC_DOP: fn.dop(cb, (VkCompareOp)v); return;
        case VKC_STEN: fn.sten(cb, v); return;
        default: break;
        }
    }
    if (rec.s.v[what] != v) rec.s.v[what] = v, rec.dirty = true;
}

void vkc_stencil_op(VkCommandBuffer cb, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass, VkStencilOp dfail, VkCompareOp cmp) {
    if (g_vkc.eds) { fn.sop(cb, face, fail, pass, dfail, cmp); return; }
    uint32_t o = (uint32_t)fail | (uint32_t)pass << 3 | (uint32_t)dfail << 6 | (uint32_t)cmp << 9;
    for (int f = 0; f < 2; f++)
        if ((face & (f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT)) && rec.s.ops[f] != o) rec.s.ops[f] = o, rec.dirty = true;
}

bool vkc_draw_ready(VkCommandBuffer cb) {
    if (!rec.dirty) return rec.bound != VK_NULL_HANDLE;
    rec.dirty = false;
    Recipe *r = rec.r;
    if (!r) return false;
    uint64_t k = key_of(r, &rec.s);
    VkPipeline p = VK_NULL_HANDLE;
    for (int i = 0; i < r->nvar && !p; i++) if (r->var[i].key == k) p = r->var[i].p;
    if (!p) {
        // made here and now (a draw left out would pop in): its shaders are in the pipeline cache already
        static int n;
        static uint64_t all, worst;
        uint64_t t0 = plat_now_ns();
        VkResult res = variant_build(r, k, &p);
        uint64_t took = plat_now_ns() - t0;
        extern __thread uint64_t g_blocked_ns, g_blocked_build_ns;
        g_blocked_ns += took, g_blocked_build_ns += took;
        if (res != VK_SUCCESS) {
            static int nlog;
            if (nlog++ < 10) LOG("[vk] pipeline variant %llx of %016llx failed: %d\n", (unsigned long long)k, (unsigned long long)r->id, res);
            rec.bound = VK_NULL_HANDLE;
            return false;
        }
        variant_add(r, k, p);
        all += took;
        if (took > worst) worst = took;
        if (++n == 1 || n % 200 == 0)
            LOG("[shader] pipeline variants made while drawing: %d (%.1f ms each, the slowest %.1f ms)\n", n, all / 1e6 / n, worst / 1e6);
    }
    seen_note(r->id, k);
    if (p != rec.bound) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p), rec.bound = p;
    return true;
}
