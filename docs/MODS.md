# Mods and cheats / Mods y cheats

## English

> **Experimental:** mod and Cobalt support is experimental; if a mod or plugin breaks something, switch it off in
> **F1 → Cheats & Mods** or **F1 → Cobalt** (or rename its folder / `.zip` with a leading dot) and tell us which one.

Put each mod in its own folder (or as a Cobalt `.zip` archive) inside `mods/` in the game folder, next to `save/` and
`cheats.txt`. The game folder is `~/Games/Engage-Recomp` unless you installed it elsewhere (on the Steam Deck:
`/home/deck/Games/Engage-Recomp`), so a mod goes in `~/Games/Engage-Recomp/mods/<mod>/` and cheats in
`~/Games/Engage-Recomp/cheats.txt`. **F1 → Cheats & Mods** and **F1 → Cobalt** show the exact paths of your installation.

### Installing Cobalt (XML / MSBT patches, `.zip` mods, `.nro` plugins)

Cobalt is **not bundled** with Engage Recomp, but the Linux installer offers to download and install the latest official release from [Raytwo/Cobalt](https://github.com/Raytwo/Cobalt/releases) automatically (extracting only the required `subsdk9` and `cache.lut` files into `mods/Cobalt/` and probing its hooks during setup). To install manually instead:

1. Download a Cobalt release zip (for Fire Emblem Engage 2.0.0) and extract it into `~/Games/Engage-Recomp/mods/Cobalt/`
   so that `mods/Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9` exists.
2. Put your Cobalt mods (folders with `patches/`, `Data/`, `plugins/*.nro`, or `.zip` archives) into
   `~/Games/Engage-Recomp/mods/`.
3. Open **F1 → Cobalt** (or **F1 → Quit**) and select **Close and Rebuild** once.

Engage Recomp automatically compiles Cobalt and any active `.nro` plugins into `extracted/engagemods.so`, probes their
required hooks and patches, and incrementally rebuilds only the touched functions of `extracted/engagegame.so`.
Cobalt's runtime cache and generated patches are stored under `~/Games/Engage-Recomp/cobalt-sd/`.

### Game files (RomFS)

- **Atmosphere / emulator layout:** the mod's `romfs/` folder (also under `contents/0100A6301214E000/romfs/`). Files
  replace the game's files of the same path and add new ones; later mods (by name) win. No rebuild needed.
- **Cobalt layout (`Data/`):** works natively without Cobalt for file replacement, and is handed to Cobalt when Cobalt
  is active (so Cobalt can also register new Addressables bundles and merge XML/MSBT files).

### Code patches

- **Atmosphere exefs patches:** `mods/<Mod>/.../<build id>.ips`, as in `atmosphere/exefs_patches/<name>/`.
- **Cobalt:** `*.ips` at the root of the mod's folder (Cobalt applies them to the game's code).
- **IPSwitch:** `*.pchtxt` anywhere in the mod's folder.

Only code patches for Engage **2.0.0** (main build id `8C08B9719E085F91847B5E0F935D9488`) are used; files for other parts
of the game or other versions are skipped. A folder or `.zip` whose name starts with a dot is switched off. Mods apply
in name order: where two change the same byte, the later one wins.

What a mod needs depends on what it changes, and the game works it out automatically:

| Mod type | Needs a rebuild? |
|---|---|
| RomFS files (`romfs/` or `Data/`), XML/MSBT patches (once Cobalt is built), `.zip` asset/XML mods | No: applied when the game starts. |
| Game data patches (`.rodata` / `.data`: values, tables, limits) | No: applied when the game starts. |
| Game code patches (`.text` instructions), Cobalt itself, or new `.nro` plugins | Yes, once (**Close and Rebuild**): compiles `engagemods.so` and incrementally rebuilds only the touched code chunks. |
| Code jumping to new code it adds | Yes, a full rebuild (the game's functions are re-split). |

Cheats in `cheats.txt` follow the same rule: cheats that only write memory (money, items, stats) work right away;
cheats that patch an instruction (multipliers such as "Exp x2") need it compiled in.

When a mod, plugin, or cheat needs a rebuild, the game lists it for a few seconds at start. **F1 → Mods** lists Cobalt's
status and each mod, letting you switch it on or off (its folder or `.zip` is renamed with a leading dot; **Restart**
applies it: mods are read at boot, cheats switch live). **Close and Rebuild** (at the end of Cheats / Mods when needed,
and in Quit) compiles in what is missing.

Updating Engage Recomp keeps `engagegame.so` and `engagemods.so` when the new version uses the same `GAMELIB_ID`,
rebuilding only what is missing.

### Developer & A/B environment toggles

- `ENGAGE_MODS=0`: disable all native mods.
- `ENGAGE_COBALT=0`: disable Cobalt (`subsdk9`) and plugins without deleting files.
- `ENGAGE_PLUGIN_HOOKS=0`: disable compiled function/inline hook dispatch (for A/B performance checks).
- `ENGAGE_COBALT_SD=0`: disable `sd:/engage/mods` → `<data root>/mods` redirection.
- `LARECOMP_MODS=<folder>`: read mods from an alternate directory.

---

## Español

> **Experimental:** la compatibilidad con mods y Cobalt es experimental; si un mod o plugin rompe algo, apágalo en
> **F1 → Cheats & Mods** o **F1 → Cobalt** (o pon un punto delante del nombre de su carpeta o `.zip`) y cuéntanos cuál.

Pon cada mod en su propia carpeta (o como archivo `.zip` de Cobalt) dentro de `mods/`, en la carpeta del juego, junto a
`save/` y `cheats.txt`. La carpeta del juego es `~/Games/Engage-Recomp` salvo que lo instalaras en otro sitio (en la
Steam Deck: `/home/deck/Games/Engage-Recomp`), así que un mod va en `~/Games/Engage-Recomp/mods/<mod>/` y los cheats en
`~/Games/Engage-Recomp/cheats.txt`. **F1 → Cheats & Mods** y **F1 → Cobalt** muestran las rutas exactas de tu instalación.

### Instalar Cobalt (parches XML / MSBT, mods `.zip`, plugins `.nro`)

Cobalt **no viene incluido** en Engage Recomp, pero el instalador de Linux ofrece descargarlo e instalarlo automáticamente desde el repositorio oficial ([Raytwo/Cobalt](https://github.com/Raytwo/Cobalt/releases)), colocando únicamente los archivos necesarios (`subsdk9` y `cache.lut`) en `mods/Cobalt/` y compilando sus hooks durante la instalación. Para instalarlo manualmente:

1. Descarga un release zip de Cobalt (para Fire Emblem Engage 2.0.0) y extráelo en `~/Games/Engage-Recomp/mods/Cobalt/`
   de forma que exista `mods/Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9`.
2. Pon tus mods de Cobalt (carpetas con `patches/`, `Data/`, `plugins/*.nro`, o archivos `.zip`) dentro de
   `~/Games/Engage-Recomp/mods/`.
3. Abre **F1 → Cobalt** (o **F1 → Quit**) y selecciona **Close and Rebuild** una vez.

Engage Recomp compila automáticamente Cobalt y los plugins `.nro` activos en `extracted/engagemods.so`, sondea los hooks
y parches que necesitan y recompila de forma incremental solo las funciones tocadas de `extracted/engagegame.so`. La
caché y los parches fusionados de Cobalt se guardan en `~/Games/Engage-Recomp/cobalt-sd/`.

### Archivos del juego (RomFS)

- **Formato Atmosphere / emulador:** la carpeta `romfs/` del mod (también bajo `contents/0100A6301214E000/romfs/`). Sus
  archivos reemplazan a los del juego con la misma ruta y añaden los nuevos; si dos mods traen el mismo archivo, gana el
  último por nombre. No hace falta recompilar.
- **Formato Cobalt (`Data/`):** funciona de forma nativa sin Cobalt para reemplazar archivos, y pasa a ser gestionado por
  Cobalt cuando Cobalt está activo (permitiendo además añadir nuevos bundles de Addressables y fusionar XML/MSBT).

### Parches de código

- **Parches exefs de Atmosphere:** `mods/<Mod>/.../<build id>.ips`, como en `atmosphere/exefs_patches/<nombre>/`.
- **Cobalt:** archivos `*.ips` en la raíz de la carpeta del mod.
- **IPSwitch:** archivos `*.pchtxt` en cualquier lugar de la carpeta del mod.

Solo se usan los parches de código para Engage **2.0.0**; los de otras partes del juego u otras versiones se omiten. Una
carpeta o `.zip` cuyo nombre empieza con un punto queda desactivado. Los mods se aplican por orden de nombre: si dos
cambian el mismo byte, gana el último.

Lo que necesita un mod depende de lo que cambia, y el juego lo deduce automáticamente:

| Tipo de mod | ¿Hay que recompilar? |
|---|---|
| Archivos RomFS (`romfs/` o `Data/`), parches XML/MSBT (con Cobalt ya compilado), mods `.zip` de assets/XML | No: se aplica al iniciar el juego. |
| Parches de datos (`.rodata` / `.data`: valores, tablas, límites) | No: se aplica al iniciar el juego. |
| Parches de código (`.text`), el propio Cobalt o plugins `.nro` nuevos | Sí, una vez (**Close and Rebuild**): compila `engagemods.so` y recompila incrementalmente solo los bloques tocados. |
| Código que salta a código nuevo que añade | Sí, una recompilación completa (se reparten de nuevo las funciones del juego). |

Los cheats de `cheats.txt` siguen la misma regla: los que solo escriben memoria (dinero, objetos, estadísticas)
funcionan enseguida; los que parchean una instrucción (multiplicadores como "Exp x2") necesitan compilarse.

Cuando un mod, plugin o cheat necesita recompilar, el juego lo indica unos segundos al iniciar. **F1 → Mods** muestra el
estado de Cobalt y cada mod para encenderlo o apagarlo (renombra su carpeta o `.zip` con un punto delante; **Restart**
lo aplica: los mods se leen al arrancar el juego, los cheats cambian en caliente). **Close and Rebuild** (al final de
Cheats / Mods cuando hace falta, y en Quit) compila lo que falta.

Al actualizar Engage Recomp se conservan `engagegame.so` y `engagemods.so` cuando la versión nueva usa el mismo
`GAMELIB_ID`, recompilando solo lo que falte.

### Variables de entorno para desarrolladores y pruebas A/B

- `ENGAGE_MODS=0`: desactiva todos los mods nativos.
- `ENGAGE_COBALT=0`: desactiva Cobalt (`subsdk9`) y sus plugins sin borrar archivos.
- `ENGAGE_PLUGIN_HOOKS=0`: desactiva el despacho de hooks compilados (para pruebas A/B de rendimiento).
- `ENGAGE_COBALT_SD=0`: desactiva la redirección `sd:/engage/mods` → `<data root>/mods`.
- `LARECOMP_MODS=<carpeta>`: lee los mods desde otra carpeta.
