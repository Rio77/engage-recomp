// The kernel's memory map as the guest sees it (svcQueryMemory): memory owned by host code is never reported free. The
// SDK maps shared memory at a random address it finds free; on top of the host's movie buffers the pads' state turned
// into video pixels and the game waited forever for a consistent read.
// SPDX-License-Identifier: MIT
#include "../runtime/kernel.c"

Module g_modules[4];
int g_nmodules;
void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static uint32_t state_at(uint64_t addr) {
    uint64_t info[5];
    query_memory(addr, (uint64_t)(uintptr_t)info);
    CHECK(addr >= info[0] && addr < info[0] + info[1]);
    return (uint32_t)info[2];
}

int main(void) {
    bool expect_free = getenv("TEST_EXPECT_HLE_FREE") != NULL;
    kernel_init();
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
    puts("kernel regions: ok");
    return 0;
}
