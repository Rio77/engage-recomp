#include "engage_pipeline_cache.h"
// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../cloud_save.h"
#include "../../paths.h"
#include "../../settings.h"
#include "../../ui/menu.h"
#include "vk.h"
#include "../../engage_timing.h"
#include "../output_scale.h"
#include "../renderer.h"

VkG g_vk;
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    static int n;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && n++ < 500) LOG("[vk] %s\n", d->pMessage);
    return VK_FALSE;
}

static void vk_configure_mesa_cache(void) {
#ifdef __linux__
    const char *fov = getenv("ENGAGE_ALLOW_FOSSILIZE");
    if (!fov || strcmp(fov, "1") != 0) {
        setenv("DISABLE_VK_LAYER_VALVE_steam_fossilize_1", "1", 0);
    }
    const char *ov = getenv("ENGAGE_MESA_CACHE_OVERRIDE");
    if (ov && !strcmp(ov, "0")) return;
    const char *dis = getenv("MESA_SHADER_CACHE_DISABLE");
    if (dis && (!strcmp(dis, "1") || !strcmp(dis, "true"))) return;
    const char *root = rt_data_root();
    if (!root || !*root) return;
    char cache_dir[1100], mesa_dir[1152];
    snprintf(cache_dir, sizeof cache_dir, "%s/cache", root);
    snprintf(mesa_dir, sizeof mesa_dir, "%s/cache/mesa_cache", root);
    mkdir(cache_dir, 0755);
    mkdir(mesa_dir, 0755);
    unsetenv("MESA_GLSL_CACHE_DIR");
    unsetenv("MESA_DISK_CACHE_READ_ONLY_FOZ_DBS");
    unsetenv("MESA_DISK_CACHE_READ_ONLY_FOZ_DBS_DYNAMIC_LIST");
    unsetenv("MESA_DISK_CACHE_COMBINE_RW_WITH_RO_FOZ");
    setenv("MESA_SHADER_CACHE_DIR", mesa_dir, 1);
    setenv("MESA_DISK_CACHE_SINGLE_FILE", "0", 1);
    setenv("MESA_SHADER_CACHE_MAX_SIZE", "2G", 0);
    LOG("[vk] mesa shader cache: %s\n", mesa_dir);
#endif
}

// LARECOMP_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static bool create_instance_ex(bool headless) {
    vk_configure_mesa_cache();
    const char *ext[16];
    uint32_t n_ext = 0;
    if (!headless) {
        Uint32 n_sdl = 0;
        const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
        for (Uint32 i = 0; i < n_sdl && n_ext < 14; i++) ext[n_ext++] = sdl_ext[i];
    }
    extern void vkpt_instance_exts(const char **ext, uint32_t *n, uint32_t cap);  // present_timing.c
    if (!headless) vkpt_instance_exts(ext, &n_ext, 15);
    bool validate = getenv("LARECOMP_VK_VALIDATION") != NULL;
    if (validate) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "LARecomp",
                             .pEngineName = "LARecomp", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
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
        if (headless) { LOG("[vk] headless vkCreateInstance failed: %d\n", r); return false; }
        FATAL("vkCreateInstance: %d (is a Vulkan 1.3 driver installed?)\n", r);
    }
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

static void create_instance(void) { create_instance_ex(false); }

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Discrete GPU first (LARECOMP_GPU=<index> picks one), needs Vulkan 1.3 and a queue that can present (unless headless).
static bool pick_device_ex(bool headless) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    if (!n) {
        if (headless) { LOG("[vk] no Vulkan device\n"); return false; }
        FATAL("no Vulkan device\n");
    }
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
    int want = getenv("LARECOMP_GPU") ? atoi(getenv("LARECOMP_GPU")) : -1, best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if ((int)i == want) score = 100;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) {
        free(pd);
        if (headless) { LOG("[vk] no Vulkan 1.3 device\n"); return false; }
        FATAL("no Vulkan 1.3 device\n");
    }
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    {
        VkPhysicalDeviceDriverProperties dp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        g_vk.radv = dp.driverID == VK_DRIVER_ID_MESA_RADV;
    }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = headless ? VK_TRUE : VK_FALSE;
        if (!headless) vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) { g_vk.qfam = i; break; }
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) {
        if (headless) { LOG("[vk] no graphics+compute queue\n"); return false; }
        FATAL("no graphics+present queue\n");
    }
    LOG("[vk] using %s\n", g_vk.props.deviceName);
    return true;
}

static void pick_device(void) { pick_device_ex(false); }

static uint64_t g_vma_alloc_cnt, g_vma_alloc_bytes, g_vma_free_cnt;
uint64_t prof_vma_img_ns, prof_vma_img_cnt;
static void VKAPI_PTR vma_cb_alloc(VmaAllocator a, uint32_t mem_type, VkDeviceMemory mem, VkDeviceSize size, void *ud) {
    (void)a; (void)mem_type; (void)mem; (void)ud;
    __atomic_fetch_add(&g_vma_alloc_cnt, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_vma_alloc_bytes, (uint64_t)size, __ATOMIC_RELAXED);
}
static void VKAPI_PTR vma_cb_free(VmaAllocator a, uint32_t mem_type, VkDeviceMemory mem, VkDeviceSize size, void *ud) {
    (void)a; (void)mem_type; (void)mem; (void)size; (void)ud;
    __atomic_fetch_add(&g_vma_free_cnt, 1, __ATOMIC_RELAXED);
}
void vk_vma_prof_take(uint64_t *allocs, uint64_t *bytes, uint64_t *frees) {
    *allocs = __atomic_exchange_n(&g_vma_alloc_cnt, 0, __ATOMIC_RELAXED);
    *bytes = __atomic_exchange_n(&g_vma_alloc_bytes, 0, __ATOMIC_RELAXED);
    *frees = __atomic_exchange_n(&g_vma_free_cnt, 0, __ATOMIC_RELAXED);
}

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

static bool create_device_ex(bool headless) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    const char *ext[32];
    uint32_t n_ext = 0;
    if (!headless) ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    {
        const char *eb = getenv("ENGAGE_VMA_BUDGET");
        bool want_budget = !eb || atoi(eb) != 0;
        g_vk.mem_budget = want_budget && has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        if (g_vk.mem_budget) ext[n_ext++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    }
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    bool dbc_ext = has_ext(ep, ne, VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME);
    bool gpl_ext = has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                   has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                   !(getenv("LARECOMP_VK_GPL") && !atoi(getenv("LARECOMP_VK_GPL")));
    bool dyn_vi_ext = has_ext(ep, ne, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME) &&
                      !(getenv("ENGAGE_NO_DYN_VI") && atoi(getenv("ENGAGE_NO_DYN_VI")) != 0);
    bool eds3_env = !getenv("ENGAGE_RADV_EDS3") || atoi(getenv("ENGAGE_RADV_EDS3")) != 0;
    bool eds3_ext = eds3_env && has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    bool placed_ext = getenv("FE3H_MANAGED_HEAP") && has_ext(ep, ne, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME) &&
                      has_ext(ep, ne, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME);
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    if (placed_ext) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &placed};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
    }
    g_vk.placed_heap = placed_ext && placed.memoryMapPlaced;
    if (g_vk.placed_heap) {
        ext[n_ext++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;
    }
    g_fault_ext = fault;

    // features the backend relies on (all present on current desktop drivers)
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT dyn_vi_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT,
        .pNext = eds3_ext ? &eds3_have : NULL};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
        .pNext = dyn_vi_ext ? (void *)&dyn_vi_have : eds3_ext ? (void *)&eds3_have : NULL};
    VkPhysicalDeviceDepthBiasControlFeaturesEXT dbc_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT,
        .pNext = gpl_ext ? (void *)&gpl_have : dyn_vi_ext ? (void *)&dyn_vi_have : eds3_ext ? (void *)&eds3_have : NULL};
    VkPhysicalDeviceFeatures2 have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = dbc_ext ? (void *)&dbc_have : gpl_ext ? (void *)&gpl_have : dyn_vi_ext ? (void *)&dyn_vi_have : eds3_ext ? (void *)&eds3_have : NULL};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
    bool radv_color_write_mask = g_vk.radv && eds3_ext && eds3_have.extendedDynamicState3ColorWriteMask;
    VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gpl_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
    if (gpl_ext) {
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &gpl_props};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    }
    g_vk.gpl = gpl_ext && gpl_have.graphicsPipelineLibrary == VK_TRUE;
    g_vk.gpl_fast = g_vk.gpl && gpl_props.graphicsPipelineLibraryFastLinking == VK_TRUE;
    if (g_vk.gpl && !g_vk.gpl_fast) g_vk.gpl = false; /* only beneficial when fast-linking is supported */
    if (g_vk.gpl) {
        ext[n_ext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
    }
    g_vk.dyn_vi = dyn_vi_ext && dyn_vi_have.vertexInputDynamicState == VK_TRUE;
    if (g_vk.dyn_vi) ext[n_ext++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
    LOG("[vk] gpl: %s%s\n", g_vk.gpl ? "yes" : "no", g_vk.gpl_fast ? " (fast-link)" : "");
    LOG("[vk] vertex input dynamic state: %s\n", g_vk.dyn_vi ? "yes" : "no");
    // Depth bias in 24-bit units on float depth (DEPTH24 formats stand in as D32 on AMD): the constant term of a float
    // depth format scales with the depth's exponent, far smaller than 2^-24 - Three Houses' outlines, pushed back by
    // bias, came through thin geometry (cloaks) as black shards
    g_vk.bias_unorm = dbc_ext && dbc_have.depthBiasControl && dbc_have.leastRepresentableValueForceUnormRepresentation;
    g_vk.bias_exact = g_vk.bias_unorm && dbc_have.depthBiasExact;
    if (g_vk.bias_unorm) ext[n_ext++] = VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME;
    LOG("[vk] depth bias control: %s%s\n", g_vk.bias_unorm ? "yes" : "no", g_vk.bias_exact ? " (exact)" : "");
    VkPhysicalDeviceDepthBiasControlFeaturesEXT dbc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT,
                                                       .depthBiasControl = VK_TRUE,
                                                       .leastRepresentableValueForceUnormRepresentation = VK_TRUE,
                                                       .depthBiasExact = g_vk.bias_exact};
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    {   // 32-lane subgroups for compute: guest shaders use warp-sized ballots / lane ids / shuffles (an AMD wave64 would
        // split one warp's work across bits the 32-bit ballot results cannot hold)
        VkPhysicalDeviceVulkan13Features q13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 qf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q13};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &qf);
        VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceVulkan11Properties p11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = &p13};
        VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p11};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &pp);
        g_vk.cs_subgroup32 = q13.subgroupSizeControl && p13.minSubgroupSize <= 32 && p13.maxSubgroupSize >= 32 &&
                             (p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) && !getenv("LARECOMP_NO_SUBGROUP32");
        maxwell_scf = getenv("FE3H_COMPUTE_SCF") != NULL;
        const char *lighting = getenv("FE3H_LIGHTING_SCF");
        fe3h_lighting_scf = lighting && atoi(lighting) != 0; // enabled by the launcher only after comparison
        const char *ydir = getenv("LARECOMP_YDIR");
        fe3h_ydir_fix = !ydir || atoi(ydir) != 0;
        LOG("[scf] selected lighting shader %s; y direction fix %s\n",
            fe3h_lighting_scf ? "structured" : "original", fe3h_ydir_fix ? "on" : "off");
        extern bool maxwell_glsl_warp64;  // (no 32-lane compute: each half of a 64-lane subgroup plays a warp)
        maxwell_glsl_warp64 = !g_vk.cs_subgroup32 && p11.subgroupSize > 32 && !getenv("LARECOMP_NO_WARP64");
        const char *stats = getenv("LARECOMP_SHADER_STATS");  // (maxwell/shader.h): "all" or <hash>[,<hash>...]
        if (stats && !strcmp(stats, "all")) maxwell_stats_all = true;
        for (const char *q = maxwell_stats_all ? NULL : stats; q && *q && maxwell_stats_nonly < 16;) {
            const char *start = q;
            uint64_t hv = strtoull(q, (char **)&q, 16);
            if (q == start) break;  // (not a hash)
            maxwell_stats_only[maxwell_stats_nonly++] = hv;
            while (*q == ',' || *q == ' ') q++;
        }
        if (maxwell_scf) LOG("[scf] compute structured control flow on (%s)\n", maxwell_scf_nonly ? "listed shaders" : "every shader");
        LOG("[vk] subgroups: %u lanes (%u..%u)%s\n", p11.subgroupSize, p13.minSubgroupSize, p13.maxSubgroupSize,
            g_vk.cs_subgroup32 ? ", compute at 32" : maxwell_glsl_warp64 ? ", compute as two 32-lane warps per subgroup" : "");
    }
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .subgroupSizeControl = g_vk.cs_subgroup32,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE,
                                            .shaderDemoteToHelperInvocation = VK_TRUE, .shaderTerminateInvocation = VK_TRUE,
                                            .maintenance4 = VK_TRUE,
                                            .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .timelineSemaphore = VK_TRUE, .shaderInt8 = VK_TRUE, .samplerMirrorClampToEdge = VK_TRUE,
                                            .uniformAndStorageBuffer8BitAccess = VK_TRUE, .storageBuffer8BitAccess = VK_TRUE,
                                            .scalarBlockLayout = VK_TRUE, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .storageBuffer16BitAccess = VK_TRUE, .pNext = &f12};
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE,
                                           .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&ff : (void *)&f11};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
        .graphicsPipelineLibrary = VK_TRUE};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT color_write_mask = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
        .extendedDynamicState3ColorWriteMask = VK_TRUE};
    if (g_vk.gpl) { gpl_en.pNext = f.pNext; f.pNext = &gpl_en; }
    else if (radv_color_write_mask) {
        // Mesa 26.3.1+ RADV workaround: initialize epilog cache when GPL is off (ENGAGE_RADV_EDS3=0 disables).
        ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
        color_write_mask.pNext = f.pNext;
        f.pNext = &color_write_mask;
        LOG("[vk] radv eds3 colorWriteMask workaround enabled\n");
    }
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT dyn_vi_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT,
        .vertexInputDynamicState = VK_TRUE};
    if (g_vk.dyn_vi) { dyn_vi_en.pNext = f.pNext; f.pNext = &dyn_vi_en; }
    if (g_vk.bias_unorm) { dbc.pNext = f.pNext; f.pNext = &dbc; }
    if (g_vk.placed_heap) {
        placed.memoryMapRangePlaced = VK_FALSE;
        placed.memoryUnmapReserve = VK_FALSE;
        placed.pNext = f.pNext; f.pNext = &placed;
    }
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    g_vk.sampler_anisotropy = h->samplerAnisotropy == VK_TRUE;
    b->textureCompressionBC = h->textureCompressionBC;
    b->shaderInt64 = h->shaderInt64;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    b->shaderClipDistance = h->shaderClipDistance;
    b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;  // (SUST: compute image stores)
    g_vk.storage_images = h->shaderStorageImageWriteWithoutFormat;
    if (!g_vk.storage_images) LOG("[vk] warning: no shaderStorageImageWriteWithoutFormat (compute image stores skipped)\n");
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
    float priorities[2] = {1.0f, 1.0f};
    uint32_t present_index = 0;
    g_vk.present_qfam = g_vk.qfam;
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *families = calloc(nq, sizeof *families);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, families);
    if (!headless && getenv("FE3H_SEPARATE_PRESENT")) {
        if (families[g_vk.qfam].queueCount > 1) present_index = 1;
        else for (uint32_t i = 0; i < nq; i++) {
            VkBool32 supported = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &supported);
            if (i != g_vk.qfam && families[i].queueCount && supported) { g_vk.present_qfam = i; break; }
        }
    }
    free(families);
    bool other_family = g_vk.present_qfam != g_vk.qfam;
    VkDeviceQueueCreateInfo qi[2] = {
        {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
         .queueCount = present_index + 1, .pQueuePriorities = priorities},
        {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.present_qfam,
         .queueCount = 1, .pQueuePriorities = priorities}};
    extern void vkpt_device_exts(VkPhysicalDevice, const VkExtensionProperties *, uint32_t, const char **, uint32_t *, uint32_t,
                                 void **);  // present_timing.c
    if (!headless) vkpt_device_exts(g_vk.phys, ep, ne, ext, &n_ext, 32, &f.pNext);
    free(ep);
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = other_family ? 2 : 1,
                             .pQueueCreateInfos = qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    if (headless) {
        VkResult r = vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev);
        if (r != VK_SUCCESS) { LOG("[vk] headless vkCreateDevice failed: %d\n", r); return false; }
    } else {
        VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
        extern void vkpt_device_created(VkDevice);
        vkpt_device_created(g_vk.dev);
    }
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    vkGetDeviceQueue(g_vk.dev, g_vk.present_qfam, present_index, &g_vk.present_queue);
    LOG("[present-queue] graphics %u:0, present %u:%u (%s)\n", g_vk.qfam, g_vk.present_qfam, present_index,
        other_family || present_index ? "separate" : "shared");
    {   // keep 32-bit denormals in translated shaders where the GPU can (maxwell/shader.h maxwell_glsl_denorm_preserve)
        extern bool maxwell_glsl_denorm_preserve;
        VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        maxwell_glsl_denorm_preserve = p12.shaderDenormPreserveFloat32 && !getenv("LARECOMP_NO_DENORM_PRESERVE");
        LOG("[vk] fp32 denormals: %s%s\n", p12.shaderDenormPreserveFloat32 ? "can preserve" : "flushed (no DenormPreserve)",
            maxwell_glsl_denorm_preserve ? ", preserving" : "");
    }
    if (g_vk.bias_unorm) {
        g_vk.set_bias2 = (PFN_vkCmdSetDepthBias2EXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetDepthBias2EXT");
        if (!g_vk.set_bias2) g_vk.bias_unorm = false;
    }
    if (g_vk.dyn_vi) {
        g_vk.set_vertex_input = (PFN_vkCmdSetVertexInputEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetVertexInputEXT");
        if (!g_vk.set_vertex_input) g_vk.dyn_vi = false;
    }

    {
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        uint64_t dl = 0;
        for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
            if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) dl += mp.memoryHeaps[i].size;
        g_vk.device_local_bytes = dl;
    }
    const char *blk_env = getenv("ENGAGE_VMA_BLOCK_MB");
    uint32_t block_mb = blk_env ? (uint32_t)atoi(blk_env) : 64u;
    if (block_mb > 256u) block_mb = 256u;
    static const VmaDeviceMemoryCallbacks vma_cbs = {.pfnAllocate = vma_cb_alloc, .pfnFree = vma_cb_free};
    VmaAllocatorCreateInfo ai = {
        .flags = g_vk.mem_budget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0,
        .physicalDevice = g_vk.phys,
        .device = g_vk.dev,
        .preferredLargeHeapBlockSize = (VkDeviceSize)block_mb << 20,
        .pDeviceMemoryCallbacks = &vma_cbs,
        .instance = g_vk.inst,
        .vulkanApiVersion = VK_API_VERSION_1_3,
    };
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));
    LOG("[vk] vma: budget=%s block=%uMB device_local=%lluMB integrated=%d\n",
        g_vk.mem_budget ? "yes" : "no", block_mb,
        (unsigned long long)(g_vk.device_local_bytes >> 20),
        g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0);

    // Pre-warmed DEVICE_LOCAL VmaPool for static decoded ASTC textures.
    // Eliminates synchronous vkAllocateMemory() stalls on the Render Worker during Somniel streaming/loads.
    // Full Somniel exploration allocates ~3.15 GiB of decoded RGBA8 ASTC textures; pre-warming 3456 MiB on >=6 GiB
    // devices keeps blk+=0 across the entire map and across battle->Somniel reloads (114 textures in 2 ms, 0 hitches).
    // A/B toggle: ENGAGE_VMA_TEX_POOL_MB=0 (off) or N MiB (default: 3456 on >=6 GiB, 1536 on >=4 GiB, 0 on <4 GiB).
    const char *pool_env = getenv("ENGAGE_VMA_TEX_POOL_MB");
    uint64_t dl_mb = g_vk.device_local_bytes >> 20;
    uint32_t default_pool_mb = dl_mb >= 6000u ? 3456u : (dl_mb >= 4000u ? 1536u : 0u);
    uint32_t pool_mb = pool_env ? (uint32_t)atoi(pool_env) : default_pool_mb;
    if (pool_mb > 0 && block_mb > 0) {
        uint64_t max_safe_mb = (dl_mb * 60u) / 100u;
        if (max_safe_mb > 3584u) max_safe_mb = 3584u;
        if (pool_mb > max_safe_mb) pool_mb = (uint32_t)max_safe_mb;
        uint32_t min_blocks = (pool_mb + block_mb - 1) / block_mb;
        if (min_blocks > 0) {
            VkImageCreateInfo sample_ci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .extent = {256, 256, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            };
            VmaAllocationCreateInfo sample_ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            uint32_t mtype = 0;
            if (vmaFindMemoryTypeIndexForImageInfo(g_vk.vma, &sample_ci, &sample_ai, &mtype) == VK_SUCCESS) {
                while (min_blocks > 0) {
                    VmaPoolCreateInfo pci = {
                        .memoryTypeIndex = mtype,
                        .blockSize = (VkDeviceSize)block_mb << 20,
                        .minBlockCount = min_blocks,
                        .maxBlockCount = 0,
                    };
                    uint64_t pt0 = SDL_GetTicksNS();
                    if (vmaCreatePool(g_vk.vma, &pci, &g_vk.tex_pool) == VK_SUCCESS) {
                        g_vk.tex_pool_type = mtype;
                        LOG("[vk] vma tex pool: %uMB (%u x %uMB blocks, memType=%u, prewarm=%.1fms)\n",
                            min_blocks * block_mb, min_blocks, block_mb, mtype, (SDL_GetTicksNS() - pt0) / 1e6);
                        break;
                    }
                    LOG("[vk] vma tex pool creation failed (%uMB), stepping down\n", min_blocks * block_mb);
                    g_vk.tex_pool = VK_NULL_HANDLE;
                    min_blocks = (min_blocks * 3u) / 4u;
                }
            }
        }
    }

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    // pipeline cache: cache/vk_pipelines.bin (written by vk_pipeline_cache_save)
    size_t sz = 0;
    void *data = NULL;
    FILE *fp = fopen("cache/vk_pipelines.bin", "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(sz);
        if (fread(data, 1, sz, fp) != sz) sz = 0;
        fclose(fp);
    }
    if (sz && !engage_pipeline_cache_compatible(data, sz, &g_vk.props)) {
        LOG("[shader] incompatible or truncated Vulkan pipeline cache; rebuilding locally\n");
        sz = 0;
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        if (headless) {
            if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) { free(data); return false; }
        } else {
            VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
        }
    }
    free(data);
    if (!headless) {
        extern void vk_textures_init(void);
        vk_textures_init();
    }
    return true;
}

static void create_device(void) { create_device_ex(false); }

void vk_pipeline_cache_save(void) {
    static pthread_mutex_t pcache_save_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&pcache_save_lock);
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) == VK_SUCCESS && sz) {
        void *data = malloc(sz);
        if (data && vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
            mkdir("cache", 0755);
            FILE *f = fopen("cache/vk_pipelines.bin.tmp", "wb");
            if (f) {
                bool ok = fwrite(data, 1, sz, f) == sz;
                if (fclose(f) != 0) ok = false;
                if (ok) { remove("cache/vk_pipelines.bin"); rename("cache/vk_pipelines.bin.tmp", "cache/vk_pipelines.bin"); }
                else remove("cache/vk_pipelines.bin.tmp");
            }
        }
        free(data);
    }
    pthread_mutex_unlock(&pcache_save_lock);
}

// ================================================================== swapchain
static VkPresentModeKHR present_mode(void) {
    // MAILBOX by default: the game paces itself (vi.c's emulated 60 Hz vsync), and with FIFO every submission
    // queued behind the one waiting for a window image, so the game's fence waits followed the presentation engine:
    // a throttled / captured / busy compositor slowed the whole game (4-21 fps with the GPU mostly idle; mailbox:
    // 60). No tearing. LARECOMP_VK_PRESENT=fifo|immediate|mailbox to choose.
    const char *e = getenv("LARECOMP_VK_PRESENT");
    VkPresentModeKHR want = !e || !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) return want;
    return VK_PRESENT_MODE_FIFO_KHR;
}

static _Atomic int g_win_pixel_w = 0, g_win_pixel_h = 0;
#ifdef _WIN32
static _Atomic bool wsi_stalled, wsi_refresh;
#endif

static void update_window_pixel_size(void) {
    if (!window) return;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    atomic_store_explicit(&g_win_pixel_w, w, memory_order_relaxed);
    atomic_store_explicit(&g_win_pixel_h, h, memory_order_relaxed);
}

static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps));
    int w = atomic_load_explicit(&g_win_pixel_w, memory_order_relaxed);
    int h = atomic_load_explicit(&g_win_pixel_h, memory_order_relaxed);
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
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    uint32_t present_families[2] = {g_vk.qfam, g_vk.present_qfam};
    bool separate_family = g_vk.qfam != g_vk.present_qfam;
    VkSwapchainKHR old = g_vk.swapchain;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = separate_family ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = separate_family ? 2 : 0, .pQueueFamilyIndices = separate_family ? present_families : NULL,
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(), .clipped = VK_TRUE,
        .oldSwapchain = old};
    extern VkSwapchainCreateFlagsKHR vkpt_swapchain_flags(void);  // present_timing.c
    ci.flags = vkpt_swapchain_flags();
    LOG("[present-mode] requested API mode %d (mailbox=1 immediate=0 fifo=2)\n", ci.presentMode);
    VK_CHECK(vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &g_vk.swapchain));
    extern void vkpt_swapchain_created(VkSwapchainKHR);
    vkpt_swapchain_created(g_vk.swapchain);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    if (old) vkDestroySwapchainKHR(g_vk.dev, old, NULL);
    g_vk.sc_format = sf.format;
    g_vk.sc_extent = ext;
    g_vk.sc_count = 8;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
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

static bool exact_post_barrier_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_EXACT_POST_BARRIER");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static void image_barrier_exact(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
                                VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    if (!exact_post_barrier_on()) {
        image_barrier(cb, img, from, to);
        return;
    }
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = src_stage, .srcAccessMask = src_access,
                               .dstStageMask = dst_stage, .dstAccessMask = dst_access,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

typedef struct { uint32_t image; VkSemaphore acquired; uint64_t present_ns; bool ok; } Frame;
static Frame cur_frame;

// Acquire the next swapchain image without opening a render pass yet, so post-processing (SMAA / FSR 1)
// runs directly without an empty swapchain clear+store+load suspend/resume cycle.
static bool vk_frame_acquire(void) {
    cur_frame.ok = false;
    cur_frame.present_ns = 0;
    int w = atomic_load_explicit(&g_win_pixel_w, memory_order_relaxed);
    int h = atomic_load_explicit(&g_win_pixel_h, memory_order_relaxed);
    if (!w || !h) return false;  // minimised
#ifdef _WIN32
    if (atomic_exchange(&wsi_refresh, false) && atomic_exchange(&wsi_stalled, false))
        recreate_swapchain();
#endif
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height) recreate_swapchain();
    if (!g_vk.swapchain) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    vk_wait_seq(slot_seq[slot]);
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        if (!g_vk.swapchain) return false;
        r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    }
#ifdef _WIN32
    if (r == VK_NOT_READY || r == VK_TIMEOUT) {
        atomic_store(&wsi_stalled, true);
        return false;
    }
#endif
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("[vk] acquire failed: %d\n", r); return false; }
#ifdef _WIN32
    atomic_store(&wsi_stalled, false);
#endif
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    cur_frame.ok = true;
    return true;
}

static void vk_frame_start_render(const float clear[4]) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    image_barrier_exact(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
bool vk_frame_begin(const float clear[4]) {
    if (!vk_frame_acquire()) return false;
    vk_frame_start_render(clear);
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
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

VkExtent2D vk_frame_extent(void) { return g_vk.sc_extent; }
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
void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    vk_gpuprof_mark_end(cb);
    VkSpan shot = {0};
    if (shot_path) save_window_image(cb, &shot);
    image_barrier_exact(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_NONE, 0);
    uint32_t img = cur_frame.image;
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    uint64_t seq = vk_pending_seq();
    vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE);
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    extern void vkpt_present_chain(VkPresentInfoKHR *), vkpt_after_present(VkSwapchainKHR),
        vkpt_hold_before_present(VkSwapchainKHR);  // present_timing.c
    vkpt_hold_before_present(g_vk.swapchain);
    vkpt_present_chain(&pi);
    uint64_t present_start = SDL_GetTicksNS();
    VkResult r = vkQueuePresentKHR(g_vk.present_queue, &pi);
    cur_frame.present_ns = SDL_GetTicksNS() - present_start;
    vkpt_after_present(g_vk.swapchain);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) recreate_swapchain();
    cur_frame.ok = false;
    if (shot_path) {
        vk_wait_seq(seq);
        uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
        uint8_t *px = shot.ptr;
        bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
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

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern VkImageView vk_present_prepare(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh,
                                      float pv[8], bool *downsampled);
extern void vk_present_blit(VkCommandBuffer cb, TexBackend *b, VkImageView src, float vx, float vy, float vw, float vh,
                            float pv[8], bool downsampled);
void renderer_submit(void);
static void limit_target_area(OutScale *os);
void renderer_set_scale(float sx, float sy);
void renderer_set_ui_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

static uint64_t frames;
static _Atomic uint64_t total_frames, g_frame_counter;
uint64_t renderer_present_count(void) { return atomic_load_explicit(&total_frames, memory_order_relaxed); }
uint64_t vk_frame_counter(void) { return atomic_load_explicit(&g_frame_counter, memory_order_relaxed); }
// The render side's frame number (per-frame clears, texture checks) advances when the frame's present has EXECUTED, not when
// the guest queued it: with asynchronous presents the worker is still drawing that frame, and its target was cleared again
// halfway (black scene under the UI). ENGAGE_FRAME_AT_WORKER=0: advance when queued (old behaviour).
static bool frame_at_worker_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_FRAME_AT_WORKER"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on != 0;
}
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;

const float *vk_shot_crop(void) { return g_shot_crop; }

void backend_present(NvnTexture *t);
void backend_represent(void) {
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
}

void vk_backend_lock(void);
void vk_backend_unlock(void);

static void present_worker_impl(NvnTexture *t, const int wc[4], uint32_t tex_w, uint32_t tex_h,
                                uint64_t frame_idx, uint64_t guest_ns, bool open_menu_test,
                                const char *win_shot_path) {
    uint64_t worker_start = SDL_GetTicksNS();
    g_last_presented = t;
    TexBackend *b = vk_tex(t, true);
    b->presented = true;
    vk_end_pass();
    static const float black[4] = {0, 0, 0, 1};
    static int post_prepass = -1;
    if (post_prepass < 0) post_prepass = !getenv("ENGAGE_POST_PREPASS") || atoi(getenv("ENGAGE_POST_PREPASS")) != 0;
    uint64_t t0 = SDL_GetTicksNS();
    bool have = vk_frame_acquire();
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    if (have) {
        if (!post_prepass) vk_frame_start_render(black);
        double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
        extern void widescreen_frame_end(uint64_t frame);
        widescreen_frame_end(frame_idx);
        extern void widescreen_set_factor(float f);
        extern bool widescreen_allowed(void);
        // render scale + placement in the window: runtime/nvn/output_scale.c (Video tab "Internal resolution");
        // no GPU timer here (-1): dynamic resolution goes by the frame time
        OutScale os;
        output_scale(dw, dh, widescreen_allowed(), SDL_GetTicksNS() / 1e9, -1, &os);
        limit_target_area(&os);
        double sx = os.sx, sy = os.sy, vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh, shape = os.shape;
        // interiors / dungeons: their 16:9 centre, or the part inside a room wider than one screen
        extern void widescreen_present_crop(uint64_t, double, float *, double *, double *, double *, double *);
        float crop[4];  // uv origin and size
        widescreen_present_crop(frame_idx, shape, crop, &vx, &vy, &vw, &vh);
        // NVN's window crop selects the valid subrectangle of a larger display texture.
        // Compose it with the existing widescreen crop; placement in the host window stays unchanged.
        if (wc[0] >= 0 && wc[1] >= 0 && wc[2] > 0 && wc[3] > 0 && tex_w > 0 && tex_h > 0 &&
            (uint64_t)wc[0] + (uint64_t)wc[2] <= tex_w &&
            (uint64_t)wc[1] + (uint64_t)wc[3] <= tex_h) {
            float cx = (float)wc[0] / tex_w, cy = (float)wc[1] / tex_h;
            float cw = (float)wc[2] / tex_w, ch = (float)wc[3] / tex_h;
            crop[0] = cx + crop[0] * cw; crop[1] = cy + crop[1] * ch;
            crop[2] *= cw; crop[3] *= ch;
            static int last_crop[4] = {-1, -1, -1, -1};
            if (memcmp(last_crop, wc, sizeof last_crop)) {
                LOG("[present-crop] %d,%d %dx%d of %ux%u -> viewport %.0f,%.0f %.0fx%.0f\n",
                    wc[0], wc[1], wc[2], wc[3], tex_w, tex_h, vx, vy, vw, vh);
                memcpy(last_crop, wc, sizeof last_crop);
            }
        }
        widescreen_set_factor((float)shape);
        renderer_set_scale((float)sx, (float)sy);
        renderer_set_ui_scale((float)os.ui_sx, (float)os.ui_sy);
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        memcpy(g_shot_crop, crop, sizeof crop);
        bool downsampled = false;
        VkImageView src = vk_present_prepare(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, pv, &downsampled);
        if (post_prepass) vk_frame_start_render(black);
        vk_present_blit(cb, b, src, (float)vx, (float)vy, (float)vw, (float)vh, pv, downsampled);
        if (open_menu_test) { extern void menu_test_open(void); menu_test_open(); }
        menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
        vk_frame_end(win_shot_path);
    } else {
        extern void renderer_submit_now(void);
        renderer_submit_now();
    }
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    uint64_t present_total_ns = SDL_GetTicksNS() - t0;
    vk_prof_frame(frame_idx, present_total_ns);
    frames++;
    {
        static uint64_t ft_prev_ns;
        uint64_t ft_now = SDL_GetTicksNS();
        uint64_t ft_dt = ft_prev_ns ? ft_now - ft_prev_ns : 0;
        ft_prev_ns = ft_now;
        vk_frametime_note_present(frame_idx + 1, ft_dt, present_total_ns, nd, cur_frame.present_ns,
                                  guest_ns, worker_start - guest_ns);
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("LARECOMP_FPS_INTERVAL") ? atof(getenv("LARECOMP_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        extern const char *game_level_name(void);
        if (last_fps_time > 0)
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms level %s (%s)\n", now, (unsigned long long)(frame_idx + 1),
                frames / (now - last_fps_time), max_gap * 1000.0, game_level_name(), renderer_stats());
        max_gap = 0;
        frames = 0;
        last_fps_time = now;
    }
}

void vk_present_worker_exec(NvnTexture *t, const int crop[4], uint32_t tex_w, uint32_t tex_h,
                            uint64_t frame_idx, uint64_t guest_ns, bool open_menu_test) {
    present_worker_impl(t, crop, tex_w, tex_h, frame_idx, guest_ns, open_menu_test, NULL);
    if (frame_at_worker_on()) atomic_store_explicit(&g_frame_counter, frame_idx + 1, memory_order_release);
}

void backend_present(NvnTexture *t) {  // guest thread (or main thread during represent)
    extern void vk_async_drain(void);
    uint64_t guest_ns = SDL_GetTicksNS();
    uint64_t frame_idx = atomic_load_explicit(&total_frames, memory_order_relaxed);
    uint64_t next_frame = frame_idx + 1;
    static long menu_at = -1;
    if (menu_at < 0) menu_at = getenv("LARECOMP_MENU_AT") ? atol(getenv("LARECOMP_MENU_AT")) : 0;
    bool open_menu_test = menu_at && (long)next_frame == menu_at;
#ifdef _WIN32
    // Keep the recorded menu navigation at its original cadence before a test duel.
    static long test_fps_frame = -1;
    if (test_fps_frame < 0) {
        const char *value = getenv("ENGAGE_TEST_FPS_120_AT");
        test_fps_frame = value ? atol(value) : 0;
    }
    if (test_fps_frame > 0 && next_frame == (uint64_t)test_fps_frame)
        engage_timing_set_fps(120);
#endif
    static long win_shot = -1;
    if (win_shot < 0) win_shot = getenv("LARECOMP_WINDOW_SHOT") ? atol(getenv("LARECOMP_WINDOW_SHOT")) : 0;
    bool shot = win_shot && (long)next_frame == win_shot;
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    extern bool g_debug_frame;
    extern volatile int g_debug_frame_request;
    const char *debug_request = getenv("ENGAGE_TEST_DEBUG_FRAME");
    bool need_debug_file = false;
    if (debug_request) {
        FILE *request = fopen(debug_request, "rb");
        if (request) { fclose(request); remove(debug_request); g_debug_frame_request = 1; need_debug_file = true; }
    }
    const char *capture = getenv("ENGAGE_TEST_CAPTURE");
    bool need_capture = false;
    if (capture) {
        FILE *request = fopen(capture, "rb");
        if (request) { fclose(request); remove(capture); need_capture = true; }
    }
    bool need_shot_every = shot_every && next_frame % (uint64_t)shot_every == 0 && (long)next_frame >= shot_from;
    static const char *shot_at_next;
    static int shot_at_init;
    if (!shot_at_init) { shot_at_init = 1; shot_at_next = getenv("LARECOMP_SHOT_AT"); if (shot_at_next) mkdir("build/frames", 0755); }
    bool need_shot_at = false;
    while (shot_at_next && *shot_at_next) {
        char *endp = NULL;
        long at = strtol(shot_at_next, &endp, 10);
        if ((long)next_frame < at) break;
        if ((long)next_frame == at) need_shot_at = true;
        shot_at_next = (*endp == ',') ? endp + 1 : endp;
        if (!need_shot_at) continue;
        break;
    }
    extern bool g_gpuprof_frame;
    bool need_gpuprof = g_gpuprof_frame || (getenv("LARECOMP_GPUPROF_AT") != NULL);
    bool need_debug = need_debug_file || g_debug_frame_request ||
                      (debug_at && next_frame >= (uint64_t)debug_at && next_frame < (uint64_t)debug_at + (uint64_t)debug_n);

    bool queued = false;
    bool need_sync = shot || need_capture || need_shot_every || need_shot_at || need_debug || need_gpuprof || open_menu_test;
    if (!need_sync) queued = vk_async_enqueue_present(t, t->window_crop, t->width, t->height,
                                                       frame_idx, guest_ns, open_menu_test);
    if (!queued) {
        vk_async_drain();
        vk_backend_lock();
        present_worker_impl(t, t->window_crop, t->width, t->height, frame_idx, guest_ns, open_menu_test,
                            shot ? "build/window.png" : NULL);
        TexBackend *b = vk_tex(t, true);
        if (shot && getenv("LARECOMP_EXIT_AFTER_SHOT")) { vk_frametime_flush(); fflush(stderr); _exit(0); }
        if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)next_frame + 1; }
        g_debug_frame = debug_at && next_frame >= (uint64_t)debug_at && next_frame < (uint64_t)debug_at + (uint64_t)debug_n;
        {
            extern void vk_gpuprof_report(void);
            if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
            const char *e = getenv("LARECOMP_GPUPROF_AT");
            for (const char *p = e; p && *p;) {
                long at = strtol(p, (char **)&p, 10);
                if (at == (long)next_frame) { g_gpuprof_frame = true; break; }
                if (*p == ',') p++; else break;
            }
        }
        if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)next_frame);
        if (need_capture) renderer_save_texture_tex(b, "build/test-capture.png");
        if (need_shot_at) {
            char path[256];
            snprintf(path, sizeof path, "build/frames/frame_%05llu.png", (unsigned long long)next_frame);
            renderer_save_texture_tex(b, path);
        }
        if (need_shot_every) {
            char path[256];
            if (shot_from) mkdir("build/frames", 0755);
            snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                     (unsigned long long)next_frame);
            renderer_save_texture_tex(b, path);
            if (getenv("LARECOMP_EXIT_AFTER_SHOT") && !shot_from) { vk_frametime_flush(); fflush(stderr); _exit(0); }
        }
        vk_backend_unlock();
        {
            int rk = menu_take_pending_reboot();
            if (rk) rt_request_reboot(rk);
        }
    }

    atomic_store_explicit(&total_frames, next_frame, memory_order_release);
    if (!queued || !frame_at_worker_on()) atomic_store_explicit(&g_frame_counter, next_frame, memory_order_release);
    extern void vk_pace_frame(uint64_t frame);
    vk_pace_frame(next_frame);
    extern void input_frame(uint64_t frame);
    input_frame(next_frame);
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("LARECOMP_SLOW_FRAME_MS") ? atol(getenv("LARECOMP_SLOW_FRAME_MS")) : 0;
    static long slow_until = -1;
    if (slow_until < 0) slow_until = getenv("LARECOMP_SLOW_FRAME_UNTIL") ? atol(getenv("LARECOMP_SLOW_FRAME_UNTIL")) : 0;
    if (slow_ms > 0 && next_frame > 2600 && (!slow_until || (long)next_frame < slow_until)) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(next_frame);
    extern void cheatvm_frame(void);
    cheatvm_frame();
    extern void reboot_test_frame(uint64_t frame);
    reboot_test_frame(next_frame);
    extern void vk_level_change_check(void);
    vk_level_change_check();
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
static void quick_exit_handler(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (g_vk.dev) {
        extern void vk_async_drain(void);
        extern bool vk_backend_stop(uint64_t timeout_ms);
        vk_async_drain();
        if (vk_backend_stop(2000)) {
            if (trace) LOG("[vk] exit: waiting for the GPU\n");
            vkDeviceWaitIdle(g_vk.dev);
            if (trace) LOG("[vk] exit: saving the pipeline cache\n");
            vk_pipeline_cache_save();
        } else if (trace) {
            LOG("[vk] exit: backend busy, skipping GPU wait and pipeline cache save\n");
        }
    }
    vk_frametime_flush();
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

void vk_shutdown_headless(void) {
    extern void vk_astc_gpu_reset(void);
    vk_astc_gpu_reset();
    if (g_vk.dev) {
        vkDeviceWaitIdle(g_vk.dev);
        if (g_vk.pool) vkDestroyCommandPool(g_vk.dev, g_vk.pool, NULL);
        if (g_vk.timeline) vkDestroySemaphore(g_vk.dev, g_vk.timeline, NULL);
        if (g_vk.pcache) vkDestroyPipelineCache(g_vk.dev, g_vk.pcache, NULL);
        if (g_vk.tex_pool) vmaDestroyPool(g_vk.vma, g_vk.tex_pool);
        if (g_vk.vma) vmaDestroyAllocator(g_vk.vma);
        vkDestroyDevice(g_vk.dev, NULL);
    }
    if (messenger && g_vk.inst) {
        PFN_vkDestroyDebugUtilsMessengerEXT f =
            (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkDestroyDebugUtilsMessengerEXT");
        if (f) f(g_vk.inst, messenger, NULL);
        messenger = VK_NULL_HANDLE;
    }
    if (g_vk.inst) vkDestroyInstance(g_vk.inst, NULL);
    memset(&g_vk, 0, sizeof g_vk);
}

bool vk_init_headless(void) {
    if (g_vk.dev) return true;
    settings_load();
    if (!create_instance_ex(true) || !pick_device_ex(true) || !create_device_ex(true)) {
        vk_shutdown_headless();
        return false;
    }
    vk_exec_init();
    vk_shaders_init();
    return true;
}

void ui_window_init(void) {
    if (window) return;
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    int win_w = 1280, win_h = 720;
    if (getenv("LARECOMP_WINDOW")) sscanf(getenv("LARECOMP_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("LARECOMP_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs (user input ignored: runtime/hle/input.c input_user_blocked) open without taking the
        // keyboard focus from whatever the player is doing
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_DOORJUMP_TEST") || getenv("LARECOMP_PLACE") ||
                                            getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow(RT_APP_NAME, win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
    if (g_settings.fullscreen && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) SDL_SetWindowFullscreen(window, true);
    create_instance();
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    pick_device();
    create_device();
    update_window_pixel_size();
    create_swapchain();
    vk_exec_init();
    vk_shaders_init();
}

SDL_Window *ui_window(void) { return window; }

// A scale transition can keep both generations of render targets alive.
static double max_scale_area;
static void limit_target_area(OutScale *os) {
    double area = os->sx * os->sy;
    if (max_scale_area && area > max_scale_area) {
        double factor = sqrt(max_scale_area / area);
        os->sx *= factor;
        os->sy *= factor;
        os->ui_sx = os->sx;
        os->ui_sy = os->sy;
    }
}

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    if (g_vk.sc_extent.width && g_vk.sc_extent.height) {
        extern bool widescreen_allowed(void);
#ifdef _WIN32
        if (vk_memory_guard()) {
            VkPhysicalDeviceMemoryProperties props;
            vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &props);
            VkDeviceSize largest = 0;
            for (uint32_t i = 0; i < props.memoryHeapCount; ++i)
                if ((props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
                    props.memoryHeaps[i].size > largest) largest = props.memoryHeaps[i].size;
            // Conservative pixel budgets for shared UI, depth, SMAA and color targets.
            unsigned mib = (unsigned)(largest >> 20);
            max_scale_area = mib < 6000 ? 1 : mib < 11000 ? 4 : mib < 20000 ? 9 : 16;
            LOG("[vk] %u MiB local heap, render pixel budget %.0fx 1080p\n", mib, max_scale_area);
        }
#endif
        OutScale init_os;
        output_scale(g_vk.sc_extent.width, g_vk.sc_extent.height, widescreen_allowed(), 0, -1, &init_os);
        limit_target_area(&init_os);
        renderer_set_scale((float)init_os.sx, (float)init_os.sy);
        renderer_set_ui_scale((float)init_os.ui_sx, (float)init_os.ui_sy);
    }
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    uint64_t t0 = SDL_GetTicksNS();
    extern void vk_async_drain(void);
    vk_async_drain();
    uint64_t t1 = SDL_GetTicksNS();
    if (!g_vk.dev) return;
    vk_backend_lock();
    vkDeviceWaitIdle(g_vk.dev);
    uint64_t t2 = SDL_GetTicksNS();
    cur_frame.ok = false;
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    // Reset recording command buffers, alias pools, and snapshot views BEFORE destroying textures and
    // collecting all deferred Vulkan images/views, so no zombie Boot-1 draw can ever be submitted.
    vk_exec_reset();
    uint64_t t3 = SDL_GetTicksNS();
    vk_textures_reset();
    uint64_t t4 = SDL_GetTicksNS();
    g_last_presented = NULL;
    vk_backend_unlock();
    LOG("[reboot] backend_reset: %llums (drain %llums, idle %llums, exec %llums, tex %llums)\n",
        (unsigned long long)((t4 - t0) / 1000000), (unsigned long long)((t1 - t0) / 1000000),
        (unsigned long long)((t2 - t1) / 1000000), (unsigned long long)((t3 - t2) / 1000000),
        (unsigned long long)((t4 - t3) / 1000000));
}
void backend_guest_memory_reset(void) { vk_guest_heap_prepare(); }
void backend_guest_memory_release(void) { vk_guest_heap_release(); }
void backend_clear_window(void) {
    extern void vk_async_drain(void);
    vk_async_drain();
    vk_backend_lock();
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
    vk_backend_unlock();
}

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();  // (runtime/main.c tears the game down)
        SDL_Event e;
        while (SDL_WaitEventTimeout(&e, 16)) {
#ifdef _WIN32
            if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED || e.type == SDL_EVENT_WINDOW_RESTORED)
                atomic_store(&wsi_refresh, true);
#endif
            if (e.type == SDL_EVENT_WINDOW_RESIZED || e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                e.type == SDL_EVENT_WINDOW_MINIMIZED || e.type == SDL_EVENT_WINDOW_RESTORED ||
                e.type == SDL_EVENT_WINDOW_EXPOSED)
                update_window_pixel_size();
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                if (window) {
                    SDL_HideWindow(window);
                    SDL_PumpEvents();
                }
                extern void audio_mute_for_exit(void);
                audio_mute_for_exit();
                // Serialize the exit handler's device wait with rendering and presentation
                // so the hidden window stops submitting frames before cloud upload finishes.
                vk_backend_lock();
                cloud_save_shutdown();
                exit(0);
            }
            extern bool input_user_blocked(const SDL_Event *e);
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing (as metal.m)
            extern void input_mouse_sync(SDL_Window *w);
            input_mouse_sync(window);  // (the menu opening takes the cursor back before it sees the event)
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        }
        { extern void input_mouse_sync(SDL_Window *w); input_mouse_sync(window); }
        menu_apply_window_requests(window);
        update_window_pixel_size();
    }
}
