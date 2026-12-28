// Graphics drivers with Vulkan 1.1 or 1.2 (discussion #43; issues #42 #63: phones whose maker never brought a newer one).
// The renderer is written for Vulkan 1.3. On such a driver every call goes straight through; on an older one
// (g_vkc.legacy) the calls below, which it doesn't have, are done the way Vulkan 1.1 does them (vk_compat.c):
// - dynamic rendering: render passes and framebuffers;
// - synchronization2: the first version's barriers, submissions and timestamps;
// - timeline semaphores, where the driver doesn't offer them: a fence for each submission;
// - the state Vulkan 1.3 can change between draws (culling, depth test, topology, ...), where VK_EXT_extended_dynamic_state
//   doesn't cover it: a pipeline of its own for each combination a draw comes with.
// Included at the end of vk.h, and only from there. vk_compat.c defines VKC_IMPL: the real calls.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool legacy;     // the driver has no Vulkan 1.3: this file's ways
    bool eds;        // (legacy) VK_EXT_extended_dynamic_state is on: most of the state stays dynamic
    bool timeline;   // (legacy) timeline semaphores: Vulkan 1.2's or VK_KHR_timeline_semaphore's; else fences
    bool demote;     // (legacy) VK_EXT_shader_demote_to_helper_invocation; else a discard is a discard
    uint32_t api;    // the Vulkan version the device is used as: VK_API_VERSION_1_3, _1_2 or _1_1
} VkCompat;
extern VkCompat g_vkc;

// ---- choosing and making the device (device.c)
uint32_t vkc_instance_api(void);          // the version the instance asks for (LARECOMP_VK11: an older one)
uint32_t vkc_device_api(uint32_t have);   // the version a device offering `have` is used as; 0: too old
void vkc_use(const VkPhysicalDeviceProperties *p);  // the chosen device's
void vkc_extensions(const VkExtensionProperties *offered, uint32_t n, const char **ext, uint32_t *n_ext, uint32_t max);
// vkGetPhysicalDeviceFeatures2 for have -> have11 -> have12 -> ... -> have13, filled on an older driver from the
// structures it knows
void vkc_get_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *have, VkPhysicalDeviceVulkan11Features *have11,
                      VkPhysicalDeviceVulkan12Features *have12, VkPhysicalDeviceVulkan13Features *have13);
// what vkCreateDevice gets in place of f11 (-> f12 -> f13 -> the rest)
void *vkc_feature_chain(VkPhysicalDeviceVulkan11Features *f11, VkPhysicalDeviceVulkan12Features *f12,
                        VkPhysicalDeviceVulkan13Features *f13);
VkSemaphore vkc_timeline_create(VkDevice dev);  // (VK_NULL_HANDLE: fences)

// ---- (legacy) what Vulkan 1.3's calls don't say
void vkc_pass_formats(const VkFormat *color, uint32_t n, VkFormat depth, VkFormat stencil, uint32_t samples);  // of the pass
                                                          // the next vkCmdBeginRendering begins
void vkc_pipeline_note(uint64_t id, bool all);  // (this thread) the next pipeline's lasting name (0 none), and whether the
                                                // variants it had in earlier sessions are all built now (the pre-load)
void vkc_pipeline_destroy(VkPipeline p);        // a graphics pipeline of vkCreateGraphicsPipelines
VkRenderPass vkc_render_pass(VkFormat color);   // one a pipeline made elsewhere (ImGui's) can be used in

// ---- the calls
VkResult vkc_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, VkPipeline *out);
void vkc_CmdBindPipeline(VkCommandBuffer cb, VkPipeline p);
void vkc_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri);
void vkc_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di);
void vkc_CmdWriteTimestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 stage, VkQueryPool pool, uint32_t query);
VkResult vkc_QueueSubmit2(VkQueue q, const VkSubmitInfo2 *si);
VkResult vkc_GetSemaphoreCounterValue(VkDevice dev, VkSemaphore s, uint64_t *v);
VkResult vkc_WaitSemaphores(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout);
void vkc_DestroyImageView(VkDevice dev, VkImageView v);  // (and the framebuffers made of it)
bool vkc_draw_ready(VkCommandBuffer cb);  // binds the variant for the state set; false: there's none, no draw
enum { VKC_CULL, VKC_FRONT, VKC_TOPO, VKC_DT, VKC_DW, VKC_DOP, VKC_STEN, VKC_DBE, VKC_PRE, VKC_RD, VKC_NSTATE };
void vkc_state(VkCommandBuffer cb, int what, uint32_t v);
void vkc_stencil_op(VkCommandBuffer cb, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass, VkStencilOp dfail, VkCompareOp cmp);

#ifndef VKC_IMPL
#define VKC_OLD __builtin_expect(g_vkc.legacy, 0)

static inline VkResult vkc_i_pipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                       const VkAllocationCallbacks *a, VkPipeline *out) {
    return VKC_OLD ? vkc_CreateGraphicsPipelines(d, c, ci, out) : vkCreateGraphicsPipelines(d, c, n, ci, a, out);
}
static inline void vkc_i_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    if (VKC_OLD && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) vkc_CmdBindPipeline(cb, p);
    else vkCmdBindPipeline(cb, bp, p);
}
static inline void vkc_i_begin(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    if (VKC_OLD) vkc_CmdBeginRendering(cb, ri);
    else vkCmdBeginRendering(cb, ri);
}
static inline void vkc_i_end(VkCommandBuffer cb) {
    if (VKC_OLD) vkCmdEndRenderPass(cb);
    else vkCmdEndRendering(cb);
}
static inline void vkc_i_barrier(VkCommandBuffer cb, const VkDependencyInfo *di) {
    if (VKC_OLD) vkc_CmdPipelineBarrier2(cb, di);
    else vkCmdPipelineBarrier2(cb, di);
}
static inline void vkc_i_timestamp(VkCommandBuffer cb, VkPipelineStageFlags2 s, VkQueryPool p, uint32_t q) {
    if (VKC_OLD) vkc_CmdWriteTimestamp2(cb, s, p, q);
    else vkCmdWriteTimestamp2(cb, s, p, q);
}
static inline VkResult vkc_i_submit(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f) {
    return VKC_OLD ? vkc_QueueSubmit2(q, si) : vkQueueSubmit2(q, n, si, f);
}
static inline VkResult vkc_i_counter(VkDevice d, VkSemaphore s, uint64_t *v) {
    return VKC_OLD ? vkc_GetSemaphoreCounterValue(d, s, v) : vkGetSemaphoreCounterValue(d, s, v);
}
static inline VkResult vkc_i_wait(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t t) {
    return VKC_OLD ? vkc_WaitSemaphores(d, wi, t) : vkWaitSemaphores(d, wi, t);
}
static inline void vkc_i_unview(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    if (VKC_OLD) vkc_DestroyImageView(d, v);
    else vkDestroyImageView(d, v, a);
}
static inline void vkc_i_draw(VkCommandBuffer cb, uint32_t nv, uint32_t ni, uint32_t v0, uint32_t i0) {
    if (VKC_OLD && !vkc_draw_ready(cb)) return;
    vkCmdDraw(cb, nv, ni, v0, i0);
}
static inline void vkc_i_draw_indexed(VkCommandBuffer cb, uint32_t n, uint32_t ni, uint32_t at, int32_t base, uint32_t i0) {
    if (VKC_OLD && !vkc_draw_ready(cb)) return;
    vkCmdDrawIndexed(cb, n, ni, at, base, i0);
}
#define VKC_STATE(name, T, what, real) \
    static inline void name(VkCommandBuffer cb, T v) { if (VKC_OLD) vkc_state(cb, what, (uint32_t)v); else real(cb, v); }
VKC_STATE(vkc_i_cull, VkCullModeFlags, VKC_CULL, vkCmdSetCullMode)
VKC_STATE(vkc_i_front, VkFrontFace, VKC_FRONT, vkCmdSetFrontFace)
VKC_STATE(vkc_i_topo, VkPrimitiveTopology, VKC_TOPO, vkCmdSetPrimitiveTopology)
VKC_STATE(vkc_i_dt, VkBool32, VKC_DT, vkCmdSetDepthTestEnable)
VKC_STATE(vkc_i_dw, VkBool32, VKC_DW, vkCmdSetDepthWriteEnable)
VKC_STATE(vkc_i_dop, VkCompareOp, VKC_DOP, vkCmdSetDepthCompareOp)
VKC_STATE(vkc_i_sten, VkBool32, VKC_STEN, vkCmdSetStencilTestEnable)
VKC_STATE(vkc_i_dbe, VkBool32, VKC_DBE, vkCmdSetDepthBiasEnable)
VKC_STATE(vkc_i_pre, VkBool32, VKC_PRE, vkCmdSetPrimitiveRestartEnable)
VKC_STATE(vkc_i_rd, VkBool32, VKC_RD, vkCmdSetRasterizerDiscardEnable)
#undef VKC_STATE
static inline void vkc_i_sop(VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp a, VkStencilOp b, VkStencilOp c, VkCompareOp d) {
    if (VKC_OLD) vkc_stencil_op(cb, f, a, b, c, d);
    else vkCmdSetStencilOp(cb, f, a, b, c, d);
}

// (function-like: a call is taken, a function's address isn't)
#define vkCreateGraphicsPipelines(d, c, n, ci, a, o) vkc_i_pipelines(d, c, n, ci, a, o)
#define vkCmdBindPipeline(cb, bp, p) vkc_i_bind(cb, bp, p)
#define vkCmdBeginRendering(cb, ri) vkc_i_begin(cb, ri)
#define vkCmdEndRendering(cb) vkc_i_end(cb)
#define vkCmdPipelineBarrier2(cb, di) vkc_i_barrier(cb, di)
#define vkCmdWriteTimestamp2(cb, s, p, q) vkc_i_timestamp(cb, s, p, q)
#define vkQueueSubmit2(q, n, si, f) vkc_i_submit(q, n, si, f)
#define vkGetSemaphoreCounterValue(d, s, v) vkc_i_counter(d, s, v)
#define vkWaitSemaphores(d, wi, t) vkc_i_wait(d, wi, t)
#define vkDestroyImageView(d, v, a) vkc_i_unview(d, v, a)
#define vkCmdDraw(cb, nv, ni, v0, i0) vkc_i_draw(cb, nv, ni, v0, i0)
#define vkCmdDrawIndexed(cb, n, ni, at, base, i0) vkc_i_draw_indexed(cb, n, ni, at, base, i0)
#define vkCmdSetCullMode(cb, v) vkc_i_cull(cb, v)
#define vkCmdSetFrontFace(cb, v) vkc_i_front(cb, v)
#define vkCmdSetPrimitiveTopology(cb, v) vkc_i_topo(cb, v)
#define vkCmdSetDepthTestEnable(cb, v) vkc_i_dt(cb, v)
#define vkCmdSetDepthWriteEnable(cb, v) vkc_i_dw(cb, v)
#define vkCmdSetDepthCompareOp(cb, v) vkc_i_dop(cb, v)
#define vkCmdSetStencilTestEnable(cb, v) vkc_i_sten(cb, v)
#define vkCmdSetStencilOp(cb, f, a, b, c, d) vkc_i_sop(cb, f, a, b, c, d)
#define vkCmdSetDepthBiasEnable(cb, v) vkc_i_dbe(cb, v)
#define vkCmdSetPrimitiveRestartEnable(cb, v) vkc_i_pre(cb, v)
#define vkCmdSetRasterizerDiscardEnable(cb, v) vkc_i_rd(cb, v)
#endif

#ifdef __cplusplus
}
#endif
