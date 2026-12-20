# Sistema de guardado en la nube (OneDrive Cloud Save)

Documentación técnica y de uso del sistema multiplataforma **Cloud Save** de **Engage Recomp** (Linux / Steam Deck y Windows 11 x64).

---

## 1. Visión general y arquitectura

El sistema sincroniza las partidas guardadas y, bajo demanda, los mods y cheats entre dispositivos usando tu cuenta personal de **Microsoft OneDrive**, sin servidores intermedios ni dependencias de la hora del reloj del sistema.

Se divide en tres capas:

1. **Integración en el runtime (`runtime/cloud_save.h`, `runtime/cloud_save.c`):**
   - Gestiona el ciclo de vida en arranque (`cloud_save_boot`), bucle principal (`cloud_save_tick`), commits de guardado (`cloud_save_committed`) y cierre limpio (`cloud_save_shutdown`).
   - Lanza el worker como proceso hijo y nunca realiza trabajo de red ni de disco bloqueante en el hilo de servicio de archivos.
2. **Interfaz en el menú (`runtime/ui/menu.mm`):**
   - Pestaña **F1 → Cloud Save** con estado en tiempo real, marca horaria local (`[HH:MM:SS]`), indicadores de actividad y modales de confirmación para conflictos, restauración y desconexión.
3. **Worker y transporte (`tools/cloud-save/src/` + `rclone`):**
   - Binario Rust `engage-cloud-save` (`engage-cloud-save.exe` en Windows) ubicado junto al ejecutable principal.
   - Usa `rclone` (`rclone.exe` en Windows) empaquetado junto al worker para autenticarse vía OAuth (`Files.ReadWrite offline_access`, callback local en `http://127.0.0.1:53682/auth`) y transferir revisiones a OneDrive.

---

## 2. Sincronización de partidas

### Ranuras cubiertas

Se sincronizan únicamente los **13 archivos válidos** de *Fire Emblem Engage* dentro de `<data_root>/save/save_0/` (`SLOTS` en `tools/cloud-save/src/lib.rs`):

- `Auto`
- `Global`
- `Temporary`
- `Manual0` a `Manual9`

Límites de seguridad por snapshot:
- Tamaño máximo de datos de guardado: **16 MiB** (`MAX_SAVE_BYTES`).
- Tamaño máximo de carga serializada en red: **24 MiB** (`MAX_WIRE_BYTES`).
- Se rechazan enlaces simbólicos (`symlink` / reparse points) y nombres de archivo fuera de `SLOTS`.

### Historial por ancestría (sin depender del reloj)

Cada subida crea una revisión inmutable identificada por su hash SHA-256 (`Revision`), registrando qué revisiones anteriores (`parents`) son sus ancestros. En `<data_root>/.cloud-save/checkpoint-onedrive.json` se guarda el último punto sincronizado en el dispositivo.

Al sincronizar (`boot`, `manual` o `push`):
- **Solo avanzó este dispositivo:** sube una nueva revisión con el checkpoint actual como padre.
- **Solo avanzó la nube:** descarga la cabeza remota, valida los slots y aplica la actualización de forma atómica.
- **Divergencia sin conexión (conflicto):** si ambos equipos modificaron partidas por separado, no se sobrescribe nada automáticamente; se marca `.cloud-save/conflict` y se ofrece resolución guiada en **F1 → Cloud Save**.

### Ciclo de ejecución

| Momento | Comportamiento |
| --- | --- |
| **Arranque (`cloud_save_boot`)** | Ejecuta `engage-cloud-save boot` de forma síncrona antes de abrir la partida si está habilitado o si hay una restauración/recuperación pendiente. |
| **Guardado en juego (`cloud_save_committed`)** | El servicio de archivos marca `dirty`; tras **2000 ms** sin nuevos cambios, `cloud_save_tick` lanza `push` en segundo plano. Si una subida automática falla, reintenta a los **60000 ms**. |
| **Sincronización manual (`Sync now`)** | Lanza `manual` desde **F1 → Cloud Save** mostrando `"Syncing..."` mientras corre y el resultado con hora local al terminar. |
| **Cierre (`cloud_save_shutdown`)** | Espera hasta `ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS` (**25000 ms** por defecto) bombeando eventos SDL (`SDL_PumpEvents`) para finalizar subidas pendientes sin congelar el sistema. Si vence el tiempo, cancela la espera y reanuda en el próximo arranque. |

---

## 3. Respaldos locales y resolución de conflictos

### Respaldos de partidas

Antes de reemplazar `save/save_0/` por una descarga de la nube o una restauración (`tools/cloud-save/src/restore.rs`):
1. Se escribe la copia descargada en staging y se valida completamente (`validate_files`).
2. La carpeta `save/save_0/` actual se mueve a `save/.engage-cloud/backups/<timestamp>-<nn>`.
3. Se conserva un máximo de **15 respaldos locales** (`MAX_LOCAL_BACKUPS = 15`), podando automáticamente los más antiguos.
4. Un marcador `save/.engage-cloud/restore-in-progress` permite recuperación automática (`recover`) en el siguiente arranque si ocurrió un corte durante el intercambio de directorios.

### Opciones en **F1 → Cloud Save**

- **Cloud Save (interruptor):** activa o desactiva la sincronización (`enabled`).
- **Connect OneDrive:** genera la URL OAuth local (`http://127.0.0.1:53682/auth?state=...`) y abre el navegador con `SDL_OpenURL`. *En Steam Deck conviene completar la primera vinculación desde Modo Escritorio.*
- **Sync now:** fuerza sincronización manual bidireccional.
- **Keep this device's save** *(visible ante conflicto)*: sube la copia local como nueva cabeza y archiva las cabezas divergentes en OneDrive sin eliminarlas (`resolve-local`).
- **Use cloud save** *(visible ante conflicto)*: solicita aplicar la versión de la nube al reiniciar (`resolve-cloud-requested`).
- **Restore latest backup:** restaura el respaldo local más reciente en `save/.engage-cloud/backups/` al reiniciar (`restore-requested`).
- **Disconnect OneDrive:** elimina la configuración privada de `rclone` para desvincular o cambiar de cuenta (`disconnect`).

---

## 4. Sincronización bajo demanda de Mods y Cheats

El botón **Sync mods & cheats** en **F1 → Cloud Save** ejecuta `sync-mods` (`tools/cloud-save/src/mods.rs` y `onedrive.rs`).

### Reglas de unión aditiva

- **No borra nada local ni remoto:** solo sube lo que falta en la nube y descarga lo que falta en el equipo local.
- **Respeta el estado activo/desactivado local:** identifica cada mod por su nombre canónico sin el punto inicial (`canonical_mod_name`, por ejemplo `.MiMod` y `MiMod` corresponden al mismo mod `MiMod`). Si un mod está desactivado localmente con `.`, conserva su prefijo `.` en ese equipo.
- **Descarga atómica:** los mods descargados se preparan en un directorio temporal antes de moverse a `mods/`.
- **Filtrado y validación:** ignora archivos basura de SO (`.DS_Store`, `__MACOSX`, `Thumbs.db`, `desktop.ini`) y rechaza rutas relativas inválidas, symlinks o nombres reservados de Windows.
- **Fusión de `cheats.txt`:** combina secciones `[Nombre]` faltantes entre local y nube normalizando saltos de línea, y guarda hasta **5 respaldos previos** (`MAX_CHEAT_BACKUPS = 5`) en `.cloud-save/mods-backups/`.

### Límites de `sync-mods`

- Tamaño máximo por archivo de mod: **256 MiB** (`MAX_MOD_FILE_BYTES`)
- Tamaño total máximo de la biblioteca de mods: **2 GiB** (`MAX_MODS_TOTAL_BYTES`)
- Cantidad máxima de archivos en `mods/`: **20,000** (`MAX_MODS_FILES`)
- Tamaño máximo de `cheats.txt`: **4 MiB** (`MAX_CHEATS_TXT_BYTES`)

---

## 5. Rutas locales, remotas y seguridad de credenciales

### En OneDrive

- Partidas: `GameSaves/Engage-Recomp/v1`
- Biblioteca de mods y cheats: `GameSaves/Engage-Recomp/mods-v1/library` y `GameSaves/Engage-Recomp/mods-v1/cheats.txt`

### En el equipo local

- **Estado del worker (`<data_root>/.cloud-save/`):**
  - `enabled`, `onedrive-connected`, `onedrive-id`, `checkpoint-onedrive.json`, `status`, `mods-status`, `conflict`, `worker.lock`, `mods-backups/`.
- **Credenciales OAuth de `rclone` (fuera de `<data_root>`):**
  - **Linux / Steam Deck:** `$XDG_CONFIG_HOME/EngageRecomp/cloud-save/<onedrive-id>.conf` (por defecto `~/.config/EngageRecomp/cloud-save/<onedrive-id>.conf`, directorio con permisos `0700`).
  - **Windows:** `%LOCALAPPDATA%\EngageRecomp\cloud-save\<onedrive-id>.conf`.

El worker limpia cualquier variable `RCLONE_*` heredada del entorno y ejecuta `rclone` siempre con `--config <archivo> --ask-password=false`.

---

## 6. Variables de entorno y CLI

### Interruptores A/B y variables de entorno

| Variable | Efecto |
| --- | --- |
| `ENGAGE_CLOUD_SAVE=0` | Desactiva por completo la inicialización de Cloud Save al arrancar. |
| `ENGAGE_CLOUD_MODS=0` | Deshabilita y oculta la sincronización de mods y cheats (`cloud_save_mods_available`). |
| `ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS` | Tiempo máximo en milisegundos para esperar subidas pendientes al cerrar (`25000` por defecto; `0` omite la espera). |

Además, `cloud_save_boot()` se omite automáticamente en corridas aisladas o de prueba cuando están presentes `LARECOMP_SAVE_DIR`, `ENGAGE_COBALT_PROBE` o `ENGAGE_TEST_INPUT_FILE`.

### Interfaz CLI del worker

Uso directo:

```text
engage-cloud-save <accion> <data_root>
```

Acciones soportadas (`tools/cloud-save/src/main.rs`):
- `authorize` — inicia flujo OAuth de OneDrive en navegador.
- `disconnect` — elimina la configuración OAuth local.
- `boot` — ejecuta restauración/resolución pendiente o sincronización inicial.
- `push` — sube cambios locales tras commit o antes de cerrar.
- `manual` — sincronización manual completa desde el menú.
- `resolve-local` — resuelve conflicto conservando la copia local.
- `sync-mods` — sincronización aditiva de `mods/` y `cheats.txt`.
