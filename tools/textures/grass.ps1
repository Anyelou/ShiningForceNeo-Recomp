param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),
  [string]$backup = (Join-Path $PSScriptRoot "..\work\textures\x4_grass_ai"),   # las versiones IA que se sustituyen
  [string]$names = 'kusa|grass|shiba|lawn|ground',
  [double]$minimum = 0.15,          # parte de la textura que tiene que ser cesped
  [double]$strength = 0.35, [double]$length = 24, [double]$thickness = 1.5, [double]$density = 2.5, [double]$smooth = 1.5,
  [string[]]$only = @()
)
# Cesped dibujado (codigo propio, 21-11, ver grass_cs.txt). La IA convertia la hierba en una maraÃ±a o la dejaba con
# el mismo ruido de pixeles que el original; aqui se dibujan las briznas y se conserva el color, las flores y la tierra.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
if (-not ("Cesped" -as [type])) { Add-Type -TypeDefinition (Get-Content (Join-Path $PSScriptRoot "grass_cs.txt") -Raw) -ReferencedAssemblies System.Drawing }
$indice = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';'
$cand = @($indice | Where-Object { $_.nombre -match $names } | ForEach-Object png | Sort-Object -Unique)
if ($only.Count) { $cand = @($cand | Where-Object { $only -contains $_ }) }
New-Item -ItemType Directory -Force $backup | Out-Null
$hechas = @()
foreach ($png in $cand) {
  $w = 0; $h = 0; $o = [Cesped]::Leer((Join-Path $originals $png), [ref]$w, [ref]$h)
  $opaca = [Cesped]::Opaca($o)
  $fr = [Cesped]::Fraccion($o)
  if (-not $opaca -or $fr -lt $minimum) { continue }
  $dst = Join-Path $work $png
  $bk = Join-Path $backup $png; if (-not (Test-Path $bk)) { Copy-Item $dst $bk }
  $aw = 0; $ah = 0; $ia = [Cesped]::Leer($bk, [ref]$aw, [ref]$ah)
  $semilla = [int]([Math]::Abs($png.GetHashCode()) % 100000)
  $q = [Cesped]::Hacer($o, $w, $h, 4, $semilla, $strength, $density, $length, $thickness, $smooth, $ia)
  [Cesped]::Guardar($dst, $q, $w * 4, $h * 4)
  $hechas += $png
}
$hechas | Set-Content (Join-Path $work "_cesped_dibujado.txt")
"cesped dibujado: $($hechas.Count) de $($cand.Count) candidatas (las IA quedan en $backup)"

