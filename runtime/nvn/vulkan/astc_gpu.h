// GPU compute decoder for 2D LDR ASTC textures on Vulkan GPUs lacking hardware ASTC (RADV / Steam Deck).
// A/B toggle: ENGAGE_ASTC_GPU=0 disables GPU ASTC decoding and falls back to runtime/nvn/astc.c.
// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "vk.h"

typedef struct {
    uint32_t src_word_off;  // offset inside SSBO buffer in 32-bit words (16-byte aligned ASTC block)
    uint32_t img_w;         // destination mip width clamped to image extent
    uint32_t img_h;         // destination mip height clamped to image extent
    uint32_t wb;            // source block grid width
    uint32_t hb;            // source block grid height
    uint32_t bw;            // ASTC block width (4..12)
    uint32_t bh;            // ASTC block height (4..12)
    uint32_t srgb;          // 0 = linear, 1 = sRGB
    uint32_t swizzled;      // 0 = linear packed rows (stride = wb * 16), 1 = Tegra GOB block-linear
    uint32_t bh_log2;       // Tegra block_height_log2 (when swizzled == 1)
    uint32_t width_gobs;    // (wb * 16 + 63) / 64 (when swizzled == 1)
    uint32_t reserved;
} AstcGpuPush;

// Initializes the ASTC compute pipeline on first call; returns false if unavailable.
bool vk_astc_gpu_ready(void);
void vk_astc_gpu_reset(void);

// Records a compute dispatch on cb that decodes wb x hb ASTC blocks from src (at src_byte_off) into
// UNORM8 storage image view dst_view (img_w x img_h). Caller manages pipeline/submission barriers.
bool vk_astc_gpu_dispatch(VkCommandBuffer cb, VkBuffer src_buf, uint64_t src_byte_off, VkImageView dst_view,
                          const AstcGpuPush *pc);
