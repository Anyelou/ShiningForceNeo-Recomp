// Shining Force Neo (PC) - builds voices_jp\ from the player's own copy of the Japanese version (ISO image or folder).
// Compiled on the player's PC by extract_voices.ps1 (Add-Type). It only reads the two copies of the game.
//
//   voices.bin   the Japanese voices (ADX), one after another, each one starting at a multiple of 2048 bytes
//   banks.bin    the sound banks with the characters' battle shouts ("ps2_DTPK" blocks inside DIRIMAGE.DAT)
//   video_NN.adx the soundtrack of the videos with dialogue
//   voices.idx   "SFNVOICE", u32 version, u32 voices, u32 banks, u32 0, then
//                voices: u32 entry of the USA SFBGM.AFS, u32 first sector in voices.bin, u32 bytes, u32 flags
//                        (1 = this line has no voice in the Japanese version: it plays as silence)
//                banks:  u32 entry of DIRIMAGE.DAT, u32 offset in the USA entry, u32 USA bytes, u32 Japanese bytes,
//                        u32 offset in banks.bin, u32 FNV-1a of the USA bank,
//                        u32 offset in banks.bin and u32 bytes of the bank's record: the USA bytes to look for in the
//                        previous entry (which shout goes with each action, and the bank's size), then the Japanese ones
//
// Both versions name every file of SFBGM.AFS, so the voices are matched by name (VMAX0053.adx), never by position.
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace Sfn
{
    public class VoicePackError : Exception { public VoicePackError(string m) : base(m) { } }

    // The files of one copy of the game: a folder or an ISO 9660 image (2048 or 2352 bytes per sector).
    public class GameCopy : IDisposable
    {
        readonly string dir;
        readonly Dictionary<string, FileStream> open = new Dictionary<string, FileStream>();
        readonly FileStream iso;
        readonly int sector = 2048, head = 0;
        readonly Dictionary<string, uint[]> files = new Dictionary<string, uint[]>();   // name -> first sector, size

        public GameCopy(string path)
        {
            if (Directory.Exists(path)) { dir = path; return; }
            if (!File.Exists(path)) throw new FileNotFoundException(path);
            if (string.Equals(Path.GetExtension(path), ".afs", StringComparison.OrdinalIgnoreCase)) { dir = Path.GetDirectoryName(Path.GetFullPath(path)); return; }
            iso = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1 << 16);
            int[][] formats = { new[] { 2048, 0 }, new[] { 2352, 24 }, new[] { 2352, 16 } };
            byte[] pvd = new byte[2048];
            foreach (int[] f in formats)
            {
                sector = f[0]; head = f[1];
                if (ReadIso(16, 0, pvd, 0, 2048) == 2048 && pvd[0] == 1 && Encoding.ASCII.GetString(pvd, 1, 5) == "CD001")
                {
                    uint lba = BitConverter.ToUInt32(pvd, 158), size = BitConverter.ToUInt32(pvd, 166);
                    if (size == 0 || size > (1u << 20)) return;
                    byte[] d = new byte[size];
                    ReadIso(lba, 0, d, 0, d.Length);
                    for (int p = 0; p < d.Length;)
                    {
                        int len = d[p];
                        if (len == 0) { p = (p / 2048 + 1) * 2048; continue; }
                        if (p + 33 > d.Length || p + len > d.Length) break;
                        int nl = d[p + 32];
                        if ((d[p + 25] & 2) == 0 && nl > 0 && p + 33 + nl <= d.Length)
                        {
                            string n = Encoding.ASCII.GetString(d, p + 33, nl).Split(';')[0].ToUpperInvariant();
                            files[n] = new[] { BitConverter.ToUInt32(d, p + 2), BitConverter.ToUInt32(d, p + 10) };
                        }
                        p += len;
                    }
                    return;
                }
            }
        }

        int ReadIso(long lba, long from, byte[] dst, int at, int n)
        {
            if (sector == 2048)
            {
                iso.Position = lba * 2048 + from;
                int got = 0;
                while (got < n) { int r = iso.Read(dst, at + got, n - got); if (r <= 0) break; got += r; }
                return got;
            }
            int done = 0;
            long s = lba + from / 2048; int inside = (int)(from % 2048);
            while (done < n)
            {
                iso.Position = s * sector + head + inside;
                int k = Math.Min(n - done, 2048 - inside), got = 0;
                while (got < k) { int r = iso.Read(dst, at + done + got, k - got); if (r <= 0) return done + got; got += r; }
                done += k; s++; inside = 0;
            }
            return done;
        }

        public bool Has(string name) { return dir != null ? File.Exists(Path.Combine(dir, name)) : files.ContainsKey(name); }
        public long Size(string name) { return dir != null ? new FileInfo(Path.Combine(dir, name)).Length : files[name][1]; }
        public string[] Names()
        {
            List<string> r = new List<string>();
            if (dir != null) foreach (string f in Directory.GetFiles(dir)) r.Add(Path.GetFileName(f).ToUpperInvariant());
            else r.AddRange(files.Keys);
            return r.ToArray();
        }
        // Reads n bytes or fails.
        public byte[] Read(string name, long from, int n)
        {
            byte[] b = new byte[n];
            int got = 0;
            if (dir != null)
            {
                FileStream f;
                if (!open.TryGetValue(name, out f)) open[name] = f = new FileStream(Path.Combine(dir, name), FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1 << 16);
                f.Position = from;
                while (got < n) { int r = f.Read(b, got, n - got); if (r <= 0) break; got += r; }
            }
            else if (files.ContainsKey(name) && from + n <= files[name][1]) got = ReadIso(files[name][0], from, b, 0, n);
            if (got != n) throw new EndOfStreamException(name);
            return b;
        }
        public void Dispose() { if (iso != null) iso.Dispose(); foreach (FileStream f in open.Values) f.Dispose(); }
    }

    public class AfsIndex
    {
        public uint[] Offset, Bytes;
        public string[] Name;
        public Dictionary<string, int> ByName = new Dictionary<string, int>();
        public AfsIndex(GameCopy g)
        {
            byte[] h = g.Read("SFBGM.AFS", 0, 8);
            uint n = BitConverter.ToUInt32(h, 4);
            if (h[0] != 'A' || h[1] != 'F' || h[2] != 'S' || n < 100 || n > 20000) throw new InvalidDataException("AFS");
            byte[] t = g.Read("SFBGM.AFS", 8, (int)(n + 1) * 8);
            uint no = BitConverter.ToUInt32(t, (int)n * 8), ns = BitConverter.ToUInt32(t, (int)n * 8 + 4);
            if (ns < n * 48) throw new InvalidDataException("AFS names");
            byte[] names = g.Read("SFBGM.AFS", no, (int)n * 48);
            Offset = new uint[n]; Bytes = new uint[n]; Name = new string[n];
            for (int i = 0; i < n; i++)
            {
                Offset[i] = BitConverter.ToUInt32(t, i * 8); Bytes[i] = BitConverter.ToUInt32(t, i * 8 + 4);
                int l = 0; while (l < 32 && names[i * 48 + l] != 0) l++;
                Name[i] = Encoding.ASCII.GetString(names, i * 48, l).ToLowerInvariant();
                ByName[Name[i]] = i;
            }
        }
        // Voices are V<character><number>.adx; VSE<number> are sound effects, the same in both versions.
        public bool IsVoice(int i) { return Name[i].StartsWith("v") && !Name[i].StartsWith("vse") && Name[i].EndsWith(".adx"); }
    }

    public static class VoicePack
    {
        // Videos with dialogue. The opening (0) and the credits (15) are edited differently in each version, and the rest
        // sound the same in both.
        static readonly int[] Videos = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 13, 14, 16 };
        // Entries of DIRIMAGE.DAT whose sound banks hold spoken shouts.
        static readonly int[] BankEntries = { 785, 817, 883, 909, 921, 941, 943, 987, 1005, 1009, 1011, 1029, 1039, 1135, 1145, 1579, 1597,
            1635, 1637, 1640, 1642, 1645, 1647, 1650, 1652, 1655, 1657, 1660, 1662, 1665, 1667, 1670, 1672, 1675, 1677, 1685, 1687, 1689 };

        static string T(bool es, string en, string sp) { return es ? sp : en; }

        static uint Fnv(byte[] d, int at, int n)
        {
            uint h = 2166136261;
            for (int i = 0; i < n; i++) h = unchecked((h ^ d[at + i]) * 16777619);
            return h;
        }

        // Checks that the copy is the Japanese version. Returns its executable's name.
        static string Check(GameCopy jp, bool es)
        {
            if (!jp.Has("SYSTEM.CNF") || !jp.Has("SFBGM.AFS") || !jp.Has("DIRIMAGE.DAT") || !jp.Has("DIRINFO.BIN"))
            {
                if (jp.Has("SFBGM.AFS")) throw new VoicePackError(T(es, "The copy is incomplete: SYSTEM.CNF, SFBGM.AFS, DIRIMAGE.DAT and DIRINFO.BIN are needed.", "La copia está incompleta: hacen falta SYSTEM.CNF, SFBGM.AFS, DIRIMAGE.DAT y DIRINFO.BIN."));
                throw new VoicePackError(T(es, "It is not a copy of Shining Force Neo.", "No es una copia de Shining Force Neo."));
            }
            string cnf = Encoding.ASCII.GetString(jp.Read("SYSTEM.CNF", 0, (int)Math.Min(4096, jp.Size("SYSTEM.CNF"))));
            int p = cnf.IndexOf("cdrom0:", StringComparison.OrdinalIgnoreCase);
            string id = p < 0 ? "?" : cnf.Substring(p + 7).TrimStart('\\').Split(';', '\r', '\n')[0].Trim();
            if (id.ToUpperInvariant().StartsWith("SLUS"))
                throw new VoicePackError(T(es, "This is the USA version (" + id + "). Choose your copy of the Japanese version.", "Esta es la versión de EE. UU. (" + id + "). Elige tu copia de la versión japonesa."));
            return id;
        }

        public static string Build(string source, string gameDir, string outDir, bool es, Action<double, string> progress)
        {
            string reading = T(es, "Checking the Japanese copy...", "Comprobando la copia japonesa...");
            progress(0.01, reading);
            GameCopy jp = null, us = null;
            try
            {
                try { jp = new GameCopy(source); }
                catch (Exception) { throw new VoicePackError(T(es, "The Japanese copy cannot be opened.", "No se puede abrir la copia japonesa.")); }
                if (jp.Names().Length == 0) throw new VoicePackError(T(es, "The file is not an ISO disc image.", "El fichero no es una imagen de disco ISO."));
                string id = Check(jp, es);
                us = new GameCopy(gameDir);
                AfsIndex ju, uu;
                try { ju = new AfsIndex(jp); uu = new AfsIndex(us); }
                catch (EndOfStreamException) { throw new VoicePackError(T(es, "The Japanese copy is damaged or incomplete (SFBGM.AFS).", "La copia japonesa está dañada o incompleta (SFBGM.AFS).")); }
                catch (InvalidDataException) { throw new VoicePackError(T(es, "It is another version of the game: the voices cannot be matched.", "Es otra versión del juego: las voces no se pueden emparejar.")); }

                // Voices found in both, by name.
                int common = 0, sameSize = 0;
                for (int i = 0; i < uu.Name.Length; i++)
                {
                    int j;
                    if (!uu.IsVoice(i) || !ju.ByName.TryGetValue(uu.Name[i], out j)) continue;
                    common++;
                    if (ju.Bytes[j] == uu.Bytes[i]) sameSize++;
                }
                if (common < 4000) throw new VoicePackError(T(es, "It is another version of the game: the voices cannot be matched.", "Es otra versión del juego: las voces no se pueden emparejar."));
                if (sameSize > common / 2) throw new VoicePackError(T(es, "This copy has the English voices. Choose your copy of the Japanese version.", "Esta copia lleva las voces en inglés. Elige tu copia de la versión japonesa."));
                Console.WriteLine(T(es, "Japanese version ", "Versión japonesa ") + id + ": " + common + T(es, " matching voices.", " voces emparejadas."));

                Directory.CreateDirectory(outDir);
                try
                {
                    DriveInfo di = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(outDir)));
                    if (di.AvailableFreeSpace < 600L << 20) throw new VoicePackError(T(es, "Not enough free space: 600 MB are needed.", "No hay espacio suficiente: hacen falta 600 MB."));
                }
                catch (ArgumentException) { }   // network path: no check

                MemoryStream voices = new MemoryStream();
                BinaryWriter vw = new BinaryWriter(voices);
                int nVoices = 0, nSpoken = 0, nSilent = 0, nSkipped = 0;
                string bin = Path.Combine(outDir, "voices.bin"), banksBin = Path.Combine(outDir, "banks.bin"), idx = Path.Combine(outDir, "voices.idx");
                DateTime last = DateTime.MinValue;
                using (FileStream o = new FileStream(bin + ".partial", FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20))
                {
                    byte[] zero = new byte[2048];
                    int total = 0, done = 0;
                    for (int i = 0; i < uu.Name.Length; i++) if (uu.IsVoice(i)) total++;
                    for (int i = 0; i < uu.Name.Length; i++)
                    {
                        if (!uu.IsVoice(i)) continue;
                        done++;
                        if ((DateTime.Now - last).TotalMilliseconds > 300)
                        {
                            last = DateTime.Now;
                            progress(0.02 + 0.45 * done / total, T(es, "Extracting the voices: ", "Extrayendo las voces: ") + done + " / " + total);
                        }
                        int j;
                        if (!ju.ByName.TryGetValue(uu.Name[i], out j))
                        {
                            vw.Write((uint)i); vw.Write(0u); vw.Write(0u); vw.Write(1u);
                            nVoices++; nSilent++;
                            continue;
                        }
                        byte[] d = jp.Read("SFBGM.AFS", ju.Offset[j], (int)ju.Bytes[j]);
                        byte[] h = us.Read("SFBGM.AFS", uu.Offset[i], 16);
                        // Same format (block, channels and sample rate), or the English one is kept.
                        bool ok = d.Length > 40 && d[0] == 0x80 && d[1] == 0 && h[0] == 0x80;
                        for (int k = 4; ok && k < 12; k++) ok = d[k] == h[k];
                        if (!ok) { nSkipped++; continue; }
                        vw.Write((uint)i); vw.Write((uint)(o.Position / 2048)); vw.Write((uint)d.Length); vw.Write(0u);
                        o.Write(d, 0, d.Length);
                        int pad = (2048 - d.Length % 2048) % 2048;
                        o.Write(zero, 0, pad);
                        nVoices++; nSpoken++;
                    }
                }
                Console.WriteLine(T(es, "Voices: ", "Voces: ") + nSpoken + T(es, "; lines without a Japanese voice: ", "; frases sin voz en japonés: ") + nSilent +
                                  (nSkipped > 0 ? T(es, "; kept in English: ", "; se quedan en inglés: ") + nSkipped : "") + ".");

                // Soundtrack of the videos.
                long vt = 0, vd = 0; int nVideos = 0;
                foreach (int v in Videos) { int j; if (ju.ByName.TryGetValue(uu.Name[v], out j)) vt += ju.Bytes[j]; }
                foreach (int v in Videos)
                {
                    int j;
                    if (!ju.ByName.TryGetValue(uu.Name[v], out j)) continue;
                    string f = Path.Combine(outDir, string.Format("video_{0:D2}.adx", v));
                    bool ok;
                    using (FileStream o = new FileStream(f + ".partial", FileMode.Create, FileAccess.Write, FileShare.None, 1 << 18))
                    {
                        long d0 = vd; int num = nVideos + 1;
                        Demux(jp, ju.Offset[j], ju.Bytes[j], o, delegate(long d)
                        {
                            if ((DateTime.Now - last).TotalMilliseconds <= 300) return;
                            last = DateTime.Now;
                            progress(0.47 + 0.48 * (d0 + d) / vt, T(es, "Extracting the sound of the videos: ", "Extrayendo el sonido de los vídeos: ") + num + " / " + Videos.Length);
                        });
                        ok = o.Length > 4096;
                    }
                    vd += ju.Bytes[j];
                    if (ok) using (FileStream c = File.OpenRead(f + ".partial")) ok = c.ReadByte() == 0x80 && c.ReadByte() == 0;
                    if (!ok) { File.Delete(f + ".partial"); Console.WriteLine(T(es, "Video without usable sound: ", "Vídeo sin sonido utilizable: ") + v); continue; }
                    if (File.Exists(f)) File.Delete(f);
                    File.Move(f + ".partial", f);
                    nVideos++;
                }
                Console.WriteLine(T(es, "Videos: ", "Vídeos: ") + nVideos + ".");

                // Sound banks with the battle shouts.
                progress(0.95, T(es, "Extracting the battle shouts...", "Extrayendo los gritos de combate..."));
                MemoryStream banks = new MemoryStream();
                BinaryWriter bw = new BinaryWriter(banks);
                int nBanks = 0;
                byte[] di1 = us.Read("DIRINFO.BIN", 0, (int)us.Size("DIRINFO.BIN")), di2 = jp.Read("DIRINFO.BIN", 0, (int)jp.Size("DIRINFO.BIN"));
                using (FileStream o = new FileStream(banksBin + ".partial", FileMode.Create, FileAccess.Write))
                {
                    foreach (int e in BankEntries)
                    {
                        int at = 0x20 + 16 * e;
                        if (at + 16 > di1.Length || at + 16 > di2.Length) continue;
                        byte[] a = us.Read("DIRIMAGE.DAT", BitConverter.ToUInt32(di1, at + 8), (int)BitConverter.ToUInt32(di1, at + 12));
                        byte[] b = jp.Read("DIRIMAGE.DAT", BitConverter.ToUInt32(di2, at + 8), (int)BitConverter.ToUInt32(di2, at + 12));
                        List<int> pa = Banks(a), pb = Banks(b);
                        if (pa.Count != pb.Count) continue;
                        // Each entry goes with the previous one, which says which shout goes with each action. The order of
                        // the shouts changes between versions, so a bank is only used together with its record.
                        int ant = at - 16;
                        byte[] ia = us.Read("DIRIMAGE.DAT", BitConverter.ToUInt32(di1, ant + 8), (int)BitConverter.ToUInt32(di1, ant + 12));
                        byte[] ib = jp.Read("DIRIMAGE.DAT", BitConverter.ToUInt32(di2, ant + 8), (int)BitConverter.ToUInt32(di2, ant + 12));
                        List<byte[]> records = new List<byte[]>();
                        for (int k = 0; k < pa.Count && records != null; k++)
                        {
                            byte[] ra = null, rb = null;
                            int la = BitConverter.ToInt32(a, pa[k] + 12), lb = BitConverter.ToInt32(b, pb[k] + 12);
                            if (la == lb && Fnv(a, pa[k], la) == Fnv(b, pb[k], lb)) { records.Add(null); records.Add(null); }   // same bank
                            else if (Record(ia, a, pa[k], ib, b, pb[k], out ra, out rb)) { records.Add(ra); records.Add(rb); }
                            else records = null;
                        }
                        if (records == null) continue;
                        for (int k = 0; k < pa.Count; k++)
                        {
                            int na = BitConverter.ToInt32(a, pa[k] + 12), nb = BitConverter.ToInt32(b, pb[k] + 12);
                            uint ha = Fnv(a, pa[k], na);
                            if (na == nb && ha == Fnv(b, pb[k], nb)) continue;
                            bw.Write((uint)e); bw.Write((uint)pa[k]); bw.Write((uint)na); bw.Write((uint)nb); bw.Write((uint)o.Position); bw.Write(ha);
                            o.Write(b, pb[k], nb);
                            bw.Write((uint)o.Position); bw.Write((uint)records[2 * k].Length);
                            o.Write(records[2 * k], 0, records[2 * k].Length); o.Write(records[2 * k + 1], 0, records[2 * k + 1].Length);
                            nBanks++;
                        }
                    }
                }
                Console.WriteLine(T(es, "Battle sound banks: ", "Bancos de gritos de combate: ") + nBanks + ".");

                // The index goes last: without it the game ignores the folder.
                progress(0.98, T(es, "Finishing...", "Terminando..."));
                if (File.Exists(idx)) File.Delete(idx);
                foreach (string f in new[] { bin, banksBin }) { if (File.Exists(f)) File.Delete(f); File.Move(f + ".partial", f); }
                using (BinaryWriter w = new BinaryWriter(File.Create(idx + ".partial")))
                {
                    w.Write(Encoding.ASCII.GetBytes("SFNVOICE"));
                    w.Write(2u); w.Write((uint)nVoices); w.Write((uint)nBanks); w.Write(0u);
                    w.Write(voices.ToArray()); w.Write(banks.ToArray());
                }
                File.Move(idx + ".partial", idx);
                File.WriteAllLines(Path.Combine(outDir, "pack_info.txt"), new[] {
                    "source=" + id, "voices=" + nSpoken, "silent=" + nSilent, "videos=" + nVideos, "banks=" + nBanks,
                    "Made from your own disc. Do not share it." });
                return T(es, "Japanese voices ready: " + nSpoken + " voices and " + nVideos + " videos.", "Voces japonesas listas: " + nSpoken + " voces y " + nVideos + " vídeos.");
            }
            catch (EndOfStreamException) { throw new VoicePackError(T(es, "The copy is damaged or incomplete: it could not be read to the end.", "La copia está dañada o incompleta: no se ha podido leer hasta el final.")); }
            finally { if (jp != null) jp.Dispose(); if (us != null) us.Dispose(); }
        }

        // Record of a bank in the previous entry: {action, shout} pairs, 0 to 3 words of filling, and {u32, u32, bank, count},
        // whose first two words are copied from the bank's header. The common bank (1689) has no pairs: its programs already
        // point to the right sounds. False if both versions do not have the same record.
        static bool Record(byte[] ia, byte[] a, int pa, byte[] ib, byte[] b, int pb, out byte[] ra, out byte[] rb)
        {
            ra = rb = null;
            int qa = FindRecord(ia, a, pa), qb = FindRecord(ib, b, pb);
            if (qa < 0 || qb < 0) return false;
            int bank = BitConverter.ToInt32(ia, qa + 8), n = BitConverter.ToInt32(ia, qa + 12);
            if (bank != BitConverter.ToInt32(ib, qb + 8) || n != BitConverter.ToInt32(ib, qb + 12) || n < 1 || n > 1024) return false;
            int ta = Pairs(ia, qa, bank, n), tb = Pairs(ib, qb, bank, n);
            if ((ta < 0) != (tb < 0) || (ta < 0 && n < 64)) return false;
            if (ta < 0) { ta = qa; tb = qb; }
            // The Japanese record is written with the filling of the USA one.
            ra = new byte[qa - ta + 16];
            Buffer.BlockCopy(ia, ta, ra, 0, ra.Length);
            rb = (byte[])ra.Clone();
            for (int i = 0; ta < qa && i < n; i++)
            {
                if (BitConverter.ToInt32(ia, ta + 8 * i) != BitConverter.ToInt32(ib, tb + 8 * i)) return false;
                Buffer.BlockCopy(ib, tb + 8 * i + 4, rb, 8 * i + 4, 4);
            }
            Buffer.BlockCopy(ib, qb, rb, rb.Length - 16, 16);
            return true;
        }

        static int FindRecord(byte[] d, byte[] bank, int at)
        {
            int w0 = BitConverter.ToInt32(bank, at + 16), w1 = BitConverter.ToInt32(bank, at + 24), r = -1;
            for (int i = 0; i + 16 <= d.Length; i += 4)
            {
                if (BitConverter.ToInt32(d, i) != w0 || BitConverter.ToInt32(d, i + 4) != w1) continue;
                if (r >= 0) return -1;   // must be the only one
                r = i;
            }
            return r;
        }

        static int Pairs(byte[] d, int record, int bank, int n)
        {
            for (int pad = 0; pad < 16; pad += 4)
            {
                int t = record - pad - 8 * n;
                if (t < 0) return -1;
                bool[] seen = new bool[n];
                int i = 0;
                for (; i < n; i++)
                {
                    int v = BitConverter.ToInt32(d, t + 8 * i + 4);
                    if ((v >> 16) != bank || (v & 0xFFFF) >= n || seen[v & 0xFFFF]) break;
                    seen[v & 0xFFFF] = true;
                }
                if (i == n) return t;
            }
            return -1;
        }

        static List<int> Banks(byte[] d)
        {
            byte[] tag = Encoding.ASCII.GetBytes("ps2_DTPK");
            List<int> r = new List<int>();
            for (int i = 0; i + 64 <= d.Length; i += 16)
            {
                int k = 0;
                while (k < 8 && d[i + k] == tag[k]) k++;
                if (k < 8) continue;
                int n = BitConverter.ToInt32(d, i + 12);
                if (n < 64 || n > d.Length - i) continue;
                r.Add(i);
                i += (n & ~15) - 16;
            }
            return r;
        }

        // Audio stream (0xC0) of an MPEG program stream: the ADX track of the game's videos.
        static void Demux(GameCopy g, long start, long size, Stream o, Action<long> progress)
        {
            const int Chunk = 4 << 20;
            byte[] b = new byte[0];
            int p = 0;
            long read = 0;
            while (true)
            {
                if (b.Length - p < (1 << 17) && read < size)   // a packet is never longer than 64 KB
                {
                    int n = (int)Math.Min(Chunk, size - read);
                    byte[] c = g.Read("SFBGM.AFS", start + read, n);
                    byte[] m = new byte[b.Length - p + n];
                    Buffer.BlockCopy(b, p, m, 0, b.Length - p);
                    Buffer.BlockCopy(c, 0, m, b.Length - p, n);
                    b = m; p = 0; read += n;
                    progress(read);
                }
                if (p + 6 > b.Length) return;
                if (b[p] != 0 || b[p + 1] != 0 || b[p + 2] != 1) { p++; continue; }
                int s = b[p + 3];
                if (s == 0xB9) return;
                if (s == 0xBA)   // pack header: MPEG-1 (12 bytes) or MPEG-2 (14 + stuffing)
                {
                    if (p + 14 > b.Length) return;
                    p += (b[p + 4] & 0xC0) == 0x40 ? 14 + (b[p + 13] & 7) : 12;
                    continue;
                }
                if (s < 0xBB) { p += 4; continue; }
                int len = (b[p + 4] << 8) | b[p + 5], q = p + 6, end = q + len;
                if (end > b.Length) return;
                if (s >= 0xC0 && s <= 0xDF)
                {
                    if ((b[q] & 0xC0) == 0x80) q += 3 + b[q + 2];   // MPEG-2 packet
                    else
                    {
                        while (q < end && b[q] == 0xFF) q++;
                        if (q < end && (b[q] & 0xC0) == 0x40) q += 2;
                        if (q < end) q += (b[q] & 0xF0) == 0x20 ? 5 : (b[q] & 0xF0) == 0x30 ? 10 : 1;
                    }
                    if (q < end) o.Write(b, q, end - q);
                }
                p = end;
            }
        }
    }
}
