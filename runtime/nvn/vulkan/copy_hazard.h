// SPDX-License-Identifier: MIT
// Guest memory the GPU reads in place (vertex / index data) against buffer copies, which are made by the CPU while the
// command list is recorded: on the Switch they happen in GPU order, after the earlier draws have read the old data.
// A range copied twice within COPY_HAZARD_FRAMES is dynamic: its draws read private copies, so later copies are free.
// The first such copy waits for the submissions that still read the range in place. One thread at a time (backend lock).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/mman.h>
#define COPY_HAZARD_FRAMES 600u
#define COPY_HAZARD_BASE 0x70C0000000ull  // ALIAS_BASE, and the heap above it
#define COPY_HAZARD_SPAN (64ull << 30)
#define COPY_HAZARD_PAGES (COPY_HAZARD_SPAN >> 12)
typedef struct { uint32_t read_seq; uint32_t copied; } CopyHazardPage;  // copied: frame << 1 | dynamic, 0 = never
static CopyHazardPage *copy_hazard_tab;

static bool copy_hazard_range(uint64_t addr, uint64_t size, uint64_t *p0, uint64_t *p1) {
    if (!size || addr < COPY_HAZARD_BASE || size > COPY_HAZARD_SPAN || addr - COPY_HAZARD_BASE > COPY_HAZARD_SPAN - size) return false;
    if (!copy_hazard_tab) {
        void *m = mmap(NULL, COPY_HAZARD_PAGES * sizeof(CopyHazardPage), PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (m == MAP_FAILED) return false;
        copy_hazard_tab = m;
    }
    *p0 = (addr - COPY_HAZARD_BASE) >> 12;
    *p1 = (addr - COPY_HAZARD_BASE + size - 1) >> 12;
    return true;
}

static bool copy_hazard_live(uint32_t copied, uint64_t frame) {
    return copied && (uint32_t)frame - (copied >> 1) <= COPY_HAZARD_FRAMES;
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
    for (uint64_t p = p0; p <= p1; p++)
        if ((copy_hazard_tab[p].copied & 1) && copy_hazard_live(copy_hazard_tab[p].copied, frame)) return true;
    return false;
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
    if (copy_hazard_tab) munmap(copy_hazard_tab, COPY_HAZARD_PAGES * sizeof(CopyHazardPage));
    copy_hazard_tab = NULL;
}
