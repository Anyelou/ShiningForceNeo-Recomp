param([Parameter(Mandatory)][string]$iso,        # ISO of Shining Force Neo (USA), SLUS-21206
      [string]$buildDir = "",                       # build folder (default <repository>\out\build)
      [string]$outputDir = "",                      # ready-to-play folder (default <repository>\play)
      [string[]]$cmakeExtra = @(),                  # extra cmake options when configuring (e.g. -DSFN_FFMPEG_ZIP=...)
      [switch]$generateOnly)                        # generate the game code without building the executable
# Shining Force Neo PC: generates the game code from YOUR copy of the game and builds the executable.
# This repository contains nothing from the game. Steps:
#   1. Reads SLUS_212.06 (the PS2 executable) from the ISO and checks that it is the USA version (SLUS-21206).
#   2. Builds the tools: ps2_recomp (PS2Recomp) and vu1gen.
#   3. ps2_recomp translates the ELF to C++ (plan_b\data\recomp.toml + functions.csv) -> ps2xRuntime\src\runner.
#   4. Applies the port's own tweaks to the generated code (plan_b\data\runner_tweaks.sfnpatch: 16:9).
#   5. Rebuilds the VU1 microprograms from the ELF (plan_b\data\vu1.sfnpatch) and translates them with vu1gen.
#   6. Builds ps2EntryRunner and assembles the game folder: ShiningForceNeo.exe + DLLs + the port's data + tools\.
# Requirements: Windows 10/11 x64, Visual Studio 2022 with "Desktop development with C++" and the "C++ Clang tools
# for Windows" component, CMake 3.21+ and Git in the PATH. The first configuration downloads the third-party
# libraries (raylib, imgui, FFmpeg...). Time: ~20-40 min the first time.
# Own code, GPL-3.0.
$ErrorActionPreference = 'Continue'   # cmake writes warnings to stderr; $LASTEXITCODE is checked instead
function Fail($m) { Write-Host "ERROR: $m" -ForegroundColor Red; exit 1 }
function Step($m) { Write-Host "`n== $m" -ForegroundColor Cyan }

$repo = (Resolve-Path "$PSScriptRoot\..").Path
$data = "$PSScriptRoot\data"
if (-not $buildDir) { $buildDir = "$repo\out\build" }
if (-not $outputDir) { $outputDir = "$repo\play" }
$work = "$repo\out\plan_b"
$rt = "$repo\ps2xRuntime"
if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) { Fail "cmake is not in the PATH" }
if (-not (Test-Path $iso)) { Fail "the ISO does not exist: $iso" }
if (-not ("SfnRecipe" -as [type])) { Add-Type -Path "$PSScriptRoot\SfnRecipe.cs" }
New-Item -ItemType Directory -Force $work | Out-Null
$t0 = Get-Date

Step "1/6 Reading the game executable from the ISO"
try {
  $cnf = [Text.Encoding]::ASCII.GetString([SfnRecipe]::ReadFromIso($iso, "SYSTEM.CNF"))
  $elf = [SfnRecipe]::ReadFromIso($iso, "SLUS_212.06")
} catch { Fail "could not read the ISO: $($_.Exception.Message)" }
if ($cnf -notmatch 'SLUS_212\.06') { Fail "the ISO is not Shining Force Neo (USA), SLUS-21206" }
if ([SfnRecipe]::Fnv($elf) -ne [uint64]::Parse("ac46165fa6da38bd", 'HexNumber')) { Fail "SLUS_212.06 is not the expected one (another version of the game or a damaged ISO)" }
[IO.File]::WriteAllBytes("$work\SLUS_212.06", $elf)
"ELF OK ($($elf.Length) bytes)"

Step "2/6 Configuring and building the tools"
if (-not (Test-Path "$buildDir\CMakeCache.txt")) {
  & cmake -S $repo -B $buildDir -G "Visual Studio 17 2022" -A x64 `
    "-DCMAKE_CXX_FLAGS_RELWITHDEBINFO=/O2 /Ob2 /DNDEBUG /arch:AVX2 -Wno-unused-command-line-argument" `
    -DSFN_DIAGNOSTICS=OFF -DPS2X_ENABLE_RUNTIME_LOGS=OFF -DPS2X_ENABLE_IOP_RPC_TRACE=OFF -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF `
    -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_ANALYZER=OFF @cmakeExtra
  if ($LASTEXITCODE -ne 0) { Fail "cmake (configure) failed" }
}
& cmake --build $buildDir --config RelWithDebInfo --target ps2_recomp vu1gen -- /p:PlatformToolset=ClangCL /p:UseMultiToolTask=true /v:m
if ($LASTEXITCODE -ne 0) { Fail "could not build ps2_recomp and vu1gen" }
$recomp = Get-ChildItem $buildDir -Recurse -Filter ps2_recomp.exe | Select-Object -First 1
$vu1gen = Get-ChildItem $buildDir -Recurse -Filter vu1gen.exe | Select-Object -First 1
if (-not $recomp -or -not $vu1gen) { Fail "ps2_recomp.exe or vu1gen.exe not found in $buildDir" }

Step "3/6 Translating the game executable to C++ (ps2_recomp)"
$gen = "$work\generated"
if (Test-Path $gen) { Remove-Item -Recurse -Force $gen }
New-Item -ItemType Directory $gen | Out-Null
$toml = [IO.File]::ReadAllText("$data\recomp.toml")
$toml = $toml.Replace("{ELF}", ("$work\SLUS_212.06" -replace '\\', '/')).Replace("{OUTPUT}", ($gen -replace '\\', '/')).Replace("{CSV}", ("$data\functions.csv" -replace '\\', '/'))
[IO.File]::WriteAllText("$work\recomp.toml", $toml)
Push-Location $work
& $recomp.FullName "$work\recomp.toml" *> "$work\recomp.log"
$rc = $LASTEXITCODE
Pop-Location
if ($rc -ne 0 -or -not (Test-Path "$gen\register_functions.cpp")) { Fail "ps2_recomp failed (see $work\recomp.log)" }
# Replaces the generated code of a previous run (the runner's own files stay).
$own = "sfn_overrides.cpp", "sfn_movie.cpp", "main.cpp"
Get-ChildItem "$rt\src\runner" -Filter *.cpp | Where-Object { $own -notcontains $_.Name } | Remove-Item -Force
Get-ChildItem $gen -Filter *.cpp | Move-Item -Destination "$rt\src\runner" -Force
Copy-Item "$gen\ps2_recompiled_functions.h", "$gen\ps2_recompiled_stubs.h" "$rt\include" -Force
Copy-Item "$data\sfn_missing.cpp" "$rt\src\runner" -Force
"{0} files generated" -f (Get-ChildItem "$rt\src\runner" -Filter *.cpp).Count

Step "4/6 Applying the port's tweaks to the generated code"
try { [SfnRecipe]::ApplyTweaks("$data\runner_tweaks.sfnpatch", "$rt\src\runner") } catch { Fail $_.Exception.Message }

Step "5/6 VU1 microprograms (vu1gen)"
try { $imgs = [SfnRecipe]::ApplyVu1("$data\vu1.sfnpatch", $elf, "$work\vu1") } catch { Fail $_.Exception.Message }
foreach ($d in "rec", "rec2") { if (Test-Path "$rt\src\lib\vu\$d") { Remove-Item -Recurse -Force "$rt\src\lib\vu\$d" }; New-Item -ItemType Directory "$rt\src\lib\vu\$d" | Out-Null }
& $vu1gen.FullName "$rt\src\lib\vu\rec" @imgs > "$work\vu1gen.log"
if ($LASTEXITCODE -ne 0) { Fail "vu1gen failed (see $work\vu1gen.log)" }
"{0} microprograms translated" -f $imgs.Count
if ($generateOnly) { "Code generated in {0:N1} min. ps2EntryRunner still has to be built." -f ((Get-Date) - $t0).TotalMinutes; exit 0 }

Step "6/6 Building the game (ps2EntryRunner; slow the first time)"
& cmake $buildDir | Out-Null   # picks up the generated files
& cmake --build $buildDir --config RelWithDebInfo --target ps2EntryRunner -- /p:PlatformToolset=ClangCL /p:UseMultiToolTask=true /v:m
if ($LASTEXITCODE -ne 0) { Fail "building ps2EntryRunner failed" }
$exe = Get-ChildItem $buildDir -Recurse -Filter ps2EntryRunner.exe | Sort-Object LastWriteTime -Descending | Select-Object -First 1
New-Item -ItemType Directory -Force $outputDir | Out-Null
# ShiningForceNeo.exe (this name turns on the player mode), marked as a windowed application (no console).
$b = [IO.File]::ReadAllBytes($exe.FullName)
$pe = [BitConverter]::ToInt32($b, 0x3C)
if ([BitConverter]::ToUInt32($b, $pe) -ne 0x4550) { Fail "PE header not found" }
$b[$pe + 24 + 68] = 2
[IO.File]::WriteAllBytes("$outputDir\ShiningForceNeo.exe", $b)
Copy-Item "$($exe.DirectoryName)\*.dll" $outputDir -Force
Copy-Item "$repo\data\hd_font.bin", "$repo\data\translation_es.sfnpatch" $outputDir -Force
# Tools for the launcher's UPGRADE VERSION screen (HD textures, HD videos, subtitles).
if (Test-Path "$repo\tools") { Copy-Item -Recurse -Force "$repo\tools" $outputDir }
Write-Host ("`nReady in {0:N1} min. Open {1}\ShiningForceNeo.exe and choose your ISO in the launcher." -f ((Get-Date) - $t0).TotalMinutes, $outputDir) -ForegroundColor Green
