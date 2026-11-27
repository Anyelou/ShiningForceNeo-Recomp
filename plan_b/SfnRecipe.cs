// Shining Force Neo PC: utilidades del "plan B" (generar el codigo del juego desde la ISO del jugador).
// Lo usan generar_desde_iso.ps1 (repositorio) y crear_recetas.ps1 (desarrollo). Codigo propio, GPL-3.0.
//
// Recetas: listas de operaciones "copiar de un fichero base" / "anadir bytes nuevos". Solo llevan posiciones y
// los bytes que son obra propia; el resto sale del ELF de la ISO o de lo que genera ps2_recomp a partir de el.
//   ops: u8 0, u32 desde, u32 largo   |   u8 1, u32 largo, bytes
//   SFNRUN01 (retoques del codigo generado): u32 n; por fichero: u16 largo + nombre ASCII, u64 fnvBase,
//            u64 fnvResultado, u32 nOps, ops (base = el fichero tal como lo genera ps2_recomp)
//   SFNVU101 (imagenes del VU1): u64 fnvElf, u32 n; por imagen: u32 huella FNV-1a 32, u32 nOps, ops (base = ELF)
// FNV-1a de 64 bits salvo la huella de las imagenes del VU1 (FNV-1a de 32, la que usa tools/vu1gen).
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

public static class SfnRecipe
{
    public const ulong Fnv0 = 14695981039346656037UL;
    public static ulong Fnv(byte[] d) { ulong h = Fnv0; foreach (byte b in d) { h ^= b; h *= 1099511628211UL; } return h; }
    public static uint Fnv32(byte[] d) { uint h = 2166136261u; foreach (byte b in d) { h ^= b; h *= 16777619u; } return h; }

    // ---------------- diff y aplicacion ----------------
    const int B = 16; // bloque minimo de coincidencia
    static ulong Clave(byte[] d, int p) { return BitConverter.ToUInt64(d, p) * 0x9E3779B97F4A7C15UL ^ BitConverter.ToUInt64(d, p + 8); }

    public class Op { public bool Copia; public int Desde, Largo; public byte[] Bytes; }

    public static List<Op> Diff(byte[] a, byte[] b)
    {
        var ops = new List<Op>();
        var idx = new Dictionary<ulong, int>(); var sig = new int[a.Length / 4 + 1];
        for (int p = 0; p + B <= a.Length; p += 4) { ulong k = Clave(a, p); int ant; sig[p / 4] = idx.TryGetValue(k, out ant) ? ant : -1; idx[k] = p; }
        int lit = 0, q = 0, prevFin = -1;
        while (q + B <= b.Length)
        {
            int mejor = -1, mejorLen = 0;
            if (prevFin >= 0)
            {
                int d = prevFin + (q - lit);
                if (d >= 0 && d + B <= a.Length) { int L = 0; while (q + L < b.Length && d + L < a.Length && a[d + L] == b[q + L]) L++; if (L >= B) { mejor = d; mejorLen = L; } }
            }
            int c; int vueltas = 0;
            if (idx.TryGetValue(Clave(b, q), out c))
                for (; c >= 0 && vueltas < 32; c = sig[c / 4], vueltas++)
                {
                    int L = 0; while (q + L < b.Length && c + L < a.Length && a[c + L] == b[q + L]) L++;
                    if (L > mejorLen) { mejor = c; mejorLen = L; }
                }
            if (mejorLen < B) { q++; continue; }
            int atras = 0; while (q - atras > lit && mejor - atras > 0 && a[mejor - atras - 1] == b[q - atras - 1]) atras++;
            int ini = q - atras, desde = mejor - atras, len = mejorLen + atras;
            if (ini > lit) { var t = new byte[ini - lit]; Array.Copy(b, lit, t, 0, t.Length); ops.Add(new Op { Bytes = t }); }
            ops.Add(new Op { Copia = true, Desde = desde, Largo = len });
            q = ini + len; lit = q; prevFin = desde + len;
        }
        if (lit < b.Length) { var t = new byte[b.Length - lit]; Array.Copy(b, lit, t, 0, t.Length); ops.Add(new Op { Bytes = t }); }
        return ops;
    }

    public static byte[] Aplicar(byte[] a, List<Op> ops)
    {
        var m = new MemoryStream();
        foreach (var o in ops)
        {
            if (o.Copia) { if (o.Desde < 0 || (long)o.Desde + o.Largo > a.Length) throw new Exception("receta: copia fuera del fichero base"); m.Write(a, o.Desde, o.Largo); }
            else m.Write(o.Bytes, 0, o.Bytes.Length);
        }
        return m.ToArray();
    }

    public static long Literales(List<Op> ops) { long n = 0; foreach (var o in ops) if (!o.Copia) n += o.Bytes.Length; return n; }

    static void EscribirOps(BinaryWriter w, List<Op> ops)
    {
        w.Write((uint)ops.Count);
        foreach (var o in ops)
        {
            if (o.Copia) { w.Write((byte)0); w.Write((uint)o.Desde); w.Write((uint)o.Largo); }
            else { w.Write((byte)1); w.Write((uint)o.Bytes.Length); w.Write(o.Bytes); }
        }
    }

    static List<Op> LeerOps(BinaryReader r)
    {
        uint n = r.ReadUInt32(); var ops = new List<Op>((int)n);
        for (uint i = 0; i < n; i++)
        {
            byte t = r.ReadByte();
            if (t == 0) ops.Add(new Op { Copia = true, Desde = (int)r.ReadUInt32(), Largo = (int)r.ReadUInt32() });
            else if (t == 1) { int l = (int)r.ReadUInt32(); ops.Add(new Op { Bytes = r.ReadBytes(l) }); }
            else throw new Exception("receta: operacion desconocida");
        }
        return ops;
    }

    static void Cabecera(BinaryReader r, string magia) { if (Encoding.ASCII.GetString(r.ReadBytes(8)) != magia) throw new Exception("receta: no es " + magia); }

    // ---------------- retoques del codigo generado (SFNRUN01) ----------------
    // pares: nombre -> (base generada, resultado retocado)
    public static string CreateTweaks(string salida, List<string> nombres, List<byte[]> bases, List<byte[]> nuevos)
    {
        var ms = new MemoryStream(); var w = new BinaryWriter(ms);
        w.Write(Encoding.ASCII.GetBytes("SFNRUN01")); w.Write((uint)nombres.Count);
        var sb = new StringBuilder();
        for (int i = 0; i < nombres.Count; i++)
        {
            var ops = Diff(bases[i], nuevos[i]);
            var r = Aplicar(bases[i], ops);
            if (Fnv(r) != Fnv(nuevos[i])) throw new Exception("el diff no reconstruye " + nombres[i]);
            var nb = Encoding.ASCII.GetBytes(nombres[i]);
            w.Write((ushort)nb.Length); w.Write(nb); w.Write(Fnv(bases[i])); w.Write(Fnv(nuevos[i]));
            EscribirOps(w, ops);
            sb.AppendLine(string.Format("  {0}: {1} operaciones, {2} bytes propios", nombres[i], ops.Count, Literales(ops)));
        }
        w.Flush(); File.WriteAllBytes(salida, ms.ToArray());
        return sb.ToString();
    }

    // Aplica los retoques sobre la carpeta del codigo generado (en el sitio). Devuelve un resumen.
    public static string ApplyTweaks(string receta, string carpeta)
    {
        var sb = new StringBuilder();
        using (var r = new BinaryReader(File.OpenRead(receta)))
        {
            Cabecera(r, "SFNRUN01"); uint n = r.ReadUInt32();
            for (uint i = 0; i < n; i++)
            {
                string nombre = Encoding.ASCII.GetString(r.ReadBytes(r.ReadUInt16()));
                ulong hBase = r.ReadUInt64(), hNuevo = r.ReadUInt64(); var ops = LeerOps(r);
                string ruta = Path.Combine(carpeta, nombre);
                var a = File.ReadAllBytes(ruta);
                ulong h = Fnv(a);
                if (h == hNuevo) { sb.AppendLine("  " + nombre + ": ya estaba retocado"); continue; }
                if (h != hBase) throw new Exception(nombre + ": el codigo generado no es el esperado (otra version de ps2_recomp o de la configuracion)");
                var res = Aplicar(a, ops);
                if (Fnv(res) != hNuevo) throw new Exception(nombre + ": el resultado del retoque no coincide");
                File.WriteAllBytes(ruta, res);
                sb.AppendLine("  " + nombre + ": retocado");
            }
        }
        return sb.ToString();
    }

    // ---------------- imagenes del VU1 (SFNVU101) ----------------
    public static string CreateVu1(string salida, byte[] elf, List<byte[]> imagenes)
    {
        var ms = new MemoryStream(); var w = new BinaryWriter(ms);
        w.Write(Encoding.ASCII.GetBytes("SFNVU101")); w.Write(Fnv(elf)); w.Write((uint)imagenes.Count);
        long lit = 0; int nops = 0;
        foreach (var img in imagenes)
        {
            var ops = Diff(elf, img);
            if (Fnv(Aplicar(elf, ops)) != Fnv(img)) throw new Exception("el diff no reconstruye una imagen del VU1");
            w.Write(Fnv32(img)); EscribirOps(w, ops);
            lit += Literales(ops); nops += ops.Count;
        }
        w.Flush(); File.WriteAllBytes(salida, ms.ToArray());
        return string.Format("{0} imagenes, {1} operaciones, {2} bytes propios (relleno entre trozos), receta de {3} bytes", imagenes.Count, nops, lit, ms.Length);
    }

    // Escribe las imagenes en la carpeta (vu1code_<huella>.bin, en el orden de la receta) y devuelve sus rutas.
    public static string[] ApplyVu1(string receta, byte[] elf, string carpeta)
    {
        var rutas = new List<string>();
        using (var r = new BinaryReader(File.OpenRead(receta)))
        {
            Cabecera(r, "SFNVU101");
            if (r.ReadUInt64() != Fnv(elf)) throw new Exception("la receta del VU1 es para otro ELF");
            uint n = r.ReadUInt32();
            Directory.CreateDirectory(carpeta);
            for (uint i = 0; i < n; i++)
            {
                uint h = r.ReadUInt32(); var img = Aplicar(elf, LeerOps(r));
                if (img.Length != 16384 || Fnv32(img) != h) throw new Exception(string.Format("imagen del VU1 {0:x} incorrecta", h));
                string ruta = Path.Combine(carpeta, string.Format("vu1code_{0:x}.bin", h)); // mismo nombre que en desarrollo
                File.WriteAllBytes(ruta, img); rutas.Add(ruta);
            }
        }
        return rutas.ToArray();
    }

    // ---------------- lectura de la ISO (ISO 9660, solo el directorio raiz) ----------------
    // Imagenes de 2048 bytes por sector o de 2352 (datos en +16 en modo 1, +24 en modo 2 forma 1).
    public static byte[] ReadFromIso(string iso, string nombre)
    {
        using (var f = File.OpenRead(iso))
        {
            int tam = 2048, desp = 0; bool ok = false;
            foreach (var m in new[] { new[] { 2048, 0 }, new[] { 2352, 24 }, new[] { 2352, 16 } })
            {
                var cab = Sector(f, 16, m[0], m[1]);
                if (cab[0] == 1 && Encoding.ASCII.GetString(cab, 1, 5) == "CD001") { tam = m[0]; desp = m[1]; ok = true; break; }
            }
            if (!ok) throw new Exception("no es una imagen ISO 9660");
            var pvd = Sector(f, 16, tam, desp);
            uint raizLba = BitConverter.ToUInt32(pvd, 156 + 2), raizTam = BitConverter.ToUInt32(pvd, 156 + 10);
            for (uint s = 0; s < (raizTam + 2047) / 2048; s++)
            {
                var d = Sector(f, raizLba + s, tam, desp);
                for (int p = 0; p < 2048 && d[p] != 0; p += d[p])
                {
                    int ln = d[p + 32]; string n = Encoding.ASCII.GetString(d, p + 33, ln);
                    int pc = n.IndexOf(';'); if (pc >= 0) n = n.Substring(0, pc);
                    if (!string.Equals(n, nombre, StringComparison.OrdinalIgnoreCase)) continue;
                    uint lba = BitConverter.ToUInt32(d, p + 2), len = BitConverter.ToUInt32(d, p + 10);
                    var res = new byte[len];
                    for (uint k = 0; k * 2048 < len; k++)
                    {
                        var sec = Sector(f, lba + k, tam, desp);
                        Array.Copy(sec, 0, res, k * 2048, (int)Math.Min(2048, len - k * 2048));
                    }
                    return res;
                }
            }
            throw new Exception(nombre + " no esta en la raiz de la ISO");
        }
    }

    static byte[] Sector(FileStream f, uint lba, int tam, int desp)
    {
        var b = new byte[2048]; f.Position = (long)lba * tam + desp; int l = 0;
        while (l < 2048) { int r = f.Read(b, l, 2048 - l); if (r <= 0) throw new Exception("la ISO se acaba antes de tiempo"); l += r; }
        return b;
    }
}
