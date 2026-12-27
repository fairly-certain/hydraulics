#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#endif

#if defined(__linux__)
#  define VK_USE_PLATFORM_WAYLAND_KHR
#  define VK_NO_PROTOTYPES
#endif

#include "hydraulics_vk_wl.h"
#include "hydraulics_wl_csd.h"
#if defined(__linux__)
#  include "hydraulics_vk_video.h"
#  include "hydraulics_ycbcr_spv.h"
#endif

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#  include <dirent.h>
#  include <stdatomic.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#endif
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#include <immintrin.h>
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(__linux__)
#  include <linux/input-event-codes.h>
#  include <wayland-client.h>
#  include <xkbcommon/xkbcommon.h>
#  include <vulkan/vulkan.h>
#  ifndef VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME
#    define VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME "VK_KHR_video_decode_av1"
#  endif
#  ifndef VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME
#    define VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME "VK_KHR_video_decode_vp9"
#  endif
#endif

#include <libavcodec/avcodec.h>
#include <libavcodec/version_major.h>
#include <libavutil/buffer.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#if defined(__linux__)
#  include <libavutil/hwcontext_vulkan.h>
#endif
#include <libavutil/log.h>
#include <libavutil/macros.h>
#include <libavutil/pixfmt.h>
#include <libavutil/version.h>

#if defined(__linux__)
#  include "fractional-scale-v1-client-protocol.h"
#  include "pointer-constraints-unstable-v1-client-protocol.h"
#  include "relative-pointer-unstable-v1-client-protocol.h"
#  include "viewporter-client-protocol.h"
#  include "xdg-activation-v1-client-protocol.h"
#  include "xdg-shell-client-protocol.h"
#endif

#define HYD_MAX_DIM 16384u

#if defined(__linux__)
/* Host modifier bitmask matching hydraulics.core.HOST_MOD_*. */
#define HYD_HOST_MOD_LSHIFT (1u << 0)
#define HYD_HOST_MOD_RSHIFT (1u << 1)
#define HYD_HOST_MOD_LCTRL  (1u << 2)
#define HYD_HOST_MOD_RCTRL  (1u << 3)
#define HYD_HOST_MOD_LALT   (1u << 4)
#define HYD_HOST_MOD_RALT   (1u << 5)
#define HYD_HOST_MOD_LSUPER (1u << 6)
#define HYD_HOST_MOD_RSUPER (1u << 7)
#define HYD_HOST_MOD_NUM    (1u << 8)
#define HYD_HOST_MOD_CAPS   (1u << 9)
#define HYD_HOST_MOD_MODE   (1u << 10)

#define HYD_EV_QUEUE_CAP 256u
#define HYD_VK_MAX_FRAMES 2u
#define HYD_VK_MAX_SWAPCHAIN_IMAGES 8u
#define HYD_MAX_TOUCH_POINTS HYD_TOUCH_SLOT_CAP
#define HYD_MAX_PENDING_OFFERS 4u
#define HYD_CLIPBOARD_TIMEOUT_MS 200
#define HYD_DND_TIMEOUT_MS 250
#define HYD_ACTIVATE_TIMEOUT_MS 50
#define HYD_DROP_QUEUE_CAP 64u
#define HYD_DROP_PATH_MAX 4096u
#define HYD_MAX_OUTPUTS 8u
#endif

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

static uint64_t hyd_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static inline uint8_t hyd_clamp_u8(int32_t v) {
    if (v < 0) {
        return 0;
    }
    if (v > 255) {
        return 255;
    }
    return (uint8_t)v;
}

#if defined(__linux__)
static void hyd_compute_fit_rect(
    uint32_t src_w,
    uint32_t src_h,
    uint32_t dst_w,
    uint32_t dst_h,
    int32_t *out_x,
    int32_t *out_y,
    int32_t *out_w,
    int32_t *out_h) {
    if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        *out_x = 0;
        *out_y = 0;
        *out_w = (int32_t)dst_w;
        *out_h = (int32_t)dst_h;
        return;
    }
    uint64_t lhs = (uint64_t)dst_w * (uint64_t)src_h;
    uint64_t rhs = (uint64_t)dst_h * (uint64_t)src_w;
    int32_t rw = 0;
    int32_t rh = 0;
    if (lhs > rhs) {
        rh = (int32_t)dst_h;
        rw = (int32_t)(rhs / (uint64_t)src_h);
    } else {
        rw = (int32_t)dst_w;
        rh = (int32_t)(lhs / (uint64_t)src_w);
    }
    if (rw < 1) {
        rw = 1;
    }
    if (rh < 1) {
        rh = 1;
    }
    *out_x = ((int32_t)dst_w - rw) / 2;
    *out_y = ((int32_t)dst_h - rh) / 2;
    *out_w = rw;
    *out_h = rh;
}

/* -------------------------------------------------------------------------- */
/* Dynamic Loader: libvulkan.so.1                                             */
/* -------------------------------------------------------------------------- */

typedef struct HydVkLoader {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib;
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    PFN_vkCreateInstance create_instance;
    PFN_vkEnumerateInstanceExtensionProperties enum_inst_exts;
} HydVkLoader;

static HydVkLoader g_vk = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .tried = 0,
    .ok = 0,
    .lib = NULL,
};

static int hyd_vk_load_global(void) {
    pthread_mutex_lock(&g_vk.mu);
    if (g_vk.tried) {
        int ok = g_vk.ok;
        pthread_mutex_unlock(&g_vk.mu);
        return ok;
    }
    g_vk.tried = 1;

    g_vk.lib = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (g_vk.lib == NULL) {
        pthread_mutex_unlock(&g_vk.mu);
        return 0;
    }

    void *sym = dlsym(g_vk.lib, "vkGetInstanceProcAddr");
    g_vk.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)(uintptr_t)sym;
    if (g_vk.get_instance_proc_addr == NULL) {
        dlclose(g_vk.lib);
        g_vk.lib = NULL;
        pthread_mutex_unlock(&g_vk.mu);
        return 0;
    }

    g_vk.create_instance = (PFN_vkCreateInstance)g_vk.get_instance_proc_addr(
        VK_NULL_HANDLE, "vkCreateInstance");
    g_vk.enum_inst_exts = (PFN_vkEnumerateInstanceExtensionProperties)g_vk.get_instance_proc_addr(
        VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");

    if (g_vk.create_instance == NULL || g_vk.enum_inst_exts == NULL) {
        dlclose(g_vk.lib);
        g_vk.lib = NULL;
        g_vk.get_instance_proc_addr = NULL;
        pthread_mutex_unlock(&g_vk.mu);
        return 0;
    }

    g_vk.ok = 1;
    pthread_mutex_unlock(&g_vk.mu);
    return 1;
}

typedef struct HydVkInstProcs {
    PFN_vkDestroyInstance destroy_instance;
    PFN_vkEnumeratePhysicalDevices enum_phys_devs;
    PFN_vkGetPhysicalDeviceProperties get_phys_props;
    PFN_vkGetPhysicalDeviceFeatures2 get_phys_feats2;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_props;
    PFN_vkEnumerateDeviceExtensionProperties enum_dev_exts;
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props;
    PFN_vkCreateDevice create_device;
    PFN_vkGetDeviceProcAddr get_device_proc_addr;
    PFN_vkCreateWaylandSurfaceKHR create_wl_surface;
    PFN_vkDestroySurfaceKHR destroy_surface;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_caps;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_surface_present_modes;
} HydVkInstProcs;

static int hyd_vk_load_inst_procs(VkInstance inst, int with_surface, HydVkInstProcs *p) {
    memset(p, 0, sizeof(*p));
    PFN_vkGetInstanceProcAddr g = g_vk.get_instance_proc_addr;
    p->destroy_instance = (PFN_vkDestroyInstance)g(inst, "vkDestroyInstance");
    p->enum_phys_devs = (PFN_vkEnumeratePhysicalDevices)g(inst, "vkEnumeratePhysicalDevices");
    p->get_phys_props = (PFN_vkGetPhysicalDeviceProperties)g(inst, "vkGetPhysicalDeviceProperties");
    p->get_phys_feats2 = (PFN_vkGetPhysicalDeviceFeatures2)g(inst, "vkGetPhysicalDeviceFeatures2");
    p->get_queue_props = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)g(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    p->enum_dev_exts = (PFN_vkEnumerateDeviceExtensionProperties)g(inst, "vkEnumerateDeviceExtensionProperties");
    p->get_mem_props = (PFN_vkGetPhysicalDeviceMemoryProperties)g(inst, "vkGetPhysicalDeviceMemoryProperties");
    p->create_device = (PFN_vkCreateDevice)g(inst, "vkCreateDevice");
    p->get_device_proc_addr = (PFN_vkGetDeviceProcAddr)g(inst, "vkGetDeviceProcAddr");

    if (!p->destroy_instance || !p->enum_phys_devs || !p->get_phys_props ||
        !p->get_queue_props || !p->enum_dev_exts || !p->get_mem_props ||
        !p->create_device || !p->get_device_proc_addr) {
        return 0;
    }

    if (with_surface) {
        p->create_wl_surface = (PFN_vkCreateWaylandSurfaceKHR)g(inst, "vkCreateWaylandSurfaceKHR");
        p->destroy_surface = (PFN_vkDestroySurfaceKHR)g(inst, "vkDestroySurfaceKHR");
        p->get_surface_support = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)g(inst, "vkGetPhysicalDeviceSurfaceSupportKHR");
        p->get_surface_caps = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)g(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        p->get_surface_formats = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)g(inst, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        p->get_surface_present_modes = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)g(inst, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        if (!p->create_wl_surface || !p->destroy_surface || !p->get_surface_support ||
            !p->get_surface_caps || !p->get_surface_formats || !p->get_surface_present_modes) {
            return 0;
        }
    }
    return 1;
}

typedef struct HydVkDevProcs {
    PFN_vkDestroyDevice destroy_device;
    PFN_vkGetDeviceQueue get_device_queue;
    PFN_vkDeviceWaitIdle device_wait_idle;
    PFN_vkCreateSwapchainKHR create_swapchain;
    PFN_vkDestroySwapchainKHR destroy_swapchain;
    PFN_vkGetSwapchainImagesKHR get_swapchain_images;
    PFN_vkAcquireNextImageKHR acquire_next_image;
    PFN_vkQueuePresentKHR queue_present;
    PFN_vkCreateBuffer create_buffer;
    PFN_vkDestroyBuffer destroy_buffer;
    PFN_vkGetBufferMemoryRequirements get_buffer_mem_reqs;
    PFN_vkAllocateMemory allocate_memory;
    PFN_vkFreeMemory free_memory;
    PFN_vkBindBufferMemory bind_buffer_memory;
    PFN_vkMapMemory map_memory;
    PFN_vkUnmapMemory unmap_memory;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements get_image_mem_reqs;
    PFN_vkBindImageMemory bind_image_memory;
    PFN_vkCreateCommandPool create_cmd_pool;
    PFN_vkDestroyCommandPool destroy_cmd_pool;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs;
    PFN_vkResetCommandBuffer reset_cmd_buf;
    PFN_vkBeginCommandBuffer begin_cmd_buf;
    PFN_vkEndCommandBuffer end_cmd_buf;
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier;
    PFN_vkCmdCopyBufferToImage cmd_copy_buf_to_img;
    PFN_vkCmdBlitImage cmd_blit_image;
    PFN_vkCmdClearColorImage cmd_clear_color_image;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkCreateSemaphore create_semaphore;
    PFN_vkDestroySemaphore destroy_semaphore;
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkWaitForFences wait_for_fences;
    PFN_vkResetFences reset_fences;
    /* Optional graphics/copy procs for zero-copy NV12 rendering. */
    PFN_vkCreateShaderModule create_shader_module;
    PFN_vkDestroyShaderModule destroy_shader_module;
    PFN_vkCreateDescriptorSetLayout create_desc_set_layout;
    PFN_vkDestroyDescriptorSetLayout destroy_desc_set_layout;
    PFN_vkCreatePipelineLayout create_pipeline_layout;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout;
    PFN_vkCreateDescriptorPool create_desc_pool;
    PFN_vkDestroyDescriptorPool destroy_desc_pool;
    PFN_vkAllocateDescriptorSets alloc_desc_sets;
    PFN_vkUpdateDescriptorSets update_desc_sets;
    PFN_vkCreateSampler create_sampler;
    PFN_vkDestroySampler destroy_sampler;
    PFN_vkCreateRenderPass create_render_pass;
    PFN_vkDestroyRenderPass destroy_render_pass;
    PFN_vkCreateGraphicsPipelines create_gfx_pipelines;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCreatePipelineCache create_pipeline_cache;
    PFN_vkGetPipelineCacheData get_pipeline_cache_data;
    PFN_vkDestroyPipelineCache destroy_pipeline_cache;
    PFN_vkCreateImageView create_image_view;
    PFN_vkDestroyImageView destroy_image_view;
    PFN_vkCreateFramebuffer create_framebuffer;
    PFN_vkDestroyFramebuffer destroy_framebuffer;
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass;
    PFN_vkCmdEndRenderPass cmd_end_render_pass;
    PFN_vkCmdBindPipeline cmd_bind_pipeline;
    PFN_vkCmdBindDescriptorSets cmd_bind_desc_sets;
    PFN_vkCmdPushConstants cmd_push_constants;
    PFN_vkCmdSetViewport cmd_set_viewport;
    PFN_vkCmdSetScissor cmd_set_scissor;
    PFN_vkCmdDraw cmd_draw;
    PFN_vkCmdCopyImage cmd_copy_image;
    int has_gfx_procs;
} HydVkDevProcs;

static int hyd_vk_load_dev_procs(PFN_vkGetDeviceProcAddr gdpa, VkDevice dev, HydVkDevProcs *p) {
    memset(p, 0, sizeof(*p));
#define HYD_LOAD_DP(field, name) \
    p->field = (PFN_##name)gdpa(dev, #name); \
    if (!p->field) return 0;

    HYD_LOAD_DP(destroy_device, vkDestroyDevice)
    HYD_LOAD_DP(get_device_queue, vkGetDeviceQueue)
    HYD_LOAD_DP(device_wait_idle, vkDeviceWaitIdle)
    HYD_LOAD_DP(create_swapchain, vkCreateSwapchainKHR)
    HYD_LOAD_DP(destroy_swapchain, vkDestroySwapchainKHR)
    HYD_LOAD_DP(get_swapchain_images, vkGetSwapchainImagesKHR)
    HYD_LOAD_DP(acquire_next_image, vkAcquireNextImageKHR)
    HYD_LOAD_DP(queue_present, vkQueuePresentKHR)
    HYD_LOAD_DP(create_buffer, vkCreateBuffer)
    HYD_LOAD_DP(destroy_buffer, vkDestroyBuffer)
    HYD_LOAD_DP(get_buffer_mem_reqs, vkGetBufferMemoryRequirements)
    HYD_LOAD_DP(allocate_memory, vkAllocateMemory)
    HYD_LOAD_DP(free_memory, vkFreeMemory)
    HYD_LOAD_DP(bind_buffer_memory, vkBindBufferMemory)
    HYD_LOAD_DP(map_memory, vkMapMemory)
    HYD_LOAD_DP(unmap_memory, vkUnmapMemory)
    HYD_LOAD_DP(create_image, vkCreateImage)
    HYD_LOAD_DP(destroy_image, vkDestroyImage)
    HYD_LOAD_DP(get_image_mem_reqs, vkGetImageMemoryRequirements)
    HYD_LOAD_DP(bind_image_memory, vkBindImageMemory)
    HYD_LOAD_DP(create_cmd_pool, vkCreateCommandPool)
    HYD_LOAD_DP(destroy_cmd_pool, vkDestroyCommandPool)
    HYD_LOAD_DP(alloc_cmd_bufs, vkAllocateCommandBuffers)
    HYD_LOAD_DP(reset_cmd_buf, vkResetCommandBuffer)
    HYD_LOAD_DP(begin_cmd_buf, vkBeginCommandBuffer)
    HYD_LOAD_DP(end_cmd_buf, vkEndCommandBuffer)
    HYD_LOAD_DP(cmd_pipeline_barrier, vkCmdPipelineBarrier)
    HYD_LOAD_DP(cmd_copy_buf_to_img, vkCmdCopyBufferToImage)
    HYD_LOAD_DP(cmd_blit_image, vkCmdBlitImage)
    HYD_LOAD_DP(cmd_clear_color_image, vkCmdClearColorImage)
    HYD_LOAD_DP(queue_submit, vkQueueSubmit)
    HYD_LOAD_DP(create_semaphore, vkCreateSemaphore)
    HYD_LOAD_DP(destroy_semaphore, vkDestroySemaphore)
    HYD_LOAD_DP(create_fence, vkCreateFence)
    HYD_LOAD_DP(destroy_fence, vkDestroyFence)
    HYD_LOAD_DP(wait_for_fences, vkWaitForFences)
    HYD_LOAD_DP(reset_fences, vkResetFences)
#undef HYD_LOAD_DP
#define HYD_LOAD_OPT(field, name) p->field = (PFN_##name)gdpa(dev, #name);
    HYD_LOAD_OPT(create_shader_module, vkCreateShaderModule)
    HYD_LOAD_OPT(destroy_shader_module, vkDestroyShaderModule)
    HYD_LOAD_OPT(create_desc_set_layout, vkCreateDescriptorSetLayout)
    HYD_LOAD_OPT(destroy_desc_set_layout, vkDestroyDescriptorSetLayout)
    HYD_LOAD_OPT(create_pipeline_layout, vkCreatePipelineLayout)
    HYD_LOAD_OPT(destroy_pipeline_layout, vkDestroyPipelineLayout)
    HYD_LOAD_OPT(create_desc_pool, vkCreateDescriptorPool)
    HYD_LOAD_OPT(destroy_desc_pool, vkDestroyDescriptorPool)
    HYD_LOAD_OPT(alloc_desc_sets, vkAllocateDescriptorSets)
    HYD_LOAD_OPT(update_desc_sets, vkUpdateDescriptorSets)
    HYD_LOAD_OPT(create_sampler, vkCreateSampler)
    HYD_LOAD_OPT(destroy_sampler, vkDestroySampler)
    HYD_LOAD_OPT(create_render_pass, vkCreateRenderPass)
    HYD_LOAD_OPT(destroy_render_pass, vkDestroyRenderPass)
    HYD_LOAD_OPT(create_gfx_pipelines, vkCreateGraphicsPipelines)
    HYD_LOAD_OPT(destroy_pipeline, vkDestroyPipeline)
    HYD_LOAD_OPT(create_pipeline_cache, vkCreatePipelineCache)
    HYD_LOAD_OPT(get_pipeline_cache_data, vkGetPipelineCacheData)
    HYD_LOAD_OPT(destroy_pipeline_cache, vkDestroyPipelineCache)
    HYD_LOAD_OPT(create_image_view, vkCreateImageView)
    HYD_LOAD_OPT(destroy_image_view, vkDestroyImageView)
    HYD_LOAD_OPT(create_framebuffer, vkCreateFramebuffer)
    HYD_LOAD_OPT(destroy_framebuffer, vkDestroyFramebuffer)
    HYD_LOAD_OPT(cmd_begin_render_pass, vkCmdBeginRenderPass)
    HYD_LOAD_OPT(cmd_end_render_pass, vkCmdEndRenderPass)
    HYD_LOAD_OPT(cmd_bind_pipeline, vkCmdBindPipeline)
    HYD_LOAD_OPT(cmd_bind_desc_sets, vkCmdBindDescriptorSets)
    HYD_LOAD_OPT(cmd_push_constants, vkCmdPushConstants)
    HYD_LOAD_OPT(cmd_set_viewport, vkCmdSetViewport)
    HYD_LOAD_OPT(cmd_set_scissor, vkCmdSetScissor)
    HYD_LOAD_OPT(cmd_draw, vkCmdDraw)
    HYD_LOAD_OPT(cmd_copy_image, vkCmdCopyImage)
#undef HYD_LOAD_OPT
    p->has_gfx_procs =
        p->create_shader_module && p->destroy_shader_module &&
        p->create_desc_set_layout && p->destroy_desc_set_layout &&
        p->create_pipeline_layout && p->destroy_pipeline_layout &&
        p->create_desc_pool && p->destroy_desc_pool &&
        p->alloc_desc_sets && p->update_desc_sets &&
        p->create_sampler && p->destroy_sampler &&
        p->create_render_pass && p->destroy_render_pass &&
        p->create_gfx_pipelines && p->destroy_pipeline &&
        p->create_image_view && p->destroy_image_view &&
        p->create_framebuffer && p->destroy_framebuffer &&
        p->cmd_begin_render_pass && p->cmd_end_render_pass &&
        p->cmd_bind_pipeline && p->cmd_bind_desc_sets &&
        p->cmd_push_constants && p->cmd_set_viewport &&
        p->cmd_set_scissor && p->cmd_draw && p->cmd_copy_image;
    return 1;
}

static int hyd_vk_has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) {
            return 1;
        }
    }
    return 0;
}

static uint32_t hyd_vk_find_mem_type(
    const VkPhysicalDeviceMemoryProperties *mem_props,
    uint32_t type_bits,
    VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < mem_props->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) != 0 &&
            (mem_props->memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return UINT32_MAX;
}

int32_t hyd_vk_build_driver_select(
    const uint32_t *vendors,
    size_t count,
    char *out,
    size_t out_cap) {
    if (out != NULL && out_cap > 0u) {
        out[0] = '\0';
    }
    if (vendors == NULL || count == 0u || out == NULL || out_cap < 8u) {
        return 0;
    }
    uint32_t mask = 0u;
    for (size_t i = 0u; i < count; i++) {
        switch (vendors[i]) {
            case 0x1002u: mask |= (1u << 0); break; /* AMD */
            case 0x8086u: mask |= (1u << 1); break; /* Intel */
            case 0x10deu: mask |= (1u << 2); break; /* NVIDIA */
            case 0x1af4u: mask |= (1u << 3); break; /* VirtIO */
            case 0x5143u: mask |= (1u << 4); break; /* Qualcomm */
            case 0x106bu: mask |= (1u << 5); break; /* Apple */
            case 0x14e4u: mask |= (1u << 6); break; /* Broadcom */
            case 0x13b5u: mask |= (1u << 7); break; /* ARM */
            default:
                /* Unrecognised GPU vendor: leave loader discovery unrestricted. */
                return 0;
        }
    }
    static const char *const k_globs[8] = {
        "*radeon*,*amd*",
        "*intel*",
        "*nvidia*,*nouveau*,*nvk*",
        "*virtio*",
        "*freedreno*",
        "*asahi*",
        "*broadcom*",
        "*panfrost*,*mali*",
    };
    size_t pos = 0u;
    for (uint32_t b = 0u; b < 8u; b++) {
        if ((mask & (1u << b)) == 0u) {
            continue;
        }
        const char *g = k_globs[b];
        size_t glen = strlen(g);
        size_t need = glen + (pos > 0u ? 1u : 0u) + 1u;
        if (pos + need > out_cap) {
            out[0] = '\0';
            return 0;
        }
        if (pos > 0u) {
            out[pos++] = ',';
        }
        memcpy(out + pos, g, glen);
        pos += glen;
    }
    out[pos] = '\0';
    return (int32_t)pos;
}

static int hyd_vk_str_contains_ci(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u) {
        return 0;
    }
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0') {
            unsigned char a = (unsigned char)p[i];
            unsigned char b = (unsigned char)needle[i];
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
            if (a != b) {
                break;
            }
            i++;
        }
        if (i == nlen) {
            return 1;
        }
    }
    return 0;
}

static int hyd_vk_icd_manifest_matches_select(const char *select_csv) {
    static const char *const k_icd_dirs[3] = {
        "/usr/share/vulkan/icd.d",
        "/etc/vulkan/icd.d",
        "/usr/local/share/vulkan/icd.d",
    };
    for (size_t d = 0u; d < 3u; d++) {
        DIR *dir = opendir(k_icd_dirs[d]);
        if (dir == NULL) {
            continue;
        }
        struct dirent *ent = NULL;
        while ((ent = readdir(dir)) != NULL) {
            size_t len = strlen(ent->d_name);
            if (len < 6u || strcmp(ent->d_name + len - 5u, ".json") != 0) {
                continue;
            }
            const char *p = select_csv;
            while (*p != '\0') {
                while (*p == ',' || *p == '*') p++;
                const char *start = p;
                while (*p != '\0' && *p != ',' && *p != '*') p++;
                size_t tlen = (size_t)(p - start);
                if (tlen > 0u && tlen < 32u) {
                    char tok[32];
                    memcpy(tok, start, tlen);
                    tok[tlen] = '\0';
                    if (hyd_vk_str_contains_ci(ent->d_name, tok)) {
                        closedir(dir);
                        return 1;
                    }
                }
                while (*p != '\0' && *p != ',') p++;
            }
        }
        closedir(dir);
    }
    return 0;
}

void hyd_vk_prepare_loader_env(void) {
    static int s_prepared = 0;
    if (s_prepared) {
        return;
    }
    s_prepared = 1;

    static const char *const k_overrides[5] = {
        "VK_DRIVER_FILES",
        "VK_ICD_FILENAMES",
        "VK_ADD_DRIVER_FILES",
        "VK_LOADER_DRIVERS_SELECT",
        "VK_LOADER_DRIVERS_DISABLE",
    };
    for (size_t i = 0u; i < 5u; i++) {
        const char *v = getenv(k_overrides[i]);
        if (v != NULL && v[0] != '\0') {
            return;
        }
    }

    DIR *drm = opendir("/sys/class/drm");
    if (drm == NULL) {
        return;
    }
    uint32_t vendors[16];
    size_t vcount = 0u;
    int unreadable = 0;
    struct dirent *ent = NULL;
    while ((ent = readdir(drm)) != NULL) {
        if (strncmp(ent->d_name, "renderD", 7u) != 0) {
            continue;
        }
        char vpath[256];
        int pn = snprintf(vpath, sizeof(vpath), "/sys/class/drm/%s/device/vendor", ent->d_name);
        if (pn <= 0 || (size_t)pn >= sizeof(vpath)) {
            unreadable = 1;
            break;
        }
        int fd = open(vpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            unreadable = 1;
            break;
        }
        char buf[32];
        ssize_t n = read(fd, buf, sizeof(buf) - 1u);
        close(fd);
        if (n <= 0) {
            unreadable = 1;
            break;
        }
        buf[n] = '\0';
        char *endp = NULL;
        unsigned long vid = strtoul(buf, &endp, 0);
        if (endp == buf || vid == 0ul || vid > 0xFFFFul) {
            unreadable = 1;
            break;
        }
        if (vcount < 16u) {
            vendors[vcount++] = (uint32_t)vid;
        }
    }
    closedir(drm);

    if (unreadable || vcount == 0u) {
        return;
    }
    char select_buf[256];
    if (hyd_vk_build_driver_select(vendors, vcount, select_buf, sizeof(select_buf)) <= 0) {
        return;
    }
    if (!hyd_vk_icd_manifest_matches_select(select_buf)) {
        return;
    }
    (void)setenv("VK_LOADER_DRIVERS_SELECT", select_buf, 0);
}

/* -------------------------------------------------------------------------- */
/* Vulkan Video Capability Probe                                              */
/* -------------------------------------------------------------------------- */

int32_t hyd_vk_probe_caps(HydVkCaps *out_caps) {
    if (out_caps == NULL) {
        return -1;
    }
    memset(out_caps, 0, sizeof(*out_caps));

    if (!hyd_vk_load_global()) {
        return 0;
    }

    const char *inst_exts[2] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
    };

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "hydraulics-probe";
    app.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.pEngineName = "hydraulics";
    app.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.apiVersion = VK_API_VERSION_1_3;

    int enable_wl = 1;
    VkInstanceCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = 2u;
    ci.ppEnabledExtensionNames = inst_exts;

    VkInstance inst = VK_NULL_HANDLE;
    VkResult res = g_vk.create_instance(&ci, NULL, &inst);
    if (res == VK_ERROR_EXTENSION_NOT_PRESENT) {
        enable_wl = 0;
        ci.enabledExtensionCount = 0u;
        ci.ppEnabledExtensionNames = NULL;
        res = g_vk.create_instance(&ci, NULL, &inst);
    }
    if (res != VK_SUCCESS) {
        app.apiVersion = VK_API_VERSION_1_2;
        res = g_vk.create_instance(&ci, NULL, &inst);
        if (res != VK_SUCCESS) {
            return 0;
        }
    }

    HydVkInstProcs ip;
    if (!hyd_vk_load_inst_procs(inst, 0, &ip)) {
        PFN_vkDestroyInstance di = (PFN_vkDestroyInstance)g_vk.get_instance_proc_addr(
            inst, "vkDestroyInstance");
        if (di != NULL) {
            di(inst, NULL);
        }
        return -1;
    }

    out_caps->available = 1;
    out_caps->has_wayland_surface = enable_wl ? 1u : 0u;

    uint32_t dev_count = 0;
    if (ip.enum_phys_devs(inst, &dev_count, NULL) == VK_SUCCESS && dev_count > 0) {
        VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(dev_count, sizeof(*devs));
        if (devs != NULL) {
            if (ip.enum_phys_devs(inst, &dev_count, devs) == VK_SUCCESS) {
                int best_score = -1;
                HydVkCaps best = *out_caps;

                for (uint32_t d = 0; d < dev_count; d++) {
                    VkPhysicalDeviceProperties props;
                    ip.get_phys_props(devs[d], &props);

                    HydVkCaps cur = {0};
                    cur.available = 1;
                    cur.has_wayland_surface = enable_wl ? 1u : 0u;
                    cur.video_queue_family = UINT32_MAX;
                    cur.graphics_queue_family = UINT32_MAX;

                    uint32_t q_count = 0;
                    ip.get_queue_props(devs[d], &q_count, NULL);
                    if (q_count > 0) {
                        VkQueueFamilyProperties *qs =
                            (VkQueueFamilyProperties *)calloc(q_count, sizeof(*qs));
                        if (qs != NULL) {
                            ip.get_queue_props(devs[d], &q_count, qs);
                            for (uint32_t q = 0; q < q_count; q++) {
                                if ((qs[q].queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0 &&
                                    !cur.has_video_decode_queue) {
                                    cur.has_video_decode_queue = 1;
                                    cur.video_queue_family = q;
                                }
                                if ((qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 &&
                                    cur.graphics_queue_family == UINT32_MAX) {
                                    cur.graphics_queue_family = q;
                                }
                            }
                            free(qs);
                        }
                    }

                    uint32_t e_count = 0;
                    if (ip.enum_dev_exts(devs[d], NULL, &e_count, NULL) == VK_SUCCESS &&
                        e_count > 0) {
                        VkExtensionProperties *exts =
                            (VkExtensionProperties *)calloc(e_count, sizeof(*exts));
                        if (exts != NULL) {
                            if (ip.enum_dev_exts(devs[d], NULL, &e_count, exts) == VK_SUCCESS) {
                                cur.has_h264_decode = (uint32_t)hyd_vk_has_ext(
                                    exts, e_count, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME);
                                cur.has_h265_decode = (uint32_t)hyd_vk_has_ext(
                                    exts, e_count, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME);
                                cur.has_av1_decode = (uint32_t)hyd_vk_has_ext(
                                    exts, e_count, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME);
                                cur.has_vp9_decode = (uint32_t)hyd_vk_has_ext(
                                    exts, e_count, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME);
                                cur.has_ycbcr_sampler = (uint32_t)hyd_vk_has_ext(
                                    exts, e_count, VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
                                cur.has_dmabuf_ext = (uint32_t)hyd_vk_has_ext(
                                    exts, e_count, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
                            }
                            free(exts);
                        }
                    }

                    int score = 0;
                    if (cur.has_video_decode_queue) {
                        score += 1000;
                    }
                    score += (int)(cur.has_h264_decode + cur.has_h265_decode +
                                   cur.has_av1_decode + cur.has_vp9_decode) * 100;
                    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                        score += 50;
                    } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
                        score += 40;
                    } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) {
                        score += 10;
                    }
                    if (cur.has_ycbcr_sampler) {
                        score += 5;
                    }
                    if (cur.has_dmabuf_ext) {
                        score += 5;
                    }

                    if (score > best_score) {
                        best_score = score;
                        best = cur;
                    }
                }
                if (best_score >= 0) {
                    *out_caps = best;
                }
            }
            free(devs);
        }
    }

    ip.destroy_instance(inst, NULL);
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Shared Vulkan Instance + Device (Vulkan Video + Wayland Present)           */
/* -------------------------------------------------------------------------- */

typedef struct HydVkShared {
    pthread_mutex_t mu;
    int refs;
    int valid;

    VkInstance inst;
    HydVkInstProcs ip;
    VkPhysicalDevice phys;
    VkPhysicalDeviceMemoryProperties mem_props;
    VkDevice dev;
    HydVkDevProcs dp;

    int has_wl_surface;
    int has_swapchain;
    int has_video_decode;
    uint32_t gfx_family;
    uint32_t video_family;
    VkQueueFlagBits gfx_flags;
    VkQueueFlagBits video_flags;
    VkVideoCodecOperationFlagsKHR video_caps;
    VkQueue gfx_queue;
    VkQueue video_queue;

    pthread_mutex_t gfx_q_mu;
    pthread_mutex_t video_q_mu;

    const char *inst_exts[4];
    int nb_inst_exts;
    const char *dev_exts[16];
    int nb_dev_exts;

    VkPhysicalDeviceFeatures2 feats2;
    VkPhysicalDeviceVulkan11Features feats11;
    VkPhysicalDeviceVulkan12Features feats12;
    VkPhysicalDeviceVulkan13Features feats13;
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR vmaint1;
    int has_vmaint1;
    int gpu_unconfirmed_leak;
} HydVkShared;

static HydVkShared g_vk_shared = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .gfx_q_mu = PTHREAD_MUTEX_INITIALIZER,
    .video_q_mu = PTHREAD_MUTEX_INITIALIZER,
    .refs = 0,
    .valid = 0,
    .gpu_unconfirmed_leak = 0,
};

static void hyd_vk_shared_lock_q(uint32_t qf) {
    if (qf == g_vk_shared.gfx_family) {
        pthread_mutex_lock(&g_vk_shared.gfx_q_mu);
    } else {
        pthread_mutex_lock(&g_vk_shared.video_q_mu);
    }
}

static void hyd_vk_shared_unlock_q(uint32_t qf) {
    if (qf == g_vk_shared.gfx_family) {
        pthread_mutex_unlock(&g_vk_shared.gfx_q_mu);
    } else {
        pthread_mutex_unlock(&g_vk_shared.video_q_mu);
    }
}

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
static void hyd_vk_av_lock_queue(AVHWDeviceContext *ctx, uint32_t qf, uint32_t idx) {
    (void)ctx;
    (void)idx;
    hyd_vk_shared_lock_q(qf);
}

static void hyd_vk_av_unlock_queue(AVHWDeviceContext *ctx, uint32_t qf, uint32_t idx) {
    (void)ctx;
    (void)idx;
    hyd_vk_shared_unlock_q(qf);
}
#endif

static void hyd_vk_shared_destroy_locked(void) {
    int skip_destroy = g_vk_shared.gpu_unconfirmed_leak;
    if (g_vk_shared.dev != VK_NULL_HANDLE) {
        if (!skip_destroy && g_vk_shared.dp.device_wait_idle != NULL) {
            pthread_mutex_lock(&g_vk_shared.gfx_q_mu);
            int lock_video = (g_vk_shared.video_family != UINT32_MAX &&
                              g_vk_shared.video_family != g_vk_shared.gfx_family);
            if (lock_video) {
                pthread_mutex_lock(&g_vk_shared.video_q_mu);
            }
            VkResult idle_rc = g_vk_shared.dp.device_wait_idle(g_vk_shared.dev);
            if (lock_video) {
                pthread_mutex_unlock(&g_vk_shared.video_q_mu);
            }
            pthread_mutex_unlock(&g_vk_shared.gfx_q_mu);
            if (idle_rc != VK_SUCCESS) {
                skip_destroy = 1;
            }
        }
        if (!skip_destroy) {
            PFN_vkDestroyDevice destroy_dev = g_vk_shared.dp.destroy_device;
            if (destroy_dev == NULL && g_vk_shared.ip.get_device_proc_addr != NULL) {
                destroy_dev = (PFN_vkDestroyDevice)g_vk_shared.ip.get_device_proc_addr(
                    g_vk_shared.dev, "vkDestroyDevice");
            }
            if (destroy_dev != NULL) {
                destroy_dev(g_vk_shared.dev, NULL);
            }
        } else {
            fprintf(stderr,
                    "[hyd_vk_shared] warning: GPU completion unconfirmed on teardown; "
                    "skipping vkDestroyDevice/vkDestroyInstance\n");
        }
        g_vk_shared.dev = VK_NULL_HANDLE;
    }
    if (g_vk_shared.inst != VK_NULL_HANDLE && g_vk_shared.ip.destroy_instance != NULL) {
        if (!skip_destroy) {
            g_vk_shared.ip.destroy_instance(g_vk_shared.inst, NULL);
        }
        g_vk_shared.inst = VK_NULL_HANDLE;
    }
    g_vk_shared.phys = VK_NULL_HANDLE;
    g_vk_shared.gfx_queue = VK_NULL_HANDLE;
    g_vk_shared.video_queue = VK_NULL_HANDLE;
    g_vk_shared.valid = 0;
    g_vk_shared.gpu_unconfirmed_leak = 0;
    g_vk_shared.has_wl_surface = 0;
    g_vk_shared.has_swapchain = 0;
    g_vk_shared.has_video_decode = 0;
    g_vk_shared.nb_inst_exts = 0;
    g_vk_shared.nb_dev_exts = 0;
    memset(&g_vk_shared.ip, 0, sizeof(g_vk_shared.ip));
    memset(&g_vk_shared.dp, 0, sizeof(g_vk_shared.dp));
}

static int hyd_vk_shared_acquire(int require_video, int require_wl_swapchain) {
    pthread_mutex_lock(&g_vk_shared.mu);
    if (g_vk_shared.valid) {
        if (g_vk_shared.gpu_unconfirmed_leak) {
            pthread_mutex_unlock(&g_vk_shared.mu);
            return 0;
        }
        if ((!require_video || g_vk_shared.has_video_decode) &&
            (!require_wl_swapchain || (g_vk_shared.has_wl_surface && g_vk_shared.has_swapchain))) {
            g_vk_shared.refs++;
            pthread_mutex_unlock(&g_vk_shared.mu);
            return 1;
        }
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }

    if (!hyd_vk_load_global()) {
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }

    int enable_wl = 1;
    g_vk_shared.nb_inst_exts = 2;
    g_vk_shared.inst_exts[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    g_vk_shared.inst_exts[1] = VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "hydraulics";
    app.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.pEngineName = "hydraulics";
    app.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = (uint32_t)g_vk_shared.nb_inst_exts;
    ici.ppEnabledExtensionNames = g_vk_shared.inst_exts;

    VkResult inst_res = g_vk.create_instance(&ici, NULL, &g_vk_shared.inst);
    if (inst_res == VK_ERROR_EXTENSION_NOT_PRESENT && !require_wl_swapchain) {
        enable_wl = 0;
        g_vk_shared.nb_inst_exts = 0;
        ici.enabledExtensionCount = 0u;
        ici.ppEnabledExtensionNames = NULL;
        inst_res = g_vk.create_instance(&ici, NULL, &g_vk_shared.inst);
    }
    if (inst_res != VK_SUCCESS) {
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }
    if (!hyd_vk_load_inst_procs(g_vk_shared.inst, enable_wl, &g_vk_shared.ip) ||
        g_vk_shared.ip.get_phys_feats2 == NULL) {
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }
    g_vk_shared.has_wl_surface = enable_wl;

    uint32_t dev_count = 0;
    if (g_vk_shared.ip.enum_phys_devs(g_vk_shared.inst, &dev_count, NULL) != VK_SUCCESS ||
        dev_count == 0) {
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }
    VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(dev_count, sizeof(*devs));
    if (devs == NULL ||
        g_vk_shared.ip.enum_phys_devs(g_vk_shared.inst, &dev_count, devs) != VK_SUCCESS) {
        free(devs);
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }

    int best_score = -1;
    VkPhysicalDevice best_dev = VK_NULL_HANDLE;
    VkExtensionProperties *best_exts = NULL;
    uint32_t best_ext_count = 0;
    uint32_t best_gfx = UINT32_MAX;
    uint32_t best_vid = UINT32_MAX;
    VkQueueFlagBits best_gfx_flags = 0;
    VkQueueFlagBits best_vid_flags = 0;
    int best_has_sc = 0;
    int best_has_vid = 0;
    VkVideoCodecOperationFlagsKHR best_vcaps = 0;

    for (uint32_t d = 0; d < dev_count; d++) {
        uint32_t e_count = 0;
        VkExtensionProperties *exts = NULL;
        if (g_vk_shared.ip.enum_dev_exts(devs[d], NULL, &e_count, NULL) == VK_SUCCESS && e_count > 0) {
            exts = (VkExtensionProperties *)calloc(e_count, sizeof(*exts));
            if (exts != NULL &&
                g_vk_shared.ip.enum_dev_exts(devs[d], NULL, &e_count, exts) != VK_SUCCESS) {
                free(exts);
                exts = NULL;
                e_count = 0;
            }
        }
        int has_sc = exts ? hyd_vk_has_ext(exts, e_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME) : 0;
        int has_vq = exts ? hyd_vk_has_ext(exts, e_count, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) : 0;
        int has_vdq = exts ? hyd_vk_has_ext(exts, e_count, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME) : 0;
        int has_h264 = exts ? hyd_vk_has_ext(exts, e_count, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME) : 0;
        int has_h265 = exts ? hyd_vk_has_ext(exts, e_count, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME) : 0;
        int has_av1 = exts ? hyd_vk_has_ext(exts, e_count, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME) : 0;
        int has_vp9 = exts ? hyd_vk_has_ext(exts, e_count, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME) : 0;

        uint32_t q_count = 0;
        g_vk_shared.ip.get_queue_props(devs[d], &q_count, NULL);
        if (q_count == 0) { free(exts); continue; }
        VkQueueFamilyProperties *qs = (VkQueueFamilyProperties *)calloc(q_count, sizeof(*qs));
        if (qs == NULL) { free(exts); continue; }
        g_vk_shared.ip.get_queue_props(devs[d], &q_count, qs);

        uint32_t gfx_q = UINT32_MAX;
        uint32_t vid_q = UINT32_MAX;
        VkQueueFlagBits gfx_fl = 0;
        VkQueueFlagBits vid_fl = 0;
        for (uint32_t q = 0; q < q_count; q++) {
            if ((qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && gfx_q == UINT32_MAX) {
                gfx_q = q;
                gfx_fl = (VkQueueFlagBits)qs[q].queueFlags;
            }
            if ((qs[q].queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0 && vid_q == UINT32_MAX) {
                vid_q = q;
                vid_fl = (VkQueueFlagBits)qs[q].queueFlags;
            }
        }
        free(qs);

        if (gfx_q == UINT32_MAX) { free(exts); continue; }
        int has_vid = (vid_q != UINT32_MAX && has_vq && has_vdq &&
                       (has_h264 || has_h265 || has_av1 || has_vp9));
        if (require_video && !has_vid) { free(exts); continue; }
        if (require_wl_swapchain && !has_sc) { free(exts); continue; }

        VkPhysicalDeviceProperties props;
        g_vk_shared.ip.get_phys_props(devs[d], &props);
        int score = 0;
        if (has_vid) score += 1000;
        if (has_sc) score += 500;
        score += (has_h264 + has_h265 + has_av1 + has_vp9) * 50;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 40;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 30;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score += 10;

        if (score > best_score) {
            best_score = score;
            best_dev = devs[d];
            free(best_exts);
            best_exts = exts;
            best_ext_count = e_count;
            exts = NULL;
            best_gfx = gfx_q;
            best_vid = vid_q;
            best_gfx_flags = gfx_fl;
            best_vid_flags = vid_fl;
            best_has_sc = has_sc;
            best_has_vid = has_vid;
            best_vcaps = 0;
            if (has_h264) best_vcaps |= VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
            if (has_h265) best_vcaps |= VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
#ifdef VK_KHR_video_decode_av1
            if (has_av1)  best_vcaps |= VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
#endif
#ifdef VK_KHR_video_decode_vp9
            if (has_vp9)  best_vcaps |= VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
#endif
        }
        free(exts);
    }
    free(devs);

    if (best_dev == VK_NULL_HANDLE) {
        free(best_exts);
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }

    /* Collect supported device extensions for video decode + swapchain + interop. */
    static const char *const k_wanted_exts[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    };
    g_vk_shared.nb_dev_exts = 0;
    int has_vmaint1 = 0;
    if (best_exts != NULL && best_ext_count > 0) {
        for (size_t i = 0; i < sizeof(k_wanted_exts) / sizeof(k_wanted_exts[0]); i++) {
            if (hyd_vk_has_ext(best_exts, best_ext_count, k_wanted_exts[i]) &&
                g_vk_shared.nb_dev_exts < 16) {
                g_vk_shared.dev_exts[g_vk_shared.nb_dev_exts++] = k_wanted_exts[i];
                if (strcmp(k_wanted_exts[i], VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME) == 0) {
                    has_vmaint1 = 1;
                }
            }
        }
    }
    free(best_exts);

    memset(&g_vk_shared.vmaint1, 0, sizeof(g_vk_shared.vmaint1));
    g_vk_shared.vmaint1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR;
    g_vk_shared.has_vmaint1 = has_vmaint1;
    memset(&g_vk_shared.feats13, 0, sizeof(g_vk_shared.feats13));
    g_vk_shared.feats13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    g_vk_shared.feats13.pNext = has_vmaint1 ? &g_vk_shared.vmaint1 : NULL;
    memset(&g_vk_shared.feats12, 0, sizeof(g_vk_shared.feats12));
    g_vk_shared.feats12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    g_vk_shared.feats12.pNext = &g_vk_shared.feats13;
    memset(&g_vk_shared.feats11, 0, sizeof(g_vk_shared.feats11));
    g_vk_shared.feats11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    g_vk_shared.feats11.pNext = &g_vk_shared.feats12;
    memset(&g_vk_shared.feats2, 0, sizeof(g_vk_shared.feats2));
    g_vk_shared.feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    g_vk_shared.feats2.pNext = &g_vk_shared.feats11;

    g_vk_shared.ip.get_phys_feats2(best_dev, &g_vk_shared.feats2);
    if (!g_vk_shared.feats12.timelineSemaphore || !g_vk_shared.feats13.synchronization2) {
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }

    VkPhysicalDeviceFeatures keep_f = {0};
    keep_f.shaderImageGatherExtended = g_vk_shared.feats2.features.shaderImageGatherExtended;
    keep_f.fragmentStoresAndAtomics = g_vk_shared.feats2.features.fragmentStoresAndAtomics;
    keep_f.shaderInt64 = g_vk_shared.feats2.features.shaderInt64;
    keep_f.vertexPipelineStoresAndAtomics = g_vk_shared.feats2.features.vertexPipelineStoresAndAtomics;
    g_vk_shared.feats2.features = keep_f;

    VkPhysicalDeviceVulkan11Features f11 = {0};
    f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    f11.samplerYcbcrConversion = g_vk_shared.feats11.samplerYcbcrConversion;
    f11.pNext = &g_vk_shared.feats12;
    g_vk_shared.feats11 = f11;

    VkPhysicalDeviceVulkan12Features f12 = {0};
    f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f12.timelineSemaphore = VK_TRUE;
    f12.pNext = &g_vk_shared.feats13;
    g_vk_shared.feats12 = f12;

    VkPhysicalDeviceVulkan13Features f13 = {0};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    f13.synchronization2 = VK_TRUE;
    f13.pNext = has_vmaint1 ? &g_vk_shared.vmaint1 : NULL;
    g_vk_shared.feats13 = f13;
    g_vk_shared.feats2.pNext = &g_vk_shared.feats11;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2];
    memset(qcis, 0, sizeof(qcis));
    uint32_t nb_qcis = 0;
    qcis[nb_qcis].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qcis[nb_qcis].queueFamilyIndex = best_gfx;
    qcis[nb_qcis].queueCount = 1;
    qcis[nb_qcis].pQueuePriorities = &prio;
    nb_qcis++;
    if (best_has_vid && best_vid != best_gfx) {
        qcis[nb_qcis].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qcis[nb_qcis].queueFamilyIndex = best_vid;
        qcis[nb_qcis].queueCount = 1;
        qcis[nb_qcis].pQueuePriorities = &prio;
        nb_qcis++;
    }

    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &g_vk_shared.feats2;
    dci.queueCreateInfoCount = nb_qcis;
    dci.pQueueCreateInfos = qcis;
    dci.enabledExtensionCount = (uint32_t)g_vk_shared.nb_dev_exts;
    dci.ppEnabledExtensionNames = g_vk_shared.nb_dev_exts > 0 ? g_vk_shared.dev_exts : NULL;

    if (g_vk_shared.ip.create_device(best_dev, &dci, NULL, &g_vk_shared.dev) != VK_SUCCESS) {
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }
    if (!hyd_vk_load_dev_procs(g_vk_shared.ip.get_device_proc_addr, g_vk_shared.dev, &g_vk_shared.dp)) {
        hyd_vk_shared_destroy_locked();
        pthread_mutex_unlock(&g_vk_shared.mu);
        return 0;
    }

    g_vk_shared.phys = best_dev;
    g_vk_shared.ip.get_mem_props(best_dev, &g_vk_shared.mem_props);
    g_vk_shared.gfx_family = best_gfx;
    g_vk_shared.gfx_flags = best_gfx_flags;
    g_vk_shared.video_family = best_has_vid ? best_vid : UINT32_MAX;
    g_vk_shared.video_flags = best_vid_flags;
    g_vk_shared.video_caps = best_vcaps;
    g_vk_shared.has_swapchain = best_has_sc;
    g_vk_shared.has_video_decode = best_has_vid;
    g_vk_shared.dp.get_device_queue(g_vk_shared.dev, best_gfx, 0, &g_vk_shared.gfx_queue);
    if (best_has_vid) {
        if (best_vid == best_gfx) {
            g_vk_shared.video_queue = g_vk_shared.gfx_queue;
        } else {
            g_vk_shared.dp.get_device_queue(g_vk_shared.dev, best_vid, 0, &g_vk_shared.video_queue);
        }
    } else {
        g_vk_shared.video_queue = VK_NULL_HANDLE;
    }
    g_vk_shared.valid = 1;
    g_vk_shared.refs = 1;
    pthread_mutex_unlock(&g_vk_shared.mu);
    return 1;
}

static void hyd_vk_shared_release_status(int gpu_unconfirmed) {
    pthread_mutex_lock(&g_vk_shared.mu);
    if (gpu_unconfirmed) {
        g_vk_shared.gpu_unconfirmed_leak = 1;
    }
    if (g_vk_shared.refs > 0) {
        g_vk_shared.refs--;
    }
    if (g_vk_shared.refs == 0 && g_vk_shared.valid) {
        hyd_vk_shared_destroy_locked();
    }
    pthread_mutex_unlock(&g_vk_shared.mu);
}

static void hyd_vk_shared_release(void) {
    hyd_vk_shared_release_status(0);
}

#ifdef HYD_TEST_VK_SHARED
static uint32_t g_test_shared_wait_idle_calls = 0u;
static uint32_t g_test_shared_destroy_dev_calls = 0u;
static uint32_t g_test_shared_destroy_inst_calls = 0u;
static VkResult g_test_shared_wait_idle_rc = VK_SUCCESS;

static VKAPI_ATTR VkResult VKAPI_CALL hyd_test_shared_wait_idle(VkDevice d) {
    (void)d;
    g_test_shared_wait_idle_calls++;
    return g_test_shared_wait_idle_rc;
}

static VKAPI_ATTR void VKAPI_CALL hyd_test_shared_destroy_dev(
    VkDevice d, const VkAllocationCallbacks *a) {
    (void)d;
    (void)a;
    g_test_shared_destroy_dev_calls++;
}

static VKAPI_ATTR void VKAPI_CALL hyd_test_shared_destroy_inst(
    VkInstance inst, const VkAllocationCallbacks *a) {
    (void)inst;
    (void)a;
    g_test_shared_destroy_inst_calls++;
}

int hyd_vk_shared_test_fault_teardown(void);
int hyd_vk_shared_test_fault_teardown(void) {
    /* Case 1: failed hyd_vkvid_close propagates gpu_unconfirmed=1 -> skips vkDestroyDevice/Instance
     * even if vkDeviceWaitIdle would return VK_SUCCESS (child objects were retained). */
    pthread_mutex_lock(&g_vk_shared.mu);
    if (g_vk_shared.refs != 0 || g_vk_shared.valid != 0) {
        pthread_mutex_unlock(&g_vk_shared.mu);
        return -1;
    }
    g_test_shared_wait_idle_calls = 0u;
    g_test_shared_destroy_dev_calls = 0u;
    g_test_shared_destroy_inst_calls = 0u;
    g_test_shared_wait_idle_rc = VK_SUCCESS;
    g_vk_shared.valid = 1;
    g_vk_shared.refs = 1;
    g_vk_shared.gpu_unconfirmed_leak = 0;
    g_vk_shared.dev = (VkDevice)(uintptr_t)0x1111u;
    g_vk_shared.inst = (VkInstance)(uintptr_t)0x2222u;
    g_vk_shared.dp.device_wait_idle = hyd_test_shared_wait_idle;
    g_vk_shared.dp.destroy_device = hyd_test_shared_destroy_dev;
    g_vk_shared.ip.destroy_instance = hyd_test_shared_destroy_inst;
    pthread_mutex_unlock(&g_vk_shared.mu);

    hyd_vk_shared_release_status(1);
    if (g_test_shared_destroy_dev_calls != 0u ||
        g_test_shared_destroy_inst_calls != 0u ||
        g_vk_shared.valid != 0 ||
        g_vk_shared.dev != VK_NULL_HANDLE) {
        return -2;
    }

    /* Case 2: normal release where vkDeviceWaitIdle returns VK_ERROR_OUT_OF_HOST_MEMORY ->
     * skips vkDestroyDevice and vkDestroyInstance. */
    pthread_mutex_lock(&g_vk_shared.mu);
    g_test_shared_wait_idle_calls = 0u;
    g_test_shared_destroy_dev_calls = 0u;
    g_test_shared_destroy_inst_calls = 0u;
    g_test_shared_wait_idle_rc = VK_ERROR_OUT_OF_HOST_MEMORY;
    g_vk_shared.valid = 1;
    g_vk_shared.refs = 1;
    g_vk_shared.gpu_unconfirmed_leak = 0;
    g_vk_shared.dev = (VkDevice)(uintptr_t)0x3333u;
    g_vk_shared.inst = (VkInstance)(uintptr_t)0x4444u;
    g_vk_shared.dp.device_wait_idle = hyd_test_shared_wait_idle;
    g_vk_shared.dp.destroy_device = hyd_test_shared_destroy_dev;
    g_vk_shared.ip.destroy_instance = hyd_test_shared_destroy_inst;
    pthread_mutex_unlock(&g_vk_shared.mu);

    hyd_vk_shared_release();
    if (g_test_shared_wait_idle_calls != 1u ||
        g_test_shared_destroy_dev_calls != 0u ||
        g_test_shared_destroy_inst_calls != 0u ||
        g_vk_shared.valid != 0) {
        return -3;
    }

    /* Case 3: healthy release with VK_SUCCESS destroys device and instance cleanly. */
    pthread_mutex_lock(&g_vk_shared.mu);
    g_test_shared_wait_idle_calls = 0u;
    g_test_shared_destroy_dev_calls = 0u;
    g_test_shared_destroy_inst_calls = 0u;
    g_test_shared_wait_idle_rc = VK_SUCCESS;
    g_vk_shared.valid = 1;
    g_vk_shared.refs = 1;
    g_vk_shared.gpu_unconfirmed_leak = 0;
    g_vk_shared.dev = (VkDevice)(uintptr_t)0x5555u;
    g_vk_shared.inst = (VkInstance)(uintptr_t)0x6666u;
    g_vk_shared.dp.device_wait_idle = hyd_test_shared_wait_idle;
    g_vk_shared.dp.destroy_device = hyd_test_shared_destroy_dev;
    g_vk_shared.ip.destroy_instance = hyd_test_shared_destroy_inst;
    pthread_mutex_unlock(&g_vk_shared.mu);

    hyd_vk_shared_release();
    if (g_test_shared_wait_idle_calls != 1u ||
        g_test_shared_destroy_dev_calls != 1u ||
        g_test_shared_destroy_inst_calls != 1u ||
        g_vk_shared.valid != 0) {
        return -4;
    }
    return 0;
}
#endif

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
static void hyd_vk_avdev_free(AVHWDeviceContext *ctx) {
    (void)ctx;
    hyd_vk_shared_release();
}
#endif
#endif /* __linux__ */

/* -------------------------------------------------------------------------- */
/* Dynamic Loader: libavutil + libavcodec                                     */
/* -------------------------------------------------------------------------- */

typedef struct HydAvLoader {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib_util;
    void *lib_codec;

    void (*av_log_set_level)(int level);
    unsigned (*avutil_version)(void);
    AVFrame *(*av_frame_alloc)(void);
    void (*av_frame_free)(AVFrame **frame);
    void (*av_frame_unref)(AVFrame *frame);
    void (*av_frame_move_ref)(AVFrame *dst, AVFrame *src);
    int (*av_frame_ref)(AVFrame *dst, const AVFrame *src);
    AVBufferRef *(*av_buffer_ref)(const AVBufferRef *buf);
    void (*av_buffer_unref)(AVBufferRef **buf);
    AVBufferRef *(*av_hwdevice_ctx_alloc)(enum AVHWDeviceType type);
    int (*av_hwdevice_ctx_init)(AVBufferRef *ref);
    int (*av_hwdevice_ctx_create)(
        AVBufferRef **device_ctx,
        enum AVHWDeviceType type,
        const char *device,
        AVDictionary *opts,
        int flags);
    int (*av_hwframe_transfer_data)(AVFrame *dst, const AVFrame *src, int flags);
    void (*av_dict_free)(AVDictionary **m);

    const AVCodec *(*avcodec_find_decoder_by_name)(const char *name);
    unsigned (*avcodec_version)(void);
    const AVCodecHWConfig *(*avcodec_get_hw_config)(const AVCodec *codec, int index);
    AVCodecContext *(*avcodec_alloc_context3)(const AVCodec *codec);
    void (*avcodec_free_context)(AVCodecContext **avctx);
    int (*avcodec_open2)(AVCodecContext *avctx, const AVCodec *codec, AVDictionary **options);
    int (*avcodec_send_packet)(AVCodecContext *avctx, const AVPacket *avpkt);
    int (*avcodec_receive_frame)(AVCodecContext *avctx, AVFrame *frame);
    void (*avcodec_flush_buffers)(AVCodecContext *avctx);
    AVPacket *(*av_packet_alloc)(void);
    void (*av_packet_free)(AVPacket **pkt);
    void (*av_packet_unref)(AVPacket *pkt);
} HydAvLoader;

static HydAvLoader g_av = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .tried = 0,
    .ok = 0,
};

static void *hyd_dlsym(void *lib, const char *name) {
    return dlsym(lib, name);
}

#if defined(__APPLE__)
static void *hyd_dlopen_av_checked(
    const char *const *candidates,
    const char *ver_sym,
    unsigned expected_major) {
    for (size_t i = 0; candidates[i] != NULL; i++) {
        void *lib = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (lib == NULL) {
            continue;
        }
        void *sym = hyd_dlsym(lib, ver_sym);
        unsigned (*ver_fn)(void) = NULL;
        if (sym != NULL) {
            memcpy(&ver_fn, &sym, sizeof(sym));
            if ((ver_fn() >> 16) == expected_major) {
                return lib;
            }
        }
        dlclose(lib);
    }
    return NULL;
}
#endif

static int hyd_av_load(void) {
    pthread_mutex_lock(&g_av.mu);
    if (g_av.tried) {
        int ok = g_av.ok;
        pthread_mutex_unlock(&g_av.mu);
        return ok;
    }
    g_av.tried = 1;

#if defined(__APPLE__)
    static const char *const k_avutil_candidates[] = {
        "libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "/opt/homebrew/lib/libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "libavutil.dylib",
        "/opt/homebrew/lib/libavutil.dylib",
        "/usr/local/lib/libavutil.dylib",
        NULL,
    };
    static const char *const k_avcodec_candidates[] = {
        "libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "/opt/homebrew/lib/libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "libavcodec.dylib",
        "/opt/homebrew/lib/libavcodec.dylib",
        "/usr/local/lib/libavcodec.dylib",
        NULL,
    };
    void *lu = hyd_dlopen_av_checked(
        k_avutil_candidates, "avutil_version", LIBAVUTIL_VERSION_MAJOR);
    if (lu == NULL) {
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }
    void *lc = hyd_dlopen_av_checked(
        k_avcodec_candidates, "avcodec_version", LIBAVCODEC_VERSION_MAJOR);
#else
    void *lu = dlopen("libavutil.so." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR), RTLD_LAZY | RTLD_LOCAL);
    if (lu == NULL) {
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }
    void *lc = dlopen("libavcodec.so." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR), RTLD_LAZY | RTLD_LOCAL);
#endif
    if (lc == NULL) {
        dlclose(lu);
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }
    g_av.lib_util = lu;
    g_av.lib_codec = lc;

#define HYD_LOAD_AVU(field) \
    do { \
        void *hyd_sym_ = hyd_dlsym(g_av.lib_util, #field); \
        if (!hyd_sym_) goto fail; \
        memcpy(&g_av.field, &hyd_sym_, sizeof(hyd_sym_)); \
    } while (0);
#define HYD_LOAD_AVC(field) \
    do { \
        void *hyd_sym_ = hyd_dlsym(g_av.lib_codec, #field); \
        if (!hyd_sym_) goto fail; \
        memcpy(&g_av.field, &hyd_sym_, sizeof(hyd_sym_)); \
    } while (0);

    HYD_LOAD_AVU(av_log_set_level)
    HYD_LOAD_AVU(avutil_version)
    HYD_LOAD_AVU(av_frame_alloc)
    HYD_LOAD_AVU(av_frame_free)
    HYD_LOAD_AVU(av_frame_unref)
    HYD_LOAD_AVU(av_frame_move_ref)
    HYD_LOAD_AVU(av_frame_ref)
    HYD_LOAD_AVU(av_buffer_ref)
    HYD_LOAD_AVU(av_buffer_unref)
    HYD_LOAD_AVU(av_hwdevice_ctx_alloc)
    HYD_LOAD_AVU(av_hwdevice_ctx_init)
    HYD_LOAD_AVU(av_hwdevice_ctx_create)
    HYD_LOAD_AVU(av_hwframe_transfer_data)
    HYD_LOAD_AVU(av_dict_free)

    HYD_LOAD_AVC(avcodec_find_decoder_by_name)
    HYD_LOAD_AVC(avcodec_version)
    HYD_LOAD_AVC(avcodec_get_hw_config)
    HYD_LOAD_AVC(avcodec_alloc_context3)
    HYD_LOAD_AVC(avcodec_free_context)
    HYD_LOAD_AVC(avcodec_open2)
    HYD_LOAD_AVC(avcodec_send_packet)
    HYD_LOAD_AVC(avcodec_receive_frame)
    HYD_LOAD_AVC(avcodec_flush_buffers)
    HYD_LOAD_AVC(av_packet_alloc)
    HYD_LOAD_AVC(av_packet_free)
    HYD_LOAD_AVC(av_packet_unref)

#undef HYD_LOAD_AVU
#undef HYD_LOAD_AVC

    if ((g_av.avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR ||
        (g_av.avcodec_version() >> 16) != LIBAVCODEC_VERSION_MAJOR) {
        goto fail;
    }

    g_av.av_log_set_level(AV_LOG_ERROR);
    g_av.ok = 1;
    pthread_mutex_unlock(&g_av.mu);
    return 1;

fail:
    if (g_av.lib_codec != NULL) {
        dlclose(g_av.lib_codec);
        g_av.lib_codec = NULL;
    }
    if (g_av.lib_util != NULL) {
        dlclose(g_av.lib_util);
        g_av.lib_util = NULL;
    }
    pthread_mutex_unlock(&g_av.mu);
    return 0;
}

int32_t hyd_vdec_is_ffmpeg_loaded(void) {
    pthread_mutex_lock(&g_av.mu);
    int32_t loaded = (g_av.lib_codec != NULL || g_av.lib_util != NULL) ? 1 : 0;
    pthread_mutex_unlock(&g_av.mu);
    return loaded;
}

/* -------------------------------------------------------------------------- */
/* Hardware Video Decoder                                                     */
/* -------------------------------------------------------------------------- */

typedef struct HydVideoDecoder {
    uint32_t codec_id;
    uint32_t requested_hwdec;
    uint32_t active_backend;
    enum AVPixelFormat hw_pix_fmt;

    AVCodecContext *ctx;
    AVBufferRef *hw_device_ctx;
    AVPacket *pkt;
    AVFrame *hw_frame;
    AVFrame *tmp_frame;
    AVFrame *sw_frame;
    AVFrame *latest_frame;

    int has_frame;
    int has_decoded_any;
    int hw_direct_vk;
    int uses_shared_vk;
    int sw_dirty;
    int bgra_dirty;

    uint8_t *pkt_buf;
    size_t pkt_buf_cap;

    uint8_t *config_buf;
    size_t config_buf_cap;
    size_t config_len;

    uint8_t *bgra_buf;
    size_t bgra_buf_cap;
    uint32_t bgra_w;
    uint32_t bgra_h;
    uint32_t bgra_stride;

#if defined(__linux__)
    HydVkVidDecoder *vk_direct;
    uint8_t *direct_nv12_buf;
    size_t direct_nv12_cap;
    int direct_nv12_dirty;
    HydVkVidFrameInfo direct_info;
#endif

    uint64_t frame_index;
} HydVideoDecoder;

static const char *hyd_codec_hw_name(uint32_t codec_id) {
    switch (codec_id) {
        case HYD_CODEC_H264: return "h264";
        case HYD_CODEC_H265: return "hevc";
        case HYD_CODEC_AV1:  return "av1";
        case HYD_CODEC_VP8:  return "vp8";
        case HYD_CODEC_VP9:  return "vp9";
        default:             return NULL;
    }
}

static enum AVPixelFormat hyd_get_hw_format(
    AVCodecContext *ctx,
    const enum AVPixelFormat *pix_fmts) {
    HydVideoDecoder *dec = (HydVideoDecoder *)ctx->opaque;
    if (dec != NULL && dec->hw_pix_fmt != AV_PIX_FMT_NONE) {
        for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
            if (*p == dec->hw_pix_fmt) {
                return *p;
            }
        }
    }
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
#if defined(__linux__)
        if (*p != AV_PIX_FMT_VULKAN && *p != AV_PIX_FMT_VAAPI) {
            return *p;
        }
#elif defined(__APPLE__)
        if (*p != AV_PIX_FMT_VIDEOTOOLBOX) {
            return *p;
        }
#else
        return *p;
#endif
    }
    return pix_fmts[0];
}

static enum AVPixelFormat hyd_find_hw_pix_fmt(
    const AVCodec *codec,
    enum AVHWDeviceType hw_type) {
    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = g_av.avcodec_get_hw_config(codec, i);
        if (cfg == NULL) {
            return AV_PIX_FMT_NONE;
        }
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0 &&
            cfg->device_type == hw_type) {
            return cfg->pix_fmt;
        }
    }
}

static void hyd_vdec_close_ctx(HydVideoDecoder *dec) {
    if (dec->ctx != NULL) {
        g_av.avcodec_free_context(&dec->ctx);
        dec->ctx = NULL;
    }
    if (dec->hw_frame != NULL) g_av.av_frame_unref(dec->hw_frame);
    if (dec->tmp_frame != NULL) g_av.av_frame_unref(dec->tmp_frame);
    if (dec->sw_frame != NULL) g_av.av_frame_unref(dec->sw_frame);
    dec->latest_frame = NULL;
    dec->has_frame = 0;
    dec->sw_dirty = 0;
    if (dec->hw_device_ctx != NULL) {
        g_av.av_buffer_unref(&dec->hw_device_ctx);
        dec->hw_device_ctx = NULL;
    }
    dec->uses_shared_vk = 0;
    dec->hw_pix_fmt = AV_PIX_FMT_NONE;
    dec->hw_direct_vk = 0;
}

#if defined(__linux__)
static AVBufferRef *hyd_vdec_create_shared_vk_hwdev(void) {
#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(59, 34, 100)
    /* FFmpeg 6.x uses legacy queue_family_* fields instead of qf[]. */
    return NULL;
#else
    if (!hyd_vk_shared_acquire(1, 0)) {
        return NULL;
    }
    AVBufferRef *hw_dev = g_av.av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (hw_dev == NULL) {
        hyd_vk_shared_release();
        return NULL;
    }
    AVHWDeviceContext *hdc = (AVHWDeviceContext *)hw_dev->data;
    hdc->free = hyd_vk_avdev_free;
    AVVulkanDeviceContext *vkctx = (AVVulkanDeviceContext *)hdc->hwctx;
    vkctx->get_proc_addr = g_vk.get_instance_proc_addr;
    vkctx->inst = g_vk_shared.inst;
    vkctx->phys_dev = g_vk_shared.phys;
    vkctx->act_dev = g_vk_shared.dev;
    vkctx->device_features = g_vk_shared.feats2;
    vkctx->enabled_inst_extensions = g_vk_shared.nb_inst_exts > 0 ? g_vk_shared.inst_exts : NULL;
    vkctx->nb_enabled_inst_extensions = g_vk_shared.nb_inst_exts;
    vkctx->enabled_dev_extensions = g_vk_shared.nb_dev_exts > 0 ? g_vk_shared.dev_exts : NULL;
    vkctx->nb_enabled_dev_extensions = g_vk_shared.nb_dev_exts;
    vkctx->lock_queue = hyd_vk_av_lock_queue;
    vkctx->unlock_queue = hyd_vk_av_unlock_queue;
    vkctx->nb_qf = 0;
    vkctx->qf[vkctx->nb_qf].idx = (int)g_vk_shared.gfx_family;
    vkctx->qf[vkctx->nb_qf].num = 1;
    vkctx->qf[vkctx->nb_qf].flags = g_vk_shared.gfx_flags;
    vkctx->qf[vkctx->nb_qf].video_caps = 0;
    vkctx->nb_qf++;
    if (g_vk_shared.video_family != UINT32_MAX &&
        g_vk_shared.video_family != g_vk_shared.gfx_family) {
        vkctx->qf[vkctx->nb_qf].idx = (int)g_vk_shared.video_family;
        vkctx->qf[vkctx->nb_qf].num = 1;
        vkctx->qf[vkctx->nb_qf].flags = g_vk_shared.video_flags;
        vkctx->qf[vkctx->nb_qf].video_caps = g_vk_shared.video_caps;
        vkctx->nb_qf++;
    } else if (g_vk_shared.video_family == g_vk_shared.gfx_family) {
        vkctx->qf[0].video_caps = g_vk_shared.video_caps;
    }

    if (g_av.av_hwdevice_ctx_init(hw_dev) < 0) {
        hdc->free = NULL;
        g_av.av_buffer_unref(&hw_dev);
        hyd_vk_shared_release();
        return NULL;
    }
    return hw_dev;
#endif
}
#endif /* __linux__ */

static int hyd_vdec_try_open_hw(
    HydVideoDecoder *dec,
    enum AVHWDeviceType hw_type,
    uint32_t backend_tag) {
    const char *name = hyd_codec_hw_name(dec->codec_id);
    if (name == NULL) {
        return 0;
    }
    const AVCodec *codec = g_av.avcodec_find_decoder_by_name(name);
    if (codec == NULL) {
        return 0;
    }
    enum AVPixelFormat pix_fmt = hyd_find_hw_pix_fmt(codec, hw_type);
    if (pix_fmt == AV_PIX_FMT_NONE) {
        return 0;
    }

    AVBufferRef *hw_dev = NULL;
    int shared_vk = 0;
#if defined(__linux__)
    if (hw_type == AV_HWDEVICE_TYPE_VULKAN) {
        hw_dev = hyd_vdec_create_shared_vk_hwdev();
        if (hw_dev != NULL) {
            shared_vk = 1;
        }
    }
#endif
    if (hw_dev == NULL) {
        if (g_av.av_hwdevice_ctx_create(&hw_dev, hw_type, NULL, NULL, 0) < 0 || hw_dev == NULL) {
            return 0;
        }
    }

    AVCodecContext *ctx = g_av.avcodec_alloc_context3(codec);
    if (ctx == NULL) {
        g_av.av_buffer_unref(&hw_dev);
        return 0;
    }

    AVBufferRef *dev_ref = g_av.av_buffer_ref(hw_dev);
    if (dev_ref == NULL) {
        g_av.avcodec_free_context(&ctx);
        g_av.av_buffer_unref(&hw_dev);
        return 0;
    }

    dec->hw_pix_fmt = pix_fmt;
    ctx->opaque = dec;
    ctx->get_format = hyd_get_hw_format;
    ctx->hw_device_ctx = dev_ref;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->thread_count = 1;

    if (g_av.avcodec_open2(ctx, codec, NULL) < 0) {
        g_av.avcodec_free_context(&ctx);
        g_av.av_buffer_unref(&hw_dev);
        dec->hw_pix_fmt = AV_PIX_FMT_NONE;
        return 0;
    }

    dec->ctx = ctx;
    dec->hw_device_ctx = hw_dev;
    dec->uses_shared_vk = shared_vk;
    dec->active_backend = backend_tag;
    return 1;
}

static int hyd_vdec_try_open_sw(HydVideoDecoder *dec) {
    const AVCodec *codec = NULL;
    if (dec->codec_id == HYD_CODEC_AV1) {
        codec = g_av.avcodec_find_decoder_by_name("libdav1d");
        if (codec == NULL) {
            codec = g_av.avcodec_find_decoder_by_name("av1");
        }
    } else {
        const char *name = hyd_codec_hw_name(dec->codec_id);
        if (name != NULL) {
            codec = g_av.avcodec_find_decoder_by_name(name);
        }
    }
    if (codec == NULL) {
        return 0;
    }

    AVCodecContext *ctx = g_av.avcodec_alloc_context3(codec);
    if (ctx == NULL) {
        return 0;
    }
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->thread_count = 0;
    ctx->thread_type = FF_THREAD_SLICE;

    if (g_av.avcodec_open2(ctx, codec, NULL) < 0) {
        g_av.avcodec_free_context(&ctx);
        return 0;
    }

    dec->ctx = ctx;
    dec->hw_device_ctx = NULL;
    dec->hw_pix_fmt = AV_PIX_FMT_NONE;
    dec->active_backend = HYD_DEC_SOFTWARE;
    return 1;
}

#if defined(__linux__)
static int hyd_vdec_try_open_direct_vk(HydVideoDecoder *dec) {
    if (dec->codec_id != HYD_CODEC_H264 && dec->codec_id != HYD_CODEC_H265) {
        return 0;
    }
    if (!hyd_vk_shared_acquire(1, 0)) {
        return 0;
    }
    HydVkVidHost host;
    memset(&host, 0, sizeof(host));
    host.inst = g_vk_shared.inst;
    host.phys = g_vk_shared.phys;
    host.dev = g_vk_shared.dev;
    host.mem_props = g_vk_shared.mem_props;
    host.get_instance_proc_addr = g_vk.get_instance_proc_addr;
    host.get_device_proc_addr = g_vk_shared.ip.get_device_proc_addr;
    host.video_family = g_vk_shared.video_family;
    host.gfx_family = g_vk_shared.gfx_family;
    host.video_queue = g_vk_shared.video_queue;
    host.gfx_queue = g_vk_shared.gfx_queue;
    host.lock_q = hyd_vk_shared_lock_q;
    host.unlock_q = hyd_vk_shared_unlock_q;
    host.video_caps = g_vk_shared.video_caps;
    host.has_vmaint1 = (g_vk_shared.has_vmaint1 && g_vk_shared.vmaint1.videoMaintenance1) ? 1 : 0;

    HydVkVidDecoder *vkd = hyd_vkvid_open(dec->codec_id, &host);
    if (vkd == NULL) {
        hyd_vk_shared_release();
        return 0;
    }
    dec->vk_direct = vkd;
    dec->active_backend = HYD_DEC_VULKAN_VIDEO;
    dec->hw_direct_vk = 1;
    dec->uses_shared_vk = 1;
    return 1;
}

static void hyd_vdec_close_direct_vk(HydVideoDecoder *dec) {
    if (dec->vk_direct != NULL) {
        int close_rc = hyd_vkvid_close(dec->vk_direct);
        dec->vk_direct = NULL;
        if (dec->uses_shared_vk) {
            hyd_vk_shared_release_status(close_rc != HYD_VKVID_OK);
            dec->uses_shared_vk = 0;
        }
        dec->hw_direct_vk = 0;
    }
    dec->direct_nv12_dirty = 0;
}
#endif

static int hyd_vdec_open_ffmpeg(HydVideoDecoder *dec) {
    if (!hyd_av_load()) {
        return 0;
    }
    if (dec->pkt == NULL) dec->pkt = g_av.av_packet_alloc();
    if (dec->hw_frame == NULL) dec->hw_frame = g_av.av_frame_alloc();
    if (dec->tmp_frame == NULL) dec->tmp_frame = g_av.av_frame_alloc();
    if (dec->sw_frame == NULL) dec->sw_frame = g_av.av_frame_alloc();
    if (!dec->pkt || !dec->hw_frame || !dec->tmp_frame || !dec->sw_frame) {
        return 0;
    }

    int opened = 0;
#if defined(__linux__)
    if (dec->requested_hwdec == 0 || dec->requested_hwdec == 1) {
        if (!opened) {
            opened = hyd_vdec_try_open_hw(dec, AV_HWDEVICE_TYPE_VULKAN, HYD_DEC_VULKAN_VIDEO);
        }
        if (!opened) {
            opened = hyd_vdec_try_open_hw(dec, AV_HWDEVICE_TYPE_VAAPI, HYD_DEC_VAAPI);
        }
        if (!opened) {
            opened = hyd_vdec_try_open_sw(dec);
        }
    } else if (dec->requested_hwdec == 2) {
        opened = hyd_vdec_try_open_hw(dec, AV_HWDEVICE_TYPE_VAAPI, HYD_DEC_VAAPI);
        if (!opened) {
            opened = hyd_vdec_try_open_sw(dec);
        }
    } else {
        opened = hyd_vdec_try_open_sw(dec);
    }
#elif defined(__APPLE__)
    if (dec->requested_hwdec == 0 || dec->requested_hwdec == HYD_DEC_VIDEOTOOLBOX) {
        opened = hyd_vdec_try_open_hw(dec, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, HYD_DEC_VIDEOTOOLBOX);
        if (!opened) {
            opened = hyd_vdec_try_open_sw(dec);
        }
    } else {
        opened = hyd_vdec_try_open_sw(dec);
    }
#else
    (void)hyd_vdec_try_open_hw;
    opened = hyd_vdec_try_open_sw(dec);
#endif
    return opened;
}

uint64_t hyd_vdec_open(
    uint32_t codec_id,
    uint32_t requested_hwdec,
    uint32_t *out_active_backend) {
    if (out_active_backend != NULL) {
        *out_active_backend = HYD_DEC_NONE;
    }
    if (hyd_codec_hw_name(codec_id) == NULL) {
        return 0;
    }

    HydVideoDecoder *dec = (HydVideoDecoder *)calloc(1, sizeof(*dec));
    if (dec == NULL) {
        return 0;
    }
    dec->codec_id = codec_id;
    dec->requested_hwdec = requested_hwdec;
    dec->hw_pix_fmt = AV_PIX_FMT_NONE;

#if defined(__linux__)
    if ((codec_id == HYD_CODEC_H264 || codec_id == HYD_CODEC_H265) &&
        (requested_hwdec == 0 || requested_hwdec == 1)) {
        if (hyd_vdec_try_open_direct_vk(dec)) {
            if (out_active_backend != NULL) {
                *out_active_backend = dec->active_backend;
            }
            return (uint64_t)(uintptr_t)dec;
        }
    }
#endif

    if (!hyd_vdec_open_ffmpeg(dec)) {
        hyd_vdec_close((uint64_t)(uintptr_t)dec);
        return 0;
    }

    if (out_active_backend != NULL) {
        *out_active_backend = dec->active_backend;
    }
    return (uint64_t)(uintptr_t)dec;
}

static int hyd_vdec_prepare_pkt(
    HydVideoDecoder *dec,
    const uint8_t *data,
    size_t len,
    int64_t pts_us) {
    if (len > (size_t)INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return -1;
    }
    size_t need = len + AV_INPUT_BUFFER_PADDING_SIZE;
    if (need > dec->pkt_buf_cap) {
        uint8_t *nb = (uint8_t *)realloc(dec->pkt_buf, need);
        if (nb == NULL) {
            return -1;
        }
        dec->pkt_buf = nb;
        dec->pkt_buf_cap = need;
    }
    if (len > 0) {
        memcpy(dec->pkt_buf, data, len);
    }
    memset(dec->pkt_buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);

    g_av.av_packet_unref(dec->pkt);
    dec->pkt->data = dec->pkt_buf;
    dec->pkt->size = (int)len;
    dec->pkt->pts = pts_us;
    dec->pkt->dts = pts_us;
    return 0;
}

static int hyd_vdec_send_and_drain(
    HydVideoDecoder *dec,
    const uint8_t *data,
    size_t len,
    int64_t pts_us,
    int *out_got_frame) {
    *out_got_frame = 0;
    if (hyd_vdec_prepare_pkt(dec, data, len, pts_us) < 0) {
        return -1;
    }

    int send_rc = g_av.avcodec_send_packet(dec->ctx, dec->pkt);
    g_av.av_packet_unref(dec->pkt);
    if (send_rc < 0 && send_rc != AVERROR(EAGAIN)) {
        return send_rc;
    }

    int got = 0;
    for (;;) {
        int r = g_av.avcodec_receive_frame(dec->ctx, dec->tmp_frame);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
            break;
        }
        if (r < 0) {
            return r;
        }
        g_av.av_frame_unref(dec->hw_frame);
        g_av.av_frame_move_ref(dec->hw_frame, dec->tmp_frame);
        got = 1;
    }

    if (send_rc == AVERROR(EAGAIN)) {
        if (hyd_vdec_prepare_pkt(dec, data, len, pts_us) < 0) {
            return -1;
        }
        send_rc = g_av.avcodec_send_packet(dec->ctx, dec->pkt);
        g_av.av_packet_unref(dec->pkt);
        if (send_rc < 0 && send_rc != AVERROR(EAGAIN)) {
            return send_rc;
        }
        for (;;) {
            int r = g_av.avcodec_receive_frame(dec->ctx, dec->tmp_frame);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
                break;
            }
            if (r < 0) {
                return r;
            }
            g_av.av_frame_unref(dec->hw_frame);
            g_av.av_frame_move_ref(dec->hw_frame, dec->tmp_frame);
            got = 1;
        }
    }

    if (got) {
#if defined(__linux__)
        if (dec->hw_frame->format == AV_PIX_FMT_VULKAN && dec->uses_shared_vk) {
            /* Zero-copy path: defer av_hwframe_transfer_data until a CPU consumer asks. */
            dec->hw_direct_vk = 1;
            dec->sw_dirty = 1;
            dec->latest_frame = dec->hw_frame;
        } else if (dec->hw_frame->format == AV_PIX_FMT_VULKAN ||
                   dec->hw_frame->format == AV_PIX_FMT_VAAPI) {
            dec->hw_direct_vk = (dec->hw_frame->format == AV_PIX_FMT_VULKAN) ? 1 : 0;
            g_av.av_frame_unref(dec->sw_frame);
            int tr = g_av.av_hwframe_transfer_data(dec->sw_frame, dec->hw_frame, 0);
            if (tr < 0) {
                return tr;
            }
            dec->sw_frame->pts = dec->hw_frame->pts;
            if (dec->sw_frame->colorspace == AVCOL_SPC_UNSPECIFIED) {
                dec->sw_frame->colorspace = dec->hw_frame->colorspace;
            }
            if (dec->sw_frame->color_range == AVCOL_RANGE_UNSPECIFIED) {
                dec->sw_frame->color_range = dec->hw_frame->color_range;
            }
            dec->sw_dirty = 0;
            dec->latest_frame = dec->sw_frame;
        } else
#elif defined(__APPLE__)
        if (dec->hw_frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            /* Zero-copy path: defer av_hwframe_transfer_data until a CPU consumer asks. */
            dec->hw_direct_vk = 0;
            dec->sw_dirty = 1;
            dec->latest_frame = dec->hw_frame;
        } else
#endif
        {
            dec->hw_direct_vk = 0;
            dec->sw_dirty = 0;
            if (dec->active_backend != HYD_DEC_SOFTWARE) {
                dec->active_backend = HYD_DEC_SOFTWARE;
            }
            dec->latest_frame = dec->hw_frame;
        }
        dec->has_frame = 1;
        dec->has_decoded_any = 1;
        dec->bgra_dirty = 1;
        dec->frame_index++;
        *out_got_frame = 1;
    }

    return 0;
}

static int hyd_vdec_fallback_to_sw(
    HydVideoDecoder *dec,
    const uint8_t *data,
    size_t len,
    int64_t pts_us,
    int32_t is_config,
    int *out_got_frame) {
    hyd_vdec_close_ctx(dec);
    g_av.av_frame_unref(dec->hw_frame);
    g_av.av_frame_unref(dec->tmp_frame);
    g_av.av_frame_unref(dec->sw_frame);
    dec->latest_frame = NULL;
    dec->has_frame = 0;
    if (!hyd_vdec_try_open_sw(dec)) {
        return -1;
    }
    if (!is_config && dec->config_len > 0) {
        int cfg_got = 0;
        (void)hyd_vdec_send_and_drain(dec, dec->config_buf, dec->config_len, 0, &cfg_got);
    }
    return hyd_vdec_send_and_drain(dec, data, len, pts_us, out_got_frame);
}

int32_t hyd_vdec_decode_packet(
    uint64_t handle,
    const uint8_t *data,
    size_t len,
    int64_t pts_us,
    int32_t is_config,
    HydFrameMetrics *out_metrics) {
    HydVideoDecoder *dec = (HydVideoDecoder *)(uintptr_t)handle;
    if (dec == NULL) {
        return -1;
    }
    if (data == NULL && len > 0) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }

    if (is_config) {
        if (len > dec->config_buf_cap) {
            uint8_t *nb = (uint8_t *)realloc(dec->config_buf, len);
            if (nb != NULL) {
                dec->config_buf = nb;
                dec->config_buf_cap = len;
            }
        }
        if (dec->config_buf_cap >= len) {
            memcpy(dec->config_buf, data, len);
            dec->config_len = len;
        }
    }

#if defined(__linux__)
    if (dec->vk_direct != NULL) {
        uint64_t t0 = hyd_now_us();
        HydVkVidFrameInfo info;
        memset(&info, 0, sizeof(info));
        int drc = hyd_vkvid_decode_packet(dec->vk_direct, data, len, pts_us, is_config, &info);
        if (drc == HYD_VKVID_FRAME) {
            dec->direct_info = info;
            dec->has_frame = 1;
            dec->has_decoded_any = 1;
            dec->direct_nv12_dirty = 1;
            dec->bgra_dirty = 1;
            dec->frame_index = info.frame_index;
            uint64_t t1 = hyd_now_us();
            if (out_metrics != NULL) {
                memset(out_metrics, 0, sizeof(*out_metrics));
                out_metrics->width = info.disp_w;
                out_metrics->height = info.disp_h;
                out_metrics->dec_backend = dec->active_backend;
                out_metrics->decode_us = t1 >= t0 ? (t1 - t0) : 0;
                out_metrics->frame_index = dec->frame_index;
            }
            return 1;
        }
        if (drc == HYD_VKVID_OK) {
            uint64_t t1 = hyd_now_us();
            if (out_metrics != NULL) {
                memset(out_metrics, 0, sizeof(*out_metrics));
                if (dec->has_frame) {
                    out_metrics->width = dec->direct_info.disp_w;
                    out_metrics->height = dec->direct_info.disp_h;
                }
                out_metrics->dec_backend = dec->active_backend;
                out_metrics->decode_us = t1 >= t0 ? (t1 - t0) : 0;
                out_metrics->frame_index = dec->frame_index;
            }
            return 0;
        }
        if (!dec->has_decoded_any) {
            /* Seamless fallback to FFmpeg before any frame has been output. */
            hyd_vdec_close_direct_vk(dec);
            dec->has_frame = 0;
            dec->direct_nv12_dirty = 0;
            if (!hyd_vdec_open_ffmpeg(dec)) {
                return -1;
            }
            if (!is_config && dec->config_len > 0) {
                int cfg_got = 0;
                (void)hyd_vdec_send_and_drain(dec, dec->config_buf, dec->config_len, 0, &cfg_got);
            }
        } else {
            return drc;
        }
    }
#endif

    if (dec->ctx == NULL) {
        return -1;
    }

    uint64_t t0 = hyd_now_us();
    int got_frame = 0;
    int rc = hyd_vdec_send_and_drain(dec, data, len, pts_us, &got_frame);
    if (rc < 0 && !dec->has_decoded_any && dec->active_backend != HYD_DEC_SOFTWARE) {
        rc = hyd_vdec_fallback_to_sw(dec, data, len, pts_us, is_config, &got_frame);
    }
    uint64_t t1 = hyd_now_us();

    if (out_metrics != NULL) {
        memset(out_metrics, 0, sizeof(*out_metrics));
        if (dec->has_frame && dec->latest_frame != NULL) {
            out_metrics->width = (uint32_t)(dec->latest_frame->width > 0 ? dec->latest_frame->width : 0);
            out_metrics->height = (uint32_t)(dec->latest_frame->height > 0 ? dec->latest_frame->height : 0);
        }
        out_metrics->dec_backend = dec->active_backend;
        out_metrics->decode_us = t1 >= t0 ? (t1 - t0) : 0;
        out_metrics->frame_index = dec->frame_index;
    }

    if (rc < 0) {
        return rc;
    }
    return got_frame ? 1 : 0;
}

static inline void hyd_store_bgra_px(uint8_t *d, uint8_t b, uint8_t g, uint8_t r) {
    uint32_t px = (uint32_t)b | ((uint32_t)g << 8) | ((uint32_t)r << 16) | 0xFF000000u;
    memcpy(d, &px, sizeof(px));
}

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
static int hyd_cpu_has_avx2(void) {
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v < 0) {
        v = __builtin_cpu_supports("avx2") ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v;
}
#endif

static inline void hyd_yuv_coeffs(
    int full_range,
    int bt709,
    int32_t *out_y_off,
    int32_t *out_cy,
    int32_t *out_crv,
    int32_t *out_cgu,
    int32_t *out_cgv,
    int32_t *out_cbu) {
    if (full_range) {
        *out_y_off = 0;
        *out_cy = 256;
        if (bt709) {
            *out_crv = 403; *out_cgu = 48; *out_cgv = 120; *out_cbu = 475;
        } else {
            *out_crv = 359; *out_cgu = 88; *out_cgv = 183; *out_cbu = 454;
        }
    } else {
        *out_y_off = 16;
        *out_cy = 298;
        if (bt709) {
            *out_crv = 459; *out_cgu = 55; *out_cgv = 136; *out_cbu = 541;
        } else {
            *out_crv = 409; *out_cgu = 100; *out_cgv = 208; *out_cbu = 516;
        }
    }
}

static void hyd_convert_nv12_row_scalar(
    const uint8_t *y_row,
    const uint8_t *uv_row,
    uint8_t *d,
    int x_start,
    int w,
    int32_t y_off,
    int32_t cy,
    int32_t crv,
    int32_t cgu,
    int32_t cgv,
    int32_t cbu) {
    for (int x = x_start; x < w; x++) {
        int32_t yy = ((int32_t)y_row[x] - y_off) * cy + 128;
        int32_t u = (int32_t)uv_row[(x & ~1)] - 128;
        int32_t v = (int32_t)uv_row[(x & ~1) + 1] - 128;
        hyd_store_bgra_px(
            d + (size_t)x * 4u,
            hyd_clamp_u8((yy + cbu * u) >> 8),
            hyd_clamp_u8((yy - cgu * u - cgv * v) >> 8),
            hyd_clamp_u8((yy + crv * v) >> 8));
    }
}

static void hyd_convert_yuv420p_row_scalar(
    const uint8_t *y_row,
    const uint8_t *u_row,
    const uint8_t *v_row,
    uint8_t *d,
    int x_start,
    int w,
    int32_t y_off,
    int32_t cy,
    int32_t crv,
    int32_t cgu,
    int32_t cgv,
    int32_t cbu) {
    for (int x = x_start; x < w; x++) {
        int32_t yy = ((int32_t)y_row[x] - y_off) * cy + 128;
        int32_t u = (int32_t)u_row[x >> 1] - 128;
        int32_t v = (int32_t)v_row[x >> 1] - 128;
        hyd_store_bgra_px(
            d + (size_t)x * 4u,
            hyd_clamp_u8((yy + cbu * u) >> 8),
            hyd_clamp_u8((yy - cgu * u - cgv * v) >> 8),
            hyd_clamp_u8((yy + crv * v) >> 8));
    }
}

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
__attribute__((target("avx2")))
static inline void hyd_store_16_yuv_q4_avx2(
    uint8_t *d,
    __m256i yy,
    __m256i ub,
    __m256i ugvg,
    __m256i vr,
    __m256i va,
    int use_stream) {
    __m256i b = _mm256_srai_epi16(_mm256_add_epi16(yy, ub), 4);
    __m256i g = _mm256_srai_epi16(_mm256_add_epi16(yy, ugvg), 4);
    __m256i r = _mm256_srai_epi16(_mm256_add_epi16(yy, vr), 4);
    __m256i bu = _mm256_packus_epi16(b, b);
    __m256i gu = _mm256_packus_epi16(g, g);
    __m256i ru = _mm256_packus_epi16(r, r);
    __m256i bg = _mm256_unpacklo_epi8(bu, gu);
    __m256i ra = _mm256_unpacklo_epi8(ru, va);
    __m256i p0 = _mm256_unpacklo_epi16(bg, ra);
    __m256i p1 = _mm256_unpackhi_epi16(bg, ra);
    __m256i out0 = _mm256_permute2x128_si256(p0, p1, 0x20);
    __m256i out1 = _mm256_permute2x128_si256(p0, p1, 0x31);
    if (use_stream) {
        _mm256_stream_si256((__m256i *)d, out0);
        _mm256_stream_si256((__m256i *)(d + 32u), out1);
    } else {
        _mm256_storeu_si256((__m256i *)d, out0);
        _mm256_storeu_si256((__m256i *)(d + 32u), out1);
    }
}

__attribute__((target("avx2")))
static void hyd_convert_nv12_to_bgra_avx2(
    const uint8_t *yp,
    int y_stride,
    const uint8_t *uvp,
    int uv_stride,
    uint8_t *dst,
    uint32_t dst_stride,
    int w,
    int h,
    int32_t y_off,
    int32_t cy,
    int32_t crv,
    int32_t cgu,
    int32_t cgv,
    int32_t cbu) {
    /* Q4 16-bit fixed-point:
     *   mulhi_epi16((y - y_off) << 6, cy * 64) == ((y - y_off) * cy) >> 4
     *   mulhi_epi16((u - 128) << 7, c * 32)    == ((u - 128) * c) >> 4
     * Max sum magnitude fits easily in int16_t ([-4626, 9053]), max_diff <= 1 vs scalar. */
    const __m256i vy_off = _mm256_set1_epi16((int16_t)y_off);
    const __m256i vcy = _mm256_set1_epi16((int16_t)(cy * 64));
    const __m256i vcrv = _mm256_set1_epi16((int16_t)(crv * 32));
    const __m256i vncgu = _mm256_set1_epi16((int16_t)(-cgu * 32));
    const __m256i vncgv = _mm256_set1_epi16((int16_t)(-cgv * 32));
    const __m256i vcbu = _mm256_set1_epi16((int16_t)(cbu * 32));
    const __m256i v128 = _mm256_set1_epi16(128);
    const __m256i v8 = _mm256_set1_epi16(8);
    const __m256i va = _mm256_set1_epi8((char)255);
    const __m128i u_mask = _mm_setr_epi8(0, 0, 2, 2, 4, 4, 6, 6, 8, 8, 10, 10, 12, 12, 14, 14);
    const __m128i v_mask = _mm_setr_epi8(1, 1, 3, 3, 5, 5, 7, 7, 9, 9, 11, 11, 13, 13, 15, 15);
    const int use_stream = ((((uintptr_t)dst | (size_t)dst_stride) & 31u) == 0u);

    int y = 0;
    for (; y + 1 < h; y += 2) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *y1 = y0 + (size_t)y_stride;
        const uint8_t *uv = uvp + (size_t)(y >> 1) * (size_t)uv_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        uint8_t *d1 = d0 + (size_t)dst_stride;

        int x = 0;
        for (; x + 16 <= w; x += 16) {
            __m128i uv16 = _mm_loadu_si128((const __m128i *)(uv + x));
            __m256i u = _mm256_slli_epi16(
                _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_shuffle_epi8(uv16, u_mask)), v128), 7);
            __m256i v = _mm256_slli_epi16(
                _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_shuffle_epi8(uv16, v_mask)), v128), 7);
            __m256i ub = _mm256_mulhi_epi16(u, vcbu);
            __m256i ugvg = _mm256_add_epi16(_mm256_mulhi_epi16(u, vncgu), _mm256_mulhi_epi16(v, vncgv));
            __m256i vr = _mm256_mulhi_epi16(v, vcrv);

            __m256i yy0 = _mm256_add_epi16(
                _mm256_mulhi_epi16(
                    _mm256_slli_epi16(
                        _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(y0 + x))), vy_off), 6),
                    vcy),
                v8);
            __m256i yy1 = _mm256_add_epi16(
                _mm256_mulhi_epi16(
                    _mm256_slli_epi16(
                        _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(y1 + x))), vy_off), 6),
                    vcy),
                v8);

            size_t doff = (size_t)x * 4u;
            hyd_store_16_yuv_q4_avx2(d0 + doff, yy0, ub, ugvg, vr, va, use_stream);
            hyd_store_16_yuv_q4_avx2(d1 + doff, yy1, ub, ugvg, vr, va, use_stream);
        }
        if (x < w) {
            hyd_convert_nv12_row_scalar(y0, uv, d0, x, w, y_off, cy, crv, cgu, cgv, cbu);
            hyd_convert_nv12_row_scalar(y1, uv, d1, x, w, y_off, cy, crv, cgu, cgv, cbu);
        }
    }
    if (y < h) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *uv = uvp + (size_t)(y >> 1) * (size_t)uv_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        hyd_convert_nv12_row_scalar(y0, uv, d0, 0, w, y_off, cy, crv, cgu, cgv, cbu);
    }
    if (use_stream) {
        _mm_sfence();
    }
}

__attribute__((target("avx2")))
static void hyd_convert_yuv420p_to_bgra_avx2(
    const uint8_t *yp,
    int y_stride,
    const uint8_t *up,
    int u_stride,
    const uint8_t *vp,
    int v_stride,
    uint8_t *dst,
    uint32_t dst_stride,
    int w,
    int h,
    int32_t y_off,
    int32_t cy,
    int32_t crv,
    int32_t cgu,
    int32_t cgv,
    int32_t cbu) {
    const __m256i vy_off = _mm256_set1_epi16((int16_t)y_off);
    const __m256i vcy = _mm256_set1_epi16((int16_t)(cy * 64));
    const __m256i vcrv = _mm256_set1_epi16((int16_t)(crv * 32));
    const __m256i vncgu = _mm256_set1_epi16((int16_t)(-cgu * 32));
    const __m256i vncgv = _mm256_set1_epi16((int16_t)(-cgv * 32));
    const __m256i vcbu = _mm256_set1_epi16((int16_t)(cbu * 32));
    const __m256i v128 = _mm256_set1_epi16(128);
    const __m256i v8 = _mm256_set1_epi16(8);
    const __m256i va = _mm256_set1_epi8((char)255);
    const int use_stream = ((((uintptr_t)dst | (size_t)dst_stride) & 31u) == 0u);

    int y = 0;
    for (; y + 1 < h; y += 2) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *y1 = y0 + (size_t)y_stride;
        const uint8_t *ur = up + (size_t)(y >> 1) * (size_t)u_stride;
        const uint8_t *vr_row = vp + (size_t)(y >> 1) * (size_t)v_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        uint8_t *d1 = d0 + (size_t)dst_stride;

        int x = 0;
        for (; x + 16 <= w; x += 16) {
            __m128i u8 = _mm_loadl_epi64((const __m128i *)(ur + (x >> 1)));
            __m128i v8_in = _mm_loadl_epi64((const __m128i *)(vr_row + (x >> 1)));
            __m256i u = _mm256_slli_epi16(
                _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_unpacklo_epi8(u8, u8)), v128), 7);
            __m256i v = _mm256_slli_epi16(
                _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_unpacklo_epi8(v8_in, v8_in)), v128), 7);
            __m256i ub = _mm256_mulhi_epi16(u, vcbu);
            __m256i ugvg = _mm256_add_epi16(_mm256_mulhi_epi16(u, vncgu), _mm256_mulhi_epi16(v, vncgv));
            __m256i vr = _mm256_mulhi_epi16(v, vcrv);

            __m256i yy0 = _mm256_add_epi16(
                _mm256_mulhi_epi16(
                    _mm256_slli_epi16(
                        _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(y0 + x))), vy_off), 6),
                    vcy),
                v8);
            __m256i yy1 = _mm256_add_epi16(
                _mm256_mulhi_epi16(
                    _mm256_slli_epi16(
                        _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(y1 + x))), vy_off), 6),
                    vcy),
                v8);

            size_t doff = (size_t)x * 4u;
            hyd_store_16_yuv_q4_avx2(d0 + doff, yy0, ub, ugvg, vr, va, use_stream);
            hyd_store_16_yuv_q4_avx2(d1 + doff, yy1, ub, ugvg, vr, va, use_stream);
        }
        if (x < w) {
            hyd_convert_yuv420p_row_scalar(y0, ur, vr_row, d0, x, w, y_off, cy, crv, cgu, cgv, cbu);
            hyd_convert_yuv420p_row_scalar(y1, ur, vr_row, d1, x, w, y_off, cy, crv, cgu, cgv, cbu);
        }
    }
    if (y < h) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *ur = up + (size_t)(y >> 1) * (size_t)u_stride;
        const uint8_t *vr_row = vp + (size_t)(y >> 1) * (size_t)v_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        hyd_convert_yuv420p_row_scalar(y0, ur, vr_row, d0, 0, w, y_off, cy, crv, cgu, cgv, cbu);
    }
    if (use_stream) {
        _mm_sfence();
    }
}
#endif

#if defined(__aarch64__)
static inline void hyd_store_16_yuv_q4_neon(
    uint8_t *d,
    int16x8_t yy_lo,
    int16x8_t yy_hi,
    int16x8_t ub_lo,
    int16x8_t ub_hi,
    int16x8_t ugvg_lo,
    int16x8_t ugvg_hi,
    int16x8_t vr_lo,
    int16x8_t vr_hi,
    uint8x16_t va) {
    uint8x16_t b = vcombine_u8(
        vqshrun_n_s16(vaddq_s16(yy_lo, ub_lo), 4),
        vqshrun_n_s16(vaddq_s16(yy_hi, ub_hi), 4));
    uint8x16_t g = vcombine_u8(
        vqshrun_n_s16(vaddq_s16(yy_lo, ugvg_lo), 4),
        vqshrun_n_s16(vaddq_s16(yy_hi, ugvg_hi), 4));
    uint8x16_t r = vcombine_u8(
        vqshrun_n_s16(vaddq_s16(yy_lo, vr_lo), 4),
        vqshrun_n_s16(vaddq_s16(yy_hi, vr_hi), 4));
    uint8x16x4_t px = { { b, g, r, va } };
    vst4q_u8(d, px);
}

static void hyd_convert_nv12_to_bgra_neon(
    const uint8_t *yp,
    int y_stride,
    const uint8_t *uvp,
    int uv_stride,
    uint8_t *dst,
    uint32_t dst_stride,
    int w,
    int h,
    int32_t y_off,
    int32_t cy,
    int32_t crv,
    int32_t cgu,
    int32_t cgv,
    int32_t cbu) {
    /* Q4 fixed-point via vqdmulhq_s16: (a * b * 2) >> 16 == (a * b) >> 15.
     *   ((y - y_off) << 6) * (cy * 32) >> 15 == ((y - y_off) * cy) >> 4
     *   ((u - 128) << 7)   * (c * 16)  >> 15 == ((u - 128) * c) >> 4 */
    const int16x8_t vy_off = vdupq_n_s16((int16_t)y_off);
    const int16x8_t vcy = vdupq_n_s16((int16_t)(cy * 32));
    const int16x8_t vcrv = vdupq_n_s16((int16_t)(crv * 16));
    const int16x8_t vncgu = vdupq_n_s16((int16_t)(-cgu * 16));
    const int16x8_t vncgv = vdupq_n_s16((int16_t)(-cgv * 16));
    const int16x8_t vcbu = vdupq_n_s16((int16_t)(cbu * 16));
    const int16x8_t v128 = vdupq_n_s16(128);
    const int16x8_t v8 = vdupq_n_s16(8);
    const uint8x16_t va = vdupq_n_u8(255u);

    int y = 0;
    for (; y + 1 < h; y += 2) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *y1 = y0 + (size_t)y_stride;
        const uint8_t *uv = uvp + (size_t)(y >> 1) * (size_t)uv_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        uint8_t *d1 = d0 + (size_t)dst_stride;

        int x = 0;
        for (; x + 16 <= w; x += 16) {
            uint8x8x2_t uv8 = vld2_u8(uv + x);
            int16x8_t u = vshlq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uv8.val[0])), v128), 7);
            int16x8_t v = vshlq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uv8.val[1])), v128), 7);
            int16x8_t ub8 = vqdmulhq_s16(u, vcbu);
            int16x8_t ugvg8 = vaddq_s16(vqdmulhq_s16(u, vncgu), vqdmulhq_s16(v, vncgv));
            int16x8_t vr8 = vqdmulhq_s16(v, vcrv);
            int16x8_t ub_lo = vzip1q_s16(ub8, ub8);
            int16x8_t ub_hi = vzip2q_s16(ub8, ub8);
            int16x8_t ugvg_lo = vzip1q_s16(ugvg8, ugvg8);
            int16x8_t ugvg_hi = vzip2q_s16(ugvg8, ugvg8);
            int16x8_t vr_lo = vzip1q_s16(vr8, vr8);
            int16x8_t vr_hi = vzip2q_s16(vr8, vr8);

            int16x8_t y0_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y0 + x))), vy_off);
            int16x8_t y0_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y0 + x + 8))), vy_off);
            int16x8_t yy0_lo = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y0_lo, 6), vcy), v8);
            int16x8_t yy0_hi = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y0_hi, 6), vcy), v8);

            int16x8_t y1_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y1 + x))), vy_off);
            int16x8_t y1_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y1 + x + 8))), vy_off);
            int16x8_t yy1_lo = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y1_lo, 6), vcy), v8);
            int16x8_t yy1_hi = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y1_hi, 6), vcy), v8);

            size_t doff = (size_t)x * 4u;
            hyd_store_16_yuv_q4_neon(d0 + doff, yy0_lo, yy0_hi, ub_lo, ub_hi, ugvg_lo, ugvg_hi, vr_lo, vr_hi, va);
            hyd_store_16_yuv_q4_neon(d1 + doff, yy1_lo, yy1_hi, ub_lo, ub_hi, ugvg_lo, ugvg_hi, vr_lo, vr_hi, va);
        }
        if (x < w) {
            hyd_convert_nv12_row_scalar(y0, uv, d0, x, w, y_off, cy, crv, cgu, cgv, cbu);
            hyd_convert_nv12_row_scalar(y1, uv, d1, x, w, y_off, cy, crv, cgu, cgv, cbu);
        }
    }
    if (y < h) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *uv = uvp + (size_t)(y >> 1) * (size_t)uv_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        hyd_convert_nv12_row_scalar(y0, uv, d0, 0, w, y_off, cy, crv, cgu, cgv, cbu);
    }
}

static void hyd_convert_yuv420p_to_bgra_neon(
    const uint8_t *yp,
    int y_stride,
    const uint8_t *up,
    int u_stride,
    const uint8_t *vp,
    int v_stride,
    uint8_t *dst,
    uint32_t dst_stride,
    int w,
    int h,
    int32_t y_off,
    int32_t cy,
    int32_t crv,
    int32_t cgu,
    int32_t cgv,
    int32_t cbu) {
    const int16x8_t vy_off = vdupq_n_s16((int16_t)y_off);
    const int16x8_t vcy = vdupq_n_s16((int16_t)(cy * 32));
    const int16x8_t vcrv = vdupq_n_s16((int16_t)(crv * 16));
    const int16x8_t vncgu = vdupq_n_s16((int16_t)(-cgu * 16));
    const int16x8_t vncgv = vdupq_n_s16((int16_t)(-cgv * 16));
    const int16x8_t vcbu = vdupq_n_s16((int16_t)(cbu * 16));
    const int16x8_t v128 = vdupq_n_s16(128);
    const int16x8_t v8 = vdupq_n_s16(8);
    const uint8x16_t va = vdupq_n_u8(255u);

    int y = 0;
    for (; y + 1 < h; y += 2) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *y1 = y0 + (size_t)y_stride;
        const uint8_t *ur = up + (size_t)(y >> 1) * (size_t)u_stride;
        const uint8_t *vr_row = vp + (size_t)(y >> 1) * (size_t)v_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        uint8_t *d1 = d0 + (size_t)dst_stride;

        int x = 0;
        for (; x + 16 <= w; x += 16) {
            uint8x8_t u8 = vld1_u8(ur + (x >> 1));
            uint8x8_t v8_in = vld1_u8(vr_row + (x >> 1));
            int16x8_t u = vshlq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), v128), 7);
            int16x8_t v = vshlq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8_in)), v128), 7);
            int16x8_t ub8 = vqdmulhq_s16(u, vcbu);
            int16x8_t ugvg8 = vaddq_s16(vqdmulhq_s16(u, vncgu), vqdmulhq_s16(v, vncgv));
            int16x8_t vr8 = vqdmulhq_s16(v, vcrv);
            int16x8_t ub_lo = vzip1q_s16(ub8, ub8);
            int16x8_t ub_hi = vzip2q_s16(ub8, ub8);
            int16x8_t ugvg_lo = vzip1q_s16(ugvg8, ugvg8);
            int16x8_t ugvg_hi = vzip2q_s16(ugvg8, ugvg8);
            int16x8_t vr_lo = vzip1q_s16(vr8, vr8);
            int16x8_t vr_hi = vzip2q_s16(vr8, vr8);

            int16x8_t y0_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y0 + x))), vy_off);
            int16x8_t y0_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y0 + x + 8))), vy_off);
            int16x8_t yy0_lo = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y0_lo, 6), vcy), v8);
            int16x8_t yy0_hi = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y0_hi, 6), vcy), v8);

            int16x8_t y1_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y1 + x))), vy_off);
            int16x8_t y1_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y1 + x + 8))), vy_off);
            int16x8_t yy1_lo = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y1_lo, 6), vcy), v8);
            int16x8_t yy1_hi = vaddq_s16(vqdmulhq_s16(vshlq_n_s16(y1_hi, 6), vcy), v8);

            size_t doff = (size_t)x * 4u;
            hyd_store_16_yuv_q4_neon(d0 + doff, yy0_lo, yy0_hi, ub_lo, ub_hi, ugvg_lo, ugvg_hi, vr_lo, vr_hi, va);
            hyd_store_16_yuv_q4_neon(d1 + doff, yy1_lo, yy1_hi, ub_lo, ub_hi, ugvg_lo, ugvg_hi, vr_lo, vr_hi, va);
        }
        if (x < w) {
            hyd_convert_yuv420p_row_scalar(y0, ur, vr_row, d0, x, w, y_off, cy, crv, cgu, cgv, cbu);
            hyd_convert_yuv420p_row_scalar(y1, ur, vr_row, d1, x, w, y_off, cy, crv, cgu, cgv, cbu);
        }
    }
    if (y < h) {
        const uint8_t *y0 = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *ur = up + (size_t)(y >> 1) * (size_t)u_stride;
        const uint8_t *vr_row = vp + (size_t)(y >> 1) * (size_t)v_stride;
        uint8_t *d0 = dst + (size_t)y * (size_t)dst_stride;
        hyd_convert_yuv420p_row_scalar(y0, ur, vr_row, d0, 0, w, y_off, cy, crv, cgu, cgv, cbu);
    }
}
#endif

static int hyd_convert_frame_to_bgra_impl(
    const AVFrame *f,
    uint8_t *dst,
    uint32_t dst_stride,
    int use_simd) {
    if (f == NULL || f->width <= 0 || f->height <= 0) {
        return -1;
    }
    int w = f->width;
    int h = f->height;
    int full_range = (f->color_range == AVCOL_RANGE_JPEG ||
                      f->format == AV_PIX_FMT_YUVJ420P);
    int bt709 = (f->colorspace == AVCOL_SPC_BT709);

    int32_t y_off, cy, crv, cgu, cgv, cbu;
    hyd_yuv_coeffs(full_range, bt709, &y_off, &cy, &crv, &cgu, &cgv, &cbu);

    if (f->format == AV_PIX_FMT_NV12) {
        const uint8_t *yp = f->data[0];
        const uint8_t *uvp = f->data[1];
        if (!yp || !uvp || f->linesize[0] < 0 || f->linesize[1] < 0) return -1;
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
        if (use_simd && hyd_cpu_has_avx2()) {
            hyd_convert_nv12_to_bgra_avx2(
                yp, f->linesize[0], uvp, f->linesize[1],
                dst, dst_stride, w, h, y_off, cy, crv, cgu, cgv, cbu);
            return 0;
        }
#elif defined(__aarch64__)
        if (use_simd) {
            hyd_convert_nv12_to_bgra_neon(
                yp, f->linesize[0], uvp, f->linesize[1],
                dst, dst_stride, w, h, y_off, cy, crv, cgu, cgv, cbu);
            return 0;
        }
#else
        (void)use_simd;
#endif
        for (int y = 0; y < h; y++) {
            const uint8_t *y_row = yp + (size_t)y * (size_t)f->linesize[0];
            const uint8_t *uv_row = uvp + (size_t)(y >> 1) * (size_t)f->linesize[1];
            uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
            hyd_convert_nv12_row_scalar(y_row, uv_row, d, 0, w, y_off, cy, crv, cgu, cgv, cbu);
        }
        return 0;
    }

    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
        const uint8_t *yp = f->data[0];
        const uint8_t *up = f->data[1];
        const uint8_t *vp = f->data[2];
        if (!yp || !up || !vp || f->linesize[0] < 0 || f->linesize[1] < 0 || f->linesize[2] < 0) return -1;
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
        if (use_simd && hyd_cpu_has_avx2()) {
            hyd_convert_yuv420p_to_bgra_avx2(
                yp, f->linesize[0], up, f->linesize[1], vp, f->linesize[2],
                dst, dst_stride, w, h, y_off, cy, crv, cgu, cgv, cbu);
            return 0;
        }
#elif defined(__aarch64__)
        if (use_simd) {
            hyd_convert_yuv420p_to_bgra_neon(
                yp, f->linesize[0], up, f->linesize[1], vp, f->linesize[2],
                dst, dst_stride, w, h, y_off, cy, crv, cgu, cgv, cbu);
            return 0;
        }
#endif
        for (int y = 0; y < h; y++) {
            const uint8_t *y_row = yp + (size_t)y * (size_t)f->linesize[0];
            const uint8_t *u_row = up + (size_t)(y >> 1) * (size_t)f->linesize[1];
            const uint8_t *v_row = vp + (size_t)(y >> 1) * (size_t)f->linesize[2];
            uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
            hyd_convert_yuv420p_row_scalar(y_row, u_row, v_row, d, 0, w, y_off, cy, crv, cgu, cgv, cbu);
        }
        return 0;
    }

    if (f->format == AV_PIX_FMT_P010LE) {
        const uint8_t *yp = f->data[0];
        const uint8_t *uvp = f->data[1];
        if (!yp || !uvp || f->linesize[0] < 0 || f->linesize[1] < 0) return -1;
        for (int y = 0; y < h; y++) {
            const uint16_t *y_row = (const uint16_t *)(yp + (size_t)y * (size_t)f->linesize[0]);
            const uint16_t *uv_row = (const uint16_t *)(uvp + (size_t)(y >> 1) * (size_t)f->linesize[1]);
            uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
            for (int x = 0; x < w; x++) {
                int32_t yy = ((int32_t)(y_row[x] >> 8) - y_off) * cy + 128;
                int32_t u = (int32_t)(uv_row[(x & ~1)] >> 8) - 128;
                int32_t v = (int32_t)(uv_row[(x & ~1) + 1] >> 8) - 128;
                hyd_store_bgra_px(
                    d + (size_t)x * 4u,
                    hyd_clamp_u8((yy + cbu * u) >> 8),
                    hyd_clamp_u8((yy - cgu * u - cgv * v) >> 8),
                    hyd_clamp_u8((yy + crv * v) >> 8));
            }
        }
        return 0;
    }

    if (f->format == AV_PIX_FMT_YUV420P10LE) {
        const uint8_t *yp = f->data[0];
        const uint8_t *up = f->data[1];
        const uint8_t *vp = f->data[2];
        if (!yp || !up || !vp || f->linesize[0] < 0 || f->linesize[1] < 0 || f->linesize[2] < 0) return -1;
        for (int y = 0; y < h; y++) {
            const uint16_t *y_row = (const uint16_t *)(yp + (size_t)y * (size_t)f->linesize[0]);
            const uint16_t *u_row = (const uint16_t *)(up + (size_t)(y >> 1) * (size_t)f->linesize[1]);
            const uint16_t *v_row = (const uint16_t *)(vp + (size_t)(y >> 1) * (size_t)f->linesize[2]);
            uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
            for (int x = 0; x < w; x++) {
                int32_t yy = ((int32_t)(y_row[x] >> 2) - y_off) * cy + 128;
                int32_t u = (int32_t)(u_row[x >> 1] >> 2) - 128;
                int32_t v = (int32_t)(v_row[x >> 1] >> 2) - 128;
                hyd_store_bgra_px(
                    d + (size_t)x * 4u,
                    hyd_clamp_u8((yy + cbu * u) >> 8),
                    hyd_clamp_u8((yy - cgu * u - cgv * v) >> 8),
                    hyd_clamp_u8((yy + crv * v) >> 8));
            }
        }
        return 0;
    }

    if (f->format == AV_PIX_FMT_BGRA) {
        const uint8_t *sp = f->data[0];
        size_t row_bytes = (size_t)w * 4u;
        if (!sp || f->linesize[0] < 0 || (size_t)f->linesize[0] < row_bytes ||
            (size_t)dst_stride < row_bytes) {
            return -1;
        }
        for (int y = 0; y < h; y++) {
            memcpy(dst + (size_t)y * (size_t)dst_stride,
                   sp + (size_t)y * (size_t)f->linesize[0],
                   row_bytes);
        }
        return 0;
    }

    return -1;
}

static int hyd_convert_frame_to_bgra(
    const AVFrame *f,
    uint8_t *dst,
    uint32_t dst_stride) {
    return hyd_convert_frame_to_bgra_impl(f, dst, dst_stride, 1);
}

#if defined(__linux__)
static int hyd_convert_nv12_planes_to_bgra(
    const uint8_t *yp,
    int y_stride,
    const uint8_t *uvp,
    int uv_stride,
    uint8_t *dst,
    uint32_t dst_stride,
    int w,
    int h,
    int full_range,
    int bt709) {
    if (!yp || !uvp || !dst || w <= 0 || h <= 0 || y_stride < 0 || uv_stride < 0) {
        return -1;
    }
    int32_t y_off, cy, crv, cgu, cgv, cbu;
    hyd_yuv_coeffs(full_range, bt709, &y_off, &cy, &crv, &cgu, &cgv, &cbu);
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
    if (hyd_cpu_has_avx2()) {
        hyd_convert_nv12_to_bgra_avx2(
            yp, y_stride, uvp, uv_stride,
            dst, dst_stride, w, h, y_off, cy, crv, cgu, cgv, cbu);
        return 0;
    }
#elif defined(__aarch64__)
    hyd_convert_nv12_to_bgra_neon(
        yp, y_stride, uvp, uv_stride,
        dst, dst_stride, w, h, y_off, cy, crv, cgu, cgv, cbu);
    return 0;
#endif
    for (int y = 0; y < h; y++) {
        const uint8_t *y_row = yp + (size_t)y * (size_t)y_stride;
        const uint8_t *uv_row = uvp + (size_t)(y >> 1) * (size_t)uv_stride;
        uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
        hyd_convert_nv12_row_scalar(y_row, uv_row, d, 0, w, y_off, cy, crv, cgu, cgv, cbu);
    }
    return 0;
}

static int hyd_vdec_ensure_direct_nv12(HydVideoDecoder *dec) {
    if (dec == NULL || dec->vk_direct == NULL || !dec->has_frame) {
        return -1;
    }
    if (!dec->direct_nv12_dirty && dec->direct_nv12_buf != NULL) {
        return 0;
    }
    uint32_t w = dec->direct_info.disp_w;
    uint32_t h = dec->direct_info.disp_h;
    if (w == 0 || h == 0 || w > HYD_MAX_DIM || h > HYD_MAX_DIM) {
        return -1;
    }
    uint32_t cw = (w + 1u) / 2u;
    uint32_t ch = (h + 1u) / 2u;
    size_t y_bytes = (size_t)w * (size_t)h;
    size_t uv_bytes = (size_t)cw * 2u * (size_t)ch;
    if (y_bytes > SIZE_MAX - uv_bytes) {
        return -1;
    }
    size_t need = y_bytes + uv_bytes;
    if (need > dec->direct_nv12_cap) {
        uint8_t *nb = (uint8_t *)realloc(dec->direct_nv12_buf, need);
        if (nb == NULL) {
            return -1;
        }
        dec->direct_nv12_buf = nb;
        dec->direct_nv12_cap = need;
    }
    if (hyd_vkvid_readback_nv12(dec->vk_direct, dec->direct_nv12_buf, dec->direct_nv12_cap,
                                &dec->direct_info) != HYD_VKVID_OK) {
        return -1;
    }
    dec->direct_nv12_dirty = 0;
    return 0;
}
#endif

static int32_t hyd_vdec_simd_check_case(
    enum AVPixelFormat fmt,
    enum AVColorSpace csp,
    enum AVColorRange rng,
    int w,
    int h,
    int aligned_dst,
    uint32_t *state_io,
    int *max_diff_io) {
    uint32_t state = *state_io;
    int max_diff = *max_diff_io;
    int cw = (w + 1) / 2;
    int ch = (h + 1) / 2;
    int y_stride = w + 13;
    int uv_stride = cw * 2 + 11;
    int u_stride = cw + 7;
    int v_stride = cw + 9;
    uint32_t dst_stride = aligned_dst ? ((uint32_t)w * 4u) : ((uint32_t)w * 4u + 12u);

    uint8_t *y_buf = (uint8_t *)malloc((size_t)y_stride * (size_t)h);
    uint8_t *uv_buf = (uint8_t *)malloc((size_t)uv_stride * (size_t)ch);
    uint8_t *u_buf = (uint8_t *)malloc((size_t)u_stride * (size_t)ch);
    uint8_t *v_buf = (uint8_t *)malloc((size_t)v_stride * (size_t)ch);
    size_t dst_bytes = (size_t)dst_stride * (size_t)h;
    uint8_t *ref = NULL;
    uint8_t *got = NULL;
    if (aligned_dst) {
        void *rp = NULL;
        void *gp = NULL;
        if (posix_memalign(&rp, 32u, dst_bytes) == 0) {
            ref = (uint8_t *)rp;
        }
        if (posix_memalign(&gp, 32u, dst_bytes) == 0) {
            got = (uint8_t *)gp;
        }
    } else {
        ref = (uint8_t *)malloc(dst_bytes);
        got = (uint8_t *)malloc(dst_bytes);
    }
    if (!y_buf || !uv_buf || !u_buf || !v_buf || !ref || !got) {
        free(y_buf); free(uv_buf); free(u_buf); free(v_buf); free(ref); free(got);
        return -1;
    }

    for (size_t i = 0; i < (size_t)y_stride * (size_t)h; i++) {
        state = state * 1664525u + 1013904223u;
        y_buf[i] = (uint8_t)((state >> 24) ^ (i & 0xFFu));
    }
    for (int cy_i = 0; cy_i < ch; cy_i++) {
        for (int cx_i = 0; cx_i < cw; cx_i++) {
            state = state * 1664525u + 1013904223u;
            uint8_t uval = (uint8_t)(state >> 24);
            state = state * 1664525u + 1013904223u;
            uint8_t vval = (uint8_t)(state >> 24);
            uv_buf[(size_t)cy_i * (size_t)uv_stride + (size_t)cx_i * 2u] = uval;
            uv_buf[(size_t)cy_i * (size_t)uv_stride + (size_t)cx_i * 2u + 1u] = vval;
            u_buf[(size_t)cy_i * (size_t)u_stride + (size_t)cx_i] = uval;
            v_buf[(size_t)cy_i * (size_t)v_stride + (size_t)cx_i] = vval;
        }
    }
    memset(ref, 0xA5, dst_bytes);
    memset(got, 0x5A, dst_bytes);

    AVFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.width = w;
    frame.height = h;
    frame.format = (int)fmt;
    frame.colorspace = csp;
    frame.color_range = rng;
    frame.data[0] = y_buf;
    frame.linesize[0] = y_stride;
    if (fmt == AV_PIX_FMT_NV12) {
        frame.data[1] = uv_buf;
        frame.linesize[1] = uv_stride;
    } else {
        frame.data[1] = u_buf;
        frame.linesize[1] = u_stride;
        frame.data[2] = v_buf;
        frame.linesize[2] = v_stride;
    }

    int rc0 = hyd_convert_frame_to_bgra_impl(&frame, ref, dst_stride, 0);
    int rc1 = hyd_convert_frame_to_bgra_impl(&frame, got, dst_stride, 1);
    if (rc0 != 0 || rc1 != 0) {
        free(y_buf); free(uv_buf); free(u_buf); free(v_buf); free(ref); free(got);
        return -2;
    }

    for (int row = 0; row < h; row++) {
        const uint8_t *rr = ref + (size_t)row * (size_t)dst_stride;
        const uint8_t *gr = got + (size_t)row * (size_t)dst_stride;
        for (int col = 0; col < w * 4; col++) {
            int d = (int)gr[col] - (int)rr[col];
            if (d < 0) d = -d;
            if (d > max_diff) max_diff = d;
        }
        for (int col = w * 4; col < (int)dst_stride; col++) {
            if (gr[col] != 0x5A) {
                free(y_buf); free(uv_buf); free(u_buf); free(v_buf); free(ref); free(got);
                return -3;
            }
        }
    }

    free(y_buf); free(uv_buf); free(u_buf); free(v_buf); free(ref); free(got);
    *state_io = state;
    *max_diff_io = max_diff;
    return 0;
}

int32_t hyd_vdec_self_test_simd(void) {
    static const int k_widths[] = { 1, 2, 15, 16, 17, 31, 32, 33, 64, 1080 };
    static const int k_heights[] = { 1, 2, 3, 4, 5, 7, 8, 9, 16, 17 };
    static const int k_aligned_widths[] = { 16, 32, 64, 1080 };
    static const int k_aligned_heights[] = { 4, 8, 16, 17 };
    static const enum AVPixelFormat k_fmts[] = {
        AV_PIX_FMT_NV12,
        AV_PIX_FMT_YUV420P,
        AV_PIX_FMT_YUVJ420P,
    };
    static const enum AVColorSpace k_csps[] = { AVCOL_SPC_SMPTE170M, AVCOL_SPC_BT709 };
    static const enum AVColorRange k_rngs[] = { AVCOL_RANGE_MPEG, AVCOL_RANGE_JPEG };

    int max_diff = 0;
    uint32_t state = 0x9E3779B9u;

    for (size_t fi = 0; fi < sizeof(k_fmts) / sizeof(k_fmts[0]); fi++) {
        for (size_t ci = 0; ci < sizeof(k_csps) / sizeof(k_csps[0]); ci++) {
            for (size_t ri = 0; ri < sizeof(k_rngs) / sizeof(k_rngs[0]); ri++) {
                for (size_t si = 0; si < sizeof(k_widths) / sizeof(k_widths[0]); si++) {
                    int32_t rc = hyd_vdec_simd_check_case(
                        k_fmts[fi], k_csps[ci], k_rngs[ri],
                        k_widths[si], k_heights[si], 0, &state, &max_diff);
                    if (rc != 0) {
                        return rc;
                    }
                }
                for (size_t ai = 0; ai < sizeof(k_aligned_widths) / sizeof(k_aligned_widths[0]); ai++) {
                    int32_t rc = hyd_vdec_simd_check_case(
                        k_fmts[fi], k_csps[ci], k_rngs[ri],
                        k_aligned_widths[ai], k_aligned_heights[ai], 1, &state, &max_diff);
                    if (rc != 0) {
                        return rc;
                    }
                }
            }
        }
    }

    if (max_diff > 1) {
        return -100 - max_diff;
    }
    return max_diff;
}

static const AVFrame *hyd_vdec_ensure_sw_frame(HydVideoDecoder *dec) {
    if (dec == NULL || !dec->has_frame || dec->latest_frame == NULL) {
        return NULL;
    }
#if defined(__linux__)
    if (dec->hw_direct_vk && dec->latest_frame->format == AV_PIX_FMT_VULKAN) {
        if (dec->sw_dirty) {
            g_av.av_frame_unref(dec->sw_frame);
            if (g_av.av_hwframe_transfer_data(dec->sw_frame, dec->hw_frame, 0) < 0) {
                return NULL;
            }
            dec->sw_frame->pts = dec->hw_frame->pts;
            if (dec->sw_frame->colorspace == AVCOL_SPC_UNSPECIFIED) {
                dec->sw_frame->colorspace = dec->hw_frame->colorspace;
            }
            if (dec->sw_frame->color_range == AVCOL_RANGE_UNSPECIFIED) {
                dec->sw_frame->color_range = dec->hw_frame->color_range;
            }
            dec->sw_dirty = 0;
        }
        return dec->sw_frame;
    }
#elif defined(__APPLE__)
    if (dec->latest_frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        if (dec->sw_dirty) {
            g_av.av_frame_unref(dec->sw_frame);
            if (g_av.av_hwframe_transfer_data(dec->sw_frame, dec->hw_frame, 0) < 0) {
                return NULL;
            }
            dec->sw_frame->pts = dec->hw_frame->pts;
            if (dec->sw_frame->colorspace == AVCOL_SPC_UNSPECIFIED) {
                dec->sw_frame->colorspace = dec->hw_frame->colorspace;
            }
            if (dec->sw_frame->color_range == AVCOL_RANGE_UNSPECIFIED) {
                dec->sw_frame->color_range = dec->hw_frame->color_range;
            }
            dec->sw_dirty = 0;
        }
        return dec->sw_frame;
    }
#endif
    return dec->latest_frame;
}

int32_t hyd_vdec_get_raw_frame(
    uint64_t handle,
    HydRawFrame *out_frame) {
    if (out_frame == NULL) {
        return -1;
    }
    memset(out_frame, 0, sizeof(*out_frame));
    HydVideoDecoder *dec = (HydVideoDecoder *)(uintptr_t)handle;
    if (dec == NULL || !dec->has_frame) {
        return -1;
    }
#if defined(__linux__)
    if (dec->vk_direct != NULL) {
        uint32_t w = dec->direct_info.disp_w;
        uint32_t h = dec->direct_info.disp_h;
        if (w == 0 || h == 0 || w > HYD_MAX_DIM || h > HYD_MAX_DIM) {
            return -1;
        }
        out_frame->width = w;
        out_frame->height = h;
        out_frame->full_range = dec->direct_info.full_range;
        out_frame->bt709 = dec->direct_info.bt709;
        out_frame->dec_backend = dec->active_backend;
        out_frame->frame_index = dec->frame_index;
        if (hyd_vdec_ensure_direct_nv12(dec) < 0) {
            return -1;
        }
        uint32_t cw = (w + 1u) / 2u;
        out_frame->kind = 1u;
        out_frame->planes[0] = dec->direct_nv12_buf;
        out_frame->planes[1] = dec->direct_nv12_buf + (size_t)w * (size_t)h;
        out_frame->linesize[0] = (int32_t)w;
        out_frame->linesize[1] = (int32_t)(cw * 2u);
        return 0;
    }
#endif
    if (dec->latest_frame == NULL) {
        return -1;
    }
    const AVFrame *f = dec->latest_frame;
    if (f->width <= 0 || f->height <= 0 ||
        (uint32_t)f->width > HYD_MAX_DIM || (uint32_t)f->height > HYD_MAX_DIM) {
        return -1;
    }
    out_frame->width = (uint32_t)f->width;
    out_frame->height = (uint32_t)f->height;
    out_frame->full_range = (f->color_range == AVCOL_RANGE_JPEG ||
                             f->format == AV_PIX_FMT_YUVJ420P) ? 1 : 0;
    out_frame->bt709 = (f->colorspace == AVCOL_SPC_BT709) ? 1 : 0;
    out_frame->dec_backend = dec->active_backend;
    out_frame->frame_index = dec->frame_index;

#if defined(__APPLE__)
    if (f->format == AV_PIX_FMT_VIDEOTOOLBOX && f->data[3] != NULL) {
        out_frame->kind = 3u;
        out_frame->cv_pixel_buffer = (void *)f->data[3];
        return 0;
    }
#endif
    if (f->format == AV_PIX_FMT_NV12 && f->data[0] != NULL && f->data[1] != NULL &&
        f->linesize[0] > 0 && f->linesize[1] > 0) {
        out_frame->kind = 1u;
        out_frame->planes[0] = f->data[0];
        out_frame->planes[1] = f->data[1];
        out_frame->linesize[0] = f->linesize[0];
        out_frame->linesize[1] = f->linesize[1];
        return 0;
    }
    if ((f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) &&
        f->data[0] != NULL && f->data[1] != NULL && f->data[2] != NULL &&
        f->linesize[0] > 0 && f->linesize[1] > 0 && f->linesize[2] > 0) {
        out_frame->kind = 2u;
        out_frame->planes[0] = f->data[0];
        out_frame->planes[1] = f->data[1];
        out_frame->planes[2] = f->data[2];
        out_frame->linesize[0] = f->linesize[0];
        out_frame->linesize[1] = f->linesize[1];
        out_frame->linesize[2] = f->linesize[2];
        return 0;
    }
    out_frame->kind = 0u;
    return 0;
}

int32_t hyd_vdec_get_bgra(
    uint64_t handle,
    uint8_t **out_ptr,
    uint32_t *out_w,
    uint32_t *out_h,
    uint32_t *out_stride) {
    HydVideoDecoder *dec = (HydVideoDecoder *)(uintptr_t)handle;
    if (dec == NULL || !dec->has_frame) {
        return -1;
    }
#if defined(__linux__)
    if (dec->vk_direct != NULL) {
        if (hyd_vdec_ensure_direct_nv12(dec) < 0) {
            return -1;
        }
        uint32_t w = dec->direct_info.disp_w;
        uint32_t h = dec->direct_info.disp_h;
        if (w == 0 || h == 0 || w > HYD_MAX_DIM || h > HYD_MAX_DIM) {
            return -1;
        }
        uint32_t stride = w * 4u;
        size_t need = (size_t)stride * (size_t)h;
        if (need > dec->bgra_buf_cap) {
            uint8_t *nb = (uint8_t *)realloc(dec->bgra_buf, need);
            if (nb == NULL) {
                return -1;
            }
            dec->bgra_buf = nb;
            dec->bgra_buf_cap = need;
            dec->bgra_dirty = 1;
        }
        if (dec->bgra_dirty || dec->bgra_w != w || dec->bgra_h != h) {
            uint32_t cw = (w + 1u) / 2u;
            const uint8_t *yp = dec->direct_nv12_buf;
            const uint8_t *uvp = yp + (size_t)w * (size_t)h;
            if (hyd_convert_nv12_planes_to_bgra(
                    yp, (int)w, uvp, (int)(cw * 2u), dec->bgra_buf, stride,
                    (int)w, (int)h, dec->direct_info.full_range, dec->direct_info.bt709) < 0) {
                return -1;
            }
            dec->bgra_w = w;
            dec->bgra_h = h;
            dec->bgra_stride = stride;
            dec->bgra_dirty = 0;
        }
        if (out_ptr != NULL) *out_ptr = dec->bgra_buf;
        if (out_w != NULL) *out_w = dec->bgra_w;
        if (out_h != NULL) *out_h = dec->bgra_h;
        if (out_stride != NULL) *out_stride = dec->bgra_stride;
        return 0;
    }
#endif
    if (dec->latest_frame == NULL) {
        return -1;
    }
    const AVFrame *sw = hyd_vdec_ensure_sw_frame(dec);
    if (sw == NULL) {
        return -1;
    }
    int w = sw->width;
    int h = sw->height;
    if (w <= 0 || h <= 0 || (uint32_t)w > HYD_MAX_DIM || (uint32_t)h > HYD_MAX_DIM) {
        return -1;
    }
    uint32_t stride = (uint32_t)w * 4u;
    size_t need = (size_t)stride * (size_t)h;
    if (need > dec->bgra_buf_cap) {
        uint8_t *nb = (uint8_t *)realloc(dec->bgra_buf, need);
        if (nb == NULL) {
            return -1;
        }
        dec->bgra_buf = nb;
        dec->bgra_buf_cap = need;
        dec->bgra_dirty = 1;
    }

    if (dec->bgra_dirty || dec->bgra_w != (uint32_t)w || dec->bgra_h != (uint32_t)h) {
        if (hyd_convert_frame_to_bgra(sw, dec->bgra_buf, stride) < 0) {
            return -1;
        }
        dec->bgra_w = (uint32_t)w;
        dec->bgra_h = (uint32_t)h;
        dec->bgra_stride = stride;
        dec->bgra_dirty = 0;
    }

    if (out_ptr != NULL) *out_ptr = dec->bgra_buf;
    if (out_w != NULL) *out_w = dec->bgra_w;
    if (out_h != NULL) *out_h = dec->bgra_h;
    if (out_stride != NULL) *out_stride = dec->bgra_stride;
    return 0;
}

static void hyd_bgra_to_rgba_inplace(uint8_t *buf, size_t pixels) {
    for (size_t i = 0; i < pixels; i++) {
        uint8_t *p = buf + i * 4u;
        uint8_t b = p[0];
        p[0] = p[2];
        p[2] = b;
        p[3] = 255u;
    }
}

int32_t hyd_dec_snapshot_rgba(
    uint64_t dec_handle,
    uint8_t *out_rgba,
    size_t out_cap,
    uint32_t *out_w,
    uint32_t *out_h) {
    if (out_w != NULL) *out_w = 0;
    if (out_h != NULL) *out_h = 0;

    HydVideoDecoder *dec = (HydVideoDecoder *)(uintptr_t)dec_handle;
    if (dec == NULL) {
        return -EINVAL;
    }
    if (!dec->has_frame) {
        return -EAGAIN;
    }
#if defined(__linux__)
    if (dec->vk_direct != NULL) {
        uint32_t w = dec->direct_info.disp_w;
        uint32_t h = dec->direct_info.disp_h;
        if (w == 0 || h == 0 || w > HYD_MAX_DIM || h > HYD_MAX_DIM) {
            return -EINVAL;
        }
        if (out_w != NULL) *out_w = w;
        if (out_h != NULL) *out_h = h;
        size_t row_bytes = (size_t)w * 4u;
        if ((size_t)h > SIZE_MAX / row_bytes) {
            return -EOVERFLOW;
        }
        size_t need = row_bytes * (size_t)h;
        if (out_rgba == NULL || out_cap < need) {
            return -ENOBUFS;
        }
        if (hyd_vdec_ensure_direct_nv12(dec) < 0) {
            return -EIO;
        }
        uint32_t cw = (w + 1u) / 2u;
        const uint8_t *yp = dec->direct_nv12_buf;
        const uint8_t *uvp = yp + (size_t)w * (size_t)h;
        if (hyd_convert_nv12_planes_to_bgra(
                yp, (int)w, uvp, (int)(cw * 2u), out_rgba, (uint32_t)row_bytes,
                (int)w, (int)h, dec->direct_info.full_range, dec->direct_info.bt709) < 0) {
            return -ENOTSUP;
        }
        hyd_bgra_to_rgba_inplace(out_rgba, (size_t)w * (size_t)h);
        return 0;
    }
#endif
    if (dec->latest_frame == NULL) {
        return -EAGAIN;
    }
    const AVFrame *sw = hyd_vdec_ensure_sw_frame(dec);
    if (sw == NULL) {
        return -EIO;
    }
    int w_i = sw->width;
    int h_i = sw->height;
    if (w_i <= 0 || h_i <= 0 ||
        (uint32_t)w_i > HYD_MAX_DIM || (uint32_t)h_i > HYD_MAX_DIM) {
        return -EINVAL;
    }
    uint32_t w = (uint32_t)w_i;
    uint32_t h = (uint32_t)h_i;
    if (out_w != NULL) *out_w = w;
    if (out_h != NULL) *out_h = h;

    size_t row_bytes = (size_t)w * 4u;
    if ((size_t)h > SIZE_MAX / row_bytes) {
        return -EOVERFLOW;
    }
    size_t need = row_bytes * (size_t)h;
    if (out_rgba == NULL || out_cap < need) {
        return -ENOBUFS;
    }

    if (sw->format == AV_PIX_FMT_RGBA) {
        const uint8_t *sp = sw->data[0];
        if (sp == NULL || sw->linesize[0] < 0 || (size_t)sw->linesize[0] < row_bytes) {
            return -EINVAL;
        }
        for (uint32_t y = 0; y < h; y++) {
            uint8_t *d = out_rgba + (size_t)y * row_bytes;
            memcpy(d, sp + (size_t)y * (size_t)sw->linesize[0], row_bytes);
            for (uint32_t x = 0; x < w; x++) {
                d[(size_t)x * 4u + 3u] = 255u;
            }
        }
        return 0;
    }

    if (hyd_convert_frame_to_bgra(sw, out_rgba, (uint32_t)row_bytes) < 0) {
        return -ENOTSUP;
    }
    hyd_bgra_to_rgba_inplace(out_rgba, (size_t)w * (size_t)h);
    return 0;
}

int32_t hyd_vdec_reset(uint64_t handle) {
    HydVideoDecoder *dec = (HydVideoDecoder *)(uintptr_t)handle;
    if (dec == NULL) {
        return -1;
    }
#if defined(__linux__)
    if (dec->vk_direct != NULL) {
        if (hyd_vkvid_reset(dec->vk_direct) != HYD_VKVID_OK) {
            return -1;
        }
        dec->has_frame = 0;
        dec->has_decoded_any = 0;
        dec->direct_nv12_dirty = 0;
        dec->bgra_dirty = 1;
        dec->config_len = 0;
        return 0;
    }
#endif
    if (dec->ctx == NULL) {
        return -1;
    }
    g_av.avcodec_flush_buffers(dec->ctx);
    g_av.av_frame_unref(dec->hw_frame);
    g_av.av_frame_unref(dec->tmp_frame);
    g_av.av_frame_unref(dec->sw_frame);
    dec->latest_frame = NULL;
    dec->has_frame = 0;
    dec->has_decoded_any = 0;
    dec->sw_dirty = 0;
    dec->bgra_dirty = 1;
    dec->config_len = 0;
    return 0;
}

void hyd_vdec_close(uint64_t handle) {
    HydVideoDecoder *dec = (HydVideoDecoder *)(uintptr_t)handle;
    if (dec == NULL) {
        return;
    }
#if defined(__linux__)
    hyd_vdec_close_direct_vk(dec);
    free(dec->direct_nv12_buf);
    dec->direct_nv12_buf = NULL;
    dec->direct_nv12_cap = 0;
#endif
    hyd_vdec_close_ctx(dec);
    if (g_av.ok) {
        if (dec->pkt != NULL) g_av.av_packet_free(&dec->pkt);
        if (dec->hw_frame != NULL) g_av.av_frame_free(&dec->hw_frame);
        if (dec->tmp_frame != NULL) g_av.av_frame_free(&dec->tmp_frame);
        if (dec->sw_frame != NULL) g_av.av_frame_free(&dec->sw_frame);
    }
    free(dec->pkt_buf);
    free(dec->config_buf);
    free(dec->bgra_buf);
    free(dec);
}

/* -------------------------------------------------------------------------- */
/* Native Wayland + Vulkan Swapchain Host                                     */
/* -------------------------------------------------------------------------- */

#if defined(__linux__)

/* -------------------------------------------------------------------------- */
/* Dynamic Loader: libdecor-0.so.0 (0.2 stable C ABI, zero build-time dep)    */
/* -------------------------------------------------------------------------- */

struct libdecor;
struct libdecor_frame;
struct libdecor_configuration;
struct libdecor_state;

enum libdecor_error {
    LIBDECOR_ERROR_COMPOSITOR_INCOMPATIBLE,
    LIBDECOR_ERROR_INVALID_FRAME_CONFIGURATION,
};

enum libdecor_window_state {
    LIBDECOR_WINDOW_STATE_NONE = 0,
    LIBDECOR_WINDOW_STATE_ACTIVE = 1,
    LIBDECOR_WINDOW_STATE_MAXIMIZED = 2,
    LIBDECOR_WINDOW_STATE_FULLSCREEN = 4,
    LIBDECOR_WINDOW_STATE_TILED_LEFT = 8,
    LIBDECOR_WINDOW_STATE_TILED_RIGHT = 16,
    LIBDECOR_WINDOW_STATE_TILED_TOP = 32,
    LIBDECOR_WINDOW_STATE_TILED_BOTTOM = 64,
    LIBDECOR_WINDOW_STATE_SUSPENDED = 128,
};

enum libdecor_capabilities {
    LIBDECOR_ACTION_MOVE = 1,
    LIBDECOR_ACTION_RESIZE = 2,
    LIBDECOR_ACTION_MINIMIZE = 4,
    LIBDECOR_ACTION_FULLSCREEN = 8,
    LIBDECOR_ACTION_CLOSE = 16,
};

struct libdecor_interface {
    void (*error)(struct libdecor *context, enum libdecor_error error, const char *message);
    void (*reserved0)(void);
    void (*reserved1)(void);
    void (*reserved2)(void);
    void (*reserved3)(void);
    void (*reserved4)(void);
    void (*reserved5)(void);
    void (*reserved6)(void);
    void (*reserved7)(void);
    void (*reserved8)(void);
    void (*reserved9)(void);
};

struct libdecor_frame_interface {
    void (*configure)(
        struct libdecor_frame *frame,
        struct libdecor_configuration *configuration,
        void *user_data);
    void (*close)(struct libdecor_frame *frame, void *user_data);
    void (*commit)(struct libdecor_frame *frame, void *user_data);
    void (*dismiss_popup)(
        struct libdecor_frame *frame,
        const char *seat_name,
        void *user_data);
    void (*reserved0)(void);
    void (*reserved1)(void);
    void (*reserved2)(void);
    void (*reserved3)(void);
    void (*reserved4)(void);
    void (*reserved5)(void);
    void (*reserved6)(void);
    void (*reserved7)(void);
    void (*reserved8)(void);
    void (*reserved9)(void);
};

typedef struct HydLibdecorLoader {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib;

    struct libdecor *(*new_ctx)(struct wl_display *, struct libdecor_interface *);
    void (*unref)(struct libdecor *);
    int (*get_fd)(struct libdecor *);
    int (*dispatch)(struct libdecor *, int);
    struct libdecor_frame *(*decorate)(
        struct libdecor *,
        struct wl_surface *,
        struct libdecor_frame_interface *,
        void *);
    void (*frame_unref)(struct libdecor_frame *);
    void (*frame_set_app_id)(struct libdecor_frame *, const char *);
    void (*frame_set_title)(struct libdecor_frame *, const char *);
    void (*frame_set_min_content_size)(struct libdecor_frame *, int, int);
    void (*frame_map)(struct libdecor_frame *);
    void (*frame_commit)(
        struct libdecor_frame *,
        struct libdecor_state *,
        struct libdecor_configuration *);
    void (*frame_set_fullscreen)(struct libdecor_frame *, struct wl_output *);
    void (*frame_unset_fullscreen)(struct libdecor_frame *);
    void (*frame_set_visibility)(struct libdecor_frame *, bool);
    struct xdg_toplevel *(*frame_get_xdg_toplevel)(struct libdecor_frame *);
    bool (*configuration_get_content_size)(
        struct libdecor_configuration *,
        struct libdecor_frame *,
        int *,
        int *);
    bool (*configuration_get_window_state)(
        struct libdecor_configuration *,
        enum libdecor_window_state *);
    struct libdecor_state *(*state_new)(int, int);
    void (*state_free)(struct libdecor_state *);
} HydLibdecorLoader;

static HydLibdecorLoader g_ld = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .tried = 0,
    .ok = 0,
    .lib = NULL,
};

static int hyd_libdecor_load(void) {
    pthread_mutex_lock(&g_ld.mu);
    if (g_ld.tried) {
        int ok = g_ld.ok;
        pthread_mutex_unlock(&g_ld.mu);
        return ok;
    }
    g_ld.tried = 1;

    g_ld.lib = dlopen("libdecor-0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (g_ld.lib == NULL) {
        pthread_mutex_unlock(&g_ld.mu);
        return 0;
    }

#define HYD_LOAD_LD(field, sym_name)                                     \
    do {                                                                 \
        void *_sym = dlsym(g_ld.lib, sym_name);                          \
        if (_sym == NULL) {                                              \
            dlclose(g_ld.lib);                                           \
            g_ld.lib = NULL;                                             \
            pthread_mutex_unlock(&g_ld.mu);                              \
            return 0;                                                    \
        }                                                                \
        g_ld.field = (__typeof__(g_ld.field))(uintptr_t)_sym;            \
    } while (0)

    HYD_LOAD_LD(new_ctx, "libdecor_new");
    HYD_LOAD_LD(unref, "libdecor_unref");
    HYD_LOAD_LD(get_fd, "libdecor_get_fd");
    HYD_LOAD_LD(dispatch, "libdecor_dispatch");
    HYD_LOAD_LD(decorate, "libdecor_decorate");
    HYD_LOAD_LD(frame_unref, "libdecor_frame_unref");
    HYD_LOAD_LD(frame_set_app_id, "libdecor_frame_set_app_id");
    HYD_LOAD_LD(frame_set_title, "libdecor_frame_set_title");
    HYD_LOAD_LD(frame_set_min_content_size, "libdecor_frame_set_min_content_size");
    HYD_LOAD_LD(frame_map, "libdecor_frame_map");
    HYD_LOAD_LD(frame_commit, "libdecor_frame_commit");
    HYD_LOAD_LD(frame_set_fullscreen, "libdecor_frame_set_fullscreen");
    HYD_LOAD_LD(frame_unset_fullscreen, "libdecor_frame_unset_fullscreen");
    HYD_LOAD_LD(frame_set_visibility, "libdecor_frame_set_visibility");
    HYD_LOAD_LD(frame_get_xdg_toplevel, "libdecor_frame_get_xdg_toplevel");
    HYD_LOAD_LD(configuration_get_content_size, "libdecor_configuration_get_content_size");
    HYD_LOAD_LD(state_new, "libdecor_state_new");
    HYD_LOAD_LD(state_free, "libdecor_state_free");
#undef HYD_LOAD_LD

    /* Optional (libdecor >= 0.1.2 / 0.2.0); absent symbol leaves pointer NULL. */
    void *_opt_get_state = dlsym(g_ld.lib, "libdecor_configuration_get_window_state");
    if (_opt_get_state != NULL) {
        g_ld.configuration_get_window_state =
            (__typeof__(g_ld.configuration_get_window_state))(uintptr_t)_opt_get_state;
    }

    g_ld.ok = 1;
    pthread_mutex_unlock(&g_ld.mu);
    return 1;
}

typedef struct HydShmBuf {
    int fd;
    size_t size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint8_t *map;
    struct wl_shm_pool *pool;
    struct wl_buffer *buffer;
    int busy;
} HydShmBuf;

/* -------------------------------------------------------------------------- */
/* xdg-decoration-unstable-v1 wire definitions (zero extra source files)      */
/* -------------------------------------------------------------------------- */

struct zxdg_decoration_manager_v1;
struct zxdg_toplevel_decoration_v1;

struct zxdg_toplevel_decoration_v1_listener {
    void (*configure)(
        void *data,
        struct zxdg_toplevel_decoration_v1 *zxdg_toplevel_decoration_v1,
        uint32_t mode);
};

#define HYD_ZXDG_DECOR_MGR_DESTROY 0u
#define HYD_ZXDG_DECOR_MGR_GET_TOPLEVEL_DECORATION 1u
#define HYD_ZXDG_TOPLEVEL_DECOR_DESTROY 0u
#define HYD_ZXDG_TOPLEVEL_DECOR_SET_MODE 1u
#define HYD_ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE 1u
#define HYD_ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE 2u

static const struct wl_message g_zxdg_toplevel_decor_requests[] = {
    { "destroy", "", NULL },
    { "set_mode", "u", NULL },
    { "unset_mode", "", NULL },
};

static const struct wl_message g_zxdg_toplevel_decor_events[] = {
    { "configure", "u", NULL },
};

static const struct wl_interface g_zxdg_toplevel_decor_iface = {
    "zxdg_toplevel_decoration_v1", 1,
    3, g_zxdg_toplevel_decor_requests,
    1, g_zxdg_toplevel_decor_events,
};

static const struct wl_interface *g_zxdg_decor_mgr_types[] = {
    &g_zxdg_toplevel_decor_iface,
    &xdg_toplevel_interface,
};

static const struct wl_message g_zxdg_decor_mgr_requests[] = {
    { "destroy", "", NULL },
    { "get_toplevel_decoration", "no", g_zxdg_decor_mgr_types },
};

static const struct wl_interface g_zxdg_decor_mgr_iface = {
    "zxdg_decoration_manager_v1", 1,
    2, g_zxdg_decor_mgr_requests,
    0, NULL,
};

static inline struct zxdg_toplevel_decoration_v1 *
hyd_zxdg_decor_mgr_get_toplevel_decoration(
    struct zxdg_decoration_manager_v1 *mgr,
    struct xdg_toplevel *toplevel) {
    struct wl_proxy *id = wl_proxy_marshal_flags(
        (struct wl_proxy *)mgr,
        HYD_ZXDG_DECOR_MGR_GET_TOPLEVEL_DECORATION,
        &g_zxdg_toplevel_decor_iface,
        wl_proxy_get_version((struct wl_proxy *)mgr),
        0,
        NULL,
        toplevel);
    return (struct zxdg_toplevel_decoration_v1 *)id;
}

static inline void hyd_zxdg_decor_mgr_destroy(struct zxdg_decoration_manager_v1 *mgr) {
    wl_proxy_marshal_flags(
        (struct wl_proxy *)mgr,
        HYD_ZXDG_DECOR_MGR_DESTROY,
        NULL,
        wl_proxy_get_version((struct wl_proxy *)mgr),
        WL_MARSHAL_FLAG_DESTROY);
}

static inline void hyd_zxdg_toplevel_decor_set_mode(
    struct zxdg_toplevel_decoration_v1 *decor,
    uint32_t mode) {
    wl_proxy_marshal_flags(
        (struct wl_proxy *)decor,
        HYD_ZXDG_TOPLEVEL_DECOR_SET_MODE,
        NULL,
        wl_proxy_get_version((struct wl_proxy *)decor),
        0,
        mode);
}

static inline void hyd_zxdg_toplevel_decor_destroy(struct zxdg_toplevel_decoration_v1 *decor) {
    wl_proxy_marshal_flags(
        (struct wl_proxy *)decor,
        HYD_ZXDG_TOPLEVEL_DECOR_DESTROY,
        NULL,
        wl_proxy_get_version((struct wl_proxy *)decor),
        WL_MARSHAL_FLAG_DESTROY);
}

static inline int hyd_zxdg_toplevel_decor_add_listener(
    struct zxdg_toplevel_decoration_v1 *decor,
    const struct zxdg_toplevel_decoration_v1_listener *listener,
    void *data) {
    return wl_proxy_add_listener(
        (struct wl_proxy *)decor,
        (void (**)(void))listener,
        data);
}

/* -------------------------------------------------------------------------- */
/* Native Wayland CSD: Geometry, Bitmap Font, Hit-Testing & Rasterizer        */
/* -------------------------------------------------------------------------- */

/* Pure CSD core lives in hydraulics_wl_csd.{h,c}; verify wire enum parity. */
_Static_assert(HYD_CSD_MAX_DIM == HYD_MAX_DIM, "CSD max dim drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_NONE == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_NONE, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_TOP == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_TOP, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_BOTTOM == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_LEFT == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_LEFT, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_TOP_LEFT == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_BOTTOM_LEFT == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_RIGHT == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_RIGHT, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_TOP_RIGHT == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT, "edge drift");
_Static_assert((uint32_t)HYD_CSD_EDGE_BOTTOM_RIGHT == (uint32_t)XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT, "edge drift");

enum HydDecorMode {
    HYD_DECOR_NONE = 0,
    HYD_DECOR_SSD = 1,
    HYD_DECOR_CSD_NATIVE = 2,
    HYD_DECOR_LIBDECOR = 3,
};

typedef struct HydCsdPart {
    struct wl_surface *surface;
    struct wl_subsurface *subsurface;
    HydShmBuf bufs[2];
    uint32_t buf_idx;
    int visible;
    int dirty;
    int32_t pos_x;
    int32_t pos_y;
    uint32_t last_lw;
    uint32_t last_lh;
    int32_t last_scale;
} HydCsdPart;

typedef struct HydCsdState {
    HydCsdPart parts[HYD_CSD_PART_COUNT];
    int created;
    int any_dirty;
    int activated;
    int maximized;
    int fullscreen;
    int hovered_btn;
    int pressed_btn;
    int32_t ptr_x;
    int32_t ptr_y;
    uint64_t last_drag_click_us;
    char title[HYD_CSD_TITLE_MAX];

    uint32_t tb_last_w;
    int32_t tb_last_scale;
    int tb_last_activated;
    int tb_last_maximized;
    int tb_last_hovered;
    int tb_last_pressed;
    char tb_last_title[HYD_CSD_TITLE_MAX];
} HydCsdState;

typedef struct HydOutputEntry {
    uint32_t name;
    struct wl_output *output;
    int32_t scale;
} HydOutputEntry;

typedef struct HydPendingOffer {
    struct wl_data_offer *offer;
    int has_utf8;
    int has_plain;
    int has_uri_list;
    int mime_seen;
} HydPendingOffer;

typedef struct HydDropQueue {
    uint8_t slots[HYD_DROP_QUEUE_CAP][HYD_DROP_PATH_MAX];
    uint32_t lens[HYD_DROP_QUEUE_CAP];
    uint32_t head;
    uint32_t tail;
} HydDropQueue;

typedef struct HydVkPipeCacheState {
    int has_loaded;
    size_t loaded_size;
    uint64_t loaded_hash;
} HydVkPipeCacheState;

typedef struct HydWaylandWin {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *xdg_decor_mgr;
    struct xdg_activation_v1 *xdg_activation;
    struct wl_seat *seat;
    struct wl_shm *shm;
    struct wp_viewporter *viewporter;
    struct wp_fractional_scale_manager_v1 *frac_scale_mgr;
    struct zwp_relative_pointer_manager_v1 *rel_ptr_mgr;
    struct zwp_pointer_constraints_v1 *ptr_constraints;
    struct wl_data_device_manager *data_dev_mgr;

    struct wl_surface *surface;
    struct libdecor *decor;
    struct libdecor_frame *decor_frame;
    int borderless;
    int decor_mode;
    int mapped;
    int decor_configured;
    int xdg_configured;
    int xdg_decor_configured;
    int xdg_decor_mode_valid;
    int ssd_server_mode;
    int pending_decor_mode;
    int pending_decor_changed;
    int last_cfg_has_size;
    int geom_valid;
    int32_t geom_x;
    int32_t geom_y;
    int32_t geom_w;
    int32_t geom_h;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *xdg_toplevel;
    struct zxdg_toplevel_decoration_v1 *xdg_decor;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *frac_scale;
    int has_frac_scale;
    int32_t output_scale;
    HydOutputEntry outputs[HYD_MAX_OUTPUTS];
    struct wl_output *surface_outputs[HYD_MAX_OUTPUTS];
    HydCsdState csd;
    struct wl_surface *ptr_surface;

    struct wl_keyboard *keyboard;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
    struct wl_data_device *data_device;
    struct wl_data_offer *current_offer;
    int current_offer_has_utf8;
    int current_offer_has_plain;
    int current_offer_mime_seen;
    struct wl_data_offer *dnd_offer;
    int dnd_offer_has_uri_list;
    bool dnd_on_content;
    uint32_t dnd_serial;
    HydPendingOffer pending_offers[HYD_MAX_PENDING_OFFERS];
    struct wl_data_source *clipboard_source;
    char *clipboard_text;
    size_t clipboard_len;
    uint32_t last_input_serial;
    struct zwp_relative_pointer_v1 *rel_ptr;
    struct zwp_locked_pointer_v1 *locked_ptr;

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    char *xkb_raw_keymap;
    size_t xkb_raw_len;
    int xkb_dirty;
    int xkb_mods_valid;
    uint32_t xkb_mods_depressed;
    uint32_t xkb_mods_latched;
    uint32_t xkb_mods_locked;
    uint32_t xkb_mods_group;
    uint32_t mod_bits_keys;
    uint32_t repeat_rate;
    uint32_t repeat_delay;

    uint32_t width;
    uint32_t height;
    uint32_t pending_w;
    uint32_t pending_h;
    int pending_has_size;
    int pending_has_states;
    int pending_maximized;
    int pending_fullscreen;
    int pending_activated;
    int pending_suspended;
    uint32_t scale_120;
    uint32_t orientation;
    int configured;
    bool suspended;
    int should_close;
    int relative_enabled;
    int32_t ptr_x;
    int32_t ptr_y;
    uint32_t ptr_buttons;

    int ptr_axis_has_value120_x;
    int ptr_axis_has_value120_y;
    int ptr_axis_has_axis_x;
    int ptr_axis_has_axis_y;
    int32_t ptr_axis_v120_x;
    int32_t ptr_axis_v120_y;
    double ptr_axis_dbl_x;
    double ptr_axis_dbl_y;

    HydTouchSlot touch_slots[HYD_MAX_TOUCH_POINTS];

    HydInputEvent ev_queue[HYD_EV_QUEUE_CAP];
    uint32_t ev_head;
    uint32_t ev_tail;
    HydDropQueue drop_queue;

    uint8_t *rot_scratch;
    size_t rot_scratch_cap;

    uint32_t present_backend;

    /* Vulkan presentation state. */
    int vk_uses_shared;
    int vk_can_render;
    int vk_nv12_ready;
    VkInstance vk_inst;
    HydVkInstProcs vk_ip;
    VkSurfaceKHR vk_surface;
    VkPhysicalDevice vk_phys;
    VkPhysicalDeviceMemoryProperties vk_mem_props;
    uint32_t vk_gfx_family;
    VkDevice vk_dev;
    HydVkDevProcs vk_dp;
    VkQueue vk_queue;

    VkSwapchainKHR vk_swapchain;
    VkFormat vk_sc_format;
    VkExtent2D vk_sc_extent;
    uint32_t vk_sc_count;
    VkImage vk_sc_images[HYD_VK_MAX_SWAPCHAIN_IMAGES];
    VkImageView vk_sc_views[HYD_VK_MAX_SWAPCHAIN_IMAGES];
    VkFramebuffer vk_sc_fbs[HYD_VK_MAX_SWAPCHAIN_IMAGES];
    VkSemaphore vk_render_done[HYD_VK_MAX_SWAPCHAIN_IMAGES];

    VkRenderPass vk_rp;
    VkFormat vk_rp_format;
    VkSampler vk_nv12_sampler;
    VkDescriptorSetLayout vk_nv12_dsl;
    VkPipelineLayout vk_nv12_pl;
    VkDescriptorPool vk_nv12_dp;
    VkPipeline vk_nv12_pipe;
    VkPipelineCache vk_pipe_cache;
    HydVkPipeCacheState vk_pipe_cache_state;

    VkCommandPool vk_cmd_pool;
    VkCommandBuffer vk_cmd[HYD_VK_MAX_FRAMES];
    VkFence vk_fences[HYD_VK_MAX_FRAMES];
    VkSemaphore vk_img_avail[HYD_VK_MAX_FRAMES];
    uint32_t vk_frame_slot;
    int vk_need_recreate;

    /* Per-frame-in-flight zero-copy NV12 images + held decoder frame refs. */
    VkImage vk_nv12_img[HYD_VK_MAX_FRAMES];
    VkDeviceMemory vk_nv12_mem[HYD_VK_MAX_FRAMES];
    VkImageView vk_nv12_y_view[HYD_VK_MAX_FRAMES];
    VkImageView vk_nv12_uv_view[HYD_VK_MAX_FRAMES];
    VkDescriptorSet vk_nv12_ds[HYD_VK_MAX_FRAMES];
    uint32_t vk_nv12_w[HYD_VK_MAX_FRAMES];
    uint32_t vk_nv12_h[HYD_VK_MAX_FRAMES];
    AVFrame *vk_in_flight_frame[HYD_VK_MAX_FRAMES];

    /* Per-frame-in-flight host-visible staging buffers + upload images. */
    VkBuffer vk_staging_buf[HYD_VK_MAX_FRAMES];
    VkDeviceMemory vk_staging_mem[HYD_VK_MAX_FRAMES];
    size_t vk_staging_cap[HYD_VK_MAX_FRAMES];
    void *vk_staging_map[HYD_VK_MAX_FRAMES];

    VkImage vk_upload_img[HYD_VK_MAX_FRAMES];
    VkDeviceMemory vk_upload_mem[HYD_VK_MAX_FRAMES];
    uint32_t vk_upload_w[HYD_VK_MAX_FRAMES];
    uint32_t vk_upload_h[HYD_VK_MAX_FRAMES];

    /* Double-buffered wl_shm fallback. */
    HydShmBuf shm_bufs[2];
    uint32_t shm_idx;
} HydWaylandWin;

static size_t hyd_utf8_safe_prefix_len(const char *s, size_t max_len) {
    size_t len = strlen(s);
    if (len <= max_len) {
        return len;
    }
    size_t end = max_len;
    while (end > 0u && (((unsigned char)s[end]) & 0xC0u) == 0x80u) {
        end--;
    }
    return end;
}

static size_t hyd_utf8_safe_buf_len(const uint8_t *buf, size_t len) {
    if (len == 0u) {
        return 0u;
    }
    if ((buf[len - 1u] & 0x80u) == 0u) {
        return len;
    }
    size_t i = len;
    while (i > 0u && (buf[i - 1u] & 0xC0u) == 0x80u) {
        i--;
    }
    if (i == 0u) {
        return 0u;
    }
    uint8_t lead = buf[i - 1u];
    size_t need = 0u;
    if ((lead & 0xE0u) == 0xC0u) need = 2u;
    else if ((lead & 0xF0u) == 0xE0u) need = 3u;
    else if ((lead & 0xF8u) == 0xF0u) need = 4u;
    else return i - 1u;
    size_t have = len - (i - 1u);
    return (have < need) ? (i - 1u) : len;
}

static void hyd_wl_update_viewport(HydWaylandWin *w) {
    if (w->viewport != NULL && w->width > 0u && w->height > 0u) {
        wp_viewport_set_destination(w->viewport, (int32_t)w->width, (int32_t)w->height);
    }
}

static void hyd_ev_push(HydWaylandWin *w, const HydInputEvent *ev) {
    uint32_t next = (w->ev_head + 1u) % HYD_EV_QUEUE_CAP;
    if (next == w->ev_tail) {
        w->ev_tail = (w->ev_tail + 1u) % HYD_EV_QUEUE_CAP;
    }
    w->ev_queue[w->ev_head] = *ev;
    w->ev_head = next;
}

static int hyd_drop_push(HydDropQueue *q, const uint8_t *data, size_t len) {
    if (len == 0u) {
        return 0;
    }
    size_t n = len;
    if (n > HYD_DROP_PATH_MAX - 1u) {
        n = HYD_DROP_PATH_MAX - 1u;
    }
    n = hyd_utf8_safe_buf_len(data, n);
    if (n == 0u) {
        return 0;
    }
    uint32_t next = (q->head + 1u) % HYD_DROP_QUEUE_CAP;
    if (next == q->tail) {
        /* Queue full: reject excess item rather than silently clobbering unread entries. */
        return 0;
    }
    memcpy(q->slots[q->head], data, n);
    q->slots[q->head][n] = 0u;
    q->lens[q->head] = (uint32_t)n;
    q->head = next;
    return 1;
}

static int32_t hyd_drop_pop(HydDropQueue *q, uint8_t *out_buf, uint32_t cap) {
    if (q->tail == q->head) {
        out_buf[0] = 0u;
        return 0;
    }
    uint32_t src_len = q->lens[q->tail];
    size_t max_copy = (size_t)(cap - 1u);
    if (max_copy > (size_t)INT32_MAX) {
        max_copy = (size_t)INT32_MAX;
    }
    size_t n = (src_len <= max_copy) ? (size_t)src_len : max_copy;
    n = hyd_utf8_safe_buf_len(q->slots[q->tail], n);
    if (n > 0u) {
        memcpy(out_buf, q->slots[q->tail], n);
    }
    out_buf[n] = 0u;
    q->lens[q->tail] = 0u;
    q->tail = (q->tail + 1u) % HYD_DROP_QUEUE_CAP;
    return (int32_t)n;
}

/* Inverse D4 orientation transform matrix/offset matching Orientation.to_u8() (0..7):
 * bit 2 (& 4) is horizontal mirror applied BEFORE clockwise rotation by (orient & 3) * 90 deg. */
static void hyd_d4_params(
    uint32_t orient,
    float *m00, float *m01, float *m10, float *m11,
    float *ox, float *oy) {
    switch (orient & 7u) {
        case 0u: *m00 =  1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 =  1.0f; *ox = 0.0f; *oy = 0.0f; break;
        case 1u: *m00 =  0.0f; *m01 =  1.0f; *m10 = -1.0f; *m11 =  0.0f; *ox = 0.0f; *oy = 1.0f; break;
        case 2u: *m00 = -1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 = -1.0f; *ox = 1.0f; *oy = 1.0f; break;
        case 3u: *m00 =  0.0f; *m01 = -1.0f; *m10 =  1.0f; *m11 =  0.0f; *ox = 1.0f; *oy = 0.0f; break;
        case 4u: *m00 = -1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 =  1.0f; *ox = 1.0f; *oy = 0.0f; break;
        case 5u: *m00 =  0.0f; *m01 = -1.0f; *m10 = -1.0f; *m11 =  0.0f; *ox = 1.0f; *oy = 1.0f; break;
        case 6u: *m00 =  1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 = -1.0f; *ox = 0.0f; *oy = 1.0f; break;
        default: *m00 =  0.0f; *m01 =  1.0f; *m10 =  1.0f; *m11 =  0.0f; *ox = 0.0f; *oy = 0.0f; break;
    }
}

static inline void hyd_d4_map_src(
    uint32_t orient,
    uint32_t sw,
    uint32_t sh,
    uint32_t dx,
    uint32_t dy,
    uint32_t *out_sx,
    uint32_t *out_sy) {
    switch (orient & 7u) {
        case 0u: *out_sx = dx;            *out_sy = dy;            break;
        case 1u: *out_sx = dy;            *out_sy = sh - 1u - dx;  break;
        case 2u: *out_sx = sw - 1u - dx;  *out_sy = sh - 1u - dy;  break;
        case 3u: *out_sx = sw - 1u - dy;  *out_sy = dx;            break;
        case 4u: *out_sx = sw - 1u - dx;  *out_sy = dy;            break;
        case 5u: *out_sx = sw - 1u - dy;  *out_sy = sh - 1u - dx;  break;
        case 6u: *out_sx = dx;            *out_sy = sh - 1u - dy;  break;
        default: *out_sx = dy;            *out_sy = dx;            break;
    }
}

static void hyd_rotate_bgra(
    const uint8_t *src,
    uint32_t sw,
    uint32_t sh,
    uint32_t sstride,
    uint32_t orient,
    uint8_t *dst,
    uint32_t dstride) {
    uint32_t is_swap = (orient & 1u) != 0u;
    uint32_t dw = is_swap ? sh : sw;
    uint32_t dh = is_swap ? sw : sh;
    for (uint32_t dy = 0u; dy < dh; dy++) {
        uint8_t *drow = dst + (size_t)dy * (size_t)dstride;
        for (uint32_t dx = 0u; dx < dw; dx++) {
            uint32_t sx = 0u, sy = 0u;
            hyd_d4_map_src(orient, sw, sh, dx, dy, &sx, &sy);
            memcpy(drow + (size_t)dx * 4u,
                   src + (size_t)sy * (size_t)sstride + (size_t)sx * 4u,
                   4u);
        }
    }
}

static void hyd_wl_ensure_xkb(HydWaylandWin *w) {
    if (!w->xkb_dirty) {
        return;
    }
    w->xkb_dirty = 0;
    if (w->xkb_raw_keymap == NULL || w->xkb_raw_len == 0u) {
        return;
    }
    if (w->xkb_ctx == NULL) {
        w->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    }
    if (w->xkb_ctx == NULL) {
        free(w->xkb_raw_keymap);
        w->xkb_raw_keymap = NULL;
        w->xkb_raw_len = 0u;
        return;
    }
    struct xkb_keymap *km = xkb_keymap_new_from_buffer(
        w->xkb_ctx, w->xkb_raw_keymap, w->xkb_raw_len,
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    free(w->xkb_raw_keymap);
    w->xkb_raw_keymap = NULL;
    w->xkb_raw_len = 0u;
    if (km == NULL) {
        return;
    }
    struct xkb_state *st = xkb_state_new(km);
    if (st == NULL) {
        xkb_keymap_unref(km);
        return;
    }
    if (w->xkb_state != NULL) xkb_state_unref(w->xkb_state);
    if (w->xkb_keymap != NULL) xkb_keymap_unref(w->xkb_keymap);
    w->xkb_keymap = km;
    w->xkb_state = st;
    if (w->xkb_mods_valid) {
        xkb_state_update_mask(
            w->xkb_state,
            w->xkb_mods_depressed,
            w->xkb_mods_latched,
            w->xkb_mods_locked,
            0, 0,
            w->xkb_mods_group);
    }
}

static uint32_t hyd_current_mods(HydWaylandWin *w) {
    uint32_t mods = w->mod_bits_keys;
    if (w->xkb_dirty && w->xkb_mods_valid &&
        (w->xkb_mods_locked != 0u || w->xkb_mods_depressed != 0u || w->xkb_mods_latched != 0u)) {
        hyd_wl_ensure_xkb(w);
    }
    if (w->xkb_state != NULL) {
        if (xkb_state_mod_name_is_active(w->xkb_state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0) {
            mods |= HYD_HOST_MOD_CAPS;
        }
        if (xkb_state_mod_name_is_active(w->xkb_state, XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED) > 0) {
            mods |= HYD_HOST_MOD_NUM;
        }
        if (xkb_state_mod_name_is_active(w->xkb_state, "Mod5", XKB_STATE_MODS_EFFECTIVE) > 0) {
            mods |= HYD_HOST_MOD_MODE;
        }
    }
    return mods;
}

static void hyd_update_key_mod(HydWaylandWin *w, uint32_t evdev_key, int pressed) {
    uint32_t bit = 0;
    switch (evdev_key) {
        case KEY_LEFTSHIFT:  bit = HYD_HOST_MOD_LSHIFT; break;
        case KEY_RIGHTSHIFT: bit = HYD_HOST_MOD_RSHIFT; break;
        case KEY_LEFTCTRL:   bit = HYD_HOST_MOD_LCTRL; break;
        case KEY_RIGHTCTRL:  bit = HYD_HOST_MOD_RCTRL; break;
        case KEY_LEFTALT:    bit = HYD_HOST_MOD_LALT; break;
        case KEY_RIGHTALT:   bit = HYD_HOST_MOD_RALT; break;
        case KEY_LEFTMETA:   bit = HYD_HOST_MOD_LSUPER; break;
        case KEY_RIGHTMETA:  bit = HYD_HOST_MOD_RSUPER; break;
        default: break;
    }
    if (bit != 0) {
        if (pressed) {
            w->mod_bits_keys |= bit;
        } else {
            w->mod_bits_keys &= ~bit;
        }
    }
}

/* --- Wayland listeners --- */

static void on_wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener g_wm_base_listener = {
    .ping = on_wm_ping,
};

/* Forward declarations for CSD helpers used by Wayland listeners. */
static int hyd_csd_part_for_surface(const HydWaylandWin *w, const struct wl_surface *surface);
static int hyd_csd_update_geometry(HydWaylandWin *w);
static int hyd_csd_sync_ex(HydWaylandWin *w, int commit_parent);
static void hyd_csd_sync(HydWaylandWin *w);
static int hyd_wl_apply_decor_mode(HydWaylandWin *w);
static void hyd_csd_recompute_output_scale(HydWaylandWin *w);
static void hyd_csd_set_title_buf(HydWaylandWin *w, const char *title);
static void hyd_csd_update_hover(HydWaylandWin *w);
static void hyd_csd_handle_ptr_button(
    HydWaylandWin *w,
    int part,
    uint32_t serial,
    uint32_t button,
    uint32_t state);

static int hyd_wl_states_has_suspended(const uint32_t *states, size_t count) {
    if (states == NULL) {
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        if (states[i] == XDG_TOPLEVEL_STATE_SUSPENDED) {
            return 1;
        }
    }
    return 0;
}

static void hyd_wl_commit_pending_states(
    HydWaylandWin *w,
    int *out_state_changed,
    int *out_fs_changed) {
    if (!w->pending_has_states) {
        return;
    }
    if (w->csd.maximized != w->pending_maximized) {
        w->csd.maximized = w->pending_maximized;
        if (out_state_changed != NULL) *out_state_changed = 1;
    }
    if (w->csd.fullscreen != w->pending_fullscreen) {
        w->csd.fullscreen = w->pending_fullscreen;
        if (out_state_changed != NULL) *out_state_changed = 1;
        if (out_fs_changed != NULL) *out_fs_changed = 1;
    }
    if (w->csd.activated != w->pending_activated) {
        w->csd.activated = w->pending_activated;
        if (out_state_changed != NULL) *out_state_changed = 1;
    }
    bool next_suspended = (w->pending_suspended != 0);
    if (w->suspended != next_suspended) {
        w->suspended = next_suspended;
    }
    w->pending_has_states = 0;
}

static void on_xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    HydWaylandWin *w = (HydWaylandWin *)data;
    xdg_surface_ack_configure(xs, serial);
    w->configured = 1;
    w->xdg_configured = 1;

    int decor_changed = hyd_wl_apply_decor_mode(w);

    int state_changed = 0;
    int fs_changed = 0;
    hyd_wl_commit_pending_states(w, &state_changed, &fs_changed);

    int resized = 0;
    if (w->pending_has_size) {
        uint32_t next_w = w->pending_w;
        uint32_t next_h = w->pending_h;
        w->pending_has_size = 0;
        w->last_cfg_has_size = 1;
        int csd_active = (w->decor_mode == HYD_DECOR_CSD_NATIVE);
        if (csd_active) {
            hyd_csd_configure_content_size(
                next_w, next_h, 1, w->csd.fullscreen, &next_w, &next_h);
        }
        if (next_w > 0u && next_h > 0u &&
            (next_w != w->width || next_h != w->height)) {
            w->width = next_w;
            w->height = next_h;
            hyd_wl_update_viewport(w);
            w->vk_need_recreate = 1;
            resized = 1;
            if (w->mapped) {
                HydInputEvent ev = {0};
                ev.kind = HYD_EV_RESIZE;
                ev.x = (int32_t)w->width;
                ev.y = (int32_t)w->height;
                hyd_ev_push(w, &ev);
            }
        }
    } else if (!w->mapped) {
        w->last_cfg_has_size = 0;
    }

    if (w->mapped && (decor_changed || resized || state_changed)) {
        int pos_changed = 0;
        if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
            pos_changed = hyd_csd_sync_ex(w, 0);
        }
        int geom_changed = hyd_csd_update_geometry(w);
        if ((pos_changed || geom_changed || decor_changed || fs_changed) &&
            w->surface != NULL) {
            wl_surface_commit(w->surface);
        }
        if (w->display != NULL) {
            wl_display_flush(w->display);
        }
    }
}

static const struct xdg_surface_listener g_xdg_surface_listener = {
    .configure = on_xdg_surface_configure,
};

static void on_toplevel_configure(
    void *data,
    struct xdg_toplevel *tl,
    int32_t width,
    int32_t height,
    struct wl_array *states) {
    (void)tl;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (width > 0 && height > 0) {
        w->pending_w = (uint32_t)width;
        w->pending_h = (uint32_t)height;
        w->pending_has_size = 1;
    }
    if (states != NULL) {
        int maximized = 0;
        int fullscreen = 0;
        int activated = 0;
        uint32_t *st = NULL;
        wl_array_for_each(st, states) {
            if (*st == XDG_TOPLEVEL_STATE_MAXIMIZED) maximized = 1;
            else if (*st == XDG_TOPLEVEL_STATE_FULLSCREEN) fullscreen = 1;
            else if (*st == XDG_TOPLEVEL_STATE_ACTIVATED) activated = 1;
        }
        int suspended = hyd_wl_states_has_suspended(
            (const uint32_t *)states->data,
            states->size / sizeof(uint32_t));
        w->pending_maximized = maximized;
        w->pending_fullscreen = fullscreen;
        w->pending_activated = activated;
        w->pending_suspended = suspended;
        w->pending_has_states = 1;
    }
}

static void on_xdg_decor_configure(
    void *data,
    struct zxdg_toplevel_decoration_v1 *decor,
    uint32_t mode) {
    (void)decor;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->xdg_decor_configured = 1;
    int next_ssd = (mode == HYD_ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) ? 1 : 0;
    if (!w->xdg_decor_mode_valid || w->ssd_server_mode != next_ssd || w->pending_decor_changed) {
        w->pending_decor_mode = next_ssd;
        w->pending_decor_changed = 1;
    }
    w->xdg_decor_mode_valid = 1;
}

static const struct zxdg_toplevel_decoration_v1_listener g_xdg_decor_listener = {
    .configure = on_xdg_decor_configure,
};

static void on_toplevel_close(void *data, struct xdg_toplevel *tl) {
    (void)tl;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->should_close = 1;
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_QUIT;
    hyd_ev_push(w, &ev);
}

static void on_toplevel_configure_bounds(
    void *data,
    struct xdg_toplevel *tl,
    int32_t width,
    int32_t height) {
    (void)data;
    (void)tl;
    (void)width;
    (void)height;
}

static void on_toplevel_wm_caps(
    void *data,
    struct xdg_toplevel *tl,
    struct wl_array *caps) {
    (void)data;
    (void)tl;
    (void)caps;
}

static const struct xdg_toplevel_listener g_toplevel_listener = {
    .configure = on_toplevel_configure,
    .close = on_toplevel_close,
    .configure_bounds = on_toplevel_configure_bounds,
    .wm_capabilities = on_toplevel_wm_caps,
};

/* --- libdecor listeners --- */

static void on_decor_error(
    struct libdecor *context,
    enum libdecor_error error,
    const char *message) {
    (void)context;
    fprintf(stderr, "[hydraulics] libdecor error (%d): %s\n",
            (int)error, message != NULL ? message : "");
}

static struct libdecor_interface g_decor_iface = {
    .error = on_decor_error,
};

static void on_decor_frame_configure(
    struct libdecor_frame *frame,
    struct libdecor_configuration *config,
    void *user_data) {
    HydWaylandWin *w = (HydWaylandWin *)user_data;
    if (w == NULL) {
        return;
    }
    if (g_ld.configuration_get_window_state != NULL && config != NULL) {
        enum libdecor_window_state win_state = LIBDECOR_WINDOW_STATE_NONE;
        if (g_ld.configuration_get_window_state(config, &win_state)) {
            w->suspended = (win_state & LIBDECOR_WINDOW_STATE_SUSPENDED) != 0;
        }
    }
    int cw = 0;
    int ch = 0;
    int got_size = (g_ld.configuration_get_content_size(config, frame, &cw, &ch) &&
                    cw > 0 && ch > 0);
    if (!w->mapped && (w->width == 0u || w->height == 0u)) {
        int commit_w = got_size ? cw : 160;
        int commit_h = got_size ? ch : 160;
        if (commit_w < 1) commit_w = 1;
        if (commit_h < 1) commit_h = 1;
        if ((uint32_t)commit_w > HYD_MAX_DIM) commit_w = (int)HYD_MAX_DIM;
        if ((uint32_t)commit_h > HYD_MAX_DIM) commit_h = (int)HYD_MAX_DIM;
        w->configured = 1;
        w->decor_configured = 1;
        struct libdecor_state *state = g_ld.state_new(commit_w, commit_h);
        if (state != NULL) {
            g_ld.frame_commit(frame, state, config);
            g_ld.state_free(state);
        }
        return;
    }
    if (!got_size) {
        cw = (int)w->width;
        ch = (int)w->height;
    }
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    if ((uint32_t)cw > HYD_MAX_DIM) cw = (int)HYD_MAX_DIM;
    if ((uint32_t)ch > HYD_MAX_DIM) ch = (int)HYD_MAX_DIM;

    int resized = ((uint32_t)cw != w->width || (uint32_t)ch != w->height);
    w->width = (uint32_t)cw;
    w->height = (uint32_t)ch;
    w->configured = 1;
    w->decor_configured = 1;
    hyd_wl_update_viewport(w);
    if (resized) {
        w->vk_need_recreate = 1;
        HydInputEvent ev = {0};
        ev.kind = HYD_EV_RESIZE;
        ev.x = (int32_t)w->width;
        ev.y = (int32_t)w->height;
        hyd_ev_push(w, &ev);
    }

    struct libdecor_state *state = g_ld.state_new(cw, ch);
    if (state != NULL) {
        g_ld.frame_commit(frame, state, config);
        g_ld.state_free(state);
    }
}

static void on_decor_frame_close(struct libdecor_frame *frame, void *user_data) {
    (void)frame;
    HydWaylandWin *w = (HydWaylandWin *)user_data;
    if (w == NULL) {
        return;
    }
    w->should_close = 1;
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_QUIT;
    hyd_ev_push(w, &ev);
}

static void on_decor_frame_commit(struct libdecor_frame *frame, void *user_data) {
    (void)frame;
    HydWaylandWin *w = (HydWaylandWin *)user_data;
    if (w != NULL && w->surface != NULL) {
        wl_surface_commit(w->surface);
    }
}

static void on_decor_frame_dismiss_popup(
    struct libdecor_frame *frame,
    const char *seat_name,
    void *user_data) {
    (void)frame;
    (void)seat_name;
    (void)user_data;
}

static struct libdecor_frame_interface g_decor_frame_iface = {
    .configure = on_decor_frame_configure,
    .close = on_decor_frame_close,
    .commit = on_decor_frame_commit,
    .dismiss_popup = on_decor_frame_dismiss_popup,
};

static void on_frac_scale(
    void *data,
    struct wp_fractional_scale_v1 *fs,
    uint32_t scale) {
    (void)fs;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int32_t old_csd_scale = hyd_csd_compute_scale(
        w->has_frac_scale, w->scale_120, w->output_scale);
    w->has_frac_scale = 1;
    if (scale > 0 && scale != w->scale_120) {
        w->scale_120 = scale;
        if (w->viewport != NULL) {
            w->vk_need_recreate = 1;
        }
    }
    int32_t new_csd_scale = hyd_csd_compute_scale(
        w->has_frac_scale, w->scale_120, w->output_scale);
    if (w->mapped && w->decor_mode == HYD_DECOR_CSD_NATIVE && new_csd_scale != old_csd_scale) {
        hyd_csd_sync(w);
    }
}

static const struct wp_fractional_scale_v1_listener g_frac_scale_listener = {
    .preferred_scale = on_frac_scale,
};

static void on_wl_output_geometry(
    void *data,
    struct wl_output *o,
    int32_t x,
    int32_t y,
    int32_t phys_w,
    int32_t phys_h,
    int32_t subpixel,
    const char *make,
    const char *model,
    int32_t transform) {
    (void)data; (void)o; (void)x; (void)y; (void)phys_w; (void)phys_h;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void on_wl_output_mode(
    void *data,
    struct wl_output *o,
    uint32_t flags,
    int32_t width,
    int32_t height,
    int32_t refresh) {
    (void)data; (void)o; (void)flags; (void)width; (void)height; (void)refresh;
}

static void on_wl_output_done(void *data, struct wl_output *o) {
    (void)o;
    HydWaylandWin *w = (HydWaylandWin *)data;
    hyd_csd_recompute_output_scale(w);
}

static void on_wl_output_scale(void *data, struct wl_output *o, int32_t factor) {
    HydWaylandWin *w = (HydWaylandWin *)data;
    int32_t s = factor;
    if (s < 1) s = 1;
    if (s > 3) s = 3;
    for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
        if (w->outputs[i].output == o) {
            w->outputs[i].scale = s;
            break;
        }
    }
    if (wl_output_get_version(o) < 2u) {
        hyd_csd_recompute_output_scale(w);
    }
}

static void on_wl_output_name(void *data, struct wl_output *o, const char *name) {
    (void)data; (void)o; (void)name;
}

static void on_wl_output_description(void *data, struct wl_output *o, const char *desc) {
    (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener g_wl_output_listener = {
    .geometry = on_wl_output_geometry,
    .mode = on_wl_output_mode,
    .done = on_wl_output_done,
    .scale = on_wl_output_scale,
    .name = on_wl_output_name,
    .description = on_wl_output_description,
};

static void on_wl_surface_enter(void *data, struct wl_surface *s, struct wl_output *o) {
    (void)s;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int free_idx = -1;
    for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
        if (w->surface_outputs[i] == o) return;
        if (w->surface_outputs[i] == NULL && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx >= 0) {
        w->surface_outputs[free_idx] = o;
        hyd_csd_recompute_output_scale(w);
    }
}

static void on_wl_surface_leave(void *data, struct wl_surface *s, struct wl_output *o) {
    (void)s;
    HydWaylandWin *w = (HydWaylandWin *)data;
    for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
        if (w->surface_outputs[i] == o) {
            w->surface_outputs[i] = NULL;
            hyd_csd_recompute_output_scale(w);
            return;
        }
    }
}

static void on_wl_surface_pref_scale(void *data, struct wl_surface *s, int32_t factor) {
    (void)data; (void)s; (void)factor;
}

static void on_wl_surface_pref_transform(void *data, struct wl_surface *s, uint32_t transform) {
    (void)data; (void)s; (void)transform;
}

static const struct wl_surface_listener g_wl_surface_listener = {
    .enter = on_wl_surface_enter,
    .leave = on_wl_surface_leave,
    .preferred_buffer_scale = on_wl_surface_pref_scale,
    .preferred_buffer_transform = on_wl_surface_pref_transform,
};

static void on_rel_motion(
    void *data,
    struct zwp_relative_pointer_v1 *rp,
    uint32_t utime_hi,
    uint32_t utime_lo,
    wl_fixed_t dx,
    wl_fixed_t dy,
    wl_fixed_t dx_unaccel,
    wl_fixed_t dy_unaccel) {
    (void)rp;
    (void)utime_hi;
    (void)utime_lo;
    (void)dx;
    (void)dy;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (w->ptr_surface != NULL && hyd_csd_part_for_surface(w, w->ptr_surface) >= 0) {
        return;
    }
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_MOUSE_MOVE;
    ev.mods = hyd_current_mods(w);
    ev.x = w->ptr_x;
    ev.y = w->ptr_y;
    ev.dx = wl_fixed_to_int(dx_unaccel);
    ev.dy = wl_fixed_to_int(dy_unaccel);
    ev.buttons = w->ptr_buttons;
    ev.flags = 2u;
    hyd_ev_push(w, &ev);
}

static const struct zwp_relative_pointer_v1_listener g_rel_ptr_listener = {
    .relative_motion = on_rel_motion,
};

/* Keyboard */
static void on_kbd_keymap(
    void *data,
    struct wl_keyboard *kbd,
    uint32_t format,
    int32_t fd,
    uint32_t size) {
    (void)kbd;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size <= 1u || size > (1024u * 1024u)) {
        if (fd >= 0) close(fd);
        return;
    }
    char *map = (char *)mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        return;
    }
    size_t klen = (map[size - 1u] == '\0') ? (size_t)(size - 1u) : (size_t)size;
    char *copy = (char *)malloc(klen + 1u);
    if (copy != NULL) {
        memcpy(copy, map, klen);
        copy[klen] = '\0';
        free(w->xkb_raw_keymap);
        w->xkb_raw_keymap = copy;
        w->xkb_raw_len = klen;
        if (w->xkb_state != NULL) {
            xkb_state_unref(w->xkb_state);
            w->xkb_state = NULL;
        }
        if (w->xkb_keymap != NULL) {
            xkb_keymap_unref(w->xkb_keymap);
            w->xkb_keymap = NULL;
        }
        w->xkb_dirty = 1;
    }
    munmap(map, size);
}

static void on_kbd_enter(
    void *data,
    struct wl_keyboard *kbd,
    uint32_t serial,
    struct wl_surface *surface,
    struct wl_array *keys) {
    (void)kbd;
    (void)surface;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->last_input_serial = serial;
    w->mod_bits_keys = 0;
    if (keys != NULL) {
        uint32_t *k = NULL;
        wl_array_for_each(k, keys) {
            hyd_update_key_mod(w, *k, 1);
        }
    }
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_FOCUS_IN;
    hyd_ev_push(w, &ev);
}

static void on_kbd_leave(
    void *data,
    struct wl_keyboard *kbd,
    uint32_t serial,
    struct wl_surface *surface) {
    (void)kbd;
    (void)serial;
    (void)surface;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->mod_bits_keys = 0;
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_FOCUS_OUT;
    hyd_ev_push(w, &ev);
}

static void on_kbd_key(
    void *data,
    struct wl_keyboard *kbd,
    uint32_t serial,
    uint32_t time,
    uint32_t key,
    uint32_t state) {
    (void)kbd;
    (void)time;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->last_input_serial = serial;
    int pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
    hyd_update_key_mod(w, key, pressed);
    hyd_wl_ensure_xkb(w);

    uint32_t sym = 0;
    if (w->xkb_state != NULL) {
        sym = (uint32_t)xkb_state_key_get_one_sym(w->xkb_state, key + 8u);
    }
    uint32_t mods = hyd_current_mods(w);

    HydInputEvent ev = {0};
    ev.kind = pressed ? HYD_EV_KEY_DOWN : HYD_EV_KEY_UP;
    ev.code = key;
    ev.sym = sym;
    ev.mods = mods;
    hyd_ev_push(w, &ev);

    if (pressed && w->xkb_state != NULL) {
        char buf[32];
        int n = xkb_state_key_get_utf8(w->xkb_state, key + 8u, buf, sizeof(buf));
        if (n > 0) {
            uint8_t b0 = (uint8_t)buf[0];
            if (!(n == 1 && (b0 < 0x20u || b0 == 0x7fu))) {
                HydInputEvent tev = {0};
                tev.kind = HYD_EV_TEXT;
                tev.code = key;
                tev.sym = sym;
                tev.mods = mods;
                uint32_t copy_n = (uint32_t)n;
                if (copy_n > sizeof(tev.text)) {
                    copy_n = (uint32_t)sizeof(tev.text);
                }
                tev.text_len = copy_n;
                memcpy(tev.text, buf, copy_n);
                hyd_ev_push(w, &tev);
            }
        }
    }
}

static void on_kbd_modifiers(
    void *data,
    struct wl_keyboard *kbd,
    uint32_t serial,
    uint32_t mods_depressed,
    uint32_t mods_latched,
    uint32_t mods_locked,
    uint32_t group) {
    (void)kbd;
    (void)serial;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->xkb_mods_depressed = mods_depressed;
    w->xkb_mods_latched = mods_latched;
    w->xkb_mods_locked = mods_locked;
    w->xkb_mods_group = group;
    w->xkb_mods_valid = 1;
    if (w->xkb_state != NULL) {
        xkb_state_update_mask(
            w->xkb_state, mods_depressed, mods_latched, mods_locked, 0, 0, group);
    }
}

static void on_kbd_repeat(
    void *data,
    struct wl_keyboard *kbd,
    int32_t rate,
    int32_t delay) {
    (void)kbd;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->repeat_rate = rate > 0 ? (uint32_t)rate : 0u;
    w->repeat_delay = delay > 0 ? (uint32_t)delay : 0u;
}

static const struct wl_keyboard_listener g_kbd_listener = {
    .keymap = on_kbd_keymap,
    .enter = on_kbd_enter,
    .leave = on_kbd_leave,
    .key = on_kbd_key,
    .modifiers = on_kbd_modifiers,
    .repeat_info = on_kbd_repeat,
};

/* Pointer */
static uint32_t hyd_button_bit(uint32_t evdev_btn) {
    switch (evdev_btn) {
        case BTN_LEFT:   return 1u << 0;
        case BTN_RIGHT:  return 1u << 1;
        case BTN_MIDDLE: return 1u << 2;
        case BTN_SIDE:   return 1u << 3;
        case BTN_EXTRA:  return 1u << 4;
        default:         return 0u;
    }
}

static void on_ptr_enter(
    void *data,
    struct wl_pointer *p,
    uint32_t serial,
    struct wl_surface *surface,
    wl_fixed_t sx,
    wl_fixed_t sy) {
    (void)p;
    (void)serial;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->ptr_surface = surface;
    int part = hyd_csd_part_for_surface(w, surface);
    if (part >= 0) {
        w->csd.ptr_x = wl_fixed_to_int(sx);
        w->csd.ptr_y = wl_fixed_to_int(sy);
        if (part == HYD_CSD_TOP) {
            hyd_csd_update_hover(w);
        } else if (w->csd.hovered_btn != HYD_CSD_BTN_NONE) {
            w->csd.hovered_btn = HYD_CSD_BTN_NONE;
            hyd_csd_sync(w);
        }
        return;
    }
    if (w->csd.hovered_btn != HYD_CSD_BTN_NONE || w->csd.pressed_btn != HYD_CSD_BTN_NONE) {
        w->csd.hovered_btn = HYD_CSD_BTN_NONE;
        w->csd.pressed_btn = HYD_CSD_BTN_NONE;
        hyd_csd_sync(w);
    }
    w->ptr_x = wl_fixed_to_int(sx);
    w->ptr_y = wl_fixed_to_int(sy);
}

static void on_ptr_leave(
    void *data,
    struct wl_pointer *p,
    uint32_t serial,
    struct wl_surface *surface) {
    (void)p;
    (void)serial;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int part = hyd_csd_part_for_surface(w, surface);
    if (w->ptr_surface == surface) {
        w->ptr_surface = NULL;
    }
    if (part >= 0) {
        int changed = (w->csd.hovered_btn != HYD_CSD_BTN_NONE ||
                       w->csd.pressed_btn != HYD_CSD_BTN_NONE);
        w->csd.hovered_btn = HYD_CSD_BTN_NONE;
        w->csd.pressed_btn = HYD_CSD_BTN_NONE;
        if (changed) {
            hyd_csd_sync(w);
        }
    }
}

static void on_ptr_motion(
    void *data,
    struct wl_pointer *p,
    uint32_t time,
    wl_fixed_t sx,
    wl_fixed_t sy) {
    (void)p;
    (void)time;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int part = hyd_csd_part_for_surface(w, w->ptr_surface);
    if (part >= 0) {
        w->csd.ptr_x = wl_fixed_to_int(sx);
        w->csd.ptr_y = wl_fixed_to_int(sy);
        if (part == HYD_CSD_TOP) {
            hyd_csd_update_hover(w);
        }
        return;
    }
    if (w->ptr_surface != w->surface) {
        return;
    }
    int32_t nx = wl_fixed_to_int(sx);
    int32_t ny = wl_fixed_to_int(sy);
    int32_t dx = nx - w->ptr_x;
    int32_t dy = ny - w->ptr_y;
    w->ptr_x = nx;
    w->ptr_y = ny;

    HydInputEvent ev = {0};
    ev.kind = HYD_EV_MOUSE_MOVE;
    ev.mods = hyd_current_mods(w);
    ev.x = nx;
    ev.y = ny;
    ev.dx = dx;
    ev.dy = dy;
    ev.buttons = w->ptr_buttons;
    hyd_ev_push(w, &ev);
}

static void on_ptr_button(
    void *data,
    struct wl_pointer *p,
    uint32_t serial,
    uint32_t time,
    uint32_t button,
    uint32_t state) {
    (void)p;
    (void)time;
    HydWaylandWin *w = (HydWaylandWin *)data;
    w->last_input_serial = serial;
    int part = hyd_csd_part_for_surface(w, w->ptr_surface);
    if (part >= 0) {
        hyd_csd_handle_ptr_button(w, part, serial, button, state);
        return;
    }
    if (w->ptr_surface != w->surface) {
        return;
    }
    w->csd.last_drag_click_us = 0ull;
    int pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
    uint32_t bit = hyd_button_bit(button);
    if (pressed) {
        w->ptr_buttons |= bit;
    } else {
        w->ptr_buttons &= ~bit;
    }

    HydInputEvent ev = {0};
    ev.kind = pressed ? HYD_EV_MOUSE_DOWN : HYD_EV_MOUSE_UP;
    ev.code = button;
    ev.mods = hyd_current_mods(w);
    ev.x = w->ptr_x;
    ev.y = w->ptr_y;
    ev.buttons = w->ptr_buttons;
    hyd_ev_push(w, &ev);
}

static void on_ptr_axis(
    void *data,
    struct wl_pointer *p,
    uint32_t time,
    uint32_t axis,
    wl_fixed_t value) {
    (void)p;
    (void)time;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (w->ptr_surface != w->surface) {
        return;
    }
    double dv = wl_fixed_to_double(value);
    if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        w->ptr_axis_dbl_x += dv;
        w->ptr_axis_has_axis_x = 1;
    } else if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        w->ptr_axis_dbl_y += dv;
        w->ptr_axis_has_axis_y = 1;
    }
}

static void on_ptr_frame(void *data, struct wl_pointer *p) {
    (void)p;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (w->ptr_surface != w->surface) {
        w->ptr_axis_has_value120_x = 0;
        w->ptr_axis_has_value120_y = 0;
        w->ptr_axis_has_axis_x = 0;
        w->ptr_axis_has_axis_y = 0;
        w->ptr_axis_v120_x = 0;
        w->ptr_axis_v120_y = 0;
        w->ptr_axis_dbl_x = 0.0;
        w->ptr_axis_dbl_y = 0.0;
        return;
    }
    int32_t dx = 0;
    int32_t dy = 0;
    if (w->ptr_axis_has_value120_x) {
        dx = w->ptr_axis_v120_x;
    } else if (w->ptr_axis_has_axis_x) {
        dx = (int32_t)(w->ptr_axis_dbl_x * 8.0);
    }
    if (w->ptr_axis_has_value120_y) {
        dy = -w->ptr_axis_v120_y;
    } else if (w->ptr_axis_has_axis_y) {
        dy = (int32_t)(-w->ptr_axis_dbl_y * 8.0);
    }
    if (dx != 0 || dy != 0) {
        HydInputEvent ev = {0};
        ev.kind = HYD_EV_MOUSE_WHEEL;
        ev.mods = hyd_current_mods(w);
        ev.x = w->ptr_x;
        ev.y = w->ptr_y;
        ev.dx = dx;
        ev.dy = dy;
        ev.buttons = w->ptr_buttons;
        hyd_ev_push(w, &ev);
    }
    w->ptr_axis_has_value120_x = 0;
    w->ptr_axis_has_value120_y = 0;
    w->ptr_axis_has_axis_x = 0;
    w->ptr_axis_has_axis_y = 0;
    w->ptr_axis_v120_x = 0;
    w->ptr_axis_v120_y = 0;
    w->ptr_axis_dbl_x = 0.0;
    w->ptr_axis_dbl_y = 0.0;
}
static void on_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) { (void)data; (void)p; (void)src; }
static void on_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) { (void)data; (void)p; (void)time; (void)axis; }
static void on_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete) { (void)data; (void)p; (void)axis; (void)discrete; }
static void on_ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t value120) {
    (void)p;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (w->ptr_surface != w->surface) {
        return;
    }
    if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        w->ptr_axis_v120_x += value120;
        w->ptr_axis_has_value120_x = 1;
    } else if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        w->ptr_axis_v120_y += value120;
        w->ptr_axis_has_value120_y = 1;
    }
}
static void on_ptr_axis_rel_dir(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) { (void)data; (void)p; (void)axis; (void)dir; }

static const struct wl_pointer_listener g_ptr_listener = {
    .enter = on_ptr_enter,
    .leave = on_ptr_leave,
    .motion = on_ptr_motion,
    .button = on_ptr_button,
    .axis = on_ptr_axis,
    .frame = on_ptr_frame,
    .axis_source = on_ptr_axis_source,
    .axis_stop = on_ptr_axis_stop,
    .axis_discrete = on_ptr_axis_discrete,
    .axis_value120 = on_ptr_axis_value120,
    .axis_relative_direction = on_ptr_axis_rel_dir,
};

/* Touch */
static void on_touch_down(
    void *data,
    struct wl_touch *t,
    uint32_t serial,
    uint32_t time,
    struct wl_surface *surface,
    int32_t id,
    wl_fixed_t x,
    wl_fixed_t y) {
    (void)t; (void)time;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int is_content = (w->surface != NULL && surface == w->surface);
    int32_t tx = wl_fixed_to_int(x);
    int32_t ty = wl_fixed_to_int(y);
    if (!hyd_touch_slot_down(w->touch_slots, is_content, id, tx, ty)) {
        return;
    }
    w->last_input_serial = serial;
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_TOUCH_DOWN;
    ev.pointer_id = (uint64_t)(uint32_t)id;
    ev.x = tx;
    ev.y = ty;
    ev.pressure = 1.0f;
    hyd_ev_push(w, &ev);
}

static void on_touch_up(
    void *data,
    struct wl_touch *t,
    uint32_t serial,
    uint32_t time,
    int32_t id) {
    (void)t; (void)serial; (void)time;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int32_t tx = 0;
    int32_t ty = 0;
    if (!hyd_touch_slot_up(w->touch_slots, id, &tx, &ty)) {
        return;
    }
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_TOUCH_UP;
    ev.pointer_id = (uint64_t)(uint32_t)id;
    ev.x = tx;
    ev.y = ty;
    ev.pressure = 0.0f;
    hyd_ev_push(w, &ev);
}

static void on_touch_motion(
    void *data,
    struct wl_touch *t,
    uint32_t time,
    int32_t id,
    wl_fixed_t x,
    wl_fixed_t y) {
    (void)t; (void)time;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int32_t tx = wl_fixed_to_int(x);
    int32_t ty = wl_fixed_to_int(y);
    if (!hyd_touch_slot_motion(w->touch_slots, id, tx, ty)) {
        return;
    }
    HydInputEvent ev = {0};
    ev.kind = HYD_EV_TOUCH_MOVE;
    ev.pointer_id = (uint64_t)(uint32_t)id;
    ev.x = tx;
    ev.y = ty;
    ev.pressure = 1.0f;
    hyd_ev_push(w, &ev);
}

static void on_touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }
static void on_touch_cancel(void *data, struct wl_touch *t) {
    (void)t;
    HydWaylandWin *w = (HydWaylandWin *)data;
    HydTouchSlot cancelled[HYD_TOUCH_SLOT_CAP];
    uint32_t n = hyd_touch_slot_cancel_all(w->touch_slots, cancelled, HYD_TOUCH_SLOT_CAP);
    for (uint32_t i = 0; i < n && i < HYD_TOUCH_SLOT_CAP; i++) {
        HydInputEvent ev = {0};
        ev.kind = HYD_EV_TOUCH_UP;
        ev.pointer_id = (uint64_t)(uint32_t)cancelled[i].id;
        ev.x = cancelled[i].x;
        ev.y = cancelled[i].y;
        ev.pressure = 0.0f;
        hyd_ev_push(w, &ev);
    }
}
static void on_touch_shape(void *data, struct wl_touch *t, int32_t id, wl_fixed_t maj, wl_fixed_t min) { (void)data; (void)t; (void)id; (void)maj; (void)min; }
static void on_touch_orient(void *data, struct wl_touch *t, int32_t id, wl_fixed_t ang) { (void)data; (void)t; (void)id; (void)ang; }

static const struct wl_touch_listener g_touch_listener = {
    .down = on_touch_down,
    .up = on_touch_up,
    .motion = on_touch_motion,
    .frame = on_touch_frame,
    .cancel = on_touch_cancel,
    .shape = on_touch_shape,
    .orientation = on_touch_orient,
};

/* Clipboard / drag-and-drop data device */
static void hyd_pending_offer_remove(
    HydWaylandWin *w,
    struct wl_data_offer *offer,
    int *out_has_utf8,
    int *out_has_plain,
    int *out_has_uri_list,
    int *out_mime_seen) {
    if (out_has_utf8 != NULL) *out_has_utf8 = 0;
    if (out_has_plain != NULL) *out_has_plain = 0;
    if (out_has_uri_list != NULL) *out_has_uri_list = 0;
    if (out_mime_seen != NULL) *out_mime_seen = 0;
    for (uint32_t i = 0; i < HYD_MAX_PENDING_OFFERS; i++) {
        if (w->pending_offers[i].offer == offer) {
            if (out_has_utf8 != NULL) *out_has_utf8 = w->pending_offers[i].has_utf8;
            if (out_has_plain != NULL) *out_has_plain = w->pending_offers[i].has_plain;
            if (out_has_uri_list != NULL) *out_has_uri_list = w->pending_offers[i].has_uri_list;
            if (out_mime_seen != NULL) *out_mime_seen = w->pending_offers[i].mime_seen;
            memset(&w->pending_offers[i], 0, sizeof(w->pending_offers[i]));
            return;
        }
    }
}

static void on_data_offer_mime(void *data, struct wl_data_offer *offer, const char *mime_type) {
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (mime_type == NULL) {
        return;
    }
    int is_utf8 = (strcmp(mime_type, "text/plain;charset=utf-8") == 0);
    int is_plain = (strcmp(mime_type, "text/plain") == 0);
    int is_uri_list = (strcmp(mime_type, "text/uri-list") == 0);
    if (w->current_offer == offer) {
        w->current_offer_mime_seen = 1;
        if (is_utf8) w->current_offer_has_utf8 = 1;
        if (is_plain) w->current_offer_has_plain = 1;
        return;
    }
    if (w->dnd_offer == offer) {
        if (is_uri_list) w->dnd_offer_has_uri_list = 1;
        return;
    }
    for (uint32_t i = 0; i < HYD_MAX_PENDING_OFFERS; i++) {
        if (w->pending_offers[i].offer == offer) {
            w->pending_offers[i].mime_seen = 1;
            if (is_utf8) w->pending_offers[i].has_utf8 = 1;
            if (is_plain) w->pending_offers[i].has_plain = 1;
            if (is_uri_list) w->pending_offers[i].has_uri_list = 1;
            return;
        }
    }
}

static void on_data_offer_source_actions(void *data, struct wl_data_offer *offer, uint32_t actions) {
    (void)data; (void)offer; (void)actions;
}
static void on_data_offer_action(void *data, struct wl_data_offer *offer, uint32_t action) {
    (void)data; (void)offer; (void)action;
}

static const struct wl_data_offer_listener g_data_offer_listener = {
    .offer = on_data_offer_mime,
    .source_actions = on_data_offer_source_actions,
    .action = on_data_offer_action,
};

static void on_data_offer(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)dd;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (offer == NULL) {
        return;
    }
    wl_data_offer_add_listener(offer, &g_data_offer_listener, w);
    for (uint32_t i = 0; i < HYD_MAX_PENDING_OFFERS; i++) {
        if (w->pending_offers[i].offer == NULL) {
            w->pending_offers[i].offer = offer;
            w->pending_offers[i].has_utf8 = 0;
            w->pending_offers[i].has_plain = 0;
            w->pending_offers[i].has_uri_list = 0;
            w->pending_offers[i].mime_seen = 0;
            return;
        }
    }
}

static void on_data_enter(
    void *data,
    struct wl_data_device *dd,
    uint32_t serial,
    struct wl_surface *surface,
    wl_fixed_t x,
    wl_fixed_t y,
    struct wl_data_offer *offer) {
    (void)dd; (void)x; (void)y;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int has_uri_list = 0;
    if (offer != NULL) {
        hyd_pending_offer_remove(w, offer, NULL, NULL, &has_uri_list, NULL);
    }
    if (w->dnd_offer != NULL && w->dnd_offer != offer && w->dnd_offer != w->current_offer) {
        wl_data_offer_destroy(w->dnd_offer);
    }
    w->dnd_on_content = (w->surface != NULL && surface == w->surface);
    w->dnd_serial = serial;
    if (!w->dnd_on_content) {
        if (offer != NULL) {
            wl_data_offer_accept(offer, serial, NULL);
            if (wl_proxy_get_version((struct wl_proxy *)offer) >= 3u) {
                wl_data_offer_set_actions(
                    offer,
                    WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE,
                    WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
            }
            if (offer != w->current_offer) {
                wl_data_offer_destroy(offer);
            }
        }
        w->dnd_offer = NULL;
        w->dnd_offer_has_uri_list = 0;
        return;
    }
    w->dnd_offer = (offer != w->current_offer) ? offer : NULL;
    w->dnd_offer_has_uri_list = has_uri_list;
    if (w->dnd_offer != NULL) {
        if (w->dnd_offer_has_uri_list) {
            wl_data_offer_accept(w->dnd_offer, serial, "text/uri-list");
            if (wl_proxy_get_version((struct wl_proxy *)w->dnd_offer) >= 3u) {
                wl_data_offer_set_actions(
                    w->dnd_offer,
                    WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                    WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
            }
        } else {
            wl_data_offer_accept(w->dnd_offer, serial, NULL);
        }
    }
}

static void on_data_leave(void *data, struct wl_data_device *dd) {
    (void)dd;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (w->dnd_offer != NULL && w->dnd_offer != w->current_offer) {
        wl_data_offer_destroy(w->dnd_offer);
    }
    w->dnd_offer = NULL;
    w->dnd_offer_has_uri_list = 0;
    w->dnd_on_content = false;
}

static void on_data_motion(void *data, struct wl_data_device *dd, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    (void)dd; (void)time; (void)x; (void)y;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (!w->dnd_on_content) {
        if (w->dnd_offer != NULL) {
            wl_data_offer_accept(w->dnd_offer, w->dnd_serial, NULL);
            if (wl_proxy_get_version((struct wl_proxy *)w->dnd_offer) >= 3u) {
                wl_data_offer_set_actions(
                    w->dnd_offer,
                    WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE,
                    WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
            }
        }
        return;
    }
    if (w->dnd_offer == NULL) {
        return;
    }
    if (w->dnd_offer_has_uri_list) {
        wl_data_offer_accept(w->dnd_offer, w->dnd_serial, "text/uri-list");
        if (wl_proxy_get_version((struct wl_proxy *)w->dnd_offer) >= 3u) {
            wl_data_offer_set_actions(
                w->dnd_offer,
                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        }
    } else {
        wl_data_offer_accept(w->dnd_offer, w->dnd_serial, NULL);
    }
}

static void on_data_drop(void *data, struct wl_data_device *dd) {
    (void)dd;
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (!w->dnd_on_content) {
        if (w->dnd_offer != NULL && w->dnd_offer != w->current_offer) {
            wl_data_offer_destroy(w->dnd_offer);
        }
        w->dnd_offer = NULL;
        w->dnd_offer_has_uri_list = 0;
        return;
    }
    struct wl_data_offer *offer = w->dnd_offer;
    int has_uri = w->dnd_offer_has_uri_list;
    w->dnd_offer = NULL;
    w->dnd_offer_has_uri_list = 0;
    w->dnd_on_content = false;
    if (offer == NULL) {
        return;
    }
    if (has_uri && w->display != NULL) {
        int fds[2] = { -1, -1 };
        if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) {
            wl_data_offer_receive(offer, "text/uri-list", fds[1]);
            close(fds[1]);
            fds[1] = -1;
            wl_display_flush(w->display);

            uint8_t buf[HYD_DROP_PATH_MAX];
            size_t total = 0u;
            size_t max_read = HYD_DROP_PATH_MAX - 1u;
            int got_eof = 0;
            int had_error = 0;
            int overflow = 0;
            uint64_t deadline = hyd_now_us() + (uint64_t)HYD_DND_TIMEOUT_MS * 1000ull;
            for (;;) {
                uint64_t now = hyd_now_us();
                if (now >= deadline) {
                    break;
                }
                int timeout_ms = (int)((deadline - now) / 1000ull);
                if (timeout_ms <= 0) timeout_ms = 1;
                struct pollfd pfd = { .fd = fds[0], .events = POLLIN, .revents = 0 };
                int pr = poll(&pfd, 1, timeout_ms);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    had_error = 1;
                    break;
                }
                if (pr == 0) {
                    break;
                }
                if ((pfd.revents & POLLNVAL) != 0) {
                    had_error = 1;
                    break;
                }
                if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
                    if (total < max_read) {
                        ssize_t r = read(fds[0], buf + total, max_read - total);
                        if (r > 0) {
                            total += (size_t)r;
                        } else if (r == 0) {
                            got_eof = 1;
                            break;
                        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                            continue;
                        } else {
                            had_error = 1;
                            break;
                        }
                    } else {
                        uint8_t extra = 0u;
                        ssize_t r = read(fds[0], &extra, 1u);
                        if (r > 0) {
                            overflow = 1;
                            break;
                        } else if (r == 0) {
                            got_eof = 1;
                            break;
                        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                            continue;
                        } else {
                            had_error = 1;
                            break;
                        }
                    }
                } else if ((pfd.revents & POLLERR) != 0) {
                    had_error = 1;
                    break;
                }
            }
            close(fds[0]);
            if (got_eof && !had_error && !overflow && total > 0u &&
                hyd_drop_push(&w->drop_queue, buf, total)) {
                HydInputEvent ev = {0};
                ev.kind = HYD_EV_DROP_FILE;
                hyd_ev_push(w, &ev);
                if (wl_proxy_get_version((struct wl_proxy *)offer) >= 3u) {
                    wl_data_offer_finish(offer);
                }
            }
        }
    }
    if (offer != w->current_offer) {
        wl_data_offer_destroy(offer);
    }
    if (w->display != NULL) {
        wl_display_flush(w->display);
    }
}

static void on_data_selection(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)dd;
    HydWaylandWin *w = (HydWaylandWin *)data;
    int has_utf8 = 0;
    int has_plain = 0;
    int mime_seen = 0;
    if (offer != NULL) {
        hyd_pending_offer_remove(w, offer, &has_utf8, &has_plain, NULL, &mime_seen);
    }
    if (w->current_offer != NULL && w->current_offer != offer) {
        wl_data_offer_destroy(w->current_offer);
    }
    w->current_offer = offer;
    w->current_offer_has_utf8 = has_utf8;
    w->current_offer_has_plain = has_plain;
    w->current_offer_mime_seen = mime_seen;
    if (offer != NULL) {
        HydInputEvent ev = {0};
        ev.kind = HYD_EV_CLIPBOARD_CHANGED;
        hyd_ev_push(w, &ev);
    }
}

static const struct wl_data_device_listener g_data_dev_listener = {
    .data_offer = on_data_offer,
    .enter = on_data_enter,
    .leave = on_data_leave,
    .motion = on_data_motion,
    .drop = on_data_drop,
    .selection = on_data_selection,
};

static void on_data_source_target(void *data, struct wl_data_source *src, const char *mime_type) {
    (void)data; (void)src; (void)mime_type;
}

static void on_data_source_send(
    void *data,
    struct wl_data_source *src,
    const char *mime_type,
    int32_t fd) {
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (fd < 0) {
        return;
    }
    if (w->clipboard_source == src && w->clipboard_text != NULL && mime_type != NULL &&
        (strcmp(mime_type, "text/plain;charset=utf-8") == 0 ||
         strcmp(mime_type, "text/plain") == 0)) {
        size_t off = 0u;
        uint64_t deadline = hyd_now_us() + (uint64_t)HYD_CLIPBOARD_TIMEOUT_MS * 1000ull;
        while (off < w->clipboard_len) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            uint64_t now = hyd_now_us();
            if (now >= deadline) {
                break;
            }
            int timeout_ms = (int)((deadline - now) / 1000ull);
            if (timeout_ms <= 0) timeout_ms = 1;
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                break;
            }
            ssize_t wr = write(fd, w->clipboard_text + off, w->clipboard_len - off);
            if (wr > 0) {
                off += (size_t)wr;
            } else if (wr < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                continue;
            } else {
                break;
            }
        }
    }
    close(fd);
}

static void on_data_source_cancelled(void *data, struct wl_data_source *src) {
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (w->clipboard_source == src) {
        w->clipboard_source = NULL;
        free(w->clipboard_text);
        w->clipboard_text = NULL;
        w->clipboard_len = 0u;
    }
    wl_data_source_destroy(src);
}

static void on_data_source_dnd_drop(void *data, struct wl_data_source *src) {
    (void)data; (void)src;
}
static void on_data_source_dnd_finished(void *data, struct wl_data_source *src) {
    (void)data; (void)src;
}
static void on_data_source_action(void *data, struct wl_data_source *src, uint32_t action) {
    (void)data; (void)src; (void)action;
}

static const struct wl_data_source_listener g_data_src_listener = {
    .target = on_data_source_target,
    .send = on_data_source_send,
    .cancelled = on_data_source_cancelled,
    .dnd_drop_performed = on_data_source_dnd_drop,
    .dnd_finished = on_data_source_dnd_finished,
    .action = on_data_source_action,
};

/* Seat */
static void on_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    HydWaylandWin *w = (HydWaylandWin *)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0 && w->keyboard == NULL) {
        w->keyboard = wl_seat_get_keyboard(seat);
        if (w->keyboard != NULL) {
            wl_keyboard_add_listener(w->keyboard, &g_kbd_listener, w);
        }
    } else if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) == 0 && w->keyboard != NULL) {
        wl_keyboard_destroy(w->keyboard);
        w->keyboard = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && w->pointer == NULL) {
        w->pointer = wl_seat_get_pointer(seat);
        if (w->pointer != NULL) {
            wl_pointer_add_listener(w->pointer, &g_ptr_listener, w);
        }
    } else if ((caps & WL_SEAT_CAPABILITY_POINTER) == 0 && w->pointer != NULL) {
        if (w->locked_ptr != NULL) {
            zwp_locked_pointer_v1_destroy(w->locked_ptr);
            w->locked_ptr = NULL;
        }
        if (w->rel_ptr != NULL) {
            zwp_relative_pointer_v1_destroy(w->rel_ptr);
            w->rel_ptr = NULL;
        }
        wl_pointer_destroy(w->pointer);
        w->pointer = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_TOUCH) != 0 && w->touch == NULL) {
        w->touch = wl_seat_get_touch(seat);
        if (w->touch != NULL) {
            wl_touch_add_listener(w->touch, &g_touch_listener, w);
        }
    } else if ((caps & WL_SEAT_CAPABILITY_TOUCH) == 0 && w->touch != NULL) {
        wl_touch_destroy(w->touch);
        w->touch = NULL;
    }
}

static void on_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener g_seat_listener = {
    .capabilities = on_seat_caps,
    .name = on_seat_name,
};

/* Registry */
static uint32_t hyd_min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static void on_registry_global(
    void *data,
    struct wl_registry *reg,
    uint32_t name,
    const char *iface,
    uint32_t version) {
    HydWaylandWin *w = (HydWaylandWin *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        w->compositor = (struct wl_compositor *)wl_registry_bind(
            reg, name, &wl_compositor_interface, hyd_min_u32(version, 4u));
    } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
        w->subcompositor = (struct wl_subcompositor *)wl_registry_bind(
            reg, name, &wl_subcompositor_interface, 1u);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        w->wm_base = (struct xdg_wm_base *)wl_registry_bind(
            reg, name, &xdg_wm_base_interface, hyd_wl_select_xdg_wm_base_version(version));
        if (w->wm_base != NULL) {
            xdg_wm_base_add_listener(w->wm_base, &g_wm_base_listener, w);
        }
    } else if (strcmp(iface, g_zxdg_decor_mgr_iface.name) == 0) {
        w->xdg_decor_mgr = (struct zxdg_decoration_manager_v1 *)wl_registry_bind(
            reg, name, &g_zxdg_decor_mgr_iface, 1u);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
            if (w->outputs[i].output == NULL) {
                uint32_t ver = hyd_min_u32(version, 2u);
                struct wl_output *o = (struct wl_output *)wl_registry_bind(
                    reg, name, &wl_output_interface, ver);
                if (o != NULL) {
                    w->outputs[i].name = name;
                    w->outputs[i].output = o;
                    w->outputs[i].scale = 1;
                    wl_output_add_listener(o, &g_wl_output_listener, w);
                }
                break;
            }
        }
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        w->seat = (struct wl_seat *)wl_registry_bind(
            reg, name, &wl_seat_interface, hyd_min_u32(version, 8u));
        if (w->seat != NULL) {
            wl_seat_add_listener(w->seat, &g_seat_listener, w);
        }
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        w->shm = (struct wl_shm *)wl_registry_bind(
            reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        w->viewporter = (struct wp_viewporter *)wl_registry_bind(
            reg, name, &wp_viewporter_interface, 1u);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        w->frac_scale_mgr = (struct wp_fractional_scale_manager_v1 *)wl_registry_bind(
            reg, name, &wp_fractional_scale_manager_v1_interface, 1u);
    } else if (strcmp(iface, zwp_relative_pointer_manager_v1_interface.name) == 0) {
        w->rel_ptr_mgr = (struct zwp_relative_pointer_manager_v1 *)wl_registry_bind(
            reg, name, &zwp_relative_pointer_manager_v1_interface, 1u);
    } else if (strcmp(iface, zwp_pointer_constraints_v1_interface.name) == 0) {
        w->ptr_constraints = (struct zwp_pointer_constraints_v1 *)wl_registry_bind(
            reg, name, &zwp_pointer_constraints_v1_interface, 1u);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        w->data_dev_mgr = (struct wl_data_device_manager *)wl_registry_bind(
            reg, name, &wl_data_device_manager_interface, hyd_min_u32(version, 3u));
    } else if (strcmp(iface, xdg_activation_v1_interface.name) == 0) {
        w->xdg_activation = (struct xdg_activation_v1 *)wl_registry_bind(
            reg, name, &xdg_activation_v1_interface, 1u);
    }
}

static void on_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    HydWaylandWin *w = (HydWaylandWin *)data;
    for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
        if (w->outputs[i].output != NULL && w->outputs[i].name == name) {
            struct wl_output *o = w->outputs[i].output;
            for (uint32_t j = 0; j < HYD_MAX_OUTPUTS; j++) {
                if (w->surface_outputs[j] == o) {
                    w->surface_outputs[j] = NULL;
                }
            }
            if (wl_output_get_version(o) >= 3u) {
                wl_output_release(o);
            } else {
                wl_output_destroy(o);
            }
            w->outputs[i].name = 0u;
            w->outputs[i].output = NULL;
            w->outputs[i].scale = 1;
            hyd_csd_recompute_output_scale(w);
            return;
        }
    }
}

static const struct wl_registry_listener g_registry_listener = {
    .global = on_registry_global,
    .global_remove = on_registry_remove,
};

/* --- wl_shm fallback buffers --- */

static void on_shm_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    HydShmBuf *sb = (HydShmBuf *)data;
    sb->busy = 0;
}

static const struct wl_buffer_listener g_shm_buf_listener = {
    .release = on_shm_release,
};

static void hyd_shm_destroy_buf(HydShmBuf *sb) {
    if (sb->buffer != NULL) {
        wl_buffer_destroy(sb->buffer);
        sb->buffer = NULL;
    }
    if (sb->pool != NULL) {
        wl_shm_pool_destroy(sb->pool);
        sb->pool = NULL;
    }
    if (sb->map != NULL && sb->size > 0) {
        munmap(sb->map, sb->size);
        sb->map = NULL;
    }
    if (sb->fd >= 0) {
        close(sb->fd);
        sb->fd = -1;
    }
    sb->size = 0;
    sb->width = 0;
    sb->height = 0;
    sb->stride = 0;
    sb->busy = 0;
}

static int hyd_shm_ensure_buf_fmt(
    HydWaylandWin *w,
    HydShmBuf *sb,
    uint32_t width,
    uint32_t height,
    uint32_t format) {
    if (w->shm == NULL || width == 0u || height == 0u ||
        width > HYD_MAX_DIM || height > HYD_MAX_DIM) {
        return -1;
    }
    if (sb->buffer != NULL && sb->width == width && sb->height == height) {
        return 0;
    }
    hyd_shm_destroy_buf(sb);

    if ((uint64_t)width * 4ull > (uint64_t)INT32_MAX) {
        return -1;
    }
    uint32_t stride = width * 4u;
    uint64_t size64 = (uint64_t)stride * (uint64_t)height;
    if (size64 == 0ull || size64 > (uint64_t)INT32_MAX) {
        return -1;
    }
    size_t size = (size_t)size64;
    int fd = memfd_create("hydraulics-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(w->shm, fd, (int32_t)size);
    if (pool == NULL) {
        munmap(map, size);
        close(fd);
        return -1;
    }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, (int32_t)width, (int32_t)height, (int32_t)stride, format);
    if (buf == NULL) {
        wl_shm_pool_destroy(pool);
        munmap(map, size);
        close(fd);
        return -1;
    }
    wl_buffer_add_listener(buf, &g_shm_buf_listener, sb);
    sb->fd = fd;
    sb->size = size;
    sb->width = width;
    sb->height = height;
    sb->stride = stride;
    sb->map = (uint8_t *)map;
    sb->pool = pool;
    sb->buffer = buf;
    sb->busy = 0;
    return 0;
}

static int hyd_shm_ensure_buf(HydWaylandWin *w, HydShmBuf *sb, uint32_t width, uint32_t height) {
    return hyd_shm_ensure_buf_fmt(w, sb, width, height, WL_SHM_FORMAT_XRGB8888);
}

/* --- Native Wayland CSD subsurface management --- */

static void hyd_wl_damage_full(struct wl_surface *s, int32_t buf_w, int32_t buf_h) {
    if (wl_surface_get_version(s) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION) {
        wl_surface_damage_buffer(s, 0, 0, buf_w, buf_h);
    } else {
        wl_surface_damage(s, 0, 0, buf_w, buf_h);
    }
}

static int hyd_csd_part_for_surface(const HydWaylandWin *w, const struct wl_surface *surface) {
    if (w == NULL || surface == NULL || !w->csd.created) {
        return -1;
    }
    for (int i = 0; i < HYD_CSD_PART_COUNT; i++) {
        if (w->csd.parts[i].surface == surface) {
            return i;
        }
    }
    return -1;
}

static void hyd_csd_set_title_buf(HydWaylandWin *w, const char *title) {
    const char *src = (title != NULL && title[0] != '\0') ? title : "hydraulics";
    size_t n = hyd_utf8_safe_prefix_len(src, HYD_CSD_TITLE_MAX - 1u);
    if (n > 0u) {
        memcpy(w->csd.title, src, n);
    }
    w->csd.title[n] = '\0';
}

static void hyd_csd_recompute_output_scale(HydWaylandWin *w) {
    int32_t best = 0;
    for (uint32_t j = 0; j < HYD_MAX_OUTPUTS; j++) {
        struct wl_output *so = w->surface_outputs[j];
        if (so == NULL) continue;
        for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
            if (w->outputs[i].output == so && w->outputs[i].scale > best) {
                best = w->outputs[i].scale;
            }
        }
    }
    if (best <= 0) {
        for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
            if (w->outputs[i].output != NULL && w->outputs[i].scale > best) {
                best = w->outputs[i].scale;
            }
        }
    }
    if (best < 1) best = 1;
    if (best > 3) best = 3;
    int32_t old_csd_scale = hyd_csd_compute_scale(
        w->has_frac_scale, w->scale_120, w->output_scale);
    w->output_scale = best;
    int32_t new_csd_scale = hyd_csd_compute_scale(
        w->has_frac_scale, w->scale_120, w->output_scale);
    if (w->mapped && w->decor_mode == HYD_DECOR_CSD_NATIVE &&
        !w->has_frac_scale && new_csd_scale != old_csd_scale) {
        hyd_csd_sync(w);
    }
}

static int hyd_csd_update_geometry(HydWaylandWin *w) {
    if (w->xdg_surface == NULL || w->width == 0u || w->height == 0u) {
        return 0;
    }
    int32_t cw = (int32_t)((w->width > HYD_MAX_DIM) ? HYD_MAX_DIM : w->width);
    int32_t ch = (int32_t)((w->height > HYD_MAX_DIM) ? HYD_MAX_DIM : w->height);
    int32_t gx = 0;
    int32_t gy = 0;
    int32_t gw = cw;
    int32_t gh = ch;
    if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
        if (!w->csd.fullscreen) {
            gy = -HYD_CSD_TITLE_H;
            gh = ch + HYD_CSD_TITLE_H;
        }
    } else if (!w->geom_valid) {
        return 0;
    }
    if (w->geom_valid &&
        w->geom_x == gx && w->geom_y == gy &&
        w->geom_w == gw && w->geom_h == gh) {
        return 0;
    }
    xdg_surface_set_window_geometry(w->xdg_surface, gx, gy, gw, gh);
    w->geom_valid = 1;
    w->geom_x = gx;
    w->geom_y = gy;
    w->geom_w = gw;
    w->geom_h = gh;
    return 1;
}

static void hyd_csd_destroy_subsurfaces(HydWaylandWin *w) {
    for (int i = 0; i < HYD_CSD_PART_COUNT; i++) {
        HydCsdPart *p = &w->csd.parts[i];
        hyd_shm_destroy_buf(&p->bufs[0]);
        hyd_shm_destroy_buf(&p->bufs[1]);
        if (p->subsurface != NULL) {
            wl_subsurface_destroy(p->subsurface);
            p->subsurface = NULL;
        }
        if (p->surface != NULL) {
            wl_surface_destroy(p->surface);
            p->surface = NULL;
        }
        p->buf_idx = 0u;
        p->visible = 0;
        p->dirty = 0;
        p->pos_x = 0;
        p->pos_y = 0;
        p->last_lw = 0u;
        p->last_lh = 0u;
        p->last_scale = 0;
    }
    w->csd.created = 0;
    w->csd.any_dirty = 0;
    w->csd.hovered_btn = HYD_CSD_BTN_NONE;
    w->csd.pressed_btn = HYD_CSD_BTN_NONE;
    w->csd.tb_last_w = 0u;
    w->csd.tb_last_scale = 0;
    w->csd.tb_last_title[0] = '\0';
}

static int hyd_csd_create_subsurfaces(HydWaylandWin *w) {
    if (w->csd.created) {
        return 1;
    }
    if (w->compositor == NULL || w->subcompositor == NULL ||
        w->shm == NULL || w->surface == NULL) {
        return 0;
    }
    for (int i = 0; i < HYD_CSD_PART_COUNT; i++) {
        HydCsdPart *p = &w->csd.parts[i];
        p->bufs[0].fd = -1;
        p->bufs[1].fd = -1;
        p->surface = wl_compositor_create_surface(w->compositor);
        if (p->surface == NULL) {
            hyd_csd_destroy_subsurfaces(w);
            return 0;
        }
        p->subsurface = wl_subcompositor_get_subsurface(
            w->subcompositor, p->surface, w->surface);
        if (p->subsurface == NULL) {
            hyd_csd_destroy_subsurfaces(w);
            return 0;
        }
        wl_subsurface_set_desync(p->subsurface);
    }
    w->csd.created = 1;
    return 1;
}

static int hyd_wl_apply_decor_mode(HydWaylandWin *w) {
    if (!w->pending_decor_changed) {
        return 0;
    }
    int next_ssd = w->pending_decor_mode;
    w->pending_decor_changed = 0;
    w->ssd_server_mode = next_ssd;

    if (w->borderless || w->decor_mode == HYD_DECOR_LIBDECOR) {
        return 0;
    }

    int target_mode = HYD_DECOR_NONE;
    if (next_ssd) {
        target_mode = HYD_DECOR_SSD;
    } else if (w->subcompositor != NULL && w->shm != NULL) {
        target_mode = HYD_DECOR_CSD_NATIVE;
    }

    if (w->decor_mode == target_mode) {
        return 0;
    }

    if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
        hyd_csd_destroy_subsurfaces(w);
    }

    w->decor_mode = target_mode;
    if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
        if (w->mapped && !hyd_csd_create_subsurfaces(w)) {
            w->decor_mode = HYD_DECOR_NONE;
            if (w->xdg_toplevel != NULL) {
                xdg_toplevel_set_min_size(w->xdg_toplevel, 0, 0);
            }
            return 1;
        }
        if (w->xdg_toplevel != NULL) {
            xdg_toplevel_set_min_size(
                w->xdg_toplevel,
                HYD_CSD_MIN_CONTENT_W,
                HYD_CSD_MIN_CONTENT_H + HYD_CSD_TITLE_H);
        }
    } else if (w->xdg_toplevel != NULL) {
        xdg_toplevel_set_min_size(w->xdg_toplevel, 0, 0);
    }
    return 1;
}

static int hyd_csd_hide_part(HydCsdPart *p, int *out_pos_changed) {
    if (!p->visible) {
        return 0;
    }
    wl_surface_attach(p->surface, NULL, 0, 0);
    wl_surface_commit(p->surface);
    p->visible = 0;
    p->dirty = 0;
    if (out_pos_changed != NULL) {
        *out_pos_changed = 1;
    }
    return 1;
}

static int hyd_csd_commit_part(
    HydWaylandWin *w,
    int part_id,
    int32_t pos_x,
    int32_t pos_y,
    uint32_t logical_w,
    uint32_t logical_h,
    int32_t eff_scale,
    int need_redraw,
    int *out_pos_changed) {
    HydCsdPart *p = &w->csd.parts[part_id];
    int moved = 0;
    if (!p->visible || p->pos_x != pos_x || p->pos_y != pos_y) {
        wl_subsurface_set_position(p->subsurface, pos_x, pos_y);
        p->pos_x = pos_x;
        p->pos_y = pos_y;
        moved = 1;
        if (out_pos_changed != NULL) {
            *out_pos_changed = 1;
        }
    }
    if (!need_redraw) {
        return moved;
    }

    uint32_t bw = logical_w * (uint32_t)eff_scale;
    uint32_t bh = logical_h * (uint32_t)eff_scale;
    if (bw == 0u || bh == 0u || bw > HYD_CSD_MAX_BUF_W || bh > HYD_CSD_MAX_BUF_W) {
        return moved;
    }

    uint32_t idx = p->buf_idx & 1u;
    uint32_t alt = 1u - idx;
    int slot = -1;
    if (p->bufs[idx].buffer != NULL && !p->bufs[idx].busy &&
        p->bufs[idx].width == bw && p->bufs[idx].height == bh) {
        slot = (int)idx;
    } else if (p->bufs[alt].buffer != NULL && !p->bufs[alt].busy &&
               p->bufs[alt].width == bw && p->bufs[alt].height == bh) {
        slot = (int)alt;
    } else if (!p->bufs[idx].busy) {
        slot = (int)idx;
    } else if (!p->bufs[alt].busy) {
        slot = (int)alt;
    } else {
        p->dirty = 1;
        return moved;
    }

    HydShmBuf *sb = &p->bufs[slot];
    if (hyd_shm_ensure_buf_fmt(w, sb, bw, bh, WL_SHM_FORMAT_ARGB8888) < 0) {
        p->dirty = 1;
        return moved;
    }

    if (part_id == HYD_CSD_TOP) {
        hyd_csd_render_titlebar(
            sb->map, bw, bh, sb->stride,
            (int32_t)logical_w, eff_scale,
            w->csd.activated, w->csd.maximized,
            w->csd.hovered_btn, w->csd.pressed_btn,
            w->csd.title);
    } else {
        hyd_csd_render_border(part_id, sb->map, bw, bh, sb->stride, eff_scale);
    }

    if (wl_surface_get_version(p->surface) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) {
        wl_surface_set_buffer_scale(p->surface, eff_scale);
    }
    if (part_id == HYD_CSD_TOP &&
        (!p->visible || p->last_lw != logical_w || p->last_lh != logical_h)) {
        struct wl_region *reg = wl_compositor_create_region(w->compositor);
        if (reg != NULL) {
            wl_region_add(reg, 0, 0, (int32_t)logical_w, (int32_t)logical_h);
            wl_surface_set_opaque_region(p->surface, reg);
            wl_region_destroy(reg);
        }
    }

    sb->busy = 1;
    wl_surface_attach(p->surface, sb->buffer, 0, 0);
    hyd_wl_damage_full(p->surface, (int32_t)bw, (int32_t)bh);
    wl_surface_commit(p->surface);

    HydShmBuf *other = &p->bufs[1 - slot];
    if (other->buffer != NULL && (other->width != bw || other->height != bh)) {
        /* Safe per Wayland spec: memfd storage of `other` is never reused after destroy. */
        hyd_shm_destroy_buf(other);
    }

    p->buf_idx = (uint32_t)slot;
    p->visible = 1;
    p->dirty = 0;
    p->last_lw = logical_w;
    p->last_lh = logical_h;
    p->last_scale = eff_scale;
    return 1;
}

static int hyd_csd_sync_ex(HydWaylandWin *w, int commit_parent) {
    if (w->decor_mode != HYD_DECOR_CSD_NATIVE || !w->csd.created || w->display == NULL) {
        return 0;
    }
    int did_work = 0;
    int pos_changed = 0;
    if (w->csd.fullscreen) {
        for (int i = 0; i < HYD_CSD_PART_COUNT; i++) {
            did_work |= hyd_csd_hide_part(&w->csd.parts[i], &pos_changed);
        }
        w->csd.any_dirty = 0;
        if (commit_parent && pos_changed && w->mapped && w->surface != NULL) {
            wl_surface_commit(w->surface);
        }
        if (did_work) {
            wl_display_flush(w->display);
        }
        return pos_changed;
    }

    uint32_t cw = (w->width > HYD_CSD_MAX_DIM) ? HYD_CSD_MAX_DIM : w->width;
    uint32_t ch = (w->height > HYD_CSD_MAX_DIM) ? HYD_CSD_MAX_DIM : w->height;
    if (cw == 0u || ch == 0u) {
        return 0;
    }

    int32_t base_scale = hyd_csd_compute_scale(
        w->has_frac_scale, w->scale_120, w->output_scale);

    /* Top titlebar */
    {
        HydCsdPart *tp = &w->csd.parts[HYD_CSD_TOP];
        int32_t max_s = (wl_surface_get_version(tp->surface) >=
                         WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) ? 3 : 1;
        int32_t ts = hyd_csd_effective_scale(cw, (uint32_t)HYD_CSD_TITLE_H, base_scale, max_s);
        int tb_dirty = (
            !tp->visible || tp->dirty ||
            w->csd.tb_last_w != cw ||
            w->csd.tb_last_scale != ts ||
            w->csd.tb_last_activated != w->csd.activated ||
            w->csd.tb_last_maximized != w->csd.maximized ||
            w->csd.tb_last_hovered != w->csd.hovered_btn ||
            w->csd.tb_last_pressed != w->csd.pressed_btn ||
            strcmp(w->csd.title, w->csd.tb_last_title) != 0);
        int rc = hyd_csd_commit_part(
            w, HYD_CSD_TOP, 0, -HYD_CSD_TITLE_H,
            cw, (uint32_t)HYD_CSD_TITLE_H, ts, tb_dirty, &pos_changed);
        did_work |= rc;
        if (tb_dirty && !tp->dirty) {
            w->csd.tb_last_w = cw;
            w->csd.tb_last_scale = ts;
            w->csd.tb_last_activated = w->csd.activated;
            w->csd.tb_last_maximized = w->csd.maximized;
            w->csd.tb_last_hovered = w->csd.hovered_btn;
            w->csd.tb_last_pressed = w->csd.pressed_btn;
            size_t tlen = strlen(w->csd.title);
            if (tlen >= HYD_CSD_TITLE_MAX) tlen = HYD_CSD_TITLE_MAX - 1u;
            memcpy(w->csd.tb_last_title, w->csd.title, tlen + 1u);
        }
    }

    /* Left / Right / Bottom thin resize strips (hidden when maximized). */
    if (w->csd.maximized) {
        did_work |= hyd_csd_hide_part(&w->csd.parts[HYD_CSD_LEFT], &pos_changed);
        did_work |= hyd_csd_hide_part(&w->csd.parts[HYD_CSD_RIGHT], &pos_changed);
        did_work |= hyd_csd_hide_part(&w->csd.parts[HYD_CSD_BOTTOM], &pos_changed);
    } else {
        uint32_t strip_h = (uint32_t)HYD_CSD_TITLE_H + ch + (uint32_t)HYD_CSD_BORDER;
        if (strip_h > HYD_CSD_MAX_BUF_W) strip_h = HYD_CSD_MAX_BUF_W;
        struct {
            int id;
            int32_t px;
            int32_t py;
            uint32_t lw;
            uint32_t lh;
        } specs[3] = {
            { HYD_CSD_LEFT,   -HYD_CSD_BORDER, -HYD_CSD_TITLE_H, (uint32_t)HYD_CSD_BORDER, strip_h },
            { HYD_CSD_RIGHT,  (int32_t)cw,     -HYD_CSD_TITLE_H, (uint32_t)HYD_CSD_BORDER, strip_h },
            { HYD_CSD_BOTTOM, 0,               (int32_t)ch,      cw,                       (uint32_t)HYD_CSD_BORDER },
        };
        for (int i = 0; i < 3; i++) {
            HydCsdPart *bp = &w->csd.parts[specs[i].id];
            int32_t max_s = (wl_surface_get_version(bp->surface) >=
                             WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) ? 3 : 1;
            int32_t bs = hyd_csd_effective_scale(specs[i].lw, specs[i].lh, base_scale, max_s);
            int dirty = (!bp->visible || bp->dirty ||
                         bp->last_lw != specs[i].lw ||
                         bp->last_lh != specs[i].lh ||
                         bp->last_scale != bs);
            did_work |= hyd_csd_commit_part(
                w, specs[i].id, specs[i].px, specs[i].py,
                specs[i].lw, specs[i].lh, bs, dirty, &pos_changed);
        }
    }

    w->csd.any_dirty = 0;
    for (int i = 0; i < HYD_CSD_PART_COUNT; i++) {
        if (w->csd.parts[i].dirty) {
            w->csd.any_dirty = 1;
            break;
        }
    }
    if (commit_parent && pos_changed && w->mapped && w->surface != NULL) {
        wl_surface_commit(w->surface);
    }
    if (did_work) {
        wl_display_flush(w->display);
    }
    return pos_changed;
}

static void hyd_csd_sync(HydWaylandWin *w) {
    (void)hyd_csd_sync_ex(w, 1);
}

static int hyd_csd_btn_from_hit(int hit) {
    if (hit == HYD_CSD_HIT_MIN) return HYD_CSD_BTN_MIN;
    if (hit == HYD_CSD_HIT_MAX) return HYD_CSD_BTN_MAX;
    if (hit == HYD_CSD_HIT_CLOSE) return HYD_CSD_BTN_CLOSE;
    return HYD_CSD_BTN_NONE;
}

static void hyd_csd_update_hover(HydWaylandWin *w) {
    int hit = hyd_csd_hit_titlebar(
        (int32_t)w->width, w->csd.ptr_x, w->csd.ptr_y, w->csd.maximized, NULL);
    int btn = hyd_csd_btn_from_hit(hit);
    if (btn != w->csd.hovered_btn) {
        w->csd.hovered_btn = btn;
        hyd_csd_sync(w);
    }
}

static void hyd_csd_toggle_maximize(HydWaylandWin *w) {
    if (w->xdg_toplevel == NULL) return;
    if (w->csd.maximized) {
        xdg_toplevel_unset_maximized(w->xdg_toplevel);
    } else {
        xdg_toplevel_set_maximized(w->xdg_toplevel);
    }
    if (w->display != NULL) {
        wl_display_flush(w->display);
    }
}

static void hyd_csd_handle_ptr_button(
    HydWaylandWin *w,
    int part,
    uint32_t serial,
    uint32_t button,
    uint32_t state) {
    if (button != BTN_LEFT) {
        return;
    }
    int pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
    if (part == HYD_CSD_LEFT || part == HYD_CSD_RIGHT || part == HYD_CSD_BOTTOM) {
        if (pressed) {
            w->csd.last_drag_click_us = 0ull;
            uint32_t edge = hyd_csd_hit_border(
                part, w->width, w->height, w->csd.ptr_x, w->csd.ptr_y, w->csd.maximized);
            if (edge != XDG_TOPLEVEL_RESIZE_EDGE_NONE &&
                w->xdg_toplevel != NULL && w->seat != NULL) {
                xdg_toplevel_resize(w->xdg_toplevel, w->seat, serial, edge);
                if (w->display != NULL) {
                    wl_display_flush(w->display);
                }
            }
        }
        return;
    }

    /* Titlebar */
    uint32_t edge = XDG_TOPLEVEL_RESIZE_EDGE_NONE;
    int hit = hyd_csd_hit_titlebar(
        (int32_t)w->width, w->csd.ptr_x, w->csd.ptr_y, w->csd.maximized, &edge);
    int btn = hyd_csd_btn_from_hit(hit);
    if (pressed) {
        if (hit == HYD_CSD_HIT_RESIZE) {
            w->csd.last_drag_click_us = 0ull;
            w->csd.pressed_btn = HYD_CSD_BTN_NONE;
            if (edge != XDG_TOPLEVEL_RESIZE_EDGE_NONE &&
                w->xdg_toplevel != NULL && w->seat != NULL) {
                xdg_toplevel_resize(w->xdg_toplevel, w->seat, serial, edge);
                if (w->display != NULL) {
                    wl_display_flush(w->display);
                }
            }
            return;
        }
        if (btn != HYD_CSD_BTN_NONE) {
            w->csd.last_drag_click_us = 0ull;
            w->csd.hovered_btn = btn;
            w->csd.pressed_btn = btn;
            hyd_csd_sync(w);
            return;
        }
        if (hit == HYD_CSD_HIT_DRAG) {
            w->csd.pressed_btn = HYD_CSD_BTN_NONE;
            uint64_t now = hyd_now_us();
            if (w->csd.last_drag_click_us != 0ull &&
                now >= w->csd.last_drag_click_us &&
                (now - w->csd.last_drag_click_us) <= HYD_CSD_DBLCLICK_US) {
                w->csd.last_drag_click_us = 0ull;
                hyd_csd_toggle_maximize(w);
            } else {
                w->csd.last_drag_click_us = now;
                if (w->xdg_toplevel != NULL && w->seat != NULL) {
                    xdg_toplevel_move(w->xdg_toplevel, w->seat, serial);
                    if (w->display != NULL) {
                        wl_display_flush(w->display);
                    }
                }
            }
        }
    } else {
        int prev_pressed = w->csd.pressed_btn;
        w->csd.pressed_btn = HYD_CSD_BTN_NONE;
        w->csd.hovered_btn = btn;
        if (prev_pressed != HYD_CSD_BTN_NONE && btn == prev_pressed) {
            if (prev_pressed == HYD_CSD_BTN_CLOSE) {
                w->should_close = 1;
                HydInputEvent ev = {0};
                ev.kind = HYD_EV_QUIT;
                hyd_ev_push(w, &ev);
            } else if (prev_pressed == HYD_CSD_BTN_MAX) {
                hyd_csd_toggle_maximize(w);
            } else if (prev_pressed == HYD_CSD_BTN_MIN && w->xdg_toplevel != NULL) {
                xdg_toplevel_set_minimized(w->xdg_toplevel);
                if (w->display != NULL) {
                    wl_display_flush(w->display);
                }
            }
        }
        hyd_csd_sync(w);
    }
}

/* --- Vulkan Wayland Swapchain helpers --- */

static void hyd_vk_destroy_upload_img(HydWaylandWin *w, uint32_t slot) {
    if (w->vk_dev == VK_NULL_HANDLE || slot >= HYD_VK_MAX_FRAMES) return;
    if (w->vk_upload_img[slot] != VK_NULL_HANDLE && w->vk_dp.destroy_image != NULL) {
        w->vk_dp.destroy_image(w->vk_dev, w->vk_upload_img[slot], NULL);
        w->vk_upload_img[slot] = VK_NULL_HANDLE;
    }
    if (w->vk_upload_mem[slot] != VK_NULL_HANDLE && w->vk_dp.free_memory != NULL) {
        w->vk_dp.free_memory(w->vk_dev, w->vk_upload_mem[slot], NULL);
        w->vk_upload_mem[slot] = VK_NULL_HANDLE;
    }
    w->vk_upload_w[slot] = 0;
    w->vk_upload_h[slot] = 0;
}

static void hyd_vk_destroy_staging(HydWaylandWin *w, uint32_t slot) {
    if (w->vk_dev == VK_NULL_HANDLE || slot >= HYD_VK_MAX_FRAMES) return;
    if (w->vk_staging_map[slot] != NULL && w->vk_staging_mem[slot] != VK_NULL_HANDLE &&
        w->vk_dp.unmap_memory != NULL) {
        w->vk_dp.unmap_memory(w->vk_dev, w->vk_staging_mem[slot]);
        w->vk_staging_map[slot] = NULL;
    }
    if (w->vk_staging_buf[slot] != VK_NULL_HANDLE && w->vk_dp.destroy_buffer != NULL) {
        w->vk_dp.destroy_buffer(w->vk_dev, w->vk_staging_buf[slot], NULL);
        w->vk_staging_buf[slot] = VK_NULL_HANDLE;
    }
    if (w->vk_staging_mem[slot] != VK_NULL_HANDLE && w->vk_dp.free_memory != NULL) {
        w->vk_dp.free_memory(w->vk_dev, w->vk_staging_mem[slot], NULL);
        w->vk_staging_mem[slot] = VK_NULL_HANDLE;
    }
    w->vk_staging_cap[slot] = 0;
}

static void hyd_vk_destroy_nv12_slot(HydWaylandWin *w, uint32_t slot) {
    if (w->vk_dev == VK_NULL_HANDLE || slot >= HYD_VK_MAX_FRAMES) return;
    if (w->vk_nv12_y_view[slot] != VK_NULL_HANDLE && w->vk_dp.destroy_image_view != NULL) {
        w->vk_dp.destroy_image_view(w->vk_dev, w->vk_nv12_y_view[slot], NULL);
        w->vk_nv12_y_view[slot] = VK_NULL_HANDLE;
    }
    if (w->vk_nv12_uv_view[slot] != VK_NULL_HANDLE && w->vk_dp.destroy_image_view != NULL) {
        w->vk_dp.destroy_image_view(w->vk_dev, w->vk_nv12_uv_view[slot], NULL);
        w->vk_nv12_uv_view[slot] = VK_NULL_HANDLE;
    }
    if (w->vk_nv12_img[slot] != VK_NULL_HANDLE && w->vk_dp.destroy_image != NULL) {
        w->vk_dp.destroy_image(w->vk_dev, w->vk_nv12_img[slot], NULL);
        w->vk_nv12_img[slot] = VK_NULL_HANDLE;
    }
    if (w->vk_nv12_mem[slot] != VK_NULL_HANDLE && w->vk_dp.free_memory != NULL) {
        w->vk_dp.free_memory(w->vk_dev, w->vk_nv12_mem[slot], NULL);
        w->vk_nv12_mem[slot] = VK_NULL_HANDLE;
    }
    w->vk_nv12_w[slot] = 0;
    w->vk_nv12_h[slot] = 0;
}

static void hyd_vk_destroy_nv12_pipeline(HydWaylandWin *w) {
    if (w->vk_dev == VK_NULL_HANDLE) return;
    if (w->vk_nv12_pipe != VK_NULL_HANDLE && w->vk_dp.destroy_pipeline != NULL) {
        w->vk_dp.destroy_pipeline(w->vk_dev, w->vk_nv12_pipe, NULL);
        w->vk_nv12_pipe = VK_NULL_HANDLE;
    }
    if (w->vk_nv12_pl != VK_NULL_HANDLE && w->vk_dp.destroy_pipeline_layout != NULL) {
        w->vk_dp.destroy_pipeline_layout(w->vk_dev, w->vk_nv12_pl, NULL);
        w->vk_nv12_pl = VK_NULL_HANDLE;
    }
    if (w->vk_nv12_dp != VK_NULL_HANDLE && w->vk_dp.destroy_desc_pool != NULL) {
        w->vk_dp.destroy_desc_pool(w->vk_dev, w->vk_nv12_dp, NULL);
        w->vk_nv12_dp = VK_NULL_HANDLE;
    }
    if (w->vk_nv12_dsl != VK_NULL_HANDLE && w->vk_dp.destroy_desc_set_layout != NULL) {
        w->vk_dp.destroy_desc_set_layout(w->vk_dev, w->vk_nv12_dsl, NULL);
        w->vk_nv12_dsl = VK_NULL_HANDLE;
    }
    if (w->vk_nv12_sampler != VK_NULL_HANDLE && w->vk_dp.destroy_sampler != NULL) {
        w->vk_dp.destroy_sampler(w->vk_dev, w->vk_nv12_sampler, NULL);
        w->vk_nv12_sampler = VK_NULL_HANDLE;
    }
    if (w->vk_rp != VK_NULL_HANDLE && w->vk_dp.destroy_render_pass != NULL) {
        w->vk_dp.destroy_render_pass(w->vk_dev, w->vk_rp, NULL);
        w->vk_rp = VK_NULL_HANDLE;
    }
    w->vk_rp_format = VK_FORMAT_UNDEFINED;
    for (uint32_t i = 0; i < HYD_VK_MAX_FRAMES; i++) {
        w->vk_nv12_ds[i] = VK_NULL_HANDLE;
    }
    w->vk_nv12_ready = 0;
}

static void hyd_vk_destroy_swapchain(HydWaylandWin *w) {
    if (w->vk_dev == VK_NULL_HANDLE) return;
    for (uint32_t i = 0; i < w->vk_sc_count; i++) {
        if (w->vk_sc_fbs[i] != VK_NULL_HANDLE && w->vk_dp.destroy_framebuffer != NULL) {
            w->vk_dp.destroy_framebuffer(w->vk_dev, w->vk_sc_fbs[i], NULL);
            w->vk_sc_fbs[i] = VK_NULL_HANDLE;
        }
        if (w->vk_sc_views[i] != VK_NULL_HANDLE && w->vk_dp.destroy_image_view != NULL) {
            w->vk_dp.destroy_image_view(w->vk_dev, w->vk_sc_views[i], NULL);
            w->vk_sc_views[i] = VK_NULL_HANDLE;
        }
        if (w->vk_render_done[i] != VK_NULL_HANDLE && w->vk_dp.destroy_semaphore != NULL) {
            w->vk_dp.destroy_semaphore(w->vk_dev, w->vk_render_done[i], NULL);
            w->vk_render_done[i] = VK_NULL_HANDLE;
        }
    }
    w->vk_sc_count = 0;
    if (w->vk_swapchain != VK_NULL_HANDLE && w->vk_dp.destroy_swapchain != NULL) {
        w->vk_dp.destroy_swapchain(w->vk_dev, w->vk_swapchain, NULL);
        w->vk_swapchain = VK_NULL_HANDLE;
    }
}

static VkResult hyd_vk_device_wait_idle(HydWaylandWin *w) {
    if (w->vk_dev == VK_NULL_HANDLE || w->vk_dp.device_wait_idle == NULL) {
        return VK_SUCCESS;
    }
    VkResult rc = VK_SUCCESS;
    if (w->vk_uses_shared) {
        pthread_mutex_lock(&g_vk_shared.gfx_q_mu);
        int lock_video = (g_vk_shared.video_family != UINT32_MAX &&
                          g_vk_shared.video_family != g_vk_shared.gfx_family);
        if (lock_video) {
            pthread_mutex_lock(&g_vk_shared.video_q_mu);
        }
        rc = w->vk_dp.device_wait_idle(w->vk_dev);
        if (lock_video) {
            pthread_mutex_unlock(&g_vk_shared.video_q_mu);
        }
        pthread_mutex_unlock(&g_vk_shared.gfx_q_mu);
    } else {
        rc = w->vk_dp.device_wait_idle(w->vk_dev);
    }
    return rc;
}

static void hyd_vk_reset_fence_signaled(HydWaylandWin *w, uint32_t slot) {
    if (w->vk_dev == VK_NULL_HANDLE || slot >= HYD_VK_MAX_FRAMES) {
        return;
    }
    if (w->vk_fences[slot] != VK_NULL_HANDLE && w->vk_dp.destroy_fence != NULL) {
        w->vk_dp.destroy_fence(w->vk_dev, w->vk_fences[slot], NULL);
        w->vk_fences[slot] = VK_NULL_HANDLE;
    }
    VkFenceCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (w->vk_dp.create_fence(w->vk_dev, &fci, NULL, &w->vk_fences[slot]) != VK_SUCCESS) {
        w->vk_need_recreate = 1;
    }
}

static void hyd_vk_write_nv12_desc(HydWaylandWin *w, uint32_t slot) {
    if (w->vk_dev == VK_NULL_HANDLE || slot >= HYD_VK_MAX_FRAMES ||
        w->vk_nv12_ds[slot] == VK_NULL_HANDLE ||
        w->vk_nv12_y_view[slot] == VK_NULL_HANDLE ||
        w->vk_nv12_uv_view[slot] == VK_NULL_HANDLE ||
        w->vk_dp.update_desc_sets == NULL) {
        return;
    }
    VkDescriptorImageInfo di_y = {
        .imageView = w->vk_nv12_y_view[slot],
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkDescriptorImageInfo di_uv = {
        .imageView = w->vk_nv12_uv_view[slot],
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet writes[2];
    memset(writes, 0, sizeof(writes));
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = w->vk_nv12_ds[slot];
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[0].pImageInfo = &di_y;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = w->vk_nv12_ds[slot];
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[1].pImageInfo = &di_uv;
    w->vk_dp.update_desc_sets(w->vk_dev, 2, writes, 0, NULL);
}

#define HYD_VK_PIPE_CACHE_MIN_BYTES 16u
#define HYD_VK_PIPE_CACHE_MAX_BYTES (16u * 1024u * 1024u)
#define HYD_VK_PIPE_CACHE_FILE_NAME "vk-pipeline.cache"

static _Atomic uint32_t g_pipe_cache_tmp_seq = 0u;

static uint32_t hyd_read_le32(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void hyd_write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint64_t hyd_fnv1a_64(const uint8_t *data, size_t len) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ull;
    }
    return h;
}

static int hyd_vk_pipe_cache_header_valid(const uint8_t *data, size_t len) {
    if (data == NULL || len < HYD_VK_PIPE_CACHE_MIN_BYTES || len > HYD_VK_PIPE_CACHE_MAX_BYTES) {
        return 0;
    }
    uint32_t header_size = hyd_read_le32(data);
    uint32_t header_version = hyd_read_le32(data + 4u);
    if (header_size < HYD_VK_PIPE_CACHE_MIN_BYTES || (size_t)header_size > len) {
        return 0;
    }
    if (header_version != (uint32_t)VK_PIPELINE_CACHE_HEADER_VERSION_ONE) {
        return 0;
    }
    return 1;
}

static int hyd_vk_pipe_cache_paths(
    char *parent_buf,
    size_t parent_cap,
    char *dir_buf,
    size_t dir_cap,
    char *file_buf,
    size_t file_cap) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    const char *base = NULL;
    int append_dot_cache = 0;

    if (xdg != NULL && xdg[0] == '/') {
        base = xdg;
    } else if (home != NULL && home[0] == '/') {
        base = home;
        append_dot_cache = 1;
    } else {
        return 0;
    }

    size_t blen = strlen(base);
    while (blen > 1u && base[blen - 1u] == '/') {
        blen--;
    }

    int n = 0;
    if (append_dot_cache) {
        if (blen == 1u) {
            n = snprintf(parent_buf, parent_cap, "/.cache");
        } else {
            n = snprintf(parent_buf, parent_cap, "%.*s/.cache", (int)blen, base);
        }
    } else {
        n = snprintf(parent_buf, parent_cap, "%.*s", (int)blen, base);
    }
    if (n <= 0 || (size_t)n >= parent_cap) {
        return 0;
    }

    if (parent_buf[0] == '/' && parent_buf[1] == '\0') {
        n = snprintf(dir_buf, dir_cap, "/hydraulics");
    } else {
        n = snprintf(dir_buf, dir_cap, "%s/hydraulics", parent_buf);
    }
    if (n <= 0 || (size_t)n >= dir_cap) {
        return 0;
    }

    n = snprintf(file_buf, file_cap, "%s/vk-pipeline.cache", dir_buf);
    if (n <= 0 || (size_t)n >= file_cap) {
        return 0;
    }
    return 1;
}

static int hyd_mkdir_p_0700(const char *path) {
    if (path == NULL || path[0] != '/') {
        return 0;
    }
    char buf[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(buf)) {
        return 0;
    }
    memcpy(buf, path, len + 1u);
    while (len > 1u && buf[len - 1u] == '/') {
        buf[--len] = '\0';
    }
    for (size_t i = 1u; i < len; i++) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            if (mkdir(buf, 0700) != 0 && errno != EEXIST) {
                return 0;
            }
            buf[i] = '/';
        }
    }
    if (mkdir(buf, 0700) != 0 && errno != EEXIST) {
        return 0;
    }
    return 1;
}

static int hyd_open_verified_cache_dir(const char *dir_path) {
    if (dir_path == NULL || dir_path[0] != '/') {
        return -1;
    }
    int dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(dir_fd, &st) != 0 ||
        !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() ||
        (st.st_mode & 0077) != 0) {
        close(dir_fd);
        return -1;
    }
    return dir_fd;
}

static int hyd_vk_load_pipeline_cache_from_dir(
    const char *dir_path,
    uint8_t **out_data,
    size_t *out_len) {
    *out_data = NULL;
    *out_len = 0u;
    int dir_fd = hyd_open_verified_cache_dir(dir_path);
    if (dir_fd < 0) {
        return 0;
    }
    int fd = openat(
        dir_fd, HYD_VK_PIPE_CACHE_FILE_NAME,
        O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    close(dir_fd);
    if (fd < 0) {
        return 0;
    }
    struct stat fst;
    if (fstat(fd, &fst) != 0 ||
        !S_ISREG(fst.st_mode) ||
        fst.st_uid != geteuid() ||
        fst.st_size < (off_t)HYD_VK_PIPE_CACHE_MIN_BYTES ||
        (uint64_t)fst.st_size > (uint64_t)HYD_VK_PIPE_CACHE_MAX_BYTES) {
        close(fd);
        return 0;
    }
    size_t want = (size_t)fst.st_size;
    uint8_t *buf = (uint8_t *)malloc(want);
    if (buf == NULL) {
        close(fd);
        return 0;
    }
    size_t got = 0u;
    int ok = 1;
    while (got < want) {
        ssize_t r = read(fd, buf + got, want - got);
        if (r > 0) {
            got += (size_t)r;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            ok = 0;
            break;
        }
    }
    close(fd);
    if (!ok || got != want || !hyd_vk_pipe_cache_header_valid(buf, want)) {
        free(buf);
        return 0;
    }
    *out_data = buf;
    *out_len = want;
    return 1;
}

/* Returns 1 if written atomically, 0 if unchanged, -1 if rejected/failed. */
static int hyd_vk_save_pipeline_cache_blob(
    const char *parent_path,
    const char *dir_path,
    const uint8_t *data,
    size_t data_len,
    HydVkPipeCacheState *state) {
    if (!hyd_vk_pipe_cache_header_valid(data, data_len)) {
        return -1;
    }
    uint64_t hash = hyd_fnv1a_64(data, data_len);
    if (state != NULL && state->has_loaded &&
        data_len == state->loaded_size &&
        hash == state->loaded_hash) {
        return 0;
    }
    if (parent_path != NULL && parent_path[0] != '\0') {
        if (!hyd_mkdir_p_0700(parent_path)) {
            return -1;
        }
    }
    if (dir_path == NULL || dir_path[0] != '/') {
        return -1;
    }
    if (mkdir(dir_path, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    int dir_fd = hyd_open_verified_cache_dir(dir_path);
    if (dir_fd < 0) {
        return -1;
    }

    int fd = -1;
    char tmp_name[128];
    for (uint32_t attempt = 0u; attempt < 32u; attempt++) {
        uint32_t seq = atomic_fetch_add_explicit(&g_pipe_cache_tmp_seq, 1u, memory_order_relaxed);
        int tn = snprintf(
            tmp_name, sizeof(tmp_name),
            ".vk-pipeline.cache.tmp.%lu.%llu.%u",
            (unsigned long)getpid(),
            (unsigned long long)hyd_now_us(),
            (unsigned int)seq);
        if (tn <= 0 || (size_t)tn >= sizeof(tmp_name)) {
            close(dir_fd);
            return -1;
        }
        fd = openat(
            dir_fd, tmp_name,
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
            0600);
        if (fd >= 0) {
            break;
        }
        if (errno != EEXIST) {
            close(dir_fd);
            return -1;
        }
    }
    if (fd < 0) {
        close(dir_fd);
        return -1;
    }

    int ok = (fchmod(fd, 0600) == 0);
    size_t off = 0u;
    while (ok && off < data_len) {
        ssize_t n = write(fd, data + off, data_len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            ok = 0;
        }
    }
    if (close(fd) != 0) {
        ok = 0;
    }
    if (!ok || renameat(dir_fd, tmp_name, dir_fd, HYD_VK_PIPE_CACHE_FILE_NAME) != 0) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return -1;
    }
    close(dir_fd);
    if (state != NULL) {
        state->has_loaded = 1;
        state->loaded_size = data_len;
        state->loaded_hash = hash;
    }
    return 1;
}

static void hyd_vk_init_pipeline_cache(HydWaylandWin *w) {
    if (w->vk_dev == VK_NULL_HANDLE || w->vk_dp.create_pipeline_cache == NULL) {
        return;
    }
    if (w->vk_pipe_cache != VK_NULL_HANDLE) {
        return;
    }
    memset(&w->vk_pipe_cache_state, 0, sizeof(w->vk_pipe_cache_state));

    uint8_t *data_buf = NULL;
    size_t data_len = 0u;
    char parent_path[PATH_MAX];
    char dir_path[PATH_MAX];
    char file_path[PATH_MAX];
    if (hyd_vk_pipe_cache_paths(
            parent_path, sizeof(parent_path),
            dir_path, sizeof(dir_path),
            file_path, sizeof(file_path))) {
        (void)hyd_vk_load_pipeline_cache_from_dir(dir_path, &data_buf, &data_len);
    }

    VkPipelineCacheCreateInfo pcci = {0};
    pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    pcci.initialDataSize = data_len;
    pcci.pInitialData = data_buf;
    VkResult res = w->vk_dp.create_pipeline_cache(w->vk_dev, &pcci, NULL, &w->vk_pipe_cache);
    if (res == VK_SUCCESS) {
        if (data_buf != NULL && data_len > 0u) {
            w->vk_pipe_cache_state.has_loaded = 1;
            w->vk_pipe_cache_state.loaded_size = data_len;
            w->vk_pipe_cache_state.loaded_hash = hyd_fnv1a_64(data_buf, data_len);
        }
    } else if (data_len > 0u) {
        pcci.initialDataSize = 0u;
        pcci.pInitialData = NULL;
        if (w->vk_dp.create_pipeline_cache(w->vk_dev, &pcci, NULL, &w->vk_pipe_cache) != VK_SUCCESS) {
            w->vk_pipe_cache = VK_NULL_HANDLE;
        }
        memset(&w->vk_pipe_cache_state, 0, sizeof(w->vk_pipe_cache_state));
    } else {
        w->vk_pipe_cache = VK_NULL_HANDLE;
    }
    free(data_buf);
}

static void hyd_vk_save_pipeline_cache(HydWaylandWin *w) {
    if (w->vk_dev == VK_NULL_HANDLE || w->vk_pipe_cache == VK_NULL_HANDLE ||
        w->vk_dp.get_pipeline_cache_data == NULL) {
        return;
    }
    size_t cache_size = 0u;
    if (w->vk_dp.get_pipeline_cache_data(w->vk_dev, w->vk_pipe_cache, &cache_size, NULL) != VK_SUCCESS ||
        cache_size < HYD_VK_PIPE_CACHE_MIN_BYTES || cache_size > HYD_VK_PIPE_CACHE_MAX_BYTES) {
        return;
    }

    char parent_path[PATH_MAX];
    char dir_path[PATH_MAX];
    char file_path[PATH_MAX];
    if (!hyd_vk_pipe_cache_paths(
            parent_path, sizeof(parent_path),
            dir_path, sizeof(dir_path),
            file_path, sizeof(file_path))) {
        return;
    }

    uint8_t *data = (uint8_t *)malloc(cache_size);
    if (data == NULL) {
        return;
    }
    size_t written_size = cache_size;
    if (w->vk_dp.get_pipeline_cache_data(w->vk_dev, w->vk_pipe_cache, &written_size, data) == VK_SUCCESS &&
        written_size >= HYD_VK_PIPE_CACHE_MIN_BYTES && written_size <= cache_size) {
        (void)hyd_vk_save_pipeline_cache_blob(
            parent_path, dir_path, data, written_size, &w->vk_pipe_cache_state);
    }
    free(data);
}

static int hyd_write_raw_file_0600(const char *path, const uint8_t *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return 0;
    }
    int ok = (fchmod(fd, 0600) == 0);
    size_t off = 0u;
    while (ok && off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            ok = 0;
        }
    }
    if (close(fd) != 0) {
        ok = 0;
    }
    return ok;
}

int32_t hyd_vk_self_test_pipeline_cache(const char *tmp_dir) {
    if (tmp_dir == NULL || tmp_dir[0] != '/') {
        return -1;
    }
    size_t tlen = strlen(tmp_dir);
    while (tlen > 1u && tmp_dir[tlen - 1u] == '/') {
        tlen--;
    }

    char ok_parent[PATH_MAX], ok_dir[PATH_MAX], ok_file[PATH_MAX];
    char perm_parent[PATH_MAX], perm_dir[PATH_MAX], perm_file[PATH_MAX];
    char sym_parent[PATH_MAX], sym_dir[PATH_MAX];
    char fifo_parent[PATH_MAX], fifo_dir[PATH_MAX], fifo_file[PATH_MAX];

    if (snprintf(ok_parent, sizeof(ok_parent), "%.*s/case_ok", (int)tlen, tmp_dir) <= 0 ||
        snprintf(ok_dir, sizeof(ok_dir), "%s/hydraulics", ok_parent) <= 0 ||
        snprintf(ok_file, sizeof(ok_file), "%s/%s", ok_dir, HYD_VK_PIPE_CACHE_FILE_NAME) <= 0 ||
        snprintf(perm_parent, sizeof(perm_parent), "%.*s/case_perm", (int)tlen, tmp_dir) <= 0 ||
        snprintf(perm_dir, sizeof(perm_dir), "%s/hydraulics", perm_parent) <= 0 ||
        snprintf(perm_file, sizeof(perm_file), "%s/%s", perm_dir, HYD_VK_PIPE_CACHE_FILE_NAME) <= 0 ||
        snprintf(sym_parent, sizeof(sym_parent), "%.*s/case_sym", (int)tlen, tmp_dir) <= 0 ||
        snprintf(sym_dir, sizeof(sym_dir), "%s/hydraulics", sym_parent) <= 0 ||
        snprintf(fifo_parent, sizeof(fifo_parent), "%.*s/case_fifo", (int)tlen, tmp_dir) <= 0 ||
        snprintf(fifo_dir, sizeof(fifo_dir), "%s/hydraulics", fifo_parent) <= 0 ||
        snprintf(fifo_file, sizeof(fifo_file), "%s/%s", fifo_dir, HYD_VK_PIPE_CACHE_FILE_NAME) <= 0) {
        return -2;
    }

    int32_t rc = 0;
    uint8_t *loaded = NULL;
    size_t loaded_len = 0u;
    HydVkPipeCacheState state = {0};

    uint8_t blob1[48];
    uint8_t blob2[48];
    uint8_t corrupt[48];
    memset(blob1, 0, sizeof(blob1));
    hyd_write_le32(blob1, 32u);
    hyd_write_le32(blob1 + 4u, (uint32_t)VK_PIPELINE_CACHE_HEADER_VERSION_ONE);
    for (size_t i = 8u; i < sizeof(blob1); i++) {
        blob1[i] = (uint8_t)(0x20u + i);
    }
    memcpy(blob2, blob1, sizeof(blob2));
    blob2[40] ^= 0x5Au;

    /* 1. Missing cache loads empty cleanly. */
    if (hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 0 ||
        loaded != NULL || loaded_len != 0u) {
        rc = -10;
        goto cleanup;
    }

    /* 2. Save valid header + payload -> 0700 dir, 0600 file, reloads exact bytes. */
    if (hyd_vk_save_pipeline_cache_blob(ok_parent, ok_dir, blob1, sizeof(blob1), &state) != 1) {
        rc = -20;
        goto cleanup;
    }
    struct stat st;
    if (lstat(ok_dir, &st) != 0 || !S_ISDIR(st.st_mode) || (st.st_mode & 0777) != 0700) {
        rc = -21;
        goto cleanup;
    }
    if (lstat(ok_file, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 0777) != 0600) {
        rc = -22;
        goto cleanup;
    }
    if (hyd_vk_save_pipeline_cache_blob(ok_parent, ok_dir, blob1, sizeof(blob1), &state) != 0) {
        rc = -23;
        goto cleanup;
    }
    if (hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 1 ||
        loaded == NULL || loaded_len != sizeof(blob1) ||
        memcmp(loaded, blob1, sizeof(blob1)) != 0) {
        rc = -24;
        goto cleanup;
    }
    free(loaded);
    loaded = NULL;
    loaded_len = 0u;

    /* 3. Equal-size content update overwrites atomically. */
    if (hyd_vk_save_pipeline_cache_blob(ok_parent, ok_dir, blob2, sizeof(blob2), &state) != 1) {
        rc = -30;
        goto cleanup;
    }
    if (hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 1 ||
        loaded == NULL || loaded_len != sizeof(blob2) ||
        memcmp(loaded, blob2, sizeof(blob2)) != 0) {
        rc = -31;
        goto cleanup;
    }
    free(loaded);
    loaded = NULL;
    loaded_len = 0u;

    /* 4. Corrupt headers (bad version, small/large headerSize, short file) rejected and replaced. */
    memcpy(corrupt, blob1, sizeof(corrupt));
    hyd_write_le32(corrupt + 4u, 99u);
    if (!hyd_write_raw_file_0600(ok_file, corrupt, sizeof(corrupt))) {
        rc = -40;
        goto cleanup;
    }
    memset(&state, 0, sizeof(state));
    if (hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 0 ||
        loaded != NULL || loaded_len != 0u) {
        rc = -41;
        goto cleanup;
    }
    memcpy(corrupt, blob1, sizeof(corrupt));
    hyd_write_le32(corrupt, 8u);
    if (!hyd_write_raw_file_0600(ok_file, corrupt, sizeof(corrupt)) ||
        hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 0) {
        rc = -42;
        goto cleanup;
    }
    memcpy(corrupt, blob1, sizeof(corrupt));
    hyd_write_le32(corrupt, 999u);
    if (!hyd_write_raw_file_0600(ok_file, corrupt, sizeof(corrupt)) ||
        hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 0) {
        rc = -43;
        goto cleanup;
    }
    if (!hyd_write_raw_file_0600(ok_file, blob1, 12u) ||
        hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 0) {
        rc = -44;
        goto cleanup;
    }
    if (!hyd_write_raw_file_0600(ok_file, corrupt, sizeof(corrupt))) {
        rc = -45;
        goto cleanup;
    }
    if (hyd_vk_save_pipeline_cache_blob(ok_parent, ok_dir, blob1, sizeof(blob1), &state) != 1) {
        rc = -46;
        goto cleanup;
    }
    if (hyd_vk_load_pipeline_cache_from_dir(ok_dir, &loaded, &loaded_len) != 1 ||
        loaded == NULL || loaded_len != sizeof(blob1) ||
        memcmp(loaded, blob1, sizeof(blob1)) != 0) {
        rc = -47;
        goto cleanup;
    }
    free(loaded);
    loaded = NULL;
    loaded_len = 0u;

    /* 5. Group/world-accessible directory refused cleanly. */
    if (!hyd_mkdir_p_0700(perm_parent) ||
        mkdir(perm_dir, 0700) != 0 ||
        chmod(perm_dir, 0755) != 0 ||
        !hyd_write_raw_file_0600(perm_file, blob1, sizeof(blob1))) {
        rc = -50;
        goto cleanup;
    }
    memset(&state, 0, sizeof(state));
    if (hyd_vk_load_pipeline_cache_from_dir(perm_dir, &loaded, &loaded_len) != 0 ||
        hyd_vk_save_pipeline_cache_blob(perm_parent, perm_dir, blob2, sizeof(blob2), &state) >= 0) {
        rc = -51;
        goto cleanup;
    }

    /* 6. Symlink directory refused cleanly. */
    if (!hyd_mkdir_p_0700(sym_parent) || symlink(ok_dir, sym_dir) != 0) {
        rc = -60;
        goto cleanup;
    }
    memset(&state, 0, sizeof(state));
    if (hyd_vk_load_pipeline_cache_from_dir(sym_dir, &loaded, &loaded_len) != 0 ||
        hyd_vk_save_pipeline_cache_blob(sym_parent, sym_dir, blob2, sizeof(blob2), &state) >= 0) {
        rc = -61;
        goto cleanup;
    }

    /* 7. Named FIFO at cache path fails immediately without hanging. */
    if (!hyd_mkdir_p_0700(fifo_parent) ||
        mkdir(fifo_dir, 0700) != 0 ||
        mkfifo(fifo_file, 0600) != 0) {
        rc = -70;
        goto cleanup;
    }
    if (hyd_vk_load_pipeline_cache_from_dir(fifo_dir, &loaded, &loaded_len) != 0 ||
        loaded != NULL || loaded_len != 0u) {
        rc = -71;
        goto cleanup;
    }

cleanup:
    free(loaded);
    (void)unlink(fifo_file);
    (void)rmdir(fifo_dir);
    (void)rmdir(fifo_parent);
    (void)unlink(sym_dir);
    (void)rmdir(sym_parent);
    (void)unlink(perm_file);
    (void)rmdir(perm_dir);
    (void)rmdir(perm_parent);
    (void)unlink(ok_file);
    (void)rmdir(ok_dir);
    (void)rmdir(ok_parent);
    return rc;
}

static void hyd_vk_destroy(HydWaylandWin *w) {
    int win_gpu_unconfirmed = 0;
    if (w->vk_dev != VK_NULL_HANDLE) {
        if (hyd_vk_device_wait_idle(w) != VK_SUCCESS) {
            win_gpu_unconfirmed = 1;
        }
        if (!win_gpu_unconfirmed) {
            for (uint32_t i = 0; i < HYD_VK_MAX_FRAMES; i++) {
                if (w->vk_in_flight_frame[i] != NULL && g_av.ok) {
                    g_av.av_frame_free(&w->vk_in_flight_frame[i]);
                }
                hyd_vk_destroy_nv12_slot(w, i);
                hyd_vk_destroy_upload_img(w, i);
                hyd_vk_destroy_staging(w, i);
            }
            hyd_vk_destroy_swapchain(w);
            hyd_vk_destroy_nv12_pipeline(w);
            if (w->vk_pipe_cache != VK_NULL_HANDLE && w->vk_dp.destroy_pipeline_cache != NULL) {
                w->vk_dp.destroy_pipeline_cache(w->vk_dev, w->vk_pipe_cache, NULL);
                w->vk_pipe_cache = VK_NULL_HANDLE;
            }
            memset(&w->vk_pipe_cache_state, 0, sizeof(w->vk_pipe_cache_state));
            for (uint32_t i = 0; i < HYD_VK_MAX_FRAMES; i++) {
                if (w->vk_fences[i] != VK_NULL_HANDLE && w->vk_dp.destroy_fence != NULL) {
                    w->vk_dp.destroy_fence(w->vk_dev, w->vk_fences[i], NULL);
                    w->vk_fences[i] = VK_NULL_HANDLE;
                }
                if (w->vk_img_avail[i] != VK_NULL_HANDLE && w->vk_dp.destroy_semaphore != NULL) {
                    w->vk_dp.destroy_semaphore(w->vk_dev, w->vk_img_avail[i], NULL);
                    w->vk_img_avail[i] = VK_NULL_HANDLE;
                }
            }
            if (w->vk_cmd_pool != VK_NULL_HANDLE && w->vk_dp.destroy_cmd_pool != NULL) {
                w->vk_dp.destroy_cmd_pool(w->vk_dev, w->vk_cmd_pool, NULL);
                w->vk_cmd_pool = VK_NULL_HANDLE;
            }
            if (!w->vk_uses_shared) {
                PFN_vkDestroyDevice destroy_dev = w->vk_dp.destroy_device;
                if (destroy_dev == NULL && w->vk_ip.get_device_proc_addr != NULL) {
                    destroy_dev = (PFN_vkDestroyDevice)w->vk_ip.get_device_proc_addr(
                        w->vk_dev, "vkDestroyDevice");
                }
                if (destroy_dev != NULL) {
                    destroy_dev(w->vk_dev, NULL);
                }
            }
        } else {
            fprintf(stderr,
                    "[hyd_vk_wl] warning: vkDeviceWaitIdle failed on window destroy; "
                    "skipping destruction of in-flight Vulkan resources\n");
        }
        w->vk_dev = VK_NULL_HANDLE;
    }
    if (!win_gpu_unconfirmed && w->vk_surface != VK_NULL_HANDLE && w->vk_inst != VK_NULL_HANDLE &&
        w->vk_ip.destroy_surface != NULL) {
        w->vk_ip.destroy_surface(w->vk_inst, w->vk_surface, NULL);
        w->vk_surface = VK_NULL_HANDLE;
    }
    if (w->vk_uses_shared) {
        hyd_vk_shared_release_status(win_gpu_unconfirmed);
        w->vk_uses_shared = 0;
        w->vk_inst = VK_NULL_HANDLE;
    } else if (!win_gpu_unconfirmed && w->vk_inst != VK_NULL_HANDLE && w->vk_ip.destroy_instance != NULL) {
        w->vk_ip.destroy_instance(w->vk_inst, NULL);
        w->vk_inst = VK_NULL_HANDLE;
    }
}

static int hyd_vk_ensure_nv12_pipeline(HydWaylandWin *w) {
    if (!w->vk_can_render || !w->vk_dp.has_gfx_procs) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }
    if (w->vk_nv12_ready && w->vk_rp_format == w->vk_sc_format) {
        return 1;
    }
    hyd_vk_destroy_nv12_pipeline(w);

    VkAttachmentDescription att = {0};
    att.format = w->vk_sc_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference color_ref = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkSubpassDescription subpass = {0};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;

    VkSubpassDependency dep = {0};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpci = {0};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    rpci.dependencyCount = 1;
    rpci.pDependencies = &dep;
    if (w->vk_dp.create_render_pass(w->vk_dev, &rpci, NULL, &w->vk_rp) != VK_SUCCESS) {
        return 0;
    }
    w->vk_rp_format = w->vk_sc_format;

    VkSamplerCreateInfo sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 1.0f;
    if (w->vk_dp.create_sampler(w->vk_dev, &sci, NULL, &w->vk_nv12_sampler) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }

    VkDescriptorSetLayoutBinding bindings[3];
    memset(bindings, 0, sizeof(bindings));
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[2].pImmutableSamplers = &w->vk_nv12_sampler;

    VkDescriptorSetLayoutCreateInfo dslci = {0};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 3;
    dslci.pBindings = bindings;
    if (w->vk_dp.create_desc_set_layout(w->vk_dev, &dslci, NULL, &w->vk_nv12_dsl) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }

    VkDescriptorPoolSize pool_sizes[2] = {
        { .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = HYD_VK_MAX_FRAMES * 2u },
        { .type = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = HYD_VK_MAX_FRAMES },
    };
    VkDescriptorPoolCreateInfo dpci = {0};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = HYD_VK_MAX_FRAMES;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = pool_sizes;
    if (w->vk_dp.create_desc_pool(w->vk_dev, &dpci, NULL, &w->vk_nv12_dp) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }

    VkDescriptorSetLayout layouts[HYD_VK_MAX_FRAMES];
    for (uint32_t i = 0; i < HYD_VK_MAX_FRAMES; i++) {
        layouts[i] = w->vk_nv12_dsl;
    }
    VkDescriptorSetAllocateInfo dsai = {0};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = w->vk_nv12_dp;
    dsai.descriptorSetCount = HYD_VK_MAX_FRAMES;
    dsai.pSetLayouts = layouts;
    if (w->vk_dp.alloc_desc_sets(w->vk_dev, &dsai, w->vk_nv12_ds) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }

    VkPushConstantRange pcr = {0};
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = 64;

    VkPipelineLayoutCreateInfo plci = {0};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &w->vk_nv12_dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (w->vk_dp.create_pipeline_layout(w->vk_dev, &plci, NULL, &w->vk_nv12_pl) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }

    VkShaderModule vs_mod = VK_NULL_HANDLE;
    VkShaderModule fs_mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = {0};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = sizeof(HYD_NV12_VS_SPV);
    smci.pCode = HYD_NV12_VS_SPV;
    if (w->vk_dp.create_shader_module(w->vk_dev, &smci, NULL, &vs_mod) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }
    smci.codeSize = sizeof(HYD_NV12_FS_SPV);
    smci.pCode = HYD_NV12_FS_SPV;
    if (w->vk_dp.create_shader_module(w->vk_dev, &smci, NULL, &fs_mod) != VK_SUCCESS) {
        w->vk_dp.destroy_shader_module(w->vk_dev, vs_mod, NULL);
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }

    VkPipelineShaderStageCreateInfo stages[2];
    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_mod;
    stages[0].pName = "vs_main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs_mod;
    stages[1].pName = "fs_main";

    VkPipelineVertexInputStateCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia = {0};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {0};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {0};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {0};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {0};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds = {0};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo gpci = {0};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &ds;
    gpci.layout = w->vk_nv12_pl;
    gpci.renderPass = w->vk_rp;
    gpci.subpass = 0;

    VkResult pr = w->vk_dp.create_gfx_pipelines(
        w->vk_dev, w->vk_pipe_cache, 1, &gpci, NULL, &w->vk_nv12_pipe);
    w->vk_dp.destroy_shader_module(w->vk_dev, fs_mod, NULL);
    w->vk_dp.destroy_shader_module(w->vk_dev, vs_mod, NULL);
    if (pr != VK_SUCCESS) {
        hyd_vk_destroy_nv12_pipeline(w);
        return 0;
    }

    hyd_vk_save_pipeline_cache(w);
    w->vk_nv12_ready = 1;
    for (uint32_t i = 0; i < HYD_VK_MAX_FRAMES; i++) {
        if (w->vk_nv12_y_view[i] != VK_NULL_HANDLE &&
            w->vk_nv12_uv_view[i] != VK_NULL_HANDLE) {
            hyd_vk_write_nv12_desc(w, i);
        }
    }
    return 1;
}

static uint32_t hyd_wl_scaled_dim(const HydWaylandWin *w, uint32_t logical) {
    if (w->viewport == NULL || w->scale_120 == 0 || w->scale_120 == 120u) {
        return logical;
    }
    uint64_t scaled = ((uint64_t)logical * (uint64_t)w->scale_120 + 60u) / 120u;
    return scaled > 0 ? (uint32_t)scaled : 1u;
}

static int hyd_vk_choose_surface_format(HydWaylandWin *w, VkSurfaceFormatKHR *out_fmt) {
    uint32_t fmt_count = 0;
    if (w->vk_ip.get_surface_formats(w->vk_phys, w->vk_surface, &fmt_count, NULL) != VK_SUCCESS ||
        fmt_count == 0) {
        return 0;
    }
    VkSurfaceFormatKHR *fmts = (VkSurfaceFormatKHR *)calloc(fmt_count, sizeof(*fmts));
    if (fmts == NULL) return 0;
    if (w->vk_ip.get_surface_formats(w->vk_phys, w->vk_surface, &fmt_count, fmts) != VK_SUCCESS) {
        free(fmts);
        return 0;
    }
    VkSurfaceFormatKHR chosen = fmts[0];
    for (uint32_t i = 0; i < fmt_count; i++) {
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = fmts[i];
            break;
        }
    }
    free(fmts);
    *out_fmt = chosen;
    return 1;
}

static int hyd_vk_create_swapchain(HydWaylandWin *w) {
    VkSurfaceCapabilitiesKHR caps;
    if (w->vk_ip.get_surface_caps(w->vk_phys, w->vk_surface, &caps) != VK_SUCCESS) {
        return 0;
    }

    VkSurfaceFormatKHR chosen = {0};
    if (!hyd_vk_choose_surface_format(w, &chosen)) {
        return 0;
    }

    uint32_t pm_count = 0;
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    if (w->vk_ip.get_surface_present_modes(w->vk_phys, w->vk_surface, &pm_count, NULL) == VK_SUCCESS &&
        pm_count > 0) {
        VkPresentModeKHR *pms = (VkPresentModeKHR *)calloc(pm_count, sizeof(*pms));
        if (pms != NULL) {
            if (w->vk_ip.get_surface_present_modes(w->vk_phys, w->vk_surface, &pm_count, pms) == VK_SUCCESS) {
                int has_imm = 0;
                int has_mailbox = 0;
                for (uint32_t i = 0; i < pm_count; i++) {
                    if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = 1;
                    if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) has_imm = 1;
                }
                if (has_mailbox) {
                    pm = VK_PRESENT_MODE_MAILBOX_KHR;
                } else if (has_imm) {
                    pm = VK_PRESENT_MODE_IMMEDIATE_KHR;
                }
            }
            free(pms);
        }
    }

    VkExtent2D ext;
    if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.height != UINT32_MAX) {
        ext = caps.currentExtent;
    } else {
        ext.width = hyd_wl_scaled_dim(w, w->width);
        ext.height = hyd_wl_scaled_dim(w, w->height);
        if (ext.width < caps.minImageExtent.width) ext.width = caps.minImageExtent.width;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (ext.width == 0 || ext.height == 0) {
        return 0;
    }

    uint32_t img_count = caps.minImageCount + 1u;
    if (caps.maxImageCount > 0 && img_count > caps.maxImageCount) {
        img_count = caps.maxImageCount;
    }
    if (img_count > HYD_VK_MAX_SWAPCHAIN_IMAGES) {
        img_count = HYD_VK_MAX_SWAPCHAIN_IMAGES;
    }

    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((caps.supportedCompositeAlpha & alpha) == 0) {
        if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) != 0) {
            alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        } else if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) != 0) {
            alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        }
    }

    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((caps.supportedUsageFlags & usage) == 0) {
        return 0;
    }
    if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0) {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        w->vk_can_render = 1;
    } else {
        w->vk_can_render = 0;
    }

    VkSwapchainKHR old_sc = w->vk_swapchain;
    VkSwapchainCreateInfoKHR sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = w->vk_surface;
    sci.minImageCount = img_count;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = usage;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = alpha;
    sci.presentMode = pm;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old_sc;

    VkSwapchainKHR new_sc = VK_NULL_HANDLE;
    if (w->vk_dp.create_swapchain(w->vk_dev, &sci, NULL, &new_sc) != VK_SUCCESS) {
        return 0;
    }

    for (uint32_t i = 0; i < w->vk_sc_count; i++) {
        if (w->vk_sc_fbs[i] != VK_NULL_HANDLE && w->vk_dp.destroy_framebuffer != NULL) {
            w->vk_dp.destroy_framebuffer(w->vk_dev, w->vk_sc_fbs[i], NULL);
            w->vk_sc_fbs[i] = VK_NULL_HANDLE;
        }
        if (w->vk_sc_views[i] != VK_NULL_HANDLE && w->vk_dp.destroy_image_view != NULL) {
            w->vk_dp.destroy_image_view(w->vk_dev, w->vk_sc_views[i], NULL);
            w->vk_sc_views[i] = VK_NULL_HANDLE;
        }
        if (w->vk_render_done[i] != VK_NULL_HANDLE) {
            w->vk_dp.destroy_semaphore(w->vk_dev, w->vk_render_done[i], NULL);
            w->vk_render_done[i] = VK_NULL_HANDLE;
        }
    }
    if (old_sc != VK_NULL_HANDLE) {
        w->vk_dp.destroy_swapchain(w->vk_dev, old_sc, NULL);
    }

    w->vk_swapchain = new_sc;
    w->vk_sc_format = chosen.format;
    w->vk_sc_extent = ext;

    uint32_t actual = 0;
    if (w->vk_dp.get_swapchain_images(w->vk_dev, new_sc, &actual, NULL) != VK_SUCCESS ||
        actual == 0) {
        hyd_vk_destroy_swapchain(w);
        return 0;
    }
    if (actual > HYD_VK_MAX_SWAPCHAIN_IMAGES) {
        actual = HYD_VK_MAX_SWAPCHAIN_IMAGES;
    }
    if (w->vk_dp.get_swapchain_images(w->vk_dev, new_sc, &actual, w->vk_sc_images) != VK_SUCCESS) {
        hyd_vk_destroy_swapchain(w);
        return 0;
    }
    w->vk_sc_count = actual;

    VkSemaphoreCreateInfo sem_ci = {0};
    sem_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t i = 0; i < actual; i++) {
        if (w->vk_dp.create_semaphore(w->vk_dev, &sem_ci, NULL, &w->vk_render_done[i]) != VK_SUCCESS) {
            hyd_vk_destroy_swapchain(w);
            return 0;
        }
    }

    if (hyd_vk_ensure_nv12_pipeline(w)) {
        for (uint32_t i = 0; i < actual; i++) {
            VkImageViewCreateInfo ivci = {0};
            ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivci.image = w->vk_sc_images[i];
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = w->vk_sc_format;
            ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ivci.subresourceRange.levelCount = 1;
            ivci.subresourceRange.layerCount = 1;
            if (w->vk_dp.create_image_view(w->vk_dev, &ivci, NULL, &w->vk_sc_views[i]) != VK_SUCCESS) {
                for (uint32_t j = 0; j <= i; j++) {
                    if (w->vk_sc_fbs[j] != VK_NULL_HANDLE && w->vk_dp.destroy_framebuffer != NULL) {
                        w->vk_dp.destroy_framebuffer(w->vk_dev, w->vk_sc_fbs[j], NULL);
                        w->vk_sc_fbs[j] = VK_NULL_HANDLE;
                    }
                    if (w->vk_sc_views[j] != VK_NULL_HANDLE && w->vk_dp.destroy_image_view != NULL) {
                        w->vk_dp.destroy_image_view(w->vk_dev, w->vk_sc_views[j], NULL);
                        w->vk_sc_views[j] = VK_NULL_HANDLE;
                    }
                }
                hyd_vk_destroy_nv12_pipeline(w);
                break;
            }
            VkFramebufferCreateInfo fbci = {0};
            fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbci.renderPass = w->vk_rp;
            fbci.attachmentCount = 1;
            fbci.pAttachments = &w->vk_sc_views[i];
            fbci.width = ext.width;
            fbci.height = ext.height;
            fbci.layers = 1;
            if (w->vk_dp.create_framebuffer(w->vk_dev, &fbci, NULL, &w->vk_sc_fbs[i]) != VK_SUCCESS) {
                for (uint32_t j = 0; j <= i; j++) {
                    if (w->vk_sc_fbs[j] != VK_NULL_HANDLE && w->vk_dp.destroy_framebuffer != NULL) {
                        w->vk_dp.destroy_framebuffer(w->vk_dev, w->vk_sc_fbs[j], NULL);
                        w->vk_sc_fbs[j] = VK_NULL_HANDLE;
                    }
                    if (w->vk_sc_views[j] != VK_NULL_HANDLE && w->vk_dp.destroy_image_view != NULL) {
                        w->vk_dp.destroy_image_view(w->vk_dev, w->vk_sc_views[j], NULL);
                        w->vk_sc_views[j] = VK_NULL_HANDLE;
                    }
                }
                hyd_vk_destroy_nv12_pipeline(w);
                break;
            }
        }
    }

    hyd_wl_update_viewport(w);
    w->vk_need_recreate = 0;
    return 1;
}

static int hyd_vk_init_sync_and_prewarm(HydWaylandWin *w) {
    VkCommandPoolCreateInfo cpci = {0};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = w->vk_gfx_family;
    if (w->vk_dp.create_cmd_pool(w->vk_dev, &cpci, NULL, &w->vk_cmd_pool) != VK_SUCCESS) {
        return 0;
    }

    VkCommandBufferAllocateInfo cbai = {0};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = w->vk_cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = HYD_VK_MAX_FRAMES;
    if (w->vk_dp.alloc_cmd_bufs(w->vk_dev, &cbai, w->vk_cmd) != VK_SUCCESS) {
        return 0;
    }

    VkFenceCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkSemaphoreCreateInfo sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    for (uint32_t i = 0; i < HYD_VK_MAX_FRAMES; i++) {
        if (w->vk_dp.create_fence(w->vk_dev, &fci, NULL, &w->vk_fences[i]) != VK_SUCCESS ||
            w->vk_dp.create_semaphore(w->vk_dev, &sci, NULL, &w->vk_img_avail[i]) != VK_SUCCESS) {
            return 0;
        }
    }

    hyd_vk_init_pipeline_cache(w);

    VkSurfaceFormatKHR chosen = {0};
    if (hyd_vk_choose_surface_format(w, &chosen)) {
        w->vk_sc_format = chosen.format;
        VkSurfaceCapabilitiesKHR caps;
        if (w->vk_ip.get_surface_caps(w->vk_phys, w->vk_surface, &caps) != VK_SUCCESS ||
            (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0) {
            w->vk_can_render = 1;
            (void)hyd_vk_ensure_nv12_pipeline(w);
        }
    }
    return 1;
}

static int hyd_vk_init_for_wayland_premap(HydWaylandWin *w) {
    if (hyd_vk_shared_acquire(0, 1)) {
        w->vk_inst = g_vk_shared.inst;
        w->vk_ip = g_vk_shared.ip;
        w->vk_phys = g_vk_shared.phys;
        w->vk_mem_props = g_vk_shared.mem_props;
        w->vk_gfx_family = g_vk_shared.gfx_family;
        w->vk_dev = g_vk_shared.dev;
        w->vk_dp = g_vk_shared.dp;
        w->vk_queue = g_vk_shared.gfx_queue;
        w->vk_uses_shared = 1;

        VkWaylandSurfaceCreateInfoKHR wci = {0};
        wci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
        wci.display = w->display;
        wci.surface = w->surface;
        VkBool32 present_ok = VK_FALSE;
        if (w->vk_ip.create_wl_surface(w->vk_inst, &wci, NULL, &w->vk_surface) == VK_SUCCESS &&
            w->vk_ip.get_surface_support(w->vk_phys, w->vk_gfx_family, w->vk_surface, &present_ok) == VK_SUCCESS &&
            present_ok &&
            hyd_vk_init_sync_and_prewarm(w)) {
            return 1;
        }
        hyd_vk_destroy(w);
    }

    if (!hyd_vk_load_global()) {
        return 0;
    }

    const char *inst_exts[2] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
    };

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "hydraulics";
    app.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.pEngineName = "hydraulics";
    app.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_exts;

    if (g_vk.create_instance(&ici, NULL, &w->vk_inst) != VK_SUCCESS) {
        app.apiVersion = VK_API_VERSION_1_2;
        if (g_vk.create_instance(&ici, NULL, &w->vk_inst) != VK_SUCCESS) {
            return 0;
        }
    }

    if (!hyd_vk_load_inst_procs(w->vk_inst, 1, &w->vk_ip)) {
        hyd_vk_destroy(w);
        return 0;
    }

    VkWaylandSurfaceCreateInfoKHR wci = {0};
    wci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
    wci.display = w->display;
    wci.surface = w->surface;
    if (w->vk_ip.create_wl_surface(w->vk_inst, &wci, NULL, &w->vk_surface) != VK_SUCCESS) {
        hyd_vk_destroy(w);
        return 0;
    }

    uint32_t dev_count = 0;
    if (w->vk_ip.enum_phys_devs(w->vk_inst, &dev_count, NULL) != VK_SUCCESS || dev_count == 0) {
        hyd_vk_destroy(w);
        return 0;
    }
    VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(dev_count, sizeof(*devs));
    if (devs == NULL) {
        hyd_vk_destroy(w);
        return 0;
    }
    if (w->vk_ip.enum_phys_devs(w->vk_inst, &dev_count, devs) != VK_SUCCESS) {
        free(devs);
        hyd_vk_destroy(w);
        return 0;
    }

    int best_score = -1;
    VkPhysicalDevice best_dev = VK_NULL_HANDLE;
    uint32_t best_qf = UINT32_MAX;

    for (uint32_t d = 0; d < dev_count; d++) {
        uint32_t e_count = 0;
        int has_sc = 0;
        if (w->vk_ip.enum_dev_exts(devs[d], NULL, &e_count, NULL) == VK_SUCCESS && e_count > 0) {
            VkExtensionProperties *exts = (VkExtensionProperties *)calloc(e_count, sizeof(*exts));
            if (exts != NULL) {
                if (w->vk_ip.enum_dev_exts(devs[d], NULL, &e_count, exts) == VK_SUCCESS) {
                    has_sc = hyd_vk_has_ext(exts, e_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
                }
                free(exts);
            }
        }
        if (!has_sc) continue;

        uint32_t q_count = 0;
        w->vk_ip.get_queue_props(devs[d], &q_count, NULL);
        if (q_count == 0) continue;
        VkQueueFamilyProperties *qs = (VkQueueFamilyProperties *)calloc(q_count, sizeof(*qs));
        if (qs == NULL) continue;
        w->vk_ip.get_queue_props(devs[d], &q_count, qs);

        uint32_t found_qf = UINT32_MAX;
        for (uint32_t q = 0; q < q_count; q++) {
            if ((qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) continue;
            VkBool32 present_ok = VK_FALSE;
            if (w->vk_ip.get_surface_support(devs[d], q, w->vk_surface, &present_ok) == VK_SUCCESS &&
                present_ok) {
                found_qf = q;
                break;
            }
        }
        free(qs);
        if (found_qf == UINT32_MAX) continue;

        VkPhysicalDeviceProperties props;
        w->vk_ip.get_phys_props(devs[d], &props);
        int score = 10;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score = 100;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score = 80;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score = 40;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) score = 1;

        if (score > best_score) {
            best_score = score;
            best_dev = devs[d];
            best_qf = found_qf;
        }
    }
    free(devs);

    if (best_dev == VK_NULL_HANDLE || best_qf == UINT32_MAX) {
        hyd_vk_destroy(w);
        return 0;
    }

    w->vk_phys = best_dev;
    w->vk_gfx_family = best_qf;
    w->vk_ip.get_mem_props(best_dev, &w->vk_mem_props);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = best_qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    const char *dev_exts[1] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;

    if (w->vk_ip.create_device(best_dev, &dci, NULL, &w->vk_dev) != VK_SUCCESS) {
        hyd_vk_destroy(w);
        return 0;
    }
    if (!hyd_vk_load_dev_procs(w->vk_ip.get_device_proc_addr, w->vk_dev, &w->vk_dp)) {
        hyd_vk_destroy(w);
        return 0;
    }
    w->vk_dp.get_device_queue(w->vk_dev, best_qf, 0, &w->vk_queue);

    if (!hyd_vk_init_sync_and_prewarm(w)) {
        hyd_vk_destroy(w);
        return 0;
    }

    return 1;
}

static int hyd_vk_ensure_staging(HydWaylandWin *w, uint32_t slot, size_t need_bytes) {
    if (w->vk_staging_buf[slot] != VK_NULL_HANDLE && w->vk_staging_cap[slot] >= need_bytes) {
        return 1;
    }
    /* Caller already waited on w->vk_fences[slot], so this slot is idle on the GPU. */
    hyd_vk_destroy_staging(w, slot);

    VkBufferCreateInfo bci = {0};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = (VkDeviceSize)need_bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (w->vk_dp.create_buffer(w->vk_dev, &bci, NULL, &w->vk_staging_buf[slot]) != VK_SUCCESS) {
        return 0;
    }

    VkMemoryRequirements req;
    w->vk_dp.get_buffer_mem_reqs(w->vk_dev, w->vk_staging_buf[slot], &req);
    uint32_t mt = hyd_vk_find_mem_type(
        &w->vk_mem_props,
        req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (mt == UINT32_MAX) {
        mt = hyd_vk_find_mem_type(
            &w->vk_mem_props,
            req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (mt == UINT32_MAX) {
        hyd_vk_destroy_staging(w, slot);
        return 0;
    }

    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (w->vk_dp.allocate_memory(w->vk_dev, &mai, NULL, &w->vk_staging_mem[slot]) != VK_SUCCESS) {
        hyd_vk_destroy_staging(w, slot);
        return 0;
    }
    if (w->vk_dp.bind_buffer_memory(w->vk_dev, w->vk_staging_buf[slot], w->vk_staging_mem[slot], 0) != VK_SUCCESS) {
        hyd_vk_destroy_staging(w, slot);
        return 0;
    }
    if (w->vk_dp.map_memory(w->vk_dev, w->vk_staging_mem[slot], 0, VK_WHOLE_SIZE, 0, &w->vk_staging_map[slot]) != VK_SUCCESS) {
        hyd_vk_destroy_staging(w, slot);
        return 0;
    }
    w->vk_staging_cap[slot] = need_bytes;
    return 1;
}

static int hyd_vk_ensure_upload_img(HydWaylandWin *w, uint32_t slot, uint32_t width, uint32_t height) {
    if (w->vk_upload_img[slot] != VK_NULL_HANDLE &&
        w->vk_upload_w[slot] == width && w->vk_upload_h[slot] == height) {
        return 1;
    }
    /* Caller already waited on w->vk_fences[slot], so this slot is idle on the GPU. */
    hyd_vk_destroy_upload_img(w, slot);

    VkImageCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent.width = width;
    ici.extent.height = height;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (w->vk_dp.create_image(w->vk_dev, &ici, NULL, &w->vk_upload_img[slot]) != VK_SUCCESS) {
        return 0;
    }

    VkMemoryRequirements req;
    w->vk_dp.get_image_mem_reqs(w->vk_dev, w->vk_upload_img[slot], &req);
    uint32_t mt = hyd_vk_find_mem_type(
        &w->vk_mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        mt = hyd_vk_find_mem_type(&w->vk_mem_props, req.memoryTypeBits, 0);
    }
    if (mt == UINT32_MAX) {
        hyd_vk_destroy_upload_img(w, slot);
        return 0;
    }

    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (w->vk_dp.allocate_memory(w->vk_dev, &mai, NULL, &w->vk_upload_mem[slot]) != VK_SUCCESS) {
        hyd_vk_destroy_upload_img(w, slot);
        return 0;
    }
    if (w->vk_dp.bind_image_memory(w->vk_dev, w->vk_upload_img[slot], w->vk_upload_mem[slot], 0) != VK_SUCCESS) {
        hyd_vk_destroy_upload_img(w, slot);
        return 0;
    }
    w->vk_upload_w[slot] = width;
    w->vk_upload_h[slot] = height;
    return 1;
}

typedef struct HydYuvPush {
    float y_off;
    float cy;
    float crv;
    float cgu;
    float cgv;
    float cbu;
    float uv_sx;
    float uv_sy;
    float m00;
    float m01;
    float m10;
    float m11;
    float ox;
    float oy;
    float pad0;
    float pad1;
} HydYuvPush;

_Static_assert(sizeof(HydYuvPush) == 64, "HydYuvPush must match WGSL YuvParams");

static int hyd_vk_ensure_nv12_slot(HydWaylandWin *w, uint32_t slot, uint32_t width, uint32_t height) {
    if (w->vk_nv12_img[slot] != VK_NULL_HANDLE &&
        w->vk_nv12_w[slot] == width && w->vk_nv12_h[slot] == height) {
        return 1;
    }
    hyd_vk_destroy_nv12_slot(w, slot);

    VkImageCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    ici.extent.width = width;
    ici.extent.height = height;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (w->vk_dp.create_image(w->vk_dev, &ici, NULL, &w->vk_nv12_img[slot]) != VK_SUCCESS) {
        return 0;
    }

    VkMemoryRequirements req;
    w->vk_dp.get_image_mem_reqs(w->vk_dev, w->vk_nv12_img[slot], &req);
    uint32_t mt = hyd_vk_find_mem_type(
        &w->vk_mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        mt = hyd_vk_find_mem_type(&w->vk_mem_props, req.memoryTypeBits, 0);
    }
    if (mt == UINT32_MAX) {
        hyd_vk_destroy_nv12_slot(w, slot);
        return 0;
    }

    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (w->vk_dp.allocate_memory(w->vk_dev, &mai, NULL, &w->vk_nv12_mem[slot]) != VK_SUCCESS ||
        w->vk_dp.bind_image_memory(w->vk_dev, w->vk_nv12_img[slot], w->vk_nv12_mem[slot], 0) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_slot(w, slot);
        return 0;
    }

    VkImageViewCreateInfo yvci = {0};
    yvci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    yvci.image = w->vk_nv12_img[slot];
    yvci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    yvci.format = VK_FORMAT_R8_UNORM;
    yvci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    yvci.subresourceRange.levelCount = 1;
    yvci.subresourceRange.layerCount = 1;
    if (w->vk_dp.create_image_view(w->vk_dev, &yvci, NULL, &w->vk_nv12_y_view[slot]) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_slot(w, slot);
        return 0;
    }

    VkImageViewCreateInfo uvvci = {0};
    uvvci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    uvvci.image = w->vk_nv12_img[slot];
    uvvci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    uvvci.format = VK_FORMAT_R8G8_UNORM;
    uvvci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    uvvci.subresourceRange.levelCount = 1;
    uvvci.subresourceRange.layerCount = 1;
    if (w->vk_dp.create_image_view(w->vk_dev, &uvvci, NULL, &w->vk_nv12_uv_view[slot]) != VK_SUCCESS) {
        hyd_vk_destroy_nv12_slot(w, slot);
        return 0;
    }

    hyd_vk_write_nv12_desc(w, slot);

    w->vk_nv12_w[slot] = width;
    w->vk_nv12_h[slot] = height;
    return 1;
}

/* Returns 1 if presented zero-copy, 0 to fall back to CPU staging, -1 on fatal error. */
static int hyd_wl_present_vk_zerocopy_direct(HydWaylandWin *w, HydVideoDecoder *dec) {
    if (!w->vk_nv12_ready || !w->vk_uses_shared || !dec->uses_shared_vk || w->vk_sc_count == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < w->vk_sc_count; i++) {
        if (w->vk_sc_fbs[i] == VK_NULL_HANDLE) {
            return 0;
        }
    }
    HydVkVidOutputImage vi;
    if (hyd_vkvid_get_latest_image(dec->vk_direct, &vi) != HYD_VKVID_OK) {
        return 0;
    }
    uint32_t ox = vi.crop_x & ~1u;
    uint32_t oy = vi.crop_y & ~1u;
    if (ox >= vi.coded_w || oy >= vi.coded_h) {
        return 0;
    }
    uint32_t copy_w = vi.disp_w;
    uint32_t copy_h = vi.disp_h;
    if (ox + copy_w > vi.coded_w) copy_w = vi.coded_w - ox;
    if (oy + copy_h > vi.coded_h) copy_h = vi.coded_h - oy;
    copy_w &= ~1u;
    copy_h &= ~1u;
    if (copy_w == 0 || copy_h == 0 || copy_w > HYD_MAX_DIM || copy_h > HYD_MAX_DIM) {
        return 0;
    }

    uint32_t slot = w->vk_frame_slot;
    VkFence fence = w->vk_fences[slot];
    if (w->vk_dp.wait_for_fences(w->vk_dev, 1, &fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
        return -1;
    }
    if (w->vk_in_flight_frame[slot] != NULL && g_av.ok) {
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
    }
    if (!hyd_vk_ensure_nv12_slot(w, slot, copy_w, copy_h)) {
        return 0;
    }

    uint32_t img_idx = 0;
    VkResult ar = w->vk_dp.acquire_next_image(
        w->vk_dev, w->vk_swapchain, 1000000000ull, w->vk_img_avail[slot], VK_NULL_HANDLE, &img_idx);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
        hyd_vk_device_wait_idle(w);
        if (!hyd_vk_create_swapchain(w)) {
            w->vk_need_recreate = 1;
            return -1;
        }
        int sc_ready = (w->vk_nv12_ready && w->vk_sc_count > 0);
        for (uint32_t i = 0; sc_ready && i < w->vk_sc_count; i++) {
            if (w->vk_sc_fbs[i] == VK_NULL_HANDLE) sc_ready = 0;
        }
        if (!sc_ready) {
            return 0;
        }
        ar = w->vk_dp.acquire_next_image(
            w->vk_dev, w->vk_swapchain, 1000000000ull, w->vk_img_avail[slot], VK_NULL_HANDLE, &img_idx);
        if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
            w->vk_need_recreate = 1;
            return 1;
        }
    }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
        return -1;
    }
    if (ar == VK_SUBOPTIMAL_KHR) {
        w->vk_need_recreate = 1;
    }
    if (img_idx >= w->vk_sc_count || w->vk_sc_fbs[img_idx] == VK_NULL_HANDLE) {
        return -1;
    }

    VkCommandBuffer cb = w->vk_cmd[slot];
    w->vk_dp.reset_cmd_buf(cb, 0);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (w->vk_dp.begin_cmd_buf(cb, &bi) != VK_SUCCESS) {
        return -1;
    }

    VkImageSubresourceRange color_range = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };

    VkImageMemoryBarrier pre = {0};
    pre.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre.srcAccessMask = 0;
    pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.image = w->vk_nv12_img[slot];
    pre.subresourceRange = color_range;
    w->vk_dp.cmd_pipeline_barrier(
        cb,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, 1, &pre);

    VkImageCopy copies[2];
    memset(copies, 0, sizeof(copies));
    copies[0].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copies[0].srcSubresource.baseArrayLayer = vi.array_layer;
    copies[0].srcSubresource.layerCount = 1;
    copies[0].srcOffset.x = (int32_t)ox;
    copies[0].srcOffset.y = (int32_t)oy;
    copies[0].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copies[0].dstSubresource.layerCount = 1;
    copies[0].extent.width = copy_w;
    copies[0].extent.height = copy_h;
    copies[0].extent.depth = 1;

    copies[1].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copies[1].srcSubresource.baseArrayLayer = vi.array_layer;
    copies[1].srcSubresource.layerCount = 1;
    copies[1].srcOffset.x = (int32_t)(ox / 2u);
    copies[1].srcOffset.y = (int32_t)(oy / 2u);
    copies[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copies[1].dstSubresource.layerCount = 1;
    copies[1].extent.width = copy_w / 2u;
    copies[1].extent.height = copy_h / 2u;
    copies[1].extent.depth = 1;

    w->vk_dp.cmd_copy_image(
        cb,
        vi.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        w->vk_nv12_img[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        2, copies);

    VkImageMemoryBarrier to_sample = {0};
    to_sample.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_sample.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_sample.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    to_sample.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_sample.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to_sample.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_sample.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_sample.image = w->vk_nv12_img[slot];
    to_sample.subresourceRange = color_range;
    w->vk_dp.cmd_pipeline_barrier(
        cb,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, NULL, 0, NULL, 1, &to_sample);

    VkClearValue clear = { .color = { { 0.0f, 0.0f, 0.0f, 1.0f } } };
    VkRenderPassBeginInfo rpbi = {0};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = w->vk_rp;
    rpbi.framebuffer = w->vk_sc_fbs[img_idx];
    rpbi.renderArea.extent = w->vk_sc_extent;
    rpbi.clearValueCount = 1;
    rpbi.pClearValues = &clear;
    w->vk_dp.cmd_begin_render_pass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    int32_t dx = 0, dy = 0, dw = 0, dh = 0;
    uint32_t is_swap = (w->orientation & 1u) != 0u;
    uint32_t disp_w = is_swap ? copy_h : copy_w;
    uint32_t disp_h = is_swap ? copy_w : copy_h;
    hyd_compute_fit_rect(disp_w, disp_h, w->vk_sc_extent.width, w->vk_sc_extent.height, &dx, &dy, &dw, &dh);
    VkViewport viewport = {
        .x = (float)dx,
        .y = (float)dy,
        .width = (float)dw,
        .height = (float)dh,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    VkRect2D scissor = {
        .offset = { .x = dx, .y = dy },
        .extent = { .width = (uint32_t)dw, .height = (uint32_t)dh },
    };
    w->vk_dp.cmd_set_viewport(cb, 0, 1, &viewport);
    w->vk_dp.cmd_set_scissor(cb, 0, 1, &scissor);
    w->vk_dp.cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, w->vk_nv12_pipe);
    w->vk_dp.cmd_bind_desc_sets(
        cb, VK_PIPELINE_BIND_POINT_GRAPHICS, w->vk_nv12_pl, 0, 1, &w->vk_nv12_ds[slot], 0, NULL);

    int32_t y_off_i, cy_i, crv_i, cgu_i, cgv_i, cbu_i;
    hyd_yuv_coeffs(vi.full_range, vi.bt709, &y_off_i, &cy_i, &crv_i, &cgu_i, &cgv_i, &cbu_i);
    float m00 = 1.0f, m01 = 0.0f, m10 = 0.0f, m11 = 1.0f, oxf = 0.0f, oyf = 0.0f;
    hyd_d4_params(w->orientation, &m00, &m01, &m10, &m11, &oxf, &oyf);
    HydYuvPush push = {
        .y_off = (float)y_off_i,
        .cy = (float)cy_i,
        .crv = (float)crv_i,
        .cgu = (float)cgu_i,
        .cgv = (float)cgv_i,
        .cbu = (float)cbu_i,
        .uv_sx = 1.0f,
        .uv_sy = 1.0f,
        .m00 = m00,
        .m01 = m01,
        .m10 = m10,
        .m11 = m11,
        .ox = oxf,
        .oy = oyf,
        .pad0 = 0.0f,
        .pad1 = 0.0f,
    };
    w->vk_dp.cmd_push_constants(
        cb, w->vk_nv12_pl,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(push), &push);
    w->vk_dp.cmd_draw(cb, 3, 1, 0, 0);
    w->vk_dp.cmd_end_render_pass(cb);

    if (w->vk_dp.end_cmd_buf(cb) != VK_SUCCESS) {
        return -1;
    }
    if (w->vk_dp.reset_fences(w->vk_dev, 1, &fence) != VK_SUCCESS) {
        return -1;
    }

    VkSemaphore wait_sems[2] = { w->vk_img_avail[slot], vi.wait_sem };
    VkPipelineStageFlags wait_stages[2] = {
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
    };
    uint64_t wait_vals[2] = { 0, vi.wait_val };
    VkSemaphore sig_sems[2] = { w->vk_render_done[img_idx], vi.signal_sem };
    uint64_t sig_vals[2] = { 0, vi.signal_val };

    VkTimelineSemaphoreSubmitInfo tl_info = {0};
    tl_info.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tl_info.waitSemaphoreValueCount = 2;
    tl_info.pWaitSemaphoreValues = wait_vals;
    tl_info.signalSemaphoreValueCount = 2;
    tl_info.pSignalSemaphoreValues = sig_vals;

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tl_info;
    si.waitSemaphoreCount = 2;
    si.pWaitSemaphores = wait_sems;
    si.pWaitDstStageMask = wait_stages;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 2;
    si.pSignalSemaphores = sig_sems;

    hyd_vk_shared_lock_q(w->vk_gfx_family);
    VkResult sr = w->vk_dp.queue_submit(w->vk_queue, 1, &si, fence);
    if (sr == VK_SUCCESS) {
        hyd_vkvid_commit_present_signal(dec->vk_direct, vi.out_slot, vi.signal_val);
    }
    if (sr != VK_SUCCESS) {
        hyd_vk_shared_unlock_q(w->vk_gfx_family);
        hyd_vk_reset_fence_signaled(w, slot);
        return -1;
    }

    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &w->vk_render_done[img_idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &w->vk_swapchain;
    pi.pImageIndices = &img_idx;
    VkResult pr = w->vk_dp.queue_present(w->vk_queue, &pi);
    hyd_vk_shared_unlock_q(w->vk_gfx_family);

    if (pr == VK_ERROR_OUT_OF_DATE_KHR) {
        hyd_vk_device_wait_idle(w);
        if (!hyd_vk_create_swapchain(w)) {
            w->vk_need_recreate = 1;
        }
    } else if (pr == VK_SUBOPTIMAL_KHR) {
        w->vk_need_recreate = 1;
    } else if (pr != VK_SUCCESS) {
        return -1;
    }

    w->vk_frame_slot = (slot + 1u) % HYD_VK_MAX_FRAMES;
    return 1;
}

static int hyd_wl_present_vk_zerocopy(HydWaylandWin *w, HydVideoDecoder *dec) {
    if (dec->vk_direct != NULL) {
        return hyd_wl_present_vk_zerocopy_direct(w, dec);
    }
    AVFrame *f = dec->hw_frame;
    if (!w->vk_nv12_ready || !w->vk_uses_shared || !dec->uses_shared_vk ||
        f == NULL || f->format != AV_PIX_FMT_VULKAN || f->hw_frames_ctx == NULL) {
        return 0;
    }
    AVHWFramesContext *fc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    if (fc == NULL || fc->sw_format != AV_PIX_FMT_NV12 || fc->hwctx == NULL) {
        return 0;
    }
    AVVulkanFramesContext *vkfc = (AVVulkanFramesContext *)fc->hwctx;
    AVVkFrame *vkf = (AVVkFrame *)f->data[0];
    if (vkf == NULL || vkf->img[0] == VK_NULL_HANDLE || vkf->img[1] != VK_NULL_HANDLE) {
        return 0;
    }
    if (fc->width <= 0 || fc->height <= 0 || f->width <= 0 || f->height <= 0 ||
        (uint32_t)fc->width > HYD_MAX_DIM || (uint32_t)fc->height > HYD_MAX_DIM) {
        return 0;
    }
    if ((vkfc->img_flags & VK_IMAGE_CREATE_DISJOINT_BIT) != 0) {
        return 0;
    }
    if (vkfc->usage != 0 && (vkfc->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0) {
        return 0;
    }
    if (vkfc->format[0] != VK_FORMAT_UNDEFINED &&
        vkfc->format[0] != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
        return 0;
    }
    uint32_t img_w = (uint32_t)fc->width;
    uint32_t img_h = (uint32_t)fc->height;
    if ((img_w & 1u) != 0 || (img_h & 1u) != 0) {
        return 0;
    }
    if (w->vk_sc_count == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < w->vk_sc_count; i++) {
        if (w->vk_sc_fbs[i] == VK_NULL_HANDLE) {
            return 0;
        }
    }
    uint32_t fw = (uint32_t)f->width;
    uint32_t fh = (uint32_t)f->height;
    if (fw > img_w) fw = img_w;
    if (fh > img_h) fh = img_h;

    uint32_t slot = w->vk_frame_slot;
    VkFence fence = w->vk_fences[slot];
    if (w->vk_dp.wait_for_fences(w->vk_dev, 1, &fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
        return -1;
    }
    if (w->vk_in_flight_frame[slot] != NULL) {
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
    } else {
        w->vk_in_flight_frame[slot] = g_av.av_frame_alloc();
    }
    if (w->vk_in_flight_frame[slot] == NULL) {
        return 0;
    }

    if (vkfc->lock_frame != NULL) {
        vkfc->lock_frame(fc, vkf);
    }
    VkSemaphore pre_sem = vkf->sem[0];
    uint32_t pre_qf = vkf->queue_family[0];
    if (vkfc->unlock_frame != NULL) {
        vkfc->unlock_frame(fc, vkf);
    }
    if (pre_sem == VK_NULL_HANDLE ||
        (pre_qf != VK_QUEUE_FAMILY_IGNORED && pre_qf != w->vk_gfx_family)) {
        return 0;
    }

    if (!hyd_vk_ensure_nv12_slot(w, slot, img_w, img_h)) {
        return 0;
    }
    if (g_av.av_frame_ref(w->vk_in_flight_frame[slot], f) < 0) {
        return 0;
    }

    uint32_t img_idx = 0;
    VkResult ar = w->vk_dp.acquire_next_image(
        w->vk_dev, w->vk_swapchain, 1000000000ull, w->vk_img_avail[slot], VK_NULL_HANDLE, &img_idx);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
        hyd_vk_device_wait_idle(w);
        if (!hyd_vk_create_swapchain(w)) {
            g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
            w->vk_need_recreate = 1;
            return -1;
        }
        int sc_ready = (w->vk_nv12_ready && w->vk_sc_count > 0);
        for (uint32_t i = 0; sc_ready && i < w->vk_sc_count; i++) {
            if (w->vk_sc_fbs[i] == VK_NULL_HANDLE) {
                sc_ready = 0;
            }
        }
        if (!sc_ready) {
            g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
            return 0;
        }
        ar = w->vk_dp.acquire_next_image(
            w->vk_dev, w->vk_swapchain, 1000000000ull, w->vk_img_avail[slot], VK_NULL_HANDLE, &img_idx);
        if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
            g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
            w->vk_need_recreate = 1;
            return 1;
        }
    }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
        return -1;
    }
    if (ar == VK_SUBOPTIMAL_KHR) {
        w->vk_need_recreate = 1;
    }
    if (img_idx >= w->vk_sc_count || w->vk_sc_fbs[img_idx] == VK_NULL_HANDLE) {
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
        return -1;
    }

    if (vkfc->lock_frame != NULL) {
        vkfc->lock_frame(fc, vkf);
    }
    uint32_t src_qf = vkf->queue_family[0];
    if (vkf->sem[0] == VK_NULL_HANDLE ||
        (src_qf != VK_QUEUE_FAMILY_IGNORED && src_qf != w->vk_gfx_family)) {
        if (vkfc->unlock_frame != NULL) vkfc->unlock_frame(fc, vkf);
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
        return -1;
    }

    VkCommandBuffer cb = w->vk_cmd[slot];
    w->vk_dp.reset_cmd_buf(cb, 0);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (w->vk_dp.begin_cmd_buf(cb, &bi) != VK_SUCCESS) {
        if (vkfc->unlock_frame != NULL) vkfc->unlock_frame(fc, vkf);
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
        return -1;
    }

    VkImageSubresourceRange color_range = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };

    VkImageMemoryBarrier pre[2];
    memset(pre, 0, sizeof(pre));
    uint32_t pre_count = 0;
    if (vkf->layout[0] != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        pre[pre_count].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        pre[pre_count].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        pre[pre_count].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        pre[pre_count].oldLayout = vkf->layout[0];
        pre[pre_count].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        pre[pre_count].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[pre_count].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[pre_count].image = vkf->img[0];
        pre[pre_count].subresourceRange = color_range;
        pre_count++;
    }
    pre[pre_count].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[pre_count].srcAccessMask = 0;
    pre[pre_count].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre[pre_count].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    pre[pre_count].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre[pre_count].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[pre_count].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[pre_count].image = w->vk_nv12_img[slot];
    pre[pre_count].subresourceRange = color_range;
    pre_count++;

    w->vk_dp.cmd_pipeline_barrier(
        cb,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, pre_count, pre);

    VkImageCopy copies[2];
    memset(copies, 0, sizeof(copies));
    copies[0].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copies[0].srcSubresource.layerCount = 1;
    copies[0].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copies[0].dstSubresource.layerCount = 1;
    copies[0].extent.width = img_w;
    copies[0].extent.height = img_h;
    copies[0].extent.depth = 1;

    copies[1].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copies[1].srcSubresource.layerCount = 1;
    copies[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copies[1].dstSubresource.layerCount = 1;
    copies[1].extent.width = (img_w + 1u) / 2u;
    copies[1].extent.height = (img_h + 1u) / 2u;
    copies[1].extent.depth = 1;

    w->vk_dp.cmd_copy_image(
        cb,
        vkf->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        w->vk_nv12_img[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        2, copies);

    VkImageMemoryBarrier to_sample = {0};
    to_sample.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_sample.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_sample.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    to_sample.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_sample.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to_sample.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_sample.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_sample.image = w->vk_nv12_img[slot];
    to_sample.subresourceRange = color_range;
    w->vk_dp.cmd_pipeline_barrier(
        cb,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, NULL, 0, NULL, 1, &to_sample);

    VkClearValue clear = { .color = { { 0.0f, 0.0f, 0.0f, 1.0f } } };
    VkRenderPassBeginInfo rpbi = {0};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = w->vk_rp;
    rpbi.framebuffer = w->vk_sc_fbs[img_idx];
    rpbi.renderArea.extent = w->vk_sc_extent;
    rpbi.clearValueCount = 1;
    rpbi.pClearValues = &clear;
    w->vk_dp.cmd_begin_render_pass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    int32_t dx = 0, dy = 0, dw = 0, dh = 0;
    uint32_t is_swap = (w->orientation & 1u) != 0u;
    uint32_t disp_w = is_swap ? fh : fw;
    uint32_t disp_h = is_swap ? fw : fh;
    hyd_compute_fit_rect(disp_w, disp_h, w->vk_sc_extent.width, w->vk_sc_extent.height, &dx, &dy, &dw, &dh);
    VkViewport viewport = {
        .x = (float)dx,
        .y = (float)dy,
        .width = (float)dw,
        .height = (float)dh,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    VkRect2D scissor = {
        .offset = { .x = dx, .y = dy },
        .extent = { .width = (uint32_t)dw, .height = (uint32_t)dh },
    };
    w->vk_dp.cmd_set_viewport(cb, 0, 1, &viewport);
    w->vk_dp.cmd_set_scissor(cb, 0, 1, &scissor);
    w->vk_dp.cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, w->vk_nv12_pipe);
    w->vk_dp.cmd_bind_desc_sets(
        cb, VK_PIPELINE_BIND_POINT_GRAPHICS, w->vk_nv12_pl, 0, 1, &w->vk_nv12_ds[slot], 0, NULL);

    int full_range = (f->color_range == AVCOL_RANGE_JPEG);
    int bt709 = (f->colorspace == AVCOL_SPC_BT709);
    int32_t y_off_i, cy_i, crv_i, cgu_i, cgv_i, cbu_i;
    hyd_yuv_coeffs(full_range, bt709, &y_off_i, &cy_i, &crv_i, &cgu_i, &cgv_i, &cbu_i);
    float m00 = 1.0f, m01 = 0.0f, m10 = 0.0f, m11 = 1.0f, ox = 0.0f, oy = 0.0f;
    hyd_d4_params(w->orientation, &m00, &m01, &m10, &m11, &ox, &oy);
    HydYuvPush push = {
        .y_off = (float)y_off_i,
        .cy = (float)cy_i,
        .crv = (float)crv_i,
        .cgu = (float)cgu_i,
        .cgv = (float)cgv_i,
        .cbu = (float)cbu_i,
        .uv_sx = (float)fw / (float)img_w,
        .uv_sy = (float)fh / (float)img_h,
        .m00 = m00,
        .m01 = m01,
        .m10 = m10,
        .m11 = m11,
        .ox = ox,
        .oy = oy,
        .pad0 = 0.0f,
        .pad1 = 0.0f,
    };
    w->vk_dp.cmd_push_constants(
        cb, w->vk_nv12_pl,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(push), &push);
    w->vk_dp.cmd_draw(cb, 3, 1, 0, 0);
    w->vk_dp.cmd_end_render_pass(cb);

    if (w->vk_dp.end_cmd_buf(cb) != VK_SUCCESS) {
        if (vkfc->unlock_frame != NULL) vkfc->unlock_frame(fc, vkf);
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
        return -1;
    }

    if (w->vk_dp.reset_fences(w->vk_dev, 1, &fence) != VK_SUCCESS) {
        if (vkfc->unlock_frame != NULL) vkfc->unlock_frame(fc, vkf);
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
        return -1;
    }

    VkSemaphore wait_sems[2] = { w->vk_img_avail[slot], vkf->sem[0] };
    VkPipelineStageFlags wait_stages[2] = {
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
    };
    uint64_t wait_vals[2] = { 0, vkf->sem_value[0] };
    uint32_t nb_wait = 2;

    uint64_t next_sem_val = vkf->sem_value[0] + 1ull;
    VkSemaphore sig_sems[2] = { w->vk_render_done[img_idx], vkf->sem[0] };
    uint64_t sig_vals[2] = { 0, next_sem_val };
    uint32_t nb_sig = 2;

    VkTimelineSemaphoreSubmitInfo tl_info = {0};
    tl_info.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tl_info.waitSemaphoreValueCount = nb_wait;
    tl_info.pWaitSemaphoreValues = wait_vals;
    tl_info.signalSemaphoreValueCount = nb_sig;
    tl_info.pSignalSemaphoreValues = sig_vals;

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tl_info;
    si.waitSemaphoreCount = nb_wait;
    si.pWaitSemaphores = wait_sems;
    si.pWaitDstStageMask = wait_stages;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = nb_sig;
    si.pSignalSemaphores = sig_sems;

    hyd_vk_shared_lock_q(w->vk_gfx_family);
    VkResult sr = w->vk_dp.queue_submit(w->vk_queue, 1, &si, fence);
    if (sr == VK_SUCCESS) {
        vkf->layout[0] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkf->access[0] = VK_ACCESS_TRANSFER_READ_BIT;
        vkf->sem_value[0] = next_sem_val;
    }
    if (vkfc->unlock_frame != NULL) {
        vkfc->unlock_frame(fc, vkf);
    }
    if (sr != VK_SUCCESS) {
        hyd_vk_shared_unlock_q(w->vk_gfx_family);
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
        hyd_vk_reset_fence_signaled(w, slot);
        return -1;
    }

    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &w->vk_render_done[img_idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &w->vk_swapchain;
    pi.pImageIndices = &img_idx;
    VkResult pr = w->vk_dp.queue_present(w->vk_queue, &pi);
    hyd_vk_shared_unlock_q(w->vk_gfx_family);

    if (pr == VK_ERROR_OUT_OF_DATE_KHR) {
        hyd_vk_device_wait_idle(w);
        if (!hyd_vk_create_swapchain(w)) {
            w->vk_need_recreate = 1;
        }
    } else if (pr == VK_SUBOPTIMAL_KHR) {
        w->vk_need_recreate = 1;
    } else if (pr != VK_SUCCESS) {
        return -1;
    }

    w->vk_frame_slot = (slot + 1u) % HYD_VK_MAX_FRAMES;
    return 1;
}

static int hyd_wl_present_vk(HydWaylandWin *w, HydVideoDecoder *dec) {
    if (w->vk_need_recreate) {
        hyd_vk_device_wait_idle(w);
        if (!hyd_vk_create_swapchain(w)) {
            return -1;
        }
    }

    if (dec->hw_direct_vk && dec->uses_shared_vk && w->vk_uses_shared && w->vk_nv12_ready) {
        int zc = hyd_wl_present_vk_zerocopy(w, dec);
        if (zc != 0) {
            return zc > 0 ? 0 : -1;
        }
    }

    uint32_t fw = 0, fh = 0;
    const AVFrame *sw = NULL;
    if (dec->vk_direct != NULL) {
        if (hyd_vdec_ensure_direct_nv12(dec) < 0) {
            return -1;
        }
        fw = dec->direct_info.disp_w;
        fh = dec->direct_info.disp_h;
        if (fw == 0 || fh == 0 || fw > HYD_MAX_DIM || fh > HYD_MAX_DIM) {
            return -1;
        }
    } else {
        sw = hyd_vdec_ensure_sw_frame(dec);
        if (sw == NULL) {
            return -1;
        }
        int frame_w = sw->width;
        int frame_h = sw->height;
        if (frame_w <= 0 || frame_h <= 0 ||
            (uint32_t)frame_w > HYD_MAX_DIM || (uint32_t)frame_h > HYD_MAX_DIM) {
            return -1;
        }
        fw = (uint32_t)frame_w;
        fh = (uint32_t)frame_h;
    }
    uint32_t fstride = fw * 4u;
    size_t fbytes = (size_t)fstride * (size_t)fh;
    uint32_t orient = w->orientation;
    uint32_t is_swap = (orient & 1u) != 0u;
    uint32_t out_w = is_swap ? fh : fw;
    uint32_t out_h = is_swap ? fw : fh;
    uint32_t out_stride = out_w * 4u;

    uint32_t slot = w->vk_frame_slot;
    VkFence fence = w->vk_fences[slot];
    if (w->vk_dp.wait_for_fences(w->vk_dev, 1, &fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
        return -1;
    }
    if (w->vk_in_flight_frame[slot] != NULL && g_av.ok) {
        g_av.av_frame_unref(w->vk_in_flight_frame[slot]);
    }

    /* Prepare per-slot staging/upload resources and convert frame BEFORE acquire_next_image. */
    if (!hyd_vk_ensure_staging(w, slot, fbytes) || !hyd_vk_ensure_upload_img(w, slot, out_w, out_h)) {
        return -1;
    }
    if (orient == 0u) {
        int crc = (dec->vk_direct != NULL)
            ? hyd_convert_nv12_planes_to_bgra(
                dec->direct_nv12_buf, (int)fw,
                dec->direct_nv12_buf + (size_t)fw * (size_t)fh, (int)(((fw + 1u) / 2u) * 2u),
                (uint8_t *)w->vk_staging_map[slot], fstride, (int)fw, (int)fh,
                dec->direct_info.full_range, dec->direct_info.bt709)
            : hyd_convert_frame_to_bgra(sw, (uint8_t *)w->vk_staging_map[slot], fstride);
        if (crc < 0) {
            return -1;
        }
    } else {
        if (w->rot_scratch_cap < fbytes) {
            uint8_t *nb = (uint8_t *)realloc(w->rot_scratch, fbytes);
            if (nb == NULL) {
                return -1;
            }
            w->rot_scratch = nb;
            w->rot_scratch_cap = fbytes;
        }
        int crc = (dec->vk_direct != NULL)
            ? hyd_convert_nv12_planes_to_bgra(
                dec->direct_nv12_buf, (int)fw,
                dec->direct_nv12_buf + (size_t)fw * (size_t)fh, (int)(((fw + 1u) / 2u) * 2u),
                w->rot_scratch, fstride, (int)fw, (int)fh,
                dec->direct_info.full_range, dec->direct_info.bt709)
            : hyd_convert_frame_to_bgra(sw, w->rot_scratch, fstride);
        if (crc < 0) {
            return -1;
        }
        hyd_rotate_bgra(w->rot_scratch, fw, fh, fstride, orient,
                        (uint8_t *)w->vk_staging_map[slot], out_stride);
    }

    uint32_t img_idx = 0;
    VkResult ar = w->vk_dp.acquire_next_image(
        w->vk_dev, w->vk_swapchain, 1000000000ull, w->vk_img_avail[slot], VK_NULL_HANDLE, &img_idx);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
        hyd_vk_device_wait_idle(w);
        if (!hyd_vk_create_swapchain(w)) {
            w->vk_need_recreate = 1;
            return -1;
        }
        ar = w->vk_dp.acquire_next_image(
            w->vk_dev, w->vk_swapchain, 1000000000ull, w->vk_img_avail[slot], VK_NULL_HANDLE, &img_idx);
        if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
            w->vk_need_recreate = 1;
            return 0;
        }
    }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
        return -1;
    }
    if (ar == VK_SUBOPTIMAL_KHR) {
        w->vk_need_recreate = 1;
    }

    VkCommandBuffer cb = w->vk_cmd[slot];
    w->vk_dp.reset_cmd_buf(cb, 0);

    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (w->vk_dp.begin_cmd_buf(cb, &bi) != VK_SUCCESS) {
        return -1;
    }

    VkImage sc_img = w->vk_sc_images[img_idx];
    VkImageSubresourceRange range = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };

    VkImageMemoryBarrier barriers[2];
    memset(barriers, 0, sizeof(barriers));
    /* Upload image: UNDEFINED -> TRANSFER_DST_OPTIMAL */
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = 0;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].image = w->vk_upload_img[slot];
    barriers[0].subresourceRange = range;
    /* Swapchain image: UNDEFINED -> TRANSFER_DST_OPTIMAL */
    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].srcAccessMask = 0;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].image = sc_img;
    barriers[1].subresourceRange = range;

    w->vk_dp.cmd_pipeline_barrier(
        cb,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, 2, barriers);

    VkBufferImageCopy region = {0};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = out_w;
    region.imageExtent.height = out_h;
    region.imageExtent.depth = 1;
    w->vk_dp.cmd_copy_buf_to_img(
        cb, w->vk_staging_buf[slot], w->vk_upload_img[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    int32_t dx = 0, dy = 0, dw = 0, dh = 0;
    hyd_compute_fit_rect(out_w, out_h, w->vk_sc_extent.width, w->vk_sc_extent.height, &dx, &dy, &dw, &dh);
    int full_cover = (dx == 0 && dy == 0 &&
                      dw == (int32_t)w->vk_sc_extent.width &&
                      dh == (int32_t)w->vk_sc_extent.height);

    if (!full_cover) {
        VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
        w->vk_dp.cmd_clear_color_image(
            cb, sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    }

    /* Upload image: TRANSFER_DST -> TRANSFER_SRC, and serialize swapchain clear -> blit if cleared. */
    VkImageMemoryBarrier mid_barriers[2];
    memset(mid_barriers, 0, sizeof(mid_barriers));
    mid_barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    mid_barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mid_barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    mid_barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    mid_barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    mid_barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mid_barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mid_barriers[0].image = w->vk_upload_img[slot];
    mid_barriers[0].subresourceRange = range;

    uint32_t mid_count = 1;
    if (!full_cover) {
        mid_barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        mid_barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mid_barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mid_barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        mid_barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        mid_barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mid_barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mid_barriers[1].image = sc_img;
        mid_barriers[1].subresourceRange = range;
        mid_count = 2;
    }

    w->vk_dp.cmd_pipeline_barrier(
        cb,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, mid_count, mid_barriers);

    VkImageBlit blit = {0};
    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.srcOffsets[1].x = (int32_t)out_w;
    blit.srcOffsets[1].y = (int32_t)out_h;
    blit.srcOffsets[1].z = 1;
    blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.dstSubresource.layerCount = 1;
    blit.dstOffsets[0].x = dx;
    blit.dstOffsets[0].y = dy;
    blit.dstOffsets[1].x = dx + dw;
    blit.dstOffsets[1].y = dy + dh;
    blit.dstOffsets[1].z = 1;

    w->vk_dp.cmd_blit_image(
        cb,
        w->vk_upload_img[slot], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1, &blit, VK_FILTER_LINEAR);

    /* Swapchain image: TRANSFER_DST -> PRESENT_SRC_KHR */
    VkImageMemoryBarrier to_present = {0};
    to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_present.image = sc_img;
    to_present.subresourceRange = range;
    w->vk_dp.cmd_pipeline_barrier(
        cb,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0, 0, NULL, 0, NULL, 1, &to_present);

    if (w->vk_dp.end_cmd_buf(cb) != VK_SUCCESS) {
        return -1;
    }

    if (w->vk_dp.reset_fences(w->vk_dev, 1, &fence) != VK_SUCCESS) {
        return -1;
    }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &w->vk_img_avail[slot];
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &w->vk_render_done[img_idx];

    if (w->vk_uses_shared) hyd_vk_shared_lock_q(w->vk_gfx_family);
    if (w->vk_dp.queue_submit(w->vk_queue, 1, &si, fence) != VK_SUCCESS) {
        if (w->vk_uses_shared) hyd_vk_shared_unlock_q(w->vk_gfx_family);
        hyd_vk_reset_fence_signaled(w, slot);
        return -1;
    }

    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &w->vk_render_done[img_idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &w->vk_swapchain;
    pi.pImageIndices = &img_idx;

    VkResult pr = w->vk_dp.queue_present(w->vk_queue, &pi);
    if (w->vk_uses_shared) hyd_vk_shared_unlock_q(w->vk_gfx_family);
    if (pr == VK_ERROR_OUT_OF_DATE_KHR) {
        hyd_vk_device_wait_idle(w);
        if (!hyd_vk_create_swapchain(w)) {
            w->vk_need_recreate = 1;
        }
    } else if (pr == VK_SUBOPTIMAL_KHR) {
        w->vk_need_recreate = 1;
    } else if (pr != VK_SUCCESS) {
        return -1;
    }

    w->vk_frame_slot = (slot + 1u) % HYD_VK_MAX_FRAMES;
    return 0;
}

static int hyd_wl_present_shm(HydWaylandWin *w, HydVideoDecoder *dec) {
    uint8_t *src = NULL;
    uint32_t sw = 0, sh = 0, sstride = 0;
    if (hyd_vdec_get_bgra((uint64_t)(uintptr_t)dec, &src, &sw, &sh, &sstride) < 0) {
        return -1;
    }
    uint32_t dw = w->width > 0 ? w->width : sw;
    uint32_t dh = w->height > 0 ? w->height : sh;
    HydShmBuf *sb = &w->shm_bufs[w->shm_idx];
    if (sb->busy) {
        uint32_t alt = 1u - w->shm_idx;
        if (w->shm_bufs[alt].busy) {
            return 0;
        }
        sb = &w->shm_bufs[alt];
        w->shm_idx = alt;
    }
    if (hyd_shm_ensure_buf(w, sb, dw, dh) < 0) {
        return -1;
    }
    memset(sb->map, 0, sb->size);

    uint32_t orient = w->orientation;
    uint32_t is_swap = (orient & 1u) != 0u;
    uint32_t out_w = is_swap ? sh : sw;
    uint32_t out_h = is_swap ? sw : sh;
    int32_t ox = 0, oy = 0, rw = 0, rh = 0;
    hyd_compute_fit_rect(out_w, out_h, dw, dh, &ox, &oy, &rw, &rh);
    for (int32_t y = 0; y < rh; y++) {
        uint32_t oy_i = ((uint32_t)y * out_h) / (uint32_t)rh;
        uint8_t *drow = sb->map + (size_t)(oy + y) * (size_t)sb->stride + (size_t)ox * 4u;
        if (orient == 0u) {
            const uint8_t *srow = src + (size_t)oy_i * (size_t)sstride;
            for (int32_t x = 0; x < rw; x++) {
                uint32_t sx = ((uint32_t)x * sw) / (uint32_t)rw;
                memcpy(drow + (size_t)x * 4u, srow + (size_t)sx * 4u, 4u);
            }
        } else {
            for (int32_t x = 0; x < rw; x++) {
                uint32_t ox_i = ((uint32_t)x * out_w) / (uint32_t)rw;
                uint32_t sx = 0u, sy = 0u;
                hyd_d4_map_src(orient, sw, sh, ox_i, oy_i, &sx, &sy);
                memcpy(drow + (size_t)x * 4u,
                       src + (size_t)sy * (size_t)sstride + (size_t)sx * 4u,
                       4u);
            }
        }
    }

    sb->busy = 1;
    wl_surface_attach(w->surface, sb->buffer, 0, 0);
    wl_surface_damage_buffer(w->surface, 0, 0, (int32_t)dw, (int32_t)dh);
    wl_surface_commit(w->surface);
    wl_display_flush(w->display);
    w->shm_idx = 1u - w->shm_idx;
    return 0;
}

uint64_t hyd_wl_prepare_ex(
    int32_t borderless,
    uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    HydWaylandWin *w = (HydWaylandWin *)calloc(1, sizeof(*w));
    if (w == NULL) {
        return 0;
    }
    w->shm_bufs[0].fd = -1;
    w->shm_bufs[1].fd = -1;
    for (int i = 0; i < HYD_CSD_PART_COUNT; i++) {
        w->csd.parts[i].bufs[0].fd = -1;
        w->csd.parts[i].bufs[1].fd = -1;
    }
    w->scale_120 = 120u;
    w->output_scale = 1;
    w->csd.activated = 1;
    hyd_csd_set_title_buf(w, "hydraulics");
    w->borderless = borderless ? 1 : 0;
    w->decor_mode = HYD_DECOR_NONE;
    w->mapped = 0;

    w->display = wl_display_connect(NULL);
    if (w->display == NULL) {
        hyd_wl_close((uint64_t)(uintptr_t)w);
        return 0;
    }
    w->registry = wl_display_get_registry(w->display);
    if (w->registry == NULL) {
        hyd_wl_close((uint64_t)(uintptr_t)w);
        return 0;
    }
    wl_registry_add_listener(w->registry, &g_registry_listener, w);
    wl_display_roundtrip(w->display);

    if (w->compositor == NULL || w->wm_base == NULL) {
        hyd_wl_close((uint64_t)(uintptr_t)w);
        return 0;
    }

    if (w->data_dev_mgr != NULL && w->seat != NULL) {
        w->data_device = wl_data_device_manager_get_data_device(w->data_dev_mgr, w->seat);
        if (w->data_device != NULL) {
            wl_data_device_add_listener(w->data_device, &g_data_dev_listener, w);
        }
    }

    w->surface = wl_compositor_create_surface(w->compositor);
    if (w->surface == NULL) {
        hyd_wl_close((uint64_t)(uintptr_t)w);
        return 0;
    }
    wl_surface_add_listener(w->surface, &g_wl_surface_listener, w);
    if (w->viewporter != NULL) {
        w->viewport = wp_viewporter_get_viewport(w->viewporter, w->surface);
    }
    if (w->frac_scale_mgr != NULL) {
        w->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(
            w->frac_scale_mgr, w->surface);
        if (w->frac_scale != NULL) {
            wp_fractional_scale_v1_add_listener(w->frac_scale, &g_frac_scale_listener, w);
        }
    }

    const char *use_ld_env = getenv("HYDRAULICS_USE_LIBDECOR");
    int force_libdecor = (use_ld_env != NULL && strcmp(use_ld_env, "1") == 0);
    int want_libdecor = 0;
    if (!w->borderless) {
        if (w->xdg_decor_mgr != NULL) {
            w->decor_mode = HYD_DECOR_SSD;
        } else if (force_libdecor && hyd_libdecor_load()) {
            want_libdecor = 1;
        } else if (w->subcompositor != NULL && w->shm != NULL) {
            w->decor_mode = HYD_DECOR_CSD_NATIVE;
        } else if (hyd_libdecor_load()) {
            want_libdecor = 1;
        } else {
            w->decor_mode = HYD_DECOR_NONE;
        }
    }

    if (want_libdecor) {
        w->decor = g_ld.new_ctx(w->display, &g_decor_iface);
        if (w->decor != NULL) {
            w->decor_frame = g_ld.decorate(w->decor, w->surface, &g_decor_frame_iface, w);
            if (w->decor_frame != NULL) {
                w->decor_mode = HYD_DECOR_LIBDECOR;
                g_ld.frame_set_app_id(w->decor_frame, "hydraulics");
                g_ld.frame_set_title(w->decor_frame, "hydraulics");
                g_ld.frame_map(w->decor_frame);
                wl_display_flush(w->display);
                /* Drive libdecor-gtk's initial configure/theme init now so it
                 * overlaps with Android ART boot while keeping the surface
                 * unmapped (no buffer attached) until the first Vulkan present. */
                uint64_t cfg_deadline = hyd_now_us() + 200000ull;
                while (!w->decor_configured && hyd_now_us() < cfg_deadline) {
                    int dr = g_ld.dispatch(w->decor, 10);
                    if (dr < 0 && dr != -EINTR) {
                        break;
                    }
                }
            } else {
                g_ld.unref(w->decor);
                w->decor = NULL;
                w->decor_mode = (w->subcompositor != NULL && w->shm != NULL)
                    ? HYD_DECOR_CSD_NATIVE : HYD_DECOR_NONE;
            }
        } else {
            w->decor_mode = (w->subcompositor != NULL && w->shm != NULL)
                ? HYD_DECOR_CSD_NATIVE : HYD_DECOR_NONE;
        }
    }

    if (w->decor_frame == NULL) {
        w->xdg_surface = xdg_wm_base_get_xdg_surface(w->wm_base, w->surface);
        if (w->xdg_surface != NULL) {
            xdg_surface_add_listener(w->xdg_surface, &g_xdg_surface_listener, w);
            w->xdg_toplevel = xdg_surface_get_toplevel(w->xdg_surface);
            if (w->xdg_toplevel != NULL) {
                xdg_toplevel_add_listener(w->xdg_toplevel, &g_toplevel_listener, w);
                xdg_toplevel_set_app_id(w->xdg_toplevel, "hydraulics");
                xdg_toplevel_set_title(w->xdg_toplevel, "hydraulics");
                if (w->decor_mode == HYD_DECOR_SSD && w->xdg_decor_mgr != NULL) {
                    w->xdg_decor = hyd_zxdg_decor_mgr_get_toplevel_decoration(
                        w->xdg_decor_mgr, w->xdg_toplevel);
                    if (w->xdg_decor != NULL) {
                        hyd_zxdg_toplevel_decor_add_listener(
                            w->xdg_decor, &g_xdg_decor_listener, w);
                        hyd_zxdg_toplevel_decor_set_mode(
                            w->xdg_decor, HYD_ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
                    } else {
                        w->decor_mode = (w->subcompositor != NULL && w->shm != NULL)
                            ? HYD_DECOR_CSD_NATIVE : HYD_DECOR_NONE;
                    }
                }
                if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
                    xdg_toplevel_set_min_size(
                        w->xdg_toplevel,
                        HYD_CSD_MIN_CONTENT_W,
                        HYD_CSD_MIN_CONTENT_H + HYD_CSD_TITLE_H);
                }
                wl_surface_commit(w->surface);
                wl_display_flush(w->display);
            } else {
                xdg_surface_destroy(w->xdg_surface);
                w->xdg_surface = NULL;
            }
        }
    }

    if (hyd_vk_init_for_wayland_premap(w)) {
        w->present_backend = HYD_PRESENT_VULKAN_WAYLAND;
    } else if (w->shm != NULL) {
        w->present_backend = HYD_PRESENT_WAYLAND_SHM;
    } else {
        hyd_wl_close((uint64_t)(uintptr_t)w);
        return 0;
    }

    if (out_present_backend != NULL) {
        *out_present_backend = w->present_backend;
    }
    return (uint64_t)(uintptr_t)w;
}

static int hyd_wl_wait_xdg_configure(HydWaylandWin *w, uint64_t timeout_us) {
    if (w->xdg_configured) {
        return 1;
    }
    uint64_t deadline = hyd_now_us() + timeout_us;
    while (!w->xdg_configured) {
        uint64_t now = hyd_now_us();
        if (now >= deadline) {
            break;
        }
        if (wl_display_dispatch_pending(w->display) < 0) {
            return 0;
        }
        if (w->xdg_configured) {
            return 1;
        }
        if (wl_display_prepare_read(w->display) != 0) {
            continue;
        }
        int flush_rc = wl_display_flush(w->display);
        if (flush_rc < 0 && errno != EAGAIN) {
            wl_display_cancel_read(w->display);
            return 0;
        }
        uint64_t rem_us = deadline - now;
        int wait_ms = (int)((rem_us + 999ull) / 1000ull);
        if (wait_ms > 20) {
            wait_ms = 20;
        }
        short events = (short)(POLLIN | ((flush_rc < 0 && errno == EAGAIN) ? POLLOUT : 0));
        struct pollfd pfd = {
            .fd = wl_display_get_fd(w->display),
            .events = events,
            .revents = 0,
        };
        int pr = poll(&pfd, 1, wait_ms);
        if (pr > 0 && (pfd.revents & POLLIN) != 0) {
            if (wl_display_read_events(w->display) < 0) {
                return 0;
            }
            if (wl_display_dispatch_pending(w->display) < 0) {
                return 0;
            }
        } else {
            wl_display_cancel_read(w->display);
            if (pr < 0 && errno != EINTR) {
                return 0;
            }
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return 0;
            }
        }
    }
    return w->xdg_configured ? 1 : 0;
}

int32_t hyd_wl_map(
    uint64_t handle,
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || w->display == NULL || w->surface == NULL ||
        w->mapped || width > HYD_MAX_DIM || height > HYD_MAX_DIM) {
        return -1;
    }

    uint32_t req_w = width > 0u ? width : 640u;
    uint32_t req_h = height > 0u ? height : 360u;
    if (!(w->decor_mode == HYD_DECOR_CSD_NATIVE && w->xdg_configured &&
          w->last_cfg_has_size && w->width > 0u && w->height > 0u)) {
        w->width = req_w;
        w->height = req_h;
    }
    hyd_wl_update_viewport(w);
    hyd_csd_set_title_buf(w, title);

    if (w->decor_frame == NULL && w->xdg_toplevel == NULL &&
        !w->borderless && w->decor != NULL) {
        w->decor_frame = g_ld.decorate(w->decor, w->surface, &g_decor_frame_iface, w);
        if (w->decor_frame != NULL) {
            w->decor_mode = HYD_DECOR_LIBDECOR;
            g_ld.frame_set_app_id(w->decor_frame, "hydraulics");
            g_ld.frame_map(w->decor_frame);
        } else {
            g_ld.unref(w->decor);
            w->decor = NULL;
        }
    }

    if (w->decor_frame != NULL) {
        g_ld.frame_set_title(w->decor_frame, title != NULL ? title : "hydraulics");
        int min_w = w->width < 160u ? (int)w->width : 160;
        int min_h = w->height < 160u ? (int)w->height : 160;
        g_ld.frame_set_min_content_size(w->decor_frame, min_w, min_h);
        if (!w->decor_configured) {
            uint64_t deadline = hyd_now_us() + 200000ull;
            while (!w->decor_configured && hyd_now_us() < deadline) {
                int dr = g_ld.dispatch(w->decor, 10);
                if (dr < 0 && dr != -EINTR) {
                    break;
                }
            }
            if (!w->decor_configured) {
                return -1;
            }
        } else {
            struct libdecor_state *state = g_ld.state_new((int)w->width, (int)w->height);
            if (state != NULL) {
                g_ld.frame_commit(w->decor_frame, state, NULL);
                g_ld.state_free(state);
            }
            wl_display_flush(w->display);
        }
    } else {
        if (w->xdg_surface == NULL) {
            w->xdg_surface = xdg_wm_base_get_xdg_surface(w->wm_base, w->surface);
            if (w->xdg_surface == NULL) {
                return -1;
            }
            w->xdg_configured = 0;
            xdg_surface_add_listener(w->xdg_surface, &g_xdg_surface_listener, w);
        }
        if (w->xdg_toplevel == NULL) {
            w->xdg_toplevel = xdg_surface_get_toplevel(w->xdg_surface);
            if (w->xdg_toplevel == NULL) {
                xdg_surface_destroy(w->xdg_surface);
                w->xdg_surface = NULL;
                w->xdg_configured = 0;
                return -1;
            }
            xdg_toplevel_add_listener(w->xdg_toplevel, &g_toplevel_listener, w);
            xdg_toplevel_set_app_id(w->xdg_toplevel, "hydraulics");
            xdg_toplevel_set_title(w->xdg_toplevel, w->csd.title);
            if (w->decor_mode == HYD_DECOR_SSD && w->xdg_decor_mgr != NULL && w->xdg_decor == NULL) {
                w->xdg_decor = hyd_zxdg_decor_mgr_get_toplevel_decoration(
                    w->xdg_decor_mgr, w->xdg_toplevel);
                if (w->xdg_decor != NULL) {
                    hyd_zxdg_toplevel_decor_add_listener(
                        w->xdg_decor, &g_xdg_decor_listener, w);
                    hyd_zxdg_toplevel_decor_set_mode(
                        w->xdg_decor, HYD_ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
                } else {
                    w->decor_mode = (w->subcompositor != NULL && w->shm != NULL)
                        ? HYD_DECOR_CSD_NATIVE : HYD_DECOR_NONE;
                }
            }
            if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
                xdg_toplevel_set_min_size(
                    w->xdg_toplevel,
                    HYD_CSD_MIN_CONTENT_W,
                    HYD_CSD_MIN_CONTENT_H + HYD_CSD_TITLE_H);
            }
            wl_surface_commit(w->surface);
        } else {
            xdg_toplevel_set_title(w->xdg_toplevel, w->csd.title);
        }
        if (!w->xdg_configured) {
            if (!hyd_wl_wait_xdg_configure(w, 200000ull)) {
                return -1;
            }
        }
        int prev_decor_mode = w->decor_mode;
        if (hyd_wl_apply_decor_mode(w) &&
            prev_decor_mode == HYD_DECOR_SSD &&
            w->decor_mode == HYD_DECOR_CSD_NATIVE &&
            w->last_cfg_has_size) {
            hyd_csd_configure_content_size(
                w->width, w->height, 1, w->csd.fullscreen, &w->width, &w->height);
            hyd_wl_update_viewport(w);
        }
        if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
            if (hyd_csd_create_subsurfaces(w)) {
                (void)hyd_csd_sync_ex(w, 0);
                (void)hyd_csd_update_geometry(w);
            } else {
                w->decor_mode = HYD_DECOR_NONE;
                if (w->xdg_toplevel != NULL) {
                    xdg_toplevel_set_min_size(w->xdg_toplevel, 0, 0);
                }
            }
        }
        wl_display_flush(w->display);
    }

    if (w->vk_dev != VK_NULL_HANDLE) {
        if (hyd_vk_create_swapchain(w)) {
            w->present_backend = HYD_PRESENT_VULKAN_WAYLAND;
        } else if (w->shm != NULL) {
            hyd_vk_destroy(w);
            w->present_backend = HYD_PRESENT_WAYLAND_SHM;
        } else {
            hyd_vk_destroy(w);
            return -1;
        }
    } else if (w->shm != NULL) {
        w->present_backend = HYD_PRESENT_WAYLAND_SHM;
    } else {
        return -1;
    }

    w->mapped = 1;
    if (w->width != req_w || w->height != req_h) {
        HydInputEvent ev = {0};
        ev.kind = HYD_EV_RESIZE;
        ev.x = (int32_t)w->width;
        ev.y = (int32_t)w->height;
        hyd_ev_push(w, &ev);
    }
    if (out_present_backend != NULL) {
        *out_present_backend = w->present_backend;
    }
    return 0;
}

uint64_t hyd_wl_open_ex(
    const char *title,
    uint32_t width,
    uint32_t height,
    int32_t borderless,
    uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    if (width > HYD_MAX_DIM || height > HYD_MAX_DIM) {
        return 0;
    }
    uint64_t h = hyd_wl_prepare_ex(borderless, out_present_backend);
    if (h == 0) {
        return 0;
    }
    if (hyd_wl_map(h, title, width, height, out_present_backend) < 0) {
        hyd_wl_close(h);
        if (out_present_backend != NULL) {
            *out_present_backend = HYD_PRESENT_NONE;
        }
        return 0;
    }
    return h;
}

uint64_t hyd_wl_open(
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t *out_present_backend) {
    return hyd_wl_open_ex(title, width, height, 0, out_present_backend);
}

int32_t hyd_wl_get_fd(uint64_t handle) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || w->display == NULL) {
        return -1;
    }
    if (w->decor != NULL) {
        int dfd = g_ld.get_fd(w->decor);
        if (dfd >= 0) {
            return dfd;
        }
    }
    return wl_display_get_fd(w->display);
}

int32_t hyd_wl_is_suspended(uint64_t handle) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL) {
        return 0;
    }
    return w->suspended ? 1 : 0;
}

int32_t hyd_wl_self_test_suspended(void) {
    if (hyd_wl_is_suspended(0) != 0) {
        return -1;
    }
    HydWaylandWin w;
    memset(&w, 0, sizeof(w));
    uint64_t wh = (uint64_t)(uintptr_t)&w;
    if (hyd_wl_is_suspended(wh) != 0) {
        return -2;
    }

    /* NULL states leaves pending_has_states clear and suspended false. */
    on_toplevel_configure(&w, NULL, 0, 0, NULL);
    if (w.pending_has_states != 0 || hyd_wl_is_suspended(wh) != 0) {
        return -3;
    }

    /* Empty states array clears suspended. */
    struct wl_array arr = { .size = 0u, .alloc = 0u, .data = NULL };
    on_toplevel_configure(&w, NULL, 0, 0, &arr);
    int state_changed = 0;
    int fs_changed = 0;
    hyd_wl_commit_pending_states(&w, &state_changed, &fs_changed);
    if (hyd_wl_is_suspended(wh) != 0 || state_changed != 0 || fs_changed != 0) {
        return -4;
    }

    /* Active + maximized does not set suspended. */
    uint32_t st_active[] = { XDG_TOPLEVEL_STATE_ACTIVATED, XDG_TOPLEVEL_STATE_MAXIMIZED };
    arr.data = st_active;
    arr.size = sizeof(st_active);
    arr.alloc = sizeof(st_active);
    on_toplevel_configure(&w, NULL, 0, 0, &arr);
    state_changed = 0;
    fs_changed = 0;
    hyd_wl_commit_pending_states(&w, &state_changed, &fs_changed);
    if (hyd_wl_is_suspended(wh) != 0 || w.csd.activated != 1 || w.csd.maximized != 1 || state_changed != 1) {
        return -5;
    }

    /* SUSPENDED must not apply until configure commit, and must not flag CSD redraw. */
    uint32_t st_susp[] = {
        XDG_TOPLEVEL_STATE_ACTIVATED,
        XDG_TOPLEVEL_STATE_MAXIMIZED,
        XDG_TOPLEVEL_STATE_SUSPENDED,
    };
    arr.data = st_susp;
    arr.size = sizeof(st_susp);
    arr.alloc = sizeof(st_susp);
    on_toplevel_configure(&w, NULL, 0, 0, &arr);
    if (hyd_wl_is_suspended(wh) != 0) {
        return -6;
    }
    state_changed = 0;
    fs_changed = 0;
    hyd_wl_commit_pending_states(&w, &state_changed, &fs_changed);
    if (hyd_wl_is_suspended(wh) != 1 || state_changed != 0 || fs_changed != 0) {
        return -7;
    }

    /* Remaining suspended while entering fullscreen updates fullscreen flag. */
    uint32_t st_susp_fs[] = {
        XDG_TOPLEVEL_STATE_FULLSCREEN,
        XDG_TOPLEVEL_STATE_SUSPENDED,
    };
    arr.data = st_susp_fs;
    arr.size = sizeof(st_susp_fs);
    arr.alloc = sizeof(st_susp_fs);
    on_toplevel_configure(&w, NULL, 0, 0, &arr);
    state_changed = 0;
    fs_changed = 0;
    hyd_wl_commit_pending_states(&w, &state_changed, &fs_changed);
    if (hyd_wl_is_suspended(wh) != 1 || w.csd.fullscreen != 1 || fs_changed != 1) {
        return -8;
    }

    /* Dropping SUSPENDED resumes without flipping suspended before commit. */
    uint32_t st_resume[] = { XDG_TOPLEVEL_STATE_ACTIVATED };
    arr.data = st_resume;
    arr.size = sizeof(st_resume);
    arr.alloc = sizeof(st_resume);
    on_toplevel_configure(&w, NULL, 0, 0, &arr);
    if (hyd_wl_is_suspended(wh) != 1) {
        return -9;
    }
    hyd_wl_commit_pending_states(&w, &state_changed, &fs_changed);
    if (hyd_wl_is_suspended(wh) != 0 || w.csd.fullscreen != 0) {
        return -10;
    }

    /* Unaligned trailing bytes in helper scan are ignored safely. */
    uint8_t raw[sizeof(uint32_t) + 2u];
    memset(raw, 0xFF, sizeof(raw));
    uint32_t tag = XDG_TOPLEVEL_STATE_SUSPENDED;
    memcpy(raw, &tag, sizeof(tag));
    if (hyd_wl_states_has_suspended((const uint32_t *)(const void *)raw, sizeof(raw) / sizeof(uint32_t)) != 1) {
        return -11;
    }
    if (hyd_wl_states_has_suspended(NULL, 4u) != 0) {
        return -12;
    }
    if (hyd_wl_select_xdg_wm_base_version(1u) != 1u ||
        hyd_wl_select_xdg_wm_base_version(5u) != 5u ||
        hyd_wl_select_xdg_wm_base_version(6u) != 6u ||
        hyd_wl_select_xdg_wm_base_version(7u) != 6u) {
        return -13;
    }
    return 0;
}

int32_t hyd_wl_poll_events(
    uint64_t handle,
    HydInputEvent *out_events,
    uint32_t max_events) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || w->display == NULL) {
        return -1;
    }

    if (w->decor != NULL) {
        if (wl_display_flush(w->display) < 0 && errno != EAGAIN) {
            return -1;
        }
        int dr = g_ld.dispatch(w->decor, 0);
        if (dr < 0 && dr != -EINTR) {
            return -1;
        }
    } else {
        while (wl_display_prepare_read(w->display) != 0) {
            if (wl_display_dispatch_pending(w->display) < 0) {
                return -1;
            }
        }
        if (wl_display_flush(w->display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(w->display);
            return -1;
        }

        struct pollfd pfd = {
            .fd = wl_display_get_fd(w->display),
            .events = POLLIN,
            .revents = 0,
        };
        int pr = poll(&pfd, 1, 0);
        if (pr > 0 && (pfd.revents & POLLIN) != 0) {
            if (wl_display_read_events(w->display) < 0) {
                return -1;
            }
        } else {
            wl_display_cancel_read(w->display);
        }

        if (wl_display_dispatch_pending(w->display) < 0) {
            return -1;
        }
        if (w->mapped && w->decor_mode == HYD_DECOR_CSD_NATIVE && w->csd.any_dirty) {
            hyd_csd_sync(w);
        }
    }

    int32_t drained = 0;
    if (out_events != NULL) {
        while ((uint32_t)drained < max_events && w->ev_tail != w->ev_head) {
            out_events[drained++] = w->ev_queue[w->ev_tail];
            w->ev_tail = (w->ev_tail + 1u) % HYD_EV_QUEUE_CAP;
        }
    }
    return drained;
}

int32_t hyd_wl_present_decoder_frame(
    uint64_t handle,
    uint64_t vdec_handle,
    HydFrameMetrics *out_metrics) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    HydVideoDecoder *dec = (HydVideoDecoder *)(uintptr_t)vdec_handle;
    if (w == NULL || !w->mapped || dec == NULL || !dec->has_frame ||
        (dec->vk_direct == NULL && dec->latest_frame == NULL)) {
        return -1;
    }

    uint64_t t0 = hyd_now_us();
    int rc = -1;
    if (w->present_backend == HYD_PRESENT_VULKAN_WAYLAND) {
        rc = hyd_wl_present_vk(w, dec);
        if (rc < 0 && w->shm != NULL) {
            hyd_vk_destroy(w);
            w->present_backend = HYD_PRESENT_WAYLAND_SHM;
            rc = hyd_wl_present_shm(w, dec);
        }
    } else if (w->present_backend == HYD_PRESENT_WAYLAND_SHM) {
        rc = hyd_wl_present_shm(w, dec);
    }
    uint64_t t1 = hyd_now_us();

    if (out_metrics != NULL) {
        if (dec->vk_direct != NULL) {
            out_metrics->width = dec->direct_info.disp_w;
            out_metrics->height = dec->direct_info.disp_h;
        } else {
            out_metrics->width = (uint32_t)(dec->latest_frame->width > 0 ? dec->latest_frame->width : 0);
            out_metrics->height = (uint32_t)(dec->latest_frame->height > 0 ? dec->latest_frame->height : 0);
        }
        out_metrics->dec_backend = dec->active_backend;
        out_metrics->present_backend = w->present_backend;
        out_metrics->upload_present_us = t1 >= t0 ? (t1 - t0) : 0;
        out_metrics->frame_index = dec->frame_index;
    }
    return rc;
}

int32_t hyd_wl_set_title(uint64_t handle, const char *title) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || !w->mapped || title == NULL) {
        return -1;
    }
    if (w->decor_frame != NULL) {
        g_ld.frame_set_title(w->decor_frame, title);
        wl_display_flush(w->display);
        return 0;
    }
    if (w->xdg_toplevel == NULL) {
        return -1;
    }
    hyd_csd_set_title_buf(w, title);
    xdg_toplevel_set_title(w->xdg_toplevel, title);
    if (w->decor_mode == HYD_DECOR_CSD_NATIVE) {
        hyd_csd_sync(w);
    }
    wl_display_flush(w->display);
    return 0;
}

int32_t hyd_wl_set_fullscreen(uint64_t handle, int32_t fullscreen) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || !w->mapped) {
        return -1;
    }
    if (w->decor_frame != NULL) {
        if (g_ld.frame_get_xdg_toplevel(w->decor_frame) == NULL) {
            return -1;
        }
        if (fullscreen) {
            g_ld.frame_set_fullscreen(w->decor_frame, NULL);
        } else {
            g_ld.frame_unset_fullscreen(w->decor_frame);
        }
        wl_surface_commit(w->surface);
        wl_display_flush(w->display);
        return 0;
    }
    if (w->xdg_toplevel == NULL) {
        return -1;
    }
    if (fullscreen) {
        xdg_toplevel_set_fullscreen(w->xdg_toplevel, NULL);
    } else {
        xdg_toplevel_unset_fullscreen(w->xdg_toplevel);
    }
    wl_surface_commit(w->surface);
    wl_display_flush(w->display);
    return 0;
}

int32_t hyd_wl_set_relative_pointer(uint64_t handle, int32_t enabled) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL) {
        return -1;
    }
    if (enabled) {
        if (w->pointer != NULL && w->rel_ptr_mgr != NULL && w->rel_ptr == NULL) {
            w->rel_ptr = zwp_relative_pointer_manager_v1_get_relative_pointer(
                w->rel_ptr_mgr, w->pointer);
            if (w->rel_ptr != NULL) {
                zwp_relative_pointer_v1_add_listener(w->rel_ptr, &g_rel_ptr_listener, w);
            }
        }
        if (w->pointer != NULL && w->ptr_constraints != NULL &&
            w->surface != NULL && w->locked_ptr == NULL) {
            w->locked_ptr = zwp_pointer_constraints_v1_lock_pointer(
                w->ptr_constraints,
                w->surface,
                w->pointer,
                NULL,
                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        }
        w->relative_enabled = 1;
    } else {
        if (w->locked_ptr != NULL) {
            zwp_locked_pointer_v1_destroy(w->locked_ptr);
            w->locked_ptr = NULL;
        }
        if (w->rel_ptr != NULL) {
            zwp_relative_pointer_v1_destroy(w->rel_ptr);
            w->rel_ptr = NULL;
        }
        w->relative_enabled = 0;
    }
    if (w->surface != NULL) {
        wl_surface_commit(w->surface);
    }
    if (w->display != NULL) {
        wl_display_flush(w->display);
    }
    return 0;
}

int32_t hyd_wl_set_orientation(uint64_t handle, uint32_t orientation) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || orientation >= 8u) {
        return -1;
    }
    w->orientation = orientation;
    return 0;
}

typedef struct HydActivationWait {
    char *token;
    int done;
} HydActivationWait;

static void on_activation_token_done(
    void *data,
    struct xdg_activation_token_v1 *tok,
    const char *token) {
    (void)tok;
    HydActivationWait *st = (HydActivationWait *)data;
    st->done = 1;
    if (token != NULL && token[0] != '\0') {
        size_t len = strlen(token);
        char *copy = (char *)malloc(len + 1u);
        if (copy != NULL) {
            memcpy(copy, token, len + 1u);
            free(st->token);
            st->token = copy;
        }
    }
}

static const struct xdg_activation_token_v1_listener g_activation_token_listener = {
    .done = on_activation_token_done,
};

int32_t hyd_wl_raise_window_with_token(uint64_t handle, const char *token_or_null) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || !w->mapped || w->display == NULL) {
        return -1;
    }
    if (w->xdg_activation == NULL || w->surface == NULL) {
        return -4;
    }
    if (token_or_null != NULL && token_or_null[0] != '\0') {
        xdg_activation_v1_activate(w->xdg_activation, token_or_null, w->surface);
        if (wl_display_flush(w->display) < 0 && errno != EAGAIN) {
            return -3;
        }
        return 0;
    }
    struct xdg_activation_token_v1 *tok =
        xdg_activation_v1_get_activation_token(w->xdg_activation);
    if (tok == NULL) {
        return -4;
    }
    HydActivationWait st = { .token = NULL, .done = 0 };
    xdg_activation_token_v1_add_listener(tok, &g_activation_token_listener, &st);
    xdg_activation_token_v1_set_surface(tok, w->surface);
    if (w->seat != NULL && w->last_input_serial != 0u) {
        xdg_activation_token_v1_set_serial(tok, w->last_input_serial, w->seat);
    }
    xdg_activation_token_v1_commit(tok);

    int wl_fd = wl_display_get_fd(w->display);
    int timed_out = 0;
    uint64_t deadline = hyd_now_us() + (uint64_t)HYD_ACTIVATE_TIMEOUT_MS * 1000ull;
    while (!st.done) {
        uint64_t now = hyd_now_us();
        if (now >= deadline) {
            timed_out = 1;
            break;
        }
        int timeout_ms = (int)((deadline - now) / 1000ull);
        if (timeout_ms <= 0) timeout_ms = 1;

        int wl_err = 0;
        while (wl_display_prepare_read(w->display) != 0) {
            if (wl_display_dispatch_pending(w->display) < 0) {
                wl_err = 1;
                break;
            }
            if (st.done) {
                break;
            }
        }
        if (wl_err || st.done) {
            break;
        }
        if (wl_display_flush(w->display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(w->display);
            break;
        }
        struct pollfd pfd = { .fd = wl_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr > 0 && (pfd.revents & POLLIN) != 0) {
            if (wl_display_read_events(w->display) >= 0) {
                (void)wl_display_dispatch_pending(w->display);
            }
        } else {
            wl_display_cancel_read(w->display);
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr == 0) {
                timed_out = 1;
            }
            break;
        }
    }

    int had_token = (st.token != NULL && st.token[0] != '\0');
    if (had_token) {
        xdg_activation_v1_activate(w->xdg_activation, st.token, w->surface);
    }
    free(st.token);
    xdg_activation_token_v1_destroy(tok);
    int flush_ok = (wl_display_flush(w->display) >= 0 || errno == EAGAIN);
    if (!st.done) {
        return timed_out ? -5 : -3;
    }
    if (!had_token) {
        return -4;
    }
    return flush_ok ? 0 : -3;
}

int32_t hyd_wl_raise_window(uint64_t handle) {
    return hyd_wl_raise_window_with_token(handle, NULL);
}

int32_t hyd_wl_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || out_buf == NULL || cap == 0u) {
        return -1;
    }
    return hyd_drop_pop(&w->drop_queue, out_buf, cap);
}

int32_t hyd_wl_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    if (out_buf == NULL || cap == 0u) {
        return -1;
    }
    out_buf[0] = 0u;
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || w->display == NULL) {
        return -1;
    }
    if (w->current_offer == NULL) {
        return 0;
    }
    /* Fast path when we own the current selection and our source text is in memory. */
    if (w->clipboard_source != NULL && w->clipboard_text != NULL) {
        size_t max_copy = (size_t)(cap - 1u);
        if (max_copy > (size_t)INT32_MAX) max_copy = (size_t)INT32_MAX;
        size_t copy_len = hyd_utf8_safe_prefix_len(w->clipboard_text, max_copy);
        if (copy_len > 0u) {
            memcpy(out_buf, w->clipboard_text, copy_len);
        }
        out_buf[copy_len] = 0u;
        return (int32_t)copy_len;
    }

    const char *mime = NULL;
    if (w->current_offer_has_utf8) {
        mime = "text/plain;charset=utf-8";
    } else if (w->current_offer_has_plain) {
        mime = "text/plain";
    } else if (!w->current_offer_mime_seen) {
        mime = "text/plain;charset=utf-8";
    } else {
        return 0;
    }

    int fds[2] = { -1, -1 };
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0) {
        return -1;
    }
    wl_data_offer_receive(w->current_offer, mime, fds[1]);
    close(fds[1]);
    wl_display_flush(w->display);

    size_t max_copy = (size_t)(cap - 1u);
    if (max_copy > (size_t)INT32_MAX) {
        max_copy = (size_t)INT32_MAX;
    }
    size_t total = 0u;
    int wl_fd = wl_display_get_fd(w->display);
    uint64_t deadline = hyd_now_us() + (uint64_t)HYD_CLIPBOARD_TIMEOUT_MS * 1000ull;

    while (total < max_copy) {
        uint64_t now = hyd_now_us();
        if (now >= deadline) {
            break;
        }
        int timeout_ms = (int)((deadline - now) / 1000ull);
        if (timeout_ms <= 0) timeout_ms = 1;

        int wl_err = 0;
        while (wl_display_prepare_read(w->display) != 0) {
            if (wl_display_dispatch_pending(w->display) < 0) {
                wl_err = 1;
                break;
            }
        }
        if (wl_err) {
            break;
        }
        if (wl_display_flush(w->display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(w->display);
            break;
        }

        struct pollfd pfds[2] = {
            { .fd = fds[0], .events = POLLIN, .revents = 0 },
            { .fd = wl_fd,  .events = POLLIN, .revents = 0 },
        };
        int pr = poll(pfds, 2, timeout_ms);
        if (pr > 0 && (pfds[1].revents & POLLIN) != 0) {
            if (wl_display_read_events(w->display) >= 0) {
                (void)wl_display_dispatch_pending(w->display);
            }
        } else {
            wl_display_cancel_read(w->display);
        }

        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            break;
        }
        if ((pfds[0].revents & (POLLIN | POLLHUP)) != 0) {
            ssize_t r = read(fds[0], out_buf + total, max_copy - total);
            if (r > 0) {
                total += (size_t)r;
            } else if (r == 0) {
                break;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            } else {
                break;
            }
        } else if ((pfds[0].revents & (POLLERR | POLLNVAL)) != 0) {
            break;
        }
    }

    close(fds[0]);
    size_t safe_len = hyd_utf8_safe_buf_len(out_buf, total);
    out_buf[safe_len] = 0u;
    return (int32_t)safe_len;
}

int32_t hyd_wl_set_clipboard(uint64_t handle, const char *text) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL || w->display == NULL || text == NULL) {
        return -1;
    }
    if (w->data_dev_mgr == NULL || w->data_device == NULL) {
        return -1;
    }
    size_t len = strlen(text);
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        return -1;
    }
    if (len > 0u) {
        memcpy(copy, text, len);
    }
    copy[len] = '\0';

    struct wl_data_source *src = wl_data_device_manager_create_data_source(w->data_dev_mgr);
    if (src == NULL) {
        free(copy);
        return -1;
    }
    wl_data_source_add_listener(src, &g_data_src_listener, w);
    wl_data_source_offer(src, "text/plain;charset=utf-8");
    wl_data_source_offer(src, "text/plain");

    if (w->clipboard_source != NULL) {
        wl_data_source_destroy(w->clipboard_source);
        w->clipboard_source = NULL;
    }
    free(w->clipboard_text);
    w->clipboard_source = src;
    w->clipboard_text = copy;
    w->clipboard_len = len;

    wl_data_device_set_selection(w->data_device, src, w->last_input_serial);
    wl_display_flush(w->display);
    return 0;
}

void hyd_wl_close(uint64_t handle) {
    HydWaylandWin *w = (HydWaylandWin *)(uintptr_t)handle;
    if (w == NULL) {
        return;
    }
    hyd_vk_destroy(w);
    hyd_shm_destroy_buf(&w->shm_bufs[0]);
    hyd_shm_destroy_buf(&w->shm_bufs[1]);

    if (w->locked_ptr != NULL) zwp_locked_pointer_v1_destroy(w->locked_ptr);
    if (w->rel_ptr != NULL) zwp_relative_pointer_v1_destroy(w->rel_ptr);
    for (uint32_t i = 0; i < HYD_MAX_PENDING_OFFERS; i++) {
        if (w->pending_offers[i].offer != NULL) {
            wl_data_offer_destroy(w->pending_offers[i].offer);
            w->pending_offers[i].offer = NULL;
        }
    }
    if (w->dnd_offer != NULL && w->dnd_offer != w->current_offer) {
        wl_data_offer_destroy(w->dnd_offer);
    }
    w->dnd_offer = NULL;
    w->dnd_offer_has_uri_list = 0;
    w->dnd_on_content = false;
    if (w->current_offer != NULL) wl_data_offer_destroy(w->current_offer);
    if (w->clipboard_source != NULL) wl_data_source_destroy(w->clipboard_source);
    free(w->clipboard_text);
    w->clipboard_text = NULL;
    w->clipboard_len = 0u;
    if (w->data_device != NULL) wl_data_device_destroy(w->data_device);
    if (w->touch != NULL) wl_touch_destroy(w->touch);
    if (w->pointer != NULL) wl_pointer_destroy(w->pointer);
    if (w->keyboard != NULL) wl_keyboard_destroy(w->keyboard);

    if (w->decor_frame != NULL) {
        g_ld.frame_unref(w->decor_frame);
        w->decor_frame = NULL;
    }
    if (w->decor != NULL) {
        g_ld.unref(w->decor);
        w->decor = NULL;
    }
    hyd_csd_destroy_subsurfaces(w);
    if (w->xdg_decor != NULL) {
        hyd_zxdg_toplevel_decor_destroy(w->xdg_decor);
        w->xdg_decor = NULL;
    }
    if (w->xdg_toplevel != NULL) xdg_toplevel_destroy(w->xdg_toplevel);
    if (w->xdg_surface != NULL) xdg_surface_destroy(w->xdg_surface);
    if (w->frac_scale != NULL) wp_fractional_scale_v1_destroy(w->frac_scale);
    if (w->viewport != NULL) wp_viewport_destroy(w->viewport);
    if (w->surface != NULL) wl_surface_destroy(w->surface);

    for (uint32_t i = 0; i < HYD_MAX_OUTPUTS; i++) {
        if (w->outputs[i].output != NULL) {
            if (wl_output_get_version(w->outputs[i].output) >= 3u) {
                wl_output_release(w->outputs[i].output);
            } else {
                wl_output_destroy(w->outputs[i].output);
            }
            w->outputs[i].output = NULL;
        }
        w->surface_outputs[i] = NULL;
    }
    if (w->data_dev_mgr != NULL) wl_data_device_manager_destroy(w->data_dev_mgr);
    if (w->ptr_constraints != NULL) zwp_pointer_constraints_v1_destroy(w->ptr_constraints);
    if (w->rel_ptr_mgr != NULL) zwp_relative_pointer_manager_v1_destroy(w->rel_ptr_mgr);
    if (w->frac_scale_mgr != NULL) wp_fractional_scale_manager_v1_destroy(w->frac_scale_mgr);
    if (w->viewporter != NULL) wp_viewporter_destroy(w->viewporter);
    if (w->shm != NULL) wl_shm_destroy(w->shm);
    if (w->seat != NULL) wl_seat_destroy(w->seat);
    if (w->xdg_activation != NULL) xdg_activation_v1_destroy(w->xdg_activation);
    if (w->xdg_decor_mgr != NULL) {
        hyd_zxdg_decor_mgr_destroy(w->xdg_decor_mgr);
        w->xdg_decor_mgr = NULL;
    }
    if (w->wm_base != NULL) xdg_wm_base_destroy(w->wm_base);
    if (w->subcompositor != NULL) {
        wl_subcompositor_destroy(w->subcompositor);
        w->subcompositor = NULL;
    }
    if (w->compositor != NULL) wl_compositor_destroy(w->compositor);
    if (w->registry != NULL) wl_registry_destroy(w->registry);
    if (w->display != NULL) wl_display_disconnect(w->display);

    free(w->xkb_raw_keymap);
    w->xkb_raw_keymap = NULL;
    w->xkb_raw_len = 0u;
    if (w->xkb_state != NULL) xkb_state_unref(w->xkb_state);
    if (w->xkb_keymap != NULL) xkb_keymap_unref(w->xkb_keymap);
    if (w->xkb_ctx != NULL) xkb_context_unref(w->xkb_ctx);

    free(w->rot_scratch);
    w->rot_scratch = NULL;
    w->rot_scratch_cap = 0u;
    free(w);
}

#else /* !__linux__ */

int32_t hyd_vk_self_test_pipeline_cache(const char *tmp_dir) {
    (void)tmp_dir;
    return 0;
}

int32_t hyd_wl_self_test_suspended(void) {
    if (hyd_wl_select_xdg_wm_base_version(1u) != 1u ||
        hyd_wl_select_xdg_wm_base_version(5u) != 5u ||
        hyd_wl_select_xdg_wm_base_version(6u) != 6u ||
        hyd_wl_select_xdg_wm_base_version(7u) != 6u) {
        return -1;
    }
    return 0;
}

void hyd_vk_prepare_loader_env(void) {
}

int32_t hyd_vk_build_driver_select(
    const uint32_t *vendors,
    size_t count,
    char *out,
    size_t out_cap) {
    (void)vendors;
    (void)count;
    if (out != NULL && out_cap > 0u) {
        out[0] = '\0';
    }
    return 0;
}

int32_t hyd_vk_probe_caps(HydVkCaps *out_caps) {
    if (out_caps == NULL) {
        return -1;
    }
    memset(out_caps, 0, sizeof(*out_caps));
    return 0;
}

uint64_t hyd_wl_prepare_ex(
    int32_t borderless,
    uint32_t *out_present_backend) {
    (void)borderless;
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    return 0;
}

int32_t hyd_wl_map(
    uint64_t handle,
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t *out_present_backend) {
    (void)handle;
    (void)title;
    (void)width;
    (void)height;
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    return -1;
}

uint64_t hyd_wl_open_ex(
    const char *title,
    uint32_t width,
    uint32_t height,
    int32_t borderless,
    uint32_t *out_present_backend) {
    (void)title;
    (void)width;
    (void)height;
    (void)borderless;
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    return 0;
}

uint64_t hyd_wl_open(
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t *out_present_backend) {
    return hyd_wl_open_ex(title, width, height, 0, out_present_backend);
}

int32_t hyd_wl_get_fd(uint64_t handle) {
    (void)handle;
    return -1;
}

int32_t hyd_wl_is_suspended(uint64_t handle) {
    (void)handle;
    return 0;
}

int32_t hyd_wl_poll_events(
    uint64_t handle,
    HydInputEvent *out_events,
    uint32_t max_events) {
    (void)handle;
    (void)out_events;
    (void)max_events;
    return -1;
}

int32_t hyd_wl_present_decoder_frame(
    uint64_t handle,
    uint64_t vdec_handle,
    HydFrameMetrics *out_metrics) {
    (void)handle;
    (void)vdec_handle;
    (void)out_metrics;
    return -1;
}

int32_t hyd_wl_set_title(uint64_t handle, const char *title) {
    (void)handle;
    (void)title;
    return -1;
}

int32_t hyd_wl_set_fullscreen(uint64_t handle, int32_t fullscreen) {
    (void)handle;
    (void)fullscreen;
    return -1;
}

int32_t hyd_wl_set_relative_pointer(uint64_t handle, int32_t enabled) {
    (void)handle;
    (void)enabled;
    return -1;
}

int32_t hyd_wl_set_orientation(uint64_t handle, uint32_t orientation) {
    (void)handle;
    (void)orientation;
    return -1;
}

int32_t hyd_wl_raise_window(uint64_t handle) {
    (void)handle;
    return -1;
}

int32_t hyd_wl_raise_window_with_token(uint64_t handle, const char *token_or_null) {
    (void)handle;
    (void)token_or_null;
    return -1;
}

int32_t hyd_wl_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    (void)handle;
    (void)out_buf;
    (void)cap;
    return -1;
}

int32_t hyd_wl_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    (void)handle;
    (void)out_buf;
    (void)cap;
    return -1;
}

int32_t hyd_wl_set_clipboard(uint64_t handle, const char *text) {
    (void)handle;
    (void)text;
    return -1;
}

void hyd_wl_close(uint64_t handle) {
    (void)handle;
}

#endif /* __linux__ */

uint32_t hyd_wl_select_xdg_wm_base_version(uint32_t advertised) {
    return advertised < 6u ? advertised : 6u;
}
