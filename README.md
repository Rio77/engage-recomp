<p align="center">
  <img src="docs/icon/engage.png" alt="Logo" width="300">
</p>

# Engage Recomp

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Experimental native Linux recompilation of **Fire Emblem Engage 2.0.0**, aimed
at Steam Deck. Version **0.2.0** uses static
ARM64-to-C translation and a Vulkan runtime derived from
[FE3H Recomp](https://gitlab.com/onerag90/fe3h-recomp) and
[LASRecomp](https://github.com/peiikai/LASRecomp).

**You must supply your own extracted ExeFS and RomFS, with the 2.0.0 update
applied to the base game.** Update-only files are insufficient. No game files,
recompiled game library, saves or shader cache are distributed.

## Install on Steam Deck

1. Download and extract the installer kit from Releases in Desktop mode.
2. Run `Install.desktop` (or `Install.sh`). Select the installation folder and
   your ExeFS/RomFS folders, then optionally an extracted DLC folder, when asked. Spanish and English follow the desktop
   language. Default destination: `~/Games/Engage-Recomp`.
3. Wait for local generation, compilation and offline shader/pipeline preparation. A fresh installation
   compiles the game library locally. Progress details go to `installation.log`; cancellation
   leaves the current installation usable (and cancelling during shader prep leaves the compiled game playable with on-demand fallback). Keep ample free space for your dump,
   generated sources, compiler objects, shader caches and the recovery copy on upgrades.
4. Add `Engage-Recomp.sh` in the installation folder to Steam as a non-Steam
   game. It runs natively: **do not enable Proton**. Use the supplied PNG for
   Steam artwork if desired. Choose 30 or 60 FPS while playing in **F1 → Video → Frame rate**.
   You can also re-run offline shader preparation anytime after an AppImage or GPU driver update via
   `Engage-Recomp-<ver>.AppImage --prepare-shaders --root ~/Games/Engage-Recomp` (or pass `--no-shaders` during installation to skip it).

In [RecompLauncher](https://recomplauncher.com), Easy Setup asks for the folder that holds
your `exefs` and `romfs`, builds the game in its own data folder (`recompdata`, where
saves, settings and logs go too) with no installer window, and Play starts it.

DLC imports accept `<title-id>/romfs/...` or `<title-id>/...` (direct extracted
RomFS payload). Select the parent folder containing the Engage DLC title IDs.
Encrypted NSP/XCI/NCA files are not accepted. Declining new DLC preserves any
already installed add-ons on reinstall. DLC gameplay remains experimental.

The AppImage contains the compiler, frozen generator and runtime dependencies.
No Podman, pip installation or SteamOS system modification is required to
install a game. Python 3.10+, KDialog and a Vulkan-capable x86-64-v3 Linux system
are required; SteamOS provides them. Launch scripts use AppImage extraction
mode, so FUSE is not required. Other Linux distributions are not yet validated.

## State and limitations

Version 0.2.0 corrects a Maxwell shader translation that could darken grass
when an attack landed. Battle-end progression and new saves have been tested
using the packaged runtime. Known shaders and pipelines are prepared in the
background during gameplay startup. First use of new resources can still
cause a pause or a temporary visual omission while they finish building.
60 FPS is a selectable target, **not a promise of stable 60 FPS**. See the
validation report for the measured scene and its limitations.

Known issues: intermittent monochrome opening movie; Additional Content can
freeze while music continues; DLC is not comprehensively validated. Initial
loads can be slow. See [VALIDATION.md](VALIDATION.md) for actual release checks.

## Mods and cheats (experimental)

Put each mod, unzipped, in its own folder in `~/Games/Engage-Recomp/mods/` (the
`mods` folder of your installation): RomFS mods (their `romfs` folder, or
Cobalt's `Data` folder) and code patches for 2.0.0 (Atmosphere `.ips`, IPSwitch
`.pchtxt`). Cheats go in `~/Games/Engage-Recomp/cheats.txt` (Atmosphere format).
**F1 → Mods** and **F1 → Cheats** list them and switch them on or off. Cobalt
plugins (`.nro`) and its XML / text patches aren't supported yet. Mod support is
experimental. See [docs/MODS.md](docs/MODS.md).

## Data, updates and recovery

Saves and configuration live in the chosen installation root, separately from
`extracted`. The installer stages a replacement before switching it into place.
Previous extracted data remains in `.recovery`; failed builds remain under
`.installer-work` for diagnosis. Do not delete these while installing or playing.
For an update, run the new installer and select the same installation folder.
Rerun the installer to recover an interrupted activation. Back up your saves
before changing versions. No automatic update or cloud synchronization is installed.

## Build and licenses

Maintainers can build the game-free AppImage with
`bash tools/linux/build_appimage.sh`. Podman is a maintainer build dependency.
The build does not require game data. The release includes corresponding source
archives and checksum manifests. See [THIRD_PARTY.md](THIRD_PARTY.md),
[UPSTREAM.md](UPSTREAM.md) and [LICENSE](LICENSE). Dependencies keep their own
licenses, including the generator's Unicorn GPLv2 component. Preserve all notices.

Release maintainers can export the tracked project with `git archive` and pass
that source-only TAR.GZ to `python3 tools/linux/release_kit.py` after building the
AppImage. It assembles the installer, a plain Linux tarball of the same folder as the
AppImage (for RecompLauncher), the corresponding-source bundle and checksums; upload the
AppImage and that tarball with each release too;
private game build directories must never be used as the source export.

The application icon was supplied by the maintainer; the MIT code license does
not grant rights to the depicted emblem. Independent, unofficial project, not
affiliated with Nintendo. Development used AI assistance.

The victory portrait can intermittently remain dark. See the [investigation notes](docs/KNOWN-PORTRAIT-ISSUE.md).
