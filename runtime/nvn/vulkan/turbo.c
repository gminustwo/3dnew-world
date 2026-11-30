// Video tab "Force maximum GPU clocks" (g_settings.gpu_max_clocks; as Eden's "Force maximum clocks"): a light game on a
// fast graphics card leaves it idle most of each frame, and its driver clocks it down between frames - then a busier
// frame starts slow, and frame times wobble. While this is on, a thread of its own keeps the GPU a little busy all the
// time (a small compute shader, about a third of the time) on a Vulkan device of its own, so nothing it does waits
// for or holds up the game's rendering. It costs power: off by default, and the Steam Deck presets turn it off.
// Not in an online co-op room (runtime/hle/netplay.c netplay_view_locked): it stops when a room opens and starts
// again when it closes - a GPU fault there ends every player's session (the 2026-11-30 report: the driver reset
// mid-course while hosting, with this on).
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "shaders.h"
#include "../maxwell/shader.h"
#include "../../platform.h"
#include "../../settings.h"

static bool turbo_wanted(void) {
    extern bool netplay_view_locked(void);
    return g_settings.gpu_max_clocks && !netplay_view_locked();
}

static atomic_bool g_turbo_running, g_turbo_stop;

static const char k_turbo_src[] =
    "#version 450\n"
    "layout(local_size_x = 64) in;\n"
    "layout(std430, set = 0, binding = 0) buffer B { uint v[]; } b;\n"
    "void main() {\n"
    "  uint i = gl_GlobalInvocationID.x & 16383u, a = b.v[i] + gl_GlobalInvocationID.x;\n"
    "  for (int k = 0; k < 4096; k++) a = a * 1664525u + 1013904223u;\n"
    "  b.v[i] = a;\n"
    "}\n";

static void *turbo_main(void *arg) {
    (void)arg;
    VkPhysicalDevice phys = g_vk.phys;
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, NULL);
    VkQueueFamilyProperties qf[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    int fam = -1;  // (a compute-only family if there is one: it runs beside the game's graphics queue)
    for (uint32_t i = 0; i < nq; i++)
        if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { fam = (int)i; break; }
    for (uint32_t i = 0; i < nq && fam < 0; i++)
        if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) fam = (int)i;
    VkDevice dev = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkCommandPool cp = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    const char *why = NULL;
    if (fam < 0) { why = "no compute queue"; goto out; }
    {
        float prio = 0.0f;
        VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)fam,
                                      .queueCount = 1, .pQueuePriorities = &prio};
        VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
        if (vkCreateDevice(phys, &di, NULL, &dev) != VK_SUCCESS) { dev = VK_NULL_HANDLE; why = "vkCreateDevice failed"; goto out; }
    }
    VkQueue q;
    vkGetDeviceQueue(dev, (uint32_t)fam, 0, &q);
    {   // a 64 KB storage buffer in device memory
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        if (vkCreateBuffer(dev, &bi, NULL, &buf) != VK_SUCCESS) { buf = VK_NULL_HANDLE; why = "buffer"; goto out; }
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, buf, &mr);
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(phys, &mp);
        int type = -1;
        for (uint32_t i = 0; i < mp.memoryTypeCount && type < 0; i++)
            if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = (int)i;
        for (uint32_t i = 0; i < mp.memoryTypeCount && type < 0; i++)
            if (mr.memoryTypeBits & (1u << i)) type = (int)i;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                   .memoryTypeIndex = (uint32_t)type};
        if (type < 0 || vkAllocateMemory(dev, &ai, NULL, &mem) != VK_SUCCESS) { mem = VK_NULL_HANDLE; why = "memory"; goto out; }
        vkBindBufferMemory(dev, buf, mem, 0);
    }
    {
        size_t nw = 0;
        uint32_t *spv = vk_glsl_to_spirv(k_turbo_src, STAGE_COMPUTE, "turbo.comp", &nw);
        if (!spv) { why = "shader"; goto out; }
        VkShaderModuleCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = spv};
        VkResult r = vkCreateShaderModule(dev, &si, NULL, &mod);
        free(spv);
        if (r != VK_SUCCESS) { mod = VK_NULL_HANDLE; why = "shader module"; goto out; }
        VkDescriptorSetLayoutBinding lb = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
                                              .pBindings = &lb};
        vkCreateDescriptorSetLayout(dev, &li, NULL, &dsl);
        VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &dsl};
        vkCreatePipelineLayout(dev, &pli, NULL, &pl);
        VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = "main"},
                                          .layout = pl};
        if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipe) != VK_SUCCESS) { pipe = VK_NULL_HANDLE; why = "pipeline"; goto out; }
    }
    VkDescriptorSet ds;
    {
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
                                         .pPoolSizes = &ps};
        vkCreateDescriptorPool(dev, &pi, NULL, &dp);
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
                                          .descriptorSetCount = 1, .pSetLayouts = &dsl};
        if (vkAllocateDescriptorSets(dev, &ai, &ds) != VK_SUCCESS) { why = "descriptor set"; goto out; }
        VkDescriptorBufferInfo dbi = {buf, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
                                  .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    }
    VkCommandBuffer cb;
    {
        VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = (uint32_t)fam};
        vkCreateCommandPool(dev, &pci, NULL, &cp);
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        vkAllocateCommandBuffers(dev, &ai, &cb);
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cb, &bi);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
        vkCmdDispatch(cb, 256, 1, 1);
        vkEndCommandBuffer(cb);
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vkCreateFence(dev, &fi, NULL, &fence);
    }
    LOG("[gpu] maximum clocks: on (queue family %d)\n", fam);
    {
        uint64_t busy = 0, t0 = plat_now_ns();
        while (!atomic_load(&g_turbo_stop) && turbo_wanted()) {
            uint64_t a = plat_now_ns();
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            if (vkQueueSubmit(q, 1, &si, fence) != VK_SUCCESS) { why = "submit failed"; break; }
            if (vkWaitForFences(dev, 1, &fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) { why = "wait failed"; break; }
            vkResetFences(dev, 1, &fence);
            uint64_t d = plat_now_ns() - a;
            busy += d;
            // (about a third of the time busy: work, then twice as long idle, at least half a millisecond)
            uint64_t idle = d * 2 > 500000 ? d * 2 : 500000;
            plat_sleep_until_ns(plat_now_ns() + (idle > 4000000 ? 4000000 : idle));
            if (plat_now_ns() - t0 > 60000000000ull) {  // (once a minute: how busy it kept the GPU)
                LOG("[gpu] maximum clocks: GPU kept busy %.0f%% of the last minute\n", 100.0 * (double)busy / (double)(plat_now_ns() - t0));
                busy = 0, t0 = plat_now_ns();
            }
        }
    }
    vkDeviceWaitIdle(dev);
out:
    if (why) LOG("[gpu] maximum clocks: not available (%s)\n", why);
    else LOG("[gpu] maximum clocks: off%s\n", g_settings.gpu_max_clocks ? " while in an online room" : "");
    if (dev) {
        if (fence) vkDestroyFence(dev, fence, NULL);
        if (cp) vkDestroyCommandPool(dev, cp, NULL);
        if (dp) vkDestroyDescriptorPool(dev, dp, NULL);
        if (pipe) vkDestroyPipeline(dev, pipe, NULL);
        if (pl) vkDestroyPipelineLayout(dev, pl, NULL);
        if (dsl) vkDestroyDescriptorSetLayout(dev, dsl, NULL);
        if (mod) vkDestroyShaderModule(dev, mod, NULL);
        if (buf) vkDestroyBuffer(dev, buf, NULL);
        if (mem) vkFreeMemory(dev, mem, NULL);
        vkDestroyDevice(dev, NULL);
    }
    atomic_store(&g_turbo_running, false);
    return NULL;
}

// Each presented frame (device.c vk_frame_end): starts the thread when the setting is on; it stops by itself when it
// goes off (and the failure to start is logged once, not retried every frame)
void vk_turbo_update(void) {
    static bool failed_once;
    if (!turbo_wanted() || atomic_load(&g_turbo_running) || !g_vk.phys || failed_once) return;
    static int off = -1;  // (test) LARECOMP_NO_TURBO=1: never
    if (off < 0) off = getenv("LARECOMP_NO_TURBO") != NULL;
    if (off) return;
    atomic_store(&g_turbo_stop, false);
    atomic_store(&g_turbo_running, true);
    pthread_t t;
    if (pthread_create(&t, NULL, turbo_main, NULL) != 0) { atomic_store(&g_turbo_running, false); failed_once = true; return; }
    pthread_detach(t);
}
