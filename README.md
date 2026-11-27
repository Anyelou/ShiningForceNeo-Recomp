# Shining Force Neo PC

Native Windows port of **Shining Force Neo** (PS2, USA version, SLUS-21206), with a Spanish translation, up to x4 resolution, 16:9, 60 fps interpolation and an options launcher.

> This repository **contains nothing from the game**: no ISO, no PS2 executable, no graphics, sound or text. You need your own copy of the game.

### Play (quick way)
Download the zip from the *Releases* page, unzip it, open `ShiningForceNeo.exe` and choose the ISO of your copy of the game in the launcher. Full instructions are in the zip's `README.md`.

### Generate and build from your ISO (without downloading the executable)
The game code is generated on your PC from your ISO with [PS2Recomp](https://github.com/ran-j/PS2Recomp) (static recompilation to C++).

Requirements:
- 64-bit Windows 10/11, a CPU with AVX2 and a graphics card with OpenGL 4.3.
- Visual Studio 2022 with "Desktop development with C++" and "C++ Clang tools for Windows".
- CMake 3.21 or newer and Git, both in the PATH.
- About 5 GB free. The first run takes 20 to 40 minutes (about 20 on a 16-thread PC).

From PowerShell, in the repository folder:

```powershell
powershell -ExecutionPolicy Bypass -File plan_b\generate_from_iso.ps1 -iso "D:\path\Shining Force Neo (USA).iso"
```

When it finishes, open `play\ShiningForceNeo.exe` and choose the same ISO in the launcher.

### What is here
- `ps2xRuntime\`: the runtime (GS on the GPU, VU1, audio, launcher, ISO reader, image enhancements). Based on PS2Recomp.
- `ps2xRecomp\`, `ps2xIOP\`, etc.: PS2Recomp with the port's changes.
- `plan_b\`: the script that generates the game code from your ISO, the recompiler configuration and the recipes. The recipes only store positions inside the game executable and the port's own changes.
- `data\`: the translation patch (`translation_es.sfnpatch`: only the Spanish text and its pointers) and the HD letters (`hd_font.bin`, drawn with Arial).
- `tools\`: the scripts behind the launcher's UPGRADE VERSION button (HD textures, HD videos and subtitles, made on your PC from your disc; see `tools\README.md`).

### Licence
GPL-3.0 (see `LICENSE`), like PS2Recomp. Shining Force Neo is © SEGA. This project is not affiliated with SEGA.
