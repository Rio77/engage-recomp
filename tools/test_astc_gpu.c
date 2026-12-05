// Verify GPU compute ASTC LDR decode matches CPU astc_decode_ldr() bit-for-bit across all 14 2D footprints,
// linear/sRGB, swizzled/linear GOB layouts, partial edge blocks, multi-partition, dual-plane, and void-extent.
// SPDX-License-Identifier: MIT
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/astc.h"
#include "../runtime/nvn/tegra.h"
#include "../runtime/nvn/vulkan/astc_gpu.h"
#include "../runtime/nvn/vulkan/vk.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

VkG g_vk;
static VkDescriptorPool g_pool;

void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    abort();
}
void rt_fatal_trace(void) { abort(); }
const char smaa_hlsl_src[] = "";
void vk_device_fault_report(void) {}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &layout,
    };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &ds));
    return ds;
}

static uint32_t find_mem(uint32_t bits, VkMemoryPropertyFlags req) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
    rt_fatal("no matching memory type %#x\n", bits);
    return 0;
}

static void init_vk(void) {
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "test_astc_gpu",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VK_CHECK(vkCreateInstance(&ii, NULL, &g_vk.inst));
    uint32_t np = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(g_vk.inst, &np, NULL));
    if (!np) rt_fatal("no Vulkan physical devices\n");
    VkPhysicalDevice devs[8];
    if (np > 8) np = 8;
    VK_CHECK(vkEnumeratePhysicalDevices(g_vk.inst, &np, devs));
    g_vk.phys = devs[0];
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    VkPhysicalDeviceFeatures feats;
    vkGetPhysicalDeviceFeatures(g_vk.phys, &feats);
    g_vk.storage_images = feats.shaderStorageImageWriteWithoutFormat != 0;

    uint32_t nqf = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, NULL);
    VkQueueFamilyProperties qf[16];
    if (nqf > 16) nqf = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, qf);
    for (uint32_t i = 0; i < nqf; i++) {
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            g_vk.qfam = i;
            break;
        }
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                  .queueFamilyIndex = g_vk.qfam, .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
    VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);

    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                  .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512}};
    VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                      .maxSets = 512, .poolSizeCount = 2, .pPoolSizes = ps};
    VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &dpi, NULL, &g_pool));
}

static uint64_t rng_s = 0x9e3779b97f4a7c15ull;
static uint32_t rng32(void) {
    rng_s ^= rng_s >> 12; rng_s ^= rng_s << 25; rng_s ^= rng_s >> 27;
    return (uint32_t)((rng_s * 0x2545F4914F6CDD1Dull) >> 32);
}

static void fill_diverse_blocks(uint8_t *blocks, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *b = blocks + (size_t)i * 16;
        uint32_t kind = i % 10;
        if (kind == 0) {
            // Valid void-extent LDR RGBA block with 16-bit constant color
            memset(b, 0, 16);
            b[0] = 0xFC; b[1] = 0xFD; b[2] = 0xFF; b[3] = 0xFF;
            b[4] = 0xFF; b[5] = 0xFF; b[6] = 0xFF; b[7] = 0xFF;
            b[8] = 0x12; b[9] = (uint8_t)(i * 37);
            b[10] = 0x34; b[11] = (uint8_t)(i * 73);
            b[12] = 0x56; b[13] = (uint8_t)(i * 19);
            b[14] = 0x78; b[15] = (uint8_t)(0x40 + i);
        } else if (kind == 1) {
            // Void-extent with HDR flag -> must decode as magenta error block
            memset(b, 0xFF, 16);
            b[0] = 0xFC; b[1] = 0xFF;
        } else {
            // Constructed valid 1-..4-partition & random patterns covering trits, quints, dual-plane, and CEMs 0..13
            for (int k = 0; k < 16; k += 4) {
                uint32_t v = rng32();
                memcpy(b + k, &v, 4);
            }
            if (kind == 2 || kind == 3) {
                // Force clean 4x4 weight grid (wx=4,wy=4, quant=3..7, single or 2-partition)
                uint32_t p = (kind == 3) ? 1u : 0u;
                uint32_t cem = (kind == 2) ? 8u : 13u;
                b[0] = (uint8_t)((0u << 7) | (1u << 5) | (0u << 4) | 0x0Du);
                b[1] = (uint8_t)((cem << 5) | (p << 3) | 0u);
            } else if (kind == 4) {
                // Dual-plane 2x2 weight grid with 1 partition, CEM=12
                b[0] = 0x0Du | (1u << 5);
                b[1] = (uint8_t)((0x04u | (12u << 5)) & 0xFFu);
                b[2] = 0x01u;
            }
        }
    }
}

int main(void) {
    setenv("LARECOMP_VK_NO_SPIRV_CACHE", "1", 1);
    init_vk();
    CHECK(vk_astc_gpu_ready());

    static const uint8_t sizes[14][2] = {
        {4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}
    };

    const VkDeviceSize ssbo_sz = 1u << 20;
    const VkDeviceSize read_sz = 4u << 20;
    VkBuffer sbuf = VK_NULL_HANDLE, rbuf = VK_NULL_HANDLE;
    VkDeviceMemory smem = VK_NULL_HANDLE, rmem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ssbo_sz,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VK_CHECK(vkCreateBuffer(g_vk.dev, &bci, NULL, &sbuf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_vk.dev, sbuf, &mr);
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
    };
    VK_CHECK(vkAllocateMemory(g_vk.dev, &mai, NULL, &smem));
    VK_CHECK(vkBindBufferMemory(g_vk.dev, sbuf, smem, 0));
    uint8_t *sptr = NULL;
    VK_CHECK(vkMapMemory(g_vk.dev, smem, 0, ssbo_sz, 0, (void **)&sptr));

    bci.size = read_sz;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VK_CHECK(vkCreateBuffer(g_vk.dev, &bci, NULL, &rbuf));
    vkGetBufferMemoryRequirements(g_vk.dev, rbuf, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(g_vk.dev, &mai, NULL, &rmem));
    VK_CHECK(vkBindBufferMemory(g_vk.dev, rbuf, rmem, 0));
    uint8_t *rptr = NULL;
    VK_CHECK(vkMapMemory(g_vk.dev, rmem, 0, read_sz, 0, (void **)&rptr));

    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = g_vk.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &cbai, &cb));
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_CHECK(vkCreateFence(g_vk.dev, &fi, NULL, &fence));

    int tested = 0;
    for (int s = 0; s < 14; s++) {
        uint32_t bw = sizes[s][0], bh = sizes[s][1];
        uint32_t w = 73, h = 59;  // non-multiples of bw/bh (tests partial right/bottom blocks)
        uint32_t wb = (w + bw - 1) / bw, hb = (h + bh - 1) / bh;
        uint32_t nb = wb * hb;
        uint8_t *lin_blocks = malloc((size_t)nb * 16);
        uint8_t *cpu_rgba = malloc((size_t)w * h * 4);

        for (int srgb = 0; srgb <= 1; srgb++) {
            for (int swiz = 0; swiz <= 1; swiz++) {
                fill_diverse_blocks(lin_blocks, nb);
                astc_decode_ldr_single(lin_blocks, w, h, bw, bh, srgb != 0, cpu_rgba);

                uint32_t bh_log2 = tegra_default_block_height_log2(hb);
                uint32_t width_gobs = (wb * 16u + 63u) >> 6u;
                uint32_t gob_rows = 8u << bh_log2;
                uint64_t swiz_sz = (uint64_t)width_gobs * 512ull * (1ull << bh_log2) * ((hb + gob_rows - 1u) / gob_rows);
                uint64_t src_off = (s * 4096ull) & ~15ull;  // non-zero SSBO offset test
                if (swiz) {
                    tegra_swizzle(lin_blocks, sptr + src_off, wb, hb, 1, 16, bh_log2, 0);
                } else {
                    memcpy(sptr + src_off, lin_blocks, (size_t)nb * 16);
                    (void)swiz_sz;
                }

                VkImageCreateInfo ici = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                    .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | (srgb ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0u),
                    .imageType = VK_IMAGE_TYPE_2D,
                    .format = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                    .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                    .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                    .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                };
                VkImage img = VK_NULL_HANDLE;
                VK_CHECK(vkCreateImage(g_vk.dev, &ici, NULL, &img));
                VkMemoryRequirements imr;
                vkGetImageMemoryRequirements(g_vk.dev, img, &imr);
                VkMemoryAllocateInfo imai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                             .allocationSize = imr.size,
                                             .memoryTypeIndex = find_mem(imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
                VkDeviceMemory imem = VK_NULL_HANDLE;
                VK_CHECK(vkAllocateMemory(g_vk.dev, &imai, NULL, &imem));
                VK_CHECK(vkBindImageMemory(g_vk.dev, img, imem, 0));

                VkImageViewCreateInfo ivci = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                    .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                    .format = VK_FORMAT_R8G8B8A8_UNORM,
                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                };
                VkImageView iv = VK_NULL_HANDLE;
                VK_CHECK(vkCreateImageView(g_vk.dev, &ivci, NULL, &iv));

                VK_CHECK(vkResetCommandBuffer(cb, 0));
                VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
                VK_CHECK(vkBeginCommandBuffer(cb, &cbi));
                VkImageMemoryBarrier2 ib = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .srcAccessMask = 0,
                    .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                };
                VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
                vkCmdPipelineBarrier2(cb, &dep);

                AstcGpuPush pc = {.img_w = w, .img_h = h, .wb = wb, .hb = hb, .bw = bw, .bh = bh,
                                  .srgb = (uint32_t)srgb, .swizzled = (uint32_t)swiz, .bh_log2 = bh_log2, .width_gobs = width_gobs};
                CHECK(vk_astc_gpu_dispatch(cb, sbuf, src_off, iv, &pc));

                VkImageMemoryBarrier2 ib2 = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                    .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                };
                dep.pImageMemoryBarriers = &ib2;
                vkCmdPipelineBarrier2(cb, &dep);
                VkBufferImageCopy rg = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
                vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, rbuf, 1, &rg);
                VK_CHECK(vkEndCommandBuffer(cb));

                VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                VK_CHECK(vkQueueSubmit(g_vk.queue, 1, &si, fence));
                VK_CHECK(vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, 10000000000ull));
                VK_CHECK(vkResetFences(g_vk.dev, 1, &fence));

                size_t npx = (size_t)w * h * 4;
                int diff = memcmp(rptr, cpu_rgba, npx);
                if (diff != 0) {
                    for (size_t k = 0; k < npx; k++) {
                        if (rptr[k] != cpu_rgba[k]) {
                            fprintf(stderr, "MISMATCH %ux%u srgb=%d swiz=%d at byte %zu (px %zu ch %zu): gpu=%u cpu=%u\n",
                                    bw, bh, srgb, swiz, k, k / 4, k % 4, rptr[k], cpu_rgba[k]);
                            return 1;
                        }
                    }
                }
                vkDestroyImageView(g_vk.dev, iv, NULL);
                vkDestroyImage(g_vk.dev, img, NULL);
                vkFreeMemory(g_vk.dev, imem, NULL);
                tested++;
            }
        }
        free(lin_blocks);
        free(cpu_rgba);
    }

    vk_astc_gpu_reset();
    vkDestroyFence(g_vk.dev, fence, NULL);
    vkDestroyDescriptorPool(g_vk.dev, g_pool, NULL);
    vkDestroyCommandPool(g_vk.dev, g_vk.pool, NULL);
    vkDestroyBuffer(g_vk.dev, sbuf, NULL);
    vkDestroyBuffer(g_vk.dev, rbuf, NULL);
    vkFreeMemory(g_vk.dev, smem, NULL);
    vkFreeMemory(g_vk.dev, rmem, NULL);
    vkDestroyDevice(g_vk.dev, NULL);
    vkDestroyInstance(g_vk.inst, NULL);
    printf("astc gpu: ok (%d/%d cases matched bit-for-bit)\n", tested, 14 * 4);
    return 0;
}
