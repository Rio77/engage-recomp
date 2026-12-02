// nn::time's steady clock: the game's once-a-day amiibo limit compares it with a value kept in the save, so it must keep
// counting while the machine is off or suspended, through the shared memory the SDK reads and through the services.
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
static long long fake_unix = 1800000000, fake_mono_ns;
#include <time.h>
static time_t test_time(time_t *t) { if (t) *t = (time_t)fake_unix; return (time_t)fake_unix; }
#define time(x) test_time(x)
#include "../runtime/services/time.c"
#undef time

void time_sync(void);
uint64_t rt_ticks(void) { return (uint64_t)((__uint128_t)fake_mono_ns * 192 / 10000); }
KSharedMem *kernel_create_shared_memory(uint64_t s, void (*f)(KSharedMem *), uint32_t *h) { (void)s; (void)f; *h = 1; return NULL; }
Service *service_new(const char *n, ServiceHandler h, void *st) { (void)n; (void)h; (void)st; return NULL; }
void ipc_return_object(IpcResp *r, Service *s) { (void)r; (void)s; }

static _Alignas(16) uint8_t page[0x1000];
static long long sdk_now(void) {  // nn::time::detail::SharedMemoryClient::GetStandardSteadyClockCurrentTimePoint
    uint32_t n = *(uint32_t *)page;
    return (*(long long *)(page + 8 + (n & 1) * 0x18) + (long long)((__uint128_t)rt_ticks() * 10000 / 192)) / 1000000000;
}
static long long ipc_now(void) {
    static IpcReq q; static IpcResp r;
    steady_clock(NULL, &q, &r);
    return *(long long *)r.data;
}
static void boot(long long unix_s, long long uptime_s) { fake_unix = unix_s; fake_mono_ns = uptime_s * 1000000000; time_reset(); memset(page, 0, sizeof page); KSharedMem s = {0}; s.guest_addr = (uintptr_t)page; time_shmem_map(&s); }
static int near(long long a, long long b) { return a - b <= 1 && b - a <= 1; }
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main(void) {
    const char *off = getenv("ENGAGE_STEADY_RTC");
    boot(1800000000, 50000);
    long long a = sdk_now();
    CHECK(near(a, ipc_now()));
    if (off && !atoi(off)) { CHECK(near(a, 50000)); puts("steady clock (switch off): ok"); return 0; }
    CHECK(a - 50000 >= 86400 && a < 0x7fffffff);      // saves that kept an uptime: the day has passed; still an int
    boot(1800000000 + 90000, 30);                      // switched off, on again 25 h later
    long long b = sdk_now();
    CHECK(near(b - a, 90000));
    CHECK(near(b, ipc_now()));
    fake_unix += 40; fake_mono_ns += 40000000000;      // running
    time_sync();
    CHECK(near(sdk_now(), b + 40) && near(ipc_now(), b + 40));
    fake_unix += 7200; fake_mono_ns += 1000000000;     // suspended two hours: the tick counter stood still
    time_sync();
    CHECK(near(sdk_now(), b + 7240) && near(ipc_now(), b + 7240));
    uint8_t *ctx = page + 0x40 + (*(uint32_t *)(page + 0x38) & 1) * 0x20;  // the system clock: context offset + steady
    CHECK(near(*(long long *)ctx + sdk_now(), fake_unix));
    fake_unix -= 3600;                                 // the user moves the clock back: never backwards
    long long c = sdk_now();
    time_sync();
    CHECK(sdk_now() >= c);
    puts("steady clock: ok");
    return 0;
}
