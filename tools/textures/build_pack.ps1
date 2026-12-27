param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),  # salida de extract_textures.ps1
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),             # PNG x4 con su nombre original
  [string]$pack = (Join-Path $PSScriptRoot "..\..\textures_hd"),                   # lo que lee el juego
  [string]$model = "realesrgan-x4plus-anime",                                       # escenario, personajes, menus
  [string]$portraitModel = "upscayl:remacri-4x",                                    # caras (conserva el sombreado)
  [string]$detailModel = "upscayl:ultramix-balanced-4x",                           # donde $model borra el grano
  [double]$detailThreshold = 0.7,                                                      # ver detail.ps1
  # 23-11: siempre con $detailModel. Enredaderas sobre hierba del bosque: los tallos suben el ratio (0,86) pero
  # $model deja la hierba lisa y saturada y no casa con MP_Ytm_00 (que va con $detailModel) al lado.
  [string[]]$forceDetail = @("MP_Ytm_01_141b6184d3da.png"),
  [string[]]$groups = @("soft", "layers", "portraits", "rest", "detail"),          # que grupos reescalar
  [string]$onlyList = "",                                                         # fichero con nombres de PNG: solo esos
  [switch]$packOnly                                                               # no reescalar: solo copiar con la clave
)
# Paquete de texturas mejoradas (codigo propio). Reescala todas las texturas extraidas y las deja en $pack con el
# nombre que busca el juego: <hash de los datos>_<hash de la paleta>.png (columna "clave" de indice.csv).
# Grupos:
#  - suaves: efectos de luz (PSMT8H/PSMT4HL) y sombras/luces proyectadas (nombre con kage/shadow/light/lite/_sd), con
#    bicubica: la IA les pone cruces o las vuelve manchas recortadas.
#  - capas (20-11): mismos datos con varias paletas (titulo, menus, letras). El juego usa cada paleta como una capa
#    (letra, contorno, brillo) y las superpone; la IA reescala cada una a su manera y dejan de coincidir (el texto del
#    titulo salia ilegible). Con bicubica todas las capas quedan iguales. Las caras (retratos) no entran aqui.
#  - retratos: caras del HUD y de los dialogos, con $portraitModel (la IA de anime las aplana).
#  - resto: con $model.
#  - detalle (20-11): las del resto en las que $model borra el grano fino (hierba, tierra, hielo: el detalle que
#    conserva baja de $detailThreshold, ver detail.ps1) se rehacen con $detailModel y se usa esa si conserva mas.
# Texturas de 24 y 16 bits: su alfa 0 es el negro (color 0000), transparente solo con TEXA.AEM. Se rellena igual que
# las demas (sin halos con AEM) y el juego lo lleva al negro cuando AEM esta apagado (logo de SEGA, texelTexHd).
# Es un paquete derivado de los datos del juego: no se publica.
$ErrorActionPreference = "Stop"
$indice = Import-Csv (Join-Path $originals "indice.csv") -Delimiter ';'
$unicas = $indice | Sort-Object clave -Unique
$esSuave = { param($e) $e.psm -eq "1b" -or $e.psm -eq "24" -or $e.nombre -match 'kage|shadow|light|lite|_sd(\d|$)|_SD' }
$esRetrato = { param($e) $e.nombre -match '^(fPC|fNPC|fMon|fEXTRA|sPC|sNPC|sMON|face_image)' }
$variasPaletas = @{}; $unicas | Group-Object hash_datos | Where-Object { @($_.Group.png | Sort-Object -Unique).Count -gt 1 } | ForEach-Object { $variasPaletas[$_.Name] = $true }
$esCapa = { param($e) $variasPaletas.ContainsKey($e.hash_datos) }
$suaves = @($unicas | Where-Object { & $esSuave $_ } | ForEach-Object png | Sort-Object -Unique)
$retratos = @($unicas | Where-Object { -not (& $esSuave $_) -and (& $esRetrato $_) } | ForEach-Object png | Sort-Object -Unique)
$capas = @($unicas | Where-Object { -not (& $esSuave $_) -and -not (& $esRetrato $_) -and (& $esCapa $_) } | ForEach-Object png | Sort-Object -Unique)
$resto = @($unicas | Where-Object { -not (& $esSuave $_) -and -not (& $esRetrato $_) -and -not (& $esCapa $_) } | ForEach-Object png | Sort-Object -Unique)
if ($onlyList) { $l = @(Get-Content $onlyList); $suaves = @($suaves | ? { $l -contains $_ }); $capas = @($capas | ? { $l -contains $_ }); $retratos = @($retratos | ? { $l -contains $_ }); $resto = @($resto | ? { $l -contains $_ }) }
"texturas: $($unicas.Count) (suaves con bicubica: $($suaves.Count), capas con bicubica: $($capas.Count), retratos con $portraitModel : $($retratos.Count), resto con $model : $($resto.Count))"

$reesc = Join-Path $PSScriptRoot "upscale.ps1"
if (-not $packOnly) {
  $t0 = Get-Date
  if ($groups -contains "soft" -and $suaves.Count) { & $reesc -inputDir $originals -outputDir $work -model lanczos -only $suaves }
  if ($groups -contains "layers" -and $capas.Count) { & $reesc -inputDir $originals -outputDir $work -model lanczos -only $capas }
  # Texto del menu del titulo: niveles ampliados una vez y pintados con cada paleta (title.ps1); el espanol se anade al paquete.
  if ($groups -contains "layers" -and -not $onlyList) { & (Join-Path $PSScriptRoot "title.ps1") -work $work -packEs $pack }
  if ($groups -contains "portraits" -and $retratos.Count) { & $reesc -inputDir $originals -outputDir $work -model $portraitModel -only $retratos }
  # 27-12: las caras hechas de piezas se reescalan enteras y se vuelven a cortar (sin rayas en las uniones).
  if ($groups -contains "portraits" -and -not $onlyList) { & (Join-Path $PSScriptRoot "portraits.ps1") -originals $originals -work $work -model $portraitModel }
  if ($groups -contains "rest" -and $resto.Count) { & $reesc -inputDir $originals -outputDir $work -model $model -only $resto }
  if ($groups -contains "detail" -and $resto.Count) {
    # Cuanto grano fino conserva cada textura del resto; las que bajan del umbral se rehacen con $detailModel.
    $med = & (Join-Path $PSScriptRoot "detail.ps1") -original $originals -upscaled $work -names $resto
    $cand = @($med | Where-Object { ($_.ratio -lt $detailThreshold -and $_.original -ge 3) -or $forceDetail -contains $_.nombre } | ForEach-Object nombre)
    "detalle: $($cand.Count) texturas pierden grano con $model; se prueban con $detailModel"
    if ($cand.Count) {
      $alt = "$work`_detail"
      & $reesc -inputDir $originals -outputDir $alt -model $detailModel -only $cand
      $med2 = @{}; & (Join-Path $PSScriptRoot "detail.ps1") -original $originals -upscaled $alt -names $cand | ForEach-Object { $med2[$_.nombre] = $_.ratio }
      $antes = @{}; $med | ForEach-Object { $antes[$_.nombre] = $_.ratio }
      $cambiadas = @(); foreach ($n in $cand) { if ($forceDetail -contains $n -or $med2[$n] -ge $antes[$n] + 0.15) { Copy-Item (Join-Path $alt $n) (Join-Path $work $n) -Force; $cambiadas += $n } }
      $cambiadas | Set-Content (Join-Path $work "_with_detail_model.txt")
      "detalle: $($cambiadas.Count) texturas pasan a $detailModel (lista en _with_detail_model.txt)"
    }
  }
  # 21-11: fondos de las conversaciones reescalados con sus baldosas vecinas (sin costuras, un solo modelo por fondo),
  # cesped dibujado y alfa recortado a lo que era transparente en el original (rayas en los iconos del menu).
  if ($groups -contains "backgrounds" -and -not $onlyList) { & (Join-Path $PSScriptRoot "backgrounds.ps1") -originals $originals -work $work -model $model -detailModel $detailModel }
  if ($groups -contains "rest" -and -not $onlyList) {
    & (Join-Path $PSScriptRoot "backgrounds.ps1") -originals $originals -work $work -model $model -detailModel $detailModel
    & (Join-Path $PSScriptRoot "grass.ps1") -originals $originals -work $work
  }
  & (Join-Path $PSScriptRoot "trim_alpha.ps1") -originals $originals -work $work
  # 22-11: brillos del HUD (fwnd_image00) ampliados por indice; despues de recortar_alfa para que no les corte el borde.
  if ($groups -contains "layers" -and -not $onlyList) { & (Join-Path $PSScriptRoot "index_layers.ps1") -originals $originals -work $work -renew }
  "reescalado: $([math]::Round(((Get-Date) - $t0).TotalMinutes, 1)) min"
}

New-Item -ItemType Directory -Force $pack | Out-Null
$n = 0; $faltan = 0
foreach ($e in $unicas) {
  $src = Join-Path $work $e.png
  if (-not (Test-Path $src)) { $faltan++; continue }
  Copy-Item $src (Join-Path $pack ($e.clave + ".png")) -Force
  $n++
}
$mb = [math]::Round(((Get-ChildItem $pack -Filter *.png | Measure-Object Length -Sum).Sum) / 1MB, 0)
"paquete: $n texturas en $pack ($mb MB); sin reescalar: $faltan"
