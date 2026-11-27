param(
  [string]$inputDir,                 # carpeta con PNG originales (de extract_textures.ps1)
  [string]$outputDir,                  # carpeta de salida (PNG x4)
  [string]$model = "realesrgan-x4plus",  # realesrgan-x4plus | realesrgan-x4plus-anime | realesr-animevideov3 | lanczos | upscayl:<n> | realcugan:<ruido> | waifu2x
  [string[]]$only = @(),            # nombres de PNG concretos (vacio = todos)
  [string[]]$noBleed = @(),      # PNG de 24/16 bits: su alfa 0 es negro de verdad (el juego decide con TEXA); no se rellena
  [int]$margin = 16                 # pixeles de margen antes de reescalar
)
# Reescalado x4 de texturas del juego (codigo propio).
# 1) Prepara cada textura: rellena el color de los pixeles transparentes con el de sus vecinos opacos (sin halos)
#    y le pone un margen: envolvente si es opaca (texturas que se repiten, sin costuras), repitiendo el borde si no.
# 2) Reescala el color con realesrgan-ncnn-vulkan (o Lanczos/bicubica propia) y el alfa con bicubica.
# 3) Recorta el margen y junta color y alfa.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
$src = @"
using System; using System.IO; using System.Drawing; using System.Drawing.Imaging; using System.Drawing.Drawing2D;
using System.Runtime.InteropServices;
public static class Reesc {
  public static int[] Leer(string f, out int w, out int h) {
    using (var b0 = new Bitmap(f)) { w=b0.Width; h=b0.Height;
      using (var b = b0.Clone(new Rectangle(0,0,w,h), PixelFormat.Format32bppArgb)) {
        var bd=b.LockBits(new Rectangle(0,0,w,h), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        var p=new int[w*h]; Marshal.Copy(bd.Scan0,p,0,p.Length); b.UnlockBits(bd); return p; } }
  }
  public static void Guardar(string f, int[] p, int w, int h) {
    using (var b=new Bitmap(w,h,PixelFormat.Format32bppArgb)) {
      var bd=b.LockBits(new Rectangle(0,0,w,h), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb);
      Marshal.Copy(p,0,bd.Scan0,p.Length); b.UnlockBits(bd); b.Save(f, ImageFormat.Png); }
  }
  // Rellena el RGB de los pixeles con alfa 0 con la media de sus vecinos ya rellenos (dilatacion repetida).
  public static void Sangrar(int[] p, int w, int h) {
    var ok = new bool[w*h]; int quedan=0;
    for (int i=0;i<p.Length;i++){ ok[i] = ((uint)p[i]>>24) != 0; if(!ok[i]) quedan++; }
    if (quedan==p.Length) return;
    while (quedan>0) {
      var nuevo = new System.Collections.Generic.List<int>(); var col = new System.Collections.Generic.List<int>();
      for (int y=0;y<h;y++) for (int x=0;x<w;x++) { int i=y*w+x; if (ok[i]) continue;
        int r=0,g=0,b=0,n=0;
        for (int dy=-1;dy<=1;dy++) for (int dx=-1;dx<=1;dx++) { int xx=x+dx, yy=y+dy; if(xx<0||yy<0||xx>=w||yy>=h) continue; int j=yy*w+xx; if(!ok[j]) continue;
          r+=(p[j]>>16)&255; g+=(p[j]>>8)&255; b+=p[j]&255; n++; }
        if (n>0) { nuevo.Add(i); col.Add(((r/n)<<16)|((g/n)<<8)|(b/n)); } }
      if (nuevo.Count==0) break;
      for (int k=0;k<nuevo.Count;k++){ int i=nuevo[k]; p[i]=(p[i]&unchecked((int)0xFF000000))|col[k]; ok[i]=true; quedan--; }
    }
  }
  public static bool Opaca(int[] p) { foreach (var v in p) if (((uint)v>>24) < 250) return false; return true; }
  // Copia con margen m: envolvente o repitiendo el borde.
  public static int[] Margen(int[] p, int w, int h, int m, bool envolver) {
    int W=w+2*m, H=h+2*m; var q=new int[W*H];
    for (int y=0;y<H;y++) for (int x=0;x<W;x++) { int sx=x-m, sy=y-m;
      if (envolver) { sx=((sx%w)+w)%w; sy=((sy%h)+h)%h; } else { sx=Math.Max(0,Math.Min(w-1,sx)); sy=Math.Max(0,Math.Min(h-1,sy)); }
      q[y*W+x]=p[sy*w+sx]; }
    return q;
  }
  public static int[] SoloColor(int[] p) { var q=new int[p.Length]; for(int i=0;i<p.Length;i++) q[i]=p[i]|unchecked((int)0xFF000000); return q; }
  public static int[] AlfaGris(int[] p) { var q=new int[p.Length]; for(int i=0;i<p.Length;i++){ int a=(int)((uint)p[i]>>24); q[i]=unchecked((int)0xFF000000)|(a<<16)|(a<<8)|a; } return q; }
  // Ampliacion con GDI+ (bicubica de alta calidad) para el alfa y para el modo sin IA.
  public static int[] Ampliar(int[] p, int w, int h, int k) {
    using (var src=new Bitmap(w,h,PixelFormat.Format32bppArgb)) {
      var bd=src.LockBits(new Rectangle(0,0,w,h), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb); Marshal.Copy(p,0,bd.Scan0,p.Length); src.UnlockBits(bd);
      using (var dst=new Bitmap(w*k,h*k,PixelFormat.Format32bppArgb)) using (var g=Graphics.FromImage(dst)) using (var ia=new ImageAttributes()) {
        g.InterpolationMode=InterpolationMode.HighQualityBicubic; g.PixelOffsetMode=PixelOffsetMode.HighQuality; g.CompositingMode=CompositingMode.SourceCopy;
        ia.SetWrapMode(WrapMode.TileFlipXY);
        g.DrawImage(src, new Rectangle(0,0,w*k,h*k), 0,0,w,h, GraphicsUnit.Pixel, ia);
        var bd2=dst.LockBits(new Rectangle(0,0,w*k,h*k), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        var q=new int[w*k*h*k]; Marshal.Copy(bd2.Scan0,q,0,q.Length); dst.UnlockBits(bd2); return q; } }
  }
  public static int[] Recortar(int[] p, int W, int H, int m, int w, int h) {
    var q=new int[w*h]; for(int y=0;y<h;y++) Array.Copy(p,(y+m)*W+m,q,y*w,w); return q;
  }
  public static int[] Juntar(int[] color, int[] alfa) {
    var q=new int[color.Length]; for(int i=0;i<q.Length;i++) q[i]=(color[i]&0xFFFFFF)|((alfa[i]&255)<<24); return q;
  }
}
"@
Add-Type -TypeDefinition $src -Language CSharp -ReferencedAssemblies System.Drawing

$exe = Join-Path $PSScriptRoot "..\bin\realesrgan\realesrgan-ncnn-vulkan.exe"
New-Item -ItemType Directory -Force $outputDir | Out-Null
$tmp = Join-Path $outputDir "_prep"; $tmpOut = Join-Path $outputDir "_ia"
Remove-Item -Recurse -Force $tmp, $tmpOut, (Join-Path $outputDir "_prep_color") -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $tmp, $tmpOut | Out-Null

$fileList = if ($only.Count -gt 0) { $only | ForEach-Object { Get-Item (Join-Path $inputDir $_) } } else { Get-ChildItem $inputDir -Filter *.png }
$meta = @{}
foreach ($f in $fileList) {
  $w = 0; $h = 0
  $p = [Reesc]::Leer($f.FullName, [ref]$w, [ref]$h)
  $opaca = [Reesc]::Opaca($p)
  # Texturas de 24 o 16 bits: el alfa 0 del PNG marca el negro (o el color 0000), que el juego solo hace transparente
  # si TEXA.AEM esta activo. Si se rellenara con el color vecino, sin AEM ese relleno se veria (logo de SEGA, 20-11).
  if (-not $opaca -and $noBleed -notcontains $f.Name) { [Reesc]::Sangrar($p, $w, $h) }
  $q = [Reesc]::Margen($p, $w, $h, $margin, $opaca)
  $anchoM = $w + 2 * $margin; $altoM = $h + 2 * $margin
  $meta[$f.Name] = @($w, $h, $anchoM, $altoM, $opaca)
  [Reesc]::Guardar((Join-Path $tmp $f.Name), [Reesc]::SoloColor($q), $anchoM, $altoM)
  if (-not $opaca) { [Reesc]::Guardar((Join-Path $tmp ("alfa_" + $f.Name)), [Reesc]::AlfaGris($q), $anchoM, $altoM) }
}

$t0 = Get-Date
if ($model -ne "lanczos") {
  # Solo el color va por la IA; el alfa se amplia con bicubica.
  $soloColor = Join-Path $outputDir "_prep_color"; New-Item -ItemType Directory -Force $soloColor | Out-Null
  Get-ChildItem $tmp -Filter *.png | Where-Object { $_.Name -notlike "alfa_*" } | Move-Item -Destination $soloColor
  # El programa escribe su progreso por stderr: se lanza con cmd para que PowerShell no lo tome como error.
  $ia = Join-Path $outputDir "_ia.log"
  # Modelos: realesrgan-* (los de realesrgan), upscayl:<nombre> (..\bin\models_upscayl con el mismo programa),
  # realcugan:<ruido -1|0|3> (Real-CUGAN se, -1 = conservador) y waifu2x (cunet, ruido 0).
  $D = Join-Path $PSScriptRoot "..\bin"
  if ($model -like "upscayl:*") {
    $args2 = "-m `"$D\models_upscayl`" -n $($model.Substring(8)) -s 4"
  } elseif ($model -like "realcugan:*") {
    $exe = "$D\realcugan\realcugan-ncnn-vulkan-20220728-windows\realcugan-ncnn-vulkan.exe"
    $args2 = "-m `"$(Split-Path $exe)\models-se`" -n $($model.Substring(10)) -s 4"
  } elseif ($model -eq "waifu2x") {
    $exe = "$D\waifu2x\waifu2x-ncnn-vulkan-20220728-windows\waifu2x-ncnn-vulkan.exe"
    $args2 = "-m `"$(Split-Path $exe)\models-cunet`" -n 0 -s 4"
  } else { $args2 = "-n $model -s 4" }
  cmd /c "`"$exe`" -i `"$soloColor`" -o `"$tmpOut`" $args2 -f png > `"$ia`" 2>&1"
  if ($LASTEXITCODE -ne 0) { throw "la IA fallo ($LASTEXITCODE), ver $ia" }
  Get-ChildItem $soloColor | Move-Item -Destination $tmp
  Remove-Item -Recurse -Force $soloColor
}
$tIa = ((Get-Date) - $t0).TotalSeconds

foreach ($n in $meta.Keys) {
  $m = $meta[$n]; $w = $m[0]; $h = $m[1]; $anchoM = $m[2]; $altoM = $m[3]; $opaca = $m[4]
  if ($model -eq "lanczos") {
    $c = [Reesc]::Leer((Join-Path $tmp $n), [ref]$anchoM, [ref]$altoM); $c = [Reesc]::Ampliar($c, $anchoM, $altoM, 4)
  } else {
    $anchoIa = 0; $altoIa = 0; $c = [Reesc]::Leer((Join-Path $tmpOut $n), [ref]$anchoIa, [ref]$altoIa)
  }
  if ($opaca) { $a = [Reesc]::AlfaGris([Reesc]::SoloColor($c)) }
  else { $anchoA = 0; $altoA = 0; $a0 = [Reesc]::Leer((Join-Path $tmp ("alfa_" + $n)), [ref]$anchoA, [ref]$altoA); $a = [Reesc]::Ampliar($a0, $anchoA, $altoA, 4) }
  $r = [Reesc]::Juntar($c, $a)
  $r = [Reesc]::Recortar($r, $anchoM * 4, $altoM * 4, $margin * 4, $w * 4, $h * 4)
  [Reesc]::Guardar((Join-Path $outputDir $n), $r, $w * 4, $h * 4)
}
Remove-Item -Recurse -Force $tmp, $tmpOut
"modelo=$model texturas=$($meta.Count) segundos_ia=$([math]::Round($tIa,1))"
