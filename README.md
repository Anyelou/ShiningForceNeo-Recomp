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

> **New in v1.02: fixes from your reports.** Attack speed now works as it should (#3), skill icons and button labels
> are in place (#2), and a rare freeze, the large map in 16:9/21:9, the seams in dialogue faces and backgrounds and the
> bright dots in the forest's light shafts are fixed. Also new: optional **Japanese voices** from your own
> Japanese copy, an **Updates** button, and automatic layouts for unlisted controllers.
> [Release notes](../../releases/latest).
>
> **Already playing an older version?** See [Updating to v1.02](#updating-to-v102). If you made the HD textures, they
> also need a [quick repair](#repair-your-hd-textures).
>
> **Since v1.01: 21:9 ultrawide support.** A real wider view for ultrawide monitors, not a stretched picture. See
> [Ultrawide (21:9)](#ultrawide-219).

> **No game files are included, here or in the download.** You need the ISO of **your own disc** of Shining Force Neo,
> USA version (SLUS-21206). Unofficial project, not affiliated with or endorsed by SEGA.

**[⬇ Download the latest version](../../releases/latest)**

![Greensleeves at high internal resolution, in widescreen](docs/greensleeves.jpg)

*The large map in 16:9, before and after v1.02:*

![Large map in Greensleeves Square: cut into pieces in v1.01, whole in v1.02](docs/map_before_after.jpg)

---

## Contents

- [Features](#features)
- [Requirements](#requirements)
- [Quick start](#quick-start)
- [Updating to v1.02](#updating-to-v102)
- [Settings guide](#settings-guide)
- [Ultrawide (21:9)](#ultrawide-219)
- [UPGRADE VERSION: HD textures, HD videos, subtitles and Japanese voices](#upgrade-version-hd-textures-hd-videos-subtitles-and-japanese-voices)
- [Controls](#controls)
- [What has been tested](#what-has-been-tested)
- [Known issues](#known-issues)
- [Roadmap](#roadmap)
- [Reporting problems](#reporting-problems)
- [Building from source](#building-from-source)
- [Credits and licence](#credits-and-licence)

## Features

**Available now (v1.02)**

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
  ISO. Saves work in both languages.
- **Updates from the settings window** (new in v1.02): checks GitHub when you ask, then downloads, verifies and installs
  the new version without touching your saves or settings.
- **UPGRADE VERSION**: HD textures, 1080p videos and subtitles (English and Spanish), made on your PC from your disc.
- **Japanese voices** (new in v1.02: dialogue, videos and battle shouts) with English or Spanish text, if you own the
  Japanese disc.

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

## Updating to v1.02

From v1.0 or v1.01 this update is done **by hand**. From v1.02 on, the **Updates** row of the settings window can do it
for you.

1. **Close the game** and make a copy of its `saves\` folder somewhere else, just in case.
2. Download **`ShiningForceNeo-PC-v1.02.zip`** from [Releases](../../releases/latest) (not the *Source code* files).
3. Open the zip, select **everything inside it** and copy it into **your current game folder**, the one that already has
   `ShiningForceNeo.exe`.
4. When Windows asks, choose **Replace the files in the destination**.
5. Run `ShiningForceNeo.exe`. If the settings window has an **Updates** row, you are on the new version.
6. Press **PLAY**. The first time, a *Loading* screen can stay for up to about a minute while the graphics card gets
   ready. That is normal: do not close it.

- **Do not delete the old folder**: your saves, settings, game files and HD packs are in it, and they stay as they are.
- *Extract All* in Windows makes a **new** folder. If you use it, move the files from that folder into your game folder.
- If you play in **Spanish**, the text is prepared again the first time. Keep your ISO at hand: it may be asked for.

### Repair your HD textures

Only if you made the **HD textures** with v1.0 or v1.01. Updating the program does not change textures that are already
made, so the seams in dialogue faces and backgrounds stay until you repair them:

1. Open the settings window and press **UPGRADE VERSION**.
2. In step 2, *HD textures*, press **REPAIR FACES & BACKGROUNDS** and wait until it finishes.
3. Go back and check that **Textures** is set to *Enhanced*.

It redoes only the faces and, if you had made the *Full* pack, the backgrounds. You do not need to make all the textures
again (it took about 3 minutes on the developer's PC; it depends on your graphics card). The button only appears if you
already have HD textures; if it is greyed out, the screen tells you what is missing.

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
| Language | English / Español | English = original game. Español = full fan translation. |
| Voices | English / Japanese | Language of the voices. Japanese needs step 5 of UPGRADE VERSION, with your own Japanese copy. |
| Skip videos | No / Yes | Skips the story videos. |
| HD videos | No / Yes | Plays the 1080p videos made with UPGRADE VERSION instead of the originals. |
| Subtitles | No / Yes | Subtitles for the voiced videos, in the language you play in. |
| Show at startup | Yes / No | Shows the settings window every time. If you turn it off, use F1 while playing. |
| Updates | (button) | Checks GitHub for a new version and offers to install it. Only connects when you click it. The previous program files are kept in `update\previous\`. |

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

## UPGRADE VERSION: HD textures, HD videos, subtitles and Japanese voices

The **UPGRADE VERSION** button in the settings window makes high-definition versions **on your PC, from your own
disc** (nothing from the game is downloaded). Everything happens on that screen: each step shows a progress bar, time
left and what it is doing. If it stops or you cancel it, running it again resumes where it left off.

| Step | What it does | Time and space |
|---|---|---|
| 1. Upscaling tools | Downloads the Real-ESRGAN AI upscaler (BSD-3), two Upscayl models (remacri and ultramix, CC BY-NC-SA 4.0: personal, non-commercial use) and FFmpeg | About 300 MB |
| 2. HD textures | *Quick*: menus, lettering and portraits. *Full*: all 8,494 textures, each kind with the model that suits it (portraits, scenery, effects…). *Repair faces & backgrounds*: redoes only those, for textures made with v1.01 or earlier | Quick: minutes. Full: 15 min to several hours, about 2 GB |
| 3. HD videos | The 26 videos at 1080p | One hour or more, about 1.5 GB |
| 4. Subtitles | Subtitles for the voiced videos, in English and Spanish | Seconds |
| 5. Japanese voices | Choose your own copy of the **Japanese version** (ISO image or folder): its voices are extracted (dialogue, videos and battle shouts). Lines never recorded in Japanese show only their text | Under a minute, about 420 MB |

When a step finishes, its option is turned on (*Textures: Enhanced*, *HD videos*, *Subtitles*, *Voices*). Details and manual
use: [`tools/README.md`](tools/README.md).

> What UPGRADE VERSION makes (`textures_hd\`, `videos_hd\`, `voices_jp\`, `tools\work\`) comes from your discs: **do not share it**.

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

- **Full game flow** from the ISO check to playing, in English and Spanish, on the developer's PC (and, with an earlier
  version, on a second PC using only the release zip).
- Settings window, F1 menu, controller setup, saving and overwriting save files.
- All resolutions and filters (×4 was removed from v1.0: it did not look right); ×3 + 60 fps + Enhanced textures is the developer's everyday setup.
- 16:9 HUD on exploration and battles that were played; busy battles with many enemies hold 30 fps.
- 21:9 ultrawide at 2560×1080: town, Greensleeves, forest, fort, a busy battle, the ring, status and journal menus,
  title screen and videos (screen captures, edges checked for missing objects).
- Sound and music, voices and videos, HD videos with subtitles.
- UPGRADE VERSION: tools and subtitles steps fully; textures step on a fresh install (v1.0).
- New in v1.02: attack speed against the original game's own calculation, the skill column with three staffs of five or
  more spells, the large map in Greensleeves in 4:3, 16:9 and 21:9, the light shafts in one forest scene (screen
  captures), and the repaired faces and backgrounds while playing.

**Not tested yet**: many different PCs and graphics cards (especially integrated graphics), every dialogue, menu
and battle in 16:9 and 21:9, real ultrawide monitors, the full UPGRADE VERSION textures and videos steps on other PCs, Bluetooth controllers,
updating from the settings window outside a simulated update, the large map in other areas, the Japanese voices in every
scene, and the renewed HD portraits and backgrounds in every dialogue.

## Known issues

- **Bluetooth and unlisted controllers**: they now get a standard button layout automatically (new in v1.02), but this
  has only been checked with simulated controllers. If a button is wrong, change it in *Controller setup* and please report it.
- In a couple of dialogues (the soldier Mosby, and GAIA in the forest) a portrait shows a dark band and a misplaced
  part of the face. It only happens in those scenes and goes away when the portrait changes.
- HD textures made with v1.01 or earlier show slight seams in dialogue portraits and backgrounds until you
  [repair them](#repair-your-hd-textures) with v1.02. The repaired textures have not been checked in every dialogue yet;
  please report any seam you still see.
- A black oval in one battle at the fort.
- 21:9: dialogue scenes with portraits have not been checked one by one yet; please report any that look off.
- Spanish: labels stored as images are now translated too, but the HD textures step does not make sharp versions of them yet.
- Building from source (*plan B*) gives a slightly slower game in some newer areas than the release zip.

## Roadmap

**Planned**

- Fixes for the known issues above.
- **×4 resolution** (2048×1664): taken out of v1.0 because it does not look right yet; it will come back once fixed.
- More controllers.
- Spanish: sharp HD versions of the labels drawn as images, and a full proofreading pass.
- Better performance on integrated graphics.
- **More visual and graphics improvements**: on top of ×4, things like better shadows and lighting, cleaner edges,
  sharper effects and more polish on the HD textures, always as options you can turn off.

**Being studied** (no promises: each one needs research first)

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
