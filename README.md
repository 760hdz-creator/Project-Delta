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
- [Launcher and settings](#launcher-and-settings)
- [Texture pack](#texture-pack)
  - [Project Delta HD textures](#project-delta-hd-textures-whole-game)
- [Controls](#controls)
- [How it works](#how-it-works)
- [Building from source (developers)](#building-from-source-developers)
- [Legal](#legal)

## Download

There is no release yet. The installer and launcher are built (see [Launcher and settings](#launcher-and-settings));
the first release comes once the game can be played from start to finish. Until then, developers can
[build it from source](#building-from-source-developers).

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
| Geonosis (first mission) | Loads and plays at a steady 60 fps |
| All 78 maps | Every campaign, multiplayer and briefing map loads (map sweep, `tools/level_sweep.py`) |
| Rendering | Bump-mapped armor, weapons and world, fog, gamma ramp; compared with Xbox footage |
| Audio | A DirectSound / XACT replacement mixes the game's streams, with distance and direction for sounds in the level; reverb and filters are not done yet |
| Movies (XMV) | The intro, the trailer, the extras and the moving background of the menus play at the right speed; optional HD movies, made on your PC |
| Installer and launcher | Built: installs from your disc image, all display and graphics settings |
| PC graphics settings | Built: ray and path traced lighting, materials, upscaling (FSR 3, DLSS), frame generation, HDR, fog, field of view; tried on one NVIDIA card only, see [Launcher and settings](#launcher-and-settings) |
| Texture pack | SWRC Reskin-Remaster (PC) works; our own HD textures for the whole game, see [Texture pack](#texture-pack) |
| Release | Not yet |

## Screenshots

<div align="center">

![Kamino training facility](docs/images/intro_kamino.jpg)

![Gunship in the Kamino hangar](docs/images/gunship.jpg)

![Gunship over Geonosis](docs/images/briefing.jpg)

![Delta Squad in a Geonosis canyon](docs/images/geonosis.jpg)

</div>

## Launcher and settings

`ProjectDelta-Setup.exe` is the installer and, once installed, the launcher. It builds the game from your disc image
on your PC, then starts it, checks for updates, verifies the install and repairs it.

<div align="center">

![Launcher: display and graphics](docs/images/launcher_display.jpg)

</div>

| Setting | Options |
|---|---|
| Monitor | Any connected monitor |
| Window size | Auto, 1280x720 to 5120x2160, 16:10, 21:9 and 32:9 sizes; fullscreen (borderless) uses the monitor's resolution |
| Ultrawide and wide screens | Fill the screen (default): 21:9 and 32:9 show more to the sides, 16:10 more above and below; the HUD keeps its shape. Or black bars, or stretch |
| Aspect ratio | 16:9 or the original 4:3 |
| Frame rate | 60 fps (the game's own rate, paced to the display) or 30 fps |
| VSync | On or off |
| Brightness | 50 to 150 % |
| Volume | 0 to 100 % (default 70 %) |
| Quality | Low, Medium, High or Ultra set upscaling, resolution, filtering, FXAA and ambient occlusion together |
| Graphics card | Automatic, or one of the PC's cards (launcher) |
| Render resolution | 1x to 8x the Xbox's 480 lines |
| Upscaling | AMD FSR 3 (any card) or NVIDIA DLSS and DLAA (RTX cards): the smoothest edges, and faster than full resolution. They replace MSAA and FXAA. Or AMD FSR 1 and NVIDIA Image Scaling, for slower cards |
| Frame generation | AMD FSR 3 (any card) or NVIDIA DLSS (RTX 40 and newer): a made-up frame between every two real ones, so 60 looks like 120. Needs a screen of 100 Hz or more; off in HDR. NVIDIA's works only while the game window is active, needs a restart of the game, and is not confirmed to work yet |
| NVIDIA Reflex | Off, On, or On + Boost: less delay between buttons and picture when the card is the limit |
| Motion blur | Off, Light or Strong |
| Sharpening, CRT look | Picture filters |
| Contrast, colour strength, colour mood | -30 % to +30 %; moods Warm, Cold, Grim and Vivid |
| Anti-aliasing | MSAA 2x, 4x or 8x; FXAA |
| Field of view | Original, or 100 to 120 degrees; weapon zoom stays as it was |
| Texture filtering | Off, 2x to 16x anisotropic |
| Lighting | Original. Enhanced: blaster bolts, sparks and explosions light what is around them, and bright parts glow. Ray traced: those lights cast real shadows, corners darken, and bright surfaces light the ones near them. Path traced: the same with more and longer light paths. Ray and path tracing need a card with Vulkan ray queries; others get Enhanced |
| Materials | Original, or Enhanced: walls, armor and weapons get relief, and metal shines |
| Smooth characters | Characters lit per pixel instead of per vertex |
| Hero light | Off, Soft, Normal or Strong: a cool light on the edges of characters |
| Ambient occlusion | Off or on |
| Fog | Original, Light or Strong: haze in the distance and mist over the floor |
| HDR | For HDR screens: paper white 100 to 300 nits, highlights Off, Medium or Strong. Not yet tried on a real HDR screen |
| Controls | Invert up / down, invert left / right; second controller; button icons |

![Kamino training hall: original lighting, and path traced lighting with enhanced materials](docs/images/cmp_lighting.jpg)

The same settings are in `settings.ini` in the install folder, and most of them in the in-game pause menu.

DLSS, DLSS frame generation and Reflex use NVIDIA's own files. They are not part of Project Delta: the launcher asks, then
downloads them from NVIDIA's GitHub (about 36 MB) into the `nvidia` folder next to the game. NVIDIA's licence applies to
them. Without these files the game uses AMD FSR 3 instead.

## Texture pack

Project Delta can use the **SWRC Reskin-Remaster** texture pack, made by the Republic Commando modding community for
the PC release. It isn't included: use your own copy. In the launcher, open **Texture Pack & Mods**, pick the pack's
`.7z` (or its unpacked folder) and press **IMPORT PACK**, then switch **Use the texture pack** on.

The import (`tools/texpack.py`) reads the PC texture packages and the Xbox ones from your disc, pairs each texture by
package and name, and keeps the pack's high-resolution images. In the game, each Xbox texture is swapped for its
pack version as it loads. About 750 textures are covered: weapons, HUD, characters, Geonosis, Kamino and more.
Models whose Xbox textures carry a light mask (Delta Squad, droids, Geonosians, the weapons in your hands) keep that
mask and the Xbox brightness, so they stay lit by the scene instead of glowing.

### Xbox textures and the Reskin-Remaster pack

The game's own Xbox textures are on the left and the Reskin-Remaster pack is on the right. Each pair is two frames in a
row of the same run, the first drawn with the pack and the next without it, so everything else is identical. The
yellow boxes mark what changed, and the numbers match the notes under each picture.

**Geonosis, first level.** The pack replaces the Geonosis rock and sand: clean sandstone instead of the noisy
grey-brown Xbox rock, and orange sand on the ground.

![Geonosis: Xbox textures and HD texture pack](docs/images/cmp_hd_geonosis1.jpg)

**Geonosis canyon.** The same change on the canyon walls and the ground.

![Geonosis canyon: Xbox textures and HD texture pack](docs/images/cmp_hd_canyon.jpg)

**Kashyyyk, Scorch and Fixer up close.** The pack repaints Delta Squad's armor and the gunship. The squad is still lit
by the scene as on the Xbox (see the note above), so the change is in the paint and the wear, not the brightness.

![Kashyyyk: Scorch and Fixer, Xbox textures and HD texture pack](docs/images/cmp_hd_epilogue.jpg)

**Kashyyyk, inside the Wookiee city.** Scorch and Fixer get the pack's armor and backpack. The pack has no
replacement for these walls, so they stay as they were.

![Kashyyyk corridor: Xbox textures and HD texture pack](docs/images/cmp_hd_corridor.jpg)

**Kashyyyk loading dock.** Sev's red markings and Fixer's backpack change; the Wookiee does not, because the pack has
no textures for Wookiee characters.

![Kashyyyk loading dock: Xbox textures and HD texture pack](docs/images/cmp_hd_wookiee.jpg)

### Project Delta HD textures (whole game)

Our own pack: the game's textures at 4x, made from your copy of the game. It covers about 1,800 textures: levels,
skies, characters, the weapons in your hands, vehicles, effects, the HUD, menus and fonts. Two models enlarge the
colour and the pack uses their average: 4xTextureDAT2 for crisp stone, metal and panels, and Real-ESRGAN for natural
noise. Masks for glow, gloss and cut-outs are enlarged without a model, so light and shadow work as before. Normal
maps and reflection maps stay as they are.

The pack isn't a download. You make it on your PC, with an NVIDIA graphics card, in about an hour:

1. Install Python, [PyTorch](https://pytorch.org) with CUDA, and `pip install -r tools/hdtex/requirements.txt`.
2. Put the models
   [4xTextureDAT2_otf.safetensors](https://github.com/Phhofm/models/releases/tag/4xTextureDAT2_otf) and
   [RealESRGAN_x4plus.pth](https://github.com/xinntao/Real-ESRGAN/releases/tag/v0.1.0) in one folder, and get
   [texconv.exe](https://github.com/microsoft/DirectXTex/releases).
3. Run `python tools/hdtex/make_pack.py --game <install>/game --out <install>/texturepacks/hd --models <folder>
   --texconv <texconv.exe>`. If it stops, run it again and it goes on where it was.
4. In the launcher, open **Texture Pack & Mods** and switch **Use the HD textures** on.

One pack is used at a time. The extra detail shows most up close and at a render resolution of 3x or more. Credits for
the models are in [tools/hdtex/ATTRIBUTION.md](tools/hdtex/ATTRIBUTION.md).

The movies can be enlarged too, to 1440x1080. The game keeps playing its own movie for the sound and the timing, and
shows the larger picture. You need an NVIDIA card, about 4 GB of disk space and [ffmpeg](https://ffmpeg.org):

1. Download
   [realesr-general-x4v3.pth](https://github.com/xinntao/Real-ESRGAN/releases/tag/v0.2.5.0).
2. Run `python tools/hdtex/movies.py <install>/game/Movies <install>/movies --model <realesr-general-x4v3.pth>`.
   Movies that are done are skipped when you run it again.
3. The launcher's switch **Show the HD movies** is on as soon as that folder has movies.

![DC-17m and visor: Xbox textures and Project Delta HD textures](docs/images/cmp_hdpack_weapon.jpg)

![Prologue cockpit: Xbox textures and Project Delta HD textures](docs/images/cmp_hdpack_cockpit.jpg)

<div align="center">

![Launcher: texture pack](docs/images/launcher_mods.jpg)

</div>

## Controls

- **Controllers:** Xbox, PlayStation (DualShock 3/4, DualSense), Nintendo Switch (Pro Controller, Joy-Con pair),
  Steam Controller / Steam Deck, 8BitDo and most other USB or Bluetooth pads, through SDL3 and the SDL_GameControllerDB
  list. The Black and White buttons are RB and LB.
- **Button icons:** the game's button prompts show the buttons of the controller you are using: Xbox, PlayStation
  (cross, circle, square, triangle, R1, L1) or Nintendo (A, B, X, Y, R, L), or the keys when you play on the keyboard.
  They switch as soon as you use another controller. The launcher's **Controls** page can lock one set, or keep the
  original Xbox icons.
- **Keyboard:** arrows = D-pad, Enter = Start, Backspace = Back, Z X C V = A B X Y, F / G = Black / White,
  Q / E = left / right trigger, WASD = move, IJKL = look.
- **Esc** or **F1:** the pause menu (fullscreen, frame rate, brightness, camera direction, and the
  graphics settings above).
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
- **Graphics libraries:** [AMD FidelityFX](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) (FSR 1, and FSR 3 1.1.4
  with AMD's signed library in the Windows package), copyright Advanced Micro Devices, MIT license.
  [NVIDIA Image Scaling](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling) and the
  [NVIDIA Streamline](https://github.com/NVIDIA-RTX/Streamline) headers, copyright NVIDIA Corporation, MIT license. DLSS and
  Reflex are NVIDIA's own software under NVIDIA's license: they are not in this repository or its packages.
- **Rights holders:** if you have a concern, please open an issue or contact the maintainer, and it will be handled
  quickly.
