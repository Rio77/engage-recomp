# Mods and cheats / Mods y cheats

## English

> **Experimental:** mod support is new; if a mod breaks something, switch it off in F1 > Mods (or rename its folder
> with a leading dot) and tell us which one.

Put each mod, unzipped, in its own folder inside `mods/` in the game folder, next to `save/` and `cheats.txt`. The
game folder is `~/Games/Engage-Recomp` unless you installed it elsewhere (on the Steam Deck:
`/home/deck/Games/Engage-Recomp`), so a mod goes in `~/Games/Engage-Recomp/mods/<mod>/` and cheats in
`~/Games/Engage-Recomp/cheats.txt`. F1 > Cheats and F1 > Mods show the exact paths of your installation.

**Game files (RomFS):** the mod's `romfs/` folder (as for Atmosphere's LayeredFS or an emulator; also under
`contents/0100A6301214E000/romfs/`), or Cobalt's `Data/` folder at the mod's root. Its files replace the game's files
of the same path (and new ones are added); where two mods have the same file, the later one (by name) wins. Nothing
to rebuild. Cobalt's own features - plugins (`.nro`) and the XML / text patches in its `patches/` folder - aren't
supported yet: F1 > Mods says so.

**Code patches:**

- **Atmosphere exefs patches:** `mods/<Mod>/.../<build id>.ips`, as in `atmosphere/exefs_patches/<name>/`.
- **Cobalt:** `*.ips` at the root of the mod's folder (Cobalt applies them to the game's code).
- **IPSwitch:** `*.pchtxt` anywhere in the mod's folder.

Only code patches for Engage **2.0.0** (main build id `8C08B9719E085F91847B5E0F935D9488`) are used; files for other parts
of the game or other versions are skipped. A folder whose name starts with a dot is switched off. Mods apply in name
order: where two change the same byte, the later one wins. Zipped mods are not read yet.

What a mod needs depends on what it changes, and the game works it out from the patch itself:

| It changes | Needs a rebuild? |
|---|---|
| Game data (`.rodata` / `.data`: values, tables, limits) | No: applied when the game starts. |
| Game code (`.text`: instructions) | Yes, once: the recompiled game is native code, so the new instructions are compiled in. Only the code the mod touches is rebuilt (usually a few minutes). |
| Code jumping to new code it adds | Yes, a full rebuild (the game's functions are re-split). |

Cheats in `cheats.txt` follow the same rule: cheats that only write memory (money, items, stats) work right away;
cheats that patch an instruction (multipliers such as "Exp x2") need it compiled in.

When a mod or a cheat needs a rebuild, the game lists them for a few seconds at start. **F1 → Mods** lists each mod
with its state and switches it on or off (its folder is renamed with a leading dot; **Restart** applies it: mods are
read when the game starts, cheats switch live). **Close and Rebuild** (at the end of Cheats / Mods when needed, and in
Quit) compiles in what is missing. A mod whose code isn't
compiled in is not applied at all (half a mod could break the game).

Updating Engage Recomp keeps the compiled game library when the new version uses the same one, with or without
cheats and mods: only what they need beyond it is rebuilt.

Developers: `ENGAGE_MODS=0` applies no mods; `LARECOMP_MODS=<folder>` reads them from another folder. The generator,
the installer and the runtime read mods the same way (`tools/modpatch.py`, `runtime/hle/modpatch.c`).

## Español

> **Experimental:** la compatibilidad con mods es nueva; si un mod rompe algo, apágalo en F1 > Mods (o pon un punto
> delante del nombre de su carpeta) y cuéntanos cuál.

Pon cada mod, descomprimido, en su propia carpeta dentro de `mods/`, en la carpeta del juego, junto a `save/` y
`cheats.txt`. La carpeta del juego es `~/Games/Engage-Recomp` salvo que lo instalaras en otro sitio (en la Steam Deck:
`/home/deck/Games/Engage-Recomp`), así que un mod va en `~/Games/Engage-Recomp/mods/<mod>/` y los cheats en
`~/Games/Engage-Recomp/cheats.txt`. F1 > Cheats y F1 > Mods muestran las rutas exactas de tu instalación.

**Archivos del juego (RomFS):** la carpeta `romfs/` del mod (como para LayeredFS de Atmosphere o un emulador; también
bajo `contents/0100A6301214E000/romfs/`), o la carpeta `Data/` de Cobalt en la raíz del mod. Sus archivos reemplazan a
los del juego con la misma ruta (y los nuevos se añaden); si dos mods traen el mismo archivo, gana el último por
nombre. No hace falta recompilar. Las funciones propias de Cobalt - plugins (`.nro`) y los parches XML / de texto de su
carpeta `patches/` - aún no son compatibles: F1 > Mods lo indica.

**Parches de código:**

- **Parches exefs de Atmosphere:** `mods/<Mod>/.../<build id>.ips`, como en `atmosphere/exefs_patches/<nombre>/`.
- **Cobalt:** archivos `*.ips` en la raíz de la carpeta del mod.
- **IPSwitch:** archivos `*.pchtxt` en cualquier lugar de la carpeta del mod.

Solo se usan los parches de código para Engage **2.0.0**; los de otras partes del juego u otras versiones se omiten. Una carpeta
cuyo nombre empieza con un punto queda desactivada. Los mods se aplican por orden de nombre: si dos cambian el mismo
byte, gana el último. Todavía no se leen mods comprimidos en zip.

Lo que necesita un mod depende de lo que cambia, y el juego lo deduce del propio parche:

| Cambia | ¿Hay que recompilar? |
|---|---|
| Datos del juego (`.rodata` / `.data`: valores, tablas, límites) | No: se aplica al iniciar el juego. |
| Código del juego (`.text`: instrucciones) | Sí, una vez: el juego recompilado es código nativo, así que las instrucciones nuevas se compilan. Solo se recompila el código que toca el mod (normalmente unos minutos). |
| Código que salta a código nuevo que añade | Sí, una recompilación completa (se reparten de nuevo las funciones del juego). |

Los cheats de `cheats.txt` siguen la misma regla: los que solo escriben memoria (dinero, objetos, estadísticas)
funcionan enseguida; los que parchean una instrucción (multiplicadores como "Exp x2") necesitan compilarse.

Cuando un mod o un cheat necesita recompilar, el juego los enumera unos segundos al iniciar. **F1 → Mods** muestra
cada mod con su estado y permite encenderlo o apagarlo (se renombra su carpeta con un punto delante; **Restart** lo
aplica: los mods se leen al arrancar el juego, los cheats cambian en caliente). **Close and Rebuild** (al final de
Cheats / Mods cuando hace falta, y en Quit) compila lo que falta. Un mod cuyo código no está
compilado no se aplica en absoluto (medio mod podría romper el juego).

Al actualizar Engage Recomp se conserva la librería del juego ya compilada cuando la versión nueva usa la misma, con o
sin cheats y mods: solo se recompila lo que estos necesiten además.
