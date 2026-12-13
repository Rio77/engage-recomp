// SPDX-License-Identifier: MIT
// Guest memory the GPU reads in place (vertex / index data) against buffer copies, which are made by the CPU while the
// command list is recorded: on the Switch they happen in GPU order, after the earlier draws have read the old data.
// A range copied twice within COPY_HAZARD_FRAMES is dynamic: its draws read private copies, so later copies are free.
// The first such copy waits for the submissions that still read the range in place. One thread at a time (backend lock).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
// Dynamic copy quarantine window in frames (default 30 ~= 0.5 s at 60 fps, previously 600 = 10 s).
// Promoted GPU-copy readback pages keep a longer quarantine (default 120 ~= 2 s) so burst combat animations don't stall again.
// Override: ENGAGE_COPY_HAZARD_FRAMES=<n>, ENGAGE_COPY_HAZARD_PROMOTE_FRAMES=<n> (30 = match base).
#define COPY_HAZARD_FRAMES 30u
#define COPY_HAZARD_PROMOTE_FRAMES 120u
static inline uint32_t copy_hazard_window(void) {
    static int w = -1;
    if (w < 0) {
        const char *e = getenv("ENGAGE_COPY_HAZARD_FRAMES");
        w = e ? atoi(e) : (int)COPY_HAZARD_FRAMES;
        if (w < 1) w = 1;
    }
    return (uint32_t)w;
}
static inline uint32_t copy_hazard_promote_window(void) {
    static int w = -1;
    if (w < 0) {
        const char *e = getenv("ENGAGE_COPY_HAZARD_PROMOTE_FRAMES");
        w = e ? atoi(e) : (int)COPY_HAZARD_PROMOTE_FRAMES;
        if (w < 1) w = 1;
    }
    return (uint32_t)w;
}
#define COPY_HAZARD_BASE 0x70C0000000ull  // ALIAS_BASE, and the heap above it
#define COPY_HAZARD_SPAN (64ull << 30)
#define COPY_HAZARD_PAGES (COPY_HAZARD_SPAN >> 12)
typedef struct { uint32_t read_seq; uint32_t write_seq; uint32_t copied; uint32_t promoted; } CopyHazardPage;  // copied/promoted: frame << 1 | flag, 0 = never
static CopyHazardPage *copy_hazard_tab;

static bool copy_hazard_range(uint64_t addr, uint64_t size, uint64_t *p0, uint64_t *p1) {
    if (!size || addr < COPY_HAZARD_BASE || size > COPY_HAZARD_SPAN || addr - COPY_HAZARD_BASE > COPY_HAZARD_SPAN - size) return false;
    if (!copy_hazard_tab) {
#ifdef _WIN32
        void *m = VirtualAlloc(NULL, COPY_HAZARD_PAGES * sizeof(CopyHazardPage),
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!m) return false;
#else
        void *m = mmap(NULL, COPY_HAZARD_PAGES * sizeof(CopyHazardPage), PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (m == MAP_FAILED) return false;
#endif
        copy_hazard_tab = m;
    }
    *p0 = (addr - COPY_HAZARD_BASE) >> 12;
    *p1 = (addr - COPY_HAZARD_BASE + size - 1) >> 12;
    return true;
}

// Fast read-only range lookup (avoids allocating copy_hazard_tab before first write/read mark).
static bool copy_hazard_range_ro(uint64_t addr, uint64_t size, uint64_t *p0, uint64_t *p1) {
    if (!copy_hazard_tab || !size || addr < COPY_HAZARD_BASE || size > COPY_HAZARD_SPAN || addr - COPY_HAZARD_BASE > COPY_HAZARD_SPAN - size)
        return false;
    *p0 = (addr - COPY_HAZARD_BASE) >> 12;
    *p1 = (addr - COPY_HAZARD_BASE + size - 1) >> 12;
    return true;
}

static bool copy_hazard_live_for(uint32_t tag, uint64_t frame, uint32_t win) {
    return tag && (uint32_t)frame - (tag >> 1) <= win;
}

static bool copy_hazard_live(uint32_t copied, uint64_t frame) {
    return copy_hazard_live_for(copied, frame, copy_hazard_window());
}

// A draw recorded into submission seq reads the range in place.
static void copy_hazard_read(uint64_t addr, uint64_t size, uint64_t seq) {
    uint64_t p0, p1;
    if (!copy_hazard_range(addr, size, &p0, &p1)) return;
    for (uint64_t p = p0; p <= p1; p++) copy_hazard_tab[p].read_seq = (uint32_t)seq;
}

static bool copy_hazard_dynamic(uint64_t addr, uint64_t size, uint64_t frame) {
    uint64_t p0, p1;
    if (!copy_hazard_range(addr, size, &p0, &p1)) return false;
    uint32_t win = copy_hazard_window();
    uint32_t pwin = copy_hazard_promote_window();
    for (uint64_t p = p0; p <= p1; p++) {
        CopyHazardPage *e = &copy_hazard_tab[p];
        if (((e->copied & 1) && copy_hazard_live_for(e->copied, frame, win)) ||
            copy_hazard_live_for(e->promoted, frame, pwin))
            return true;
    }
    return false;
}

// Non-mutating queries for GPU async buffer copies (avoids marking pages dynamic when handled on GPU).
static uint64_t copy_hazard_read_seq(uint64_t addr, uint64_t size) {
    uint64_t p0, p1, seq = 0;
    if (!copy_hazard_range_ro(addr, size, &p0, &p1)) return 0;
    for (uint64_t p = p0; p <= p1; p++)
        if (copy_hazard_tab[p].read_seq > seq) seq = copy_hazard_tab[p].read_seq;
    return seq;
}

static uint64_t copy_hazard_write_seq(uint64_t addr, uint64_t size) {
    uint64_t p0, p1, seq = 0;
    if (!copy_hazard_range_ro(addr, size, &p0, &p1)) return 0;
    for (uint64_t p = p0; p <= p1; p++)
        if (copy_hazard_tab[p].write_seq > seq) seq = copy_hazard_tab[p].write_seq;
    return seq;
}

static void copy_hazard_write(uint64_t addr, uint64_t size, uint64_t seq) {
    uint64_t p0, p1;
    if (!copy_hazard_range(addr, size, &p0, &p1)) return;
    for (uint64_t p = p0; p <= p1; p++) copy_hazard_tab[p].write_seq = (uint32_t)seq;
}

// Immediately promote pages to dynamic quarantine (used when an async GPU buffer copy forces a CPU readback stall).
static void copy_hazard_promote(uint64_t addr, uint64_t size, uint64_t frame) {
    uint64_t p0, p1;
    if (!copy_hazard_range(addr, size, &p0, &p1)) return;
    uint32_t v = ((uint32_t)frame << 1) | 1u;
    for (uint64_t p = p0; p <= p1; p++) {
        copy_hazard_tab[p].copied = v;
        copy_hazard_tab[p].promoted = v;
    }
}

// About to copy over the range: the last submission that reads any of it in place (0: none) must be done first.
static uint64_t copy_hazard_copy(uint64_t addr, uint64_t size, uint64_t frame) {
    uint64_t p0, p1, seq = 0;
    if (!copy_hazard_range(addr, size, &p0, &p1)) return 0;
    for (uint64_t p = p0; p <= p1; p++) {
        CopyHazardPage *e = &copy_hazard_tab[p];
        if (e->read_seq > seq) seq = e->read_seq;
        e->copied = (uint32_t)frame << 1 | (copy_hazard_live(e->copied, frame) ? 1u : 0u);
    }
    return seq;
}

static void copy_hazard_reset(void) {
#ifdef _WIN32
    if (copy_hazard_tab) VirtualFree(copy_hazard_tab, 0, MEM_RELEASE);
#else
    if (copy_hazard_tab) munmap(copy_hazard_tab, COPY_HAZARD_PAGES * sizeof(CopyHazardPage));
#endif
    copy_hazard_tab = NULL;
}
