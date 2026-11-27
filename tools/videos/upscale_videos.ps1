param(
  [Parameter(Mandatory)] [string]$inputDir,   # video_NN.sfd (extract_videos.ps1)
  [Parameter(Mandatory)] [string]$outputDir,  # receives video_NN.mp4 (the game reads videos_hd\)
  [string]$bin = (Join-Path $PSScriptRoot "..\bin"),
  [string]$work = (Join-Path $PSScriptRoot "..\work\videos\tmp_upscale"),
  [int[]]$only = @(),                         # video numbers (empty = 0..25)
  [int]$chunk = 1000,                         # frames per chunk (each x4 PNG takes ~3 MB of disk)
  [scriptblock]$onProgress = $null            # called with (fraction 0..1, text)
)
# Upscales the videos to 1080p with Real-ESRGAN (realesr-animevideov3) and saves them as HEVC, picture only (the game
# keeps the original sound):
#   00-16: the black bars are cropped (512x312 used = 16:9) -> 1920x1080
#   17-25: full 4:3 (512x416, 13:12 pixels)                 -> 1440x1080
# Works in chunks so the temporary PNGs do not fill the disk. Finished videos are kept, so it can be run again.
# Encoder: the graphics card's HEVC encoder (NVIDIA, AMD or Intel) if there is one, otherwise libx265 (slower).
$ErrorActionPreference = 'Stop'
$ff = Join-Path $bin "ffmpeg\ffmpeg.exe"; $fp = Join-Path $bin "ffmpeg\ffprobe.exe"
if (-not (Test-Path $ff)) {
  # Development tree: the ffmpeg built with the runtime.
  $dev = Join-Path $PSScriptRoot "..\..\runtime_build\PS2Recomp\out\build\ThirdParty\ffmpeg-prefix\src\ffmpeg_external\bin"
  if (Test-Path "$dev\ffmpeg.exe") { $ff = "$dev\ffmpeg.exe"; $fp = "$dev\ffprobe.exe" } else { throw "ffmpeg not found in $bin\ffmpeg: install the tools first" }
}
$esr = Join-Path $bin "realesrgan\realesrgan-ncnn-vulkan.exe"
if (-not (Test-Path $esr)) { throw "Real-ESRGAN not found in $bin\realesrgan: install the tools first" }
New-Item -ItemType Directory -Force $outputDir | Out-Null
function Report($f, $t) { if ($onProgress) { & $onProgress $f $t } else { Write-Host ("{0,3:N0}% {1}" -f ($f * 100), $t) } }

# HEVC encoder: the first one that works on this PC.
$enc = $null
foreach ($e in @(
    @("hevc_nvenc", "-preset p6 -rc vbr -cq 20"),
    @("hevc_amf", "-quality quality -rc cqp -qp_i 20 -qp_p 22"),
    @("hevc_qsv", "-preset slow -global_quality 20"),
    @("libx265", "-preset medium -crf 20"))) {
  & cmd /c "`"$ff`" -v error -f lavfi -i color=c=black:s=320x240:d=0.2 -c:v $($e[0]) -f null - >nul 2>&1"
  if ($LASTEXITCODE -eq 0) { $enc = $e; break }
}
if (-not $enc) { throw "no HEVC encoder works with this ffmpeg" }
Write-Host "Encoder: $($enc[0])"

$list = if ($only.Count) { $only } else { 0..25 }
$done = 0
foreach ($i in $list) {
  $name = 'video_{0:D2}' -f $i
  $src = Join-Path $inputDir "$name.sfd"; $dst = Join-Path $outputDir "$name.mp4"
  if (Test-Path $dst) { $done++; continue }
  if (-not (Test-Path $src)) { throw "missing $src" }
  $n = [int](& $fp -v error -f mpeg -count_packets -select_streams v:0 -show_entries stream=nb_read_packets -of csv=p=0 $src | Out-String).Trim()
  $fps = (& $fp -v error -f mpeg -select_streams v:0 -show_entries stream=r_frame_rate -of csv=p=0 $src | Out-String).Trim()
  if ($i -le 16) { $crop = "crop=512:312:0:52,"; $size = "1920:1080" } else { $crop = ""; $size = "1440:1080" }
  if (Test-Path $work) { Get-ChildItem $work -Recurse -File | Remove-Item -Force; Get-ChildItem $work -Directory | Remove-Item -Recurse -Force }
  New-Item -ItemType Directory -Force $work | Out-Null
  $parts = @(); $k = 0
  for ($start = 0; $start -lt $n; $start += $chunk) {
    $end = $start + $chunk - 1
    Report (($done + $start / [double]$n) / $list.Count) ("{0}: {1} / {2}" -f $name, $start, $n)
    $in = Join-Path $work "in"; $x4 = Join-Path $work "x4"
    New-Item -ItemType Directory -Force $in, $x4 | Out-Null
    & cmd /c "`"$ff`" -v error -y -f mpeg -i `"$src`" -an -vf `"${crop}select='between(n\,$start\,$end)'`" -fps_mode passthrough -start_number 0 `"$in\%05d.png`""
    if ($LASTEXITCODE -ne 0) { throw "ffmpeg could not read $src" }
    & cmd /c "`"$esr`" -i `"$in`" -o `"$x4`" -n realesr-animevideov3 -s 4 -f png >nul 2>&1"
    if ($LASTEXITCODE -ne 0) { throw "Real-ESRGAN failed (does the graphics card support Vulkan?)" }
    $part = Join-Path $work ('part_{0:D3}.mp4' -f $k)
    & cmd /c "`"$ff`" -v error -y -framerate $fps -start_number 0 -i `"$x4\%05d.png`" -vf `"scale=${size}:flags=lanczos,setsar=1,format=yuv420p`" -c:v $($enc[0]) $($enc[1]) -g 48 -tag:v hvc1 `"$part`""
    if ($LASTEXITCODE -ne 0) { throw "ffmpeg could not encode $name" }
    Remove-Item -Recurse -Force $in, $x4
    $parts += "file '$($part -replace '\\', '/')'"
    $k++
  }
  $lst = Join-Path $work "list.txt"
  [IO.File]::WriteAllLines($lst, [string[]]$parts)
  & cmd /c "`"$ff`" -v error -y -f concat -safe 0 -i `"$lst`" -c copy -movflags +faststart `"$dst.partial.mp4`""
  if ($LASTEXITCODE -ne 0) { throw "ffmpeg could not join $name" }
  Move-Item -Force "$dst.partial.mp4" $dst
  Get-ChildItem $work -File | Remove-Item -Force
  $done++
  Report ($done / [double]$list.Count) "$name"
}
