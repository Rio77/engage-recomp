#include "cloud_save.h"
#include "paths.h"
#include "platform.h"
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#endif

static char worker[2048], state[2048];
static _Atomic bool dirty;
enum {
    CLOUD_IDLE = 0,
    CLOUD_CONNECT = 1,
    CLOUD_SYNC = 2,
    CLOUD_DISCONNECT = 3,
    CLOUD_RESOLVE_LOCAL = 4,
    CLOUD_SYNC_MODS = 5,
};
static _Atomic int request, active_action;
static PlatProc process;
static int process_action;
static bool process_is_auto_push;
static uint64_t last_check, push_after;
static char last_save_time[16], last_mods_time[16];
static bool last_save_err, last_mods_err;

static void format_local_time(char *buf, size_t capacity) {
    if (!capacity) return;
    time_t t = time(NULL);
    struct tm tm_buf;
    if (localtime_r(&t, &tm_buf))
        snprintf(buf, capacity, "%02d:%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    else
        buf[0] = 0;
}

static void state_path(char *path, size_t capacity, const char *name) {
    snprintf(path, capacity, "%s/%s", state, name);
}

static bool marker(const char *name) {
    char path[2200];
    state_path(path, sizeof path, name);
    return access(path, F_OK) == 0;
}

static bool write_marker(const char *name) {
    char path[2200];
    state_path(path, sizeof path, name);
    FILE *file = fopen(path, "wb");
    return file && fclose(file) == 0;
}

static void delete_marker(const char *name) {
    char path[2200];
    state_path(path, sizeof path, name);
    unlink(path);
}

static PlatProc spawn(const char *action) {
    const char *args[] = {worker, action, rt_data_root(), NULL};
    return plat_spawn(args, NULL, false);
}

void cloud_save_boot(void) {
    const char *enabled = getenv("ENGAGE_CLOUD_SAVE");
    if ((enabled && !strcmp(enabled, "0")) || getenv("LARECOMP_SAVE_DIR") ||
        getenv("ENGAGE_COBALT_PROBE") || getenv("ENGAGE_TEST_INPUT_FILE")) return;
    const char *base = SDL_GetBasePath();
    if (!base) return;
    char transport[2048];
    snprintf(worker, sizeof worker, "%sengage-cloud-save" PLAT_EXE_SUFFIX, base);
    snprintf(transport, sizeof transport, "%srclone" PLAT_EXE_SUFFIX, base);
    if (access(worker, F_OK) != 0 || access(transport, F_OK) != 0) { worker[0] = 0; return; }
    snprintf(state, sizeof state, "%s/.cloud-save", rt_data_root());
    // A pending upload never applies a download. Finish it before a reboot.
    if (process) {
        if (process_action == CLOUD_CONNECT) write_marker("cancel-auth");
        plat_proc_wait(process, true);
        process = 0;
        process_action = CLOUD_IDLE;
        process_is_auto_push = false;
        atomic_store_explicit(&active_action, CLOUD_IDLE, memory_order_release);
    }
    char recovery_path[2200];
    snprintf(recovery_path, sizeof recovery_path, "%s/save/.engage-cloud/restore-in-progress", rt_data_root());
    if (!marker("enabled") && !marker("restore-requested") && !marker("resolve-cloud-requested") &&
        !marker("status") && access(recovery_path, F_OK) != 0) return;
    PlatProc boot = spawn("boot");
    if (boot) {
        int res = plat_proc_wait(boot, true);
        format_local_time(last_save_time, sizeof last_save_time);
        last_save_err = (res != 0);
    }
}

bool cloud_save_available(void) { return worker[0] != 0; }
bool cloud_save_enabled(void) { return cloud_save_available() && marker("enabled"); }
bool cloud_save_connected(void) { return cloud_save_available() && marker("onedrive-connected"); }
bool cloud_save_has_conflict(void) { return cloud_save_available() && marker("conflict"); }
bool cloud_save_last_error(void) { return last_save_err; }
bool cloud_save_mods_last_error(void) { return last_mods_err; }

bool cloud_save_mods_available(void) {
    const char *env = getenv("ENGAGE_CLOUD_MODS");
    if (env && !strcmp(env, "0")) return false;
    return cloud_save_enabled() && cloud_save_connected();
}

int cloud_save_busy_kind(void) {
    int cur = atomic_load_explicit(&active_action, memory_order_acquire);
    if (cur != CLOUD_IDLE) return cur;
    return atomic_load_explicit(&request, memory_order_acquire);
}

bool cloud_save_busy(void) { return cloud_save_busy_kind() != CLOUD_IDLE; }

void cloud_save_activity(char *text, size_t capacity) {
    if (!capacity) return;
    switch (cloud_save_busy_kind()) {
    case CLOUD_CONNECT:
        snprintf(text, capacity, "Waiting for Microsoft sign-in in your browser");
        break;
    case CLOUD_SYNC:
        snprintf(text, capacity, "Synchronizing saves with OneDrive");
        break;
    case CLOUD_DISCONNECT:
        snprintf(text, capacity, "Disconnecting OneDrive");
        break;
    case CLOUD_RESOLVE_LOCAL:
        snprintf(text, capacity, "Uploading this device's save to OneDrive");
        break;
    case CLOUD_SYNC_MODS:
        snprintf(text, capacity, "Synchronizing mods & cheats with OneDrive");
        break;
    default:
        text[0] = 0;
        break;
    }
}

bool cloud_save_enable(bool enabled) {
    if (!cloud_save_available()) return false;
    if (!enabled) {
        delete_marker("enabled");
        return !marker("enabled");
    }
#ifdef _WIN32
    _mkdir(state);
#else
    mkdir(state, 0700);
#endif
    return write_marker("enabled");
}

void cloud_save_connect(void) { atomic_store(&request, CLOUD_CONNECT); }
void cloud_save_disconnect(void) { atomic_store(&request, CLOUD_DISCONNECT); }
void cloud_save_sync_now(void) { atomic_store(&request, CLOUD_SYNC); }
void cloud_save_resolve_local(void) { atomic_store(&request, CLOUD_RESOLVE_LOCAL); }
void cloud_save_sync_mods_now(void) {
    if (cloud_save_mods_available()) atomic_store(&request, CLOUD_SYNC_MODS);
}

bool cloud_save_request_restore(void) {
    return cloud_save_available() && marker("status") && write_marker("restore-requested");
}
bool cloud_save_request_resolve_cloud(void) {
    return cloud_save_available() && cloud_save_connected() && cloud_save_has_conflict() &&
           write_marker("resolve-cloud-requested");
}

void cloud_save_committed(void) { atomic_store_explicit(&dirty, true, memory_order_release); }

static uint64_t shutdown_timeout_ms(void) {
    const char *env = getenv("ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS");
    if (!env || !*env) return 25000;
    char *end = NULL;
    unsigned long long value = strtoull(env, &end, 10);
    return (end && *end == 0) ? (uint64_t)value : 25000;
}

// Keep the window event loop alive during bounded exit network waits so the
// desktop compositor/OS does not kill the process as unresponsive.
static int wait_proc_bounded(PlatProc p, uint64_t deadline_ms) {
    for (;;) {
        int r = plat_proc_wait(p, false);
        if (r != -1) return r;
        uint64_t now = SDL_GetTicks();
        if (now >= deadline_ms) {
            plat_proc_kill(p);
            return -2;
        }
        if (SDL_WasInit(SDL_INIT_VIDEO)) SDL_PumpEvents();
        uint64_t rem = deadline_ms - now;
        SDL_Delay(rem < 25 ? (Uint32)rem : 25);
    }
}

void cloud_save_shutdown(void) {
    uint64_t timeout_ms = shutdown_timeout_ms();
    bool pending = push_after != 0;
    if (timeout_ms == 0) {
        if (process) {
            if (process_action == CLOUD_CONNECT) write_marker("cancel-auth");
            plat_proc_kill(process);
            process = 0;
            process_action = CLOUD_IDLE;
            process_is_auto_push = false;
            atomic_store_explicit(&active_action, CLOUD_IDLE, memory_order_release);
        }
        return;
    }
    uint64_t deadline = SDL_GetTicks() + timeout_ms;
    if (process) {
        int result;
        if (process_action == CLOUD_CONNECT) {
            write_marker("cancel-auth");
            uint64_t auth_deadline = SDL_GetTicks() + 1500;
            if (auth_deadline > deadline) auth_deadline = deadline;
            result = wait_proc_bounded(process, auth_deadline);
        } else {
            fprintf(stderr, "[cloud-save] waiting for synchronization before exit\n");
            fflush(stderr);
            result = wait_proc_bounded(process, deadline);
        }
        bool was_auto = process_is_auto_push;
        process = 0;
        process_action = CLOUD_IDLE;
        process_is_auto_push = false;
        atomic_store_explicit(&active_action, CLOUD_IDLE, memory_order_release);
        if (result == -2) {
            fprintf(stderr, "[cloud-save] shutdown wait timed out; will resume at next launch\n");
            fflush(stderr);
            return;
        }
        if (result != 0 && was_auto) pending = true;
    }
    pending |= atomic_exchange(&dirty, false);
    push_after = 0;
    if (!cloud_save_enabled() || !cloud_save_connected()) return;
    if (pending) {
        if (SDL_GetTicks() >= deadline) {
            fprintf(stderr, "[cloud-save] shutdown wait budget elapsed; will sync at next launch\n");
            fflush(stderr);
            return;
        }
        fprintf(stderr, "[cloud-save] finishing pending synchronization before exit\n");
        fflush(stderr);
        PlatProc upload = spawn("push");
        if (!upload) {
            fprintf(stderr, "[cloud-save] synchronization failed; will check again at next launch\n");
            fflush(stderr);
        } else {
            int result = wait_proc_bounded(upload, deadline);
            if (result == -2)
                fprintf(stderr, "[cloud-save] exit synchronization timed out; local saves kept and will sync at next launch\n");
            else if (result != 0)
                fprintf(stderr, "[cloud-save] synchronization failed; will check again at next launch\n");
            else
                fprintf(stderr, "[cloud-save] synchronization completed before exit\n");
            fflush(stderr);
        }
    }
}

static void read_status_file(const char *marker_name, const char *stamp, char *text, size_t capacity,
                             const char *fallback) {
    if (!capacity) return;
    snprintf(text, capacity, "%s", fallback);
    char path[2200];
    state_path(path, sizeof path, marker_name);
    FILE *file = fopen(path, "rb");
    if (!file) return;
    char raw[512];
    size_t count = fread(raw, 1, sizeof raw - 1, file);
    raw[count] = 0;
    fclose(file);
    if (!count) return;
    if (stamp && stamp[0])
        snprintf(text, capacity, "[%s] %s", stamp, raw);
    else
        snprintf(text, capacity, "%s", raw);
}

void cloud_save_status(char *text, size_t capacity) {
    const char *fallback = cloud_save_enabled() ? "Connect OneDrive or restart to synchronize." : "Cloud Save is off.";
    if (!cloud_save_available()) fallback = "Cloud Save helper unavailable in this build.";
    if (!cloud_save_available() || !cloud_save_enabled()) {
        snprintf(text, capacity, "%s", fallback);
        return;
    }
    read_status_file("status", last_save_time, text, capacity, fallback);
}

void cloud_save_mods_status(char *text, size_t capacity) {
    if (!capacity) return;
    if (!cloud_save_available()) { text[0] = 0; return; }
    read_status_file("mods-status", last_mods_time, text, capacity, "");
}

// The main-window tick is the only owner of the subprocess. The file service
// simply sets a flag after an actual save commit, with no network or disk work.
void cloud_save_tick(void) {
    if (!cloud_save_available()) return;
    uint64_t now = SDL_GetTicks();
    bool has_request = !process && atomic_load_explicit(&request, memory_order_acquire) != CLOUD_IDLE;
    if (!has_request && now - last_check < 200) return;
    last_check = now;
    if (process) {
        int result = plat_proc_wait(process, false);
        if (result != -1) {
            int done_action = process_action;
            bool was_auto = process_is_auto_push;
            process = 0;
            process_action = CLOUD_IDLE;
            process_is_auto_push = false;
            atomic_store_explicit(&active_action, CLOUD_IDLE, memory_order_release);
            if (done_action == CLOUD_SYNC_MODS) {
                format_local_time(last_mods_time, sizeof last_mods_time);
                last_mods_err = (result != 0);
            } else {
                format_local_time(last_save_time, sizeof last_save_time);
                last_save_err = (result != 0);
                if (done_action == CLOUD_DISCONNECT && result == 0) {
                    last_mods_time[0] = 0;
                    last_mods_err = false;
                }
            }
            if (result != 0 && was_auto) push_after = now + 60000;
        }
    }
    if (atomic_exchange(&dirty, false)) push_after = now + 2000;
    if (process && cloud_save_enabled() && marker("open-url")) {
        char path[2200], url[2048] = {0};
        state_path(path, sizeof path, "open-url");
        FILE *file = fopen(path, "rb");
        if (file) {
            size_t count = fread(url, 1, sizeof url - 1, file);
            fclose(file);
            delete_marker("open-url");
            const char *prefix = "http://127.0.0.1:53682/auth?state=";
            if (count && !strncmp(url, prefix, strlen(prefix)) && !strpbrk(url, "\r\n"))
                SDL_OpenURL(url);
        }
    }
    if (process) return;
    int action = atomic_exchange(&request, CLOUD_IDLE);
    if (action == CLOUD_DISCONNECT) {
        delete_marker("cancel-auth");
        process = spawn("disconnect");
        process_action = process ? CLOUD_DISCONNECT : CLOUD_IDLE;
        process_is_auto_push = false;
        atomic_store_explicit(&active_action, process_action, memory_order_release);
        return;
    }
    if (!cloud_save_enabled()) return;
    if (action == CLOUD_CONNECT) {
        delete_marker("open-url");
        delete_marker("cancel-auth");
        process = spawn("authorize");
        process_action = process ? CLOUD_CONNECT : CLOUD_IDLE;
        process_is_auto_push = false;
    } else if (action == CLOUD_SYNC) {
        process = spawn("manual");
        process_action = process ? CLOUD_SYNC : CLOUD_IDLE;
        process_is_auto_push = false;
    } else if (action == CLOUD_RESOLVE_LOCAL) {
        process = spawn("resolve-local");
        process_action = process ? CLOUD_RESOLVE_LOCAL : CLOUD_IDLE;
        process_is_auto_push = false;
    } else if (action == CLOUD_SYNC_MODS && cloud_save_mods_available()) {
        process = spawn("sync-mods");
        process_action = process ? CLOUD_SYNC_MODS : CLOUD_IDLE;
        process_is_auto_push = false;
    } else if (push_after && now >= push_after) {
        process = spawn("push");
        process_action = process ? CLOUD_SYNC : CLOUD_IDLE;
        process_is_auto_push = process != 0;
        push_after = process ? 0 : now + 60000;
    }
    atomic_store_explicit(&active_action, process_action, memory_order_release);
}
