param(
  [string]$inputFile = (Join-Path $PSScriptRoot "..\work\textures\dirimage\0769.bin"),           # fichero del titulo (disco del usuario)
  [string]$work = "",          # carpeta x4 de crear_paquete: deja ahi las title_image02/03 en ingles (niveles x4)
  [string]$binEs = "",            # 0769.bin con el menu en espanol (para traduccion\salida)
  [string]$packEs = "",        # carpeta textures_hd: anade las versiones x4 del titulo en espanol
  [string]$translations = (Join-Path $PSScriptRoot "title_es.txt"),
  [string]$font = "Palatino Linotype",
  [double]$xHeight = 9.2,           # alto de la x en texeles (el original: 9)
  [double]$stretch = 1.1,         # ancho de la fuente (la del juego es ancha)
  [double]$weight = 0.6,          # texeles que se engorda el trazo (Palatino es mas fina que la del juego)
  [string]$preview = ""             # PNG de prueba: ingles y espanol con dos paletas
)
# Texto del menu del titulo (codigo propio, 20-11). title_image02/03 (PSMT8 256x256, 0769.bin) guardan en cada pixel un
# nivel (0 fondo, 1-127 brillo, 128-255 letra) y el juego lo pinta con varias paletas que superpone (letra, contorno,
# brillo). Reescalar cada paleta por separado deja las capas desalineadas y el texto ilegible; aqui se amplian los
# niveles una vez (bicubica) y se pinta cada paleta encima.
# Espanol: cada palabra se dibuja con una fuente TrueType y se convierte en niveles con la distancia al borde (tabla
# medida en el original), en la misma caja de 167x27 texeles que usa el juego.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
if (-not ("Titulo" -as [type])) { Add-Type -TypeDefinition (Get-Content (Join-Path $PSScriptRoot "title_cs.txt") -Raw) -Language CSharp -ReferencedAssemblies System.Drawing }
$d = [IO.File]::ReadAllBytes((Resolve-Path $inputFile).Path)
# 25-11: en una instalacion nueva textures_hd aun no existe cuando build_pack llama aqui (la crea despues) y
# Bitmap.Save fallaba con "Error generico en GDI+".
foreach ($dir in $work, $packEs) { if ($dir) { New-Item -ItemType Directory -Force $dir | Out-Null } }
# Zona de las palabras en cada textura (lo demas, logo y barra, sigue con la bicubica de cada paleta).
$zona = @{ title_image02 = @(0, 160); title_image03 = @(34, 165) }
# Cajas del menu (listado del 20-11: cada palabra se dibuja desde un rectangulo de 167x27 texeles). base = fila de la
# linea base contando desde arriba de la caja (borde inferior de la x); cx = centro dentro de la caja.
$cajas = @(
  @{ tex = "title_image02"; en = "continue"; x0 = 0; y0 = 161; base = 21; cx = 84; ancho = 158 },
  @{ tex = "title_image02"; en = "new game"; x0 = 0; y0 = 188; base = 21; cx = 84; ancho = 158 },
  @{ tex = "title_image02"; en = "Press START button"; x0 = 0; y0 = 215; base = 24; cx = 84; ancho = 158 },
  @{ tex = "title_image03"; en = "option"; x0 = 32; y0 = 166; base = 20; cx = 84; ancho = 158 },
  @{ tex = "title_image03"; en = "credit"; x0 = 0; y0 = 196; base = 23; cx = 84; ancho = 96 },
  @{ tex = "title_image03"; en = "load"; x0 = 0; y0 = 226; base = 21; cx = 84; ancho = 96 })
$es = @{}
if ($binEs -or $packEs -or $preview) {
  foreach ($l in [IO.File]::ReadAllLines($translations, [Text.Encoding]::UTF8)) { if ($l.Trim() -eq '' -or $l.StartsWith('#')) { continue }; $p = $l.Split("`t"); $es[$p[0]] = $p[1] }
}
$dEs = [byte[]]$d.Clone()
$res = @{}
foreach ($n in 'title_image02', 'title_image03') {
  $t = [Titulo]::Buscar($d, $n); if (-not $t) { throw "no esta $n" }
  $v = [Titulo]::LeerNiveles($d, $t); $f4 = [Titulo]::AmpliarNiveles($v, $t.w, $t.h, 4)
  $tabla = [Titulo]::Calibrar($f4, $t.w * 4, $t.h * 4, $zona[$n][1], 250, $zona[$n][0])
  $vEs = [byte[]]$v.Clone(); $f4Es = [float[]]$f4.Clone()
  foreach ($c in $cajas | Where-Object { $_.tex -eq $n }) {
    if (-not $es.ContainsKey($c.en)) { continue }
    $p4 = $null; $p1 = $null; $info = ""
    [Titulo]::Palabra($es[$c.en], $font, $xHeight, $stretch, $c.ancho, $c.cx, $c.base, $weight, $tabla, 168, 27, [ref]$p4, [ref]$p1, [ref]$info)
    "  $($c.en) -> $($es[$c.en]): $info"
    $xMin = [Math]::Max($c.x0, $zona[$n][0])
    for ($y = 0; $y -lt 27; $y++) { for ($x = 0; $x -lt 168; $x++) { $ax = $c.x0 + $x; $ay = $c.y0 + $y; if ($ax -lt $xMin -or $ax -ge 256) { continue }
        $vEs[$ay * 256 + $ax] = $p1[$y * 168 + $x]
        for ($j = 0; $j -lt 4; $j++) { for ($i = 0; $i -lt 4; $i++) { $f4Es[($ay * 4 + $j) * 1024 + $ax * 4 + $i] = $p4[($y * 4 + $j) * 672 + $x * 4 + $i] } } } }
  }
  [Titulo]::EscribirNiveles($dEs, $t, $vEs)
  $res[$n] = @{ t = $t; f4 = $f4; f4Es = $f4Es }
}
# Pinta los niveles x4 con una paleta; fuera de la zona de palabras usa $base (la bicubica de esa paleta) si la hay.
function Pintar($f, $col, $z, $base) {
  $img = [Titulo]::Pintar($f, $col)
  if ($base) { for ($y = 0; $y -lt 1024; $y++) { for ($x = 0; $x -lt 1024; $x++) { if ($y -lt $z[1] * 4 -or $x -lt $z[0] * 4) { $img[$y * 1024 + $x] = $base[$y * 1024 + $x] } } } }
  return , $img
}
$indice = @{}; Import-Csv (Join-Path $PSScriptRoot "..\work\textures\originals\indice.csv") -Delimiter ';' | ForEach-Object { $indice[$_.clave] = $_.png }
foreach ($n in $res.Keys) {
  $r = $res[$n]; $t = $r.t
  foreach ($pal in $t.paletas) {
    $col = [Titulo]::Colores($d, $pal); $clave = [Titulo]::Clave($d, $t, $pal); $png = $indice[$clave]
    $base = $null
    if ($work -and $png -and (Test-Path (Join-Path $work $png))) { $w = 0; $h = 0; $base = [Titulo]::LeerPng((Join-Path $work $png), [ref]$w, [ref]$h) }
    elseif ($work) { "  sin bicubica previa para $png" }
    if ($work -and $png) { [Titulo]::GuardarPng((Join-Path $work $png), (Pintar $r.f4 $col $zona[$n] $base), 1024, 1024) }
    if ($packEs) {
      $claveEs = [Titulo]::Clave($dEs, $t, $pal)
      [Titulo]::GuardarPng((Join-Path $packEs "$claveEs.png"), (Pintar $r.f4Es $col $zona[$n] $base), 1024, 1024)
    }
  }
}
if ($binEs) { [IO.File]::WriteAllBytes($binEs, $dEs); "titulo en espanol: $binEs" }
if ($preview) {
  # Ingles y espanol con la paleta normal y la del contorno (zona de palabras).
  $pares = @(@('title_image02', 2), @('title_image03', 3), @('title_image03', 2))
  $bmp = New-Object System.Drawing.Bitmap 1600, (3 * 300); $g = [System.Drawing.Graphics]::FromImage($bmp); $g.Clear([System.Drawing.Color]::White)
  $k = 0
  foreach ($p in $pares) {
    $r = $res[$p[0]]; $t = $r.t; $col = [Titulo]::Colores($d, $t.paletas[$p[1]])
    foreach ($lado in 0, 1) {
      $img = [Titulo]::Pintar($(if ($lado) { $r.f4Es } else { $r.f4 }), $col)
      $tmp = New-Object System.Drawing.Bitmap 1024, 1024
      $bd = $tmp.LockBits((New-Object System.Drawing.Rectangle 0, 0, 1024, 1024), 'WriteOnly', 'Format32bppArgb'); [Runtime.InteropServices.Marshal]::Copy($img, 0, $bd.Scan0, $img.Length); $tmp.UnlockBits($bd)
      $g.DrawImage($tmp, (New-Object System.Drawing.Rectangle ($lado * 800), ($k * 300), 790, 296), (New-Object System.Drawing.Rectangle 0, 640, 800, 300), 'Pixel'); $tmp.Dispose()
    }
    $k++
  }
  $bmp.Save($preview); $g.Dispose(); $bmp.Dispose()
}
