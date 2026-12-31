# NHL 3 on 3 Arcade — PC port

A native Windows and Linux port of **3 on 3 NHL Arcade** (Xbox Live Arcade,
2009), statically recompiled from the Xbox 360 executable with
[ReXGlue](https://github.com/rexglue/rexglue-sdk). It runs without an emulator, at higher
resolutions and frame rates, with ultrawide (WIP) support and online play.
The Linux build runs on the Steam Deck.

**No game content is included.** You need your own copy of the game: the
release only contains the recompiled engine, and you add the game files to it.

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

## Download

Get the latest build from the
[Releases page](https://github.com/startupandhold/3on3ArcadeRecomp/releases),
or install a release that includes `recomplauncher.json` with
[RecompLauncher](https://recomplauncher.com/). Each GitHub release has one
archive per platform:

| File | For |
| --- | --- |
| `NHL3on3-<version>-windows_64_portable.zip` | 64-bit Windows 10 / 11 |
| `NHL3on3-<version>-linux_64.tar.gz` | 64-bit (x86-64) Linux and Steam Deck |
| `NHL3on3-<version>-SHA256SUMS.txt` | Checksums of the two archives |

Both are portable: unpack anywhere, nothing gets installed, and settings stay
in that folder. Each archive unpacks to a single folder:

```text
NHL3on3-<version>-windows_64_portable/     NHL3on3-<version>-linux_64/
├── nhl3on3.exe                            ├── nhl3on3
├── NHL3on3 Launcher.exe                   ├── nhl3on3-launcher
├── nhl3on3_launcher.ps1 (starts it)       ├── librex*.so, libSDL3.so*
├── rex*.dll, SDL3.dll                     ├── recomplauncher.json
├── openxr_loader.dll                      ├── README.txt
├── recomplauncher.json                    ├── LICENSE.txt
├── msvcp140*.dll, vcruntime140*.dll       └── game/
├── README.txt                                 └── PUT_GAME_FILES_HERE.txt
├── LICENSE.txt
└── game/
    └── PUT_GAME_FILES_HERE.txt
```

`nhl3on3.toml` (your settings) and `logs/` are created beside the game the
first time you save settings or play.

### Requirements

- A 64-bit CPU with AVX2: Intel Haswell (2013) / AMD Ryzen or newer.
- **Windows:** Windows 10 or 11 and a GPU with Direct3D 12 support. The
  Visual C++ runtime is included.
- **Linux:** a 2023-or-newer distribution (glibc 2.38 and libstdc++ from
  GCC 13: Ubuntu 24.04, Debian 13, Fedora 39, Arch, or newer), a Vulkan
  driver (Mesa or the NVIDIA driver), and an X11 or Wayland desktop.
  Everything else is bundled.
- **Steam Deck:** SteamOS 3.6 or newer. Use the Linux archive in Desktop
  Mode, or install the same Linux build through RecompLauncher. Game Mode
  can add `nhl3on3` or `nhl3on3-launcher` as a non-Steam game. The Deck's
  controls work as an Xbox pad; fullscreen is the default.
- A controller is recommended (anything SDL supports: Xbox, PlayStation,
  Switch Pro, Steam Deck, and more).

## Setup

1. **Unpack the archive** for your platform. On Linux, keep the file
   permissions: `tar xzf NHL3on3-<version>-linux_64.tar.gz`.
2. **Copy your game package** into the `game` folder; see
   [Getting the game files](#getting-the-game-files). It's unpacked
   automatically the first time you play.
3. **Start the launcher**: `NHL3on3 Launcher.exe` on Windows, `nhl3on3-launcher`
   on Linux. Choose your settings and press **Play**. If a newer GitHub
   release is out, the launcher offers to update the folder.

**RecompLauncher** does the same setup for you: it asks for your copy, checks
the title ID, unpacks it into `game/`, writes the settings, downloads the
custom roster when that setting is on, and starts the game. Saves, settings,
caches, logs and the roster pack then live in RecompLauncher's data folder
for this game (`recompdata` inside the install). Existing portable installs
still keep those files beside the executable. The file that describes that
setup is `recomplauncher.json` in each release
([SDK](https://recomplauncher.com/sdk)). The game also accepts `--game` with
a package file or a folder that holds `default.xex`.

After the first run you can also start `nhl3on3.exe` / `nhl3on3` directly; it
uses the saved settings.

On Windows, SmartScreen may warn about an unrecognized app the first time.
Choose **More info**, then **Run anyway**. The game isn't code-signed, so
Windows may also show an "Open File - Security Warning" when you start
`nhl3on3.exe` directly; the launcher clears that for you, or right-click the
exe, choose **Properties**, and tick **Unblock**.

## Getting the game files

The game comes as an Xbox 360 STFS package: a file with a 40-character
hexadecimal name, stored on the console's drive under
`Content/0000000000000000/58410975/000D0000/` (`58410975` is the game's title
ID). Copy that file as-is into the `game` folder.

The first time the game starts, it finds the package and unpacks it into
`game/` (a few seconds), then applies a small menu patch to `data0.big` and
`data0.bh`. After that you can delete the package file. If you already have
the extracted files instead, put them in `game/` so that `default.xex` is
directly inside it; that works too.

For extracting by hand, `tools/extract_stfs.py` in this repository does the
same with Python 3: `python3 tools/extract_stfs.py <package file> game`.

## Settings

The launcher writes `nhl3on3.toml` beside the game. It only writes settings
that differ from the defaults and keeps any other lines you add by hand.

| Tab | Settings |
| --- | --- |
| Display | Fullscreen, window size, monitor, aspect ratio (16:9, 16:10, 4:3, 21:9, 2.4:1, 32:9, portrait or your display's), frame rate cap (60 to 360, your display's or unlocked), VSync |
| Graphics | Internal resolution (720p, 1440p, 2160p), anisotropic filtering, native 2x MSAA, use legacy renderer, graphics API (Auto, Direct3D 12, Vulkan) |
| Game | Skip intro movie, mute audio, controller backend (Windows), keyboard as controller |
| Online | Online play, gamertag, server, connect through server, advertised IP |

**Play with custom roster** sits beside Play and is on by default. Play
downloads the hosted roster zip, installs it as `roster/` beside the game,
and starts with that pack. Uncheck the box to play the stock arcade roster.
RecompLauncher's **Custom roster** setting does the same: setup downloads
the pack into its data folder, and the game fetches it on start if it is
still missing. The custom roster is not in git or in the game archives.
`NHL3ON3_ROSTER_URL` can override the built-in download URL.

Anything else can go in **Extra arguments** (for example `--log_fps=true`),
which is passed to the game as-is.

In game, **F11** or **Alt+Enter** toggles fullscreen. **Quit Game** on the
title menu exits.

## Online play

Turn on **Online play** on the launcher's Online tab and set a gamertag (up
to 15 characters). Without one, the game asks for it at the first online start
(keyboard, mouse or controller). RecompLauncher has no text fields: set
**Username** to "Change it at the next start" there to be asked again. The community server (`nhl3on3-turtle.fly.dev`) is the
default, and **Connect through server** relays game traffic through it, so no
port forwarding is needed. If a gamertag is already in use, the server adds
a number to the second one (`turtle` becomes `turtle2`).

Up to three skaters and a goalie per team; every player needs the same
release version. A team's fourth player plays goalie, or set `--play_goalie=true`
(Extra arguments) to ask for it.

Everyone attacks up their own screen, whichever side they are on
(`online_camera_up = false` keeps the shared camera). Controllers start on
the Skill Stick; change it with Y on Select Sides. In the Online Lobby, pick
a player and **Invite to Game**: once you create the session, they are asked
to join.

To run your own server, see [server/README.md](server/README.md).

## Troubleshooting

- **The game closes right away or can't find its files:** check that the
  package file, or `default.xex` if you extracted it yourself, is directly
  inside `game/` and not in a subfolder. The log (see below) shows whether
  the package was found and unpacked.
- **Crash at startup on an older CPU:** the build needs AVX2 (see
  Requirements).
- **The Linux launcher shows a Vulkan error:** install your GPU's Vulkan
  driver (for example `mesa-vulkan-drivers` on Debian/Ubuntu). You can still
  edit `nhl3on3.toml` by hand and run `./nhl3on3`.
- **Wrong or missing graphics:** turn on **Use legacy renderer** on the
  launcher's Graphics tab. The game does this itself if its renderer cannot
  start on your computer.
- **Steam Deck:** use the Linux archive, not the Windows zip. If the game
  closes at startup, confirm SteamOS is 3.6 or newer (`ldd --version` should
  report glibc 2.38 or later). Desktop Mode needs a Vulkan driver, which
  SteamOS already ships.
- **Anything else:** the game writes logs to `logs/` beside the executable;
  please attach the newest one to a bug report.

## Building from source

You need the game's `default.xex` (the code is recompiled from it), the
ReXGlue SDK 0.14.0 (nightly 1067d550), CMake 3.25+, Ninja and Clang 20. Windows builds also need
Visual Studio 2022 (for the MSVC libraries and the Windows SDK).

1. Extract the game into `game/extracted/` (so that
   `game/extracted/default.xex` exists).
2. Unpack the ReXGlue SDK into `sdk/win-amd64/win-amd64/` and/or
   `sdk/linux-amd64/linux-amd64/`.
3. Generate the recompiled code:
   `sdk/<platform>/<platform>/bin/rexglue codegen nhl3on3_manifest.toml`
4. Build:
   - Windows: `scripts\build_win_release.bat` (or `scripts\build_win.bat` for
     RelWithDebInfo).
   - Linux: `scripts/build_linux_release.sh` (set `LLVM_DIR` and `NINJA` if
     Clang 20, `ld.lld` and Ninja aren't on `PATH`).

Output goes to `out/build/<preset>/`. When run from there, the game finds
`game/extracted/` by searching the parent folders, so no copying is needed.

### Making a release

1. Build both Release configurations (above).
2. Run `scripts/package_release.sh <version>` (from Linux or WSL). It writes
   the two archives and the checksum file to `out/release/`. It bundles the
   Visual C++ runtime from the local Visual Studio install.
3. Tag the commit and attach the files:

   ```sh
   git tag -a v0.1.0 -m "v0.1.0" && git push origin v0.1.0
   gh release create v0.1.0 out/release/NHL3on3-v0.1.0-* --title "v0.1.0" --generate-notes
   ```

## Repository layout

| Path | Contents |
| --- | --- |
| `src/` | Game-specific code: display, UI patches, online play, team lobby |
| `generated/` | ReXGlue build glue (`generated/default/` is produced by codegen and not committed) |
| `launcher/` | Settings launcher and username window (SDL3 + Dear ImGui, Windows and Linux) |
| `server/` | Matchmaking and relay server (Python), deployable to Fly.io |
| `tools/` | Reverse engineering and packaging helpers (STFS extraction, UI archive tools) |
| `release/` | Readmes and placeholders copied into the release archives |
| `recomplauncher.json` | RecompLauncher setup, settings and save paths |
| `scripts/` | Build and packaging scripts |

## Credits and legal

The code in this repository is released under the [MIT License](LICENSE).
That covers this project's own code only, not the game it runs or the
third-party components below, which keep their own licenses.

- Recompiled with [ReXGlue](https://github.com/rexglue/rexglue-sdk).
- Easy Setup and Big Picture launching through
  [RecompLauncher](https://recomplauncher.com/).
- The launcher uses [Dear ImGui](https://github.com/ocornut/imgui) (MIT,
  `launcher/thirdparty/imgui/LICENSE.txt`) and [SDL3](https://libsdl.org) (zlib).

This is an unofficial fan project. It is not affiliated with or endorsed by
Electronic Arts, the NHL, the NHLPA or Microsoft. 3 on 3 NHL Arcade and all
related names, logos and content belong to their respective owners. This
repository and its releases contain no game assets; you must own the game to
play.

## ReXGlue 0.14 migration status

The project builds against ReXGlue SDK 0.14.0-dev (nightly `1067d550`). It starts and reaches the title screen on Windows. The SDK moved to modular DLLs and a settings registry, so some features are not ported yet:

- **Ultrawide / portrait output and the Top-down camera**: these need the native renderer, which is the default. With `legacy_renderer = true` (the SDK's own renderer) the output stays 16:9 and a warning is logged.
- **VR (OpenXR)**: works again, on Windows with the native renderer on Direct3D 12. Set `vr = true` and start the OpenXR runtime first. The rink stands in the room like a bubble hockey table that you can walk around, and stick up is always away from you. Press both sticks (or F9) to put the table in front of you again. Hold both and move the left stick to change its size, or the right stick to change its height. The other `vr_` settings are in `nhl3on3.toml`.
- **Online play**: works again. The SDK no longer exposes the native socket behind a guest socket handle, so the game link uses UDP sockets of its own. Releases v0.5.0 to v0.5.7 reach the lobby but not the opponent, so both players need a newer one.
- **Linux build and launcher**: rebuilt against 0.14 for desktop Linux and
  Steam Deck.
- Config keys in `nhl3on3.toml` still work. The SDK maps old names (`fullscreen`, `vsync`, `window_width`, ...) to their new scoped names and logs a notice.
