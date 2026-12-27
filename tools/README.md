# Shining Force Neo PC — tools (UPGRADE VERSION)

These scripts are what the launcher's **UPGRADE VERSION** button runs. They make high-definition versions of the
game's textures and videos **on your PC, from your own disc** (the `game\` folder the launcher copies from your
ISO). Nothing from the game is downloaded, and nothing made here may be shared: it is derived from the game.

The launcher runs each step without opening any other window: its progress bar, time left and the last lines of what
it is doing show up on the UPGRADE VERSION screen itself (the step writes `tools\work\status.txt`, and its full output
goes to `tools\work\upgrade.log`). Every step can be run again: finished work is kept and it resumes where it stopped.

| Step | What it does | Needs |
|---|---|---|
| `tools` | Downloads the upscalers into `tools\bin` (about 300 MB, see below) | Internet |
| `textures` | `game\DIRIMAGE.DAT` → `tools\work\textures` → `textures_hd\` (quick: menus, lettering, portraits, and dialogue backgrounds if there was a full pack; full: all 8,494 textures) | step `tools`, a Vulkan graphics card |
| `videos` | `game\SFBGM.AFS` → `tools\work\videos` → `videos_hd\video_NN.mp4` (1080p) | step `tools`, a Vulkan graphics card |
| `subtitles` | `tools\subtitles\<en\|es>` → `videos_hd\subtitles\` | — |
| `voices` | your own copy of the **Japanese version** (ISO image or folder) → `voices_jp\`: voices, sound of the videos and battle shouts | your Japanese disc |

By hand, from the game folder:

```powershell
powershell -ExecutionPolicy Bypass -File tools\upgrade.ps1 -Step textures -Mode full -Language en
powershell -ExecutionPolicy Bypass -File tools\upgrade.ps1 -Step voices -Source "D:\your Japanese copy.iso"
```

## Downloaded programs (step `tools`)

| Program | Licence | Source |
|---|---|---|
| Real-ESRGAN ncnn Vulkan 0.2.5.0 (with the `realesrgan-x4plus-anime` and `realesr-animevideov3` models) | BSD-3-Clause | https://github.com/xinntao/Real-ESRGAN |
| `remacri-4x` and `ultramix-balanced-4x` models | CC BY-NC-SA 4.0 (personal, non-commercial use) | https://github.com/upscayl/upscayl |
| FFmpeg (GPL build) | GPL | https://github.com/BtbN/FFmpeg-Builds |

Files are checked against their SHA-256 when the version is fixed (all except the FFmpeg "latest" build).

## Folders

- `textures\` — texture pipeline: `split_dirimage.ps1` (DIRIMAGE.DAT entries), `extract_textures.ps1` (PXTB textures
  to PNG + `indice.csv`), `build_pack.ps1` (upscales each group with its model and names the files as the game looks
  them up: `<data hash>_<palette hash>.png`), plus the fixes it calls: `backgrounds.ps1` (dialogue backgrounds without
  seams), `grass.ps1`, `trim_alpha.ps1`, `index_layers.ps1` (HUD glow), `title.ps1` (title menu, also in Spanish),
  `detail.ps1`, `upscale.ps1`.
- `videos\` — `extract_videos.ps1` and `upscale_videos.ps1` (Real-ESRGAN + the graphics card's HEVC encoder, or
  libx265).
- `voices\` — `extract_voices.ps1` and `VoicePack.cs` (format of `voices_jp\`). Both versions name every voice, so
  they are matched by name. The voices that only exist in English play as silence, and anything that is missing or does
  not match stays in English. The Japanese copy is only read.
- `subtitles\` — the port's own subtitle files.
- `bin\`, `work\` — created on your PC (downloads and intermediate files). `work\` can be deleted when you are done.
