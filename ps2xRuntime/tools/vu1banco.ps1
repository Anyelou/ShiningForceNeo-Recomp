param([string]$salida = "$env:TEMP\vu1banco", [int]$hilos = 14)
# SFN: compila el banco de pruebas del VU1 (tools/vu1banco.cpp) con clang-cl, las mismas opciones que el runtime, sin CMake.
# Incremental por fecha. Uso:
#   powershell -ExecutionPolicy Bypass -File tools\vu1banco.ps1
#   & "$env:TEMP\vu1banco\vu1banco.exe" sfn_vu1captura.bin 3 ambos
# (la captura se graba en el juego con sfn_vu1captura.txt "desde cada max"; ver ps2_vu1_rec.cpp)
$rt = Split-Path -Parent $PSScriptRoot
$vs = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
$cl = "$vs\VC\Tools\Llvm\x64\bin\clang-cl.exe"
New-Item -ItemType Directory -Force $salida | Out-Null
# Entorno de MSVC (INCLUDE/LIB) una sola vez
$envf = "$salida\vcenv.txt"
if (-not (Test-Path $envf)) {
  Set-Content -Path "$salida\env.bat" -Encoding ascii -Value "@call `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul`r`n@set"
  cmd /c "$salida\env.bat" | Out-File -Encoding utf8 $envf
}
foreach ($l in Get-Content $envf) { if ($l -match '^(INCLUDE|LIB|LIBPATH|PATH)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] } }
$obj = "$salida\obj"; New-Item -ItemType Directory -Force $obj | Out-Null
$base = @("/nologo", "/c", "/O2", "/Ob2", "/arch:AVX2", "/std:c++20", "/EHsc", "/fp:precise", "/DNDEBUG", "/MD", "/clang:-fstrict-aliasing",
          "-Wno-everything", "/I`"$rt\include`"", "/I`"$rt\src\lib\vu`"", "/DVU1REC_BANCO", "/Z7")
$vu = "$rt\src\lib\vu"
$fuentes = @("$vu\ps2_vu1_rec.cpp", "$rt\tools\vu1banco.cpp") + (Get-ChildItem "$vu\rec\*.cpp").FullName + (Get-ChildItem "$vu\rec2\*.cpp").FullName
# Dependencias: los ficheros de rec solo incluyen ps2_vu1_rec.h (y ps2_vu1_detail.h); el resto, todas las cabeceras.
$cabTodo = (Get-ChildItem "$vu\*.h" | Measure-Object -Property LastWriteTime -Maximum).Maximum
$cabViejo = (Get-Item "$vu\ps2_vu1_rec.h", "$vu\ps2_vu1_detail.h" | Measure-Object -Property LastWriteTime -Maximum).Maximum
$procs = @(); $objs = @(); $fallos = 0
foreach ($f in $fuentes) {
  $o = "$obj\" + [IO.Path]::GetFileNameWithoutExtension($f) + ".obj"; $objs += $o
  $src = Get-Item $f
  $cab = $cabTodo
  if ($src.DirectoryName -eq "$vu\rec") { $cab = $cabViejo }
  if ((Test-Path $o) -and (Get-Item $o).LastWriteTime -gt $src.LastWriteTime -and (Get-Item $o).LastWriteTime -gt $cab) { continue }
  while (($procs | Where-Object { -not $_.HasExited }).Count -ge $hilos) { Start-Sleep -Milliseconds 200 }
  $procs += Start-Process -FilePath $cl -ArgumentList ($base + @("`"$f`"", "/Fo`"$o`"")) -NoNewWindow -PassThru -RedirectStandardError "$obj\$($src.BaseName).err"
  $null = $procs[-1].Handle
}
foreach ($p in $procs) { $p.WaitForExit(); if ($p.ExitCode -ne 0) { $fallos++ } }
if ($fallos) { "FALLOS: $fallos"; Get-ChildItem "$obj\*.err" | Where-Object Length -gt 0 | ForEach-Object { "== $($_.Name)"; Get-Content $_ -TotalCount 30 }; exit 1 }
& $cl /nologo /Fe"$salida\vu1banco.exe" $objs /link /STACK:16777216 /DEBUG 2>&1 | Select-Object -First 20
"compilado ({0} objetos nuevos): $salida\vu1banco.exe" -f $procs.Count
