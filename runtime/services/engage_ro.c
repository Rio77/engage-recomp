#include <string.h>

#include "hle.h"
#include "ipc.h"
#include "modlib.h"

static void bind_slot(const char *name, const void *slot) {
    uint64_t address = loader_find_symbol(name);
    if (!address) FATAL("Engage loader symbol %s is missing\n", name);
    ST64(address, (uintptr_t)slot);
}

static void *empty_module_list(void) {
    uint64_t *list = hle_alloc(2 * sizeof *list);
    list[0] = list[1] = (uintptr_t)list;
    return list;
}

void engage_ro_boot(void) {
    bind_slot("_ZN2nn2ro6detail15g_pAutoLoadListE", empty_module_list());
    bind_slot("_ZN2nn2ro6detail17g_pManualLoadListE", empty_module_list());
    bind_slot("_ZN2nn2ro6detail34g_pLookupGlobalAutoFunctionPointerE", hle_alloc(8));
    bind_slot("_ZN2nn2ro6detail36g_pLookupGlobalManualFunctionPointerE", hle_alloc(8));
    bind_slot("_ZN2nn2ro6detail14g_pRoDebugFlagE", hle_alloc(8));
}

HLE_FUNC("_ZN2nn2ro12LookupSymbolEPmPKc", engage_lookup_symbol) {
    uint64_t address = loader_find_symbol((const char *)(uintptr_t)c->x[1]);
    if (address) ST64(c->x[0], address);
    c->x[0] = address ? RES_OK : MAKE_RESULT(22, 5);
}

static bool nro_build_id_from_mem(const uint8_t *raw, char out[65]) {
    if (!raw || memcmp(raw + 0x10, "NRO0", 4) != 0) return false;
    int n = 32;
    while (n > 0 && raw[0x40 + n - 1] == 0) n--;
    for (int i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", raw[0x40 + i]);
    out[2 * n] = 0;
    return true;
}

HLE_FUNC("_ZN2nn2ro10LoadModuleEPNS0_6ModuleEPKvPvmi", engage_load_module) {
    uint64_t out_mod = c->x[0];
    const uint8_t *image = (const uint8_t *)(uintptr_t)c->x[1];
    char id[65];
    if (!nro_build_id_from_mem(image, id)) {
        LOG("[engage-ro] LoadModule: invalid NRO header\n");
        c->x[0] = MAKE_RESULT(22, 1025);
        return;
    }
    const ModLibModule *mm = modlib_load() ? modlib_module_by_build_id(id) : NULL;
    if (!mm) {
        LOG("[engage-ro] LoadModule: plugin NRO (build %.16s) not compiled in engagemods.so (needs rebuild)\n", id);
        c->x[0] = MAKE_RESULT(22, 5);
        return;
    }
    uint32_t nro_size = *(const uint32_t *)(image + 0x18);
    uint32_t nro_bss = *(const uint32_t *)(image + 0x38);
    Module *m = loader_add_nro(mm->name, image, nro_size, nro_bss, mm->base);
    ST64(out_mod, mm->base);  // nn::ro::Module begins with ModuleObject*: moves by value in Rust
    module_init(c, m);
    LOG("[engage-ro] loaded plugin %s (build %.16s) at %llx\n", mm->name, id, (unsigned long long)mm->base);
    c->x[0] = RES_OK;
}

HLE_FUNC("_ZN2nn2ro18LookupModuleSymbolEPmPKNS0_6ModuleEPKc", engage_lookup_module_symbol) {
    uint64_t out_addr = c->x[0];
    uint64_t mod_base = c->x[1] ? LD64(c->x[1]) : 0;
    const char *name = (const char *)(uintptr_t)c->x[2];
    uint64_t address = 0;
    for (int i = 0; i < g_nmodules; i++) {
        if (g_modules[i].base == mod_base) {
            address = loader_module_symbol(&g_modules[i], name);
            break;
        }
    }
    if (address) ST64(out_addr, address);
    c->x[0] = address ? RES_OK : MAKE_RESULT(22, 5);
}

SERVICE("ldr:ro", engage_ldr_ro) {
    (void)s;
    switch (req->cmd) {
    case 2:   // LoadNrr (nn::ro::RegisterModuleInfo)
    case 3:   // UnloadNrr (nn::ro::UnregisterModuleInfo)
    case 4:   // Initialize (attach this process to its loader session)
    case 10:  // LoadNrrEx
        return;
    default:
        LOG("[engage-ro] unsupported command %u\n", req->cmd);
        resp->result = MAKE_RESULT(1, 120);
        return;
    }
}
