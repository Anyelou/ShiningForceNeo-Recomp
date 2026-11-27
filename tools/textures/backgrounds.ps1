param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),
  [string]$model = "realesrgan-x4plus-anime",
  [string]$detailModel = "upscayl:ultramix-balanced-4x",
  [string]$fileList = "",          # p. ej. "0323.bin,0324.bin" (vacio = todos)
  [int]$margin = 16,
  [string]$preview = ""              # carpeta: guarda cada fondo montado antes y despues (prueba)
)
# Fondos de las conversaciones (eBG*/sBG*, codigo propio, 21-11). Cada fondo son 20 baldosas de 64x64 que el juego
# coloca juntas (7 de ancho; las de abajo pueden ser dos medias baldosas). Reescaladas una a una, con su propio borde
# como margen, no casaban: se veian las costuras. Aqui a cada baldosa se le buscan sus vecinas (el borde que sigue sin
# salto) y se reescala con ellas alrededor; despues se recorta su parte. Todas las de un fondo van con el mismo modelo
# (el de detalle si la mayoria de sus baldosas lo usaban: mezclar modelos se ve a trozos).
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
if (-not ("Mosaico" -as [type])) { Add-Type -TypeDefinition (Get-Content (Join-Path $PSScriptRoot "mosaic_cs.txt") -Raw) -ReferencedAssemblies System.Drawing }
$indice = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';'
$fondos = $indice | Where-Object { $_.nombre -match '^[es]BG\d' }
if ($fileList) { $l = $fileList.Split(','); $fondos = $fondos | Where-Object { $l -contains $_.archivo } }
$conDetalle = @{}; $fd = Join-Path $work "_with_detail_model.txt"; if (Test-Path $fd) { Get-Content $fd | ForEach-Object { $conDetalle[$_] = $true } }
$groups = @($fondos | Group-Object { $_.archivo + ' ' + ($_.nombre -replace '\d\d$', '') })
$prep = @{ $model = (Join-Path $work "_fondos_$($model -replace '\W','_')"); $detailModel = (Join-Path $work "_fondos_$($detailModel -replace '\W','_')") }
foreach ($d in $prep.Values) { Remove-Item -Recurse -Force $d, "$d`_x4" -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force $d | Out-Null }
$hechas = @{}; $vecinas = 0; $lados = 0
foreach ($g in $groups) {
  $porNombre = [ordered]@{}; foreach ($x in ($g.Group | Sort-Object nombre)) { if (-not $porNombre.Contains($x.nombre)) { $porNombre[$x.nombre] = $x.png } }
  $pngs = @($porNombre.Values); $n = $pngs.Count
  $bal = @(); foreach ($p in $pngs) { $w = 0; $h = 0; $bal += , ([Mosaico]::Leer((Join-Path $originals $p), [ref]$w, [ref]$h)) }
  if ($n -lt 2 -or ($bal | Where-Object { $_.Length -ne 4096 })) { continue }
  # Vecina de la derecha y de abajo: la que mejor casa, si casa claramente mejor que la segunda y es mutuo.
  $R = New-Object 'double[,]' $n, $n; $D = New-Object 'double[,]' $n, $n
  for ($a = 0; $a -lt $n; $a++) { for ($b = 0; $b -lt $n; $b++) { if ($a -ne $b) { $R[$a, $b] = [Mosaico]::Borde($bal[$a], $bal[$b], 64, $true); $D[$a, $b] = [Mosaico]::Borde($bal[$a], $bal[$b], 64, $false) } } }
  function Mejor($M, $a, $fila) {
    $m1 = 1e9; $m2 = 1e9; $k = -1
    for ($b = 0; $b -lt $n; $b++) { if ($b -eq $a) { continue }; $s = if ($fila) { $M[$a, $b] } else { $M[$b, $a] }; if ($s -lt $m1) { $m2 = $m1; $m1 = $s; $k = $b } elseif ($s -lt $m2) { $m2 = $s } }
    if ($m1 -lt 1.6 -and $m1 -lt 0.75 * $m2) { return $k } else { return -1 }
  }
  $der = @(-1) * $n; $aba = @(-1) * $n; $izq = @(-1) * $n; $arr = @(-1) * $n
  for ($a = 0; $a -lt $n; $a++) {
    $b = Mejor $R $a $true; if ($b -ge 0 -and (Mejor $R $b $false) -eq $a) { $der[$a] = $b; $izq[$b] = $a }
    $b = Mejor $D $a $true; if ($b -ge 0 -and (Mejor $D $b $false) -eq $a) { $aba[$a] = $b; $arr[$b] = $a }
  }
  $nDet = @($pngs | Where-Object { $conDetalle.ContainsKey($_) }).Count
  $mod = if ($nDet * 2 -gt $n) { $detailModel } else { $model }
  for ($a = 0; $a -lt $n; $a++) {
    if ($hechas.ContainsKey($pngs[$a])) { continue }; $hechas[$pngs[$a]] = $mod
    function B($k) { if ($k -ge 0) { return , $bal[$k] } else { return $null } }
    $ul = if ($arr[$a] -ge 0) { $izq[$arr[$a]] } elseif ($izq[$a] -ge 0) { $arr[$izq[$a]] } else { -1 }
    $ur = if ($arr[$a] -ge 0) { $der[$arr[$a]] } elseif ($der[$a] -ge 0) { $arr[$der[$a]] } else { -1 }
    $dl = if ($aba[$a] -ge 0) { $izq[$aba[$a]] } elseif ($izq[$a] -ge 0) { $aba[$izq[$a]] } else { -1 }
    $dr = if ($aba[$a] -ge 0) { $der[$aba[$a]] } elseif ($der[$a] -ge 0) { $aba[$der[$a]] } else { -1 }
    $v = [int[][]]@((B $ul), (B $arr[$a]), (B $ur), (B $izq[$a]), (B $der[$a]), (B $dl), (B $aba[$a]), (B $dr))
    foreach ($k in $arr[$a], $aba[$a], $izq[$a], $der[$a]) { $lados++; if ($k -ge 0) { $vecinas++ } }
    $W = 64 + 2 * $margin
    [Mosaico]::Guardar((Join-Path $prep[$mod] $pngs[$a]), [Mosaico]::ConMargen($bal[$a], $v, 64, $margin), $W, $W)
  }
}
"fondos: $($hechas.Count) baldosas en $($groups.Count) fondos; lados con vecina: $vecinas de $lados"
foreach ($mod in $prep.Keys) {
  $d = $prep[$mod]; $lista = @(Get-ChildItem $d -Filter *.png | ForEach-Object Name); if (-not $lista.Count) { continue }
  & (Join-Path $PSScriptRoot "upscale.ps1") -inputDir $d -outputDir "$d`_x4" -model $mod -margin 0
  $W4 = (64 + 2 * $margin) * 4
  foreach ($p in $lista) {
    $w = 0; $h = 0; $q = [Mosaico]::Leer((Join-Path "$d`_x4" $p), [ref]$w, [ref]$h)
    [Mosaico]::Guardar((Join-Path $work $p), [Mosaico]::Centro($q, $W4, $margin * 4, 256), 256, 256)
  }
  "  $mod : $($lista.Count)"
  Remove-Item -Recurse -Force $d, "$d`_x4"
}
if ($preview) {
  # Cada fondo montado como lo encontraron las vecinas (fila de la primera baldosa hacia la derecha y abajo).
  New-Item -ItemType Directory -Force $preview | Out-Null
  foreach ($g in $groups | Select-Object -First 6) {
    $pngs = @($g.Group | Sort-Object nombre | ForEach-Object png | Select-Object -Unique)
    $bmp = New-Object System.Drawing.Bitmap (5 * 260), ([math]::Ceiling($pngs.Count / 5) * 260); $gr = [System.Drawing.Graphics]::FromImage($bmp)
    $k = 0; foreach ($p in $pngs) { $im = [System.Drawing.Image]::FromFile((Join-Path $work $p)); $gr.DrawImage($im, ($k % 5) * 260, [int][math]::Floor($k / 5) * 260, 256, 256); $im.Dispose(); $k++ }
    $bmp.Save((Join-Path $preview (($g.Name -replace '\W', '_') + ".png"))); $gr.Dispose(); $bmp.Dispose()
  }
}

