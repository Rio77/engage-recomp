# Cobalt: análisis (fase 1)

Análisis para dar soporte a Cobalt, el cargador de mods de Fire Emblem Engage, en Engage Recomp. Cubre:

- los plugins `.nro`;
- los parches XML y de texto;
- el resto de lo que Cobalt hace en el juego.

Plan: `Plan-Cobalt.md`. El material está fuera del repo, en `/home/deck/Engage-Development/cobalt-research/`:

- `src/`: fuentes clonadas;
- `dl/`: Cobalt 1.31.0 y el corpus de GameBanana;
- `scripts/modscan.py`;
- los listados `*-symbols.txt` y `hook-targets.txt`.

Aquí no se incluye ni se redistribuye nada de terceros.

## 1. Qué es Cobalt

- **Código fuente:** es público en `github.com/Raytwo/Cobalt` (última versión v1.31.0, del 2026-08-18). El repo no
  tiene licencia y no compila tal cual: faltan los módulos `bootstrap`, `old_api`, `ozone_macro` y `../ex-build`.
  El README lo dice («For now, you don't! Use it as reference for plugins»). Por tanto trabajamos con su
  **binario**, que instala el usuario. El código fuente sirve de referencia.
- **Contenido de `release.zip`:**
  - `atmosphere/contents/0100A6301214E000/exefs/subsdk9` (2 MB);
  - `exefs/main.npdm`;
  - `engage/cobalt/cache.lut` (4,7 MB, tabla CAB → bundle para el catálogo).
- **`subsdk9` es un NSO, no un NRO.** Es un módulo más del exefs, como `subsdk0`, que nuestro generador ya
  recompila.
- **Sus segmentos:** text 0x29a000, ro 0xb6000, data 0x1b000 y bss 0x21000. Tiene 133 importaciones y 116
  exportaciones.
- **No necesita Skyline aparte.** Lleva dentro su propio motor de hooks (basado en exlaunch, el antiguo «ozone») y
  exporta la API de Skyline que usan los plugins:
  - `A64HookFunction`, `A64InlineHook`, `sky_memcpy`;
  - `getRegionAddress`, `skyline_tcp_send_raw`;
  - `__custom_init` y `__custom_fini`.
- **También exporta** la API de plugins `cobapi_*` y reenvíos `il2cpp_*` (`class_from_name`,
  `class_get_method_from_name`, `object_new`, `string_new`, `array_new`...).
- **Arranque:** rtld ejecuta su `DT_INIT` (`__custom_init`, 0x976c), que llama a su `main()`. Nuestro
  `runtime/main.c` ya hace esto con `module_init()` para `sdk`, `subsdk0` y `main`.
  1. `main()` comprueba que el juego es la versión 2.0.0 (`nn::oe::GetDisplayVersion`).
  2. Pone el registrador. Por TCP si cree que está en una Switch real; si `getRegionAddress(Text)` es `0x8004000`
     o `0x8504000`, decide que es un emulador y usa `svcOutputDebugString`.
  3. Escribe 14 instrucciones en `.text` de `main` con `Patch::in_text`: la ampliación de AssetTable y de la tabla
     de habilidades, y `DragonAttributeCommand::Get`.
  4. Instala hooks en `nn::fs::MountRom`, `nn::socket::Initialize` (×2) e `il2cpp_init`.
- **En `il2cpp_init`, ya con los metadatos cargados,** Cobalt:
  1. instala unos 80 hooks más;
  2. aplica los `.ips` de la raíz de cada mod con `Patch::in_text`;
  3. carga los `.nro` de la raíz de cada mod con `nn::ro` (`RegisterModuleInfo`, `GetBufferSize`, `LoadModule`,
     `LookupModuleSymbol("main")`) y llama a su `main`.
- **Zonas de trampolines:** Cobalt reserva dos zonas de 64 KB en su propio `.text` (0x24a000 y 0x25c000) donde su
  motor escribe código en tiempo de ejecución. Si emulamos `A64HookFunction` en el runtime, esas zonas no se usan.
- **`panic = abort`:** no hace falta desenrollar excepciones de Rust. Un pánico llama a
  `nn::err::ShowApplicationError` y aborta.

## 2. Estructura de los mods (`crates/mods`)

- **Raíz:** `sd:/engage/mods`. Cada mod es una **carpeta o un `.zip`**. Se ignoran los que empiezan por `.`, igual
  que nuestra convención para los apagados.
- **Orden de carga:** primero los mods con `config.yaml` que declaran `id` y `dependencies`, ordenados por
  dependencias; después los demás, por orden alfabético de ruta. Si falta una dependencia, Cobalt entra en pánico.
- **Rutas:** se resuelven de forma relativa a la raíz del mod y sin distinguir mayúsculas.
  - `Data/StreamingAssets/...`: reemplaza o añade archivos de la RomFS. Para eso engancha
    `AssetBundle.LoadFromFileAsync`. Nuestro `fs.c` ya hace lo mismo.
  - `Data/StreamingAssets/aa/Switch/**/*.bundle` **nuevos**: Cobalt les crea un catálogo de Addressables
    (`catalog/synthesize.rs`) y lo guarda en `<mod>/Data/StreamingAssets/aa/Switch/catalog.json`, o en
    `sd:/engage/cobalt/catalogs/` si el mod es un zip. Lo registra con `Addressables.AddResourceLocator`. **Sin
    esto, el juego no encuentra los bundles nuevos** (trajes nuevos, por ejemplo).
  - `patches/xml/<Libro>.xml`: fusión XML (ver 3).
  - `patches/msbt/message/<región>/<idioma>/<archivo>.txt`, o `patches/msbt/message/<archivo>.txt` para todos los
    idiomas: fusión de texto (ver 4).
  - `patches/scripts/<ruta>`: reemplazo de scripts Lua (`TextAssetBundle` con ruta `Scripts/...`).
  - `*.ips` y `*.nro` **en la raíz del mod**: parches de código y plugins.
  - Otros añadidos de `sprite.rs`, `audio/*` y `vibrationevents.rs`: iconos y sprites, bancos de sonido Wwise y
    vibración.
- **Archivos propios de Cobalt:**
  - `sd:/engage/config` (ajustes);
  - `sd:/engage/cobalt/cache.lut`;
  - `sd:/engage_patches/` (si existe, Cobalt vuelca ahí los XML fusionados).

## 3. Parches XML

- **Formato:** el `patches/xml/<Libro>.xml` de un mod es una **copia completa** del XML del juego, con los cambios
  del mod. Por ejemplo `Skill.xml` (2,1 MB), `God.xml`, `AssetTable.xml` (5,2 MB), `Item.xml` o `Shop.xml`.
- **Aplicación:** Cobalt engancha `StructData<T>.Import(byte[] data, string path, string sheet)` (`0x35faa80`) y
  `StructDataArray<T>.Import` (`0x35f7870`). Si hay parches para `path`, los fusiona con
  `cobalt_xml_merge::merge_all(base, patches)` y cambia `data` antes de llamar al original. Guarda el resultado en
  caché hasta `Database.Release`.
- **Fusión (`cobalt_xml_merge` 0.5.7, MIT):**
  1. Corta el texto en etiquetas, sin espacios y sin comentarios.
  2. Hace un diff Myers (`imara-diff`) de cada parche contra el **original**.
  3. Aplica las inserciones, los borrados y los reemplazos sobre el original, en orden de carga. Así dos mods que
     tocan filas distintas no se pisan.
- **Llamadas:** los dos `Import` se llaman **solo de forma indirecta**, por puntero de método, nunca con `bl`
  directo. Nuestro despacho (`hle_override`) puede engancharlos sin recompilar.

## 4. Parches de texto (MSBT)

- **Formato:** «astra script», texto UTF-8 en bloques `[ETIQUETA]\ntexto\n\n`. Lo lee la librería `astra_formats`
  (thane98). Ejemplo: `MIID_MarthRapierGlowPlayer`.
- **Aplicación:** Cobalt engancha el constructor de `App.TextAssetBundle` para las rutas `Message/...`.
  1. Si existe, aplica `patches/msbt/<ruta en minúsculas>.txt`.
  2. Si no, aplica `patches/msbt/message/<nombre>.txt` (todos los idiomas, salvo los `Puppet` y `Sound`).
  3. Para cada capa, sustituye o añade las etiquetas. Después vuelve a serializar el MSBT.
- **Otros cambios de texto:** con `Language.ReflectSetting` añade un MSBT virtual (los textos de Phoenix Mode) y
  recarga su propia localización.

## 5. Plugins `.nro` (corpus de 7)

| Plugin | Tamaño | Usa de Cobalt / Skyline |
|---|---|---|
| FPS Settings 1.0.x | 112 KB | `A64HookFunction`, `cobapi_*` (menús, eventos, clases inyectadas), `il2cpp_*` |
| My Code Mods 2.0.3 | 444 KB | `A64HookFunction`, `sky_memcpy`, `cobapi_*`, `il2cpp_*` |
| Bad's Cheat & QoL | 316 KB | `cobapi_*` (menús, scripts), `il2cpp_*` |
| More Promotions | 88 KB | `A64HookFunction` |
| Autolevel / NG+ 1.4 | 264 KB | `A64HookFunction`, `sky_memcpy` |
| Unit Expansion | 56 KB | **`A64InlineHook`** |
| Outfit Customizer 2.8.4c | 1 MB | `A64HookFunction`, `sky_memcpy`, `cobapi_*` |

- **Importaciones:** todos importan solo de tres sitios:
  - **Cobalt (`subsdk9`):** la API de Skyline, `cobapi_*` e `il2cpp_*`;
  - **el SDK del juego:** pthread (TLS emulada con `pthread_key`), `memcpy`, `nn::fs`, `nn::err` y
    `nn::os::GenerateRandomBytes`;
  - **`main`:** `malloc`, `calloc` y `free`.
- **Única importación sin resolver:** `__nro_header_start` (débil).
- **Exportaciones:** `main`, `__custom_init`/`__custom_fini` y sus funciones de hook.

## 6. Hooks: cómo llega el juego a cada función enganchada

Resolví los 75 hooks del código de Cobalt con los offsets de `engage-il2cpp` y conté, en `main`, las llamadas `bl`
directas y los punteros que tiene cada destino (`hook-targets.txt`):

| Cómo se llama | Hooks | Consecuencia para nosotros |
|---|---|---|
| Solo indirecta (vtable, puntero de método) | 20 | `hle_override` en el despacho basta: funciona sin recompilar |
| Directa e indirecta | 31 | hace falta una comprobación compilada en la función |
| Solo directa | 1 | ídem |
| Funciones del SDK llamadas por PLT (`MountRom`, `socket::Initialize`) | 3 | despacho: funciona sin recompilar |
| Sin resolver todavía (sobrecargas, clases anidadas) | 19 | se verán en ejecución |
| `il2cpp_init` (`0x40bc00`, 1 `bl` directo desde `0x591c78`) | 1 | **imprescindible**: de él cuelga todo lo demás |

**Conclusión:** el despacho no basta. Los hooks de funciones llamadas directamente necesitan un punto de desvío
compilado en la propia función. Esa es la decisión de la investigación I2:

- **(a)** una comprobación en la entrada de todas las funciones; se mide su coste;
- **(b)** solo en las funciones enganchadas, con «Close and Rebuild».

Si se elige (b), para no encadenar rebuilds conviene:

- compilar siempre el desvío de `il2cpp_init`;
- hacer un **arranque de sondeo**: se ejecuta Cobalt hasta terminar los `main` de los plugins, se registran todos
  los hooks pedidos y después se recompilan.

Los otros mecanismos:

- **`A64InlineHook`** (Unit Expansion) necesita un sitio compilado en la instrucción, como las variantes.
- **`sky_memcpy` y `Patch::in_text`** sobre `.text` son variantes de instrucción, como los mods de código actuales.
  Las 14 de Cobalt son fijas.

## 7. Qué hay que emular o cambiar en el runtime

| Pieza | Estado hoy | Qué hace falta |
|---|---|---|
| Cargar `subsdk9` | El cargador carga `main`, `sdk` y `subsdk0` (4 huecos) | Cargarlo como cuarto módulo en una base fija, ejecutar su `DT_INIT` y tener su tabla de funciones |
| API de Skyline | — | `A64HookFunction`, `A64InlineHook`, `sky_memcpy`, `getRegionAddress` (devolver la base real `0x7000000000`) y `skyline_tcp_send_raw` (a nuestro log), sustituidas en el binario de Cobalt con `--hle` |
| `nn::ro` | `engage_ro.c`: solo listas vacías y `LookupSymbol` | `RegisterModuleInfo`, `GetBufferSize` y `LoadModule` (el `.nro` ya recompilado se mapea en una base fija, identificado por su hash) y `LookupModuleSymbol` |
| SD (`sd:`) | `fsp-srv` 18 → `<save>/sdcard` | Redirigir `sd:/engage/mods` → `<datos>/mods`; el resto de `sd:/engage/...`, a una carpeta propia |
| Sockets | Sin `bsd:u` | Lo mínimo para el registrador TCP: `bind` y `listen` bien, `accept` que espera sin fin. Si falla, Cobalt **aborta** (`unwrap`) |
| Red / actualizador | `nifm` siempre sin conexión | Nada: el actualizador falla sin consecuencias y nunca escribe en la SD |
| `nn::err::ShowApplicationError` | — | Llevar el mensaje al log y a un aviso |
| `nn::oe::GetDisplayVersion` | Sin emular | Debe devolver `2.0.0`. Con una cadena vacía, Cobalt aborta (`expect` al leerla); con otra versión, se desactiva |
| Mods `.zip` | `modpatch` solo lee carpetas | Cobalt los lee él mismo. Basta con listarlos en F1 |

## 8. Corpus y resultado esperado

| Mod | Tipo | Con el Cobalt real |
|---|---|---|
| Free Emblem Training (`God.xml`) / 1 Bond Fragment | XML | Fusión al importar `God` (hook indirecto) |
| Cheap Skill Inheritance, versión Cobalt (`Skill.xml`) | XML | ídem |
| Emblem Weapons Unlocked | XML (`AssetTable`, `Item`, `Shop`) + texto (`item.txt` en 11 idiomas) | Fusión XML + MSBT (`TextAssetBundle..ctor`, a verificar si es directo) |
| Better Shop v4 | RomFS (`shop.xml.bundle`) | Ya funciona hoy |
| Los 7 plugins | `.nro` | Dependen de I1, I2 e I3 |

## 9. Decisión

**Ejecutar el Cobalt real, recompilado.**

- **Es la única vía para los plugins:** todos dependen de las exportaciones de Cobalt (`cobapi_*`, `il2cpp_*` y la
  API de Skyline).
- **Trae gratis** la fusión XML y de texto, los catálogos de bundles nuevos, los sprites, el audio, los scripts y su
  menú.
- **Encaja con lo que ya hay:** es un NSO, como los módulos que ya recompilamos, y su arranque coincide con el del
  runtime.
- **La alternativa nativa queda como reserva** (I6) si Cobalt no puede arrancar: portar `cobalt_xml_merge` y la
  fusión de MSBT.

**Riesgos que la investigación debe despejar:**

- **I1:** que el `subsdk9` recompilado arranque, con su TLS, hilos y asignador.
- **I2:** el coste del desvío en las llamadas directas.
- **I4:** los sockets mínimos.
- **19 hooks** de destino aún sin resolver.
