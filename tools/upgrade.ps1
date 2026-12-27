param(
  [ValidateSet("tools", "textures", "videos", "subtitles", "voices")] [string]$Step = "textures",
  [ValidateSet("quick", "full", "repair")] [string]$Mode = "full",   # textures: quick = menus, lettering, portraits; full = all; repair = redo the dialogue portraits and backgrounds of a finished pack
  [ValidateSet("en", "es")] [string]$Language = "en",
  [string]$Source = "",   # voices: your copy of the Japanese version (ISO image, or folder with its files)
  [switch]$Launcher   # started by the launcher: no window, output goes to tools\work\upgrade.log, never waits for a key
)
# Shining Force Neo (PC) - the steps behind the launcher's UPGRADE VERSION screen. The launcher runs each step without
# a window and shows, on its own screen, the progress the step reports in tools\work\status.txt (progress=0..1,
# text=..., result=ok|error) and the last lines of its output (tools\work\upgrade.log). Everything is made on this PC
# from the player's own disc (the game\ folder the launcher copies from the ISO); nothing from the game is downloaded.
#   tools      downloads the AI upscaler (Real-ESRGAN, BSD-3), two extra models (Upscayl remacri and ultramix,
#              CC BY-NC-SA 4.0: personal, non-commercial use) and FFmpeg (GPL build) into tools\bin.
#   textures   game\DIRIMAGE.DAT -> tools\work\textures (entries, extracted PNGs, x4 versions) -> textures_hd\
#   videos     game\SFBGM.AFS -> tools\work\videos\originals -> videos_hd\video_NN.mp4 (1080p)
#   subtitles  tools\subtitles\<en|es>\*.srt -> videos_hd\subtitles\
#   voices     the player's own copy of the Japanese version (-Source) -> voices_jp\ (voices, sound of the videos and
#              battle shouts). Nothing is written to the game's files or to the Japanese copy.
# Every step can be run again: finished work is kept and it resumes where it stopped.
# Can also be run by hand from the game folder, e.g.:
#   powershell -ExecutionPolicy Bypass -File tools\upgrade.ps1 -Step textures -Mode full -Language en
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
$status = Join-Path $PSScriptRoot "work\status.txt"
$bin = Join-Path $PSScriptRoot "bin"
$utf8 = New-Object Text.UTF8Encoding $false
if ($Launcher) { try { [Console]::OutputEncoding = $utf8 } catch {} }   # the launcher reads the log as UTF-8
else { try { $Host.UI.RawUI.WindowTitle = "Shining Force Neo - Upgrade version: $Step" } catch {} }

function T([string]$en, [string]$es) { if ($Language -eq "es") { $es } else { $en } }
function Set-Status([double]$progress, [string]$text, [string]$result = "", [switch]$quiet) {
  $lines = @(("progress=" + $progress.ToString("0.000", [Globalization.CultureInfo]::InvariantCulture)), "text=$text")
  if ($result) { $lines += "result=$result" }
  New-Item -ItemType Directory -Force (Split-Path $status) | Out-Null
  [IO.File]::WriteAllLines("$status.tmp", [string[]]$lines, $utf8)
  Move-Item -Force "$status.tmp" $status
  if ($text -and -not $quiet) { Write-Host ("[{0,3:N0} %] {1}" -f ($progress * 100), $text) -ForegroundColor Cyan }
}
function Get-GameDir {
  foreach ($d in "game", "juego") { if (Test-Path (Join-Path $root "$d\DIRIMAGE.DAT")) { return (Join-Path $root $d) } }
  throw (T "The game data is not ready: choose your ISO in the launcher and press PLAY once." "Los datos del juego no están preparados: elige tu ISO en el lanzador y pulsa JUGAR una vez.")
}
# Downloads $url to $dst (checked against $sha256 when given). While it downloads, the status goes from $from to $to
# with the MB received, so the launcher's bar moves.
function Get-Download([string]$url, [string]$dst, [string]$sha256 = "", [double]$from = -1, [double]$to = -1, [string]$label = "") {
  if ((Test-Path $dst) -and (-not $sha256 -or (Get-FileHash $dst -Algorithm SHA256).Hash -eq $sha256)) { return }
  New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
  Write-Host (T "Downloading $url" "Descargando $url")
  [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
  $req = [Net.HttpWebRequest]::Create($url)
  $req.UserAgent = "ShiningForceNeo-PC-tools"
  $req.Timeout = 30000; $req.ReadWriteTimeout = 60000
  $resp = $req.GetResponse()
  try {
    $len = $resp.ContentLength
    $in = $resp.GetResponseStream()
    $out = [IO.File]::Create("$dst.partial")
    try {
      $buf = New-Object byte[] 262144; $got = 0L; $last = [DateTime]::MinValue
      while (($n = $in.Read($buf, 0, $buf.Length)) -gt 0) {
        $out.Write($buf, 0, $n); $got += $n
        if ($from -ge 0 -and ([DateTime]::Now - $last).TotalMilliseconds -ge 400) {
          $last = [DateTime]::Now
          $f = if ($len -gt 0) { [Math]::Min(1.0, $got / [double]$len) } else { 0.0 }
          $mb = if ($len -gt 0) { "{0:N0} / {1:N0} MB" -f ($got / 1MB), ($len / 1MB) } else { "{0:N0} MB" -f ($got / 1MB) }
          Set-Status ($from + ($to - $from) * $f) "$label $mb" -quiet
        }
      }
    } finally { $out.Close(); $in.Close() }
  } finally { $resp.Close() }
  Write-Host ("  {0:N1} MB" -f ((Get-Item "$dst.partial").Length / 1MB))
  if ($sha256 -and (Get-FileHash "$dst.partial" -Algorithm SHA256).Hash -ne $sha256) {
    Remove-Item -Force "$dst.partial"
    throw (T "The downloaded file does not match the expected one: $url" "El fichero descargado no es el esperado: $url")
  }
  Move-Item -Force "$dst.partial" $dst
}
# Keeps Windows awake while a long step runs (the screen can still turn off).
Add-Type -Namespace Sfn -Name Power -MemberDefinition '[DllImport("kernel32.dll")] public static extern uint SetThreadExecutionState(uint f);'
[void][Sfn.Power]::SetThreadExecutionState([uint32]2147483649)   # ES_CONTINUOUS | ES_SYSTEM_REQUIRED

function Step-Tools {
  $zip = Join-Path $bin "zip"
  Set-Status 0.02 (T "Downloading Real-ESRGAN (45 MB)..." "Descargando Real-ESRGAN (45 MB)...")
  $z = Join-Path $zip "realesrgan-ncnn-vulkan-20220424-windows.zip"
  Get-Download "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/realesrgan-ncnn-vulkan-20220424-windows.zip" $z "ABC02804E17982A3BE33675E4D471E91EA374E65B70167ABC09E31ACB412802D" 0.02 0.22 (T "Downloading Real-ESRGAN:" "Descargando Real-ESRGAN:")
  if (-not (Test-Path (Join-Path $bin "realesrgan\realesrgan-ncnn-vulkan.exe"))) { Expand-Archive -Force $z (Join-Path $bin "realesrgan") }
  Set-Status 0.25 (T "Downloading the extra models (67 MB)..." "Descargando los modelos extra (67 MB)...")
  $m = "https://raw.githubusercontent.com/upscayl/upscayl/main/resources/models"
  $models = @{
    "remacri-4x.bin" = "A43BE595C0D743314C30B50FE7EF188BE0C61CC55C46CE81ADB79BA4B3C3FB7A"
    "remacri-4x.param" = "859ECBA5B3592ECF3E76C93BED65E9F627B5236DD696AAE5A84ECF8C93AB65CE"
    "ultramix-balanced-4x.bin" = "171CAE5968485D366B4FB575D232F98D117D94B766B15F22849CFCCDE40D2050"
    "ultramix-balanced-4x.param" = "859ECBA5B3592ECF3E76C93BED65E9F627B5236DD696AAE5A84ECF8C93AB65CE"
  }
  $i = 0
  foreach ($k in $models.Keys) {
    $a = 0.25 + 0.05 * $i; $i++
    Get-Download "$m/$k" (Join-Path $bin "models_upscayl\$k") $models[$k] $a ($a + 0.05) ((T "Downloading model" "Descargando modelo") + " $k ($i/4):")
  }
  Set-Status 0.45 (T "Downloading FFmpeg (about 200 MB)..." "Descargando FFmpeg (unos 200 MB)...")
  $ffDir = Join-Path $bin "ffmpeg"
  if (-not (Test-Path (Join-Path $ffDir "ffmpeg.exe"))) {
    $fz = Join-Path $zip "ffmpeg-win64-gpl.zip"
    Get-Download "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl.zip" $fz "" 0.45 0.84 (T "Downloading FFmpeg:" "Descargando FFmpeg:")
    Set-Status 0.85 (T "Unpacking FFmpeg..." "Descomprimiendo FFmpeg...")
    $tmp = Join-Path $zip "ffmpeg_unzip"
    if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
    Expand-Archive -Force $fz $tmp
    New-Item -ItemType Directory -Force $ffDir | Out-Null
    foreach ($e in "ffmpeg.exe", "ffprobe.exe") { Get-ChildItem $tmp -Recurse -Filter $e | Select-Object -First 1 | Copy-Item -Destination $ffDir }
    Get-ChildItem $tmp -Recurse -Filter "LICENSE*" | Select-Object -First 1 | Copy-Item -Destination (Join-Path $ffDir "LICENSE.txt")
    Remove-Item -Recurse -Force $tmp
  }
  # Vulkan check: upscale a small picture.
  Set-Status 0.9 (T "Checking that the graphics card can run the upscaler..." "Comprobando que la tarjeta gráfica puede usar el reescalador...")
  Add-Type -AssemblyName System.Drawing
  $t = Join-Path $PSScriptRoot "work\vulkan_test"
  New-Item -ItemType Directory -Force $t | Out-Null
  $bmp = New-Object Drawing.Bitmap 32, 32
  $bmp.Save((Join-Path $t "in.png"), [Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  $esr = Join-Path $bin "realesrgan\realesrgan-ncnn-vulkan.exe"
  & cmd /c "`"$esr`" -i `"$t\in.png`" -o `"$t\out.png`" -n realesrgan-x4plus-anime -s 4 >nul 2>&1"
  $ok = $LASTEXITCODE -eq 0 -and (Test-Path "$t\out.png")
  Remove-Item -Recurse -Force $t
  if (-not $ok) { throw (T "The upscaler cannot run on this graphics card (it needs Vulkan). Update the graphics driver and try again." "El reescalador no funciona con esta tarjeta gráfica (necesita Vulkan). Actualiza el controlador de la tarjeta y vuelve a intentarlo.") }
  @(
    "Downloaded by tools\upgrade.ps1 on $(Get-Date -Format 'yyyy-MM-dd')."
    "Real-ESRGAN ncnn Vulkan (xinntao/Real-ESRGAN): BSD-3-Clause."
    "remacri-4x and ultramix-balanced-4x (from upscayl/upscayl): CC BY-NC-SA 4.0 - personal, non-commercial use only."
    "FFmpeg (BtbN/FFmpeg-Builds, GPL build): see ffmpeg\LICENSE.txt."
  ) | Set-Content -Encoding UTF8 (Join-Path $bin "ready.txt")
  Set-Status 1 (T "Tools installed." "Herramientas instaladas.") "ok"
}

# Repair (27-12): redoes only the dialogue portraits and backgrounds of a pack that is already made (textures\repair.ps1).
function Repair-Textures($game, $entries, $originals, $x4, $pack) {
  if (-not (Get-ChildItem $pack -Filter *.png -File -ErrorAction SilentlyContinue | Select-Object -First 1)) { throw (T "There are no HD textures to repair: make them first (Quick or Full)." "No hay texturas HD que reparar: hazlas antes (Rápida o Completa).") }
  if (-not (Test-Path (Join-Path $originals "indice.csv"))) {
    Set-Status 0.01 (T "Reading DIRIMAGE.DAT from your disc..." "Leyendo DIRIMAGE.DAT de tu disco...")
    & (Join-Path $PSScriptRoot "textures\split_dirimage.ps1") -gameDir $game -outputDir $entries
    Set-Status 0.02 (T "Extracting the textures..." "Extrayendo las texturas...")
    & (Join-Path $PSScriptRoot "textures\extract_textures.ps1") -dir $entries -out $originals
  }
  Set-Status 0.03 (T "Preparing the portraits..." "Preparando las caras...")
  $keys = @{}; Get-ChildItem $pack -Filter *.png -File | ForEach-Object { $keys[$_.BaseName] = $true }
  $withBg = [bool](Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';' | Where-Object { $_.nombre -match '^[es]BG\d' -and $keys.ContainsKey($_.clave) } | Select-Object -First 1)
  $stop = "$status.stop"; Remove-Item -Force $stop -ErrorAction SilentlyContinue
  $msgs = @((T "Repairing portraits" "Reparando caras"), (T "Repairing backgrounds" "Reparando fondos"), (T "Saving the repaired textures..." "Guardando las texturas reparadas..."))
  $mon = Start-Job -ArgumentList $x4, $withBg, $status, $stop, $msgs, ([DateTime]::UtcNow) -ScriptBlock {
    param($x4, $withBg, $status, $stop, $msgs, $start)
    $utf8 = New-Object Text.UTF8Encoding $false
    # Folders left by a cancelled run are older than $start and do not count.
    function Count($d) { @(Get-ChildItem $d -Filter *.png -File -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTimeUtc -ge $start }).Count }
    $share = if ($withBg) { 0.36 } else { 0.9 }   # part of the time that the portraits take
    $max = 0.03; $totP = 0; $totB = 0; $text = ""
    while (-not (Test-Path $stop)) {
      $p = 0; $left = 0; $done = 0; $dp = Join-Path $x4 "_retratos"
      foreach ($d in @(Get-ChildItem $x4 -Directory -Filter "_fondos_*" -ErrorAction SilentlyContinue | Where-Object { $_.Name -notlike "*_x4" })) {
        $left += Count $d.FullName; $done += [Math]::Max((Count "$($d.FullName)_x4\_ia"), (Count "$($d.FullName)_x4"))
      }
      $inP = Count $dp
      if ($left) {
        $totB = [Math]::Max($totB, $left); $n = [Math]::Max(0, $totB - $left + $done)
        $p = $share + (0.94 - $share) * $n / $totB; $text = "$($msgs[1]): $n / $totB"
      } elseif ($inP) {
        $totP = [Math]::Max($totP, $inP); $n = [Math]::Max((Count "${dp}_x4\_ia"), (Count "${dp}_x4"))
        $p = 0.03 + ($share - 0.03) * $n / $totP; $text = "$($msgs[0]): $n / $totP"
      } elseif ($totB -or ($totP -and -not $withBg)) { $p = 0.95; $text = $msgs[2] }
      $max = [Math]::Max($max, $p)
      if ($text) { try { [IO.File]::WriteAllLines("$status.tmp", [string[]]@("progress=$($max.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture))", "text=$text"), $utf8); Move-Item -Force "$status.tmp" $status } catch {} }
      Start-Sleep -Seconds 2
    }
  }
  try { & (Join-Path $PSScriptRoot "textures\repair.ps1") -originals $originals -work $x4 -pack $pack }
  finally { Set-Content $stop ""; Wait-Job $mon -Timeout 10 | Out-Null; Remove-Job -Force $mon; Remove-Item -Force $stop -ErrorAction SilentlyContinue }
  $info = Join-Path $pack "pack_info.txt"
  $full = $withBg -or ((Test-Path $info) -and (Select-String -Path $info -Pattern '^mode=full' -Quiet))
  @("mode=$(if ($full) { 'full' } else { 'quick' })", "count=$(@(Get-ChildItem $pack -Filter *.png -File).Count)", "date=$(Get-Date -Format 'yyyy-MM-dd HH:mm')") | Set-Content -Encoding ASCII $info
  $what = if ($withBg) { T "Portraits and backgrounds repaired." "Caras y fondos reparados." } else { T "Portraits repaired." "Caras reparadas." }
  Set-Status 1 $what "ok"
}

function Step-Textures {
  $game = Get-GameDir
  $tw = Join-Path $PSScriptRoot "work\textures"
  $entries = Join-Path $tw "dirimage"; $originals = Join-Path $tw "originals"; $x4 = Join-Path $tw "x4"
  $pack = Join-Path $root "textures_hd"
  if ($Mode -eq "repair") { Repair-Textures $game $entries $originals $x4 $pack; return }
  Set-Status 0.01 (T "Reading DIRIMAGE.DAT from your disc..." "Leyendo DIRIMAGE.DAT de tu disco...")
  & (Join-Path $PSScriptRoot "textures\split_dirimage.ps1") -gameDir $game -outputDir $entries
  if (-not (Test-Path (Join-Path $originals "indice.csv"))) {
    Set-Status 0.04 (T "Extracting the textures..." "Extrayendo las texturas...")
    & (Join-Path $PSScriptRoot "textures\extract_textures.ps1") -dir $entries -out $originals
  }
  # 27-12: quick over a full pack also renews the dialogue backgrounds (v1.02 upscales them whole), and the pack stays "full".
  $info = Join-Path $pack "pack_info.txt"
  $hadFull = ((Test-Path $info) -and (Select-String -Path $info -Pattern '^mode=full' -Quiet)) -or
             ((Test-Path $x4) -and [bool](Get-ChildItem $x4 -Filter "eBG*.png" -File | Select-Object -First 1))
  $groups = if ($Mode -ne "quick") { @("soft", "layers", "portraits", "rest", "detail") } elseif ($hadFull) { @("soft", "layers", "portraits", "backgrounds") } else { @("soft", "layers", "portraits") }
  $packMode = if ($hadFull) { "full" } else { $Mode }
  # Expected number of x4 PNGs, for the progress bar (same groups as build_pack.ps1).
  $all = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';' | Sort-Object clave -Unique
  $total = @($all.png | Sort-Object -Unique).Count
  if ($Mode -eq "quick") {
    $multi = @{}; $all | Group-Object hash_datos | Where-Object { @($_.Group.png | Sort-Object -Unique).Count -gt 1 } | ForEach-Object { $multi[$_.Name] = $true }
    $total = @($all | Where-Object { $_.psm -eq "1b" -or $_.psm -eq "24" -or $_.nombre -match 'kage|shadow|light|lite|_sd(\d|$)|_SD|^(fPC|fNPC|fMon|fEXTRA|sPC|sNPC|sMON|face_image)' -or $multi.ContainsKey($_.hash_datos) } | ForEach-Object png | Sort-Object -Unique).Count
  }
  # Progress: a background job counts the x4 PNGs made since this step started (older ones do not count: when repeating the
  # step they are all there from the beginning) and the ones the AI is writing.
  $stop = "$status.stop"; Remove-Item -Force $stop -ErrorAction SilentlyContinue
  $msgs = @((T "Upscaling textures" "Reescalando texturas"), (T "Preparing the next textures" "Preparando las siguientes texturas"), (T "Final touches (a few minutes)" "Últimos retoques (unos minutos)"), (T "Final touches: backgrounds and grass" "Últimos retoques: fondos y hierba"))
  $mon = Start-Job -ArgumentList $x4, $total, $status, $stop, $msgs, ([DateTime]::UtcNow) -ScriptBlock {
    param($x4, $total, $status, $stop, $msgs, $start)
    $utf8 = New-Object Text.UTF8Encoding $false
    $max = 0.06; $prev = -1
    while (-not (Test-Path $stop)) {
      $done = New-Object 'System.Collections.Generic.HashSet[string]'
      foreach ($f in @(Get-ChildItem $x4 -Filter *.png -File -ErrorAction SilentlyContinue)) { if ($f.LastWriteTimeUtc -ge $start) { [void]$done.Add($f.Name) } }
      $ai = @(Get-ChildItem (Join-Path $x4 "_ia") -Filter *.png -File -ErrorAction SilentlyContinue)
      foreach ($f in $ai) { [void]$done.Add($f.Name) }
      $n = [Math]::Min($done.Count, $total)
      $p = 0.06 + 0.76 * $n / [double][Math]::Max(1, $total)
      $text = "$($msgs[0]): $n / $total"
      if ($n -ge $total) { $p = 0.84; $text = $msgs[2] }
      elseif ($ai.Count -eq 0) {
        $k = @(Get-ChildItem (Join-Path $x4 "_prep") -Filter *.png -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -notlike "alfa_*" }).Count
        if ($k -gt 0 -and $n -eq $prev) { $text += " - $($msgs[1]): $k" }
      }
      $det = Get-Item "$($x4)_detail" -ErrorAction SilentlyContinue
      if ($det -and $det.LastWriteTimeUtc -ge $start) { $p = 0.87; $text = $msgs[2] }
      if (Test-Path (Join-Path $x4 "_fondos_*")) { $p = 0.92; $text = $msgs[3] }
      $max = [Math]::Max($max, $p); $prev = $n
      try { [IO.File]::WriteAllLines("$status.tmp", [string[]]@("progress=$($max.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture))", "text=$text"), $utf8); Move-Item -Force "$status.tmp" $status } catch {}
      Start-Sleep -Seconds 3
    }
  }
  try {
    & (Join-Path $PSScriptRoot "textures\build_pack.ps1") -originals $originals -work $x4 -pack $pack -groups $groups
  } finally {
    Set-Content $stop ""; Wait-Job $mon -Timeout 10 | Out-Null; Remove-Job -Force $mon; Remove-Item -Force $stop -ErrorAction SilentlyContinue
  }
  $count = @(Get-ChildItem $pack -Filter *.png -File).Count
  @("mode=$packMode", "count=$count", "date=$(Get-Date -Format 'yyyy-MM-dd HH:mm')") | Set-Content -Encoding ASCII (Join-Path $pack "pack_info.txt")
  Set-Status 1 (T "HD textures ready: $count files in textures_hd." "Texturas HD listas: $count ficheros en textures_hd.") "ok"
}

function Step-Videos {
  $game = Get-GameDir
  $orig = Join-Path $PSScriptRoot "work\videos\originals"
  Set-Status 0.01 (T "Extracting the videos from SFBGM.AFS..." "Extrayendo los vídeos de SFBGM.AFS...")
  & (Join-Path $PSScriptRoot "videos\extract_videos.ps1") -gameDir $game -outputDir $orig
  $label = T "Upscaling videos" "Reescalando vídeos"
  $report = { param($f, $t) Set-Status (0.03 + 0.97 * $f) "${label}: $t" }   # runs in this scope (Set-Status, $label)
  & (Join-Path $PSScriptRoot "videos\upscale_videos.ps1") -inputDir $orig -outputDir (Join-Path $root "videos_hd") -bin $bin -onProgress $report
  $n = @(Get-ChildItem (Join-Path $root "videos_hd") -Filter "video_*.mp4" -File).Count
  Set-Status 1 (T "HD videos ready: $n of 26." "Vídeos HD listos: $n de 26.") "ok"
}

function Step-Subtitles {
  $n = 0
  foreach ($l in "en", "es") {
    $src = Join-Path $PSScriptRoot "subtitles\$l"
    if (-not (Test-Path $src)) { continue }
    $dst = Join-Path $root "videos_hd\subtitles\$l"
    New-Item -ItemType Directory -Force $dst | Out-Null
    Get-ChildItem $src -Filter *.srt | ForEach-Object { Copy-Item -Force $_.FullName $dst; $n++ }
  }
  if ($n -eq 0) { throw (T "No subtitle files found in tools\subtitles." "No hay ficheros de subtítulos en tools\subtitles.") }
  Set-Status 1 (T "Subtitles installed: $n files." "Subtítulos instalados: $n ficheros.") "ok"
}

function Step-Voices {
  if (-not $Source) { throw (T "Choose your copy of the Japanese version (ISO image or folder)." "Elige tu copia de la versión japonesa (imagen ISO o carpeta).") }
  $game = Get-GameDir
  $report = { param($f, $t) Set-Status $f $t }
  $msg = & (Join-Path $PSScriptRoot "voices\extract_voices.ps1") -source $Source -gameDir $game -outputDir (Join-Path $root "voices_jp") -language $Language -onProgress $report
  Set-Status 1 ($msg | Select-Object -Last 1) "ok"
}

try {
  switch ($Step) {
    "tools" { Step-Tools }
    "textures" { Step-Textures }
    "videos" { Step-Videos }
    "subtitles" { Step-Subtitles }
    "voices" { Step-Voices }
  }
  Write-Host ""
  if ($Launcher) { Write-Host (T "Done." "Hecho.") }
  else {
    Write-Host (T "Done. This window closes in a few seconds." "Hecho. Esta ventana se cierra en unos segundos.") -ForegroundColor Green
    Start-Sleep -Seconds 4
  }
  exit 0
} catch {
  $e = $_.Exception.Message
  try { Set-Status 0 $e "error" -quiet } catch {}
  Write-Host ""
  Write-Host ((T "ERROR: " "ERROR: ") + $e) -ForegroundColor Red
  Write-Host ($_.ScriptStackTrace) -ForegroundColor DarkGray
  if (-not $Launcher) {
    Write-Host ""
    Read-Host (T "Press Enter to close this window" "Pulsa Intro para cerrar esta ventana")
  }
  exit 1
}
