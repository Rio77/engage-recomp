# Engage Recomp para Windows x64

## Instalar y jugar

1. Extrae el ZIP en una carpeta temporal y abre `Install Engage.exe`.
2. Elige una carpeta de instalación, el ExeFS y el RomFS completos de Engage 2.0.0. Si tienes DLC extraído, selecciona la carpeta que contiene los title IDs.
3. Abre `Play Engage.exe` desde la carpeta de instalación. La compilación inicial registra el progreso en `installation.log`.
4. Para actualizar, abre el instalador de la nueva versión, selecciona la misma carpeta y deja ExeFS y RomFS vacíos. Cierra el juego antes de actualizar.

El runtime requiere Windows 11 x64, una CPU x86-64-v3 y un controlador Vulkan 1.3 compatible. Los juegos guardados, mods, cheats y Amiibo residen en la carpeta de instalación. El instalador puede descargar Cobalt si falta. También puedes copiar manualmente la versión de Switch en `mods/Cobalt`. El lanzador genera las bibliotecas localmente.

En `F1 → Video → Frame rate` puedes elegir 30, 60, 75, 90 o 120 FPS. El ajuste se guarda y se aplica durante el juego. La frecuencia visible depende también de la pantalla y del rendimiento de la escena.

### Cloud Save (OneDrive)

Desde **F1 → Cloud Save** puedes vincular tu cuenta personal de OneDrive para sincronizar todas las ranuras de Fire Emblem Engage (`Auto`, `Global`, `Temporary` y `Manual0`–`Manual9`) y usar el botón bajo demanda **Sync mods & cheats** para comparar `mods/` y `cheats.txt`, subiendo lo que falte en la nube y descargando lo que falte localmente sin borrar mods locales ni cambiar su estado activo/desactivado (`.`). Cada descarga guarda automáticamente una copia local previa en `save/.engage-cloud/backups/` (últimas 15) o `.cloud-save/mods-backups/` (últimos 5 respaldos de `cheats.txt`). Ante conflictos de partidas por cambios sin conexión, puedes elegir qué copia conservar desde **F1 → Cloud Save**, o **Disconnect OneDrive** para desvincular la cuenta. Puedes deshabilitarlo al iniciar con `ENGAGE_CLOUD_SAVE=0` (`ENGAGE_CLOUD_MODS=0` para desactivar el botón de mods/cheats, o `ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS=0` para omitir la espera al cerrar; `25000` ms por defecto).

## Install and play

1. Extract the ZIP to a temporary folder and open `Install Engage.exe`.
2. Select an installation folder and the complete Engage 2.0.0 ExeFS and RomFS. To add extracted DLC, select the folder containing the title IDs.
3. Open `Play Engage.exe` in the installation folder. Initial compilation progress appears in `installation.log`.
4. To update, close the game, open the new installer, select the same destination, and leave ExeFS and RomFS empty.

The runtime requires x64 Windows 11, an x86-64-v3 CPU and a compatible Vulkan 1.3 driver. Saves, mods, cheats and Amiibo live in the installation folder. The installer can download Cobalt if it is missing. You can also copy its Switch release into `mods/Cobalt` manually. The launcher builds the libraries locally.

Choose 30, 60, 75, 90 or 120 FPS in `F1 → Video → Frame rate`. Changes take effect during play and are saved. The visible frame rate also depends on the display and the scene's performance.

### Cloud Save (OneDrive)

Open **F1 → Cloud Save** to link your personal OneDrive account and synchronize all Fire Emblem Engage slots (`Auto`, `Global`, `Temporary`, and `Manual0`–`Manual9`), and use the on-demand **Sync mods & cheats** button to upload missing local mods to OneDrive, download missing cloud mods locally, and merge missing `cheats.txt` sections while keeping local enabled/disabled `.` states untouched. Local saves and pre-merge `cheats.txt` files are backed up automatically (`save/.engage-cloud/backups/` keeps 15; `.cloud-save/mods-backups/` keeps 5). If offline save edits diverge on both devices, resolve conflicts from **F1 → Cloud Save**, or unlink with **Disconnect OneDrive**. Set `ENGAGE_CLOUD_SAVE=0` to disable Cloud Save (`ENGAGE_CLOUD_MODS=0` to hide the mods/cheats button; `ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS=0` skips waiting on upload at exit; default `25000` ms).

The optional shader preparation runs after installation is active. The game can build shaders during play if preparation is skipped or interrupted. To run it again, call `"Play Engage.exe" --prepare-shaders` from the installation folder.

## Build

In an MSYS2 UCRT64 shell with Clang, LLD, NASM, SDL3, Vulkan, shaderc, VMA and the usual build tools installed, run `make deps-windows` and then:

```sh
make B=build/windows-lgpl DEPS=build/deps-win RELEASE=1 build/windows-lgpl/engage-recomp.exe
```

Use the pinned Zig from `tools/fetch_zig.sh`. In PowerShell, run `tools/windows/build-kit.ps1` with the path to the UCRT64 directory and a native Windows Python environment containing the pinned dependencies in `tools/linux/generator_helper.sh`.

For a development build, omit `RELEASE=1` and put the UCRT64 DLL directory on `PATH`. Run the synthetic ABI fixtures from PowerShell with `tools/tests/test_windows_libraries.ps1 -Build build/windows -Zig build/zig/zig.exe`.

The package build writes the verification hash and the corresponding-source archives beside the installer ZIP. The checkout and the extracted package are audited before the ZIP is produced.

Use `tools/windows/test-play.ps1` with a generated DLL and an extracted game folder to capture a boot frame and record frame times. Optional save and shader-cache directories are copied into the test run. To compare rendering changes, run the same replay three times for each configuration with matching cache state and review the raw `frames.csv` files along with the final screenshots.
