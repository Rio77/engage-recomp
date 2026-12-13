# Engage Recomp 0.3.12

Port nativo experimental de Fire Emblem Engage 2.0.0 para Linux/Steam Deck y Windows x64.
Necesitás tus propios archivos **ExeFS y RomFS del juego base con la actualización
2.0.0 aplicada**. El instalador no descarga ni incluye el juego.

## Novedades en 0.3.12

- **Soporte unificado para Windows x64:** integra en la rama principal el paquete nativo de Windows 11 x64 con Vulkan (`Engage-Recomp-0.3.12-windows-x64.zip`, `Install Engage.exe` con Cobalt marcado por defecto si falta, `Play Engage.exe` sin terminal con barra de progreso nativa en C con porcentaje `engage-progress.exe`, relinks incrementales rápidos al actualizar el runtime, icono multi-tamaño en ventana y barra de tareas, límites de **30 / 60 / 75 / 90 / 120 FPS** compartidos entre Linux/Steam Deck y Windows, fixes Maxwell/WSI y desbloqueo de handles RomFS + ZIPs de Cobalt al alternar mods en Windows).
- **Cloud Save multiplataforma entre Steam Deck y Windows (OneDrive):** disponible en **F1 → Cloud Save** usando tu propia cuenta personal de OneDrive (`rclone` + historial por ancestría sin depender del reloj del sistema).
  - Cubre las **13 ranuras de Fire Emblem Engage** (`Auto`, `Global`, `Temporary` y `Manual0`–`Manual9`).
  - Respaldo automático local antes de descargar o restaurar (conservando los **15 respaldos** más recientes en `save/.engage-cloud/backups/`).
  - Resolución guiada de conflictos desde **F1 → Cloud Save** (`Keep this device's save` / `Use cloud save`) y botón **Disconnect OneDrive** para desvincular o cambiar de cuenta.
  - Botón **Sync now** y acciones con indicador visual activo y resumen con hora exacta dentro del menú (`F1 → Cloud Save`).
  - **Sincronización bajo demanda de mods y cheats (`F1 → Cloud Save → Sync mods & cheats`):** compara `mods/` y `cheats.txt` con OneDrive al presionar el botón, sube los que faltan en la nube, descarga los que faltan en este equipo (conservando tu estado local activo/desactivado con `.` sin borrar nada local) y fusiona secciones de `cheats.txt` respaldando antes en `.cloud-save/mods-backups/` (`ENGAGE_CLOUD_MODS=0` para desactivar A/B).
  - Cierre limpio sin congelar ni cortar abruptamente el proceso: oculta la ventana y silencia el audio al instante, mantiene vivo el bucle SDL mientras sube la partida con un límite acotado (`ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS`, 25 s por defecto) y permite desactivarlo con `ENGAGE_CLOUD_SAVE=0`.

### Anterior (0.3.11)

- **Actualización automática sin volver a copiar el juego:** al ejecutar el instalador sobre una carpeta existente de Engage Recomp, detecta automáticamente la instalación previa y actualiza en el lugar, sin pedir de nuevo tus carpetas ExeFS/RomFS ni volver a copiar ~17 GiB de archivos.
- **Detección inteligente de DLC:** durante una actualización automática, el instalador revisa qué DLC oficiales de Fire Emblem Engage ya están instalados (`0100A6301214F001` Pase de Expansión Oleadas 1–4 y `0100A6301214F002` Set de la Orden de Héroes); si ya tenés todos, omite la pregunta directamente, y solo ofrece instalar nuevos si falta alguno (fusionándolos en `extracted/dlc/` sin tocar los archivos existentes).
- **Detección inteligente de versión de Cobalt:** guarda la versión instalada de Cobalt (`tag` + SHA-256 de `subsdk9`, reconociendo también instalaciones previas de `v1.31.0`), consulta `Raytwo/Cobalt` antes de preguntar y solo ofrece actualizar si hay una versión más nueva (omitiendo la pregunta si ya estás al día o sin conexión).
- **Nombre del acceso directo en Steam:** los lanzadores `.desktop` generados (`Engage-Recomp.desktop` y el registro del escritorio) ahora muestran el nombre **`Fire Emblem: Engage Recomp`**, manteniendo `Engage-Recomp.sh` sin cambios para no romper accesos directos anteriores.
- **Actualización instantánea si coincide el codegen:** `engagegame.so` (y `engagemods.so`) solo se recompilan si cambia `GAMELIB_ID`, los parches/mods o Cobalt, por lo que actualizar desde la `0.3.10` es casi instantáneo y actualizar desde `0.3.9` o anteriores sigue siendo automático.

### Anterior (0.3.10)

- **Exploración fluida sin tirones en Somniel:** nuevo pool VMA pre-calentado en `DEVICE_LOCAL` para texturas ASTC decodificadas (auto-escalado según VRAM: `3456 MiB` en equipos `>= 6 GiB` como Steam Deck, `1536 MiB` en `>= 4 GiB`; `ENGAGE_VMA_TEX_POOL_MB`), eliminando los bloqueos de `vkAllocateMemory` al recorrer Somniel o volver tras un combate, junto con optimizaciones en los caminos calientes de descriptores, estado dinámico y vistas de texturas Vulkan.
- **Más FPS en combates 3D exigentes (Anexo Divino y batallas pesadas):** mejoras en la generación ARM64-a-C (`engage-035-perf-v8`) con rutas rápidas en línea para `FPCR.FZ` escalar/SIMD, localización de flags `NZCV` y bucles SIMD en registros, sumadas a optimizaciones de CPU en el runtime (caché `rt_dispatch` de 64 KB de 2 vías, HLE nativo de `libm`, caché TLS para `pthread_getspecific`, ruta hoja sin marco en `guest_mem_validate_range`, `engage_ldxp` de 128 bits con AVX y polling selectivo de pausas).
- **Corrección de trajes de Somniel con Cobalt:** conserva los bits negados de `ConditionFlags` tanto en el formato original (`512 B`) como en el ampliado de Cobalt (`1024 B`), evitando poses de T al iniciar combates con unidades montadas como Alfred incluso con Cobalt activo.
- *Nota de actualización:* al actualizar desde `0.3.9` o anterior se recompila automáticamente `engagegame.so` (y `engagemods.so` si usás Cobalt) para activar las mejoras de `engage-035-perf-v8`, conservando partidas, Amiibo, mods, cheats, caché de shaders y ajustes.

### Anterior (0.3.9)

- **Gran reducción de tirones (stutters):** decodificación de texturas ASTC LDR por GPU (compute shader), copias de buffers asíncronas en GPU (`vkCmdCopyBuffer`) con promoción de lecturas repetidas y cooldown de *copy hazard*, limpieza diferida de alias NVN, barreras exactas de post-proceso, hashing de 8 bytes para pipelines, menor ruido de logs de audio en Cobalt y caché TLS multi-región para accesos de memoria.
- **Corrección de trajes de Somniel en batalla:** conserva los bits de clase/montura al usar trajes de Somniel en combate para que personajes montados como Alfred no aparezcan brevemente en pose de T al iniciar la batalla.
- **Duración de vibración en combate:** los pulsos al golpear duran `+0.2 s` más (`450 ms` en golpe directo, `380 ms` en golpe bloqueado).

### Anterior (0.3.8)

- **Soporte de Cobalt Mod Loader (experimental):** compatible con mods de Cobalt (parches XML/MSBT, archivos `.zip`, carpetas `Data/` y plugins `.nro`), compilados automáticamente en `engagemods.so` con recompilación rápida desde **F1 → Cobalt**.
- **Instalación automática opcional de Cobalt en el instalador:** al instalar o actualizar, el instalador pregunta si querés descargar e instalar la última versión oficial de Cobalt desde `Raytwo/Cobalt`, colocando únicamente los archivos necesarios (`subsdk9` y `cache.lut`) en `mods/Cobalt/`.
- **Mejoras en F1 → Cobalt y Cheats & Mods:** interruptor propio para Cobalt Mod Loader (apaga visualmente en gris los mods de Cobalt cuando está desactivado), botón `Restart` al inicio de la lista y mayor estabilidad al reiniciar en caliente con Cobalt/mods.
- **UI mínima en 1080p con resolución Dynamic:** textos, menús y HUD se mantienen como mínimo en `1080p` mientras el 3D escala dinámicamente; en resoluciones fijas la UI sigue acoplada para mantener compatibilidad completa con AMD FSR 1.
- **Correcciones de video y Steam Deck:** exclusión mutua entre `Dynamic` e `Integer Scaling` para evitar glitches al cambiar resolución, limpieza de targets de color al redimensionar, resaltado blanco de `AMD FSR 1` cuando está reescalando (y gris cuando no está activo) y corrección para que el menú `F1` ya no abra el teclado virtual en Modo Gaming.

## Instalación en Steam Deck

1. En modo Escritorio, extraé el paquete del release y abrí `Install.desktop`
   o ejecutá `sh Install.sh` desde esa carpeta.
2. Elegí dónde instalarlo (por defecto `~/Games/Engage-Recomp`) y seleccioná
   las carpetas `exefs` y `romfs` de tu copia. Después elegí si querés importar DLC
   y si querés descargar e instalar Cobalt automáticamente desde su repositorio oficial.
   Para DLC, seleccioná la carpeta con subcarpetas `ID/romfs` o `ID/contenido extraído`.
   No se admiten contenedores NSP/XCI/NCA cifrados.
3. Esperá la generación, la compilación local y la preparación de shaders.
   El detalle queda en `installation.log`. No requiere Podman ni instalar paquetes en SteamOS.
4. Añadí `Engage-Recomp.desktop` (o `Engage-Recomp.sh`), dentro de la instalación, como juego externo a Steam
   (con `.desktop` se registra directamente como **Fire Emblem: Engage Recomp**). **No actives Proton**. Elegí 30, 60, 75, 90 o 120 FPS mientras jugás desde
   **F1 → Video → Frame rate**. La elección se conserva al cerrar.

La AppImage también se puede ejecutar directamente, dándole permiso de ejecución.
El kit usa extracción automática para no depender de FUSE. Se necesitan Python
3.10+, KDialog y soporte Vulkan, ya disponibles en SteamOS.

## Actualización, mods y respaldos

Al ejecutar el instalador nuevo sobre una carpeta ya instalada, detecta
automáticamente tus archivos de juego y actualiza en el lugar sin pedir otra vez
ExeFS/RomFS ni volver a copiar el juego (y solo pregunta por DLC si falta alguno
oficial; cuando coincide `GAMELIB_ID`, reutiliza `engagegame.so` al instante).
Las partidas y la configuración quedan en la carpeta elegida. En instalaciones
nuevas o reinstalaciones completas con `--exefs`/`--romfs`, prepara el reemplazo
aparte y conserva la anterior en `.recovery`. No borres `save` ni tu respaldo.

**Mods, Cobalt y cheats (experimental):** poné cada mod (carpeta o `.zip` de Cobalt)
dentro de `~/Games/Engage-Recomp/mods/`: mods RomFS (`romfs/` o `Data/`), parches
de código para la 2.0.0 (`.ips` de Atmosphere, `.pchtxt` de IPSwitch) y mods de Cobalt
(parches XML/MSBT, `.zip` y plugins `.nro` con Cobalt instalado). Los cheats van en
`~/Games/Engage-Recomp/cheats.txt` (formato Atmosphere). **F1 → Cheats & Mods** y
**F1 → Cobalt** permiten activarlos, desactivarlos y recompilar incrementalmente.
Detalles en [docs/MODS.md](docs/MODS.md).

**Cloud Save en la nube (OneDrive):** activalo desde **F1 → Cloud Save** para sincronizar
`Auto`, `Global`, `Temporary` y `Manual0`–`Manual9` (y el botón **Sync mods & cheats** bajo demanda
para `mods/` y `cheats.txt`) entre Steam Deck y Windows con tu
cuenta personal de OneDrive. En Steam Deck conviene vincular la cuenta por primera vez
en **Modo Escritorio** para que se abra el navegador. Si jugaste sin conexión en ambos
equipos, se conservan las dos copias y podés elegir **Keep this device's save** o
**Use cloud save** desde el mismo menú (también podés usar **Restore latest backup**,
**Disconnect OneDrive**, o desactivar la función con `ENGAGE_CLOUD_SAVE=0`).

## Instalación en Windows x64

1. Descargá y extraé `Engage-Recomp-0.3.12-windows-x64.zip` en una carpeta temporal.
2. Abrí `Install Engage.exe`, elegí tu carpeta de instalación y tus carpetas `exefs` y `romfs` completas de la `2.0.0` (en actualizaciones dejá `ExeFS` y `RomFS` vacíos para conservar partidas, mods y archivos del juego).
3. Abrí `Play Engage.exe` (o el acceso directo **Engage Recomp** del escritorio) para generar/recompilar bibliotecas y jugar. Consultá [docs/BUILD-windows.md](docs/BUILD-windows.md) para más detalles.

## Estado y licencias

El juego prepara shaders y pipelines conocidos durante la instalación y al iniciar;
los recursos nuevos aún pueden causar pausas breves la primera vez. Elegir 60 FPS no
garantiza mantenerlos durante toda la campaña. Persisten el color intermitente en la
cinemática inicial y un bloqueo en Contenido adicional; los DLC no están validados de
forma completa. Consultá `VALIDATION.md` y `CHANGES.md`.

Código heredado bajo MIT y dependencias con sus licencias propias. `THIRD_PARTY.md`
y `UPSTREAM.md` detallan autores, referencias y fuentes correspondientes. La
imagen del icono es independiente de la licencia del código. Proyecto no oficial,
sin afiliación con Nintendo, desarrollado con asistencia de IA.

El retrato de victoria puede permanecer oscuro de forma intermitente.
