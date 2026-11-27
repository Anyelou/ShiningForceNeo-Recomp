param(
  [string]$originals = (Join-Path $PSScriptRoot "..\work\textures\originals"),
  [string]$work = (Join-Path $PSScriptRoot "..\work\textures\x4"),
  [string[]]$only = @()             # nombres de PNG (vacio = todos los de $work)
)
# Alfa de las texturas reescaladas (codigo propio, 21-11). Al ampliar (IA o bicubica) el alfa de lo opaco se extiende
# un par de pixeles hacia los texeles vecinos transparentes. En los atlas de sprites (iconos del menu, letras) esos
# vecinos son el hueco hasta la siguiente imagen, y el juego dibuja el rectangulo del sprite hasta ese hueco: el borde
# de la imagen de al lado se veia como una raya fina (cofre y libro del menu en anillo).
# Aqui cada bloque 4x4 que sale de un texel con alfa 0 en el original queda con alfa 0. Lo opaco y los bordes
# semitransparentes del original no cambian.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
if (-not ("AlfaRecorte" -as [type])) {
  Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @"
using System; using System.Drawing; using System.Drawing.Imaging; using System.Runtime.InteropServices;
public static class AlfaRecorte {
  static int[] Leer(string f, out int w, out int h) {
    using (var b0 = new Bitmap(f)) { w = b0.Width; h = b0.Height;
      using (var b = b0.Clone(new Rectangle(0, 0, w, h), PixelFormat.Format32bppArgb)) {
        var bd = b.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        var p = new int[w * h]; Marshal.Copy(bd.Scan0, p, 0, p.Length); b.UnlockBits(bd); return p; } }
  }
  // Devuelve los pixeles HD que cambian (0 = nada que hacer).
  public static int Aplicar(string orig, string hd) {
    int w, h, W, H; var o = Leer(orig, out w, out h);
    bool hay = false; foreach (var v in o) if (((uint)v >> 24) == 0) { hay = true; break; }
    if (!hay) return 0;
    var p = Leer(hd, out W, out H); int k = W / w; if (k * w != W || k * h != H) return -1;
    int n = 0;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
      if (((uint)o[(y / k) * w + x / k] >> 24) != 0) continue;
      int i = y * W + x; if (((uint)p[i] >> 24) == 0) continue;
      p[i] &= 0x00FFFFFF; n++;
    }
    if (n == 0) return 0;
    using (var b = new Bitmap(W, H, PixelFormat.Format32bppArgb)) {
      var bd = b.LockBits(new Rectangle(0, 0, W, H), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb);
      Marshal.Copy(p, 0, bd.Scan0, p.Length); b.UnlockBits(bd); b.Save(hd, ImageFormat.Png); }
    return n;
  }
}
"@
}
$lista = if ($only.Count) { $only } else { Get-ChildItem $work -Filter *.png | ForEach-Object Name }
$cambiadas = 0; $t0 = Get-Date
foreach ($n in $lista) {
  $o = Join-Path $originals $n; if (-not (Test-Path $o)) { continue }
  $r = [AlfaRecorte]::Aplicar($o, (Join-Path $work $n))
  if ($r -gt 0) { $cambiadas++ } elseif ($r -lt 0) { "  tamano distinto: $n" }
}
"alfa recortado en $cambiadas de $($lista.Count) texturas ($([math]::Round(((Get-Date) - $t0).TotalMinutes, 1)) min)"
