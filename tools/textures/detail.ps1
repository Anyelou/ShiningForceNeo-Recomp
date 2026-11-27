param(
  [string]$original,     # carpeta de PNG originales
  [string]$upscaled,   # carpeta con las versiones x4 (mismo nombre)
  [string[]]$names = @(),  # vacio = todos los de $upscaled
  [string]$csv = ""      # opcional: guardar resultados (nombre;detalle_original;detalle_x4;ratio)
)
# Mide cuanto detalle fino conserva un reescalado (codigo propio).
# Detalle = media de |pixel - media de sus 8 vecinos| sobre los pixeles opacos, en la resolucion original.
# La version x4 se reduce otra vez a la original (media de 4x4) antes de medir. ratio = detalle_x4 / detalle_original:
# ~1 conserva el grano; bajo (<0.6) = la IA lo ha alisado (el suelo de hierba con x4plus-anime sale ~0.2).
Add-Type -AssemblyName System.Drawing
if (-not ("Detalle" -as [type])) {
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @"
using System; using System.Drawing; using System.Drawing.Imaging; using System.Runtime.InteropServices;
public static class Detalle {
  static int[] Leer(string f, out int w, out int h) {
    using (var b0 = new Bitmap(f)) { w=b0.Width; h=b0.Height;
      using (var b = b0.Clone(new Rectangle(0,0,w,h), PixelFormat.Format32bppArgb)) {
        var bd=b.LockBits(new Rectangle(0,0,w,h), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        var p=new int[w*h]; Marshal.Copy(bd.Scan0,p,0,p.Length); b.UnlockBits(bd); return p; } } }
  static double Medir(float[] l, bool[] op, int w, int h) {
    double s=0; long n=0;
    for (int y=1;y<h-1;y++) for (int x=1;x<w-1;x++) { int i=y*w+x; if(!op[i]) continue;
      float m=0; for(int dy=-1;dy<=1;dy++) for(int dx=-1;dx<=1;dx++) if(dx!=0||dy!=0) m+=l[i+dy*w+dx];
      s+=Math.Abs(l[i]-m/8f); n++; }
    return n>0 ? s/n : 0; }
  // Devuelve {detalle_original, detalle_x4_reducida}
  public static double[] Comparar(string fo, string fx) {
    int w,h,W,H; var o=Leer(fo,out w,out h); var x=Leer(fx,out W,out H);
    if (W!=w*4 || H!=h*4) return new double[]{-1,-1};
    var lo=new float[w*h]; var lx=new float[w*h]; var op=new bool[w*h];
    for (int i=0;i<w*h;i++){ int p=o[i]; op[i]=((uint)p>>24)>=128; lo[i]=0.299f*((p>>16)&255)+0.587f*((p>>8)&255)+0.114f*(p&255); }
    for (int y=0;y<h;y++) for (int xx=0;xx<w;xx++) { float s=0;
      for(int dy=0;dy<4;dy++) for(int dx=0;dx<4;dx++){ int p=x[(y*4+dy)*W+xx*4+dx]; s+=0.299f*((p>>16)&255)+0.587f*((p>>8)&255)+0.114f*(p&255); }
      lx[y*w+xx]=s/16f; }
    return new double[]{ Medir(lo,op,w,h), Medir(lx,op,w,h) }; }
}
"@
}
if ($names.Count -eq 0) { $names = Get-ChildItem $upscaled -Filter *.png | ForEach-Object Name }
$res = foreach ($n in $names) {
  $fo = Join-Path $original $n; $fx = Join-Path $upscaled $n
  if (-not (Test-Path $fo) -or -not (Test-Path $fx)) { continue }
  $d = [Detalle]::Comparar((Resolve-Path $fo).Path, (Resolve-Path $fx).Path)
  $r = if ($d[0] -gt 0.01) { $d[1] / $d[0] } else { 1.0 }
  [pscustomobject]@{ nombre = $n; original = [math]::Round($d[0],2); x4 = [math]::Round($d[1],2); ratio = [math]::Round($r,3) }
}
if ($csv) { $res | Export-Csv $csv -Delimiter ';' -NoTypeInformation -Encoding UTF8 }
$res
