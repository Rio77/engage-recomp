// Cobalt as one more module (runtime/hle/cobalt.h): found among the mods, loaded when the mods library has its code,
// with the host serving the few SDK functions it needs and the game doesn't (its TCP logger's sockets: there is no
// network here; the game's version; its error dialog).
#include "cobalt.h"

#include <dirent.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#include <time.h>

#include "../hle.h"
#include "../modlib.h"
#include "../paths.h"
#include "../rt.h"
#include "skyline.h"

static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

bool cobalt_find(const char *mods_dir, char *out, size_t out_size) {
    DIR *d = opendir(mods_dir);
    if (!d) return false;
    char best[1024] = "";
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;  // (".", "..", and mods switched off)
        char p[1024];
        snprintf(p, sizeof p, "%s/%s/%s", mods_dir, e->d_name, COBALT_TITLE_EXEFS);
        if (is_file(p) && (!best[0] || strcmp(p, best) < 0)) snprintf(best, sizeof best, "%s", p);  // (stable choice)
    }
    closedir(d);
    if (!best[0]) return false;
    snprintf(out, out_size, "%s", best);
    return true;
}

static bool nso_build_id(const char *path, char out[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t h[0x60];
    bool ok = fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h, "NSO0", 4);
    fclose(f);
    if (!ok) return false;
    int n = 32;
    while (n > 0 && h[0x40 + n - 1] == 0) n--;
    for (int i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", h[0x40 + i]);
    out[2 * n] = 0;
    return true;
}

static bool enabled(void) {
    const char *e = getenv("ENGAGE_COBALT");
    return !e || strcmp(e, "0") != 0;
}

static bool g_loaded;  // this boot
static char g_mod_dir[1024];  // folder holding Cobalt's release (for engage/cobalt/cache.lut fallback)

// Engage SDK's __nnmusl_CreateThread start wrapper (sdk+0x569118) uses guest setjmp/longjmp across pthread_exit
// (landing at sdk+0x569160, mid-function). Rust std::thread::spawn (Cobalt's updater, plugins) uses pthreads and
// hits that longjmp when a thread returns; catch it with a host setjmp so the thread unwinds cleanly to nn::os.
static __thread jmp_buf g_pthread_exit_jmp;
static __thread bool g_pthread_exit_armed;

static void nnmusl_thread_exit_landing(Cpu *c) {
    if (!g_pthread_exit_armed) FATAL("[cobalt] unexpected pthread_exit landing at %llx\n", (unsigned long long)c->pc);
    uint64_t sp = c->sp;
    c->x[20] = LD64(sp + 0x10);
    c->x[19] = LD64(sp + 0x18);
    c->x[29] = LD64(sp + 0x00);
    c->x[30] = LD64(sp + 0x08);
    c->sp = sp + 0x20;
    g_pthread_exit_armed = false;
    longjmp(g_pthread_exit_jmp, 1);
}

static void nnmusl_thread_start_wrapper(Cpu *c) {
    uint64_t start = g_modules[1].base + 0x569118ull;
    HostFn orig = dispatch_lookup(start);
    if (!orig) FATAL("[cobalt] missing sdk __nnmusl_CreateThread start at %llx\n", (unsigned long long)start);
    g_pthread_exit_armed = true;
    if (!setjmp(g_pthread_exit_jmp)) orig(c);
    g_pthread_exit_armed = false;
}

static uint64_t g_pthread_fix_addrs[2];

static void install_sdk_pthread_exit_fix(void) {
    if (g_nmodules < 2 || strcmp(g_modules[1].build_id, "56ec24747ec9e7f19b3efb062483a19d1da091a8")) return;
    g_pthread_fix_addrs[0] = g_modules[1].base + 0x569118ull;
    g_pthread_fix_addrs[1] = g_modules[1].base + 0x569160ull;
    hle_override(g_pthread_fix_addrs[0], nnmusl_thread_start_wrapper, "__nnmusl_ThreadStart");
    hle_override(g_pthread_fix_addrs[1], nnmusl_thread_exit_landing, "__nnmusl_ThreadExitLanding");
}

bool cobalt_is_loaded(void) { return g_loaded; }

bool cobalt_load(void) {
    char mods[1100], path[1200], id[65];
    g_loaded = false;
    g_mod_dir[0] = 0;
    snprintf(mods, sizeof mods, "%s/mods", rt_data_root());
    if (!cobalt_find(mods, path, sizeof path)) return false;
    if (!enabled()) { LOG("[cobalt] %s: not loaded (ENGAGE_COBALT=0)\n", path); return false; }
    if (!nso_build_id(path, id)) { LOG("[cobalt] %s: not an NSO\n", path); return false; }
    const ModLibModule *mm = modlib_load() ? modlib_module("subsdk9") : NULL;
    if (!mm || strcmp(mm->build_id, id) || mm->base != COBALT_BASE) {
        LOG("[cobalt] %s (build %.16s): its code isn't compiled in (%s): not loaded\n", path, id,
            !mm ? "no mods library" : "the mods library has another build");
        return false;
    }
    loader_add_module("subsdk9", path, COBALT_BASE);
    install_sdk_pthread_exit_fix();
    // Extract <mods>/<CobaltFolder> from <mods>/<CobaltFolder>/atmosphere/contents/.../exefs/subsdk9
    const char *tail = strstr(path, "/" COBALT_TITLE_EXEFS);
    if (tail && (size_t)(tail - path) < sizeof g_mod_dir) {
        memcpy(g_mod_dir, path, (size_t)(tail - path));
        g_mod_dir[tail - path] = 0;
    }
    LOG("[cobalt] loaded %s\n", path);
    g_loaded = true;
    return true;
}

static bool has_prefix_ci(const char *s, const char *prefix) {
    size_t n = strlen(prefix);
    if (strncasecmp(s, prefix, n) != 0) return false;
    return s[n] == 0 || s[n] == '/';
}

bool cobalt_sd_path(const char *data_root, const char *sd_path, char *out, size_t out_size) {
    const char *env = getenv("ENGAGE_COBALT_SD");
    if (env && !strcmp(env, "0")) return false;
    if (!data_root || !*data_root || !sd_path) return false;
    while (*sd_path == '/') sd_path++;
    if (has_prefix_ci(sd_path, "engage/mods")) {
        const char *rest = sd_path + 11;  // "" or "/..."
        snprintf(out, out_size, "%s/mods%s", data_root, rest);
        return true;
    }
    if (has_prefix_ci(sd_path, "engage") || has_prefix_ci(sd_path, "engage_patches")) {
        snprintf(out, out_size, "%s/cobalt-sd/%s", data_root, sd_path);
        // Fallback for cache.lut shipped inside Cobalt's extracted release zip under mods/<Cobalt>/
        if (!strcasecmp(sd_path, "engage/cobalt/cache.lut") && !is_file(out)) {
            char alt[1200];
            if (g_mod_dir[0]) {
                snprintf(alt, sizeof alt, "%s/engage/cobalt/cache.lut", g_mod_dir);
                if (is_file(alt)) { snprintf(out, out_size, "%s", alt); return true; }
            }
            char mods[1100], subsdk[1200];
            snprintf(mods, sizeof mods, "%s/mods", data_root);
            if (cobalt_find(mods, subsdk, sizeof subsdk)) {
                char *tail = strstr(subsdk, "/" COBALT_TITLE_EXEFS);
                if (tail) {
                    *tail = 0;
                    snprintf(alt, sizeof alt, "%s/engage/cobalt/cache.lut", subsdk);
                    if (is_file(alt)) { snprintf(out, out_size, "%s", alt); return true; }
                }
            }
        }
        return true;
    }
    return false;
}

// The rtld stand-in: mapped once (it stays across reboots, outside the guest window), shown while Cobalt is loaded.
// Its code starts as a module's: an instruction, then MOD0's offset (exlaunch reads it), then MOD0.
uint64_t cobalt_fake_rtld(void) {
    static uint64_t base;
    static bool tried;
    if (!g_loaded) return 0;
    if (!tried) {
        tried = true;
        size_t size = COBALT_RTLD_TEXT + COBALT_RTLD_RO + COBALT_RTLD_DATA;
#ifdef _WIN32
        void *p = VirtualAlloc((void *)(uintptr_t)COBALT_RTLD_BASE, size,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if ((uintptr_t)p != COBALT_RTLD_BASE) {
            if (p) VirtualFree(p, 0, MEM_RELEASE);
#else
        void *p = mmap((void *)(uintptr_t)COBALT_RTLD_BASE, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED || (uint64_t)(uintptr_t)p != COBALT_RTLD_BASE) {
            if (p != MAP_FAILED) munmap(p, size);
#endif
            LOG("[cobalt] no room for the rtld stand-in at %llx: Cobalt will look for the game in the wrong module\n",
                COBALT_RTLD_BASE);
            return 0;
        }
        uint32_t *text = p;
        text[0] = 0xD4200000;  // brk #0
        text[1] = 8;           // MOD0 at +8
        memcpy(&text[2], "MOD0", 4);
        base = COBALT_RTLD_BASE;
    }
    return base;
}

RT_ON_RESET(cobalt_reset) {
    for (int i = 0; i < 2; i++) {
        if (g_pthread_fix_addrs[i]) {
            hle_override_remove(g_pthread_fix_addrs[i]);
            g_pthread_fix_addrs[i] = 0;
        }
    }
    g_loaded = false;
    g_mod_dir[0] = 0;
    skyline_reset();
}

// ---- the SDK functions Cobalt imports that the host serves (its own: the game keeps its SDK's)
static int next_fd = 3;
static void socket_initialize(Cpu *c) { c->x[0] = 0; }  // Result
static void socket_socket(Cpu *c) { c->x[0] = (uint64_t)(int64_t)__atomic_fetch_add(&next_fd, 1, __ATOMIC_RELAXED); }
static void socket_ok(Cpu *c) { c->x[0] = 0; }                                   // int 0
static void socket_fail(Cpu *c) { c->x[0] = (uint64_t)(int64_t)-1; }            // int -1
static void socket_send(Cpu *c) { c->x[0] = c->x[2]; }                          // all sent
static void addrinfo_fail(Cpu *c) { c->x[0] = 4; }                              // EAI_FAIL
static void nothing(Cpu *c) { (void)c; }
// The logger's thread waits for a client to connect (none will: no network), as on a Switch nobody connects to.
static void socket_accept(Cpu *c) {
    static int said;
    if (!said++) LOG("[cobalt] its log server waits on port 6969 (no network here: its log goes to this log)\n");
    for (;;) {
        struct timespec ts = {0, 50000000};
        nanosleep(&ts, NULL);
        rt_unwind_point();  // (a reboot stops the thread)
    }
    (void)c;
}
static void display_version(Cpu *c) {  // nn::oe::DisplayVersion: char[16]
    char *v = (char *)(uintptr_t)c->x[0];
    memset(v, 0, 16);
    memcpy(v, "2.0.0", 5);
}
// nn::err::ApplicationErrorArg(code, dialog message, fullscreen message, language): Cobalt's error dialog, logged.
static void error_arg(Cpu *c) {
    LOG("[cobalt] error %u: %s\n%s\n", (unsigned)c->x[1], c->x[2] ? (const char *)(uintptr_t)c->x[2] : "",
        c->x[3] ? (const char *)(uintptr_t)c->x[3] : "");
}

static const struct { const char *name; void (*fn)(Cpu *); } imports[] = {
    {"_ZN2nn6socket10InitializeEPvmmi", socket_initialize},
    {"_ZN2nn6socket10InitializeERKNS0_6ConfigE", socket_initialize},
    {"_ZN2nn6socket6SocketEiii", socket_socket},
    {"nnsocketSetSockOpt", socket_ok},
    {"nnsocketBind", socket_ok},
    {"nnsocketListen", socket_ok},
    {"_ZN2nn6socket5FcntlEiiz", socket_ok},
    {"_ZN2nn6socket5CloseEi", socket_ok},
    {"_ZN2nn6socket4PollEPNS0_6PollFdEmi", socket_ok},
    {"_ZN2nn6socket4RecvEiPvmi", socket_ok},
    {"_ZN2nn6socket12GetLastErrorEv", socket_ok},
    {"_ZN2nn6socket6AcceptEiP8sockaddrPj", socket_accept},
    {"_ZN2nn6socket7ConnectEiPKNS0_8SockAddrEj", socket_fail},
    {"nnsocketSend", socket_send},
    {"nnsocketGetAddrInfo", addrinfo_fail},
    {"nnsocketFreeAddrInfo", nothing},
    {"_ZN2nn2oe17GetDisplayVersionEPNS0_14DisplayVersionE", display_version},
    {"_ZN2nn3err19ApplicationErrorArgC2EjPKcS3_RKNS_8settings12LanguageCodeE", error_arg},
    {"_ZN2nn3err20ShowApplicationErrorERKNS0_19ApplicationErrorArgE", nothing},
};

void (*cobalt_import(const char *name))(Cpu *c) {
    for (unsigned i = 0; i < sizeof imports / sizeof *imports; i++)
        if (!strcmp(imports[i].name, name)) return imports[i].fn;
    return NULL;
}
