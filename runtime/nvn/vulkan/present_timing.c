// Display-locked presentation (VK_EXT_present_timing).
//
// The game paces itself on its own clock (engage_timing.c: 30 fps = a 33.3 ms sleep deadline; vi.c: the emulated
// 60 Hz vsync) and the window image is handed over in MAILBOX mode: the compositor shows it at the first refresh after
// the GPU finished it. How long that takes after the deadline varies frame to frame (command translation, GPU time:
// more while the camera turns), so a frame that becomes ready close to a refresh lands on one side of it or the
// other: at 30 fps on a 60 Hz panel some frames stay up 1 refresh and others 3 instead of 2. The game's present
// rhythm stays perfect (a flat frame-time graph) while the motion on screen judders.
//
// Measured on a Steam Deck LCD at 30 fps (2026-12-02): 15-19 % of the frames stayed up 1 or 3 refreshes on the desktop
// (KWin), 1-2 % in a nested gamescope, while the game's own frame time was 33.33 +- 0.47 ms.
//
// VK_EXT_present_timing reports when each frame was actually shown (the refresh grid: its phase and period) and,
// where the compositor can, takes a target time. Neither KWin nor gamescope take targets (2026-12), so in the 30 fps
// mode the present itself is held: a frame ready early waits until just after the refresh before its turn
// (HOLD_AFTER_NS), so it is shown exactly `cycles` refreshes after the previous one (2 at 60 Hz, 3 at 90 Hz); a late
// frame is presented at once. The hold is on the thread that presents, and the game already waits for the previous
// present before handing over the next frame, so the game's rhythm locks onto the display's (no drift), and the 30
// fps deadline runs at exactly `cycles` refresh durations (vkpt_frame_period_ns). Where a compositor takes targets,
// each present carries one instead: (cycles - 0.5) refreshes after the previous frame's actual display.
// The 60 fps mode is left alone (a frame can't be shown less than a refresh: holding would only cost time), and so
// are refresh rates that don't divide 30 fps evenly.
//
// ENGAGE_PRESENT_TIMING: 0 = off (as before: no extension enabled), 1 = measure only (the stats line below),
// 2 (default) = display-locked. ENGAGE_PRESENT_TIMING_LOG=1 logs each frame's display interval and each hold.
// The stats line, once per second when measuring (once a minute when locked): "[present-timing] 60 frames shown 1/2/3/4+ refreshes: a/b/c/d, uneven e"
// (uneven = frames not shown the expected number of refreshes for the frame rate).
#include <SDL3/SDL.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "present_hold.h"
#include "vk.h"

extern int engage_timing_fps(void);  // engage_timing.c: 30 or 60

static int mode = -1;  // ENGAGE_PRESENT_TIMING (default 2)
static bool dev_on;    // the device extensions are enabled
static bool sc_on;     // the swapchain was created with timing (surface supports it)
static bool relative_ok;
static VkPresentStageFlagsEXT feedback_stage;  // the stage whose time we read back
static uint64_t refresh_ns, time_domain_id, present_id;
static PFN_vkSetSwapchainPresentTimingQueueSizeEXT set_queue_size;
static PFN_vkGetSwapchainTimingPropertiesEXT get_timing_props;
static PFN_vkGetSwapchainTimeDomainPropertiesEXT get_time_domains;
static PFN_vkGetPastPresentationTimingEXT get_past;
static PFN_vkGetCalibratedTimestampsKHR get_calibrated;
static int64_t to_mono;         // CLOCK_MONOTONIC - the feedback's time domain (ns)
static bool calibrated;
static uint64_t calibrated_at;  // (present id: recalibrated now and then)
static uint64_t last_disp_id, last_disp_mono;  // the latest frame whose display time came back
#define HOLD_AFTER_NS 1500000ull  // a held frame is presented this long after the refresh before its turn

static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int pt_mode(void) {
    if (mode < 0) {
        const char *e = getenv("ENGAGE_PRESENT_TIMING");
        mode = e ? atoi(e) : 2;
        if (mode < 0 || mode > 2) mode = 0;
    }
    return mode;
}

static bool has(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Instance: surface capabilities 2 (to ask the surface about present timing).
void vkpt_instance_exts(const char **ext, uint32_t *n, uint32_t cap) {
    if (!pt_mode() || *n >= cap) return;
    uint32_t ne = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    vkEnumerateInstanceExtensionProperties(NULL, &ne, ep);
    if (has(ep, ne, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
        bool dup = false;
        for (uint32_t i = 0; i < *n; i++) dup |= !strcmp(ext[i], VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        if (!dup) ext[(*n)++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
    }
    free(ep);
}

// Device: present id 2 + present timing (+ calibrated timestamps: its time domains). Features chained onto *chain.
static VkPhysicalDevicePresentId2FeaturesKHR f_id2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
static VkPhysicalDevicePresentTimingFeaturesEXT f_pt = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT};
void vkpt_device_exts(VkPhysicalDevice phys, const VkExtensionProperties *ep, uint32_t ne, const char **ext, uint32_t *n,
                      uint32_t cap, void **chain) {
    if (!pt_mode()) return;
    if (!has(ep, ne, VK_EXT_PRESENT_TIMING_EXTENSION_NAME) || !has(ep, ne, VK_KHR_PRESENT_ID_2_EXTENSION_NAME) ||
        *n + 3 > cap) {
        LOG("[present-timing] the driver has no VK_EXT_present_timing / VK_KHR_present_id2: off\n");
        return;
    }
    VkPhysicalDevicePresentId2FeaturesKHR q_id2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
    VkPhysicalDevicePresentTimingFeaturesEXT q_pt = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT,
                                                     .pNext = &q_id2};
    VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q_pt};
    vkGetPhysicalDeviceFeatures2(phys, &q);
    LOG("[present-timing] device: presentTiming %d absolute %d relative %d, presentId2 %d\n", q_pt.presentTiming,
        q_pt.presentAtAbsoluteTime, q_pt.presentAtRelativeTime, q_id2.presentId2);
    if (!q_pt.presentTiming || !q_id2.presentId2) return;
    ext[(*n)++] = VK_KHR_PRESENT_ID_2_EXTENSION_NAME;
    ext[(*n)++] = VK_EXT_PRESENT_TIMING_EXTENSION_NAME;
    if (has(ep, ne, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) ext[(*n)++] = VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
    f_id2.presentId2 = VK_TRUE;
    f_pt.presentTiming = VK_TRUE;
    f_pt.presentAtRelativeTime = q_pt.presentAtRelativeTime;
    f_pt.presentAtAbsoluteTime = q_pt.presentAtAbsoluteTime;
    f_pt.pNext = &f_id2;
    f_id2.pNext = *chain;
    *chain = &f_pt;
    dev_on = true;
}

void vkpt_device_created(VkDevice dev) {
    if (!dev_on) return;
    set_queue_size = (PFN_vkSetSwapchainPresentTimingQueueSizeEXT)vkGetDeviceProcAddr(dev, "vkSetSwapchainPresentTimingQueueSizeEXT");
    get_timing_props = (PFN_vkGetSwapchainTimingPropertiesEXT)vkGetDeviceProcAddr(dev, "vkGetSwapchainTimingPropertiesEXT");
    get_time_domains = (PFN_vkGetSwapchainTimeDomainPropertiesEXT)vkGetDeviceProcAddr(dev, "vkGetSwapchainTimeDomainPropertiesEXT");
    get_past = (PFN_vkGetPastPresentationTimingEXT)vkGetDeviceProcAddr(dev, "vkGetPastPresentationTimingEXT");
    get_calibrated = (PFN_vkGetCalibratedTimestampsKHR)vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR");
    if (!set_queue_size || !get_timing_props || !get_time_domains || !get_past) {
        LOG("[present-timing] entry points missing: off\n");
        dev_on = false;
    }
}

// Before vkCreateSwapchainKHR: the swapchain flags to add (0 = none: the surface can't, or off).
VkSwapchainCreateFlagsKHR vkpt_swapchain_flags(void) {
    sc_on = false;
    if (!dev_on) return 0;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR caps2 =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)vkGetInstanceProcAddr(g_vk.inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    if (!caps2) { LOG("[present-timing] no surface capabilities 2: off\n"); return 0; }
    VkPresentTimingSurfaceCapabilitiesEXT pt = {.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT};
    VkSurfaceCapabilitiesPresentId2KHR id2 = {.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR, .pNext = &pt};
    VkSurfaceCapabilities2KHR c = {.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, .pNext = &id2};
    VkPhysicalDeviceSurfaceInfo2KHR si = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, .surface = g_vk.surface};
    VkResult r = caps2(g_vk.phys, &si, &c);
    static int logged;
    if (!logged++)
        LOG("[present-timing] surface (%s): result %d, timing %d absolute %d relative %d, stages %#x, presentId2 %d\n",
            SDL_GetCurrentVideoDriver(), r, pt.presentTimingSupported, pt.presentAtAbsoluteTimeSupported,
            pt.presentAtRelativeTimeSupported, pt.presentStageQueries, id2.presentId2Supported);
    if (r != VK_SUCCESS || !pt.presentTimingSupported || !id2.presentId2Supported) return 0;
    relative_ok = pt.presentAtRelativeTimeSupported && f_pt.presentAtRelativeTime;
    feedback_stage = pt.presentStageQueries & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT ? VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT
                   : pt.presentStageQueries & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT ? VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT
                   : pt.presentStageQueries & VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT ? VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT : 0;
    sc_on = true;
    return VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT | VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
}

static VkTimeDomainKHR time_domain;

// The feedback's clock against CLOCK_MONOTONIC (the clock the hold sleeps on).
static void calibrate(VkSwapchainKHR sc) {
    calibrated_at = present_id;
    if (time_domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) { to_mono = 0, calibrated = true; return; }
    if (!get_calibrated) return;
    VkSwapchainCalibratedTimestampInfoEXT sci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT,
                                                 .swapchain = sc, .presentStage = feedback_stage,
                                                 .timeDomainId = time_domain_id};
    VkCalibratedTimestampInfoKHR ti[2] = {
        {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .pNext = &sci, .timeDomain = time_domain},
        {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR}};
    uint64_t ts[2] = {0}, dev = 0;
    VkResult r = get_calibrated(g_vk.dev, 2, ti, ts, &dev);
    int64_t off = (int64_t)ts[1] - (int64_t)ts[0];
    static int logged;
    if (r == VK_SUCCESS) {
        if (!calibrated || !logged++ || llabs(off - to_mono) > 1000000)
            LOG("[present-timing] clock: monotonic - feedback = %lld ns (deviation %llu ns)\n", (long long)off,
                (unsigned long long)dev);
        to_mono = off, calibrated = true;
    } else if (!logged++) LOG("[present-timing] clock calibration failed (%d): no hold\n", r);
}

static void refresh_props(VkSwapchainKHR sc) {
    VkSwapchainTimingPropertiesEXT tp = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT};
    uint64_t counter = 0;
    VkResult r = get_timing_props(g_vk.dev, sc, &tp, &counter);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
        if (tp.refreshDuration != refresh_ns)
            LOG("[present-timing] refresh %.3f ms (interval %.3f ms)\n", tp.refreshDuration / 1e6, tp.refreshInterval / 1e6);
        refresh_ns = tp.refreshDuration;
    }
}

void vkpt_swapchain_created(VkSwapchainKHR sc) {
    present_id = 0;
    if (!sc_on) return;
    VkResult r = set_queue_size(g_vk.dev, sc, 16);
    uint64_t counter = 0;
    VkTimeDomainKHR dom[8];
    uint64_t ids[8];
    VkSwapchainTimeDomainPropertiesEXT td = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT,
                                             .timeDomainCount = 8, .pTimeDomains = dom, .pTimeDomainIds = ids};
    VkResult r2 = get_time_domains(g_vk.dev, sc, &td, &counter);
    time_domain_id = td.timeDomainCount ? ids[0] : 0;
    time_domain = td.timeDomainCount ? dom[0] : VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
    for (uint32_t i = 0; i < td.timeDomainCount && i < 8; i++)  // CLOCK_MONOTONIC if offered: no calibration needed
        if (dom[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) time_domain_id = ids[i], time_domain = dom[i];
    last_disp_id = last_disp_mono = 0;
    calibrated = false;
    calibrated_at = 0;
    refresh_props(sc);
    LOG("[present-timing] swapchain: queue size %d, %u time domains (%d, first %d), relative %d, feedback stage %#x, mode %d\n",
        r, td.timeDomainCount, r2, td.timeDomainCount ? dom[0] : -1, relative_ok, feedback_stage, pt_mode());
}

// Refreshes per frame when display-locked: the 30 fps mode on a display whose refresh divides it (60, 90, 120 Hz:
// 2, 3, 4); 0 otherwise (60 fps, 40/45/50 Hz ...: holding would lower the frame rate, not even it out).
static int expected_cycles(void) {
    if (!refresh_ns || engage_timing_fps() != 30) return 0;
    double k = 1e9 / 30.0 / (double)refresh_ns;
    int c = (int)(k + 0.5);
    return c >= 2 && k - c < 0.05 && c - k < 0.05 ? c : 0;
}

static bool locked(void) {  // display-locked presentation is on for this swapchain and frame rate
    return sc_on && pt_mode() >= 2 && (relative_ok || (feedback_stage && calibrated)) && expected_cycles() >= 2;
}

// The 30 fps deadline period that matches the display (0: the nominal one).
uint64_t vkpt_frame_period_ns(void) {
    return locked() ? (uint64_t)expected_cycles() * refresh_ns : 0;
}

// Chains the present id and the timing request onto a present (static storage: presents are serialized).
static VkPresentId2KHR pid;
static VkPresentTimingInfoEXT pti;
static VkPresentTimingsInfoEXT ptis;
static uint64_t pid_value;
void vkpt_present_chain(VkPresentInfoKHR *pi) {
    if (!sc_on) return;
    pid_value = ++present_id;
    pid = (VkPresentId2KHR){.sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, .swapchainCount = 1, .pPresentIds = &pid_value};
    pti = (VkPresentTimingInfoEXT){.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT, .timeDomainId = time_domain_id,
                                   .presentStageQueries = feedback_stage};
    int c = expected_cycles();
    if (locked() && relative_ok && present_id > 1) {
        pti.flags = VK_PRESENT_TIMING_INFO_PRESENT_AT_RELATIVE_TIME_BIT_EXT;
        pti.targetTime = (uint64_t)((c - 0.5) * (double)refresh_ns);
        pti.targetTimeDomainPresentStage = feedback_stage ? feedback_stage : VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
    }
    ptis = (VkPresentTimingsInfoEXT){.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT, .swapchainCount = 1,
                                     .pTimingInfos = &pti, .pNext = pi->pNext};
    pid.pNext = &ptis;
    pi->pNext = &pid;
}

// Read back the display times of earlier frames: the hold's reference, and how many refreshes each stayed up.
static uint64_t last_shown, hist[5], window_t0;
static void poll_feedback(VkSwapchainKHR sc) {
    VkPresentStageTimeEXT st[16][4];
    VkPastPresentationTimingEXT past[16];
    for (int i = 0; i < 16; i++)
        past[i] = (VkPastPresentationTimingEXT){.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT,
                                                .presentStageCount = 4, .pPresentStages = st[i]};
    VkPastPresentationTimingPropertiesEXT props = {.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT,
                                                   .presentationTimingCount = 16, .pPresentationTimings = past};
    VkPastPresentationTimingInfoEXT info = {.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT, .swapchain = sc};
    VkResult r = get_past(g_vk.dev, &info, &props);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return;
    static int log = -1;
    if (log < 0) log = getenv("ENGAGE_PRESENT_TIMING_LOG") != NULL;
    int want = expected_cycles();
    for (uint32_t i = 0; i < props.presentationTimingCount; i++) {
        if (!past[i].reportComplete) continue;
        uint64_t t = 0;
        for (uint32_t k = 0; k < past[i].presentStageCount; k++)
            if (past[i].pPresentStages[k].stage == feedback_stage) t = past[i].pPresentStages[k].time;
        if (!t) continue;
        if (calibrated && past[i].presentId > last_disp_id)
            last_disp_id = past[i].presentId, last_disp_mono = (uint64_t)((int64_t)t + to_mono);
        if (last_shown && t > last_shown && refresh_ns) {
            double d = (double)(t - last_shown) / (double)refresh_ns;
            int cyc = (int)(d + 0.5);
            if (d < 20) hist[cyc < 1 ? 1 : cyc > 4 ? 4 : cyc]++;
            if (log) LOG("[present-timing] frame %llu shown %.2f ms after the last (%d refreshes)\n",
                         (unsigned long long)past[i].presentId, (t - last_shown) / 1e6, cyc);
            (void)want;
        }
        last_shown = t;
    }
    uint64_t now = SDL_GetTicksNS();
    if (!window_t0) window_t0 = now;
    // (once a second when measuring or logging, once a minute otherwise)
    if (now - window_t0 >= (pt_mode() == 1 || log ? 1000000000ull : 60000000000ull)) {
        uint64_t n = hist[1] + hist[2] + hist[3] + hist[4];
        uint64_t uneven = want ? n - hist[want > 4 ? 4 : want] : 0;
        if (n) LOG("[present-timing] %llu frames shown 1/2/3/4+ refreshes: %llu/%llu/%llu/%llu, uneven %llu (want %d, %s)\n",
                   (unsigned long long)n, (unsigned long long)hist[1], (unsigned long long)hist[2],
                   (unsigned long long)hist[3], (unsigned long long)hist[4], (unsigned long long)uneven, want,
                   !locked() ? "measure" : relative_ok ? "targets" : "hold");
        memset(hist, 0, sizeof hist);
        window_t0 = now;
    }
}

void vkpt_after_present(VkSwapchainKHR sc) {
    if (!sc_on || !feedback_stage) return;
    if ((present_id & 127) == 0) refresh_props(sc);
    // Only the software hold compares display timestamps with the host clock.
    // Relative targets and interval telemetry use a single clock domain.
    static int legacy = -1;
    if (legacy < 0) {
        const char *e = getenv("ENGAGE_PRESENT_SKIP_UNUSED_CALIBRATION");
        legacy = e && !strcmp(e, "0");
    }
    bool needs_clock = legacy || (pt_mode() >= 2 && !relative_ok && expected_cycles() >= 2);
    if (!needs_clock) {
        calibrated = false;
        calibrated_at = last_disp_id = last_disp_mono = 0;
    } else if (!calibrated_at || present_id - calibrated_at >= 300) {
        calibrate(sc);
    }
    poll_feedback(sc);
}

// Before the present (after the frame's submission): hold a frame that is ready early until just after the refresh
// before its turn. Its turn: `cycles` refreshes per frame after the latest frame whose display time is known. The hold
// is decided before the previous frame is on screen; when it ends, that frame's display time has usually come back:
// if it was shown later than assumed (it missed its refresh), the turn moves with it - without that recheck the next
// frame followed a late one by a single refresh.
void vkpt_hold_before_present(VkSwapchainKHR sc) {
    if (!locked() || relative_ok) return;
    static int log = -1;
    if (log < 0) log = getenv("ENGAGE_PRESENT_TIMING_LOG") != NULL;
    uint64_t next = present_id + 1, c = (uint64_t)expected_cycles();
    for (int pass = 0; pass < 3; pass++) {
        poll_feedback(sc);
        uint64_t seen = last_disp_id, until = 0, now = mono_ns();
        int h = present_hold(last_disp_mono, last_disp_id, next, c, refresh_ns, HOLD_AFTER_NS, now, &until);
        if (h != PRESENT_HOLD) {
            if (log) LOG("[present-timing] frame %llu: %s%s\n", (unsigned long long)next,
                         h == PRESENT_LATE ? "late, no hold" : "no reference, no hold", pass ? " (after recheck)" : "");
            return;
        }
        uint64_t turn = until + refresh_ns - HOLD_AFTER_NS;
        if (log) LOG("[present-timing] frame %llu: hold %.2f ms%s\n", (unsigned long long)next, (until - now) / 1e6,
                     pass ? " more (the previous frame was late)" : "");
        struct timespec ts = {.tv_sec = (time_t)(until / 1000000000ull), .tv_nsec = (long)(until % 1000000000ull)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
        poll_feedback(sc);
        if (last_disp_id == seen || next <= last_disp_id) return;  // nothing new: the turn stands
        if (!present_turn_moved(turn, last_disp_mono + (next - last_disp_id) * c * refresh_ns, refresh_ns)) return;
    }
}
