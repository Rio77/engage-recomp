// The kernel's memory map as the guest sees it (svcQueryMemory): memory owned by host code is never reported free. The
// SDK maps shared memory at a random address it finds free; on top of the host's movie buffers the pads' state turned
// into video pixels and the game waited forever for a consistent read.
// SPDX-License-Identifier: MIT
#include "../runtime/kernel.c"

Module g_modules[MAX_MODULES];
int g_nmodules;
void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }
static uint64_t fake_rtld;
uint64_t cobalt_fake_rtld(void) { return fake_rtld; }

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static uint32_t state_at(uint64_t addr) {
    uint64_t info[5];
    query_memory(addr, (uint64_t)(uintptr_t)info);
    CHECK(addr >= info[0] && addr < info[0] + info[1]);
    return (uint32_t)info[2];
}

static void check_info(uint64_t addr, uint32_t type, uint32_t perm) {
    uint64_t info[5];
    query_memory(addr, (uint64_t)(uintptr_t)info);
    CHECK(info[0] == addr && (uint32_t)info[2] == type && (uint32_t)info[3] == perm);
}

int main(void) {
    bool expect_free = getenv("TEST_EXPECT_HLE_FREE") != NULL;
    // With Cobalt: an rtld before the game's modules, as on a Switch (exlaunch counts the modules from it: 1 = main)
    fake_rtld = 0x6FFFFF0000ull;
    kernel_init();
    check_info(fake_rtld, 3, 5);            // code
    check_info(fake_rtld + 0x4000, 3, 1);   // rodata
    check_info(fake_rtld + 0x8000, 4, 3);   // data
    kernel_reset();
    fake_rtld = 0;
    kernel_init();
    CHECK(state_at(0x6FFFFF0000ull) == 0);  // without Cobalt: nothing there
    CHECK((state_at(HLE_HEAP) == 0) == expect_free);
    CHECK((state_at(0x7093d7a000ull) == 0) == expect_free);  // (where the pads' shared memory was in the hang)
    CHECK((state_at(HLE_HEAP + HLE_HEAP_SIZE - 1) == 0) == expect_free);
    CHECK((state_at(HLE_BASE) == 0) == expect_free);
    CHECK((state_at(HLE_BASE + HLE_SIZE - 1) == 0) == expect_free);
    CHECK(state_at(TLS_BASE) != 0);
    CHECK(state_at(HLE_HEAP + HLE_HEAP_SIZE) == 0);  // the memory around them stays free
    CHECK(state_at(HLE_HEAP - 1) == 0);
    uint64_t addr[16], size[16];  // scans of the game's data leave it alone
    int n = kernel_data_regions(addr, size, 16);
    for (int i = 0; i < n; i++) CHECK(addr[i] + size[i] <= HLE_BASE || addr[i] >= HLE_HEAP + HLE_HEAP_SIZE);
    // A walk of the whole map (exlaunch's, in Cobalt: next = addr + size) ends: past the address space, one
    // inaccessible region up to the top, so the next address wraps to 0 (it looped forever on the last free one).
    uint64_t at = 0, prev = 0, steps = 0;
    for (;;) {
        uint64_t info[5];
        query_memory(at, (uint64_t)(uintptr_t)info);
        CHECK(info[0] <= at && (info[1] == 0 - info[0] || at < info[0] + info[1]));
        if (info[0] < prev) break;
        CHECK(++steps < 10000);
        prev = info[0];
        at = info[0] + info[1];
    }
    uint64_t top[5];
    query_memory(1ull << 39, (uint64_t)(uintptr_t)top);
    CHECK(top[0] == 1ull << 39 && top[0] + top[1] == 0 && (uint32_t)top[2] == 0x10 && top[3] == 0);
    // svcGetInfo(65001): Mesosphere's handle to the current process (exlaunch, in Cobalt, asks it first; without it
    // it tried an IPC trick with svcCreateSession the kernel doesn't have)
    static Cpu cpu;
    cpu.x[1] = 65001, cpu.x[2] = 0, cpu.x[3] = 0;
    svc_impl(&cpu, 0x29, 0);
    CHECK(cpu.x[0] == R_OK && cpu.x[1] == PSEUDO_PROCESS);
    // svcMapProcessMemory / svcUnmapProcessMemory on our own process (exlaunch's writable view of code): a copy, taken
    // (not free any more) while mapped; unmapping writes back what changed in it
    static uint8_t code[0x2000] __attribute__((aligned(0x1000))), view[0x2000] __attribute__((aligned(0x1000)));
    memset(code, 0x11, sizeof code);
    cpu.x[0] = (uint64_t)(uintptr_t)view, cpu.x[1] = PSEUDO_PROCESS, cpu.x[2] = (uint64_t)(uintptr_t)code;
    cpu.x[3] = sizeof view;
    svc_impl(&cpu, 0x74, 0);
    CHECK(cpu.x[0] == R_OK && !memcmp(view, code, sizeof code));
    CHECK(state_at((uint64_t)(uintptr_t)view) != 0);
    view[0x10] = 0x22;
    cpu.x[0] = (uint64_t)(uintptr_t)view, cpu.x[1] = PSEUDO_PROCESS, cpu.x[2] = (uint64_t)(uintptr_t)code;
    cpu.x[3] = sizeof view;
    svc_impl(&cpu, 0x75, 0);
    CHECK(cpu.x[0] == R_OK && code[0x10] == 0x22 && code[0x11] == 0x11);
    puts("kernel regions: ok");
    return 0;
}
