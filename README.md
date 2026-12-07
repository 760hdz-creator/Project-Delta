<div align="center">

<img src="docs/images/icon.png" width="128" alt="Project Delta icon">

# Project Delta

**Star Wars: Republic Commando (Xbox) rebuilt as a native game for Windows.**

[![Windows](https://img.shields.io/badge/Windows-in_development-0078D6?logo=windows&logoColor=white)](#status)
[![Vulkan](https://img.shields.io/badge/renderer-Vulkan-A41E22?logo=vulkan&logoColor=white)](#how-it-works)
[![60 fps](https://img.shields.io/badge/60_fps-gameplay-success)](#status)
[![Release](https://img.shields.io/badge/release-none_yet-lightgrey)](#download)

This project is free, and it stays free. I work on it in my free time. If you'd like to support that, you can leave a tip on Ko-fi. Donations are completely optional and don't unlock anything.

[![Support me on Ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/8gram_labs)

A static recompilation by 8gram Labs: the original x86 code of the Xbox game is translated to C and compiled natively
for 64-bit Windows, with its own Vulkan renderer. No emulator.

![Delta Squad in the Kamino hangar](docs/images/squad_hangar.jpg)

</div>

> No game code or data ships with this project. The game is built **on your PC from your own Star Wars: Republic
> Commando (Xbox, USA) disc image**.

## Contents

- [Download](#download)
- [Status](#status)
- [Screenshots](#screenshots)
- [Controls](#controls)
- [How it works](#how-it-works)
- [Building from source (developers)](#building-from-source-developers)
- [Legal](#legal)

## Download

There is no release yet. The installer and launcher come once the game can be played from start to finish. Until
then, developers can [build it from source](#building-from-source-developers).

Releases will appear on [git.8gramlabs.com](https://git.8gramlabs.com/8gramlabs/Project-Delta/releases),
[GitLab](https://gitlab.com/octagram-labs-group/Project-Delta/-/releases) and
[GitHub](https://github.com/760hdz-creator/Project-Delta/releases).

> [!IMPORTANT]
> Only download from the official [Forge](https://git.8gramlabs.com/8gramlabs/Project-Delta/releases),
> [GitLab](https://gitlab.com/octagram-labs-group/Project-Delta/-/releases) or
> [GitHub](https://github.com/760hdz-creator/Project-Delta/releases) release pages, or from recomp launcher sites like
> [RecompLauncher](https://recomplauncher.com) or [Quiver](https://github.com/tgeorgiadis/quiver).

### Which disc image you need

| | |
|---|---|
| Game | **Star Wars: Republic Commando** (2005), **original Xbox**, **USA (NTSC-U)** |
| Title ID | `4C410013` |
| File | `.iso` / `.xiso`, for example `Star Wars - Republic Commando (USA).xiso.iso` |
| `default.xbe` SHA-256 | `559dd0fe39f11726c48f609d9231283b8b4c3a6a0b49309de2b16f994f35e8e4` |

**Not supported:** other regions (for example PAL), the PC version, modified images, and `.rar` / `.7z` / `.zip`
files (unpack them first). Make the image from your own disc; please don't ask for one.

## Status

Early, but the game runs. Tested on Windows 11.

| Area | State |
|---|---|
| Boot, LucasArts logo, menu movies | Works |
| Profiles and saves | Create, save and load work |
| Main menu, New Game | Works ("Sign in failed" is expected: no Xbox Live) |
| Prologue (Kamino) | Intro cinematic, hangar and squad, gunship briefing |
| Geonosis (first mission) | Loads and plays at 55-60 fps |
| All 78 maps | Every campaign, multiplayer and briefing map loads (map sweep, `tools/level_sweep.py`) |
| Rendering | Bump-mapped armor, weapons and world, fog, gamma ramp; compared with Xbox footage |
| Audio | A DirectSound / XACT replacement mixes the game's streams; 3D positioning is not done yet |
| Movies (XMV) | Menu and intro movies play |
| Installer, launcher, release | Not yet |

## Screenshots

<div align="center">

![Kamino intro](docs/images/intro_kamino.jpg)

![Gunship on Kamino](docs/images/gunship.jpg)

![Gunship briefing](docs/images/briefing.jpg)

![Delta Squad on Geonosis](docs/images/geonosis.jpg)

</div>

## Controls

- **Xbox / XInput controller:** as on the Xbox.
- **Esc** or **F1:** the pause menu (fullscreen, frame rate, camera direction, supersampling, anti-aliasing,
  ambient occlusion, texture filtering).
- **F11:** fullscreen on and off.

## How it works

- **Static recompilation.** `recomp/lift.py` disassembles `default.xbe` (Unreal Engine 2, XDK 5849) and translates
  every function to C. C++ exceptions and SEH, which Unreal's loader uses, are rebuilt with landing pads.
- **Xbox kernel and libraries.** The runtime implements the xboxkrnl exports the game imports, the file system on top
  of your extracted disc, saves, and a replacement for DirectSound / XACT that mixes to your PC's audio device.
- **Own Vulkan renderer.** The Xbox GPU's (NV2A) push buffer goes straight to Vulkan: vertex programs and register
  combiners run as shader interpreters, with fixed-function lighting, spot lights, texture generation, bump
  environment mapping and cube maps. No Direct3D, no DXVK.
- **Base.** The lifter, runtime and renderer come from [Project Underground](https://git.8gramlabs.com/8gramlabs/Project-Underground).

## Building from source (developers)

Requirements: Python 3 with `capstone` (`pip install capstone==5.0.7`) and your disc image. No Visual Studio, no
Windows SDK, no Vulkan SDK: the compiler (llvm-mingw) is fetched for you.

```bat
python -I tools\extract_xiso.py "<path to your disc image>" game
python -I tools\build.py lift lifted runtime
out\delta.exe
```

## Legal

This is an unofficial fan project. It isn't made, approved or supported by Lucasfilm, LucasArts, Disney or
Microsoft. *Star Wars: Republic Commando* and everything related belong to their respective owners. Xbox is a
trademark of Microsoft.

- **No game files are included.** This repository only has original source code, build scripts and settings. It
  contains no game program, translated game code, graphics, sound, video or text. The translated code is made on
  your own PC and is never published.
- **You need to own the game.** The build only works with your own Xbox disc image of *Star Wars: Republic
  Commando*. Please don't ask for or share game files or disc images here. Those issues will be closed.
- **No piracy.** This project doesn't help anyone get the game. To read the game's code, the tools unpack the program
  from your own disc on your own PC, the same way other Xbox recompilation projects do.
- **Screenshots** in `docs/images/` were taken with this project running the author's own copy of the game. They're
  only here to show progress.
- **The icon** is original artwork made for this project.
- **Rights holders:** if you have a concern, please open an issue or contact the maintainer, and it will be handled
  quickly.
