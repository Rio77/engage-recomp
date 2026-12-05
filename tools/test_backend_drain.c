// Releasing a GPU-imported pool while the work queue is busy must not deadlock: the worker needs the backend lock, so a
// thread that owns the lock can never wait for the queue to empty.
// SPDX-License-Identifier: MIT
#include <signal.h>
#include "../runtime/nvn/vulkan/exec.c"

Settings g_settings;
VkG g_vk;
void rt_fatal_trace(void) { _exit(98); }
static _Atomic int fences, destroyed, fences_at_destroy = -1;
void nvn_sync_set_seq_token(uint64_t guest, uint64_t token, uint64_t epoch, uint64_t seq) {
    (void)guest; (void)token; (void)epoch; (void)seq;
    usleep(100000);  // (the next item is still queued when the main thread takes the lock)
    fences++;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    (void)d; (void)b; (void)a; fences_at_destroy = fences; destroyed++;
}
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) { (void)d; (void)m; (void)a; }
VKAPI_ATTR VkResult VKAPI_CALL vkWaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *i, uint64_t t) { (void)d; (void)i; (void)t; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL vkGetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t *v) { (void)d; (void)s; *v = 0; return VK_SUCCESS; }
static void stuck(int s) { (void)s; static const char m[] = "FAIL: deadlock\n"; (void)!write(2, m, sizeof m - 1); _exit(1); }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main(void) {
    signal(SIGALRM, stuck);
    alarm(5);
    g_vk.dev = (VkDevice)(uintptr_t)1;
    g_alias_pools[0] = (AliasPool){.active = true, .base = ALIAS_BASE, .size = 0x10000,
                                   .buf = (VkBuffer)(uintptr_t)2, .mem = (VkDeviceMemory)(uintptr_t)3};
    for (int i = 0; i < 4; i++) CHECK(vk_async_enqueue_fence(1, 0, 0));
    vk_alias_pool_unregister(ALIAS_BASE, 0x10000);
    CHECK(destroyed == 1);
    CHECK(fences_at_destroy == 4);  // everything queued before the release ran first
    // The same inside an already locked section (screenshots, debug captures): returns, and the queue resumes afterwards.
    vk_backend_lock();
    for (int i = 0; i < 4; i++) CHECK(vk_async_enqueue_fence(1, 0, 0));
    renderer_sync();
    vk_backend_unlock();
    vk_async_drain();
    CHECK(fences == 8);
    // Deferred finalize unregisters immediately without draining and frees on renderer_sync().
    g_alias_pools[0] = (AliasPool){.active = true, .base = ALIAS_BASE, .size = 0x10000,
                                   .buf = (VkBuffer)(uintptr_t)4, .mem = (VkDeviceMemory)(uintptr_t)5};
    vk_alias_pool_unregister_deferred(ALIAS_BASE, 0x10000);
    CHECK(destroyed == 1);
    renderer_sync();
    CHECK(destroyed == 2);
    puts("backend drain: ok");
    return 0;
}
