<p align="center">
  <img src="docs/steam-art/icon.png" alt="Fire Emblem Engage Recomp" width="380">
</p>
<p align="center">
  <img src="docs/steam-art/logo.png" alt="Fire Emblem Engage Recomp" width="320">
</p>

<p align="center">
  <a href="https://ko-fi.com/C0C81CJ3BJ">
    <img src="https://img.shields.io/badge/♥%20Ko--fi-Support%20project-5667f1?style=flat"
         alt="Support me on Ko-fi">
  </a>
</p>

# Engage Recomp 1.0.0

Native Linux (Steam Deck) and Windows x64 static recompilation of **Fire Emblem Engage 2.0.0**.
Version **1.0.0** uses ARM64-to-C static translation and a Vulkan runtime derived from
[FE3H Recomp](https://gitlab.com/onerag90/fe3h-recomp) and
[LASRecomp](https://github.com/peiikai/LASRecomp).

**You must supply your own extracted ExeFS and RomFS, with the 2.0.0 update
applied to the base game.** Update-only files are insufficient. No game files,
recompiled game library, saves, mods, or shader cache are distributed.

## Screenshots

<p align="center">
  <a href="docs/screenshots/gameplay-hero.png">
    <img src="docs/screenshots/gameplay-hero.png" alt="Fire Emblem Engage Recomp gameplay" width="100%">
  </a>
</p>

<table align="center">
  <tr>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-video.png"><img src="docs/screenshots/menu-video.png" alt="F1 Video Menu" width="100%"></a><br>
      <sub><b>F1 → Video</b> (30–120 FPS, resolution, AMD FSR 1)</sub>
    </td>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-cobalt.png"><img src="docs/screenshots/menu-cobalt.png" alt="F1 Cobalt Menu" width="100%"></a><br>
      <sub><b>F1 → Cobalt</b> (in-menu install/update &amp; quick folder)</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-cloud-save.png"><img src="docs/screenshots/menu-cloud-save.png" alt="F1 Cloud Save Menu" width="100%"></a><br>
      <sub><b>F1 → Cloud Save</b> (OneDrive cross-save &amp; mods sync)</sub>
    </td>
    <td align="center" width="50%">
      <a href="docs/screenshots/menu-controls.png"><img src="docs/screenshots/menu-controls.png" alt="F1 Controls Menu" width="100%"></a><br>
      <sub><b>F1 → Controls</b> (Nintendo/Xbox presets &amp; prompts)</sub>
    </td>
  </tr>
</table>

## What's New in 1.0.0

- **Unpacked AppImage & RecompLauncher support (`recomplauncher.json`, `Engage-Recomp-1.0.0-linux-x86_64.tar.gz`)**: supports running directly from an unpacked `APPDIR` without FUSE or re-copying the `.AppImage`, plus RecompLauncher integration via `--prepare --game=<folder>`.
- **Smart shader cache invalidation**: offline shader preparation now tracks both `TRANSLATOR_ID` (`--print-translator-id`) and `vk_pipeline_uuid` so updates that don't alter shader translation or GPU driver skip unnecessary rebuilds (`ENGAGE_SMART_SHADERS=0` disables).
- **Windows installer parity**: in-place upgrades reuse existing `extracted/` game files and `build/` libraries with incremental relinking, smart DLC & Cobalt detection, old `runtime/<uuid>` pruning, and `Fire Emblem Engage Recomp.lnk` shortcut naming (`ENGAGE_WIN_INPLACE_UPDATE=0` disables).
- **Bilingual `F1` menu (EN/ES) & v1.0.0 polish**: automatic English/Spanish UI following game language (`ENGAGE_MENU_LANG=en|es`), real GitHub update checker pointing to `Rio77/engage-recomp` (`ENGAGE_UPDATE_CHECK=0` disables), and cleaned legacy strings.
- **Nintendo ↔ Xbox face button presets**: instant switching between Nintendo (`A=east, B=south`) and Xbox (`A=south, B=east`) layouts plus button glyph selector under **F1 → Controls**.
- **In-menu Cobalt installer & quick folder buttons**: **Install / Check / Update Cobalt** directly inside **F1 → Cobalt** (`ENGAGE_COBALT_ONLINE=0` disables), plus **Open mods folder** (**Cheats & Mods**, **Cobalt**) and **Open saves folder** (**Game**, **Cloud Save**).
- **Steam Deck custom artwork & auto-register**: ships custom logo, hero, capsule, wide banner, and icon in `docs/steam-art/` alongside `tools/linux/steam_register.py` (`--register-steam`, `ENGAGE_STEAM_ART=0` disables) for automatic non-Steam shortcut and grid art setup.

## Install on Steam Deck / Linux

1. Download and extract `Engage-Recomp-1.0.0-installer-linux-x86_64.tar.gz` from Releases in Desktop mode (or use the unpacked `Engage-Recomp-1.0.0-linux-x86_64.tar.gz` with RecompLauncher).
2. Run `Install.desktop` (or `Install.sh`). Select the installation folder and your ExeFS/RomFS folders, then optionally an extracted DLC folder and automatic Cobalt download when asked. Running the installer over an existing installation updates in place without re-copying game files. Default destination: `~/Games/Engage-Recomp`.
3. Wait for local generation, compilation, and smart offline shader preparation. Progress details go to `installation.log`.
4. Run `--register-steam` (or add `Engage-Recomp.desktop` to Steam) to register **Fire Emblem: Engage Recomp** natively with custom grid artwork (**do not enable Proton**). Choose 30, 60, 75, 90, or 120 FPS anytime in **F1 → Video → Frame rate**.

DLC imports accept `<title-id>/romfs/...` or `<title-id>/...`. Encrypted NSP/XCI/NCA files are not accepted. Re-run offline shader preparation anytime via `Engage-Recomp-1.0.0-linux-x86_64.AppImage --prepare-shaders --root ~/Games/Engage-Recomp`.

The AppImage and unpacked archive include the compiler, frozen generator, and runtime dependencies (`GLIBC >= 2.35`, Vulkan 1.3, x86-64-v3 CPU). No Podman, pip, or SteamOS modifications are needed.

## Mods, Cobalt and Cheats

Put each mod (folder or Cobalt `.zip`) inside `~/Games/Engage-Recomp/mods/`: RomFS mods (`romfs/` or Cobalt `Data/`), 2.0.0 code patches (Atmosphere `.ips`, IPSwitch `.pchtxt`), and Cobalt mods (XML/MSBT `patches/`, `.zip`, and `.nro` plugins). Install or update Cobalt directly from **F1 → Cobalt** or during setup. Cheats go in `~/Games/Engage-Recomp/cheats.txt` (Atmosphere format). See [docs/MODS.md](docs/MODS.md).

## Windows x64

Extract `Engage-Recomp-1.0.0-windows-x64.zip` and run `Install Engage.exe` (in-place upgrades leave `ExeFS` and `RomFS` empty to preserve game files, saves, and mods), then launch `Play Engage.exe` (or the **Fire Emblem Engage Recomp** desktop shortcut). Includes native Win32 percentage progress window `engage-progress.exe`, **30 / 60 / 75 / 90 / 120 FPS** modes, bilingual `F1` menu, Cobalt installer, and OneDrive Cloud Save. See [docs/BUILD-windows.md](docs/BUILD-windows.md).

## Cloud Save (OneDrive)

Cross-save between Steam Deck / Linux and Windows is built into **F1 → Cloud Save** using your personal Microsoft OneDrive account (powered by `rclone` with content-addressed ancestry tracking):

- **Covers all 13 save slots:** `Auto`, `Global`, `Temporary`, and `Manual0`–`Manual9`.
- **On-demand Mods & Cheats union sync:** Press **Sync mods & cheats** to upload missing local mods, download missing cloud mods, and merge `cheats.txt` sections without deleting local mods (`ENGAGE_CLOUD_MODS=0` disables).
- **Automatic backups & conflict resolution:** Keeps the 15 most recent backups in `save/.engage-cloud/backups/` and lets you choose local or cloud on conflict.
- Full technical documentation: [docs/CLOUD-SAVE.md](docs/CLOUD-SAVE.md).
- Toggle off at launch with `ENGAGE_CLOUD_SAVE=0` (`ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS=0` skips exit upload wait; default `25000` ms).

## Licenses

Independent, unofficial project, not affiliated with Nintendo. MIT code license applies to project code; third-party licenses are listed in [THIRD_PARTY.md](THIRD_PARTY.md) and [UPSTREAM.md](UPSTREAM.md). Development used AI assistance.
