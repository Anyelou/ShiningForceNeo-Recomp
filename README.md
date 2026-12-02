# Shining Force Neo — PC port (Recomp)

> [!IMPORTANT]
> ## ❤️ Enjoying this project? [Please consider becoming a sponsor](https://github.com/sponsors/Anyelou)
> Your support lets me keep working on this port and on more passion projects like it, bringing iconic video games
> back to life on today's machines with a renewed, modern take. Every contribution, big or small, truly helps.
>
> **[💖 Sponsor on GitHub](https://github.com/sponsors/Anyelou)**

A fan-made **native Windows version** of *Shining Force Neo* (PlayStation 2, USA, SLUS-21206), built with
[PS2Recomp](https://github.com/ran-j/PS2Recomp). It is not an emulator: the game's code is recompiled to C++ and runs
directly on your PC. On top of that come PC options: up to 3× resolution, 16:9 widescreen and **21:9 ultrawide**,
60 fps, a full Spanish translation, and HD textures and videos that you make yourself from your own disc.

> **New in v1.01: 21:9 ultrawide support.** A real wider view for ultrawide monitors, not a stretched picture: the
> camera shows more of the world at the sides and the HUD sits at the screen edges. See [Ultrawide (21:9)](#ultrawide-219).

> **No game files are included, here or in the download.** You need the ISO of **your own disc** of Shining Force Neo,
> USA version (SLUS-21206). Unofficial project, not affiliated with or endorsed by SEGA.

**[⬇ Download the latest version](../../releases/latest)**

---

## Contents

- [Features](#features)
- [Requirements](#requirements)
- [Quick start](#quick-start)
- [Settings guide](#settings-guide)
- [Ultrawide (21:9)](#ultrawide-219)
- [UPGRADE VERSION: HD textures, HD videos and subtitles](#upgrade-version-hd-textures-hd-videos-and-subtitles)
- [Controls](#controls)
- [What has been tested](#what-has-been-tested)
- [Known issues](#known-issues)
- [Roadmap](#roadmap)
- [Reporting problems](#reporting-problems)
- [Building from source](#building-from-source)
- [Credits and licence](#credits-and-licence)

## Features

**Available now (v1.01)**

- Native PC version of the whole game, using your own ISO (checked: USA, SLUS-21206, unmodified).
- Internal resolution from native (512×416) up to ×3 (1536×1248).
- 16:9 widescreen with the HUD moved to the screen edges, plus 4:3 and other display modes.
- **21:9 ultrawide** (new in v1.01) for 2560×1080, 3440×1440 and similar monitors: wider view of the world, HUD at
  the edges, full-screen menus and videos shown at 16:9 so they never look stretched.
- 60 fps via image interpolation (the game logic stays at its original 30, so speed and timing are unchanged).
- Image filters (sharp, smooth, FXAA, CRT, Enhanced), optional removal of the dark character outline, the game's glow
  redone at full resolution, and optional contact shading.
- HD dialogue text (sharper letters in dialogue boxes).
- **Automatic graphics profile** the first time you play, chosen from your graphics card.
- Settings window (launcher) before playing, and the same options **while playing** with **F1**
  (on a controller: **Start + Select**). Changes apply at once.
- Keyboard and controller (Xbox/XInput and the controllers Windows recognizes), with full **button remapping**.
- **Complete Spanish fan translation** (dialogue, maps, menus, items and descriptions), applied as a patch to your
  ISO. Voices stay in English. Saves work in both languages.
- **UPGRADE VERSION**: HD textures, 1080p videos and subtitles (English and Spanish), made on your PC from your disc.

## Requirements

- 64-bit Windows 10 or 11.
- A graphics card with **OpenGL 4.3** and up-to-date drivers (NVIDIA GeForce GTX 600 or later, AMD Radeon HD 7000 or
  later, Intel HD 500 or later). The UPGRADE VERSION textures and videos steps also need **Vulkan**.
- About **3.5 GB** free for the game data (2.7 GB English + 0.7 GB Spanish), plus about **3.5 GB** more for HD textures
  and videos.
- The ISO of your disc, made with a DVD drive and any disc-copying program. No download links are given or accepted.

## Quick start

1. Download `ShiningForceNeo-PC-vX.Y.zip` from [Releases](../../releases) and unzip it into a folder you can write to
   (for example `Documents\ShiningForceNeo`; avoid `Program Files`).
2. Run **`ShiningForceNeo.exe`**.
3. In the settings window, select **Game disc (ISO)** and pick your ISO. The program checks that it is the right
   version.
4. Choose the **Language** and press **PLAY**. The first time, the game files are copied from the ISO (1–2 minutes).
   The ISO is not modified; afterwards you can move or delete it.

## Settings guide

All options are in the settings window (sections GAME, DISPLAY and SOUND) and in the **F1** menu while playing,
except *Language* and *Show at startup*, which are only in the settings window. They are saved in `options.ini`.

The first time, an **automatic profile** is picked from your graphics card:

| Your graphics card | Resolution | Frame rate | Filter |
|---|---|---|---|
| Integrated (Intel/AMD in the processor) | Native | 30 | Smooth |
| Dedicated, less than 4 GB | ×2 | 60 | Sharp |
| Dedicated, 4–8 GB | ×2 | 60 | Enhanced |
| 8 GB or more (RTX, Radeon RX 6000 or newer, Arc) | ×3 | 60 | Enhanced |

You can change everything afterwards.

### GAME

| Option | Values | What it does |
|---|---|---|
| Game disc (ISO) | — | Your ISO. Only needed the first time (and to switch language for the first time). |
| Language | English / Español | English = original game. Español = full fan translation (voices stay in English). |
| Skip videos | No / Yes | Skips the story videos. |
| HD videos | No / Yes | Plays the 1080p videos made with UPGRADE VERSION instead of the originals. |
| Subtitles | No / Yes | Subtitles for the voiced videos, in the language you play in. |
| Show at startup | Yes / No | Shows the settings window every time. If you turn it off, use F1 while playing. |

### DISPLAY

| Option | Values | What it does | Cost |
|---|---|---|---|
| Display mode | Windowed / Fullscreen | Also **F11** while playing. | — |
| Resolution | Native, ×2, ×3 | Internal resolution the 3D is drawn at. ×2 draws about half of what ×3 does. | **High** (main setting for weak cards) |
| Aspect ratio | 4:3 (original), 16:9 widescreen, 21:9 ultrawide, 16:9 stretched, Fill the window, Exact pixels | *16:9 widescreen* and *21:9 ultrawide* show more of the scene and move the HUD to the edges (see [Ultrawide (21:9)](#ultrawide-219)). | Low (21:9: about 5% more in busy battles) |
| Image filter | Sharp, Smooth, FXAA, CRT television, Enhanced | *Enhanced* = smooth edges and extra sharpness (recommended from ×2). *Sharp* keeps the pixels. | Low |
| Character outline | Original, Soft, Removed | The game draws a dark outline around characters; at high resolution it looks thick. | — |
| Scene glow | Original, Full resolution | The game's bloom/glow redone at the internal resolution: cleaner and **faster**. | *Original* is the **slower** one |
| Contact shading | Off, Soft, Normal | Adds soft shadows where objects meet (ambient occlusion). | Medium |
| Textures | Original, Enhanced | *Enhanced* uses the HD textures made with UPGRADE VERSION. It is also slightly faster. | — |
| Frame rate | 30 (original), 60 (interpolated) | 60 = extra in-between images; the game itself still runs at 30. Menus and dialogue that already run at 60 are left alone. | Medium |
| Show FPS | No / Yes | Frame-rate counter. | — |

### SOUND

| Option | What it does |
|---|---|
| Volume | Master volume. |

**If the game runs slowly**, in this order: lower the **Resolution** (×3 → ×2 → Native), set **Frame rate** to 30,
turn **Contact shading** off, keep **Scene glow** at *Full resolution*. The processor is rarely the limit: two cores
are enough for 30 fps.

## Ultrawide (21:9)

New in **v1.01**. For ultrawide monitors (2560×1080, 3440×1440, 5120×2160…).

**How to turn it on**: in the settings window or the **F1** menu, set **Aspect ratio** to **21:9 ultrawide**, then
use fullscreen (**F11**) or a maximized window. It applies at once, no restart needed. In `options.ini` it is
`aspect=21:9`. Older `options.ini` files keep working as they are.

**What you get**

- **More to see, nothing cut off.** The camera widens its horizontal view (*Hor+*): you see more of the world at the
  left and right, while the top and bottom stay exactly as in 16:9. Nothing is stretched. Towns, Greensleeves, the
  forest, the fort and busy battles were checked edge to edge: no missing scenery, and enemies at the sides are drawn
  and animated.
- **HUD at the edges, at its normal shape.** Health and MP, the companion ring, the skill column, the minimap and
  button hints move to the corners and sides of the wide screen, keeping their proportions. Enemy health bars stay
  above their enemies.
- **Full-screen menus and videos at 16:9.** The status screen, journal and save menus, the title screen and the story
  videos were drawn for a narrower screen. They are shown at 16:9 with black bars at the sides, exactly as they look
  in 16:9 mode, instead of being stretched. The ring menu, which floats over the game, uses the full width.

**Good to know**

- The picture is 64:27 (2.37:1), the shape of 2560×1080 and 5120×2160. On 3440×1440 (2.39:1) there are very thin
  bars at the sides.
- Super-ultrawide 32:9 monitors are not supported yet; use 21:9 there (with bars at the sides).
- It costs about 5% more graphics work in busy battles (more on screen); exploration is the same as 16:9.
- It was tested at 2560×1080 with the game's own capture tools, not yet on many real ultrawide monitors.
  If something looks wrong, please [open an issue](../../issues) with a screenshot.

## UPGRADE VERSION: HD textures, HD videos and subtitles

The **UPGRADE VERSION** button in the settings window makes high-definition versions **on your PC, from your own
disc** (nothing from the game is downloaded). Everything happens on that screen: each step shows a progress bar, time
left and what it is doing. If it stops or you cancel it, running it again resumes where it left off.

| Step | What it does | Time and space |
|---|---|---|
| 1. Upscaling tools | Downloads the Real-ESRGAN AI upscaler (BSD-3), two Upscayl models (remacri and ultramix, CC BY-NC-SA 4.0: personal, non-commercial use) and FFmpeg | About 300 MB |
| 2. HD textures | *Quick*: menus, lettering and portraits. *Full*: all 8,494 textures, each kind with the model that suits it (portraits, scenery, effects…) | Quick: minutes. Full: 15 min to several hours, about 2 GB |
| 3. HD videos | The 26 videos at 1080p | One hour or more, about 1.5 GB |
| 4. Subtitles | Subtitles for the voiced videos, in English and Spanish | Seconds |

When a step finishes, its option is turned on (*Textures: Enhanced*, *HD videos*, *Subtitles*). Details and manual
use: [`tools/README.md`](tools/README.md).

> What UPGRADE VERSION makes (`textures_hd\`, `videos_hd\`, `tools\work\`) comes from your disc: **do not share it**.

## Controls

| PS2 controller | Keyboard | PC controller |
|---|---|---|
| Left stick (move) | W A S D | Left stick |
| D-pad (menus, skills) | Arrow keys | D-pad |
| ✕ (confirm) | X or Space | A / Cross |
| ○ (cancel) | C or Esc | B / Circle |
| □ | Z or Numpad 0 | X / Square |
| △ | V or Numpad 1 | Y / Triangle |
| L1 / R1 | Q / E | LB / RB |
| L2 / R2 | Left Shift / Right Shift | LT / RT |
| Start / Select | Enter / Tab | Start / Back |

- **F1**: options while playing (controller: **Start + Select**). **F11**: fullscreen.
- **CONTROLLER SETUP** (settings window and F1): remap every button and key, and set the stick dead zone. Keyboard and
  controller work at the same time.

## What has been tested

- **Full game flow** from the ISO check to playing, in English and Spanish, on the developer's PC and on a second PC
  using only the release zip.
- Settings window, F1 menu, controller setup, saving and overwriting save files.
- All resolutions and filters (×4 was removed from v1.0: it did not look right); ×3 + 60 fps + Enhanced textures is the developer's everyday setup.
- 16:9 HUD on exploration and battles that were played; busy battles with many enemies hold 30 fps.
- 21:9 ultrawide at 2560×1080: town, Greensleeves, forest, fort, a busy battle, the ring, status and journal menus,
  title screen and videos (screen captures, edges checked for missing objects).
- Sound and music (no known problems), voices and videos, HD videos with subtitles.
- UPGRADE VERSION: tools and subtitles steps fully; textures step on a fresh install.

**Not tested yet**: many different PCs and graphics cards (especially integrated graphics), every dialogue, menu
and battle in 16:9 and 21:9, real ultrawide monitors, the full UPGRADE VERSION textures and videos steps on other PCs, Bluetooth controllers.

## Known issues

- **Bluetooth controllers** do not work yet; use a cable or a USB receiver.
- A controller that Windows does not recognize by name shows no buttons.
- In a couple of dialogues (the soldier Mosby, and GAIA in the forest) a portrait shows a dark band and a misplaced
  part of the face. It only happens in those scenes and goes away when the portrait changes.
- Slight seams around the eyes and mouth of dialogue portraits, most visible on large or 4K screens. They are less
  visible with *Character outline: Original* and *Image filter: Sharp*.
- A black oval in one battle at the fort.
- 21:9: dialogue scenes with portraits have not been checked one by one yet; please report any that look off.
- Sound **reverb** (echo) is not emulated yet: some places sound drier than on PS2.
- Spanish: a few labels stored as images stay in English (*Back*, *OK*, *Turn Page*, *Exit*); one word overlaps a
  grade letter on the status screen.
- Building from source (*plan B*) gives a slightly slower game in some newer areas than the release zip.

## Roadmap

**Planned**

- Fixes for the known issues above.
- **×4 resolution** (2048×1664): taken out of v1.0 because it does not look right yet; it will come back once fixed.
- Bluetooth and more controllers.
- Sound reverb.
- Spanish: the remaining labels drawn as images, and a full proofreading pass.
- Better performance on integrated graphics.
- **More visual and graphics improvements**: on top of ×4, things like better shadows and lighting, cleaner edges,
  sharper effects and more polish on the HD textures, always as options you can turn off.

**Being studied** (no promises: each one needs research first)

- **Japanese voices with English or Spanish subtitles.** Shining Force Neo was also released in Japan. The idea is
  that players who own the **Japanese disc** can use its voices in this version, with subtitles in English or Spanish
  (the video subtitles are already made in both languages). Nothing would be downloaded: the voices would come from
  your own Japanese ISO.
- **New game modes**, as options when starting a new game:
  - *Random items*: shuffled item drops and treasure (randomizer).
  - *Easy farm*: more experience and money, for a relaxed playthrough.
  - *Hardcore*: stronger enemies and harsher rules.
  - *Roguelike*: random runs with permanent death.
- **Local multiplayer**: a second player taking control of one of the allies who fight at your side. The game was made
  for one player only, so this is the hardest idea on the list and may turn out not to be possible.

**Ideas for later**

- Linux support.
- Mods and community patches as separate files.
- Automatic updates.

## Reporting problems

Open an [issue](../../issues) with: your Windows version, graphics card, settings, what happened and where, and the
`game.log` file from the game folder (open it first: it may show your folder names).

**Never attach, ask for or link ISOs or game files.** Issues that do will be closed.

## Building from source

This repository holds **only the port's own code and PS2Recomp**. The game's code is generated on your PC from your
ISO with PS2Recomp (static recompilation to C++).

Requirements: 64-bit Windows 10/11, a CPU with AVX2, Visual Studio 2022 with *Desktop development with C++* and
*C++ Clang tools for Windows*, CMake 3.21+ and Git in the PATH, about 5 GB free. The first run takes 20–40 minutes.

```powershell
powershell -ExecutionPolicy Bypass -File plan_b\generate_from_iso.ps1 -iso "D:\path\Shining Force Neo (USA).iso"
```

When it finishes, open `play\ShiningForceNeo.exe` and choose the same ISO in the settings window.

**What is here**

- `ps2xRuntime\` — the runtime: GS on the GPU, VU1, audio, settings window, ISO reader, image enhancements.
- `ps2xRecomp\`, `ps2xIOP\`, `ps2xAnalyzer\`… — PS2Recomp with the port's changes.
- `plan_b\` — generates the game code from your ISO; the recipes only store positions inside the game executable and
  the port's own changes.
- `data\` — the Spanish translation patch (`translation_es.sfnpatch`: only the Spanish text and its pointers) and the
  HD letters (`hd_font.bin`, drawn with Arial).
- `tools\` — the scripts behind UPGRADE VERSION.

The GitHub Actions workflow inherited from PS2Recomp runs only on demand: the full port cannot be built without the
code generated from your ISO.

## Credits and licence

- PC port and Spanish translation: **Anyelou** (with help from Claude, by Anthropic).
- [PS2Recomp / ps2xRuntime](https://github.com/ran-j/PS2Recomp) by ran-j and contributors — GPL-3.0.
- raylib and GLFW (zlib), Dear ImGui (MIT), rlImGui (zlib), FFmpeg (LGPL 2.1) and its libraries.

This project is licensed under **GPL-3.0** (see [`LICENSE`](LICENSE)), like PS2Recomp.
*Shining Force Neo* © SEGA. This project is not affiliated with or endorsed by SEGA. The game is not included.
