# Engage Recomp 0.3.10

Port nativo experimental de Fire Emblem Engage 2.0.0 para Linux y Steam Deck.
Necesitás tus propios archivos **ExeFS y RomFS del juego base con la actualización
2.0.0 aplicada**. El instalador no descarga ni incluye el juego.

## Novedades en 0.3.10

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
4. Añadí `Engage-Recomp.sh`, dentro de la instalación, como juego externo a Steam.
   **No actives Proton**. Elegí 30 o 60 FPS mientras jugás desde
   **F1 → Video → Frame rate**. La elección se conserva al cerrar.

La AppImage también se puede ejecutar directamente, dándole permiso de ejecución.
El kit usa extracción automática para no depender de FUSE. Se necesitan Python
3.10+, KDialog y soporte Vulkan, ya disponibles en SteamOS.

## Actualización, mods y respaldos

Para actualizar, ejecutá el instalador nuevo y elegí la misma carpeta (cuando
coincide `GAMELIB_ID`, se reutiliza la librería compilada en pocos minutos).
Las partidas y la configuración quedan en la carpeta elegida. La instalación
prepara el reemplazo aparte y conserva la anterior en `.recovery`. No borres
`save` ni tu respaldo.

**Mods, Cobalt y cheats (experimental):** poné cada mod (carpeta o `.zip` de Cobalt)
dentro de `~/Games/Engage-Recomp/mods/`: mods RomFS (`romfs/` o `Data/`), parches
de código para la 2.0.0 (`.ips` de Atmosphere, `.pchtxt` de IPSwitch) y mods de Cobalt
(parches XML/MSBT, `.zip` y plugins `.nro` con Cobalt instalado). Los cheats van en
`~/Games/Engage-Recomp/cheats.txt` (formato Atmosphere). **F1 → Cheats & Mods** y
**F1 → Cobalt** permiten activarlos, desactivarlos y recompilar incrementalmente.
Detalles en [docs/MODS.md](docs/MODS.md).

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
