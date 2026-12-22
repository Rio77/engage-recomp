// Vulkan backend for the NVN layer (Windows; macOS uses runtime/nvn/metal.m + renderer.m).
// Files: device.c (instance, window, swapchain, present, screenshots, ImGui hooks), textures.c (images, uploads,
// views), exec.c (command execution: passes, draws, clears, copies, compute), shaders.c (GLSL -> SPIR-V, programs,
// pipelines). Mirrors the Metal backend's behaviour; differences are noted where they happen.
//
// Synchronisation model: every image lives in VK_IMAGE_LAYOUT_GENERAL, and a full memory barrier separates
// render passes, copies and dispatches (Metal tracks these hazards itself). Submissions are numbered; a timeline
// semaphore signals each number, which is what NVN fences (renderer_fence_seq / renderer_wait_seq) wait for.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>  // (Debian / Ubuntu libvulkan-memory-allocator-dev)
#endif

#include "../nvn.h"
#include "../maxwell/shader.h"
#include "pipe_key.h"

void vk_device_fault_report(void);
void vk_guest_heap_prepare(void);
void vk_guest_heap_release(void);
#include <stdlib.h>
static inline int vk_memory_guard(void) {
#ifdef _WIN32
    const char *v = getenv("ENGAGE_VRAM_GUARD");
    return !v || atoi(v) != 0;
#else
    return 0;
#endif
}

#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { if (r_ == VK_ERROR_DEVICE_LOST) vk_device_fault_report(); \
    FATAL("%s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); } } while (0)

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue, present_queue;
    uint32_t qfam, present_qfam;
    VmaAllocator vma;
    VmaPool tex_pool;          // optional pre-warmed DEVICE_LOCAL pool for static decoded ASTC textures
    uint32_t tex_pool_type;
    VkPhysicalDeviceProperties props;
    VkPipelineCache pcache;
    VkSemaphore timeline;      // value = last completed submission number
    VkCommandPool pool;        // render thread only
    bool custom_border, divisor, host_import, placed_heap, mem_budget, radv, sampler_anisotropy;
    uint64_t device_local_bytes;  // total DEVICE_LOCAL heap bytes (UMA carveout detection)
    // VK_EXT_depth_bias_control: depth bias in 24-bit units on the float depth that stands in for DEPTH24 (exec.c)
    bool bias_unorm, bias_exact;
    bool storage_images;  // shaderStorageImageWriteWithoutFormat: compute shaders can store to images (SUST)
    bool cs_subgroup32;  // compute pipelines run with 32-lane subgroups (as the Switch's warps; VK 1.3 size control)
    bool gpl, gpl_fast;  // VK_EXT_graphics_pipeline_library + fast linking (LARECOMP_VK_GPL=0: off)
    bool dyn_vi;         // VK_EXT_vertex_input_dynamic_state (ENGAGE_NO_DYN_VI=1: off)
    PFN_vkCmdSetDepthBias2EXT set_bias2;
    PFN_vkCmdSetVertexInputEXT set_vertex_input;
    // window
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat sc_format;
    VkExtent2D sc_extent;
    uint32_t sc_count;
    VkImage sc_images[8];
    VkImageView sc_views[8];
} VkG;
extern VkG g_vk;

// ---- submissions (exec.c)
// Work is recorded into the current command buffer; uploads go into a separate one that runs first.
VkCommandBuffer vk_cmd(void);         // current command buffer (outside any rendering unless exec.c began one)
VkCommandBuffer vk_upload_cmd(void);  // upload command buffer of the pending submission
uint64_t vk_pending_seq(void);        // number the pending submission will get
uint64_t vk_completed_seq(void);
void vk_wait_seq(uint64_t seq);
void vk_full_barrier(VkCommandBuffer cb);
void vk_end_pass(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra);  // submit + one more cb (present)

// Transient GPU-visible memory that lives until the submission it was allocated for completes.
typedef struct { VkBuffer buf; uint64_t off; void *ptr; } VkSpan;
VkSpan vk_transient(uint64_t size, uint64_t align);
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align);
VkSpan vk_readback(uint64_t size);  // host-cached GPU -> CPU staging (read right after the copy completes)
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout);

// ---- textures (textures.c)
typedef struct TexBackend {
    VkImage image;
    VmaAllocation mem;
    VkFormat format;
    VkImageViewType base_type;
    uint32_t width, height, depth, layers, levels, samples;
    VkImageAspectFlags aspect;
    bool gpu_owned, uploaded, dynamic;
    uint64_t data_hash, sample_hash, checked_frame, full_frame, created_frame;
    int cpu_dirty;  // atomic flag set on explicit nvnTextureWriteTexels()
    uint32_t wgen;  // page write tracking generation at the last upload check (textures.c)
    bool scalable, presented;
    bool native_storage;  // actual image-store target: preserve native texel coordinates
    bool depth_reversed;  // depth clear/write direction inferred for D24-as-float EQUAL tolerance
    uint64_t touched_frame, frame_cleared;
    uint32_t level_gen;
    float sx, sy;          // allocated size / guest size (what drawing and sampling scale by: textures.c create_image)
    float req_sx, req_sy;  // the output scale it was made for (renderer_set_scale): a change reallocates it
    void *pending_rgba;  // host-produced pixels (video) waiting to be uploaded on the render thread
    uint32_t pending_w, pending_h, pending_stride;
    uint8_t astc_bw, astc_bh;  // ASTC without GPU support: decoded to RGBA8 (compute shader or CPU astc.c)
    bool astc_srgb;
    bool astc_gpu;
    int tp;              // runtime/nvn/texpatch.c: 0 not checked yet, -1 none, else known UI texture + 1
    uint32_t tp_gen;     // texpatch_generation() it was last uploaded with
    int reg;  // slot in textures.c's live list + 1 (a reboot destroys them all)
    VkFormat storage_fmt;  // NVN image textures (compute stores): the view format for that, else VK_FORMAT_UNDEFINED
    VkImageUsageFlags guest_usage;  // usage of the current guest image, including any allocation fallback
} TexBackend;

TexBackend *vk_tex(NvnTexture *t, bool for_render);  // backend image (uploads CPU contents unless for_render)
TexBackend *vk_require_native_storage(NvnTexture *t);
VkFormat vk_format(uint32_t nvn_format);
bool vk_format_alpha_one(uint32_t nvn_format);
// View of t (optionally through an NVN texture view) for rendering or sampling.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype);
VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect);
VkImageView vk_dummy_view(int textype);
VkSampler vk_sampler(NvnSamplerDesc *d);
VkSampler vk_sampler_for(NvnSamplerDesc *d, float extra_bias, bool allow_af_override);
VkSampler vk_default_sampler(bool linear);
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect);
// Destruction once every submission that may use the object has completed.
void vk_defer_image(VkImage img, VmaAllocation mem);
void vk_defer_view(VkImageView v);
void vk_views_forget(TexBackend *b);  // drop (deferred) the cached views of an image being replaced
uint64_t vk_frame_counter(void);
void vk_frametime_note_present(uint64_t frame, uint64_t dt_ns, uint64_t present_ns,
                               uint64_t acquire_ns, uint64_t queue_present_ns,
                               uint64_t guest_ns, uint64_t worker_delay_ns);
void vk_frametime_flush(void);
bool vk_async_enqueue_present(NvnTexture *t, const int crop[4], uint32_t tex_w, uint32_t tex_h,
                              uint64_t frame_idx, uint64_t guest_ns, bool open_menu_test);
void vk_present_worker_exec(NvnTexture *t, const int crop[4], uint32_t tex_w, uint32_t tex_h,
                            uint64_t frame_idx, uint64_t guest_ns, bool open_menu_test);

// ---- shaders / pipelines (shaders.c, exec.c)
VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name);  // NULL on failure (logged)
VkShaderModule vk_builtin_shader(const char *name);  // internal shaders (clear, copy, present)
ShaderInfo *vk_translate_cached(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key, uint64_t *hash);
void vk_xlat_stats(uint64_t *hits, uint64_t *misses);

// ---- device / window (device.c)
bool vk_init_headless(void);
void vk_shutdown_headless(void);
void vk_sync_gpu_buf_writes(uint64_t addr, uint64_t size);
void vk_gpuprof_mark_end(VkCommandBuffer cb);
void vk_pipeline_cache_save(void);
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);

// ---- offline pipeline prewarming (exec.c)
typedef struct VkOfflineProg VkOfflineProg;
void vk_warm_seed_begin(void);
void vk_warm_seed_end(void);
VkOfflineProg *vk_offline_prog_create(uint64_t vxh, uint64_t fxh, uint32_t vs_out_mask);
void vk_offline_prog_destroy(VkOfflineProg *p);
uint32_t vk_offline_prog_attr_mask(const VkOfflineProg *p);
uint32_t vk_offline_prog_out_mask(const VkOfflineProg *p);
bool vk_offline_build_graphics(VkOfflineProg *p, const PipeKey *k);
bool vk_offline_build_compute(uint64_t cxh, const uint32_t local[3]);
bool vk_gpl_supported(void);
bool vk_offline_prebuild_vs_lib(uint64_t vxh, uint8_t poly_fill);
bool vk_offline_prebuild_fs_lib(uint64_t fxh, uint32_t samples, uint8_t a2c);
VkFormat vk_depth24_stencil8_format(void);
VkFormat vk_vertex_format_supported(VkFormat f);
bool vk_divisor_supported(void);
