// The eShop does not exist here: every nn::ec::ShowShop* the game imports (title screen "Contenido adicional", ...) must
// come back at once as if nothing had been done. Their SDK code waits forever for a library applet.
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <string.h>
#include "../runtime/hle.h"

extern const HleImplEntry __start_hle_impls[] __attribute__((weak)), __stop_hle_impls[] __attribute__((weak));  // (no entry, no section)

static const char *const imports[] = {  // main's dynamic symbols
    "_ZN2nn2ec19ShowShopProductListEPKNS0_5NsUidEiPKc",
    "_ZN2nn2ec19ShowShopProductListEPKNS0_5NsUidEiPKcRKNS_7account10UserHandleE",
    "_ZN2nn2ec22ShowShopEnterCodeSceneERKNS_7account10UserHandleE",
    "_ZN2nn2ec22ShowShopEnterCodeSceneEv",
    "_ZN2nn2ec22ShowShopProductDetailsENS0_5NsUidE",
    "_ZN2nn2ec22ShowShopProductDetailsENS0_5NsUidERKNS_7account10UserHandleE",
    "_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdE",
    "_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdERKNS_7account10UserHandleE",
    "_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdE",
    "_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdERKNS0_8CourseIdE",
    "_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdERKNS0_8CourseIdERKNS_7account10UserHandleE",
    "_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdERKNS_7account10UserHandleE",
    "_ZN2nn2ec26ShowShopConsumableItemListENS_13ApplicationIdE",
    "_ZN2nn2ec26ShowShopConsumableItemListENS_13ApplicationIdERKNS_7account10UserHandleE",
    "_ZN2nn2ec28ShowShopConsumableItemDetailENS_13ApplicationIdERKNS0_12ConsumableIdENS0_5NsUidE",
    "_ZN2nn2ec28ShowShopConsumableItemDetailENS_13ApplicationIdERKNS0_12ConsumableIdENS0_5NsUidERKNS_7account10UserHandleE",
    "_ZN2nn2ec30ShowShopApplicationInformationENS_13ApplicationIdE",
    "_ZN2nn2ec30ShowShopApplicationInformationENS_13ApplicationIdERKNS_7account10UserHandleE",
};

int main(void) {
    int failed = 0;
    for (unsigned i = 0; i < sizeof imports / sizeof *imports; i++) {
        HostFn fn = NULL;
        for (const HleImplEntry *p = __start_hle_impls; p < __stop_hle_impls; p++)
            if (!strcmp(p->name, imports[i])) fn = p->fn;
        if (!fn) { fprintf(stderr, "not handled: %s\n", imports[i]); failed++; continue; }
        static Cpu c, before;
        for (unsigned r = 0; r < 31; r++) c.x[r] = 0x1111111111111111ull * (r % 15 + 1);
        c.sp = 0x7123456780ull;
        before = c;
        fn(&c);
        if (memcmp(&c, &before, sizeof c)) { fprintf(stderr, "changed the guest state: %s\n", imports[i]); failed++; }
    }
    if (failed) return 1;
    puts("eshop: ok");
    return 0;
}
