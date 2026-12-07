<p align="center">
  <img src="docs/icon/engage.png" alt="Logo" width="300">
</p>

# Engage Recomp

Experimental native Linux recompilation of **Fire Emblem Engage 2.0.0**, aimed
at Steam Deck. Version **0.3.11** uses static ARM64-to-C translation and a Vulkan
runtime derived from [FE3H Recomp](https://gitlab.com/onerag90/fe3h-recomp) and
[LASRecomp](https://github.com/peiikai/LASRecomp).

**You must supply your own extracted ExeFS and RomFS, with the 2.0.0 update
applied to the base game.** Update-only files are insufficient. No game files,
recompiled game library, saves, mods, or shader cache are distributed.

## What's new in 0.3.11

- **Automatic in-place updates:** when running the installer against an existing Engage Recomp folder, it now automatically detects the existing installation and updates it in place — no need to select your ExeFS/RomFS dump again or copy ~17 GiB of game files again.
- **Smart DLC detection:** during an in-place update, the installer checks which official Fire Emblem Engage DLCs (`0100A6301214F001` Expansion Pass Waves 1–4 and `0100A6301214F002` Order of Heroes Item Set) are already installed, automatically skips the DLC prompt when all are present, and only offers to add missing DLCs (merging them cleanly into `extracted/dlc/` without touching existing files).
- **Smart Cobalt version detection:** records the installed Cobalt release (`tag` + `subsdk9` SHA-256, and recognizes pre-existing `v1.31.0` installs), checks `Raytwo/Cobalt` on GitHub before asking, and only prompts to update when a newer release is available (skipping the prompt automatically when already up to date or offline).
- **Steam shortcut display name:** generated launchers (`Engage-Recomp.desktop` and desktop app registration) now use **`Fire Emblem: Engage Recomp`** as the display name while keeping `Engage-Recomp.sh` intact for existing shortcuts.
- **Instant upgrades when codegen matches:** `engagegame.so` (and `engagemods.so`) are only rebuilt when `GAMELIB_ID`, mods/patches, or Cobalt require it, keeping updates from `0.3.10` virtually instant while still upgrading `0.3.9` and earlier seamlessly.

### Previous (0.3.10)

- **Stutter-free Somniel exploration:** pre-warmed `DEVICE_LOCAL` VMA texture pool for decoded ASTC images (auto-sized by VRAM: `3456 MiB` on `>= 6 GiB` devices such as Steam Deck, `1536 MiB` on `>= 4 GiB`; `ENGAGE_VMA_TEX_POOL_MB`), eliminating mid-walk `vkAllocateMemory` stalls across Somniel and battle-to-Somniel reloads, alongside faster Vulkan descriptor-set, dynamic-state, and texture-view hot paths.
- **Higher 3D combat FPS (Divine Paralogues & heavy battles):** ARM64-to-C codegen improvements (`engage-035-perf-v8`) with inline `FPCR.FZ` scalar/SIMD fast paths, localized `NZCV` flags, and register-only SIMD loops, combined with runtime CPU optimizations (64 KB 2-way `rt_dispatch` cache, native `libm` HLE math, TLS `pthread_getspecific` cache, zero-frame leaf `guest_mem_validate_range`, AVX 128-bit `engage_ldxp`, and targeted thread pause polling).
- **Somniel outfits + Cobalt fix:** preserves negated `ConditionFlags` bits for both vanilla (`512 B`) and Cobalt (`1024 B`) bitsets so mounted/unique units such as Alfred never T-pose at battle start even with Cobalt enabled.
- *Upgrade note:* updating from `0.3.9` or earlier automatically recompiles `engagegame.so` (and `engagemods.so` if Cobalt is enabled) for the new `engage-035-perf-v8` codegen while preserving saves, Amiibo, mods, cheats, shaders, and settings.

### Previous (0.3.9)

- **Major stutter & hitch reduction:** GPU compute ASTC LDR texture decoding, async GPU buffer copies (`vkCmdCopyBuffer`) with repeated-readback promotion and copy-hazard cooldown, deferred `ALIAS` unregistration, exact post-process barriers, faster 8-byte pipeline hashing, reduced Cobalt per-sound logging, and faster TLS memory-region lookup.
- **Somniel outfits in battle fix:** preserves mount/class animation bits when applying Somniel outfits in combat so mounted/unique characters such as Alfred no longer briefly T-pose on their mount at battle start.
- **Combat rumble duration:** hit vibration pulses last `+0.2 s` longer (`450 ms` on landed hits, `380 ms` on guarded hits).

### Previous (0.3.8)

- **Cobalt Mod Loader support (experimental):** run Cobalt mods (XML/MSBT patches, `.zip` mods, `Data/` bundles, and `.nro` plugins) compiled automatically into `engagemods.so` with one-click rebuilds from **F1 → Cobalt**.
- **Optional automatic Cobalt setup in the installer:** during installation or update, you can optionally download and install the latest official Cobalt release from `Raytwo/Cobalt` (only the required `subsdk9` and `cache.lut` files are placed in `mods/Cobalt/`).
- **F1 → Cobalt & Cheats & Mods improvements:** Cobalt has its own dedicated ON/OFF switch (dimming dependent Cobalt mods when off), `Restart` sits at the top of the list, and in-place restart stability with Cobalt/mods was hardened.
- **Crisp 1080p minimum UI in Dynamic resolution:** 2D menus, HUD, and text stay at least `1080p` while 3D scales dynamically; fixed resolutions keep coupled UI so AMD FSR 1 works as expected.
- **Video & Steam Deck fixes:** `Dynamic` and `Integer Scaling` are now mutually exclusive to prevent resize glitches, newly allocated scalable color targets are cleared on resize, `AMD FSR 1` highlights in bright white when actively upscaling and greys out when inactive, and opening the `F1` menu no longer triggers Steam Deck's virtual keyboard in Gaming Mode.

## Install on Steam Deck

1. Download and extract the installer kit from Releases in Desktop mode.
2. Run `Install.desktop` (or `Install.sh`). Select the installation folder and
   your ExeFS/RomFS folders, then optionally an extracted DLC folder and
   automatic Cobalt download when asked. Spanish and English follow the desktop
   language. Default destination: `~/Games/Engage-Recomp`.
3. Wait for local generation, compilation and offline shader/pipeline preparation. A fresh installation
   compiles the game library locally. Progress details go to `installation.log`; cancellation
   leaves the current installation usable (and cancelling during shader prep leaves the compiled game playable with on-demand fallback). Keep ample free space for your dump,
   generated sources, compiler objects, shader caches and the recovery copy on upgrades.
4. Add `Engage-Recomp.desktop` (or `Engage-Recomp.sh`) in the installation folder to Steam as a non-Steam
   game (using `Engage-Recomp.desktop` registers it directly as **Fire Emblem: Engage Recomp**). It runs natively: **do not enable Proton**. Use the supplied PNG for
   Steam artwork if desired. Choose 30 or 60 FPS while playing in **F1 → Video → Frame rate**.
   You can also re-run offline shader preparation anytime after an AppImage or GPU driver update via
   `Engage-Recomp-<ver>.AppImage --prepare-shaders --root ~/Games/Engage-Recomp` (or pass `--no-shaders` during installation to skip it).

DLC imports accept `<title-id>/romfs/...` or `<title-id>/...` (direct extracted
RomFS payload). Select the parent folder containing the Engage DLC title IDs.
Encrypted NSP/XCI/NCA files are not accepted. Declining new DLC preserves any
already installed add-ons on reinstall. DLC gameplay remains experimental.

The AppImage contains the compiler, frozen generator and runtime dependencies.
No Podman, pip installation or SteamOS system modification is required to
install a game. Python 3.10+, KDialog and a Vulkan-capable x86-64-v3 Linux system
are required; SteamOS provides them. Launch scripts use AppImage extraction
mode, so FUSE is not required. Other Linux distributions are not yet validated.

## Mods, Cobalt and cheats (experimental)

Put each mod (folder or Cobalt `.zip`) inside `~/Games/Engage-Recomp/mods/`:
RomFS mods (`romfs/` or Cobalt `Data/`), 2.0.0 code patches (Atmosphere `.ips`,
IPSwitch `.pchtxt`), and Cobalt mods (XML/MSBT `patches/`, `.zip`, and `.nro`
plugins once Cobalt is installed via the installer or manually into
`mods/Cobalt/`). Cheats go in `~/Games/Engage-Recomp/cheats.txt` (Atmosphere
format). **F1 → Cheats & Mods** and **F1 → Cobalt** toggle them on/off and
trigger incremental rebuilds when code patches or plugins are added. See
[docs/MODS.md](docs/MODS.md).

## State and limitations

Known shaders and pipelines are prepared during setup and in the background at
startup; first use of unseen resources can still cause a brief pause. 60 FPS is
a selectable target, **not a promise of stable 60 FPS**.

Known issues: intermittent monochrome opening movie; Additional Content can
freeze while music continues; DLC is not comprehensively validated. Initial
loads can be slow. See [VALIDATION.md](VALIDATION.md) and [CHANGES.md](CHANGES.md).

## Data, updates and recovery

Saves and configuration live in the chosen installation root, separately from
`extracted`. When you run the installer against an existing installation without
new ExeFS/RomFS flags, it detects the existing game files and updates the runtime,
launchers, and shaders in place without re-copying ~17 GiB of game data (and
only prompts for DLC if any official add-ons are missing). Fresh installs and
full ExeFS/RomFS reinstalls stage a replacement before switching it into place
and preserve the previous `extracted` data in `.recovery`; failed builds remain under
`.installer-work` for diagnosis. Do not delete these while installing or playing.
When updating across versions whose `GAMELIB_ID` matches, the compiled game
library is reused immediately. Rerun the installer to recover an interrupted
activation. Back up your saves before changing versions. No automatic update or
cloud synchronization is installed.

## Build and licenses

Maintainers can build the game-free AppImage with
`bash tools/linux/build_appimage.sh`. Podman is a maintainer build dependency.
The build does not require game data. The release includes corresponding source
archives and checksum manifests. See [THIRD_PARTY.md](THIRD_PARTY.md),
[UPSTREAM.md](UPSTREAM.md) and [LICENSE](LICENSE). Dependencies keep their own
licenses, including the generator's Unicorn GPLv2 component. Preserve all notices.

Release maintainers can export the tracked project with `git archive` and pass
that source-only TAR.GZ to `python3 tools/linux/release_kit.py` after building the
AppImage. It assembles the installer, corresponding-source bundle and checksums;
private game build directories must never be used as the source export.

The application icon was supplied by the maintainer; the MIT code license does
not grant rights to the depicted emblem. Independent, unofficial project, not
affiliated with Nintendo. Development used AI assistance.

The victory portrait can intermittently remain dark. See the [investigation notes](docs/KNOWN-PORTRAIT-ISSUE.md).
