/*
    T-Engine4 Turbo — Native Vulkan 1.1 RHI Backend
    - Dynamic loader (VK_NO_PROTOTYPES + SDL_Vulkan_GetVkGetInstanceProcAddr)
    - Positive viewport + Z-remap [-1,1]->[0,1]; single Y-flip ONLY during final Present
    - Offscreen RGBA8 + D16_UNORM screen target (50% less depth VRAM than D32/D24S8)
    - Path A Blit Present + Path B Fullscreen Triangle Fallback
    - Zero-copy pitched staging uploads (single-pass RGB8->RGBA8 / BGRA8->RGBA8)
    - Lean dynamic rings (1 MB vertex + 256 KB UBO per frame, auto-grow)
    - Consecutive TRIANGLE_LIST draw coalescing
    - Fence-driven deferred destruction & atomic VkPipelineCache persistence
    - Reentrancy guard (s_frame_depth) & FBO self-sampling guard
*/
#ifdef TE4_ENABLE_VULKAN

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#endif

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include "SDL_vulkan.h"
#include "rhi_internal.h"
#include "glsl_transpile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#ifndef GL_ZERO
#define GL_ZERO                     0x0000
#define GL_ONE                      0x0001
#define GL_SRC_COLOR                0x0300
#define GL_ONE_MINUS_SRC_COLOR      0x0301
#define GL_SRC_ALPHA                0x0302
#define GL_ONE_MINUS_SRC_ALPHA      0x0303
#define GL_DST_ALPHA                0x0304
#define GL_ONE_MINUS_DST_ALPHA      0x0305
#define GL_DST_COLOR                0x0306
#define GL_ONE_MINUS_DST_COLOR      0x0307
#endif

#define MAX_FRAMES_IN_FLIGHT 2
#define MAX_SWAPCHAIN_IMAGES 8
#define MAX_TEX_SLOTS        16384
#define MAX_FBO_SLOTS        64
#define MAX_SHADER_SLOTS     512
#define MAX_PROG_SLOTS       512
#define MAX_PIPELINE_SLOTS   2048
#define MAX_SAMPLER_SLOTS    16
#define MAX_RETIRED_PER_FRAME 4096
#define MAX_MEM_BLOCKS       64
#define MEM_BLOCK_SIZE       (16u * 1024u * 1024u)
#define MAX_FREE_RANGES      2048
#define MAX_EXTRA_DESC_POOLS 16
#define DESC_POOL_SETS       8192
#define VERT_RING_INIT_BYTES (1024 * 1024)
#define UBO_RING_INIT_BYTES  (256 * 1024)
#define FRAME_STAGE_INIT_BYTES (2 * 1024 * 1024)
#define ASYNC_UPLOAD_MAX_BYTES (8 * 1024 * 1024)
#define STAGING_BASE_BYTES   (2 * 1024 * 1024)
#define STAGING_SHRINK_THRESH (4 * 1024 * 1024)

/* ============================================================================
 * Function pointers (official PFN_vk* typedefs — __stdcall safe on -m32)
 * ============================================================================ */
static PFN_vkGetInstanceProcAddr pfn_vkGetInstanceProcAddr = NULL;

#define VK_GLOBAL_FUNCS(X) \
    X(vkCreateInstance) \
    X(vkEnumerateInstanceExtensionProperties) \
    X(vkEnumerateInstanceLayerProperties)

#define VK_INSTANCE_FUNCS(X) \
    X(vkDestroyInstance) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceFormatProperties) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkCreateDevice) \
    X(vkGetDeviceProcAddr) \
    X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)

#define VK_DEBUG_FUNCS(X) \
    X(vkCreateDebugUtilsMessengerEXT) \
    X(vkDestroyDebugUtilsMessengerEXT)

#define VK_DEVICE_FUNCS(X) \
    X(vkDestroyDevice) \
    X(vkGetDeviceQueue) \
    X(vkDeviceWaitIdle) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR) \
    X(vkQueueSubmit) \
    X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) \
    X(vkAllocateCommandBuffers) \
    X(vkResetCommandBuffer) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkCreateFence) \
    X(vkDestroyFence) \
    X(vkWaitForFences) \
    X(vkResetFences) \
    X(vkCreateSemaphore) \
    X(vkDestroySemaphore) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkBindBufferMemory) \
    X(vkMapMemory) \
    X(vkUnmapMemory) \
    X(vkCreateImage) \
    X(vkDestroyImage) \
    X(vkGetImageMemoryRequirements) \
    X(vkBindImageMemory) \
    X(vkCreateImageView) \
    X(vkDestroyImageView) \
    X(vkCreateSampler) \
    X(vkDestroySampler) \
    X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) \
    X(vkDestroyDescriptorPool) \
    X(vkResetDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) \
    X(vkCreatePipelineCache) \
    X(vkDestroyPipelineCache) \
    X(vkGetPipelineCacheData) \
    X(vkCreateRenderPass) \
    X(vkDestroyRenderPass) \
    X(vkCreateFramebuffer) \
    X(vkDestroyFramebuffer) \
    X(vkCreateGraphicsPipelines) \
    X(vkDestroyPipeline) \
    X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindVertexBuffers) \
    X(vkCmdSetViewport) \
    X(vkCmdSetScissor) \
    X(vkCmdDraw) \
    X(vkCmdClearAttachments) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) \
    X(vkCmdCopyImage) \
    X(vkCmdBlitImage)

#define DECL_VK_FN(name) static PFN_##name pfn_##name = NULL;
VK_GLOBAL_FUNCS(DECL_VK_FN)
VK_INSTANCE_FUNCS(DECL_VK_FN)
VK_DEBUG_FUNCS(DECL_VK_FN)
VK_DEVICE_FUNCS(DECL_VK_FN)
#undef DECL_VK_FN

/* ============================================================================
 * Resource Structs
 * ============================================================================ */
typedef struct {
    bool used;
    bool is_3d;
    int w, h, d;
    RhiFilter min_f, mag_f;
    RhiWrap wrap_s, wrap_t;
    VkImage image;
    VkDeviceMemory mem;
    int mem_block;          /* >= 0 if sub-allocated from s_mem_blocks[], -1 if dedicated */
    VkDeviceSize mem_off;
    VkDeviceSize mem_size;
    VkImageView view;
    VkImageLayout layout;
} VkTexObj;

typedef struct {
    bool used;
    int w, h;
    int num_colors;
    RhiTex color_tex[4];
    VkImage depth_img;
    VkDeviceMemory depth_mem;
    VkImageView depth_view;
    VkRenderPass render_pass;
    VkFramebuffer framebuffer;
} VkFboObj;

typedef struct {
    bool used;
    bool is_vertex;
    char *src;
} VkShaderObj;

typedef struct {
    bool used;
    bool linked;
    RhiShader vs_sh;
    RhiShader fs_sh;
    Te4TranspiledProgram transpiled;
    VkShaderModule vs_mod;
    VkShaderModule fs_mod;
    uint8_t *vs_ubo_cpu;
    uint8_t *fs_ubo_cpu;
    int sampler_unit[TE4_MAX_SAMPLERS];
    bool ubo_dirty;
} VkProgObj;

typedef struct {
    uint32_t prog;
    uint32_t prim;          /* VkPrimitiveTopology */
    uint32_t blend_mode;    /* RhiBlendMode or 0xFE for raw */
    uint32_t blend_src;
    uint32_t blend_dst;
    uint32_t depth_test;
    uint32_t num_colors;
    uint32_t has_depth;
    uint64_t rp_compat;     /* VkRenderPass handle */
} VkPipeKey;

typedef struct {
    bool used;
    VkPipeKey key;
    VkPipeline pipe;
} VkPipeEntry;

typedef struct {
    bool used;
    RhiFilter min_f, mag_f;
    RhiWrap wrap_s, wrap_t;
    VkSampler sampler;
} VkSamplerEntry;

enum {
    RETIRE_IMAGE = 1,
    RETIRE_VIEW,
    RETIRE_MEM,
    RETIRE_BUFFER,
    RETIRE_FBO,
    RETIRE_RP,
    RETIRE_SHADER,
    RETIRE_PIPE,
    RETIRE_SUBALLOC
};

typedef struct {
    int kind;
    uint64_t handle;
    int block_idx;
    VkDeviceSize off;
    VkDeviceSize sz;
} RetiredItem;

typedef struct {
    VkDeviceSize off;
    VkDeviceSize sz;
} MemFreeRange;

typedef struct {
    bool used;
    uint32_t mem_type;
    VkDeviceMemory mem;
    VkDeviceSize size;
    MemFreeRange free_ranges[MAX_FREE_RANGES];
    int free_count;
} VkMemBlock;

static VkMemBlock s_mem_blocks[MAX_MEM_BLOCKS];

typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore img_avail;
    VkDescriptorPool desc_pool;
    VkDescriptorPool extra_pools[MAX_EXTRA_DESC_POOLS];
    int extra_pool_count;
    int active_pool_idx;    /* -1 = primary desc_pool, 0..extra_pool_count-1 = extra_pools[] */

    VkBuffer vert_buf;
    VkDeviceMemory vert_mem;
    uint8_t *vert_map;
    size_t vert_cap;
    size_t vert_off;

    VkBuffer ubo_buf;
    VkDeviceMemory ubo_mem;
    uint8_t *ubo_map;
    size_t ubo_cap;
    size_t ubo_off;

    VkBuffer stage_buf;
    VkDeviceMemory stage_mem;
    uint8_t *stage_map;
    size_t stage_cap;
    size_t stage_off;

    RetiredItem retired[MAX_RETIRED_PER_FRAME];
    int retired_count;
} FrameCtx;

/* ============================================================================
 * State
 * ============================================================================ */
static SDL_Window *s_win = NULL;
static VkInstance s_inst = VK_NULL_HANDLE;
static VkDebugUtilsMessengerEXT s_debug_msg = VK_NULL_HANDLE;
static VkSurfaceKHR s_surface = VK_NULL_HANDLE;
static VkPhysicalDevice s_phys = VK_NULL_HANDLE;
static VkPhysicalDeviceProperties s_phys_props;
static VkPhysicalDeviceMemoryProperties s_mem_props;
static VkDevice s_dev = VK_NULL_HANDLE;
static uint32_t s_gfx_qfam = 0;
static uint32_t s_pres_qfam = 0;
static VkQueue s_gfx_q = VK_NULL_HANDLE;
static VkQueue s_pres_q = VK_NULL_HANDLE;
static VkCommandPool s_cmd_pool = VK_NULL_HANDLE;
static VkPipelineCache s_pipe_cache = VK_NULL_HANDLE;
static VkDescriptorSetLayout s_dsl = VK_NULL_HANDLE;
static VkPipelineLayout s_pipe_layout = VK_NULL_HANDLE;
static VkFormat s_depth_fmt = VK_FORMAT_D16_UNORM;
static int s_max_tex_size = 8192;
static int s_val_errors = 0;
static bool s_vsync = false;
static bool s_inited = false;

/* Swapchain */
static VkSwapchainKHR s_swapchain = VK_NULL_HANDLE;
static VkFormat s_sw_fmt = VK_FORMAT_B8G8R8A8_UNORM;
static VkExtent2D s_sw_ext = { 800, 600 };
static uint32_t s_sw_count = 0;
static VkImage s_sw_imgs[MAX_SWAPCHAIN_IMAGES];
static VkImageView s_sw_views[MAX_SWAPCHAIN_IMAGES];
static VkSemaphore s_render_done[MAX_SWAPCHAIN_IMAGES];
static VkFence s_images_in_flight[MAX_SWAPCHAIN_IMAGES];
static bool s_sw_can_blit = false;
static bool s_has_fse = false;

/* Path B fallback present pipeline (fullscreen triangle with Y-flip) */
static VkRenderPass s_present_rp = VK_NULL_HANDLE;
static VkFramebuffer s_present_fbos[MAX_SWAPCHAIN_IMAGES];
static VkDescriptorSetLayout s_present_dsl = VK_NULL_HANDLE;
static VkPipelineLayout s_present_layout = VK_NULL_HANDLE;
static VkPipeline s_present_pipe = VK_NULL_HANDLE;
static VkDescriptorPool s_present_dpool = VK_NULL_HANDLE;
static VkDescriptorSet s_present_dset = VK_NULL_HANDLE;

/* Offscreen screen target (bound_fbo == 0) */
static int s_screen_w = 800, s_screen_h = 600;
static VkImage s_scr_col_img = VK_NULL_HANDLE;
static VkDeviceMemory s_scr_col_mem = VK_NULL_HANDLE;
static VkImageView s_scr_col_view = VK_NULL_HANDLE;
static VkImageLayout s_scr_col_layout = VK_IMAGE_LAYOUT_UNDEFINED;
static VkImage s_scr_dep_img = VK_NULL_HANDLE;
static VkDeviceMemory s_scr_dep_mem = VK_NULL_HANDLE;
static VkImageView s_scr_dep_view = VK_NULL_HANDLE;
static VkRenderPass s_scr_rp = VK_NULL_HANDLE;
static VkFramebuffer s_scr_fbo = VK_NULL_HANDLE;

/* Single-texture scratch FBO (fbo_begin_texture / fbo_end_texture) */
static RhiTex s_scratch_tex = 0;
static int s_scratch_w = 0, s_scratch_h = 0;
static VkRenderPass s_scratch_rp = VK_NULL_HANDLE;
static VkFramebuffer s_scratch_fb = VK_NULL_HANDLE;

/* Frames & Staging */
static FrameCtx s_frames[MAX_FRAMES_IN_FLIGHT];
static int s_cur_frame = 0;
static int s_frame_depth = 0;
static bool s_cmd_recording = false;
static bool s_rp_active = false;
static VkRenderPass s_active_rp = VK_NULL_HANDLE;
static VkFramebuffer s_active_fb = VK_NULL_HANDLE;
static int s_active_target_w = 800, s_active_target_h = 600;
static int s_active_num_colors = 1;
static bool s_active_has_depth = true;
static bool s_need_swapchain_recreate = false;
static bool s_screen_dirty_clear = false;

static VkBuffer s_stage_buf = VK_NULL_HANDLE;
static VkDeviceMemory s_stage_mem = VK_NULL_HANDLE;
static uint8_t *s_stage_map = NULL;
static size_t s_stage_cap = 0;

/* Resource pools (1-based handle = index + 1) */
static VkTexObj s_tex[MAX_TEX_SLOTS];
static VkFboObj s_fbos[MAX_FBO_SLOTS];
static VkShaderObj s_shaders[MAX_SHADER_SLOTS];
static VkProgObj s_progs[MAX_PROG_SLOTS];
static VkPipeEntry s_pipes[MAX_PIPELINE_SLOTS];
static VkSamplerEntry s_samplers[MAX_SAMPLER_SLOTS];
static RhiTex s_white_2d = 0;
static RhiTex s_white_3d = 0;
static RhiProgram s_default_prog = 0;

/* Dynamic draw state */
static RhiFbo s_bound_fbo = 0;
static RhiProgram s_bound_prog = 0;
static RhiTex s_bound_tex[4] = {0, 0, 0, 0};
static bool s_bound_is3d[4] = {false, false, false, false};
static int s_cur_vp[4] = {0, 0, 800, 600};
static int s_vp_stack[16][4];
static int s_vp_top = 0;
static bool s_scissor_en = false;
static int s_scissor[4] = {0, 0, 800, 600};
static float s_clear_col[4] = {0.0f, 0.0f, 0.0f, 1.0f};
static RhiBlendMode s_blend_mode = RHI_BLEND_ALPHA;
static bool s_blend_is_raw = false;
static uint32_t s_blend_raw_s = GL_SRC_ALPHA;
static uint32_t s_blend_raw_d = GL_ONE_MINUS_SRC_ALPHA;
static bool s_depth_test = false;

/* Consecutive TRIANGLE_LIST draw coalescing */
static bool s_batch_active = false;
static RhiProgram s_batch_prog = 0;
static VkPipeKey s_batch_pkey;
static RhiTex s_batch_tex[4];
static int s_batch_vp[4];
static bool s_batch_sc_en;
static int s_batch_sc[4];
static uint32_t s_batch_mgen = 0;
static size_t s_batch_voff = 0;
static uint32_t s_batch_vcount = 0;
static VkDescriptorSet s_batch_dset = VK_NULL_HANDLE;
static VkPipeline s_batch_pipe = VK_NULL_HANDLE;

/* Forward declarations */
static void flush_batch(void);
static void end_rp(void);
static void begin_frame_cmd_if_needed(void);
static void submit_immediate(VkCommandBuffer cmd);
static VkCommandBuffer begin_immediate(void);
static bool ensure_staging(size_t need);
static void maybe_shrink_staging(void);
static void transition_image(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                             VkImageLayout old_l, VkImageLayout new_l,
                             VkPipelineStageFlags src_st, VkPipelineStageFlags dst_st,
                             VkAccessFlags src_ac, VkAccessFlags dst_ac, uint32_t mip_or_layer_dummy);
static bool create_swapchain_and_targets(int w, int h);
static void destroy_swapchain(void);

/* ============================================================================
 * Helpers
 * ============================================================================ */
static uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (a > 1) ? ((v + a - 1u) & ~(a - 1u)) : v;
}

static size_t align_up_sz(size_t v, size_t a) {
    return (a > 1) ? ((v + a - 1u) & ~(a - 1u)) : v;
}

static uint32_t find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < s_mem_props.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (s_mem_props.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return UINT32_MAX;
}

static bool create_buffer(size_t size, VkBufferUsageFlags usage, VkMemoryPropertyFlags mem_flags,
                          VkBuffer *out_buf, VkDeviceMemory *out_mem) {
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = (VkDeviceSize)size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (pfn_vkCreateBuffer(s_dev, &bci, NULL, out_buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    pfn_vkGetBufferMemoryRequirements(s_dev, *out_buf, &req);
    uint32_t mt = find_mem_type(req.memoryTypeBits, mem_flags);
    if (mt == UINT32_MAX) {
        pfn_vkDestroyBuffer(s_dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (pfn_vkAllocateMemory(s_dev, &mai, NULL, out_mem) != VK_SUCCESS) {
        pfn_vkDestroyBuffer(s_dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return false;
    }
    pfn_vkBindBufferMemory(s_dev, *out_buf, *out_mem, 0);
    return true;
}

static VkDeviceSize align_up_dev(VkDeviceSize v, VkDeviceSize a) {
    if (a <= 1) return v;
    return (v + a - 1) & ~(a - 1);
}

static bool alloc_image_suballoc(VkMemoryRequirements req,
                                 int *out_block, VkDeviceMemory *out_mem,
                                 VkDeviceSize *out_bind_off,
                                 VkDeviceSize *out_alloc_off, VkDeviceSize *out_alloc_size) {
    uint32_t mt = find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        printf("[RHI:VK:ERR] find_mem_type failed for image (bits=0x%x)\n", req.memoryTypeBits);
        return false;
    }

    /* Large images (> 8 MB) get a dedicated allocation */
    if (req.size > (MEM_BLOCK_SIZE / 2)) {
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (pfn_vkAllocateMemory(s_dev, &mai, NULL, out_mem) != VK_SUCCESS) {
            printf("[RHI:VK:ERR] dedicated vkAllocateMemory failed (size=%llu)\n", (unsigned long long)req.size);
            return false;
        }
        *out_block = -1;
        *out_bind_off = 0;
        *out_alloc_off = 0;
        *out_alloc_size = req.size;
        return true;
    }

    for (int pass = 0; pass < 2; pass++) {
        for (int b = 0; b < MAX_MEM_BLOCKS; b++) {
            VkMemBlock *mb = &s_mem_blocks[b];
            if (!mb->used || mb->mem_type != mt) continue;
            for (int r = 0; r < mb->free_count; r++) {
                VkDeviceSize roff = mb->free_ranges[r].off;
                VkDeviceSize rsz  = mb->free_ranges[r].sz;
                VkDeviceSize bind_off = align_up_dev(roff, req.alignment);
                VkDeviceSize pad = bind_off - roff;
                if (pad + req.size > rsz) continue;

                VkDeviceSize alloc_off = roff;
                VkDeviceSize alloc_sz  = pad + req.size;
                bool absorb_pad = (pad > 0 && (pad < 65536u || mb->free_count >= MAX_FREE_RANGES - 1));
                if (pad == 0 || absorb_pad) {
                    /* Consume from start of range */
                    if (rsz == alloc_sz) {
                        for (int k = r; k < mb->free_count - 1; k++) mb->free_ranges[k] = mb->free_ranges[k + 1];
                        mb->free_count--;
                    } else {
                        mb->free_ranges[r].off += alloc_sz;
                        mb->free_ranges[r].sz  -= alloc_sz;
                    }
                } else {
                    /* Split range: keep [roff, bind_off) and optional [bind_off+req.size, roff+rsz) */
                    alloc_off = bind_off;
                    alloc_sz  = req.size;
                    VkDeviceSize tail_off = bind_off + req.size;
                    VkDeviceSize tail_sz  = (roff + rsz) - tail_off;
                    mb->free_ranges[r].sz = pad;
                    if (tail_sz > 0) {
                        for (int k = mb->free_count; k > r + 1; k--) mb->free_ranges[k] = mb->free_ranges[k - 1];
                        mb->free_ranges[r + 1].off = tail_off;
                        mb->free_ranges[r + 1].sz  = tail_sz;
                        mb->free_count++;
                    }
                }
                *out_block = b;
                *out_mem = mb->mem;
                *out_bind_off = bind_off;
                *out_alloc_off = alloc_off;
                *out_alloc_size = alloc_sz;
                return true;
            }
        }
        if (pass == 0) {
            int nb = -1;
            for (int b = 0; b < MAX_MEM_BLOCKS; b++) {
                if (!s_mem_blocks[b].used) { nb = b; break; }
            }
            if (nb < 0) {
                printf("[RHI:VK:ERR] out of VkMemBlock slots (%d)\n", MAX_MEM_BLOCKS);
                return false;
            }
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
            mai.allocationSize = MEM_BLOCK_SIZE;
            mai.memoryTypeIndex = mt;
            VkResult ar = pfn_vkAllocateMemory(s_dev, &mai, NULL, &mem);
            if (ar != VK_SUCCESS) {
                printf("[RHI:VK:ERR] vkAllocateMemory block failed (%d, size=%u)\n", (int)ar, (unsigned)MEM_BLOCK_SIZE);
                return false;
            }
            s_mem_blocks[nb].used = true;
            s_mem_blocks[nb].mem_type = mt;
            s_mem_blocks[nb].mem = mem;
            s_mem_blocks[nb].size = MEM_BLOCK_SIZE;
            s_mem_blocks[nb].free_ranges[0].off = 0;
            s_mem_blocks[nb].free_ranges[0].sz  = MEM_BLOCK_SIZE;
            s_mem_blocks[nb].free_count = 1;
        }
    }
    return false;
}

static void free_image_suballoc(int block_idx, VkDeviceSize alloc_off, VkDeviceSize alloc_size) {
    if (block_idx < 0 || block_idx >= MAX_MEM_BLOCKS || alloc_size == 0) return;
    VkMemBlock *mb = &s_mem_blocks[block_idx];
    if (!mb->used) return;
    int pos = 0;
    while (pos < mb->free_count && mb->free_ranges[pos].off < alloc_off) pos++;
    if (pos > 0 && mb->free_ranges[pos - 1].off + mb->free_ranges[pos - 1].sz == alloc_off) {
        mb->free_ranges[pos - 1].sz += alloc_size;
        if (pos < mb->free_count &&
            mb->free_ranges[pos - 1].off + mb->free_ranges[pos - 1].sz == mb->free_ranges[pos].off) {
            mb->free_ranges[pos - 1].sz += mb->free_ranges[pos].sz;
            for (int k = pos; k < mb->free_count - 1; k++) mb->free_ranges[k] = mb->free_ranges[k + 1];
            mb->free_count--;
        }
        return;
    }
    if (pos < mb->free_count && alloc_off + alloc_size == mb->free_ranges[pos].off) {
        mb->free_ranges[pos].off = alloc_off;
        mb->free_ranges[pos].sz += alloc_size;
        return;
    }
    if (mb->free_count >= MAX_FREE_RANGES) return;
    for (int k = mb->free_count; k > pos; k--) mb->free_ranges[k] = mb->free_ranges[k - 1];
    mb->free_ranges[pos].off = alloc_off;
    mb->free_ranges[pos].sz  = alloc_size;
    mb->free_count++;
}

static void retire_suballoc(int block_idx, VkDeviceSize off, VkDeviceSize sz) {
    if (block_idx < 0 || sz == 0) return;
    FrameCtx *f = &s_frames[s_cur_frame];
    if (f->retired_count < MAX_RETIRED_PER_FRAME) {
        f->retired[f->retired_count].kind = RETIRE_SUBALLOC;
        f->retired[f->retired_count].handle = 0;
        f->retired[f->retired_count].block_idx = block_idx;
        f->retired[f->retired_count].off = off;
        f->retired[f->retired_count].sz = sz;
        f->retired_count++;
    } else {
        pfn_vkDeviceWaitIdle(s_dev);
        free_image_suballoc(block_idx, off, sz);
    }
}

static bool create_image_and_view_ex(int w, int h, int d, bool is_3d, VkFormat fmt,
                                     VkImageUsageFlags usage, VkImageAspectFlags aspect,
                                     bool use_suballoc,
                                     VkImage *out_img, VkDeviceMemory *out_mem, VkImageView *out_view,
                                     int *out_block, VkDeviceSize *out_alloc_off, VkDeviceSize *out_alloc_size) {
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent.width = (uint32_t)w;
    ici.extent.height = (uint32_t)h;
    ici.extent.depth = (uint32_t)(is_3d ? d : 1);
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult icr = pfn_vkCreateImage(s_dev, &ici, NULL, out_img);
    if (icr != VK_SUCCESS) {
        printf("[RHI:VK:ERR] vkCreateImage failed (%d, %dx%dx%d)\n", (int)icr, w, h, d);
        return false;
    }

    VkMemoryRequirements req;
    pfn_vkGetImageMemoryRequirements(s_dev, *out_img, &req);

    int blk = -1;
    VkDeviceSize bind_off = 0, alloc_off = 0, alloc_sz = req.size;
    if (use_suballoc) {
        if (!alloc_image_suballoc(req, &blk, out_mem, &bind_off, &alloc_off, &alloc_sz)) {
            pfn_vkDestroyImage(s_dev, *out_img, NULL);
            *out_img = VK_NULL_HANDLE;
            return false;
        }
    } else {
        uint32_t mt = find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) {
            pfn_vkDestroyImage(s_dev, *out_img, NULL);
            *out_img = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (pfn_vkAllocateMemory(s_dev, &mai, NULL, out_mem) != VK_SUCCESS) {
            printf("[RHI:VK:ERR] vkAllocateMemory failed (%dx%dx%d)\n", w, h, d);
            pfn_vkDestroyImage(s_dev, *out_img, NULL);
            *out_img = VK_NULL_HANDLE;
            return false;
        }
    }
    pfn_vkBindImageMemory(s_dev, *out_img, *out_mem, bind_off);

    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vci.image = *out_img;
    vci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange.aspectMask = aspect;
    vci.subresourceRange.baseMipLevel = 0;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.baseArrayLayer = 0;
    vci.subresourceRange.layerCount = 1;
    if (pfn_vkCreateImageView(s_dev, &vci, NULL, out_view) != VK_SUCCESS) {
        if (blk >= 0) free_image_suballoc(blk, alloc_off, alloc_sz);
        else pfn_vkFreeMemory(s_dev, *out_mem, NULL);
        pfn_vkDestroyImage(s_dev, *out_img, NULL);
        *out_mem = VK_NULL_HANDLE;
        *out_img = VK_NULL_HANDLE;
        return false;
    }
    if (out_block) *out_block = blk;
    if (out_alloc_off) *out_alloc_off = alloc_off;
    if (out_alloc_size) *out_alloc_size = alloc_sz;
    return true;
}

static bool create_image_and_view(int w, int h, int d, bool is_3d, VkFormat fmt,
                                  VkImageUsageFlags usage, VkImageAspectFlags aspect,
                                  VkImage *out_img, VkDeviceMemory *out_mem, VkImageView *out_view) {
    return create_image_and_view_ex(w, h, d, is_3d, fmt, usage, aspect, false,
                                    out_img, out_mem, out_view, NULL, NULL, NULL);
}

static void retire_handle(int kind, uint64_t handle) {
    if (!handle) return;
    FrameCtx *f = &s_frames[s_cur_frame];
    if (f->retired_count < MAX_RETIRED_PER_FRAME) {
        f->retired[f->retired_count].kind = kind;
        f->retired[f->retired_count].handle = handle;
        f->retired[f->retired_count].block_idx = -1;
        f->retired[f->retired_count].off = 0;
        f->retired[f->retired_count].sz = 0;
        f->retired_count++;
    } else {
        /* Rare overflow: wait idle and flush immediately */
        pfn_vkDeviceWaitIdle(s_dev);
        switch (kind) {
            case RETIRE_IMAGE:  pfn_vkDestroyImage(s_dev, (VkImage)handle, NULL); break;
            case RETIRE_VIEW:   pfn_vkDestroyImageView(s_dev, (VkImageView)handle, NULL); break;
            case RETIRE_MEM:    pfn_vkFreeMemory(s_dev, (VkDeviceMemory)handle, NULL); break;
            case RETIRE_BUFFER: pfn_vkDestroyBuffer(s_dev, (VkBuffer)handle, NULL); break;
            case RETIRE_FBO:    pfn_vkDestroyFramebuffer(s_dev, (VkFramebuffer)handle, NULL); break;
            case RETIRE_RP:     pfn_vkDestroyRenderPass(s_dev, (VkRenderPass)handle, NULL); break;
            case RETIRE_SHADER: pfn_vkDestroyShaderModule(s_dev, (VkShaderModule)handle, NULL); break;
            case RETIRE_PIPE:   pfn_vkDestroyPipeline(s_dev, (VkPipeline)handle, NULL); break;
        }
    }
}

static void drain_retired(FrameCtx *f) {
    for (int i = 0; i < f->retired_count; i++) {
        uint64_t h = f->retired[i].handle;
        switch (f->retired[i].kind) {
            case RETIRE_IMAGE:    pfn_vkDestroyImage(s_dev, (VkImage)h, NULL); break;
            case RETIRE_VIEW:     pfn_vkDestroyImageView(s_dev, (VkImageView)h, NULL); break;
            case RETIRE_MEM:      pfn_vkFreeMemory(s_dev, (VkDeviceMemory)h, NULL); break;
            case RETIRE_BUFFER:   pfn_vkDestroyBuffer(s_dev, (VkBuffer)h, NULL); break;
            case RETIRE_FBO:      pfn_vkDestroyFramebuffer(s_dev, (VkFramebuffer)h, NULL); break;
            case RETIRE_RP:       pfn_vkDestroyRenderPass(s_dev, (VkRenderPass)h, NULL); break;
            case RETIRE_SHADER:   pfn_vkDestroyShaderModule(s_dev, (VkShaderModule)h, NULL); break;
            case RETIRE_PIPE:     pfn_vkDestroyPipeline(s_dev, (VkPipeline)h, NULL); break;
            case RETIRE_SUBALLOC: free_image_suballoc(f->retired[i].block_idx, f->retired[i].off, f->retired[i].sz); break;
        }
    }
    f->retired_count = 0;
}

static void transition_image(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                             VkImageLayout old_l, VkImageLayout new_l,
                             VkPipelineStageFlags src_st, VkPipelineStageFlags dst_st,
                             VkAccessFlags src_ac, VkAccessFlags dst_ac, uint32_t unused) {
    (void)unused;
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.baseMipLevel = 0;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src_ac;
    b.dstAccessMask = dst_ac;
    pfn_vkCmdPipelineBarrier(cmd, src_st, dst_st, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkCommandBuffer s_imm_cmd = VK_NULL_HANDLE;
static VkFence s_imm_fence = VK_NULL_HANDLE;
static bool s_imm_in_use = false;

static void begin_frame_cmd_if_needed(void);
static void end_rp(void);
static void flush_batch(void);
static bool grow_ring_buffer(VkBuffer *buf, VkDeviceMemory *mem, uint8_t **map, size_t *cap,
                             size_t needed, VkBufferUsageFlags usage);

static VkCommandBuffer begin_immediate(void) {
    VkCommandBuffer cmd = s_imm_cmd;
    if (cmd != VK_NULL_HANDLE && s_imm_fence != VK_NULL_HANDLE) {
        s_imm_in_use = true;
        pfn_vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        pfn_vkBeginCommandBuffer(cmd, &bi);
        return cmd;
    }
    s_imm_in_use = false;
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    ai.commandPool = s_cmd_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    pfn_vkAllocateCommandBuffers(s_dev, &ai, &cmd);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfn_vkBeginCommandBuffer(cmd, &bi);
    return cmd;
}

static void submit_immediate(VkCommandBuffer cmd) {
    pfn_vkEndCommandBuffer(cmd);
    if (s_imm_in_use && cmd == s_imm_cmd && s_imm_fence != VK_NULL_HANDLE) {
        pfn_vkResetFences(s_dev, 1, &s_imm_fence);
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        pfn_vkQueueSubmit(s_gfx_q, 1, &si, s_imm_fence);
        pfn_vkWaitForFences(s_dev, 1, &s_imm_fence, VK_TRUE, UINT64_MAX);
        return;
    }
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    pfn_vkCreateFence(s_dev, &fci, NULL, &fence);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    pfn_vkQueueSubmit(s_gfx_q, 1, &si, fence);
    pfn_vkWaitForFences(s_dev, 1, &fence, VK_TRUE, UINT64_MAX);
    pfn_vkDestroyFence(s_dev, fence, NULL);
    pfn_vkResetCommandBuffer(cmd, 0);
}

static PFN_vkFreeCommandBuffers pfn_vkFreeCommandBuffers_dyn = NULL;
static void submit_immediate_and_free(VkCommandBuffer cmd) {
    submit_immediate(cmd);
    if (s_imm_in_use && cmd == s_imm_cmd) {
        s_imm_in_use = false;
        return;
    }
    if (pfn_vkFreeCommandBuffers_dyn) {
        pfn_vkFreeCommandBuffers_dyn(s_dev, s_cmd_pool, 1, &cmd);
    }
}

static bool ensure_staging(size_t need) {
    if (need <= s_stage_cap && s_stage_buf != VK_NULL_HANDLE) return true;
    size_t ncap = s_stage_cap ? s_stage_cap * 2 : STAGING_BASE_BYTES;
    while (ncap < need) ncap *= 2;
    if (s_stage_buf != VK_NULL_HANDLE) {
        pfn_vkUnmapMemory(s_dev, s_stage_mem);
        pfn_vkDestroyBuffer(s_dev, s_stage_buf, NULL);
        pfn_vkFreeMemory(s_dev, s_stage_mem, NULL);
        s_stage_buf = VK_NULL_HANDLE;
        s_stage_mem = VK_NULL_HANDLE;
        s_stage_map = NULL;
        s_stage_cap = 0;
    }
    if (!create_buffer(ncap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       &s_stage_buf, &s_stage_mem)) {
        return false;
    }
    pfn_vkMapMemory(s_dev, s_stage_mem, 0, (VkDeviceSize)ncap, 0, (void **)&s_stage_map);
    s_stage_cap = ncap;
    return true;
}

static void maybe_shrink_staging(void) {
    if (s_stage_cap > STAGING_SHRINK_THRESH) {
        pfn_vkUnmapMemory(s_dev, s_stage_mem);
        pfn_vkDestroyBuffer(s_dev, s_stage_buf, NULL);
        pfn_vkFreeMemory(s_dev, s_stage_mem, NULL);
        s_stage_buf = VK_NULL_HANDLE;
        s_stage_mem = VK_NULL_HANDLE;
        s_stage_map = NULL;
        s_stage_cap = 0;
        ensure_staging(STAGING_BASE_BYTES);
    }
}

/* ============================================================================
 * Pipeline Cache Disk Persistence
 * ============================================================================ */
static void get_pipe_cache_path(char *buf, size_t cap) {
#ifdef _WIN32
    const char *prof = getenv("USERPROFILE");
    if (prof && *prof) {
        snprintf(buf, cap, "%s\\T-Engine\\4.0\\shader_cache_vk\\vk_pipeline.cache", prof);
        return;
    }
#else
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(buf, cap, "%s/.t-engine/4.0/shader_cache_vk/vk_pipeline.cache", home);
        return;
    }
#endif
    snprintf(buf, cap, "vk_pipeline.cache");
}

static void load_pipe_cache(void) {
    char path[512];
    get_pipe_cache_path(path, sizeof(path));
    void *data = NULL;
    size_t sz = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long l = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (l > 0 && l < 64 * 1024 * 1024) {
            data = malloc((size_t)l);
            if (data && fread(data, 1, (size_t)l, f) == (size_t)l) sz = (size_t)l;
            else { free(data); data = NULL; }
        }
        fclose(f);
    }
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    ci.initialDataSize = sz;
    ci.pInitialData = data;
    pfn_vkCreatePipelineCache(s_dev, &ci, NULL, &s_pipe_cache);
    free(data);
}

static void save_pipe_cache(void) {
    if (s_pipe_cache == VK_NULL_HANDLE) return;
    size_t sz = 0;
    if (pfn_vkGetPipelineCacheData(s_dev, s_pipe_cache, &sz, NULL) != VK_SUCCESS || sz == 0) return;
    void *data = malloc(sz);
    if (!data) return;
    if (pfn_vkGetPipelineCacheData(s_dev, s_pipe_cache, &sz, data) == VK_SUCCESS) {
        char path[512], tmp[540];
        get_pipe_cache_path(path, sizeof(path));
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            fwrite(data, 1, sz, f);
            fflush(f);
            fclose(f);
#ifdef _WIN32
            MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
            rename(tmp, path);
#endif
        }
    }
    free(data);
}

/* ============================================================================
 * Debug Messenger
 * ============================================================================ */
static VKAPI_ATTR VkBool32 VKAPI_CALL vk_debug_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT *data,
    void *user_data)
{
    (void)types; (void)user_data;
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        s_val_errors++;
        printf("[RHI:VK:VALIDATION ERROR] %s\n", data->pMessage);
    } else if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        printf("[RHI:VK:VALIDATION WARN] %s\n", data->pMessage);
    }
    return VK_FALSE;
}

/* ============================================================================
 * RenderPass & Blend Helpers
 * ============================================================================ */
static VkRenderPass create_compat_render_pass(int num_colors, bool has_depth, bool load_clear) {
    VkAttachmentDescription atts[5];
    VkAttachmentReference col_refs[4];
    memset(atts, 0, sizeof(atts));
    for (int i = 0; i < num_colors; i++) {
        atts[i].format = VK_FORMAT_R8G8B8A8_UNORM;
        atts[i].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[i].loadOp = load_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[i].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        atts[i].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        col_refs[i].attachment = (uint32_t)i;
        col_refs[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    VkAttachmentReference dep_ref;
    dep_ref.attachment = (uint32_t)num_colors;
    dep_ref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    if (has_depth) {
        int d = num_colors;
        atts[d].format = s_depth_fmt;
        atts[d].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[d].loadOp = load_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        atts[d].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[d].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[d].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[d].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        atts[d].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }
    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = (uint32_t)num_colors;
    sub.pColorAttachments = col_refs;
    sub.pDepthStencilAttachment = has_depth ? &dep_ref : NULL;

    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpci.attachmentCount = (uint32_t)(num_colors + (has_depth ? 1 : 0));
    rpci.pAttachments = atts;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (pfn_vkCreateRenderPass(s_dev, &rpci, NULL, &rp) != VK_SUCCESS) return VK_NULL_HANDLE;
    return rp;
}

static VkBlendFactor gl_to_vk_blend(uint32_t gl_f) {
    switch (gl_f) {
        case GL_ZERO:                return VK_BLEND_FACTOR_ZERO;
        case GL_ONE:                 return VK_BLEND_FACTOR_ONE;
        case GL_SRC_COLOR:           return VK_BLEND_FACTOR_SRC_COLOR;
        case GL_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case GL_SRC_ALPHA:           return VK_BLEND_FACTOR_SRC_ALPHA;
        case GL_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case GL_DST_ALPHA:           return VK_BLEND_FACTOR_DST_ALPHA;
        case GL_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case GL_DST_COLOR:           return VK_BLEND_FACTOR_DST_COLOR;
        case GL_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        default:                     return VK_BLEND_FACTOR_ONE;
    }
}

/* ============================================================================
 * Sampler Cache
 * ============================================================================ */
static VkSampler get_sampler(RhiFilter min_f, RhiFilter mag_f, RhiWrap ws, RhiWrap wt) {
    for (int i = 0; i < MAX_SAMPLER_SLOTS; i++) {
        if (s_samplers[i].used &&
            s_samplers[i].min_f == min_f && s_samplers[i].mag_f == mag_f &&
            s_samplers[i].wrap_s == ws && s_samplers[i].wrap_t == wt) {
            return s_samplers[i].sampler;
        }
    }
    for (int i = 0; i < MAX_SAMPLER_SLOTS; i++) {
        if (!s_samplers[i].used) {
            VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
            sci.minFilter = (min_f == RHI_FILTER_NEAREST) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
            sci.magFilter = (mag_f == RHI_FILTER_NEAREST) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
            sci.addressModeU = (ws == RHI_WRAP_REPEAT) ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeV = (wt == RHI_WRAP_REPEAT) ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeW = sci.addressModeU;
            sci.maxLod = 1.0f;
            VkSampler samp = VK_NULL_HANDLE;
            if (pfn_vkCreateSampler(s_dev, &sci, NULL, &samp) != VK_SUCCESS) return VK_NULL_HANDLE;
            s_samplers[i].used = true;
            s_samplers[i].min_f = min_f;
            s_samplers[i].mag_f = mag_f;
            s_samplers[i].wrap_s = ws;
            s_samplers[i].wrap_t = wt;
            s_samplers[i].sampler = samp;
            return samp;
        }
    }
    return s_samplers[0].sampler;
}

/* ============================================================================
 * Textures (2D & 3D, Zero-Copy Pitched Upload)
 * ============================================================================ */
static void pack_to_rgba_staging(uint8_t *dst, int w, int h, RhiTexFormat fmt,
                                 const void *pixels, int row_pitch) {
    int bpp = (fmt == RHI_TEX_FMT_RGB8) ? 3 : 4;
    int stride = (row_pitch > 0) ? row_pitch : (w * bpp);
    const uint8_t *src = (const uint8_t *)pixels;
    if (fmt == RHI_TEX_FMT_RGBA8) {
        if (stride == w * 4) {
            memcpy(dst, src, (size_t)w * (size_t)h * 4);
        } else {
            for (int y = 0; y < h; y++) {
                memcpy(dst + (size_t)y * (size_t)w * 4, src + (size_t)y * (size_t)stride, (size_t)w * 4);
            }
        }
    } else if (fmt == RHI_TEX_FMT_BGRA8) {
        for (int y = 0; y < h; y++) {
            const uint8_t *sr = src + (size_t)y * (size_t)stride;
            uint8_t *dr = dst + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; x++) {
                dr[x * 4 + 0] = sr[x * 4 + 2];
                dr[x * 4 + 1] = sr[x * 4 + 1];
                dr[x * 4 + 2] = sr[x * 4 + 0];
                dr[x * 4 + 3] = sr[x * 4 + 3];
            }
        }
    } else { /* RHI_TEX_FMT_RGB8 -> RGBA8 */
        for (int y = 0; y < h; y++) {
            const uint8_t *sr = src + (size_t)y * (size_t)stride;
            uint8_t *dr = dst + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; x++) {
                dr[x * 4 + 0] = sr[x * 3 + 0];
                dr[x * 4 + 1] = sr[x * 3 + 1];
                dr[x * 4 + 2] = sr[x * 3 + 2];
                dr[x * 4 + 3] = 255;
            }
        }
    }
}

/* Deferred off-frame texture upload queue (batches zone-switch tile loads) */
typedef struct {
    RhiTex tex;
    int x, y, w, h, d;
    size_t off;
    size_t bytes;
} DeferTexUpload;

#define DEFER_FLUSH_BYTES (24u * 1024u * 1024u)
#define DEFER_FLUSH_OPS   512

static uint8_t *s_defer_cpu = NULL;
static size_t s_defer_cpu_len = 0;
static size_t s_defer_cpu_cap = 0;
static DeferTexUpload *s_defer_ops = NULL;
static int s_defer_count = 0;
static int s_defer_cap = 0;
static unsigned long long s_stat_deferred_uploads = 0;
static unsigned long long s_stat_deferred_batches = 0;

static void record_deferred_ops(VkCommandBuffer cmd, VkBuffer src_buf, VkDeviceSize base_off) {
    for (int i = 0; i < s_defer_count; i++) {
        const DeferTexUpload *op = &s_defer_ops[i];
        if (!op->tex || op->tex > MAX_TEX_SLOTS) continue;
        VkTexObj *t = &s_tex[op->tex - 1];
        if (!t->used) continue;

        VkPipelineStageFlags src_st = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkAccessFlags src_ac = 0;
        if (t->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            src_st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            src_ac = VK_ACCESS_SHADER_READ_BIT;
        } else if (t->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            src_st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            src_ac = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        } else if (t->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            src_st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            src_ac = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        }
        transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         t->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         src_st, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         src_ac, VK_ACCESS_TRANSFER_WRITE_BIT, 0);

        VkBufferImageCopy reg = {0};
        reg.bufferOffset = base_off + (VkDeviceSize)op->off;
        reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageOffset.x = op->x;
        reg.imageOffset.y = op->y;
        reg.imageExtent.width = (uint32_t)op->w;
        reg.imageExtent.height = (uint32_t)op->h;
        reg.imageExtent.depth = (uint32_t)op->d;
        pfn_vkCmdCopyBufferToImage(cmd, src_buf, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

        transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
        t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
}

static void flush_deferred_uploads_sync(void) {
    if (s_defer_count <= 0) return;
    if (s_defer_cpu_len > 0 && ensure_staging(s_defer_cpu_len)) {
        memcpy(s_stage_map, s_defer_cpu, s_defer_cpu_len);
        VkCommandBuffer cmd = begin_immediate();
        record_deferred_ops(cmd, s_stage_buf, 0);
        submit_immediate_and_free(cmd);
        s_stat_deferred_batches++;
        maybe_shrink_staging();
    }
    s_defer_count = 0;
    s_defer_cpu_len = 0;
}

static void flush_deferred_uploads_to_frame(FrameCtx *f) {
    if (s_defer_count <= 0) return;
    size_t off = (f->stage_off + 15u) & ~(size_t)15u;
    if (off + s_defer_cpu_len > f->stage_cap) {
        size_t need = (s_defer_cpu_len > f->stage_cap) ? s_defer_cpu_len : f->stage_cap * 2;
        if (!grow_ring_buffer(&f->stage_buf, &f->stage_mem, &f->stage_map, &f->stage_cap,
                              need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
            flush_deferred_uploads_sync();
            return;
        }
        off = 0;
    }
    if (s_defer_cpu_len > 0) {
        memcpy(f->stage_map + off, s_defer_cpu, s_defer_cpu_len);
    }
    begin_frame_cmd_if_needed();
    record_deferred_ops(f->cmd, f->stage_buf, (VkDeviceSize)off);
    f->stage_off = off + s_defer_cpu_len;
    s_stat_deferred_batches++;
    s_defer_count = 0;
    s_defer_cpu_len = 0;
}

static bool queue_deferred_upload(RhiTex tex, int x, int y, int w, int h, int d,
                                  RhiTexFormat fmt, const void *pixels, int row_pitch, size_t bytes) {
    size_t aligned_off = (s_defer_cpu_len + 15u) & ~(size_t)15u;
    if (aligned_off + bytes > s_defer_cpu_cap) {
        size_t new_cap = s_defer_cpu_cap ? s_defer_cpu_cap * 2 : (4u * 1024u * 1024u);
        while (new_cap < aligned_off + bytes) new_cap *= 2;
        uint8_t *nb = (uint8_t *)realloc(s_defer_cpu, new_cap);
        if (!nb) return false;
        s_defer_cpu = nb;
        s_defer_cpu_cap = new_cap;
    }
    if (s_defer_count >= s_defer_cap) {
        int new_op_cap = s_defer_cap ? s_defer_cap * 2 : 128;
        DeferTexUpload *no = (DeferTexUpload *)realloc(s_defer_ops, (size_t)new_op_cap * sizeof(DeferTexUpload));
        if (!no) return false;
        s_defer_ops = no;
        s_defer_cap = new_op_cap;
    }
    pack_to_rgba_staging(s_defer_cpu + aligned_off, w, h, fmt, pixels, row_pitch);
    DeferTexUpload *op = &s_defer_ops[s_defer_count++];
    op->tex = tex;
    op->x = x; op->y = y; op->w = w; op->h = h; op->d = d;
    op->off = aligned_off;
    op->bytes = bytes;
    s_defer_cpu_len = aligned_off + bytes;
    s_stat_deferred_uploads++;

    if (s_defer_cpu_len >= DEFER_FLUSH_BYTES || s_defer_count >= DEFER_FLUSH_OPS) {
        flush_deferred_uploads_sync();
    }
    return true;
}

static void upload_tex_region(VkTexObj *t, int x, int y, int w, int h, int d,
                              RhiTexFormat fmt, const void *pixels, int row_pitch) {
    if (!pixels || w <= 0 || h <= 0 || d <= 0) return;
    size_t bytes = (size_t)w * (size_t)h * (size_t)d * 4;

    /* Deferred batch upload when outside an active frame (zone-switch tile loads) */
    if (s_frame_depth == 0 && !t->is_3d && bytes <= ASYNC_UPLOAD_MAX_BYTES) {
        RhiTex tex_id = (RhiTex)((t - s_tex) + 1);
        if (queue_deferred_upload(tex_id, x, y, w, h, d, fmt, pixels, row_pitch, bytes)) {
            return;
        }
        goto sync_fallback;
    }

    /* Async per-frame staging ring upload: zero vkQueueSubmit / zero vkWaitForFences */
    if (s_frame_depth > 0 && !t->is_3d && bytes <= ASYNC_UPLOAD_MAX_BYTES) {
        FrameCtx *f = &s_frames[s_cur_frame];
        flush_batch();
        if (s_rp_active) end_rp();
        begin_frame_cmd_if_needed();

        size_t off = (f->stage_off + 15u) & ~(size_t)15u;
        if (off + bytes > f->stage_cap) {
            size_t need = (bytes > f->stage_cap) ? bytes : f->stage_cap * 2;
            if (!grow_ring_buffer(&f->stage_buf, &f->stage_mem, &f->stage_map, &f->stage_cap,
                                  need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
                goto sync_fallback;
            }
            off = 0;
        }

        pack_to_rgba_staging(f->stage_map + off, w, h, fmt, pixels, row_pitch);

        VkPipelineStageFlags src_st = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkAccessFlags src_ac = 0;
        if (t->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            src_st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            src_ac = VK_ACCESS_SHADER_READ_BIT;
        } else if (t->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            src_st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            src_ac = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        } else if (t->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            src_st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            src_ac = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        }
        transition_image(f->cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         t->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         src_st, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         src_ac, VK_ACCESS_TRANSFER_WRITE_BIT, 0);

        VkBufferImageCopy reg = {0};
        reg.bufferOffset = (VkDeviceSize)off;
        reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageOffset.x = x;
        reg.imageOffset.y = y;
        reg.imageExtent.width = (uint32_t)w;
        reg.imageExtent.height = (uint32_t)h;
        reg.imageExtent.depth = (uint32_t)d;
        pfn_vkCmdCopyBufferToImage(f->cmd, f->stage_buf, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

        transition_image(f->cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
        f->stage_off = off + bytes;
        t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        return;
    }

sync_fallback:
    if (s_defer_count > 0) flush_deferred_uploads_sync();
    if (!ensure_staging(bytes)) return;

    if (t->is_3d) {
        size_t slice_src = (size_t)w * (size_t)h * ((fmt == RHI_TEX_FMT_RGB8) ? 3 : 4);
        for (int z = 0; z < d; z++) {
            pack_to_rgba_staging(s_stage_map + (size_t)z * (size_t)w * (size_t)h * 4,
                                 w, h, fmt, (const uint8_t *)pixels + (size_t)z * slice_src, 0);
        }
    } else {
        pack_to_rgba_staging(s_stage_map, w, h, fmt, pixels, row_pitch);
    }

    VkCommandBuffer cmd = begin_immediate();
    transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                     t->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    VkBufferImageCopy reg = {0};
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageOffset.x = x;
    reg.imageOffset.y = y;
    reg.imageExtent.width = (uint32_t)w;
    reg.imageExtent.height = (uint32_t)h;
    reg.imageExtent.depth = (uint32_t)d;
    pfn_vkCmdCopyBufferToImage(cmd, s_stage_buf, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
    submit_immediate_and_free(cmd);
    t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    maybe_shrink_staging();
}

static RhiTex vk_tex_create_2d(int w, int h, RhiTexFormat fmt, const void *pixels, int row_pitch,
                               RhiFilter min_f, RhiFilter mag_f, RhiWrap wrap) {
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    int slot = -1;
    for (int i = 0; i < MAX_TEX_SLOTS; i++) {
        if (!s_tex[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        printf("[RHI:VK:ERR] out of texture slots (%d)\n", MAX_TEX_SLOTS);
        return 0;
    }

    VkTexObj *t = &s_tex[slot];
    memset(t, 0, sizeof(*t));
    t->mem_block = -1;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (!create_image_and_view_ex(w, h, 1, false, VK_FORMAT_R8G8B8A8_UNORM, usage, VK_IMAGE_ASPECT_COLOR_BIT,
                                  true, &t->image, &t->mem, &t->view,
                                  &t->mem_block, &t->mem_off, &t->mem_size)) {
        return 0;
    }
    t->used = true;
    t->is_3d = false;
    t->w = w; t->h = h; t->d = 1;
    t->min_f = min_f; t->mag_f = mag_f;
    t->wrap_s = wrap; t->wrap_t = wrap;
    t->layout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (pixels) {
        upload_tex_region(t, 0, 0, w, h, 1, fmt, pixels, row_pitch);
    } else if (s_frame_depth > 0) {
        FrameCtx *f = &s_frames[s_cur_frame];
        flush_batch();
        if (s_rp_active) end_rp();
        begin_frame_cmd_if_needed();
        transition_image(f->cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, VK_ACCESS_SHADER_READ_BIT, 0);
        t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
        VkCommandBuffer cmd = begin_immediate();
        transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, VK_ACCESS_SHADER_READ_BIT, 0);
        submit_immediate_and_free(cmd);
        t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    return (RhiTex)(slot + 1);
}

static RhiTex vk_tex_create_3d(int w, int h, int d, RhiTexFormat fmt, const void *pixels,
                               RhiFilter filter, RhiWrap wrap) {
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    if (d <= 0) d = 1;
    int slot = -1;
    for (int i = 0; i < MAX_TEX_SLOTS; i++) {
        if (!s_tex[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        printf("[RHI:VK:ERR] out of 3D texture slots (%d)\n", MAX_TEX_SLOTS);
        return 0;
    }

    VkTexObj *t = &s_tex[slot];
    memset(t, 0, sizeof(*t));
    t->mem_block = -1;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!create_image_and_view_ex(w, h, d, true, VK_FORMAT_R8G8B8A8_UNORM, usage, VK_IMAGE_ASPECT_COLOR_BIT,
                                  true, &t->image, &t->mem, &t->view,
                                  &t->mem_block, &t->mem_off, &t->mem_size)) {
        return 0;
    }
    t->used = true;
    t->is_3d = true;
    t->w = w; t->h = h; t->d = d;
    t->min_f = filter; t->mag_f = filter;
    t->wrap_s = wrap; t->wrap_t = wrap;
    t->layout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (pixels) {
        upload_tex_region(t, 0, 0, w, h, d, fmt, pixels, 0);
    } else {
        VkCommandBuffer cmd = begin_immediate();
        transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, VK_ACCESS_SHADER_READ_BIT, 0);
        submit_immediate_and_free(cmd);
        t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    return (RhiTex)(slot + 1);
}

static void vk_tex_update_2d(RhiTex tex, int x, int y, int w, int h,
                             RhiTexFormat fmt, const void *pixels, int row_pitch) {
    if (!tex || tex > MAX_TEX_SLOTS || !pixels) return;
    VkTexObj *t = &s_tex[tex - 1];
    if (!t->used) return;
    flush_batch();
    if (s_rp_active) end_rp();
    upload_tex_region(t, x, y, w, h, 1, fmt, pixels, row_pitch);
}

static void vk_tex_set_filter(RhiTex tex, RhiFilter min_f, RhiFilter mag_f) {
    if (!tex || tex > MAX_TEX_SLOTS) return;
    VkTexObj *t = &s_tex[tex - 1];
    if (!t->used) return;
    t->min_f = min_f; t->mag_f = mag_f;
}

static void vk_tex_set_wrap(RhiTex tex, RhiWrap ws, RhiWrap wt) {
    if (!tex || tex > MAX_TEX_SLOTS) return;
    VkTexObj *t = &s_tex[tex - 1];
    if (!t->used) return;
    t->wrap_s = ws; t->wrap_t = wt;
}

static void vk_tex_destroy(RhiTex tex) {
    if (!tex || tex > MAX_TEX_SLOTS) return;
    VkTexObj *t = &s_tex[tex - 1];
    if (!t->used) return;
    for (int i = 0; i < s_defer_count; i++) {
        if (s_defer_ops[i].tex == tex) s_defer_ops[i].tex = 0;
    }
    flush_batch();
    for (int u = 0; u < 4; u++) {
        if (s_bound_tex[u] == tex) s_bound_tex[u] = 0;
    }
    retire_handle(RETIRE_VIEW, (uint64_t)t->view);
    retire_handle(RETIRE_IMAGE, (uint64_t)t->image);
    if (t->mem_block >= 0) {
        retire_suballoc(t->mem_block, t->mem_off, t->mem_size);
    } else {
        retire_handle(RETIRE_MEM, (uint64_t)t->mem);
    }
    memset(t, 0, sizeof(*t));
}

static void vk_bind_texture(int unit, RhiTex tex, bool is_3d) {
    if (unit < 0 || unit >= 4) return;
    s_bound_tex[unit] = tex;
    s_bound_is3d[unit] = is_3d;
}

static void vk_tex_get_size(RhiTex tex, int *w, int *h) {
    if (tex && tex <= MAX_TEX_SLOTS && s_tex[tex - 1].used) {
        if (w) *w = s_tex[tex - 1].w;
        if (h) *h = s_tex[tex - 1].h;
    } else {
        if (w) *w = 0;
        if (h) *h = 0;
    }
}

static void vk_tex_read_pixels(RhiTex tex, RhiTexFormat fmt, void *out_pixels) {
    if (!tex || tex > MAX_TEX_SLOTS || !out_pixels) return;
    VkTexObj *t = &s_tex[tex - 1];
    if (!t->used) return;
    if (s_defer_count > 0) flush_deferred_uploads_sync();
    flush_batch();
    if (s_rp_active) end_rp();
    size_t rgba_bytes = (size_t)t->w * (size_t)t->h * 4;
    if (!ensure_staging(rgba_bytes)) return;
    VkCommandBuffer cmd = begin_immediate();
    VkImageLayout prev = t->layout;
    transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                     prev, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, VK_ACCESS_TRANSFER_READ_BIT, 0);
    VkBufferImageCopy reg = {0};
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageExtent.width = (uint32_t)t->w;
    reg.imageExtent.height = (uint32_t)t->h;
    reg.imageExtent.depth = 1;
    pfn_vkCmdCopyImageToBuffer(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_stage_buf, 1, &reg);
    transition_image(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, prev,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
    submit_immediate_and_free(cmd);

    uint8_t *dst = (uint8_t *)out_pixels;
    int px_count = t->w * t->h;
    if (fmt == RHI_TEX_FMT_RGBA8) {
        memcpy(dst, s_stage_map, rgba_bytes);
    } else if (fmt == RHI_TEX_FMT_BGRA8) {
        for (int i = 0; i < px_count; i++) {
            dst[i * 4 + 0] = s_stage_map[i * 4 + 2];
            dst[i * 4 + 1] = s_stage_map[i * 4 + 1];
            dst[i * 4 + 2] = s_stage_map[i * 4 + 0];
            dst[i * 4 + 3] = s_stage_map[i * 4 + 3];
        }
    } else {
        for (int i = 0; i < px_count; i++) {
            dst[i * 3 + 0] = s_stage_map[i * 4 + 0];
            dst[i * 3 + 1] = s_stage_map[i * 4 + 1];
            dst[i * 3 + 2] = s_stage_map[i * 4 + 2];
        }
    }
    maybe_shrink_staging();
}

/* ============================================================================
 * RenderPass Enter / Exit
 * ============================================================================ */
static void begin_frame_cmd_if_needed(void) {
    if (s_cmd_recording) return;
    FrameCtx *f = &s_frames[s_cur_frame];
    pfn_vkResetCommandBuffer(f->cmd, 0);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfn_vkBeginCommandBuffer(f->cmd, &bi);
    s_cmd_recording = true;
}

static void end_rp(void) {
    flush_batch();
    if (!s_rp_active) return;
    FrameCtx *f = &s_frames[s_cur_frame];
    pfn_vkCmdEndRenderPass(f->cmd);
    s_rp_active = false;
    /* Transition FBO textures back to SHADER_READ_ONLY_OPTIMAL */
    if (s_bound_fbo > 0 && s_bound_fbo <= MAX_FBO_SLOTS && s_fbos[s_bound_fbo - 1].used) {
        VkFboObj *fb = &s_fbos[s_bound_fbo - 1];
        for (int i = 0; i < fb->num_colors; i++) {
            RhiTex rt = fb->color_tex[i];
            if (rt && rt <= MAX_TEX_SLOTS && s_tex[rt - 1].used) {
                transition_image(f->cmd, s_tex[rt - 1].image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                 VK_ACCESS_SHADER_READ_BIT, 0);
                s_tex[rt - 1].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
        }
    } else if (s_bound_fbo == (RhiFbo)0xFFFFu && s_scratch_tex && s_scratch_tex <= MAX_TEX_SLOTS) {
        VkTexObj *t = &s_tex[s_scratch_tex - 1];
        if (t->used) {
            transition_image(f->cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                             VK_ACCESS_SHADER_READ_BIT, 0);
            t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
    }
}

static void ensure_rp_active(void) {
    if (s_rp_active) return;
    begin_frame_cmd_if_needed();
    FrameCtx *f = &s_frames[s_cur_frame];

    if (s_bound_fbo == 0) {
        if (s_scr_col_layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            transition_image(f->cmd, s_scr_col_img, VK_IMAGE_ASPECT_COLOR_BIT,
                             s_scr_col_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0);
            s_scr_col_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        s_active_rp = s_scr_rp;
        s_active_fb = s_scr_fbo;
        s_active_target_w = s_screen_w;
        s_active_target_h = s_screen_h;
        s_active_num_colors = 1;
        s_active_has_depth = true;
    } else if (s_bound_fbo == (RhiFbo)0xFFFFu && s_scratch_tex) {
        VkTexObj *t = &s_tex[s_scratch_tex - 1];
        transition_image(f->cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                         t->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0);
        t->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        s_active_rp = s_scratch_rp;
        s_active_fb = s_scratch_fb;
        s_active_target_w = s_scratch_w;
        s_active_target_h = s_scratch_h;
        s_active_num_colors = 1;
        s_active_has_depth = false;
    } else if (s_bound_fbo <= MAX_FBO_SLOTS && s_fbos[s_bound_fbo - 1].used) {
        VkFboObj *fb = &s_fbos[s_bound_fbo - 1];
        for (int i = 0; i < fb->num_colors; i++) {
            VkTexObj *t = &s_tex[fb->color_tex[i] - 1];
            transition_image(f->cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             t->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0);
            t->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        s_active_rp = fb->render_pass;
        s_active_fb = fb->framebuffer;
        s_active_target_w = fb->w;
        s_active_target_h = fb->h;
        s_active_num_colors = fb->num_colors;
        s_active_has_depth = true;
    } else {
        return;
    }

    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = s_active_rp;
    rbi.framebuffer = s_active_fb;
    rbi.renderArea.offset.x = 0;
    rbi.renderArea.offset.y = 0;
    rbi.renderArea.extent.width = (uint32_t)s_active_target_w;
    rbi.renderArea.extent.height = (uint32_t)s_active_target_h;
    pfn_vkCmdBeginRenderPass(f->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    s_rp_active = true;
}

/* ============================================================================
 * FBOs
 * ============================================================================ */
static RhiFbo vk_fbo_create(int w, int h, int num_textures, RhiTex *out_textures) {
    if (w <= 0 || h <= 0 || num_textures < 1 || num_textures > 4) return 0;
    int slot = -1;
    for (int i = 0; i < MAX_FBO_SLOTS; i++) {
        if (!s_fbos[i].used) { slot = i; break; }
    }
    if (slot < 0) return 0;
    VkFboObj *fb = &s_fbos[slot];
    memset(fb, 0, sizeof(*fb));
    fb->w = w; fb->h = h; fb->num_colors = num_textures;

    VkImageView views[5];
    for (int i = 0; i < num_textures; i++) {
        RhiTex t = vk_tex_create_2d(w, h, RHI_TEX_FMT_RGBA8, NULL, 0,
                                    RHI_FILTER_LINEAR, RHI_FILTER_LINEAR, RHI_WRAP_REPEAT);
        if (!t) return 0;
        fb->color_tex[i] = t;
        out_textures[i] = t;
        views[i] = s_tex[t - 1].view;
    }
    if (!create_image_and_view(w, h, 1, false, s_depth_fmt,
                               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                               VK_IMAGE_ASPECT_DEPTH_BIT,
                               &fb->depth_img, &fb->depth_mem, &fb->depth_view)) {
        return 0;
    }
    VkCommandBuffer cmd = begin_immediate();
    transition_image(cmd, fb->depth_img, VK_IMAGE_ASPECT_DEPTH_BIT,
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                     0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0);
    submit_immediate_and_free(cmd);
    views[num_textures] = fb->depth_view;

    fb->render_pass = create_compat_render_pass(num_textures, true, false);
    VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fci.renderPass = fb->render_pass;
    fci.attachmentCount = (uint32_t)(num_textures + 1);
    fci.pAttachments = views;
    fci.width = (uint32_t)w;
    fci.height = (uint32_t)h;
    fci.layers = 1;
    if (pfn_vkCreateFramebuffer(s_dev, &fci, NULL, &fb->framebuffer) != VK_SUCCESS) {
        return 0;
    }
    fb->used = true;
    return (RhiFbo)(slot + 1);
}

static void vk_fbo_destroy(RhiFbo fbo) {
    if (!fbo || fbo > MAX_FBO_SLOTS) return;
    VkFboObj *fb = &s_fbos[fbo - 1];
    if (!fb->used) return;
    if (s_bound_fbo == fbo) {
        end_rp();
        s_bound_fbo = 0;
    }
    retire_handle(RETIRE_FBO, (uint64_t)fb->framebuffer);
    retire_handle(RETIRE_RP, (uint64_t)fb->render_pass);
    retire_handle(RETIRE_VIEW, (uint64_t)fb->depth_view);
    retire_handle(RETIRE_IMAGE, (uint64_t)fb->depth_img);
    retire_handle(RETIRE_MEM, (uint64_t)fb->depth_mem);
    memset(fb, 0, sizeof(*fb));
}

static void flush_out_of_frame_cmd(void) {
    if (s_frame_depth != 0 || !s_cmd_recording) return;
    end_rp();
    FrameCtx *f = &s_frames[s_cur_frame];
    pfn_vkEndCommandBuffer(f->cmd);
    s_cmd_recording = false;
    pfn_vkResetFences(s_dev, 1, &f->fence);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f->cmd;
    pfn_vkQueueSubmit(s_gfx_q, 1, &si, f->fence);
    pfn_vkWaitForFences(s_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
    drain_retired(f);
    pfn_vkResetDescriptorPool(s_dev, f->desc_pool, 0);
    for (int ep = 0; ep < f->extra_pool_count; ep++) {
        if (f->extra_pools[ep]) pfn_vkResetDescriptorPool(s_dev, f->extra_pools[ep], 0);
    }
    f->active_pool_idx = -1;
    f->vert_off = 0;
    f->ubo_off = 0;
    f->stage_off = 0;
}

static void vk_fbo_bind(RhiFbo fbo) {
    if (s_bound_fbo == fbo) return;
    if (fbo != 0 && s_defer_count > 0) flush_deferred_uploads_sync();
    if (s_rp_active) end_rp();
    s_bound_fbo = fbo;
    if (fbo == 0 && s_frame_depth == 0 && s_cmd_recording) {
        flush_out_of_frame_cmd();
    }
}

static RhiFbo vk_fbo_get_bound(void) { return s_bound_fbo; }

static void vk_push_viewport(void);
static void vk_pop_viewport(void);
static void vk_set_viewport(int x, int y, int w, int h);

static void vk_fbo_begin_texture(RhiTex tex, int w, int h) {
    if (!tex || tex > MAX_TEX_SLOTS || !s_tex[tex - 1].used) return;
    if (s_defer_count > 0) flush_deferred_uploads_sync();
    if (s_frame_depth == 0 && !s_cmd_recording) {
        FrameCtx *f = &s_frames[s_cur_frame];
        pfn_vkWaitForFences(s_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
        drain_retired(f);
    }
    if (s_rp_active) end_rp();
    if (s_scratch_fb != VK_NULL_HANDLE) retire_handle(RETIRE_FBO, (uint64_t)s_scratch_fb);
    if (s_scratch_rp == VK_NULL_HANDLE) s_scratch_rp = create_compat_render_pass(1, false, false);
    VkImageView v = s_tex[tex - 1].view;
    VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fci.renderPass = s_scratch_rp;
    fci.attachmentCount = 1;
    fci.pAttachments = &v;
    fci.width = (uint32_t)w;
    fci.height = (uint32_t)h;
    fci.layers = 1;
    pfn_vkCreateFramebuffer(s_dev, &fci, NULL, &s_scratch_fb);
    s_scratch_tex = tex;
    s_scratch_w = w;
    s_scratch_h = h;
    s_bound_fbo = (RhiFbo)0xFFFFu;
    vk_push_viewport();
    vk_set_viewport(0, 0, w, h);
}

static void vk_fbo_end_texture(RhiFbo restore_fbo) {
    if (s_rp_active) end_rp();
    s_scratch_tex = 0;
    s_bound_fbo = restore_fbo;
    vk_pop_viewport();
    if (s_frame_depth == 0 && s_cmd_recording) {
        flush_out_of_frame_cmd();
    }
}

/* ============================================================================
 * Shaders & Programs
 * ============================================================================ */
static RhiShader vk_shader_create(const char *glsl_src, bool is_vertex) {
    if (!glsl_src) return 0;
    for (int i = 0; i < MAX_SHADER_SLOTS; i++) {
        if (!s_shaders[i].used) {
            s_shaders[i].used = true;
            s_shaders[i].is_vertex = is_vertex;
            s_shaders[i].src = strdup(glsl_src);
            return (RhiShader)(i + 1);
        }
    }
    return 0;
}

static void vk_shader_destroy(RhiShader sh) {
    if (!sh || sh > MAX_SHADER_SLOTS) return;
    if (s_shaders[sh - 1].used) {
        free(s_shaders[sh - 1].src);
        memset(&s_shaders[sh - 1], 0, sizeof(VkShaderObj));
    }
}

static RhiProgram vk_program_create(void) {
    for (int i = 0; i < MAX_PROG_SLOTS; i++) {
        if (!s_progs[i].used) {
            memset(&s_progs[i], 0, sizeof(VkProgObj));
            s_progs[i].used = true;
            for (int k = 0; k < TE4_MAX_SAMPLERS; k++) s_progs[i].sampler_unit[k] = k;
            return (RhiProgram)(i + 1);
        }
    }
    return 0;
}

static void vk_program_attach(RhiProgram prog, RhiShader sh) {
    if (!prog || prog > MAX_PROG_SLOTS || !sh || sh > MAX_SHADER_SLOTS) return;
    VkProgObj *p = &s_progs[prog - 1];
    if (!p->used || !s_shaders[sh - 1].used) return;
    if (s_shaders[sh - 1].is_vertex) p->vs_sh = sh;
    else p->fs_sh = sh;
}

static VkShaderModule make_shader_module(const uint32_t *code, size_t words) {
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = words * 4;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    if (pfn_vkCreateShaderModule(s_dev, &ci, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

static void init_prog_defaults(VkProgObj *p) {
    if (p->transpiled.vs_ubo_size > 0) {
        p->vs_ubo_cpu = (uint8_t *)calloc(p->transpiled.vs_ubo_size, 1);
    }
    if (p->transpiled.fs_ubo_size > 0) {
        p->fs_ubo_cpu = (uint8_t *)calloc(p->transpiled.fs_ubo_size, 1);
    }
    for (int i = 0; i < p->transpiled.uniform_count; i++) {
        Te4UniformInfo *u = &p->transpiled.uniforms[i];
        if (!u->has_default) continue;
        uint8_t *dst = u->in_vs ? p->vs_ubo_cpu : p->fs_ubo_cpu;
        if (!dst) continue;
        if (u->type == TE4_UNIFORM_FLOAT) {
            memcpy(dst + u->offset, &u->default_val[0], 4);
        } else if (u->type == TE4_UNIFORM_INT) {
            int32_t iv = (int32_t)u->default_val[0];
            memcpy(dst + u->offset, &iv, 4);
        } else if (u->type == TE4_UNIFORM_VEC2) {
            memcpy(dst + u->offset, u->default_val, 8);
        } else if (u->type == TE4_UNIFORM_VEC3) {
            memcpy(dst + u->offset, u->default_val, 12);
        } else if (u->type == TE4_UNIFORM_VEC4) {
            memcpy(dst + u->offset, u->default_val, 16);
        }
    }
    p->ubo_dirty = true;
}

static bool vk_program_link(RhiProgram prog) {
    if (!prog || prog > MAX_PROG_SLOTS) return false;
    VkProgObj *p = &s_progs[prog - 1];
    if (!p->used) return false;
    const char *vs_src = (p->vs_sh && p->vs_sh <= MAX_SHADER_SLOTS && s_shaders[p->vs_sh - 1].used)
                         ? s_shaders[p->vs_sh - 1].src : NULL;
    const char *fs_src = (p->fs_sh && p->fs_sh <= MAX_SHADER_SLOTS && s_shaders[p->fs_sh - 1].used)
                         ? s_shaders[p->fs_sh - 1].src : NULL;
    if (!fs_src) return false;
    bool hit = false;
    if (!te4_glsl_transpile_program(vs_src, fs_src, &p->transpiled, &hit)) {
        printf("[RHI:VK] Shader transpile failed: %s\n", p->transpiled.error_log);
        return false;
    }
    p->vs_mod = make_shader_module(p->transpiled.vs_spv, p->transpiled.vs_spv_words);
    p->fs_mod = make_shader_module(p->transpiled.fs_spv, p->transpiled.fs_spv_words);
    if (p->vs_mod == VK_NULL_HANDLE || p->fs_mod == VK_NULL_HANDLE) return false;
    init_prog_defaults(p);
    p->linked = true;
    return true;
}

static void vk_program_destroy(RhiProgram prog) {
    if (!prog || prog > MAX_PROG_SLOTS || prog == s_default_prog) return;
    VkProgObj *p = &s_progs[prog - 1];
    if (!p->used) return;
    flush_batch();
    if (s_bound_prog == prog) s_bound_prog = 0;
    for (int i = 0; i < MAX_PIPELINE_SLOTS; i++) {
        if (s_pipes[i].used && s_pipes[i].key.prog == prog) {
            retire_handle(RETIRE_PIPE, (uint64_t)s_pipes[i].pipe);
            memset(&s_pipes[i], 0, sizeof(VkPipeEntry));
        }
    }
    retire_handle(RETIRE_SHADER, (uint64_t)p->vs_mod);
    retire_handle(RETIRE_SHADER, (uint64_t)p->fs_mod);
    free(p->vs_ubo_cpu);
    free(p->fs_ubo_cpu);
    te4_glsl_free_program(&p->transpiled);
    memset(p, 0, sizeof(*p));
}

static void vk_use_program(RhiProgram prog) {
    s_bound_prog = prog;
}

static RhiProgram vk_get_bound_program(void) { return s_bound_prog; }

static int vk_prog_uniform_loc(RhiProgram prog, const char *name) {
    if (!prog || prog > MAX_PROG_SLOTS || !name) return -1;
    VkProgObj *p = &s_progs[prog - 1];
    if (!p->linked) return -1;
    for (int i = 0; i < p->transpiled.uniform_count; i++) {
        if (strcmp(p->transpiled.uniforms[i].name, name) == 0) return i;
    }
    return -1;
}

static int vk_prog_active_uniform_count(RhiProgram prog) {
    if (!prog || prog > MAX_PROG_SLOTS) return 0;
    return s_progs[prog - 1].linked ? s_progs[prog - 1].transpiled.uniform_count : 0;
}

static bool vk_prog_active_uniform_info(RhiProgram prog, int idx, char *name_out, int name_cap,
                                        int *type_out, int *loc_out) {
    if (!prog || prog > MAX_PROG_SLOTS) return false;
    VkProgObj *p = &s_progs[prog - 1];
    if (!p->linked || idx < 0 || idx >= p->transpiled.uniform_count) return false;
    Te4UniformInfo *u = &p->transpiled.uniforms[idx];
    if (name_out && name_cap > 0) {
        strncpy(name_out, u->name, (size_t)name_cap - 1);
        name_out[name_cap - 1] = '\0';
    }
    if (type_out) *type_out = (u->type >= 5) ? 5 : (int)u->type;
    if (loc_out) *loc_out = idx;
    return true;
}

static void write_uniform_floats(RhiProgram prog, int loc, int count, int comps, const float *v) {
    if (!prog || prog > MAX_PROG_SLOTS || loc < 0 || !v || count <= 0) return;
    VkProgObj *p = &s_progs[prog - 1];
    if (!p->linked || loc >= p->transpiled.uniform_count) return;
    Te4UniformInfo *u = &p->transpiled.uniforms[loc];
    if (u->type == TE4_UNIFORM_SAMPLER2D || u->type == TE4_UNIFORM_SAMPLER3D) return;
    uint8_t *dst = u->in_vs ? p->vs_ubo_cpu : p->fs_ubo_cpu;
    uint32_t max_sz = u->in_vs ? p->transpiled.vs_ubo_size : p->transpiled.fs_ubo_size;
    if (!dst) return;
    int max_n = (u->array_len > 0) ? (int)u->array_len : 1;
    if (count > max_n) count = max_n;
    size_t copy_bytes = (size_t)comps * sizeof(float);
    for (int i = 0; i < count; i++) {
        size_t off = (size_t)u->offset + (size_t)i * (size_t)u->array_stride;
        if (off + copy_bytes <= max_sz) {
            memcpy(dst + off, v + i * comps, copy_bytes);
        }
    }
    p->ubo_dirty = true;
}

static void vk_prog_set_1fv(RhiProgram p, int l, int c, const float *v) { write_uniform_floats(p, l, c, 1, v); }
static void vk_prog_set_2fv(RhiProgram p, int l, int c, const float *v) { write_uniform_floats(p, l, c, 2, v); }
static void vk_prog_set_3fv(RhiProgram p, int l, int c, const float *v) { write_uniform_floats(p, l, c, 3, v); }
static void vk_prog_set_4fv(RhiProgram p, int l, int c, const float *v) { write_uniform_floats(p, l, c, 4, v); }

static void vk_prog_set_1iv(RhiProgram prog, int loc, int count, const int *v) {
    if (!prog || prog > MAX_PROG_SLOTS || loc < 0 || !v || count <= 0) return;
    VkProgObj *p = &s_progs[prog - 1];
    if (!p->linked || loc >= p->transpiled.uniform_count) return;
    Te4UniformInfo *u = &p->transpiled.uniforms[loc];
    if (u->type == TE4_UNIFORM_SAMPLER2D || u->type == TE4_UNIFORM_SAMPLER3D) {
        int slot = u->binding - 2;
        if (slot >= 0 && slot < TE4_MAX_SAMPLERS) {
            int unit = v[0];
            if (unit < 0) unit = 0;
            if (unit > 3) unit = 3;
            p->sampler_unit[slot] = unit;
        }
        return;
    }
    uint8_t *dst = u->in_vs ? p->vs_ubo_cpu : p->fs_ubo_cpu;
    uint32_t max_sz = u->in_vs ? p->transpiled.vs_ubo_size : p->transpiled.fs_ubo_size;
    if (!dst || u->offset + 4 > max_sz) return;
    int32_t iv = (int32_t)v[0];
    memcpy(dst + u->offset, &iv, 4);
    p->ubo_dirty = true;
}

/* ============================================================================
 * Pipeline Cache
 * ============================================================================ */
static VkPipeline get_or_create_pipeline(const VkPipeKey *key) {
    for (int i = 0; i < MAX_PIPELINE_SLOTS; i++) {
        if (s_pipes[i].used && memcmp(&s_pipes[i].key, key, sizeof(VkPipeKey)) == 0) {
            return s_pipes[i].pipe;
        }
    }
    int slot = -1;
    for (int i = 0; i < MAX_PIPELINE_SLOTS; i++) {
        if (!s_pipes[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        printf("[RHI:VK:ERR] out of pipeline slots (%d)\n", MAX_PIPELINE_SLOTS);
        return VK_NULL_HANDLE;
    }

    VkProgObj *p = &s_progs[key->prog - 1];
    VkPipelineShaderStageCreateInfo stages[2];
    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = p->vs_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = p->fs_mod;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bind = { 0, sizeof(RhiVertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription attrs[3] = {
        { 0, 0, VK_FORMAT_R32G32B32_SFLOAT,    (uint32_t)offsetof(RhiVertex, x) },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT,       (uint32_t)offsetof(RhiVertex, u) },
        { 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, (uint32_t)offsetof(RhiVertex, r) },
    };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &bind;
    vi.vertexAttributeDescriptionCount = 3;
    vi.pVertexAttributeDescriptions = attrs;

    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = (VkPrimitiveTopology)key->prim;

    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = (key->has_depth && key->depth_test) ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = ds.depthTestEnable;
    ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkPipelineColorBlendAttachmentState cb_atts[4];
    memset(cb_atts, 0, sizeof(cb_atts));
    for (uint32_t i = 0; i < key->num_colors; i++) {
        cb_atts[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                    VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        if (key->blend_mode == (uint32_t)RHI_BLEND_NONE) {
            cb_atts[i].blendEnable = VK_FALSE;
        } else {
            cb_atts[i].blendEnable = VK_TRUE;
            cb_atts[i].colorBlendOp = VK_BLEND_OP_ADD;
            cb_atts[i].alphaBlendOp = VK_BLEND_OP_ADD;
            if (key->blend_mode == 0xFEu) {
                cb_atts[i].srcColorBlendFactor = gl_to_vk_blend(key->blend_src);
                cb_atts[i].dstColorBlendFactor = gl_to_vk_blend(key->blend_dst);
                cb_atts[i].srcAlphaBlendFactor = cb_atts[i].srcColorBlendFactor;
                cb_atts[i].dstAlphaBlendFactor = cb_atts[i].dstColorBlendFactor;
            } else {
                switch ((RhiBlendMode)key->blend_mode) {
                    case RHI_BLEND_SHINY:
                        cb_atts[i].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                        cb_atts[i].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
                        break;
                    case RHI_BLEND_ADDITIVE:
                        cb_atts[i].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                        cb_atts[i].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
                        break;
                    case RHI_BLEND_MIXED:
                        cb_atts[i].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                        cb_atts[i].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                        break;
                    default:
                        cb_atts[i].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                        cb_atts[i].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                        break;
                }
                cb_atts[i].srcAlphaBlendFactor = cb_atts[i].srcColorBlendFactor;
                cb_atts[i].dstAlphaBlendFactor = cb_atts[i].dstColorBlendFactor;
            }
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = key->num_colors;
    cb.pAttachments = cb_atts;

    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo pci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pci.stageCount = 2;
    pci.pStages = stages;
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &ds;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &dyn;
    pci.layout = s_pipe_layout;
    pci.renderPass = (VkRenderPass)key->rp_compat;

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult pr = pfn_vkCreateGraphicsPipelines(s_dev, s_pipe_cache, 1, &pci, NULL, &pipe);
    if (pr != VK_SUCCESS) {
        printf("[RHI:VK:ERR] vkCreateGraphicsPipelines failed (%d)\n", (int)pr);
        return VK_NULL_HANDLE;
    }
    s_pipes[slot].used = true;
    s_pipes[slot].key = *key;
    s_pipes[slot].pipe = pipe;
    return pipe;
}

/* ============================================================================
 * State & Clear
 * ============================================================================ */
static void vk_set_viewport(int x, int y, int w, int h) {
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    s_cur_vp[0] = x; s_cur_vp[1] = y; s_cur_vp[2] = w; s_cur_vp[3] = h;
}

static void vk_push_viewport(void) {
    if (s_vp_top < 16) {
        memcpy(s_vp_stack[s_vp_top], s_cur_vp, sizeof(s_cur_vp));
        s_vp_top++;
    }
}

static void vk_pop_viewport(void) {
    if (s_vp_top > 0) {
        s_vp_top--;
        memcpy(s_cur_vp, s_vp_stack[s_vp_top], sizeof(s_cur_vp));
    }
}

static void vk_set_scissor(bool enable, int x, int y, int w, int h) {
    s_scissor_en = enable;
    s_scissor[0] = x; s_scissor[1] = y;
    s_scissor[2] = (w < 0) ? 0 : w;
    s_scissor[3] = (h < 0) ? 0 : h;
}

static void vk_set_clear_color(float r, float g, float b, float a) {
    s_clear_col[0] = r; s_clear_col[1] = g; s_clear_col[2] = b; s_clear_col[3] = a;
}

static void vk_clear(bool color, bool depth) {
    if (!color && !depth) return;
    flush_batch();
    ensure_rp_active();
    FrameCtx *f = &s_frames[s_cur_frame];
    VkClearAttachment atts[5];
    uint32_t count = 0;
    if (color) {
        for (int i = 0; i < s_active_num_colors; i++) {
            atts[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            atts[count].colorAttachment = (uint32_t)i;
            atts[count].clearValue.color.float32[0] = s_clear_col[0];
            atts[count].clearValue.color.float32[1] = s_clear_col[1];
            atts[count].clearValue.color.float32[2] = s_clear_col[2];
            atts[count].clearValue.color.float32[3] = s_clear_col[3];
            count++;
        }
    }
    if (depth && s_active_has_depth) {
        atts[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        atts[count].colorAttachment = 0;
        atts[count].clearValue.depthStencil.depth = 1.0f;
        atts[count].clearValue.depthStencil.stencil = 0;
        count++;
    }
    if (count == 0) return;
    VkClearRect cr;
    if (s_scissor_en) {
        int x0 = s_scissor[0] < 0 ? 0 : s_scissor[0];
        int y0 = s_scissor[1] < 0 ? 0 : s_scissor[1];
        int w0 = s_scissor[2];
        int h0 = s_scissor[3];
        if (x0 + w0 > s_active_target_w) w0 = s_active_target_w - x0;
        if (y0 + h0 > s_active_target_h) h0 = s_active_target_h - y0;
        if (w0 <= 0 || h0 <= 0) return;
        cr.rect.offset.x = x0;
        cr.rect.offset.y = y0;
        cr.rect.extent.width = (uint32_t)w0;
        cr.rect.extent.height = (uint32_t)h0;
    } else {
        cr.rect.offset.x = 0;
        cr.rect.offset.y = 0;
        cr.rect.extent.width = (uint32_t)s_active_target_w;
        cr.rect.extent.height = (uint32_t)s_active_target_h;
    }
    cr.baseArrayLayer = 0;
    cr.layerCount = 1;
    pfn_vkCmdClearAttachments(f->cmd, count, atts, 1, &cr);
}

static void vk_set_blend(RhiBlendMode mode) { s_blend_mode = mode; s_blend_is_raw = false; }
static void vk_set_blend_raw(uint32_t s, uint32_t d) { s_blend_is_raw = true; s_blend_raw_s = s; s_blend_raw_d = d; }
static void vk_set_depth_test(bool enable) { s_depth_test = enable; }

/* ============================================================================
 * Drawing with Ring Buffers + Coalescing
 * ============================================================================ */
static bool is_tex_attached_to_bound_fbo(RhiTex tex) {
    if (!tex || s_bound_fbo == 0) return false;
    if (s_bound_fbo == (RhiFbo)0xFFFFu) return (tex == s_scratch_tex);
    if (s_bound_fbo <= MAX_FBO_SLOTS && s_fbos[s_bound_fbo - 1].used) {
        VkFboObj *fb = &s_fbos[s_bound_fbo - 1];
        for (int i = 0; i < fb->num_colors; i++) {
            if (fb->color_tex[i] == tex) return true;
        }
    }
    return false;
}

static void flush_batch(void) {
    if (!s_batch_active || s_batch_vcount == 0) {
        s_batch_active = false;
        s_batch_vcount = 0;
        return;
    }
    FrameCtx *f = &s_frames[s_cur_frame];
    VkViewport vp;
    vp.x = (float)s_batch_vp[0];
    vp.y = (float)s_batch_vp[1];
    vp.width = (float)s_batch_vp[2];
    vp.height = (float)s_batch_vp[3];
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    if (vp.width <= 0.0f) vp.width = (float)s_active_target_w;
    if (vp.height <= 0.0f) vp.height = (float)s_active_target_h;
    pfn_vkCmdSetViewport(f->cmd, 0, 1, &vp);

    VkRect2D sc;
    if (s_batch_sc_en) {
        int x0 = s_batch_sc[0] < 0 ? 0 : s_batch_sc[0];
        int y0 = s_batch_sc[1] < 0 ? 0 : s_batch_sc[1];
        int w0 = s_batch_sc[2];
        int h0 = s_batch_sc[3];
        if (x0 + w0 > s_active_target_w) w0 = s_active_target_w - x0;
        if (y0 + h0 > s_active_target_h) h0 = s_active_target_h - y0;
        if (w0 < 0) w0 = 0;
        if (h0 < 0) h0 = 0;
        sc.offset.x = x0; sc.offset.y = y0;
        sc.extent.width = (uint32_t)w0; sc.extent.height = (uint32_t)h0;
    } else {
        sc.offset.x = 0; sc.offset.y = 0;
        sc.extent.width = (uint32_t)s_active_target_w;
        sc.extent.height = (uint32_t)s_active_target_h;
    }
    pfn_vkCmdSetScissor(f->cmd, 0, 1, &sc);

    pfn_vkCmdBindPipeline(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_batch_pipe);
    pfn_vkCmdBindDescriptorSets(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pipe_layout,
                                0, 1, &s_batch_dset, 0, NULL);
    VkDeviceSize off = (VkDeviceSize)s_batch_voff;
    pfn_vkCmdBindVertexBuffers(f->cmd, 0, 1, &f->vert_buf, &off);
    pfn_vkCmdDraw(f->cmd, s_batch_vcount, 1, 0, 0);

    s_batch_active = false;
    s_batch_vcount = 0;
}

static bool grow_ring_buffer(VkBuffer *buf, VkDeviceMemory *mem, uint8_t **map, size_t *cap,
                             size_t needed, VkBufferUsageFlags usage) {
    size_t ncap = (*cap) * 2;
    while (ncap < needed) ncap *= 2;
    VkBuffer nb = VK_NULL_HANDLE;
    VkDeviceMemory nm = VK_NULL_HANDLE;
    if (!create_buffer(ncap, usage,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       &nb, &nm)) {
        return false;
    }
    uint8_t *nmap = NULL;
    pfn_vkMapMemory(s_dev, nm, 0, (VkDeviceSize)ncap, 0, (void **)&nmap);
    /* Retire old buffer after frame fence finishes */
    pfn_vkUnmapMemory(s_dev, *mem);
    retire_handle(RETIRE_BUFFER, (uint64_t)*buf);
    retire_handle(RETIRE_MEM, (uint64_t)*mem);
    *buf = nb; *mem = nm; *map = nmap; *cap = ncap;
    return true;
}

static VkDescriptorPool create_frame_desc_pool(void) {
    VkDescriptorPoolSize psizes[2] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, DESC_POOL_SETS * 2u },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, DESC_POOL_SETS * 4u }
    };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = DESC_POOL_SETS;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = psizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = pfn_vkCreateDescriptorPool(s_dev, &dpci, NULL, &pool);
    if (r != VK_SUCCESS) {
        printf("[RHI:VK:ERR] vkCreateDescriptorPool failed (%d)\n", (int)r);
        return VK_NULL_HANDLE;
    }
    return pool;
}

static VkDescriptorSet alloc_and_write_dset(FrameCtx *f, VkProgObj *p, uint32_t mgen) {
    size_t min_align = (size_t)(s_phys_props.limits.minUniformBufferOffsetAlignment ?
                                s_phys_props.limits.minUniformBufferOffsetAlignment : 256);
    size_t vs_sz = p->transpiled.vs_ubo_size ? p->transpiled.vs_ubo_size : 64;
    size_t fs_sz = p->transpiled.fs_ubo_size ? p->transpiled.fs_ubo_size : 16;
    size_t vs_off = align_up_sz(f->ubo_off, min_align);
    size_t fs_off = align_up_sz(vs_off + vs_sz, min_align);
    if (fs_off + fs_sz > f->ubo_cap) {
        flush_batch();
        if (!grow_ring_buffer(&f->ubo_buf, &f->ubo_mem, &f->ubo_map, &f->ubo_cap,
                              f->ubo_cap + vs_sz + fs_sz + min_align * 2,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) {
            return VK_NULL_HANDLE;
        }
        /* Keep existing offsets valid? Old buffer retired; reset offset safely */
        vs_off = 0;
        fs_off = align_up_sz(vs_sz, min_align);
    }

    float mvp[16];
    rhi_get_mvp(mvp, true);
    (void)mgen;
    if (p->vs_ubo_cpu) {
        memcpy(p->vs_ubo_cpu, mvp, 64);
        memcpy(f->ubo_map + vs_off, p->vs_ubo_cpu, vs_sz);
    } else {
        memcpy(f->ubo_map + vs_off, mvp, 64);
    }
    if (p->fs_ubo_cpu && p->transpiled.fs_ubo_size > 0) {
        memcpy(f->ubo_map + fs_off, p->fs_ubo_cpu, p->transpiled.fs_ubo_size);
    } else {
        memset(f->ubo_map + fs_off, 0, 16);
    }
    f->ubo_off = fs_off + fs_sz;
    p->ubo_dirty = false;

    VkDescriptorSet dset = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &s_dsl;
    for (int attempt = 0; attempt <= MAX_EXTRA_DESC_POOLS; attempt++) {
        VkDescriptorPool cur_pool = (f->active_pool_idx < 0)
                                    ? f->desc_pool
                                    : f->extra_pools[f->active_pool_idx];
        dsai.descriptorPool = cur_pool;
        VkResult dr = pfn_vkAllocateDescriptorSets(s_dev, &dsai, &dset);
        if (dr == VK_SUCCESS) break;
        if (dr == VK_ERROR_OUT_OF_POOL_MEMORY || dr == VK_ERROR_FRAGMENTED_POOL) {
            int next_idx = f->active_pool_idx + 1;
            if (next_idx >= MAX_EXTRA_DESC_POOLS) {
                printf("[RHI:VK:ERR] exhausted all descriptor pools (%d extra)\n", MAX_EXTRA_DESC_POOLS);
                return VK_NULL_HANDLE;
            }
            if (next_idx >= f->extra_pool_count) {
                VkDescriptorPool np = create_frame_desc_pool();
                if (!np) return VK_NULL_HANDLE;
                f->extra_pools[next_idx] = np;
                f->extra_pool_count = next_idx + 1;
            }
            f->active_pool_idx = next_idx;
            continue;
        }
        printf("[RHI:VK:ERR] vkAllocateDescriptorSets failed (%d)\n", (int)dr);
        return VK_NULL_HANDLE;
    }
    if (dset == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    VkDescriptorBufferInfo bi_vs = { f->ubo_buf, (VkDeviceSize)vs_off, (VkDeviceSize)vs_sz };
    VkDescriptorBufferInfo bi_fs = { f->ubo_buf, (VkDeviceSize)fs_off, (VkDeviceSize)fs_sz };
    VkDescriptorImageInfo ii[TE4_MAX_SAMPLERS];
    VkWriteDescriptorSet writes[6];
    memset(writes, 0, sizeof(writes));

    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = dset; writes[0].dstBinding = 0; writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[0].pBufferInfo = &bi_vs;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = dset; writes[1].dstBinding = 1; writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].pBufferInfo = &bi_fs;

    for (int s = 0; s < TE4_MAX_SAMPLERS; s++) {
        int unit = p->sampler_unit[s];
        RhiTex rt = s_bound_tex[unit];
        bool want_3d = p->transpiled.sampler_is_3d[s] != 0;
        if (!rt || rt > MAX_TEX_SLOTS || !s_tex[rt - 1].used ||
            s_tex[rt - 1].is_3d != want_3d || is_tex_attached_to_bound_fbo(rt)) {
            rt = want_3d ? s_white_3d : s_white_2d;
        }
        VkTexObj *to = &s_tex[rt - 1];
        ii[s].sampler = get_sampler(to->min_f, to->mag_f, to->wrap_s, to->wrap_t);
        ii[s].imageView = to->view;
        ii[s].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        writes[2 + s].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[2 + s].dstSet = dset; writes[2 + s].dstBinding = (uint32_t)(2 + s);
        writes[2 + s].descriptorCount = 1;
        writes[2 + s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[2 + s].pImageInfo = &ii[s];
    }
    pfn_vkUpdateDescriptorSets(s_dev, 6, writes, 0, NULL);
    return dset;
}

static void vk_draw_vertices(RhiPrimType prim, const RhiVertex *verts, int count) {
    if (!verts || count <= 0) return;
    if (s_frame_depth == 0 && s_defer_count > 0) flush_deferred_uploads_sync();
    ensure_rp_active();
    FrameCtx *f = &s_frames[s_cur_frame];

    RhiProgram use_prog = (s_bound_prog && s_bound_prog <= MAX_PROG_SLOTS && s_progs[s_bound_prog - 1].linked)
                          ? s_bound_prog : s_default_prog;
    if (!use_prog) return;
    VkProgObj *p = &s_progs[use_prog - 1];

    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    switch (prim) {
        case RHI_PRIM_LINES:      topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
        case RHI_PRIM_LINE_STRIP: topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
        case RHI_PRIM_POINTS:     topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
        default:                  topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    }

    VkPipeKey pkey;
    memset(&pkey, 0, sizeof(pkey));
    pkey.prog = use_prog;
    pkey.prim = (uint32_t)topo;
    pkey.blend_mode = s_blend_is_raw ? 0xFEu : (uint32_t)s_blend_mode;
    pkey.blend_src = s_blend_is_raw ? s_blend_raw_s : 0;
    pkey.blend_dst = s_blend_is_raw ? s_blend_raw_d : 0;
    pkey.depth_test = s_depth_test ? 1u : 0u;
    pkey.num_colors = (uint32_t)s_active_num_colors;
    pkey.has_depth = s_active_has_depth ? 1u : 0u;
    pkey.rp_compat = (uint64_t)s_active_rp;

    uint32_t mgen = rhi_get_matrix_gen();
    size_t vbytes = (size_t)count * sizeof(RhiVertex);

    bool can_coalesce = s_batch_active &&
                        topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST &&
                        s_batch_prog == use_prog &&
                        !p->ubo_dirty &&
                        s_batch_mgen == mgen &&
                        memcmp(&s_batch_pkey, &pkey, sizeof(VkPipeKey)) == 0 &&
                        memcmp(s_batch_tex, s_bound_tex, sizeof(s_bound_tex)) == 0 &&
                        memcmp(s_batch_vp, s_cur_vp, sizeof(s_cur_vp)) == 0 &&
                        s_batch_sc_en == s_scissor_en &&
                        (!s_scissor_en || memcmp(s_batch_sc, s_scissor, sizeof(s_scissor)) == 0) &&
                        (f->vert_off + vbytes <= f->vert_cap);

    if (can_coalesce) {
        memcpy(f->vert_map + f->vert_off, verts, vbytes);
        f->vert_off += vbytes;
        s_batch_vcount += (uint32_t)count;
        rhi_nb_draws++;
        return;
    }

    flush_batch();
    if (f->vert_off + vbytes > f->vert_cap) {
        if (!grow_ring_buffer(&f->vert_buf, &f->vert_mem, &f->vert_map, &f->vert_cap,
                              f->vert_off + vbytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
            return;
        }
        f->vert_off = 0;
    }
    VkPipeline pipe = get_or_create_pipeline(&pkey);
    if (pipe == VK_NULL_HANDLE) return;
    VkDescriptorSet dset = alloc_and_write_dset(f, p, mgen);
    if (dset == VK_NULL_HANDLE) return;

    s_batch_voff = f->vert_off;
    memcpy(f->vert_map + f->vert_off, verts, vbytes);
    f->vert_off += vbytes;
    s_batch_vcount = (uint32_t)count;
    s_batch_prog = use_prog;
    s_batch_pkey = pkey;
    memcpy(s_batch_tex, s_bound_tex, sizeof(s_bound_tex));
    memcpy(s_batch_vp, s_cur_vp, sizeof(s_cur_vp));
    s_batch_sc_en = s_scissor_en;
    memcpy(s_batch_sc, s_scissor, sizeof(s_scissor));
    s_batch_mgen = mgen;
    s_batch_dset = dset;
    s_batch_pipe = pipe;
    s_batch_active = true;
    rhi_nb_draws++;

    if (topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
        flush_batch();
    }
}

/* ============================================================================
 * Frame Lifecycle & Present (Single Y-Flip Only Here!)
 * ============================================================================ */
static void vk_begin_frame(void) {
    s_frame_depth++;
    if (s_frame_depth > 1) return;

    if (s_need_swapchain_recreate) {
        int dw = 0, dh = 0;
        SDL_Vulkan_GetDrawableSize(s_win, &dw, &dh);
        if (dw > 0 && dh > 0) {
            pfn_vkDeviceWaitIdle(s_dev);
            create_swapchain_and_targets(dw, dh);
            s_need_swapchain_recreate = false;
        }
    }

    FrameCtx *f = &s_frames[s_cur_frame];
    pfn_vkWaitForFences(s_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
    drain_retired(f);
    pfn_vkResetDescriptorPool(s_dev, f->desc_pool, 0);
    for (int ep = 0; ep < f->extra_pool_count; ep++) {
        if (f->extra_pools[ep]) pfn_vkResetDescriptorPool(s_dev, f->extra_pools[ep], 0);
    }
    f->active_pool_idx = -1;
    f->vert_off = 0;
    f->ubo_off = 0;
    f->stage_off = 0;
    s_cmd_recording = false;
    s_rp_active = false;
    s_batch_active = false;
    s_screen_dirty_clear = true;
    (void)s_screen_dirty_clear;
    if (s_defer_count > 0) {
        flush_deferred_uploads_to_frame(f);
    }
}

static void record_present_to_swapchain(VkCommandBuffer cmd, uint32_t img_idx) {
    VkImage sw_img = s_sw_imgs[img_idx];
    transition_image(cmd, s_scr_col_img, VK_IMAGE_ASPECT_COLOR_BIT,
                     s_scr_col_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0);
    s_scr_col_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    if (s_sw_can_blit) {
        transition_image(cmd, sw_img, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        VkImageBlit blit = {0};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        /* SINGLE Y-FLIP: OpenGL bottom-up screen_color_img -> top-down Vulkan swapchain */
        blit.srcOffsets[0].x = 0;         blit.srcOffsets[0].y = s_screen_h; blit.srcOffsets[0].z = 0;
        blit.srcOffsets[1].x = s_screen_w; blit.srcOffsets[1].y = 0;         blit.srcOffsets[1].z = 1;
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.layerCount = 1;
        blit.dstOffsets[0].x = 0;               blit.dstOffsets[0].y = 0;               blit.dstOffsets[0].z = 0;
        blit.dstOffsets[1].x = (int32_t)s_sw_ext.width; blit.dstOffsets[1].y = (int32_t)s_sw_ext.height; blit.dstOffsets[1].z = 1;
        pfn_vkCmdBlitImage(cmd, s_scr_col_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           sw_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        transition_image(cmd, sw_img, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         VK_ACCESS_TRANSFER_WRITE_BIT, 0, 0);
    } else if (s_present_pipe != VK_NULL_HANDLE) {
        /* Path B: fullscreen triangle with Y-flip */
        transition_image(cmd, s_scr_col_img, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
        s_scr_col_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = s_present_rp;
        rbi.framebuffer = s_present_fbos[img_idx];
        rbi.renderArea.extent = s_sw_ext;
        pfn_vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport vp = { 0, 0, (float)s_sw_ext.width, (float)s_sw_ext.height, 0.0f, 1.0f };
        VkRect2D sc = { {0, 0}, s_sw_ext };
        pfn_vkCmdSetViewport(cmd, 0, 1, &vp);
        pfn_vkCmdSetScissor(cmd, 0, 1, &sc);
        pfn_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_present_pipe);
        pfn_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_present_layout,
                                    0, 1, &s_present_dset, 0, NULL);
        pfn_vkCmdDraw(cmd, 3, 1, 0, 0);
        pfn_vkCmdEndRenderPass(cmd);
    }
}

static void vk_end_frame(bool present) {
    if (s_frame_depth <= 0) return;
    s_frame_depth--;
    if (s_frame_depth > 0) return;

    end_rp();
    if (!s_cmd_recording) {
        if (!present) return;
        begin_frame_cmd_if_needed();
    }
    FrameCtx *f = &s_frames[s_cur_frame];

    if (!present) {
        pfn_vkEndCommandBuffer(f->cmd);
        s_cmd_recording = false;
        pfn_vkResetFences(s_dev, 1, &f->fence);
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &f->cmd;
        pfn_vkQueueSubmit(s_gfx_q, 1, &si, f->fence);
        pfn_vkWaitForFences(s_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
        return;
    }

    int dw = 0, dh = 0;
    SDL_Vulkan_GetDrawableSize(s_win, &dw, &dh);
    if (dw <= 0 || dh <= 0 || s_swapchain == VK_NULL_HANDLE) {
        pfn_vkEndCommandBuffer(f->cmd);
        s_cmd_recording = false;
        return;
    }

    uint32_t img_idx = 0;
    VkResult ar = pfn_vkAcquireNextImageKHR(s_dev, s_swapchain, UINT64_MAX,
                                            f->img_avail, VK_NULL_HANDLE, &img_idx);
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
        if (ar != VK_ERROR_OUT_OF_DATE_KHR) {
            printf("[RHI:VK:ERR] vkAcquireNextImageKHR=%d\n", (int)ar);
        }
        s_need_swapchain_recreate = true;
        pfn_vkEndCommandBuffer(f->cmd);
        s_cmd_recording = false;
        return;
    }
    if (ar == VK_SUBOPTIMAL_KHR) s_need_swapchain_recreate = true;

    if (s_images_in_flight[img_idx] != VK_NULL_HANDLE) {
        pfn_vkWaitForFences(s_dev, 1, &s_images_in_flight[img_idx], VK_TRUE, UINT64_MAX);
    }
    s_images_in_flight[img_idx] = f->fence;

    record_present_to_swapchain(f->cmd, img_idx);
    pfn_vkEndCommandBuffer(f->cmd);
    s_cmd_recording = false;

    pfn_vkResetFences(s_dev, 1, &f->fence);
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f->img_avail;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f->cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &s_render_done[img_idx];
    VkResult sr = pfn_vkQueueSubmit(s_gfx_q, 1, &si, f->fence);
    if (sr != VK_SUCCESS) {
        printf("[RHI:VK:ERR] vkQueueSubmit=%d\n", (int)sr);
        s_need_swapchain_recreate = true;
        return;
    }

    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s_render_done[img_idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &s_swapchain;
    pi.pImageIndices = &img_idx;
    VkResult pr = pfn_vkQueuePresentKHR(s_pres_q, &pi);
    if (pr != VK_SUCCESS) {
        if (pr != VK_ERROR_OUT_OF_DATE_KHR && pr != VK_SUBOPTIMAL_KHR) {
            printf("[RHI:VK:ERR] vkQueuePresentKHR=%d\n", (int)pr);
        }
        s_need_swapchain_recreate = true;
    }
    s_cur_frame = (s_cur_frame + 1) % MAX_FRAMES_IN_FLIGHT;
}

static void vk_flush(void) {
    flush_batch();
}

/* ============================================================================
 * Screen Readback & Copy
 * ============================================================================ */
static void vk_read_screen_rgb(int x, int y, int w, int h, void *out_rgb) {
    if (!out_rgb || w <= 0 || h <= 0 || s_scr_col_img == VK_NULL_HANDLE) return;
    if (s_defer_count > 0) flush_deferred_uploads_sync();
    end_rp();
    if (s_cmd_recording) {
        FrameCtx *f = &s_frames[s_cur_frame];
        pfn_vkEndCommandBuffer(f->cmd);
        s_cmd_recording = false;
        pfn_vkResetFences(s_dev, 1, &f->fence);
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &f->cmd;
        pfn_vkQueueSubmit(s_gfx_q, 1, &si, f->fence);
        pfn_vkWaitForFences(s_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
    }
    size_t rgba_bytes = (size_t)w * (size_t)h * 4;
    if (!ensure_staging(rgba_bytes)) return;
    VkCommandBuffer cmd = begin_immediate();
    transition_image(cmd, s_scr_col_img, VK_IMAGE_ASPECT_COLOR_BIT,
                     s_scr_col_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0);
    VkBufferImageCopy reg = {0};
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageOffset.x = x;
    reg.imageOffset.y = y;
    reg.imageExtent.width = (uint32_t)w;
    reg.imageExtent.height = (uint32_t)h;
    reg.imageExtent.depth = 1;
    pfn_vkCmdCopyImageToBuffer(cmd, s_scr_col_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_stage_buf, 1, &reg);
    submit_immediate_and_free(cmd);
    s_scr_col_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    uint8_t *dst = (uint8_t *)out_rgb;
    int px = w * h;
    for (int i = 0; i < px; i++) {
        dst[i * 3 + 0] = s_stage_map[i * 4 + 0];
        dst[i * 3 + 1] = s_stage_map[i * 4 + 1];
        dst[i * 3 + 2] = s_stage_map[i * 4 + 2];
    }
    maybe_shrink_staging();
}

static void vk_copy_screen_to_tex(RhiTex dst_tex, int w, int h) {
    if (!dst_tex || dst_tex > MAX_TEX_SLOTS || !s_tex[dst_tex - 1].used) return;
    if (s_defer_count > 0) flush_deferred_uploads_sync();
    end_rp();
    if (s_cmd_recording) {
        FrameCtx *f = &s_frames[s_cur_frame];
        pfn_vkEndCommandBuffer(f->cmd);
        s_cmd_recording = false;
        pfn_vkResetFences(s_dev, 1, &f->fence);
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &f->cmd;
        pfn_vkQueueSubmit(s_gfx_q, 1, &si, f->fence);
        pfn_vkWaitForFences(s_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
    }
    VkTexObj *dst = &s_tex[dst_tex - 1];
    int cw = (w < dst->w) ? w : dst->w;
    int ch = (h < dst->h) ? h : dst->h;
    if (cw > s_screen_w) cw = s_screen_w;
    if (ch > s_screen_h) ch = s_screen_h;
    if (cw <= 0 || ch <= 0) return;

    VkCommandBuffer cmd = begin_immediate();
    transition_image(cmd, s_scr_col_img, VK_IMAGE_ASPECT_COLOR_BIT,
                     s_scr_col_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, VK_ACCESS_TRANSFER_READ_BIT, 0);
    s_scr_col_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    transition_image(cmd, dst->image, VK_IMAGE_ASPECT_COLOR_BIT,
                     dst->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     0, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    VkImageCopy cpy = {0};
    cpy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cpy.srcSubresource.layerCount = 1;
    cpy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cpy.dstSubresource.layerCount = 1;
    cpy.extent.width = (uint32_t)cw;
    cpy.extent.height = (uint32_t)ch;
    cpy.extent.depth = 1;
    pfn_vkCmdCopyImage(cmd, s_scr_col_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cpy);
    transition_image(cmd, dst->image, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
    dst->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    submit_immediate_and_free(cmd);
}

/* ============================================================================
 * Swapchain & Offscreen Target Management
 * ============================================================================ */
static void destroy_screen_targets(void) {
    if (s_scr_fbo != VK_NULL_HANDLE) { pfn_vkDestroyFramebuffer(s_dev, s_scr_fbo, NULL); s_scr_fbo = VK_NULL_HANDLE; }
    if (s_scr_col_view != VK_NULL_HANDLE) { pfn_vkDestroyImageView(s_dev, s_scr_col_view, NULL); s_scr_col_view = VK_NULL_HANDLE; }
    if (s_scr_col_img != VK_NULL_HANDLE) { pfn_vkDestroyImage(s_dev, s_scr_col_img, NULL); s_scr_col_img = VK_NULL_HANDLE; }
    if (s_scr_col_mem != VK_NULL_HANDLE) { pfn_vkFreeMemory(s_dev, s_scr_col_mem, NULL); s_scr_col_mem = VK_NULL_HANDLE; }
    if (s_scr_dep_view != VK_NULL_HANDLE) { pfn_vkDestroyImageView(s_dev, s_scr_dep_view, NULL); s_scr_dep_view = VK_NULL_HANDLE; }
    if (s_scr_dep_img != VK_NULL_HANDLE) { pfn_vkDestroyImage(s_dev, s_scr_dep_img, NULL); s_scr_dep_img = VK_NULL_HANDLE; }
    if (s_scr_dep_mem != VK_NULL_HANDLE) { pfn_vkFreeMemory(s_dev, s_scr_dep_mem, NULL); s_scr_dep_mem = VK_NULL_HANDLE; }
    s_scr_col_layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

static void destroy_swapchain_attachments(void) {
    for (uint32_t i = 0; i < s_sw_count; i++) {
        if (s_present_fbos[i] != VK_NULL_HANDLE) { pfn_vkDestroyFramebuffer(s_dev, s_present_fbos[i], NULL); s_present_fbos[i] = VK_NULL_HANDLE; }
        if (s_sw_views[i] != VK_NULL_HANDLE) { pfn_vkDestroyImageView(s_dev, s_sw_views[i], NULL); s_sw_views[i] = VK_NULL_HANDLE; }
        if (s_render_done[i] != VK_NULL_HANDLE) { pfn_vkDestroySemaphore(s_dev, s_render_done[i], NULL); s_render_done[i] = VK_NULL_HANDLE; }
        s_images_in_flight[i] = VK_NULL_HANDLE;
    }
    s_sw_count = 0;
}

static void destroy_swapchain(void) {
    destroy_swapchain_attachments();
    if (s_swapchain != VK_NULL_HANDLE) {
        pfn_vkDestroySwapchainKHR(s_dev, s_swapchain, NULL);
        s_swapchain = VK_NULL_HANDLE;
    }
}

static bool create_swapchain_and_targets(int w, int h) {
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    VkSurfaceCapabilitiesKHR caps;
    if (pfn_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_phys, s_surface, &caps) != VK_SUCCESS) return false;

    uint32_t nf = 0;
    pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(s_phys, s_surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[32];
    if (nf > 32) nf = 32;
    pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(s_phys, s_surface, &nf, fmts);
    VkSurfaceFormatKHR chosen = fmts[0];
    for (uint32_t i = 0; i < nf; i++) {
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = fmts[i]; break;
        }
    }
    s_sw_fmt = chosen.format;

    VkExtent2D ext;
    if (caps.currentExtent.width != UINT32_MAX) {
        ext = caps.currentExtent;
    } else {
        ext.width = (uint32_t)w;
        ext.height = (uint32_t)h;
        if (ext.width < caps.minImageExtent.width) ext.width = caps.minImageExtent.width;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    s_sw_ext = ext;

    uint32_t img_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && img_count > caps.maxImageCount) img_count = caps.maxImageCount;
    if (img_count > MAX_SWAPCHAIN_IMAGES) img_count = MAX_SWAPCHAIN_IMAGES;

    VkFormatProperties fp;
    pfn_vkGetPhysicalDeviceFormatProperties(s_phys, s_sw_fmt, &fp);
    bool can_dst = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;
    bool can_blit = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
    s_sw_can_blit = (can_dst && can_blit);

    VkPresentModeKHR pmode = VK_PRESENT_MODE_FIFO_KHR;
    if (!s_vsync) {
        uint32_t nm = 0;
        pfn_vkGetPhysicalDeviceSurfacePresentModesKHR(s_phys, s_surface, &nm, NULL);
        VkPresentModeKHR pmodes[16];
        if (nm > 16) nm = 16;
        pfn_vkGetPhysicalDeviceSurfacePresentModesKHR(s_phys, s_surface, &nm, pmodes);
        for (uint32_t i = 0; i < nm; i++) {
            if (pmodes[i] == VK_PRESENT_MODE_MAILBOX_KHR) { pmode = VK_PRESENT_MODE_MAILBOX_KHR; break; }
            if (pmodes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) pmode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
    }

    VkSwapchainKHR old_sc = s_swapchain;
    destroy_swapchain_attachments();

    VkSwapchainCreateInfoKHR sci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    sci.surface = s_surface;
    sci.minImageCount = img_count;
    sci.imageFormat = s_sw_fmt;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (s_sw_can_blit ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0);
    uint32_t qfams[2] = { s_gfx_qfam, s_pres_qfam };
    if (s_gfx_qfam != s_pres_qfam) {
        sci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        sci.queueFamilyIndexCount = 2;
        sci.pQueueFamilyIndices = qfams;
    } else {
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = pmode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old_sc;

#ifdef _WIN32
    VkSurfaceFullScreenExclusiveInfoEXT fse_info = {
        VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT,
        NULL,
        VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT
    };
    if (s_has_fse) {
        sci.pNext = &fse_info;
    }
#endif

    VkSwapchainKHR new_sc = VK_NULL_HANDLE;
    VkResult cr = pfn_vkCreateSwapchainKHR(s_dev, &sci, NULL, &new_sc);
    if (old_sc != VK_NULL_HANDLE) {
        pfn_vkDestroySwapchainKHR(s_dev, old_sc, NULL);
    }
    if (cr != VK_SUCCESS) {
        s_swapchain = VK_NULL_HANDLE;
        return false;
    }
    s_swapchain = new_sc;
    s_sw_count = MAX_SWAPCHAIN_IMAGES;
    pfn_vkGetSwapchainImagesKHR(s_dev, s_swapchain, &s_sw_count, s_sw_imgs);

    for (uint32_t i = 0; i < s_sw_count; i++) {
        VkSemaphoreCreateInfo smi = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        pfn_vkCreateSemaphore(s_dev, &smi, NULL, &s_render_done[i]);
        s_images_in_flight[i] = VK_NULL_HANDLE;
    }

    if (s_screen_w != (int)ext.width || s_screen_h != (int)ext.height || s_scr_col_img == VK_NULL_HANDLE) {
        destroy_screen_targets();
        s_screen_w = (int)ext.width;
        s_screen_h = (int)ext.height;
        if (!create_image_and_view(s_screen_w, s_screen_h, 1, false, VK_FORMAT_R8G8B8A8_UNORM,
                                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT,
                                   &s_scr_col_img, &s_scr_col_mem, &s_scr_col_view)) {
            return false;
        }
        if (!create_image_and_view(s_screen_w, s_screen_h, 1, false, s_depth_fmt,
                                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                   VK_IMAGE_ASPECT_DEPTH_BIT,
                                   &s_scr_dep_img, &s_scr_dep_mem, &s_scr_dep_view)) {
            return false;
        }
        VkCommandBuffer cmd = begin_immediate();
        transition_image(cmd, s_scr_col_img, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0);
        transition_image(cmd, s_scr_dep_img, VK_IMAGE_ASPECT_DEPTH_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                         0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0);
        submit_immediate_and_free(cmd);
        s_scr_col_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        if (s_scr_rp == VK_NULL_HANDLE) s_scr_rp = create_compat_render_pass(1, true, false);
        VkImageView views[2] = { s_scr_col_view, s_scr_dep_view };
        VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fci.renderPass = s_scr_rp;
        fci.attachmentCount = 2;
        fci.pAttachments = views;
        fci.width = (uint32_t)s_screen_w;
        fci.height = (uint32_t)s_screen_h;
        fci.layers = 1;
        if (pfn_vkCreateFramebuffer(s_dev, &fci, NULL, &s_scr_fbo) != VK_SUCCESS) return false;
    }
    return true;
}

/* ============================================================================
 * Init / Shutdown / Resize
 * ============================================================================ */
static bool vk_init(SDL_Window *window, bool vsync, bool vk_validation) {
    s_win = window;
    s_vsync = vsync;
    s_val_errors = 0;
    s_has_fse = false;

    pfn_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    if (!pfn_vkGetInstanceProcAddr) {
        printf("[RHI:VK] SDL_Vulkan_GetVkGetInstanceProcAddr returned NULL\n");
        return false;
    }

#define LOAD_G(fn) pfn_##fn = (PFN_##fn)pfn_vkGetInstanceProcAddr(NULL, #fn);
    VK_GLOBAL_FUNCS(LOAD_G)
#undef LOAD_G
    if (!pfn_vkCreateInstance) return false;

    uint32_t ext_count = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(window, &ext_count, NULL) || ext_count == 0) {
        printf("[RHI:VK] SDL_Vulkan_GetInstanceExtensions failed\n");
        return false;
    }
    const char *exts[32];
    if (ext_count > 30) ext_count = 30;
    SDL_Vulkan_GetInstanceExtensions(window, &ext_count, exts);

    bool has_debug_utils = false;
    bool has_surf_caps2 = false;
    uint32_t avail_ec = 0;
    pfn_vkEnumerateInstanceExtensionProperties(NULL, &avail_ec, NULL);
    if (avail_ec > 0 && avail_ec < 256) {
        VkExtensionProperties *ae = (VkExtensionProperties *)malloc(avail_ec * sizeof(VkExtensionProperties));
        if (ae) {
            pfn_vkEnumerateInstanceExtensionProperties(NULL, &avail_ec, ae);
            for (uint32_t i = 0; i < avail_ec; i++) {
                if (strcmp(ae[i].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                    has_debug_utils = true;
                } else if (strcmp(ae[i].extensionName, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0) {
                    has_surf_caps2 = true;
                }
            }
            free(ae);
        }
    }
    if (vk_validation && has_debug_utils && ext_count < 32) {
        exts[ext_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    }
#ifdef _WIN32
    if (has_surf_caps2 && ext_count < 32) {
        bool already = false;
        for (uint32_t i = 0; i < ext_count; i++) {
            if (strcmp(exts[i], VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0) {
                already = true;
                break;
            }
        }
        if (!already) {
            exts[ext_count++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
        }
    }
#else
    (void)has_surf_caps2;
#endif

    const char *layers[4];
    uint32_t layer_count = 0;
    if (vk_validation) {
        bool found_val = false;
        uint32_t lc = 0;
        pfn_vkEnumerateInstanceLayerProperties(&lc, NULL);
        if (lc > 0 && lc < 256) {
            VkLayerProperties *lp = (VkLayerProperties *)malloc(lc * sizeof(VkLayerProperties));
            if (lp) {
                pfn_vkEnumerateInstanceLayerProperties(&lc, lp);
                for (uint32_t i = 0; i < lc; i++) {
                    if (strcmp(lp[i].layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                        found_val = true; break;
                    }
                }
                free(lp);
            }
        }
        if (found_val) {
            layers[layer_count++] = "VK_LAYER_KHRONOS_validation";
            printf("[RHI:VK] Enabling VK_LAYER_KHRONOS_validation\n");
        } else {
            printf("[RHI:VK] Warning: VK_LAYER_KHRONOS_validation not installed; continuing with debug_utils only\n");
        }
    }

    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "T-Engine4-Turbo";
    app.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = exts;
    ici.enabledLayerCount = layer_count;
    ici.ppEnabledLayerNames = layers;

    if (pfn_vkCreateInstance(&ici, NULL, &s_inst) != VK_SUCCESS) {
        printf("[RHI:VK] vkCreateInstance failed\n");
        return false;
    }

#define LOAD_I(fn) pfn_##fn = (PFN_##fn)pfn_vkGetInstanceProcAddr(s_inst, #fn);
    VK_INSTANCE_FUNCS(LOAD_I)
    VK_DEBUG_FUNCS(LOAD_I)
#undef LOAD_I

    if (vk_validation && has_debug_utils && pfn_vkCreateDebugUtilsMessengerEXT) {
        VkDebugUtilsMessengerCreateInfoEXT dmci = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
        dmci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        dmci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        dmci.pfnUserCallback = vk_debug_cb;
        pfn_vkCreateDebugUtilsMessengerEXT(s_inst, &dmci, NULL, &s_debug_msg);
    }

    if (!SDL_Vulkan_CreateSurface(window, s_inst, &s_surface)) {
        printf("[RHI:VK] SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
        goto fail;
    }

    /* Pick GPU (prefer discrete > integrated) */
    uint32_t gpu_count = 0;
    pfn_vkEnumeratePhysicalDevices(s_inst, &gpu_count, NULL);
    if (gpu_count == 0) goto fail;
    VkPhysicalDevice gpus[16];
    if (gpu_count > 16) gpu_count = 16;
    pfn_vkEnumeratePhysicalDevices(s_inst, &gpu_count, gpus);

    int best_score = -1;
    for (uint32_t i = 0; i < gpu_count; i++) {
        VkPhysicalDeviceProperties props;
        pfn_vkGetPhysicalDeviceProperties(gpus[i], &props);
        uint32_t qfc = 0;
        pfn_vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qfc, NULL);
        VkQueueFamilyProperties qfs[32];
        if (qfc > 32) qfc = 32;
        pfn_vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qfc, qfs);
        int gf = -1, pf = -1;
        for (uint32_t q = 0; q < qfc; q++) {
            if (qfs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) gf = (int)q;
            VkBool32 sup = VK_FALSE;
            pfn_vkGetPhysicalDeviceSurfaceSupportKHR(gpus[i], q, s_surface, &sup);
            if (sup) pf = (int)q;
            if (gf == pf && gf >= 0) break;
        }
        if (gf < 0 || pf < 0) continue;
        int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 100 :
                    (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ? 50 : 10;
        if (score > best_score) {
            best_score = score;
            s_phys = gpus[i];
            s_phys_props = props;
            s_gfx_qfam = (uint32_t)gf;
            s_pres_qfam = (uint32_t)pf;
        }
    }
    if (s_phys == VK_NULL_HANDLE) goto fail;
    pfn_vkGetPhysicalDeviceMemoryProperties(s_phys, &s_mem_props);
    s_max_tex_size = (int)s_phys_props.limits.maxImageDimension2D;
    if (s_max_tex_size > 16384) s_max_tex_size = 16384;

    /* Pick lean depth format (D16_UNORM saves 50% depth VRAM!) */
    VkFormat candidates[3] = { VK_FORMAT_D16_UNORM, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT };
    s_depth_fmt = VK_FORMAT_D32_SFLOAT;
    for (int i = 0; i < 3; i++) {
        VkFormatProperties fp;
        pfn_vkGetPhysicalDeviceFormatProperties(s_phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_depth_fmt = candidates[i];
            break;
        }
    }

    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2];
    memset(qcis, 0, sizeof(qcis));
    uint32_t nq = (s_gfx_qfam == s_pres_qfam) ? 1 : 2;
    qcis[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qcis[0].queueFamilyIndex = s_gfx_qfam;
    qcis[0].queueCount = 1;
    qcis[0].pQueuePriorities = &qprio;
    if (nq == 2) {
        qcis[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qcis[1].queueFamilyIndex = s_pres_qfam;
        qcis[1].queueCount = 1;
        qcis[1].pQueuePriorities = &qprio;
    }

    const char *dev_exts[2];
    uint32_t dev_ext_count = 0;
    dev_exts[dev_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#ifdef _WIN32
    if (has_surf_caps2) {
        uint32_t dec = 0;
        pfn_vkEnumerateDeviceExtensionProperties(s_phys, NULL, &dec, NULL);
        if (dec > 0 && dec < 1024) {
            VkExtensionProperties *de = (VkExtensionProperties *)malloc(dec * sizeof(VkExtensionProperties));
            if (de) {
                pfn_vkEnumerateDeviceExtensionProperties(s_phys, NULL, &dec, de);
                for (uint32_t i = 0; i < dec; i++) {
                    if (strcmp(de[i].extensionName, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME) == 0) {
                        dev_exts[dev_ext_count++] = VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME;
                        s_has_fse = true;
                        break;
                    }
                }
                free(de);
            }
        }
    }
#endif
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = nq;
    dci.pQueueCreateInfos = qcis;
    dci.enabledExtensionCount = dev_ext_count;
    dci.ppEnabledExtensionNames = dev_exts;
    if (pfn_vkCreateDevice(s_phys, &dci, NULL, &s_dev) != VK_SUCCESS) goto fail;

#define LOAD_D(fn) pfn_##fn = (PFN_##fn)pfn_vkGetDeviceProcAddr(s_dev, #fn);
    VK_DEVICE_FUNCS(LOAD_D)
#undef LOAD_D
    pfn_vkFreeCommandBuffers_dyn = (PFN_vkFreeCommandBuffers)pfn_vkGetDeviceProcAddr(s_dev, "vkFreeCommandBuffers");

    pfn_vkGetDeviceQueue(s_dev, s_gfx_qfam, 0, &s_gfx_q);
    pfn_vkGetDeviceQueue(s_dev, s_pres_qfam, 0, &s_pres_q);

    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = s_gfx_qfam;
    if (pfn_vkCreateCommandPool(s_dev, &cpci, NULL, &s_cmd_pool) != VK_SUCCESS) goto fail;

    /* Descriptor set layout: binding 0=VS UBO, 1=FS UBO, 2..5=samplers */
    VkDescriptorSetLayoutBinding bindings[6];
    memset(bindings, 0, sizeof(bindings));
    bindings[0].binding = 0; bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[0].descriptorCount = 1; bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    bindings[1].binding = 1; bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[1].descriptorCount = 1; bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    for (int s = 0; s < TE4_MAX_SAMPLERS; s++) {
        bindings[2 + s].binding = (uint32_t)(2 + s);
        bindings[2 + s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[2 + s].descriptorCount = 1;
        bindings[2 + s].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dslci.bindingCount = 6;
    dslci.pBindings = bindings;
    if (pfn_vkCreateDescriptorSetLayout(s_dev, &dslci, NULL, &s_dsl) != VK_SUCCESS) goto fail;

    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &s_dsl;
    if (pfn_vkCreatePipelineLayout(s_dev, &plci, NULL, &s_pipe_layout) != VK_SUCCESS) goto fail;

    load_pipe_cache();

    /* Per-frame contexts (lean 1 MB vertex + 256 KB UBO ring each) */
    for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        FrameCtx *f = &s_frames[i];
        memset(f, 0, sizeof(*f));
        VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        cbai.commandPool = s_cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        pfn_vkAllocateCommandBuffers(s_dev, &cbai, &f->cmd);

        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        pfn_vkCreateFence(s_dev, &fci, NULL, &f->fence);

        VkSemaphoreCreateInfo smi = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        pfn_vkCreateSemaphore(s_dev, &smi, NULL, &f->img_avail);

        f->desc_pool = create_frame_desc_pool();
        if (!f->desc_pool) goto fail;
        f->active_pool_idx = -1;
        f->extra_pool_count = 0;

        if (!create_buffer(VERT_RING_INIT_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           &f->vert_buf, &f->vert_mem)) goto fail;
        pfn_vkMapMemory(s_dev, f->vert_mem, 0, VERT_RING_INIT_BYTES, 0, (void **)&f->vert_map);
        f->vert_cap = VERT_RING_INIT_BYTES;

        if (!create_buffer(UBO_RING_INIT_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           &f->ubo_buf, &f->ubo_mem)) goto fail;
        pfn_vkMapMemory(s_dev, f->ubo_mem, 0, UBO_RING_INIT_BYTES, 0, (void **)&f->ubo_map);
        f->ubo_cap = UBO_RING_INIT_BYTES;

        if (!create_buffer(FRAME_STAGE_INIT_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           &f->stage_buf, &f->stage_mem)) goto fail;
        pfn_vkMapMemory(s_dev, f->stage_mem, 0, FRAME_STAGE_INIT_BYTES, 0, (void **)&f->stage_map);
        f->stage_cap = FRAME_STAGE_INIT_BYTES;
    }

    {
        VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        cbai.commandPool = s_cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        pfn_vkAllocateCommandBuffers(s_dev, &cbai, &s_imm_cmd);
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        pfn_vkCreateFence(s_dev, &fci, NULL, &s_imm_fence);
    }

    ensure_staging(STAGING_BASE_BYTES);

    /* Default 1x1 white 2D + 1x1x1 white 3D textures */
    uint8_t white[4] = { 255, 255, 255, 255 };
    s_white_2d = vk_tex_create_2d(1, 1, RHI_TEX_FMT_RGBA8, white, 4, RHI_FILTER_NEAREST, RHI_FILTER_NEAREST, RHI_WRAP_CLAMP);
    s_white_3d = vk_tex_create_3d(1, 1, 1, RHI_TEX_FMT_RGBA8, white, RHI_FILTER_NEAREST, RHI_WRAP_CLAMP);

    /* Lazy transpiler init + default pass-through program */
    te4_glsl_init();
    s_default_prog = vk_program_create();
    if (s_default_prog) {
        VkProgObj *dp = &s_progs[s_default_prog - 1];
        if (!te4_glsl_transpile_default_program(&dp->transpiled)) {
            printf("[RHI:VK] Default shader failed: %s\n", dp->transpiled.error_log);
            goto fail;
        }
        dp->vs_mod = make_shader_module(dp->transpiled.vs_spv, dp->transpiled.vs_spv_words);
        dp->fs_mod = make_shader_module(dp->transpiled.fs_spv, dp->transpiled.fs_spv_words);
        init_prog_defaults(dp);
        dp->linked = true;
    }

    int dw = 800, dh = 600;
    SDL_Vulkan_GetDrawableSize(window, &dw, &dh);
    if (!create_swapchain_and_targets(dw, dh)) goto fail;

    s_inited = true;
    printf("[RHI:VK] Initialized on %s (API %u.%u, max_tex=%d, blit_present=%d, depth_fmt=%d, npot=1, fse_disallowed=%d, max_allocs=%u)\n",
           s_phys_props.deviceName,
           VK_VERSION_MAJOR(s_phys_props.apiVersion),
           VK_VERSION_MINOR(s_phys_props.apiVersion),
           s_max_tex_size, s_sw_can_blit ? 1 : 0, (int)s_depth_fmt, s_has_fse ? 1 : 0,
           s_phys_props.limits.maxMemoryAllocationCount);
    return true;

fail:
    if (s_dev != VK_NULL_HANDLE) pfn_vkDeviceWaitIdle(s_dev);
    if (s_surface != VK_NULL_HANDLE && pfn_vkDestroySurfaceKHR) { pfn_vkDestroySurfaceKHR(s_inst, s_surface, NULL); s_surface = VK_NULL_HANDLE; }
    if (s_dev != VK_NULL_HANDLE && pfn_vkDestroyDevice) { pfn_vkDestroyDevice(s_dev, NULL); s_dev = VK_NULL_HANDLE; }
    if (s_debug_msg != VK_NULL_HANDLE && pfn_vkDestroyDebugUtilsMessengerEXT) { pfn_vkDestroyDebugUtilsMessengerEXT(s_inst, s_debug_msg, NULL); s_debug_msg = VK_NULL_HANDLE; }
    if (s_inst != VK_NULL_HANDLE && pfn_vkDestroyInstance) { pfn_vkDestroyInstance(s_inst, NULL); s_inst = VK_NULL_HANDLE; }
    return false;
}

static void vk_shutdown(void) {
    if (!s_inited) return;
    pfn_vkDeviceWaitIdle(s_dev);
    save_pipe_cache();
    if (s_val_errors > 0) {
        printf("[RHI:VK] Total validation errors: %d\n", s_val_errors);
    } else {
        printf("[RHI:VK] Shutdown clean (validation_errors=0)\n");
    }
    printf("[RHI:VK] deferred_uploads=%llu deferred_batches=%llu\n",
           s_stat_deferred_uploads, s_stat_deferred_batches);
    free(s_defer_cpu); s_defer_cpu = NULL; s_defer_cpu_len = 0; s_defer_cpu_cap = 0;
    free(s_defer_ops); s_defer_ops = NULL; s_defer_count = 0; s_defer_cap = 0;
    for (int i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        drain_retired(&s_frames[i]);
        if (s_frames[i].vert_map) pfn_vkUnmapMemory(s_dev, s_frames[i].vert_mem);
        if (s_frames[i].vert_buf) pfn_vkDestroyBuffer(s_dev, s_frames[i].vert_buf, NULL);
        if (s_frames[i].vert_mem) pfn_vkFreeMemory(s_dev, s_frames[i].vert_mem, NULL);
        if (s_frames[i].ubo_map) pfn_vkUnmapMemory(s_dev, s_frames[i].ubo_mem);
        if (s_frames[i].ubo_buf) pfn_vkDestroyBuffer(s_dev, s_frames[i].ubo_buf, NULL);
        if (s_frames[i].ubo_mem) pfn_vkFreeMemory(s_dev, s_frames[i].ubo_mem, NULL);
        if (s_frames[i].stage_map) pfn_vkUnmapMemory(s_dev, s_frames[i].stage_mem);
        if (s_frames[i].stage_buf) pfn_vkDestroyBuffer(s_dev, s_frames[i].stage_buf, NULL);
        if (s_frames[i].stage_mem) pfn_vkFreeMemory(s_dev, s_frames[i].stage_mem, NULL);
        if (s_frames[i].desc_pool) pfn_vkDestroyDescriptorPool(s_dev, s_frames[i].desc_pool, NULL);
        for (int ep = 0; ep < s_frames[i].extra_pool_count; ep++) {
            if (s_frames[i].extra_pools[ep]) pfn_vkDestroyDescriptorPool(s_dev, s_frames[i].extra_pools[ep], NULL);
        }
        if (s_frames[i].img_avail) pfn_vkDestroySemaphore(s_dev, s_frames[i].img_avail, NULL);
        if (s_frames[i].fence) pfn_vkDestroyFence(s_dev, s_frames[i].fence, NULL);
    }
    if (s_imm_fence) { pfn_vkDestroyFence(s_dev, s_imm_fence, NULL); s_imm_fence = VK_NULL_HANDLE; }
    s_imm_cmd = VK_NULL_HANDLE;
    for (int i = 0; i < MAX_PIPELINE_SLOTS; i++) {
        if (s_pipes[i].used) pfn_vkDestroyPipeline(s_dev, s_pipes[i].pipe, NULL);
    }
    for (int i = 0; i < MAX_PROG_SLOTS; i++) {
        if (s_progs[i].used) {
            if (s_progs[i].vs_mod) pfn_vkDestroyShaderModule(s_dev, s_progs[i].vs_mod, NULL);
            if (s_progs[i].fs_mod) pfn_vkDestroyShaderModule(s_dev, s_progs[i].fs_mod, NULL);
            free(s_progs[i].vs_ubo_cpu);
            free(s_progs[i].fs_ubo_cpu);
            te4_glsl_free_program(&s_progs[i].transpiled);
        }
    }
    for (int i = 0; i < MAX_SHADER_SLOTS; i++) {
        if (s_shaders[i].used) free(s_shaders[i].src);
    }
    for (int i = 0; i < MAX_FBO_SLOTS; i++) {
        if (s_fbos[i].used) {
            pfn_vkDestroyFramebuffer(s_dev, s_fbos[i].framebuffer, NULL);
            pfn_vkDestroyRenderPass(s_dev, s_fbos[i].render_pass, NULL);
            pfn_vkDestroyImageView(s_dev, s_fbos[i].depth_view, NULL);
            pfn_vkDestroyImage(s_dev, s_fbos[i].depth_img, NULL);
            pfn_vkFreeMemory(s_dev, s_fbos[i].depth_mem, NULL);
        }
    }
    for (int i = 0; i < MAX_TEX_SLOTS; i++) {
        if (s_tex[i].used) {
            pfn_vkDestroyImageView(s_dev, s_tex[i].view, NULL);
            pfn_vkDestroyImage(s_dev, s_tex[i].image, NULL);
            if (s_tex[i].mem_block < 0) pfn_vkFreeMemory(s_dev, s_tex[i].mem, NULL);
        }
    }
    for (int b = 0; b < MAX_MEM_BLOCKS; b++) {
        if (s_mem_blocks[b].used) {
            pfn_vkFreeMemory(s_dev, s_mem_blocks[b].mem, NULL);
            s_mem_blocks[b].used = false;
        }
    }
    for (int i = 0; i < MAX_SAMPLER_SLOTS; i++) {
        if (s_samplers[i].used) pfn_vkDestroySampler(s_dev, s_samplers[i].sampler, NULL);
    }
    if (s_stage_map) pfn_vkUnmapMemory(s_dev, s_stage_mem);
    if (s_stage_buf) pfn_vkDestroyBuffer(s_dev, s_stage_buf, NULL);
    if (s_stage_mem) pfn_vkFreeMemory(s_dev, s_stage_mem, NULL);
    destroy_swapchain();
    destroy_screen_targets();
    if (s_scr_rp) pfn_vkDestroyRenderPass(s_dev, s_scr_rp, NULL);
    if (s_scratch_fb) pfn_vkDestroyFramebuffer(s_dev, s_scratch_fb, NULL);
    if (s_scratch_rp) pfn_vkDestroyRenderPass(s_dev, s_scratch_rp, NULL);
    if (s_pipe_cache) pfn_vkDestroyPipelineCache(s_dev, s_pipe_cache, NULL);
    if (s_pipe_layout) pfn_vkDestroyPipelineLayout(s_dev, s_pipe_layout, NULL);
    if (s_dsl) pfn_vkDestroyDescriptorSetLayout(s_dev, s_dsl, NULL);
    if (s_cmd_pool) pfn_vkDestroyCommandPool(s_dev, s_cmd_pool, NULL);
    pfn_vkDestroyDevice(s_dev, NULL);
    pfn_vkDestroySurfaceKHR(s_inst, s_surface, NULL);
    if (s_debug_msg && pfn_vkDestroyDebugUtilsMessengerEXT) pfn_vkDestroyDebugUtilsMessengerEXT(s_inst, s_debug_msg, NULL);
    pfn_vkDestroyInstance(s_inst, NULL);
    te4_glsl_shutdown();
    s_inited = false;
}

static void vk_resize(int drawable_w, int drawable_h) {
    if (!s_inited || drawable_w <= 0 || drawable_h <= 0) return;
    if (drawable_w == s_screen_w && drawable_h == s_screen_h) return;
    if (s_rp_active) end_rp();
    s_need_swapchain_recreate = true;
}

static void vk_set_vsync(bool vsync) {
    if (s_vsync != vsync) {
        s_vsync = vsync;
        s_need_swapchain_recreate = true;
    }
}

static int  vk_get_max_tex(void) { return s_max_tex_size; }
static bool vk_has_shaders(void) { return true; }
static bool vk_has_fbo(void) { return true; }
static bool vk_has_multitex(void) { return true; }
static bool vk_has_npot(void) { return true; }

const RhiBackendOps g_rhi_vk_ops = {
    "Vulkan 1.1",
    RHI_BACKEND_VULKAN,
    vk_init,
    vk_shutdown,
    vk_resize,
    vk_set_vsync,
    vk_get_max_tex,
    vk_has_shaders,
    vk_has_fbo,
    vk_has_multitex,
    vk_has_npot,
    vk_begin_frame,
    vk_end_frame,
    vk_flush,
    vk_set_viewport,
    vk_push_viewport,
    vk_pop_viewport,
    vk_set_scissor,
    vk_set_clear_color,
    vk_clear,
    vk_set_blend,
    vk_set_blend_raw,
    vk_set_depth_test,
    vk_tex_create_2d,
    vk_tex_create_3d,
    vk_tex_update_2d,
    vk_tex_set_filter,
    vk_tex_set_wrap,
    vk_tex_destroy,
    vk_bind_texture,
    vk_tex_get_size,
    vk_tex_read_pixels,
    vk_fbo_create,
    vk_fbo_destroy,
    vk_fbo_bind,
    vk_fbo_get_bound,
    vk_fbo_begin_texture,
    vk_fbo_end_texture,
    vk_shader_create,
    vk_shader_destroy,
    vk_program_create,
    vk_program_attach,
    vk_program_link,
    vk_program_destroy,
    vk_use_program,
    vk_get_bound_program,
    vk_prog_uniform_loc,
    vk_prog_active_uniform_count,
    vk_prog_active_uniform_info,
    vk_prog_set_1fv,
    vk_prog_set_2fv,
    vk_prog_set_3fv,
    vk_prog_set_4fv,
    vk_prog_set_1iv,
    vk_draw_vertices,
    vk_read_screen_rgb,
    vk_copy_screen_to_tex
};

#endif /* TE4_ENABLE_VULKAN */
