param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),
  [string]$model = "upscayl:remacri-4x",
  [string]$fileList = "",          # p. ej. "0000.bin,0069.bin" (vacio = todos)
  [string]$report = ""             # CSV con el salto de las uniones de cada retrato (prueba)
)
# Retratos de los dialogos (codigo propio, 27-12). Cada cara va en 6 o 7 texturas de 64x64; reescaladas una a una, las
# lineas del dibujo no casaban en las uniones. Aqui se monta la cara, se reescala entera y se vuelve a cortar en las
# mismas piezas. Va despues del reescalado normal: lo que no es cara (relleno) y los retratos que no encajan con el
# reparto se quedan con lo que habia.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
if (-not ("Mosaico" -as [type])) { Add-Type -TypeDefinition (Get-Content (Join-Path $PSScriptRoot "mosaic_cs.txt") -Raw) -ReferencedAssemblies System.Drawing }
if (-not ("Retrato" -as [type])) { Add-Type -TypeDefinition (Get-Content (Join-Path $PSScriptRoot "portraits_cs.txt") -Raw) }
function Read-Tiles($dir, $pngs) { return , ([Mosaico]::LeerVarias([string[]]@($pngs | ForEach-Object { Join-Path $dir $_ }))) }
$indice = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';' | Where-Object { $_.nombre -match '^(fPC|fNPC|fMon|fEXTRA|sPC|sNPC|sMON)' -and $_.ancho -eq 64 -and $_.alto -eq 64 }
if ($fileList) { $l = $fileList.Split(','); $indice = $indice | Where-Object { $l -contains $_.archivo } }
$prep = Join-Path $work "_retratos"; $sal = Join-Path $work "_retratos_x4"
Remove-Item -Recurse -Force $prep, $sal -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force $prep | Out-Null
$caras = @(); $vistas = @{}; $fuera = @()
foreach ($g in ($indice | Group-Object archivo)) {
  $pngs = @($g.Group | Sort-Object nombre -Unique | ForEach-Object png); $clave = $pngs -join ' '
  if ($vistas.ContainsKey($clave)) { continue }; $vistas[$clave] = $true
  if (@($pngs | Where-Object { -not (Test-Path (Join-Path $work $_)) }).Count) { continue }
  if ($pngs.Count -ne 6 -and $pngs.Count -ne 7) { $fuera += $g.Name; continue }
  $o = Read-Tiles $originals $pngs
  $ancho = [Retrato]::Ancho($o[5], $pngs.Count, $g.Count); $q = $null
  if ($ancho -gt 0 -and $ancho -le 32) { $q = [Retrato]::Reparto($ancho, $pngs.Count, $g.Count) }
  if ($null -eq $q) { $fuera += $g.Name; continue }
  $c = [Retrato]::Montar($o, $q, $ancho, 1); $s0 = [Retrato]::Salto($c, $ancho, 1)
  if ($s0 -gt 2) { $fuera += $g.Name; continue }
  [Mosaico]::Guardar((Join-Path $prep ($g.Name -replace '\.bin$', '.png')), $c, 128 + $ancho, 160)
  $caras += [pscustomobject]@{ archivo = $g.Name; nombre = $g.Group[0].nombre; pngs = $pngs; ancho = $ancho; reparto = $q; original = $s0 }
}
if ($caras.Count) {
  & (Join-Path $PSScriptRoot "upscale.ps1") -inputDir $prep -outputDir $sal -model $model
  # Una pieza puede estar en varias caras (la misma con otra boca): vale la primera.
  $puestas = @{}; $medidas = @()
  foreach ($c in $caras) {
    $w = 0; $h = 0; $img = [Mosaico]::Leer((Join-Path $sal ($c.archivo -replace '\.bin$', '.png')), [ref]$w, [ref]$h)
    $b = Read-Tiles $work $c.pngs; if ($report) { $antes = [Retrato]::Salto([Retrato]::Montar($b, $c.reparto, $c.ancho, 4), $c.ancho, 4) }
    [Retrato]::Cortar($img, $b, $c.reparto, $c.ancho, 4)
    $fs = @(); $ps = @()
    for ($k = 0; $k -lt $c.pngs.Count; $k++) { if ($puestas.ContainsKey($c.pngs[$k])) { continue }; $puestas[$c.pngs[$k]] = $true; $fs += (Join-Path $work $c.pngs[$k]); $ps += , $b[$k] }
    if ($fs.Count) { [Mosaico]::GuardarVarias([string[]]$fs, [int[][]]$ps, 256, 256) }
    if ($report) { $b = Read-Tiles $work $c.pngs; $medidas += [pscustomobject]@{ archivo = $c.archivo; nombre = $c.nombre; ancho = $c.ancho; original = [math]::Round($c.original, 2); antes = [math]::Round($antes, 2); ahora = [math]::Round([Retrato]::Salto([Retrato]::Montar($b, $c.reparto, $c.ancho, 4), $c.ancho, 4), 2) } }
  }
  if ($report) { $medidas | Export-Csv $report -NoTypeInformation -Delimiter ';' }
}
Remove-Item -Recurse -Force $prep, $sal -ErrorAction SilentlyContinue
"retratos: $($caras.Count) caras enteras, $($puestas.Count) piezas; sin tocar: $($fuera.Count) $($fuera -join ' ')"
