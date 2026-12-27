param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),
  [string]$model = "realesrgan-x4plus-anime",
  [string]$detailModel = "upscayl:ultramix-balanced-4x",
  [string]$fileList = "",          # p. ej. "0323.bin,0324.bin" (vacio = todos)
  [int]$margin = 16,
  [string]$report = "",            # CSV con el salto de las uniones de cada fondo (prueba)
  [string]$preview = ""            # carpeta: guarda cada fondo montado, antes y despues (prueba)
)
# Fondos de las conversaciones (eBG*/sBG*, codigo propio). Cada fondo es un dibujo de 512x160 partido en 20 texturas de
# 64x64 (dos filas de 8 y una de medias baldosas, dos por textura). 21-11: se reescalaba cada baldosa con el borde de sus
# vecinas alrededor; las lineas aun no casaban, y las medias baldosas no tenian vecinas. 27-12: como los retratos, se
# monta el fondo entero, se reescala de una vez y se vuelve a cortar. Todo el fondo va con un solo modelo (el de detalle
# si la mayoria de sus baldosas lo usaban).
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
if (-not ("Mosaico" -as [type])) { Add-Type -TypeDefinition (Get-Content (Join-Path $PSScriptRoot "mosaic_cs.txt") -Raw) -ReferencedAssemblies System.Drawing }
function Read-Tiles($dir, $pngs) { return , ([Mosaico]::LeerVarias([string[]]@($pngs | ForEach-Object { Join-Path $dir $_ }))) }
$fondos = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';' | Where-Object { $_.nombre -match '^[es]BG\d' }
if ($fileList) { $l = $fileList.Split(','); $fondos = $fondos | Where-Object { $l -contains $_.archivo } }
$conDetalle = @{}; $fd = Join-Path $work "_with_detail_model.txt"; if (Test-Path $fd) { Get-Content $fd | ForEach-Object { $conDetalle[$_] = $true } }
$prep = @{ $model = (Join-Path $work "_fondos_$($model -replace '\W','_')"); $detailModel = (Join-Path $work "_fondos_$($detailModel -replace '\W','_')") }
foreach ($d in $prep.Values) { Remove-Item -Recurse -Force $d, "$d`_x4" -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force $d | Out-Null }
$lista = @(); $vistos = @{}; $fuera = @()
foreach ($g in ($fondos | Group-Object { $_.archivo + ' ' + ($_.nombre -replace '\d\d$', '') })) {
  $pngs = @($g.Group | Sort-Object nombre -Unique | ForEach-Object png); $clave = $pngs -join ' '
  if ($vistos.ContainsKey($clave)) { continue }; $vistos[$clave] = $true
  if ($pngs.Count -ne 20 -or @($pngs | Sort-Object -Unique).Count -lt 2) { $fuera += $g.Name; continue }
  $o = Read-Tiles $originals $pngs
  if (@($o | Where-Object { $_.Length -ne 4096 }).Count) { $fuera += $g.Name; continue }
  $nDet = @($pngs | Where-Object { $conDetalle.ContainsKey($_) }).Count
  $mod = if ($nDet * 2 -gt 20) { $detailModel } else { $model }
  $f = ($g.Name -replace '\W', '_') + ".png"
  [Mosaico]::Guardar((Join-Path $prep[$mod] $f), [Mosaico]::Fondo($o, 1, $margin), 512 + 2 * $margin, 160 + 2 * $margin)
  $lista += [pscustomobject]@{ nombre = $g.Name; fichero = $f; pngs = $pngs; modelo = $mod; original = [Mosaico]::SaltoFondo([Mosaico]::Fondo($o, 1, 0), 1) }
}
if ($preview) { New-Item -ItemType Directory -Force $preview | Out-Null }
$puestas = @{}; $medidas = @()
foreach ($mod in $prep.Keys) {
  $d = $prep[$mod]; $de = @($lista | Where-Object { $_.modelo -eq $mod })
  if ($de.Count) {
    & (Join-Path $PSScriptRoot "upscale.ps1") -inputDir $d -outputDir "$d`_x4" -model $mod -margin 0
    foreach ($x in $de) {
      $w = 0; $h = 0; $img = [Mosaico]::Leer((Join-Path "$d`_x4" $x.fichero), [ref]$w, [ref]$h)
      $antes = 0; if ($report -or $preview) { $m0 = [Mosaico]::Fondo((Read-Tiles $work $x.pngs), 4, 0); $antes = [Mosaico]::SaltoFondo($m0, 4); if ($preview) { [Mosaico]::Guardar((Join-Path $preview ("antes_" + $x.fichero)), $m0, 2048, 640) } }
      $b = [Mosaico]::CortarFondo($img, 4, $margin * 4)
      # Una baldosa puede estar en varios fondos (o repetida en uno): vale la primera.
      $fs = @(); $ps = @()
      for ($k = 0; $k -lt 20; $k++) { if ($puestas.ContainsKey($x.pngs[$k])) { continue }; $puestas[$x.pngs[$k]] = $true; $fs += (Join-Path $work $x.pngs[$k]); $ps += , $b[$k] }
      if ($fs.Count) { [Mosaico]::GuardarVarias([string[]]$fs, [int[][]]$ps, 256, 256) }
      if ($report -or $preview) { $m1 = [Mosaico]::Fondo((Read-Tiles $work $x.pngs), 4, 0); if ($preview) { [Mosaico]::Guardar((Join-Path $preview ("ahora_" + $x.fichero)), $m1, 2048, 640) }
        $medidas += [pscustomobject]@{ nombre = $x.nombre; modelo = $mod; original = [math]::Round($x.original, 2); antes = [math]::Round($antes, 2); ahora = [math]::Round([Mosaico]::SaltoFondo($m1, 4), 2) } }
    }
    "  $mod : $($de.Count) fondos"
  }
  Remove-Item -Recurse -Force $d, "$d`_x4" -ErrorAction SilentlyContinue
}
if ($report) { $medidas | Export-Csv $report -NoTypeInformation -Delimiter ';' }
"fondos: $($lista.Count) enteros, $($puestas.Count) baldosas; sin tocar: $($fuera.Count) $($fuera -join ', ')"
