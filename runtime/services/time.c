// time:u / time:a / time:s
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"

static const uint8_t clock_uuid[16] = {0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70, 1, 2, 3, 4, 5, 6, 7, 8};

static int64_t unix_now(void) { return (int64_t)time(NULL); }

// The steady clock is the console's RTC: it counts while the machine is off or suspended. The tick counter does neither, and
// the game keeps steady times in its save (once-a-day amiibo limit), so steady = ticks + an offset taken from the host's
// clock. Forwards only, whatever happens to the host's clock. ENGAGE_STEADY_RTC=0: the uptime (old behaviour).
#define STEADY_EPOCH 1577836800ll  // 2020-01-01: far above any uptime kept in old saves, still fits an int
static pthread_mutex_t steady_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t steady_off_ns;
static bool steady_known;
static uint8_t *steady_shm;

static int64_t ticks_ns(void) { return (int64_t)((__uint128_t)rt_ticks() * 10000 / 192); }
static bool steady_update_locked(void) {
    const char *e = getenv("ENGAGE_STEADY_RTC");
    if (e && atoi(e) == 0) return false;
    int64_t want = (unix_now() - STEADY_EPOCH) * 1000000000ll - ticks_ns();
    if (steady_known && want <= steady_off_ns + 2000000000ll) return false;  // (whole seconds: up to 1 s of jitter)
    steady_off_ns = want;
    steady_known = true;
    return true;
}
static int64_t steady_seconds(void) {
    pthread_mutex_lock(&steady_lock);
    if (!steady_known) steady_update_locked();
    int64_t s = (ticks_ns() + steady_off_ns) / 1000000000ll;
    pthread_mutex_unlock(&steady_lock);
    return s;
}

static void write_system_context(uint8_t *p) {  // SystemClockContext (0x20)
    int64_t steady = steady_seconds();
    *(int64_t *)p = unix_now() - steady;
    *(int64_t *)(p + 8) = steady;
    memcpy(p + 0x10, clock_uuid, 16);
}

// nn::util's lock-free cell: a counter, then two copies; readers use copy (counter & 1) and retry if the counter moved.
static void shm_publish(uint8_t *cell, const void *v, size_t n) {
    uint32_t next = *(uint32_t *)cell + 1;
    memcpy(cell + 8 + (next & 1) * n, v, n);
    __atomic_store_n((uint32_t *)cell, next, __ATOMIC_SEQ_CST);
}
static void shm_publish_clocks(uint8_t *m) {
    uint8_t steady[0x18], sys[0x20];
    memcpy(steady, &steady_off_ns, 8);
    memcpy(steady + 8, clock_uuid, 16);
    shm_publish(m, steady, sizeof steady);
    write_system_context(sys);
    shm_publish(m + 0x38, sys, sizeof sys);
    shm_publish(m + 0x80, sys, sizeof sys);
}

// Called about once a second (vsync thread): after the machine was suspended the offset has moved.
void time_sync(void) {
    pthread_mutex_lock(&steady_lock);
    bool moved = steady_known && steady_update_locked();
    uint8_t *m = moved ? steady_shm : NULL;
    if (m) {
        pthread_mutex_unlock(&steady_lock);
        shm_publish_clocks(m);  // (only this thread publishes after the mapping)
        LOG("[time] steady clock moved forward (suspended?)\n");
        return;
    }
    pthread_mutex_unlock(&steady_lock);
}

static void time_shmem_map(KSharedMem *s) {
    uint8_t *m = (uint8_t *)(uintptr_t)s->guest_addr;
    (void)steady_seconds();
    LOG("[time] shared memory mapped at %llx\n", (unsigned long long)s->guest_addr);
    // 0x00: LockFreeAtomicType<SteadyClockContext{u64 internal_offset, uuid}>
    *(uint32_t *)m = 0;
    *(int64_t *)(m + 0x08) = steady_off_ns;
    memcpy(m + 0x10, clock_uuid, 16);
    // 0x38 local system clock, 0x80 network system clock
    *(uint32_t *)(m + 0x38) = 0;
    write_system_context(m + 0x40);
    *(uint32_t *)(m + 0x80) = 0;
    write_system_context(m + 0x88);
    // 0xC8 automatic correction enabled
    *(uint32_t *)(m + 0xC8) = 0;
    m[0xCC] = 0;
    pthread_mutex_lock(&steady_lock);
    steady_shm = m;
    pthread_mutex_unlock(&steady_lock);
}

static void system_clock(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(int64_t, 0) = unix_now(); resp_size(resp, 8); break;  // GetCurrentTime
    case 2: write_system_context(resp->data); resp_size(resp, 0x20); break;  // GetSystemClockContext
    default: LOG("[time] ISystemClock cmd %u (ok)\n", req->cmd);
    }
}

static void steady_clock(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0:  // GetCurrentTimePoint
        OUT(int64_t, 0) = steady_seconds();
        memcpy(resp->data + 8, clock_uuid, 16);
        resp_size(resp, 0x18);
        break;
    default: OUT(int64_t, 0) = 0; resp_size(resp, 8); LOG("[time] ISteadyClock cmd %u (ok)\n", req->cmd);
    }
}

static void to_calendar(int64_t t, IpcResp *resp, int utc) {
    time_t tt = (time_t)t;
    struct tm tm;
    if (utc) gmtime_r(&tt, &tm); else localtime_r(&tt, &tm);
    uint8_t *o = resp->data;
    *(uint16_t *)o = (uint16_t)(tm.tm_year + 1900);
    o[2] = (uint8_t)(tm.tm_mon + 1); o[3] = (uint8_t)tm.tm_mday;
    o[4] = (uint8_t)tm.tm_hour; o[5] = (uint8_t)tm.tm_min; o[6] = (uint8_t)tm.tm_sec;
    *(uint32_t *)(o + 8) = (uint32_t)tm.tm_wday;
    *(uint32_t *)(o + 12) = (uint32_t)tm.tm_yday;
#ifdef _WIN32  // no tm_zone / tm_gmtoff: offset = local broken-down time read back as UTC, minus now
    struct tm g;
    gmtime_r(&tt, &g);
    long gmtoff = (long)difftime(_mkgmtime(&tm), _mkgmtime(&g));
    memcpy(o + 16, utc ? "UTC" : "LCL", 4);
#else
    long gmtoff = tm.tm_gmtoff;
    memcpy(o + 16, utc ? "UTC" : tm.tm_zone, 4);
#endif
    *(uint32_t *)(o + 24) = (uint32_t)tm.tm_isdst;
    *(int32_t *)(o + 28) = utc ? 0 : (int32_t)gmtoff;
    resp_size(resp, 0x20);
}

static void timezone_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: memcpy(resp->data, "UTC", 4); resp_size(resp, 0x24); break;  // GetDeviceLocationName
    case 100: to_calendar(IN(int64_t, 0), resp, 1); break;  // ToCalendarTime(rule buffer)
    case 101: to_calendar(IN(int64_t, 0), resp, 0); break;  // ToCalendarTimeWithMyRule
    case 201: {  // ToPosixTimeWithMyRule -> count + buffer of posix times
        const uint8_t *in = req->data;
        struct tm tm = {0};
        tm.tm_year = *(uint16_t *)in - 1900; tm.tm_mon = in[2] - 1; tm.tm_mday = in[3];
        tm.tm_hour = in[4]; tm.tm_min = in[5]; tm.tm_sec = in[6]; tm.tm_isdst = -1;
        int64_t t = mktime(&tm);
        if (req->nc) *(int64_t *)(uintptr_t)req->c[0].addr = t;
        else if (req->nb) *(int64_t *)(uintptr_t)req->b[0].addr = t;
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    default: LOG("[time] ITimeZoneService cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

static uint32_t g_shmem_handle;
RT_ON_RESET(time_reset) {
    g_shmem_handle = 0;
    pthread_mutex_lock(&steady_lock);
    steady_shm = NULL;
    steady_known = false;
    steady_off_ns = 0;
    pthread_mutex_unlock(&steady_lock);
}

static void static_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: case 4: case 5:
        ipc_return_object(resp, service_new("ISystemClock", system_clock, NULL));
        break;
    case 2: ipc_return_object(resp, service_new("ISteadyClock", steady_clock, NULL)); break;
    case 3: ipc_return_object(resp, service_new("ITimeZoneService", timezone_service, NULL)); break;
    case 20: {  // GetSharedMemoryNativeHandle
        if (!g_shmem_handle) kernel_create_shared_memory(0x1000, time_shmem_map, &g_shmem_handle);
        resp->copy_handles[resp->ncopy++] = g_shmem_handle;
        break;
    }
    case 100: case 101: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    default: LOG("[time] IStaticService cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

SERVICE("time:u", time_u) { static_service(s, req, resp); }
SERVICE("time:a", time_a) { static_service(s, req, resp); }
SERVICE("time:s", time_s) { static_service(s, req, resp); }

// nn::time::StandardUserSystemClock::GetCurrentTime(PosixTime*): answered directly from the host clock. The SDK's
// shared-memory path aborts (svcBreak via nn::diag::Abort, result 0xcc74) if the local clock's source id ever
// differs from the steady clock's; that happened once in the room sweep on an autosave (entering Eagle's Tower) and
// could not be reproduced, so the date stamp no longer depends on it.
HLE_FUNC("_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", time_std_user_now) {
    static int n;
    if (n++ < 3) LOG("[time] StandardUserSystemClock::GetCurrentTime (host clock)\n");
    if (c->x[0]) *(int64_t *)(uintptr_t)c->x[0] = unix_now();
    c->x[0] = 0;  // ResultSuccess
}
