<p align="center">
  <img src="docs/steam-art/logo.png" alt="Fire Emblem Engage Recomp" width="460">
</p>

# Engage Recomp 1.0.0

Port nativo de **Fire Emblem Engage 2.0.0** para Linux (Steam Deck) y Windows x64.
La versión **1.0.0** usa recompilación estática ARM64-a-C y un runtime Vulkan derivado de
[FE3H Recomp](https://gitlab.com/onerag90/fe3h-recomp) y
[LASRecomp](https://github.com/peiikai/LASRecomp).

**Necesitás tus propios archivos ExeFS y RomFS del juego base con la actualización
2.0.0 aplicada.** El instalador no descarga ni incluye archivos del juego, partidas,
mods ni caché de shaders.

## Capturas

<p align="center">
  <a href="docs/screenshots/gameplay-hero.png">
    <img src="docs/screenshots/gameplay-hero.png" alt="Gameplay de Fire Emblem Engage Recomp" width="100%">
  </a>
</p>

<table align="center">
  <tr>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-video.png"><img src="docs/screenshots/menu-video.png" alt="Menú F1 Vídeo" width="100%"></a><br>
      <sub><b>F1 → Vídeo</b> (30–120 FPS, resolución, AMD FSR 1)</sub>
    </td>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-cobalt.png"><img src="docs/screenshots/menu-cobalt.png" alt="Menú F1 Cobalt" width="100%"></a><br>
      <sub><b>F1 → Cobalt</b> (instalar/actualizar y carpeta rápida)</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-cloud-save.png"><img src="docs/screenshots/menu-cloud-save.png" alt="Menú F1 Cloud Save" width="100%"></a><br>
      <sub><b>F1 → Cloud Save</b> (OneDrive y sincronización de mods)</sub>
    </td>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-controls.png"><img src="docs/screenshots/menu-controls.png" alt="Menú F1 Controles" width="100%"></a><br>
      <sub><b>F1 → Controles</b> (presets Nintendo/Xbox e iconos)</sub>
    </td>
  </tr>
</table>

## Novedades en 1.0.0

- **Soporte de AppImages desempaquetados y RecompLauncher (`recomplauncher.json`, `Engage-Recomp-1.0.0-linux-x86_64.tar.gz`)**: permite ejecutar directamente desde `APPDIR` sin FUSE ni duplicar el `.AppImage`, e integra el modo `--prepare --game=<carpeta>` para RecompLauncher.
- **Caché inteligente de shaders**: registra `TRANSLATOR_ID` (`--print-translator-id`) junto a `vk_pipeline_uuid` para evitar repreparar shaders cuando ni el traductor ni el driver cambiaron (`ENGAGE_SMART_SHADERS=0` para desactivar).
- **Paridad del instalador en Windows**: las actualizaciones en el lugar reutilizan `extracted/` y `build/` con relink incremental, detección inteligente de DLC y Cobalt, limpieza de `runtime/<uuid>` antiguos y acceso directo `Fire Emblem Engage Recomp.lnk` (`ENGAGE_WIN_INPLACE_UPDATE=0` para desactivar).
- **Menú `F1` bilingüe (ES/EN) y marca 1.0.0**: cambia automáticamente entre español e inglés según el idioma del juego (`ENGAGE_MENU_LANG=es|en`), comprobador real de actualizaciones en `Rio77/engage-recomp` (`ENGAGE_UPDATE_CHECK=0` para desactivar) y limpieza de cadenas heredadas.
- **Presets Nintendo ↔ Xbox**: cambio rápido entre distribución Nintendo (`A=derecho, B=inferior`) y Xbox (`A=inferior, B=derecho`) junto con selector de iconos en **F1 → Controles**.
- **Cobalt dentro del menú y accesos a carpetas**: botón **Instalar / Comprobar / Actualizar Cobalt** en **F1 → Cobalt** (`ENGAGE_COBALT_ONLINE=0` para desactivar) y botones **Abrir carpeta de mods** (**Trucos y Mods**, **Cobalt**) y **Abrir carpeta de partidas** (**Juego**, **Cloud Save**).
- **Artwork personalizado y registro automático en Steam Deck**: incluye logo, hero, cápsula, banner ancho e icono en `docs/steam-art/` junto con `tools/linux/steam_register.py` (`--register-steam`, `ENGAGE_STEAM_ART=0` para desactivar).

## Instalación en Steam Deck / Linux

1. En modo Escritorio, descargá y extraé `Engage-Recomp-1.0.0-installer-linux-x86_64.tar.gz` (o usá `Engage-Recomp-1.0.0-linux-x86_64.tar.gz` con RecompLauncher).
2. Ejecutá `Install.desktop` (o `Install.sh`), elegí la carpeta de instalación (`~/Games/Engage-Recomp` por defecto) y tus carpetas `exefs` y `romfs` de la versión `2.0.0`. Al ejecutarlo sobre una instalación previa actualiza en el lugar sin volver a copiar el juego.
3. Esperá la generación, compilación local y preparación inteligente de shaders. El registro queda en `installation.log`.
4. Ejecutá `--register-steam` (o añadí `Engage-Recomp.desktop` a Steam) para registrarlo como **Fire Emblem: Engage Recomp** con su arte personalizado (**no actives Proton**). Elegí 30, 60, 75, 90 o 120 FPS desde **F1 → Vídeo → Tasa de FPS**.

Para DLC se aceptan `<id>/romfs/...` o `<id>/...`. No se aceptan NSP/XCI/NCA cifrados. Se requiere Linux x86-64-v3 con `GLIBC >= 2.35` y Vulkan 1.3 (SteamOS lo incluye).

## Mods, Cobalt y trucos

Colocá cada mod (carpeta o `.zip` de Cobalt) en `~/Games/Engage-Recomp/mods/`: RomFS (`romfs/` o `Data/`), parches `2.0.0` (`.ips`, `.pchtxt`) y mods de Cobalt (`patches/`, `.zip` y `.nro`). Podés instalar o actualizar Cobalt desde **F1 → Cobalt** o desde el instalador. Los trucos van en `~/Games/Engage-Recomp/cheats.txt`. Ver [docs/MODS.md](docs/MODS.md).

## Windows x64

Extraé `Engage-Recomp-1.0.0-windows-x64.zip` y ejecutá `Install Engage.exe` (en actualizaciones dejá `ExeFS` y `RomFS` vacíos para conservar archivos del juego, partidas y mods). Luego iniciá `Play Engage.exe` o el acceso directo **Fire Emblem Engage Recomp**. Incluye barra nativa de progreso en porcentaje `engage-progress.exe`, modos **30 / 60 / 75 / 90 / 120 FPS**, menú `F1` bilingüe, gestor de Cobalt y Cloud Save. Ver [docs/BUILD-windows.md](docs/BUILD-windows.md).

## Guardado en la nube (OneDrive)

Disponible en **F1 → Cloud Save** usando tu cuenta personal de OneDrive (`rclone` + historial por ancestría):

- **Cubre las 13 ranuras:** `Auto`, `Global`, `Temporary` y `Manual0`–`Manual9`.
- **Sincronización bajo demanda de mods y trucos:** el botón **Sincronizar mods y trucos** sube lo que falte en OneDrive, descarga lo que falte localmente y fusiona secciones de `cheats.txt` sin borrar tus mods locales (`ENGAGE_CLOUD_MODS=0` para desactivar).
- **Respaldos y conflictos:** conserva los 15 respaldos más recientes en `save/.engage-cloud/backups/` y permite elegir versión local o de la nube en caso de conflicto.
- Documentación técnica completa: [docs/CLOUD-SAVE.md](docs/CLOUD-SAVE.md).
- Para desactivarlo al iniciar usá `ENGAGE_CLOUD_SAVE=0` (`ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS=0` omite la espera de subida al salir; por defecto `25000` ms).

## Licencias

Proyecto independiente y no oficial, sin afiliación con Nintendo. El código del proyecto está bajo licencia MIT; las licencias de terceros se detallan en [THIRD_PARTY.md](THIRD_PARTY.md) y [UPSTREAM.md](UPSTREAM.md). Desarrollado con asistencia de IA.
