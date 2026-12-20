// Lightweight bilingual UI helper (English / Spanish) for F1 menu and controls editor.
// Honors ENGAGE_MENU_LANG=es|en (A/B toggle), otherwise follows settings_language().
#pragma once
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif
#include "../settings.h"
#ifdef __cplusplus
}
#endif

static inline bool ui_is_spanish(void) {
    const char *env = getenv("ENGAGE_MENU_LANG");
    if (env && *env) {
        if (env[0] == 'e' && env[1] == 's') return true;
        if (env[0] == 'e' && env[1] == 'n') return false;
    }
    const char *lang = settings_language();
    return lang && lang[0] == 'e' && lang[1] == 's';
}

static inline const char *T(const char *en, const char *es) {
    return ui_is_spanish() ? es : en;
}
