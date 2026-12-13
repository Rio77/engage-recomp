#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif
void cloud_save_boot(void);
void cloud_save_tick(void);
void cloud_save_shutdown(void);
void cloud_save_committed(void);
bool cloud_save_available(void);
bool cloud_save_enabled(void);
bool cloud_save_connected(void);
bool cloud_save_has_conflict(void);
bool cloud_save_enable(bool enabled);
void cloud_save_status(char *text, size_t capacity);
bool cloud_save_last_error(void);
bool cloud_save_busy(void);
int cloud_save_busy_kind(void);  // 0=idle, 1=connect, 2=sync, 3=disconnect, 4=resolve_local, 5=sync_mods
void cloud_save_activity(char *text, size_t capacity);
void cloud_save_connect(void);
void cloud_save_disconnect(void);
void cloud_save_sync_now(void);
void cloud_save_resolve_local(void);
bool cloud_save_request_restore(void);
bool cloud_save_request_resolve_cloud(void);
bool cloud_save_mods_available(void);
void cloud_save_sync_mods_now(void);
void cloud_save_mods_status(char *text, size_t capacity);
bool cloud_save_mods_last_error(void);
#ifdef __cplusplus
}
#endif
