param([string]$dir, [string]$out, [string]$only = "", [int]$modeT4 = 2, [int]$modeT8 = 2)
# Extrae todas las texturas PXTB (sueltas o dentro de NlBinary) a PNG, sin repetir (clave = hash datos + hash paleta).
Add-Type -AssemblyName System.Drawing
$src = @"
using System; using System.IO; using System.Text; using System.Collections.Generic; using System.Drawing; using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class PxExtraer {
  static readonly int[,] B8 = {{0,1,4,5,16,17,20,21},{2,3,6,7,18,19,22,23},{8,9,12,13,24,25,28,29},{10,11,14,15,26,27,30,31}};
  static readonly int[,] C8 = {
    {0,4,16,20,32,36,48,52,2,6,18,22,34,38,50,54},{8,12,24,28,40,44,56,60,10,14,26,30,42,46,58,62},
    {33,37,49,53,1,5,17,21,35,39,51,55,3,7,19,23},{41,45,57,61,9,13,25,29,43,47,59,63,11,15,27,31},
    {96,100,112,116,64,68,80,84,98,102,114,118,66,70,82,86},{104,108,120,124,72,76,88,92,106,110,122,126,74,78,90,94},
    {65,69,81,85,97,101,113,117,67,71,83,87,99,103,115,119},{73,77,89,93,105,109,121,125,75,79,91,95,107,111,123,127},
    {128,132,144,148,160,164,176,180,130,134,146,150,162,166,178,182},{136,140,152,156,168,172,184,188,138,142,154,158,170,174,186,190},
    {161,165,177,181,129,133,145,149,163,167,179,183,131,135,147,151},{169,173,185,189,137,141,153,157,171,175,187,191,139,143,155,159},
    {224,228,240,244,192,196,208,212,226,230,242,246,194,198,210,214},{232,236,248,252,200,204,216,220,234,238,250,254,202,206,218,222},
    {193,197,209,213,225,229,241,245,195,199,211,215,227,231,243,247},{201,205,217,221,233,237,249,253,203,207,219,223,235,239,251,255}};
  static readonly int[,] B4 = {{0,2,8,10},{1,3,9,11},{4,6,12,14},{5,7,13,15},{16,18,24,26},{17,19,25,27},{20,22,28,30},{21,23,29,31}};
  static readonly int[,] C4 = {
    {0,8,32,40,64,72,96,104,2,10,34,42,66,74,98,106,4,12,36,44,68,76,100,108,6,14,38,46,70,78,102,110},
    {16,24,48,56,80,88,112,120,18,26,50,58,82,90,114,122,20,28,52,60,84,92,116,124,22,30,54,62,86,94,118,126},
    {65,73,97,105,1,9,33,41,67,75,99,107,3,11,35,43,69,77,101,109,5,13,37,45,71,79,103,111,7,15,39,47},
    {81,89,113,121,17,25,49,57,83,91,115,123,19,27,51,59,85,93,117,125,21,29,53,61,87,95,119,127,23,31,55,63},
    {192,200,224,232,128,136,160,168,194,202,226,234,130,138,162,170,196,204,228,236,132,140,164,172,198,206,230,238,134,142,166,174},
    {208,216,240,248,144,152,176,184,210,218,242,250,146,154,178,186,212,220,244,252,148,156,180,188,214,222,246,254,150,158,182,190},
    {129,137,161,169,193,201,225,233,131,139,163,171,195,203,227,235,133,141,165,173,197,205,229,237,135,143,167,175,199,207,231,239},
    {145,153,177,185,209,217,241,249,147,155,179,187,211,219,243,251,149,157,181,189,213,221,245,253,151,159,183,191,215,223,247,255},
    {256,264,288,296,320,328,352,360,258,266,290,298,322,330,354,362,260,268,292,300,324,332,356,364,262,270,294,302,326,334,358,366},
    {272,280,304,312,336,344,368,376,274,282,306,314,338,346,370,378,276,284,308,316,340,348,372,380,278,286,310,318,342,350,374,382},
    {321,329,353,361,257,265,289,297,323,331,355,363,259,267,291,299,325,333,357,365,261,269,293,301,327,335,359,367,263,271,295,303},
    {337,345,369,377,273,281,305,313,339,347,371,379,275,283,307,315,341,349,373,381,277,285,309,317,343,351,375,383,279,287,311,319},
    {448,456,480,488,384,392,416,424,450,458,482,490,386,394,418,426,452,460,484,492,388,396,420,428,454,462,486,494,390,398,422,430},
    {464,472,496,504,400,408,432,440,466,474,498,506,402,410,434,442,468,476,500,508,404,412,436,444,470,478,502,510,406,414,438,446},
    {385,393,417,425,449,457,481,489,387,395,419,427,451,459,483,491,389,397,421,429,453,461,485,493,391,399,423,431,455,463,487,495},
    {401,409,433,441,465,473,497,505,403,411,435,443,467,475,499,507,405,413,437,445,469,477,501,509,407,415,439,447,471,479,503,511}};
  static readonly int[,] B32 = {{0,1,4,5,16,17,20,21},{2,3,6,7,18,19,22,23},{8,9,12,13,24,25,28,29},{10,11,14,15,26,27,30,31}};
  static readonly int[,] C32 = {{0,1,4,5,8,9,12,13},{2,3,6,7,10,11,14,15},{16,17,20,21,24,25,28,29},{18,19,22,23,26,27,30,31},
    {32,33,36,37,40,41,44,45},{34,35,38,39,42,43,46,47},{48,49,52,53,56,57,60,61},{50,51,54,55,58,59,62,63}};
  static int[] inv32;
  static void Init(){ if(inv32!=null) return; inv32=new int[2048];
    for(int y=0;y<32;y++) for(int x=0;x<64;x++){ inv32[B32[y>>3,x>>3]*64+C32[y&7,x&7]]=y*64+x; } }
  // Byte (desde el principio de los datos) de una direccion de pagina A, si la imagen se subio como CT32 lineal.
  static int ViaC32(int page, int A, int pw, int cw) {
    int c = inv32[A >> 2]; int X = (page % pw) * 64 + (c & 63), Y = (page / pw) * 32 + (c >> 6);
    return (Y * cw + X) * 4 + (A & 3);
  }
  static int IdxT8(byte[] d, int off, int x, int y, int w, int modo) {
    if (modo == 0) return d[off + y * w + x];
    int pw = Math.Max(1, w / 128), page = (y >> 6) * pw + (x >> 7), px = x & 127, py = y & 63;
    int A = B8[py >> 4, px >> 4] * 256 + C8[py & 15, px & 15];
    return d[off + ViaC32(page, A, pw, Math.Min(pw * 64, w / 2))];
  }
  static int IdxT4(byte[] d, int off, int x, int y, int w, int modo) {
    if (modo == 0) { int i = y * w + x; return (d[off + (i >> 1)] >> ((i & 1) * 4)) & 15; }
    int pw = Math.Max(1, w / 128), page = (y >> 7) * pw + (x >> 7), px = x & 127, py = y & 127;
    int N = B4[py >> 4, px >> 5] * 512 + C4[py & 15, px & 31]; // en nibbles dentro de la pagina
    int b = ViaC32(page, N >> 1, pw, Math.Min(pw * 64, w / 2));
    return (d[off + b] >> ((N & 1) * 4)) & 15;
  }
  static int Csm1(int i){ return (i & 0xE7) | ((i & 8) << 1) | ((i & 16) >> 1); }
  static ulong Fnv(byte[] d, int off, int len, ulong h) { for (int j=0;j<len;j++){ h^=d[off+j]; h*=1099511628211UL; } return h; }

  public static string Run(string dir, string outDir, string solo, int modoT4, int modoT8) {
    Init(); Directory.CreateDirectory(outDir);
    var hechos = new Dictionary<string,string>(); var idx = new StringBuilder(); var log = new StringBuilder();
    idx.AppendLine("clave;png;archivo;bloque;nombre;psm;ancho;alto;hash_datos;hash_paleta;bytes_datos;palN");
    var magic = Encoding.ASCII.GetBytes("PXTB0001");
    int nTex=0, nPng=0, nSalt=0;
    foreach (var f in Directory.GetFiles(dir, solo.Length>0 ? solo : "*.bin")) {
      var d = File.ReadAllBytes(f);
      for (int o = 0; o + 16 <= d.Length; o += 16) {
        bool m = true; for (int k=0;k<8;k++) if (d[o+k]!=magic[k]) { m=false; break; }
        if (!m) continue;
        int n = BitConverter.ToInt32(d,o+8), es = BitConverter.ToInt32(d,o+12);
        for (int i=0;i<n;i++){
          try {
          int e=o+16+i*es; int desc=o+BitConverter.ToInt32(d,e); int pald=o+BitConverter.ToInt32(d,e+4);
          string name=Encoding.ASCII.GetString(d,desc,16).Split('\0')[0];
          // 20-11: log2(alto) en el nibble bajo y log2(ancho) en el alto (comprobado en el juego con texturas no cuadradas:
          // obj02_16 se usa como 64x32 y se sube como CT32 32x16).
          int psm=d[desc+16]; int lh=d[desc+18]&15, lw=d[desc+18]>>4; int w=1<<lw, h=1<<lh;
          int off=o+BitConverter.ToInt32(d,desc+24);
          int bpp = psm==0x13||psm==0x1b?8: psm==0x14||psm==0x24||psm==0x2c?4: psm==0x00?32: psm==0x01?24: 0;
          if (bpp==0) { log.AppendLine("formato no soportado "+psm.ToString("x")+" "+name); continue; }
          int sz = w*h*bpp/8;
          int ncol = bpp==8?256: bpp==4?16: 0;
          int pal = ncol>0 ? o+BitConverter.ToInt32(d,pald+24) : 0;
          ulong hd = Fnv(d, off, sz, 14695981039346656037UL);
          int ptipo = ncol>0 ? BitConverter.ToUInt16(d, pald+16) : 0;
          int pes = ptipo==1?3: ptipo==2?2: 4;
          ulong hp = ncol>0 ? Fnv(d, pal, ncol*pes, 14695981039346656037UL) : 0;
          string clave = hd.ToString("x16")+"_"+hp.ToString("x16");
          nTex++;
          string png;
          if (!hechos.TryGetValue(clave, out png)) {
            png = name.Replace('/', '_').Replace('\\','_') + "_" + clave.Substring(0,8) + clave.Substring(17,4) + ".png";
            var bmp=new Bitmap(w,h,PixelFormat.Format32bppArgb);
            var bd = bmp.LockBits(new Rectangle(0,0,w,h), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb);
            var px = new int[w*h];
            for(int y=0;y<h;y++) for(int x=0;x<w;x++){
              int r,g,b,a;
              if (bpp==8 || bpp==4) {
                int ix = bpp==8 ? IdxT8(d,off,x,y,w, psm==0x13?modoT8:0) : IdxT4(d,off,x,y,w, psm==0x14?modoT4:0);
                int p = pal + (bpp==8?Csm1(ix):ix)*pes;
                if (pes==4) { r=d[p]; g=d[p+1]; b=d[p+2]; a=Math.Min(255, d[p+3]*2); }
                else if (pes==3) { r=d[p]; g=d[p+1]; b=d[p+2]; a=(r|g|b)==0?0:255; }
                // 16 bits: el GS saca el alfa de TEXA segun el bit 15. Se guarda en tres niveles que el juego vuelve a
                // convertir con TEXA (texelTexHd): 0 = color 0000, 128 = bit apagado, 255 = bit encendido.
                else { int v=d[p]|(d[p+1]<<8); r=(v&31)<<3; g=((v>>5)&31)<<3; b=((v>>10)&31)<<3; a=(v>>15)!=0?255: (v&0x7fff)!=0?128:0; }
              } else if (bpp==32) { int p=off+(y*w+x)*4; r=d[p]; g=d[p+1]; b=d[p+2]; a=Math.Min(255,d[p+3]*2); }
              else { int p=off+(y*w+x)*3; r=d[p]; g=d[p+1]; b=d[p+2]; a=(r|g|b)==0?0:255; } // como la paleta de 24 bits
              px[y*w+x] = (a<<24)|(r<<16)|(g<<8)|b;
            }
            Marshal.Copy(px, 0, bd.Scan0, px.Length); bmp.UnlockBits(bd);
            bmp.Save(Path.Combine(outDir, png), ImageFormat.Png); bmp.Dispose();
            hechos[clave] = png; nPng++;
          } else nSalt++;
          idx.AppendLine(clave+";"+png+";"+Path.GetFileName(f)+";"+o.ToString("x")+";"+name+";"+psm.ToString("x2")+";"+w+";"+h+";"+hd.ToString("x16")+";"+hp.ToString("x16")+";"+sz+";pal"+ptipo);
          } catch (Exception ex) { log.AppendLine("ERROR "+Path.GetFileName(f)+" @"+o.ToString("x")+" #"+i+": "+ex.Message); }
        }
      }
    }
    File.WriteAllText(Path.Combine(outDir, "indice.csv"), idx.ToString());
    return "texturas="+nTex+" png="+nPng+" repetidas="+nSalt+"\n"+log.ToString();
  }
}
"@
Add-Type -TypeDefinition $src -Language CSharp -ReferencedAssemblies System.Drawing
[PxExtraer]::Run($dir, $out, $only, $modeT4, $modeT8)
