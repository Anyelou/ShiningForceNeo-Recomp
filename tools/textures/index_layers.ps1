param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),   # indice.csv del extractor
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),
  [string]$bins = (Join-Path $PSScriptRoot "..\work\textures\dirimage"),                     # de donde salieron las texturas
  [string]$backup = (Join-Path $PSScriptRoot "..\work\textures\x4_index_layers_before"), # ampliacion anterior (entrada)
  [string[]]$names = @("fwnd_image00"),
  [int]$jump0 = 64, [int]$jump1 = 128,
  # Zonas (x0,y0,x1,y1 en texeles del original) por textura. fwnd_image00: brillos de los huecos de habilidad del HUD
  # (listado de primitivas del 22-11, herramientas_gs\salidas\esc_g07_listado: #20684 escudo, uv 74-130 x 197-255,
  # habilidades del baston; #20697 aro, uv 22-72 x 0-50, objetos). En el resto del atlas hay letras: se queda igual.
  [hashtable]$zones = @{ "fwnd_image00" = @(70, 192, 136, 256, 18, 0, 76, 54) },
  [switch]$renew   # build_pack.ps1: la ampliacion de $work es nueva; se guarda como entrada antes de cambiarla
)
# Texturas de 8 bits cuya imagen de indices es un degradado y cada paleta lo pinta (22-11: brillo verde de los huecos
# de habilidad del HUD, fwnd_image00, con escalones en su aro oscuro). Ver index_layers_cs.txt. La ampliacion anterior
# de cada PNG se guarda en $backup la primera vez y es siempre la entrada: se puede repetir sin acumular cambios.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
if (-not ("CapasIndice" -as [type])) {
  Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition (Get-Content -Raw (Join-Path $PSScriptRoot "index_layers_cs.txt"))
}
New-Item -ItemType Directory -Force $backup | Out-Null
$filas = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';' | Where-Object { $names -contains $_.nombre -and $_.psm -eq "13" }
$hechos = @{}
foreach ($f in $filas) {
  if ($hechos.ContainsKey($f.png)) { continue }
  $hechos[$f.png] = 1
  $hd = Join-Path $work $f.png
  $res = Join-Path $backup $f.png
  if ($renew -or -not (Test-Path $res)) {
    if (-not (Test-Path $hd)) { "  sin ampliar: $($f.png)"; continue }
    Copy-Item $hd $res -Force
  }
  Copy-Item $res $hd -Force
  $r = [CapasIndice]::Hacer((Join-Path $bins $f.archivo), [Convert]::ToInt32($f.bloque, 16), $f.nombre, $f.hash_paleta, $hd, $jump0, $jump1, [int[]]$zones[$f.nombre])
  "  $($f.png): $r"
}
"capas por indice: $($hechos.Count) texturas"
