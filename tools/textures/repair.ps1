param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),
  [string]$pack = (Join-Path $PSScriptRoot "..\..\textures_hd"),
  [string]$model = "realesrgan-x4plus-anime",          # los mismos modelos que build_pack.ps1
  [string]$portraitModel = "upscayl:remacri-4x",
  [string]$detailModel = "upscayl:ultramix-balanced-4x"
)
# Repara un paquete ya hecho (codigo propio, 27-12): rehace solo las caras y los fondos de los dialogos, que antes se
# reescalaban pieza a pieza y tenian cortes en las uniones. El resto de $pack no se toca. Los fondos solo se rehacen si
# el paquete los tiene (paquete completo). Nada se copia a $pack hasta el final: cancelar deja el paquete como estaba.
$ErrorActionPreference = "Stop"
$t0 = Get-Date
$indice = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';' | Sort-Object clave -Unique
$enPaquete = @{}; Get-ChildItem $pack -Filter *.png -File | ForEach-Object { $enPaquete[$_.BaseName] = $true }
$caras = @($indice | Where-Object { $enPaquete.ContainsKey($_.clave) -and $_.nombre -match '^(fPC|fNPC|fMon|fEXTRA|sPC|sNPC|sMON)' -and $_.ancho -eq 64 -and $_.alto -eq 64 })
$fondos = @($indice | Where-Object { $enPaquete.ContainsKey($_.clave) -and $_.nombre -match '^[es]BG\d' })
New-Item -ItemType Directory -Force $work | Out-Null
# Las caras parten de lo que hay en el paquete (lo que no es dibujo se queda igual), por si $work esta borrado o a medias.
foreach ($e in $caras) { Copy-Item (Join-Path $pack ($e.clave + ".png")) (Join-Path $work $e.png) -Force }
$antes = @{}; foreach ($e in ($caras + $fondos)) { $f = Join-Path $work $e.png; if (Test-Path $f) { $antes[$e.png] = (Get-Item $f).LastWriteTimeUtc } }
if ($caras.Count) { & (Join-Path $PSScriptRoot "portraits.ps1") -originals $originals -work $work -model $portraitModel }
if ($fondos.Count) { & (Join-Path $PSScriptRoot "backgrounds.ps1") -originals $originals -work $work -model $model -detailModel $detailModel }
$hechas = @(($caras + $fondos) | Where-Object { $f = Join-Path $work $_.png; (Test-Path $f) -and (-not $antes.ContainsKey($_.png) -or (Get-Item $f).LastWriteTimeUtc -ne $antes[$_.png]) })
if ($hechas.Count) {
  & (Join-Path $PSScriptRoot "trim_alpha.ps1") -originals $originals -work $work -only @($hechas.png | Sort-Object -Unique)
  foreach ($e in $hechas) { Copy-Item (Join-Path $work $e.png) (Join-Path $pack ($e.clave + ".png")) -Force }
}
"reparadas: $($hechas.Count) texturas (caras $($caras.Count), fondos $($fondos.Count)) en $([math]::Round(((Get-Date) - $t0).TotalMinutes, 1)) min"
