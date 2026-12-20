# Engage Recomp

## 1.0.0

**English**

- **Unpacked AppImage & RecompLauncher support (`recomplauncher.json`, `install_core.py`, `app.py`, `release_kit.py`)**: supports running directly from an unpacked `APPDIR` without FUSE or storing a duplicate `.AppImage`, plus RecompLauncher integration (`--prepare --game=<folder>` and plain `Engage-Recomp-1.0.0-linux-x86_64.tar.gz`).
- **Smart shader preparation (`Makefile`, `runtime/main.c`, `app.py`, `tools/windows/install.py`)**: records `TRANSLATOR_ID` (`--print-translator-id`) and `vk_pipeline_uuid` so shader prep is skipped whenever neither the translator nor GPU driver changed (`ENGAGE_SMART_SHADERS=0` A/B toggle).
- **Windows installer parity (`tools/windows/install.py`, `build-kit.ps1`, `windows.rc`)**: in-place upgrades reusing `extracted/` and `build/` with incremental relinking, smart DLC & Cobalt detection, pruning old `runtime/<uuid>` folders, and `Fire Emblem Engage Recomp.lnk` shortcut naming (`ENGAGE_WIN_INPLACE_UPDATE=0` A/B toggle).
- **Bilingual `F1` menu & v1.0.0 polish (`ui_i18n.h`, `update_check.h`, `launcher.mm`, `controls_ui.mm`, `menu.mm`)**: automatic English/Spanish UI (`ENGAGE_MENU_LANG=en|es` toggle), real GitHub update checker targeting `Rio77/engage-recomp` (`ENGAGE_UPDATE_CHECK=0` toggle), and cleanup of residual `Three Houses` / `LASRecomp` strings.
- **Controller presets & quick actions (`input_bind.h`, `bindings.c`, `menu.mm`)**: instant Nintendo ↔ Xbox face button layout presets (`bind_face_preset` / `bind_apply_face_preset`) and button glyph selector under **F1 → Controls**, quick **Open mods folder** / **Open saves folder** buttons, and async **Install / Check / Update Cobalt** inside **F1 → Cobalt** (`ENGAGE_COBALT_ONLINE=0` toggle).
- **Steam Deck custom artwork & auto-register (`docs/steam-art/`, `tools/linux/steam_register.py`)**: custom transparent `logo.png`, `hero_1920x620.png`, `wide_920x430.png`, `capsule_600x900.png`, and `icon.png`, plus binary VDF `shortcuts.vdf` registration and `config/grid/` copy (`--register-steam`, `ENGAGE_STEAM_ART=0` toggle).
- **Documentation & screenshots**: added `docs/screenshots/` gallery to `README.md` / `LEEME.md` and `docs/CLOUD-SAVE.md`.

**Español**

- **Soporte de AppImages desempaquetados y RecompLauncher (`recomplauncher.json`, `install_core.py`, `app.py`, `release_kit.py`)**: permite ejecutar directamente desde `APPDIR` sin FUSE ni duplicar el `.AppImage`, además de integrar RecompLauncher (`--prepare --game=<carpeta>` y `Engage-Recomp-1.0.0-linux-x86_64.tar.gz`).
- **Preparación inteligente de shaders (`Makefile`, `runtime/main.c`, `app.py`, `tools/windows/install.py`)**: registra `TRANSLATOR_ID` (`--print-translator-id`) y `vk_pipeline_uuid` para omitir repreparaciones cuando ni el traductor ni el driver cambiaron (`ENGAGE_SMART_SHADERS=0`).
- **Paridad del instalador en Windows (`tools/windows/install.py`, `build-kit.ps1`, `windows.rc`)**: actualizaciones en el lugar reutilizando `extracted/` y `build/` con relink incremental, detección inteligente de DLC y Cobalt, limpieza de `runtime/<uuid>` antiguos y acceso directo `Fire Emblem Engage Recomp.lnk` (`ENGAGE_WIN_INPLACE_UPDATE=0`).
- **Menú `F1` bilingüe y pulido 1.0.0 (`ui_i18n.h`, `update_check.h`, `launcher.mm`, `controls_ui.mm`, `menu.mm`)**: interfaz automática en español/inglés (`ENGAGE_MENU_LANG=es|en`), comprobador real de actualizaciones hacia `Rio77/engage-recomp` (`ENGAGE_UPDATE_CHECK=0`) y limpieza de cadenas heredadas.
- **Presets de mando y acciones rápidas (`input_bind.h`, `bindings.c`, `menu.mm`)**: presets Nintendo ↔ Xbox (`bind_face_preset` / `bind_apply_face_preset`) y selector de iconos en **F1 → Controles**, botones **Abrir carpeta de mods** / **Abrir carpeta de partidas** y gestor **Instalar / Comprobar / Actualizar Cobalt** en **F1 → Cobalt** (`ENGAGE_COBALT_ONLINE=0`).
- **Artwork personalizado y registro en Steam Deck (`docs/steam-art/`, `tools/linux/steam_register.py`)**: incluye `logo.png` transparente, `hero_1920x620.png`, `wide_920x430.png`, `capsule_600x900.png` e `icon.png`, junto con registro automático en `shortcuts.vdf` y copia a `config/grid/` (`--register-steam`, `ENGAGE_STEAM_ART=0`).
- **Documentación y capturas**: galería `docs/screenshots/` en `README.md` / `LEEME.md` y documentación `docs/CLOUD-SAVE.md`.

## 0.3.12

**English**

- **Unified Windows x64 port on `main` & shared 30–120 FPS options**: merged Windows 11 x64 Vulkan runtime/installer (`Install Engage.exe`, console-free `Play Engage.exe` with native Win32 C determinate percentage progress window `engage-progress.exe` + `ENGAGE_REBUILD_NO_UI=1` toggle and default-enabled Cobalt installation prompt, multi-size `engage.ico` + `icon.png` window/taskbar branding, decoupled Windows import-library `link_key` for fast incremental relinks without full 1,530-unit recompiles, **30 / 60 / 75 / 90 / 120 FPS** modes in `F1 → Video → Frame rate` unified across both Linux/Steam Deck and Windows, `open_cobalt_readonly` + `fs_release_mod_handles` / `fs_remap_mod_handles` so RomFS mods toggle cleanly without `Win32 error 5` locks, Maxwell compute/descriptor and WSI stall fixes, portable CI workflow, and `package.py` / `build-kit.ps1` LGPL kit packaging).
- **Cross-platform OneDrive Cloud Save (`tools/cloud-save`, `runtime/cloud_save.c`, `menu.mm`)**: personal OneDrive cloud sync via `rclone` with content-addressed ancestry tracking across Linux/Steam Deck and Windows.
  - Supports all 13 Engage save files (`Auto`, `Global`, `Temporary`, and `Manual0`–`Manual9`).
  - Automatic pre-overwrite local backup in `save/.engage-cloud/backups/` with automatic pruning retaining the 15 newest backups.
  - In-menu conflict resolution (**Keep this device's save** / **Use cloud save**, archiving extra heads remotely rather than deleting saves) and **Disconnect OneDrive** unlink action in **F1 → Cloud Save**.
  - Live in-menu feedback (`cloud_save.c`, `menu.mm`, `main.rs`): **Sync now** and **Sync mods & cheats** immediately show an active `"Syncing..."` state, disable duplicate concurrent triggers, and display a timestamped inline result (`Uploaded new save...` / `already up to date`).
  - On-demand Mods & Cheats Cloud Sync (`mods.rs`, `onedrive.rs`, `main.rs`, `cloud_save.c`, `menu.mm`): single **Sync mods & cheats** button under **F1 → Cloud Save** compares OneDrive (`mods-v1/library/` + `mods-v1/cheats.txt`) against local `mods/` and `cheats.txt`, uploads missing local items (preserving `.` disabled state locally by matching canonical names without leading dots), downloads missing cloud items atomically via temp staging, merges missing Atmosphere cheat sections (backing up up to 5 local copies in `.cloud-save/mods-backups/`), and honors `ENGAGE_CLOUD_MODS=0` A/B toggle.
  - Clean non-freezing exit path (`device.c`, `main.c`, `audio.c`, `cloud_save.c`): hides the game window, mutes and blocks new exit audio streams (`audio_mute_for_exit` / `g_audio_exiting`), serializes Vulkan teardown, and pumps SDL events during a bounded upload wait (`ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS`, default `25000` ms; `ENGAGE_CLOUD_SAVE=0` A/B toggle).
- **Linux packaging & notices**: updated `package_engage.sh` and `build_appimage.sh` to bundle `engage-cloud-save`, `rclone`, and `rclone-LICENSE.txt` into both AppImage and installer `licenses/`, updated `release_kit.py` `SHA256SUMS` to list only the installer tarball and corresponding-sources tarball, and updated `THIRD_PARTY.md`.

**Español**

- **Port de Windows x64 unificado en `main` y FPS 30–120 compartidos**: integra en la rama principal el runtime e instalador para Windows 11 x64 con Vulkan (`Install Engage.exe`, `Play Engage.exe` sin terminal con barra de progreso nativa Win32 en C con porcentaje `engage-progress.exe` + interruptor `ENGAGE_REBUILD_NO_UI=1` y Cobalt marcado por defecto, icono multi-tamaño `engage.ico` + `icon.png` en ventana y barra de tareas, `link_key` desacoplado de `_windows_build_key` para relink incremental rápido sin recompilar los 1.530 archivos C, modos de **30 / 60 / 75 / 90 / 120 FPS** en `F1 → Video → Frame rate` unificados en Linux/Steam Deck y Windows, `open_cobalt_readonly` y `fs_release_mod_handles` / `fs_remap_mod_handles` para alternar mods RomFS en caliente sin bloqueos `Win32 error 5`, fixes de descriptores Maxwell y WSI, CI portable y empaquetado LGPL con `package.py` / `build-kit.ps1`).
- **Cloud Save multiplataforma con OneDrive (`tools/cloud-save`, `runtime/cloud_save.c`, `menu.mm`)**: sincronización en tu OneDrive personal mediante `rclone` e historial por ancestría entre Linux/Steam Deck y Windows.
  - Soporta los 13 archivos de guardado de Engage (`Auto`, `Global`, `Temporary` y `Manual0`–`Manual9`).
  - Respaldo local automático previo en `save/.engage-cloud/backups/` con poda automática conservando los 15 más recientes.
  - Resolución de conflictos desde **F1 → Cloud Save** (**Keep this device's save** / **Use cloud save**, archivando ramas extra en la nube sin borrarlas) y botón **Disconnect OneDrive**.
  - Cierre limpio sin congelamientos (`device.c`, `main.c`, `audio.c`, `cloud_save.c`): oculta la ventana, silencia y bloquea nuevos streams de audio al salir (`audio_mute_for_exit` / `g_audio_exiting`), serializa Vulkan y bombea eventos SDL durante una espera acotada (`ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS`, `25000` ms por defecto; `ENGAGE_CLOUD_SAVE=0` para desactivar A/B).
  - Respuesta visual inmediata en el menú (`cloud_save.c`, `menu.mm`, `main.rs`): **Sync now** y **Sync mods & cheats** muestran estado activo (`"Syncing..."`), bloquean pulsaciones duplicadas y muestran el resultado exacto con marca horaria local.
  - Sincronización bajo demanda de Mods y Cheats (`mods.rs`, `onedrive.rs`, `main.rs`, `cloud_save.c`, `menu.mm`): botón único **Sync mods & cheats** en **F1 → Cloud Save** que compara OneDrive (`mods-v1/library/` y `mods-v1/cheats.txt`) contra `mods/` y `cheats.txt` locales, sube los que falten en la nube, descarga los que falten en local (respetando el prefijo `.` local sin borrar mods), fusiona secciones de `cheats.txt` respaldando hasta 5 copias locales en `.cloud-save/mods-backups/` y respeta el interruptor A/B `ENGAGE_CLOUD_MODS=0`.
- **Empaquetado Linux y licencias**: actualiza `package_engage.sh` y `build_appimage.sh` para incluir `engage-cloud-save`, `rclone` y `rclone-LICENSE.txt` en el AppImage y `licenses/`, ajusta `SHA256SUMS` en `release_kit.py` (solo paquete del instalador y fuentes correspondientes) y actualiza `THIRD_PARTY.md`.

## 0.3.11

**English**

- **Automatic in-place update installer (`install_core.py`, `app.py`)**: added `Installation.commit_in_place` and `_update_in_place` so running the installer against an existing Engage Recomp folder without `--exefs`/`--romfs` automatically reuses existing ExeFS/RomFS and game files without re-prompting for dumps or copying ~17 GiB of data, updates launchers/caches/shaders, and only triggers `_needs_post_install_rebuild` when `GAMELIB_ID`, active code patches, `--force`, or Cobalt setup requires recompiling `engagegame.so`/`engagemods.so`.
- **Smart official DLC detection (`app.py`)**: added `KNOWN_ENGAGE_DLCS` (`0100A6301214F001` Expansion Pass Waves 1–4 and `0100A6301214F002` Order of Heroes Item Set), `installed_dlc_ids`, `missing_known_dlcs`, and `merge_dlc_in_place` so updates skip the DLC prompt when all official DLCs are already installed and cleanly merge only missing DLCs when requested.
- **Smart Cobalt version detection & Steam shortcut name (`app.py`, `package_engage.sh`)**: added `.cobalt-release.json` metadata tracking + `KNOWN_COBALT_SUBSDK9_TAGS` (`v1.31.0`) and `installed_cobalt_tag` so `choose_cobalt` checks `Raytwo/Cobalt` latest tag and skips the prompt when already up to date or offline; updated `LAUNCHER_DISPLAY_NAME` and `.desktop` entries to `Fire Emblem: Engage Recomp`.
- **Unit tests (`tools/linux/test_in_place_update.py`, `test_cobalt_build.py`)**: added unit tests covering in-place commit, automatic update detection, missing vs. complete DLC handling, `merge_dlc_in_place`, conditional rebuild gating, Cobalt release version checking, and `.desktop` launcher display naming.

**Español**

- **Instalador con actualización automática en el lugar (`install_core.py`, `app.py`)**: añade `Installation.commit_in_place` y `_update_in_place` para que, al ejecutar el instalador sobre una carpeta existente de Engage Recomp sin `--exefs`/`--romfs`, reutilice automáticamente ExeFS/RomFS y los archivos del juego sin pedir nuevamente las rutas ni copiar ~17 GiB, actualizando lanzadores, caché y shaders y recompilando `engagegame.so`/`engagemods.so` mediante `_needs_post_install_rebuild` solo cuando cambia `GAMELIB_ID`, los parches activos, `--force` o Cobalt.
- **Detección inteligente de DLC oficiales (`app.py`)**: añade `KNOWN_ENGAGE_DLCS` (`0100A6301214F001` Pase de Expansión Oleadas 1–4 y `0100A6301214F002` Set de la Orden de Héroes), `installed_dlc_ids`, `missing_known_dlcs` y `merge_dlc_in_place` para omitir el aviso de DLC cuando ya están todos instalados y fusionar limpiamente solo los faltantes si el usuario los agrega.
- **Detección inteligente de Cobalt y nombre en Steam (`app.py`, `package_engage.sh`)**: añade `.cobalt-release.json`, `KNOWN_COBALT_SUBSDK9_TAGS` (`v1.31.0`) e `installed_cobalt_tag` para consultar la última versión en `Raytwo/Cobalt` antes de preguntar y omitir el aviso si Cobalt ya está al día o sin conexión; actualiza `LAUNCHER_DISPLAY_NAME` y los `.desktop` a `Fire Emblem: Engage Recomp`.
- **Pruebas unitarias (`tools/linux/test_in_place_update.py`, `test_cobalt_build.py`)**: añade pruebas que validan el commit en el lugar, la detección automática de actualizaciones, los casos con DLC completo/faltante, `merge_dlc_in_place`, la condición de recompilación, la verificación de versión de Cobalt y el nombre del lanzador `.desktop`.

## 0.3.10

**English**

- **Stutter-free Somniel exploration (Vulkan VMA pool & render hot paths)**: added a pre-warmed `DEVICE_LOCAL` VMA texture pool for static decoded ASTC textures (`ENGAGE_VMA_TEX_POOL_MB`, auto-sized to `3456 MiB` on `>= 6 GiB` devices such as Steam Deck and `1536 MiB` on `>= 4 GiB`) eliminating mid-walk `vkAllocateMemory` stalls across Somniel and battle-to-Somniel reloads; compacted Vulkan descriptor cache and tightened dynamic-state, empty `texpatch`, and `vk_view_gen` invalidation hot paths (`ENGAGE_VIEW_GEN_PRECISE=1`, `ENGAGE_SKIP_EMPTY_TEXPATCH=1`).
- **Higher 3D combat FPS (ARM64 codegen `engage-035-perf-v8` & CPU runtime)**: added inline `FPCR.FZ` flush-to-zero scalar/SIMD fast paths and cold `fpcr`-by-value slow helpers (`runtime/simd_fp.h`, `runtime/simd.h`), localized `NZCV` flags across calls (`ENGAGE_LOCAL_NZCV=1`) and expanded register-only SIMD loops (`tools/gen.py`), 64 KB 2-way frame-less `rt_dispatch` cache (`ENGAGE_DCACHE_2WAY=1`), native `libm` HLE (`ENGAGE_HLE_MATH=1`), per-thread TLS `pthread_getspecific` cache (`ENGAGE_HLE_TLS_CACHE=1`), zero-frame leaf `guest_mem_validate_range` (`ENGAGE_GMEM_LEAF=1`), AVX 128-bit `engage_ldxp` (`ENGAGE_FAST_LDXP=1`), and targeted pause polling (`ENGAGE_PAUSE_POLL_TARGETED=1`).
- **Somniel outfits + Cobalt mount fix**: generalized `ConditionFlags` negated-bit preservation (`runtime/hle/outfits.c`, `outfits_bits.h`) to support both vanilla (`512 B`, `+0x800`) and Cobalt's expanded (`1024 B`, `+0xfff`) bitset layouts so mounted/unique units no longer T-pose on battle entry with Cobalt active.

**Español**

- **Exploración fluida en Somniel sin tirones (pool VMA y rutas Vulkan)**: nuevo pool VMA pre-calentado en `DEVICE_LOCAL` para texturas ASTC decodificadas (`ENGAGE_VMA_TEX_POOL_MB`, auto-ajustado a `3456 MiB` en equipos `>= 6 GiB` como Steam Deck y `1536 MiB` en `>= 4 GiB`) que elimina los bloqueos de `vkAllocateMemory` al recorrer Somniel y al volver de combates; además se compactó la caché de descriptores y se ajustaron las rutas calientes de estado dinámico, `texpatch` vacío e invalidación precisa de vistas (`ENGAGE_VIEW_GEN_PRECISE=1`, `ENGAGE_SKIP_EMPTY_TEXPATCH=1`).
- **Más FPS en combates 3D (codegen `engage-035-perf-v8` y CPU del runtime)**: rutas rápidas en línea para `FPCR.FZ` escalar/SIMD y helpers fríos con `fpcr` por valor (`runtime/simd_fp.h`, `runtime/simd.h`), localización de flags `NZCV` (`ENGAGE_LOCAL_NZCV=1`) y más bucles SIMD en registros (`tools/gen.py`), caché `rt_dispatch` de 64 KB de 2 vías sin marco (`ENGAGE_DCACHE_2WAY=1`), HLE nativo de `libm` (`ENGAGE_HLE_MATH=1`), caché TLS para `pthread_getspecific` (`ENGAGE_HLE_TLS_CACHE=1`), ruta hoja en `guest_mem_validate_range` (`ENGAGE_GMEM_LEAF=1`), `engage_ldxp` AVX de 128 bits (`ENGAGE_FAST_LDXP=1`) y polling selectivo de pausas (`ENGAGE_PAUSE_POLL_TARGETED=1`).
- **Corrección de trajes de Somniel con Cobalt**: generaliza la preservación de bits negados de `ConditionFlags` (`runtime/hle/outfits.c`, `outfits_bits.h`) tanto para el layout original (`512 B`, `+0x800`) como para el ampliado por Cobalt (`1024 B`, `+0xfff`), evitando poses de T en unidades montadas o únicas al iniciar combates con Cobalt activo.

## 0.3.9

**English**

- **Major Vulkan & runtime stutter reduction**: GPU compute ASTC LDR texture decoding (`ENGAGE_ASTC_GPU=1`), async `vkCmdCopyBuffer` buffer copies with repeated-readback promotion and copy-hazard cooldown (`ENGAGE_GPU_BUF_COPY=1`, `ENGAGE_COPY_HAZARD_PROMOTE_FRAMES=120`), deferred NVN `ALIAS` unregistration (`ENGAGE_ALIAS_DEFER_FREE=1`), exact post-process barriers (`ENGAGE_EXACT_POST_BARRIER=1`), 8-byte pipeline key hashing (`ENGAGE_FAST_PROG_HASH=1`), reduced per-sound Cobalt audio log spam (`ENGAGE_COBALT_QUIET_AUDIO_LOG=1`), and faster TLS guest-memory region lookups (`ENGAGE_GMEM_MULTI_CACHE=1`).
- **Somniel outfits in battle fix**: preserved mount/class animation bits when swapping battle outfits so mounted/unique units such as Alfred no longer briefly T-pose on their mount at battle start (`ENGAGE_OUTFITS_KEEP_CLASS_ANIM=1`).
- **Controller vibration tuning**: extended combat-hit rumble pulse duration by `+0.2 s` (`450 ms` landed / `380 ms` guarded, `ENGAGE_RUMBLE_LONG=1`).

**Español**

- **Reducción importante de tirones (Vulkan y runtime)**: decodificación de texturas ASTC LDR por shader compute en GPU (`ENGAGE_ASTC_GPU=1`), copias de buffers por GPU con `vkCmdCopyBuffer` y cooldown de *copy hazard* (`ENGAGE_GPU_BUF_COPY=1`, `ENGAGE_COPY_HAZARD_PROMOTE_FRAMES=120`), baja diferida de alias NVN (`ENGAGE_ALIAS_DEFER_FREE=1`), barreras exactas de post-proceso (`ENGAGE_EXACT_POST_BARRIER=1`), hashing de 8 bytes en `program_key` (`ENGAGE_FAST_PROG_HASH=1`), menos spam de logs de audio en Cobalt (`ENGAGE_COBALT_QUIET_AUDIO_LOG=1`) y caché multi-región por TLS para accesos de memoria (`ENGAGE_GMEM_MULTI_CACHE=1`).
- **Corrección de trajes de Somniel en batalla**: conserva los bits de animación de montura/clase al aplicar trajes de Somniel en combate, evitando que unidades montadas o únicas como Alfred inicien en posición de T sobre el caballo (`ENGAGE_OUTFITS_KEEP_CLASS_ANIM=1`).
- **Ajuste de vibración en combate**: añade `+0.2 s` a la duración de los pulsos de golpe (`450 ms` impacto / `380 ms` bloqueado, `ENGAGE_RUMBLE_LONG=1`).

## 0.3.8

**English**

- **Cobalt Mod Loader support (experimental)**: load Cobalt (`subsdk9`) and active `.nro` plugins compiled automatically into `engagemods.so`, supporting XML/MSBT `patches/`, `.zip` mods, and `Data/` bundles.
- **Optional automatic Cobalt setup in the installer**: during installation or updates, you can optionally download and install the latest official release from `Raytwo/Cobalt` (extracting only the required `subsdk9` and `cache.lut` files into `mods/Cobalt/` and probing its hooks automatically).
- **F1 → Cobalt & Cheats & Mods improvements**: dedicated ON/OFF switch for Cobalt Mod Loader (dimming dependent Cobalt mods when disabled), `Restart` moved to the top of the list, accurate status indicators, and hardened in-place restart stability when toggling Cobalt/mods.
- **1080p minimum UI in Dynamic resolution**: 2D menus, HUD, and text stay at least `1080p` while 3D scales dynamically; fixed resolutions stay coupled so AMD FSR 1 works as expected.
- **Video & Steam Deck fixes**: `Dynamic` and `Integer Scaling` are mutually exclusive to prevent resize artifacts, scalable color targets are zero-cleared on reallocation, `AMD FSR 1` renders in bright white when actively upscaling and greys out when inactive, and opening the `F1` menu no longer opens Steam Deck's virtual keyboard in Gaming Mode.

**Español**

- **Soporte de Cobalt Mod Loader (experimental)**: carga Cobalt (`subsdk9`) y plugins `.nro` activos compilados automáticamente en `engagemods.so`, compatible con parches XML/MSBT (`patches/`), mods `.zip` y carpetas `Data/`.
- **Descarga e instalación opcional de Cobalt en el instalador**: al instalar o actualizar, podés descargar e instalar automáticamente la última versión oficial desde `Raytwo/Cobalt` (copiando únicamente los archivos necesarios `subsdk9` y `cache.lut` en `mods/Cobalt/` y compilando sus hooks).
- **Mejoras en F1 → Cobalt y Cheats & Mods**: interruptor propio para Cobalt Mod Loader (muestra los mods de Cobalt en gris apagado al desactivarlo), botón `Restart` movido al inicio de la lista, indicadores de estado corregidos y mayor estabilidad al reiniciar en caliente con Cobalt/mods.
- **UI mínima en 1080p con resolución Dynamic**: los menús, textos y HUD se mantienen como mínimo en `1080p` mientras el 3D escala dinámicamente; las resoluciones fijas se mantienen acopladas para usar AMD FSR 1 sin restricciones.
- **Correcciones de video y Steam Deck**: exclusión mutua entre `Dynamic` e `Integer Scaling` para evitar glitches al cambiar resolución, limpieza de targets escalables de color al reasignar, `AMD FSR 1` en blanco brillante cuando reescala (y en gris cuando no está activo) y corrección para que el menú `F1` no abra el teclado virtual de Steam Deck en Modo Gaming.

## 0.3.7

**English**

- **Mods (experimental)**: put each mod, unzipped, in its own folder in
  `~/Games/Engage-Recomp/mods/`.
  - **RomFS mods** (their `romfs` folder, or Cobalt's `Data` folder) replace or
    add game files. Nothing to rebuild.
  - **Code patches** for 2.0.0 (Atmosphere `.ips`, Cobalt's root `.ips`,
    IPSwitch `.pchtxt`): what each one needs is worked out from the patch
    itself. Data changes apply at once; code changes are compiled in once, and
    only the code they touch is rebuilt (seconds to minutes).
  - Cobalt plugins (`.nro`) and its XML / text patches aren't supported yet.
- **F1 → Mods and F1 → Cheats** tabs: switch mods on or off (**Restart**
  applies it in a few seconds), and **Close and Rebuild** appears where a mod or
  cheat needs it. At start, the game lists the mods and cheats that need a
  rebuild.
- **Updating with cheats no longer recompiles everything**: the compiled game
  library is kept and only missing cheat / mod code is rebuilt.

**Español**

- **Mods (experimental)**: pon cada mod, descomprimido, en su propia carpeta
  dentro de `~/Games/Engage-Recomp/mods/`.
  - **Mods RomFS** (su carpeta `romfs`, o la carpeta `Data` de Cobalt):
    reemplazan o añaden archivos del juego. No hace falta recompilar.
  - **Parches de código** para la 2.0.0 (`.ips` de Atmosphere, `.ips` en la
    raíz de un mod de Cobalt, `.pchtxt` de IPSwitch): lo que necesita cada uno se
    deduce del propio parche. Los cambios de datos se aplican al momento; los de
    código se compilan una vez, y solo se recompila el código que tocan (de
    segundos a minutos).
  - Los plugins de Cobalt (`.nro`) y sus parches XML / de texto aún no son
    compatibles.
- **Pestañas F1 → Mods y F1 → Cheats**: enciende o apaga mods (**Restart** lo
  aplica en unos segundos), y **Close and Rebuild** aparece donde un mod o cheat
  lo necesita. Al iniciar, el juego enumera los mods y cheats que necesitan
  recompilar.
- **Actualizar con cheats ya no recompila todo**: se conserva la librería del
  juego compilada y solo se recompila el código de cheats / mods que falte.

## 0.3.6

**English**

- **Combo vibration**: every hit of a multi-hit attack or combo is now its own
  pulse, instead of several hits blending into one long buzz.
- **Smoother 30 FPS**: frames are shown at an even rhythm, locked to the
  display's refresh. Fixes the random micro-stutter when turning the camera
  while the frame-time graph stayed flat.
- **Lower power with the cursor on a unit**: at 60 FPS the unit info portrait
  is drawn at 30 FPS, as on the Switch (about 0.8 W less). **F1 → Game →
  Extras → Smooth Portraits** brings it back to 60.
- Updating keeps the compiled game library: no recompilation.

**Español**

- **Vibración en combos**: cada golpe de un ataque múltiple o combo es ahora un
  pulso propio, en lugar de mezclarse en una vibración larga.
- **30 FPS más fluidos**: los frames se muestran a un ritmo regular, alineados
  con el refresco de la pantalla. Corrige los microtirones al girar la cámara
  aunque la gráfica de tiempos de frame se viera plana.
- **Menos consumo con el cursor sobre una unidad**: a 60 FPS el retrato de la
  ventana de información se dibuja a 30 FPS, como en la Switch (unos 0,8 W
  menos). **F1 → Game → Extras → Smooth Portraits** lo devuelve a 60.
- Actualizar conserva la librería del juego ya compilada: no se recompila.

## 0.3.5

**English**

- **Combat vibration** (F1 → Game → Extras): the controller vibrates with every hit
  in battle (a softer pulse when it is guarded), Normal or Strong. The fishing
  minigame's own vibration now works too.
- **Somniel outfits everywhere** (F1 → Game → Extras): the outfit a unit wears in
  Somniel is also worn in battle, conversations, supports and real-time scenes.
  Engaged units keep their Engage attire.
- **Performance**: a faster CPU path for the recompiled game code and a lighter
  Vulkan backend (asynchronous presentation and submission, one submission per
  frame, persistent buffers, direct vertex reads).
- **Fixed**: white or multicoloured UI panels in dialogues, dark flicker under the
  UI, a freeze when talking to some NPCs, an intermittent hang, the title screen's
  DLC (eShop) page hanging, and the accessory room camera moving on its own.
- Also: once-a-day amiibo limit with the real clock, ASTC texture waits, stick dead
  zone, AppImage runner signals and runtime extraction, temporary files left behind.

**Español**

- **Vibración en combate** (F1 → Game → Extras): el mando vibra con cada golpe del
  combate (más suave si se bloquea), en Normal o Fuerte. También funciona la
  vibración del minijuego de pesca.
- **Trajes de Somniel en todas partes** (F1 → Game → Extras): el traje que una
  unidad lleva en Somniel se ve también en combates, conversaciones, apoyos y
  escenas en tiempo real. En Engage se mantiene el atuendo de Engage.
- **Rendimiento**: el código recompilado del juego usa menos CPU y el backend
  Vulkan es más ligero (presentación y envío asíncronos, un envío por frame,
  búferes persistentes, lectura directa de vértices).
- **Corregido**: cuadros blancos o de colores en la interfaz de los diálogos,
  parpadeo oscuro bajo la interfaz, congelación al hablar con algunos NPC, un
  bloqueo intermitente, la página de DLC (eShop) del título que se quedaba
  colgada y la cámara de la sala de accesorios que se movía sola.
- Además: límite diario de amiibo con el reloj real, esperas de texturas ASTC,
  zona muerta del stick, señales y extracción del runtime en el lanzador
  AppImage, archivos temporales que quedaban sin borrar.

## 0.3.4

- Amiibo (`nfp:user` / `nfp:IUser`): evita el cierre en el altar de Somniel al no haber ningún amiibo seleccionado y añade soporte de amiibos virtuales desde la carpeta `<data_root>/Amiibo/` (auto-creada al iniciar/instalar) con selector desplegable en **F1 → Game → Amiibo**, manteniendo la selección armada hasta completarse la lectura en el altar (`ENGAGE_NFP_AMIIBO=0` desactiva la detección).
- Mejoras portadas de FE3H Recomp (`v0.2.6`–`v0.3.0`): pre-pass de post-proceso antes del render pass de swapchain (`ENGAGE_POST_PREPASS=0`), escalado exacto de texturas (`LARECOMP_EXACT_SCALE=0`), umbrales de resolución dinámica a 30 FPS (`ENGAGE_DYNRES_FPS_AWARE=0`), restricción `VkImageViewUsageCreateInfo` en vistas sRGB (`ENGAGE_SRGB_VIEW_USAGE=0`), Integer Scaling (`UPSCALE_INTEGER`), auto-selección de PulseAudio en Game Mode con fallback SDL (`ENGAGE_AUDIO_AUTO_PULSE=0`), resolución absoluta de `cheats.txt` vía `rt_data_root()` y desactivación por defecto de la heurística `vk_pace_frame` (`LARECOMP_PACE=1`).
- Pruebas: `make test-nfp` y `make test-settings`.

## 0.3.3

- Césped y follaje: la comparación de profundidad `EQUAL` sobre `D24` emulado
  en `D32_SFLOAT` pasa a tener tolerancia por los dos lados. La prueba de
  hardware de 0.3.1 (`GEQUAL`/`LEQUAL` con sesgo) sigue descartando antes del
  shader lo que queda oculto, y una variante del fragment shader consulta la
  profundidad del píxel y descarta lo que queda claramente por delante
  (`exec.c`, `translate.c`, `shader.h`). Corrige las copas opacas de Somniel
  que dejaba 0.3.1 sin recuperar las briznas negras de Florra. El desajuste
  está en los propios shaders: el pase de profundidad y el de color del césped
  que se dobla redondean distinto (`fma(a, p, a)` frente a `a * fma(x, y, 1)`).
  `ENGAGE_VK_EQUAL_BILATERAL=0` desactiva la variante.
- Sommie: el generador clasifica los saltos indirectos según los registros que
  cada instrucción escribe de verdad (Capstone), valida los destinos de cada
  tabla y reemite los rangos grandes verificados, lo que corrige el cierre al
  cuidar a Sommie (`gen.py`, `reemit_main_functions.py`).
- El instalador y el lanzador comprueban el identificador de la biblioteca del
  juego (`engage-031-switch-v2`) y la recompilan si no es compatible.
- Pruebas: `make test-maxwell-depth-equal`, regresiones del generador y del
  instalador, y grabación de la entrada del mando para repetir una sesión
  (`ENGAGE_TEST_RECORD_FILE`).

## 0.3.1

- Corrige el parpadeo negro en campos de flores y follaje con Reversed-Z
  (`EQUAL`) aplicando tolerancia automática de profundidad sobre `D32_SFLOAT`
  cuando emula `DEPTH24` (`exec.c`, `vk.h`).
- Corrige la resolución de descriptores bindless en el traductor Maxwell
  (`translate.c`), filtrando instrucciones sin destino GPR y propagando guardas
  de predicado entre bloques (`MapBlend`, `MapCloud`, `SSAO`), reduciendo los
  fallos de traducción de RomFS a 0 y eliminando draws omitidos de terreno/nubes.
- Evita la promoción falsa a `dynamic` de texturas estáticas en `textures.c`,
  añade decodificación ASTC asíncrona en segundo plano al registrar en pools
  NVN (`astc.c`, `objects.c`, `device.c`) y amplía las rutas rápidas de
  descriptores, constantes (`const_snap_id`) y barreras selectivas en `exec.c`.
- Añade escalado dinámico suavizado (`ENGAGE_DYNAMIC_TIMING`) en
  `engage_timing.c` para evitar cámara lenta ante caídas puntuales de FPS,
  caché libre de copias de listas de comandos (`cmdbuf.c`) y limitación del
  registro repetitivo de `audren:u`/`IAudioDevice` en `ipc.c`.

## 0.3.0

- Desactiva `g_fnprof` durante la ejecución normal (activándose dinámicamente
  solo bajo depuración/pausa) y reemplaza la búsqueda binaria de saltos
  indirectos en `dispatch.c` por un índice directo de dos niveles O(1) junto
  con caché TLS ampliada a 32768 entradas.
- Elimina `__attribute__((optnone))` de la generación de código para optimizar
  las 524 funciones que quedaban en `-O0`, divide funciones `all_labels` y
  `LARGE_EXTENTS` en partes pequeñas para evitar explosiones CFG en LLVM, y
  agrega `-g0` en `engage_build.py` y `Makefile` (reduciendo `engagegame.so`
  de 1.95 GiB a 406 MiB sin secciones DWARF innecesarias).
- Ejecuta el envío y grabación de Vulkan en un hilo dedicado asíncrono
  (`ENGAGE_VK_ASYNC_SUBMIT`, con respaldo por variable de entorno), desbloqueando
  paralelismo entre la CPU invitada y el backend gráfico.
- Reparte los hilos del kernel emulado entre los núcleos lógicos 0–2 de Horizon
  OS (`GetCurrentProcessorNumber` / `SetThreadCoreMask`) e implementa caché en
  hilo del TID en diagnóstico NVN.
- Cachea la disposición de RomFS en `cache/romfs-layout.bin` validada por marca
  de tiempo e `.install-id` (eliminando la pausa inicial de ~8.4 s al recorrer
  206,874 archivos) y libera `g_base_lock` durante `pread()` en `fs.c`.
- Acelera el instalador y la generación de código usando los 8 hilos del CPU
  en `zig cc`, `scan()`/`emit_function()` paralelos vía `fork` en `gen.py`,
  recorrido único + copia paralela de RomFS con `os.scandir`/`FICLONE` y
  `syncfs()` en `install_core.py`.
- Reduce el sobrecoste gráfico por fotograma mediante deduplicación de
  constantes/copias GPU, fusión de pases con `LOAD_OP_CLEAR` completo y
  barreras acotadas.
- Aísla la caché de shaders en Modo Juego frente a Steam Fossilize y FOZ,
  amplía el precalentamiento GPL offline (`cache/warm_pairs.bin` y variantes
  `a2c=1`) y habilita fast-link GPL inline.
- Añade soporte de cheats en formato Atmosphere (`cheats.txt`) con validación
  segura de memoria invitada, opción **Quit → Close and Rebuild** con
  recompilación incremental (`cache/gamelib-build/`) y aviso al finalizar.

## 0.2.0

- Corrige el oscurecimiento del pasto durante impactos físicos y mágicos. El
  traductor Maxwell conserva los fragmentos auxiliares para las derivadas en
  secuencias condicionales de descarte, limpieza de salidas y salida. La
  corrección se aplica a los shaders que cumplen ese patrón.
- Conserva una ruta de respaldo para saltos indirectos dentro de cada
  función. Así, una tabla inferida parcialmente durante la generación no
  deja destinos válidos fuera de la biblioteca de una instalación nueva.
- Sincroniza el cierre de la ventana con el renderizado Vulkan para que la
  salida desde el menú del juego vuelva a Steam en Modo Juego.
- Ajusta las barreras entre pases Vulkan y las rutas de imágenes de
  almacenamiento, sincronización NVN y texturas MSAA. La memoria invitada
  admite una ventana de alias de 16 GiB y hasta 4096 regiones registradas.
- Admite decodificación de vídeo NV12 y YUV420P en la ruta de la cinemática
  inicial. La validación visual de cinemáticas se registra por separado.
- Conserva por instalación la caché de Mesa y precalienta pipelines conocidos
  en segundo plano con Graphics Pipeline Library cuando Vulkan lo admite.
  La espera de fotogramas completos se activa mediante una opción de diagnóstico.
- Usa seguimiento de escrituras por páginas con UFFD-WP y validación de la
  caché de vértices en sistemas compatibles. Reduce el trabajo en Vulkan con
  entrada de vértices dinámica y caché de descriptor sets por envío.
- Dirige los despertares del kernel emulado a los hilos que esperan el objeto
  señalado. Amplía las comprobaciones de memoria invitada y del ciclo de vida NVN.
- Mantiene la biblioteca del juego en `-O1` y compila primero las unidades
  mayores (LPT). `ENGAGE_GAMELIB_RESUME=1` reutiliza los objetos que ya se
  generaron en el mismo directorio de compilación.

## 0.1.0

## Actualización del instalador y configuración

- Selección opcional de DLC antes de copiar o compilar, con comprobación de IDs
  de Engage, contenido extraído y duplicados. Admite `ID/romfs` y `ID/contenido`;
  conserva los DLC existentes al reinstalar sin seleccionar otros nuevos.
- Selección persistente de 30/60 FPS desde **F1 → Video → Frame rate**, aplicable
  durante la sesión. Ajusta el ritmo del juego y de presentación; el selector
  externo ya no se genera en instalaciones nuevas.
- El release ofrece el instalador completo (con AppImage incluido), las fuentes
  correspondientes y sus sumas SHA-256.
- Probados los cambios 30→60→30→60 en la cinemática y la importación de ambos DLC
  de prueba. Sigue pendiente validar el ritmo de batalla y el contenido de DLC
  de forma completa; el bloqueo conocido de Contenido adicional no está resuelto.

## Preparación gráfica y ritmo 30/60

Esta revisión conserva la biblioteca optimizada a O1 y el arreglo de los saltos
del final del capítulo. Añade:

- Resolución de descriptores bindless mediante el flujo de control, con rechazo
  de ramas ambiguas. Soporte de la variante 2D multisample de TLD.B.
- Espera de shaders y pipelines necesarios antes de dibujar; los fallos se
  notifican y registran en lugar de omitir silenciosamente geometría.
- Preparación de pipelines conocidos antes de la primera escena, progreso
  visible y reutilización de traducciones/SPIR-V/pipelines compatibles. Los
  recursos aún desconocidos pueden requerir una pausa en su primer uso.
- Comprobación de versión, dispositivo y UUID de la caché Vulkan. La caché de
  traducción ya distingue el contenido y la versión del traductor.
- Preparación anticipada de shaders y pipelines integrada tras la instalación
  (`--prepare-shaders` en el binario nativo y en el lanzador AppImage): extrae
  localmente shaders desde ExeFS/RomFS usando inventarios de metadatos, genera
  `cache/xlat/`, compila `cache/spirv/` y precalienta pipelines en `cache/warm.bin`
  y `cache/vk_pipelines.bin` con journal de recuperación ante fallos del driver,
  progreso en KDialog y cancelación segura sin afectar la instalación del juego.
- Ajuste persistente 30/60 FPS. Cinco puntos verificados de Engage 2.0.0 ajustan
  vSync, velocidad, giro, aceleración y desaceleración del desplazamiento.
  Se desactiva la heurística de ritmo heredada de otro juego.
- Icono junto al ejecutable, además de los accesos.
- Identidad por revisión de carga para shaders gráficos, de cómputo y etapas
  combinadas: reutilizar una dirección no debe recuperar el programa anterior.
  Se conservan las cachés por contenido entre sesiones. También se comprueban
  las actualizaciones pendientes antes de reutilizar una vista de textura.
- Conservación de las listas de argumentos cuando la grabación de comandos
  necesita volver al juego para pedir memoria. Las listas se copian antes de
  esa llamada; los enlaces nulos se inicializan a cero en lugar de conservar
  bytes anteriores de la memoria de comandos.
- Grabación de comandos en memoria propia del host, con copias independientes
  al finalizar y al componer listas. Reciclar memoria de control retira sus
  identificadores, conservando una lista mientras el ejecutor la está leyendo.
  Los descriptores de programa usados por comandos grabados sobreviven a la
  finalización del objeto del juego. Los enlaces explícitamente diferidos
  conservan su lectura al enviar los comandos.
- Recuperación verificada del switch local de formatos de textura al regenerar
  las funciones, para conservar también esa corrección en instalaciones nuevas.
- Identidades verificadas de texturas NVN copiadas por valor. Las consultas de
  niveles a objetos pendientes devuelven cero, permitiendo que Unity difiera su
  uso. Una copia finalizada deja de invalidar la metadata de otras copias. La
  memoria de esa metadata se recupera al reiniciar el juego; la memoria de GPU
  se libera al finalizar la textura. Los límites del pool se conservan aparte
  de la vida del objeto de pool.

Las fuentes ya contienen estas adaptaciones. Los scripts `enable_*` documentan
transformaciones sobre la base previa y no deben volver a ejecutarse sobre esta
fuente parcheada. La distribución AppImage genera el juego mediante
`tools/engage_generate.py` y lo compila mediante `tools/linux/engage_build.py`.

Referencia para los cinco parches de ritmo:
[engage-pc-recomp](https://gitlab.com/engage-pc-recomp/engage-pc-recomp), commit
`5e0ce98f120bd669cb79d3b365d0da1d6d54145b`,
`recomp/patches-engage-v200.txt`, licencia MIT. Las instrucciones originales y
el identificador del módulo se verifican antes de generar esos puntos.

No se modifican los datos originales del juego. La distribución y el árbol de
fuentes excluyen ExeFS, RomFS, bibliotecas recompiladas del juego, traducciones
C generadas, cachés y partidas. El informe de validación distingue las pruebas
automatizadas de las comprobaciones que necesitan modo Juego o revisión humana.
