<p align="center">
  <img src="docs/icon/engage.png" alt="Logo" width="300">
</p>

<p align="center">
  <a href="https://ko-fi.com/C0C81CJ3BJ">
    <img src="https://img.shields.io/badge/♥%20Ko--fi-Support%20project-5667f1?style=flat"
         alt="Support me on Ko-fi">
  </a>
</p>

# Engage Recomp

Experimental native Linux and Windows x64 recompilation of **Fire Emblem Engage 2.0.0**, aimed
at Steam Deck and Windows 11 PCs. Version **0.3.12** uses static ARM64-to-C translation and a Vulkan
runtime derived from [FE3H Recomp](https://gitlab.com/onerag90/fe3h-recomp) and
[LASRecomp](https://github.com/peiikai/LASRecomp).

**You must supply your own extracted ExeFS and RomFS, with the 2.0.0 update
applied to the base game.** Update-only files are insufficient. No game files,
recompiled game library, saves, mods, or shader cache are distributed.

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
   Steam artwork if desired. Choose 30, 60, 75, 90, or 120 FPS while playing in **F1 → Video → Frame rate**.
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

## Windows x64

A native Windows 11 x64 Vulkan release (`Engage-Recomp-0.3.12-windows-x64.zip`) is
available alongside Steam Deck/Linux: extract it and run `Install Engage.exe` (with
Cobalt enabled by default if missing), then launch `Play Engage.exe` (console-free,
with native Win32 `%` rebuild progress bar `engage-progress.exe`, fast incremental
relinks via decoupled `link_key`, clean RomFS mod toggle handles, multi-size icon
branding, **30 / 60 / 75 / 90 / 120 FPS** modes, and OneDrive Cloud Save + Mods/Cheats
sync). See [docs/BUILD-windows.md](docs/BUILD-windows.md) for detailed Windows setup
and build instructions.

## Cloud Save (OneDrive)

Cross-save between Steam Deck / Linux and Windows is available via **F1 → Cloud Save**
using your own personal Microsoft OneDrive account (powered by `rclone` and content-addressed
ancestry tracking):

- **Covers all save slots:** `Auto`, `Global`, `Temporary`, and `Manual0`–`Manual9`.
- **On-demand Mods & Cheats union sync:** Press **Sync mods & cheats** under **F1 → Cloud Save** to upload local `mods/` entries missing from OneDrive, download cloud mods missing locally, and merge missing `cheats.txt` sections across both devices while keeping your local enabled/disabled `.` state and never deleting local mods (`ENGAGE_CLOUD_MODS=0` disables it).
- **Live sync feedback:** **Sync now** and **Sync mods & cheats** display active syncing indicators and timestamped inline outcomes in **F1 → Cloud Save**.
- **Steam Deck first sign-in:** Connect OneDrive in **Desktop Mode** so your browser can
  complete the localhost Microsoft OAuth redirect (`http://127.0.0.1:53682/auth`), or link
  before switching to Gaming Mode.
- **Safety & conflict recovery:** Every cloud replacement automatically stores a local backup in
  `save/.engage-cloud/backups/` (keeping the 15 most recent). If independent offline edits
  diverge on two devices, both saves (and mods) are preserved and **F1 → Cloud Save** lets you
  resolve either one (or **Disconnect OneDrive** anytime).
- To disable Cloud Save integration at launch, set `ENGAGE_CLOUD_SAVE=0` (or
  `ENGAGE_CLOUD_SHUTDOWN_TIMEOUT_MS=0` to skip the exit upload wait; default is `25000` ms).

## Licenses

The MIT code license does
not grant rights to the depicted emblem. Independent, unofficial project, not
affiliated with Nintendo. Development used AI assistance.

The victory portrait can intermittently remain dark. See the [investigation notes](docs/KNOWN-PORTRAIT-ISSUE.md).
