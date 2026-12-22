// GitHub release update check shared between launcher.mm and menu.mm.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ENGAGE_VERSION "1.1.0"

// Starts the background update check once per process.
// Honors ENGAGE_UPDATE_CHECK=0 and LARECOMP_NO_UPDATE_CHECK=1.
void rt_update_check_start(void);

// Returns true if a newer release tag than ENGAGE_VERSION was found.
// If non-NULL, writes the tag and release page URL into the provided buffers.
bool rt_update_available(char *tag, size_t tag_cap, char *url, size_t url_cap);

#ifdef __cplusplus
}
#endif
