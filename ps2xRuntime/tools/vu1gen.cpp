// SFN: traductor de microprogramas del VU1 a C++.
//
// Uso: vu1gen <carpeta_salida> vu1code_XXXXXXXX.bin [...]
//
// Cada imagen de la memoria de codigo (16 KB) se traduce entera a una funcion C++. El juego sube varios
// microprogramas y la combinacion cambia de una sesion a otra, y el programa de PC 0 salta con JALR a
// direcciones leidas de los datos, asi que no se puede saber de antemano que codigo se ejecutara. Por eso
// cada etiqueta comprueba que su par (y el hueco de retardo o del bit E que ejecuta con el) coincide con la
// memoria actual (c.ok, calculado al cambiar el microcodigo). Si no coincide, se devuelve el control para
// seguir en otra traduccion valida en ese punto o en el interprete (ver runRecompiled).
//
// Escribe vu1rec_<hash>.cpp por imagen y vu1rec_table.cpp con la tabla.
// La semantica de cada par esta en src/lib/vu/ps2_vu1_rec.h (plantilla vu1rec::pair); aqui solo se
// resuelve el flujo de control: etiquetas, ramas con su hueco de retardo y el bit E.
#include "ps2_vu1_rec.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <algorithm>
#include <climits>
#include <filesystem>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    constexpr uint32_t kPairs = 0x4000u / 8u;

    struct Pair
    {
        uint32_t lower, upper;
        bool iBit, eBit, dtBit, branch, dynBranch, uncond, reserved;
        int16_t imm;
    };

    std::vector<Pair> decode(const std::vector<uint8_t> &code)
    {
        std::vector<Pair> pairs(kPairs);
        for (uint32_t k = 0; k < kPairs; ++k)
        {
            Pair &p = pairs[k];
            std::memcpy(&p.lower, code.data() + k * 8u, 4);
            std::memcpy(&p.upper, code.data() + k * 8u + 4u, 4);
            p.iBit = (p.upper & 0x80000000u) != 0u;
            p.eBit = (p.upper & 0x40000000u) != 0u;
            p.dtBit = (p.upper & 0x18000000u) != 0u;
            const vu1rec::Use lu = p.iBit ? vu1rec::Use{} : vu1rec::lowerUse(p.lower);
            const vu1rec::Use uu = vu1rec::upperUse(p.upper);
            p.branch = lu.pipe == vu1rec::PBranch;
            const uint8_t opHi = static_cast<uint8_t>((p.lower >> 25) & 0x7Fu);
            p.dynBranch = p.branch && (opHi == 0x24u || opHi == 0x25u);
            p.uncond = p.branch && (opHi == 0x20u || opHi == 0x21u || p.dynBranch);
            p.reserved = uu.reserved || lu.reserved;
            p.imm = vu1rec::cIMM11(p.lower);
        }
        return pairs;
    }

    uint32_t pcOf(uint32_t k) { return (k % kPairs) * 8u; }
    uint32_t targetOf(const Pair &p, uint32_t k)
    {
        return ((pcOf(k) + 8u + static_cast<uint32_t>(static_cast<int32_t>(p.imm) * 8)) & 0x3FFFu) / 8u;
    }

    bool isBad(const std::vector<Pair> &P, uint32_t k)
    {
        const Pair &p = P[k], &n = P[(k + 1u) % kPairs];
        // Bits D/T solo en pares normales (sin rama ni E alrededor); el resto no se reproduce.
        return (p.dtBit && (p.branch || p.eBit)) || (n.dtBit && (p.branch || p.eBit)) ||
               (p.branch && (n.branch || n.eBit)) || (p.eBit && (n.branch || n.eBit));
    }

    // Banderas por par para la tabla: bit0 = la etiqueta ejecuta tambien el par siguiente (hueco de
    // retardo o del bit E), bit1 = par no soportado (siempre se deja al interprete).
    uint8_t pairFlags(const std::vector<Pair> &P, uint32_t k)
    {
        const Pair &p = P[k];
        uint8_t f = 0u;
        if ((p.branch || p.eBit) && !p.reserved)
            f |= 1u;
        if (isBad(P, k))
            f |= 2u;
        return f;
    }

    // --------------------------------------------------------------------------------------------
    // Banderas MAC vivas. Ningun microprograma del juego lee STATUS (FSAND/FSEQ/FSOR/FSSET): solo MAC
    // (FMAND/FMEQ/FMOR). La entrada de banderas de una operacion FMAC es visible para un lector solo si no
    // hay otra escritura de banderas al menos 4 pares antes del lector (la latencia es de 4 ciclos y cada par
    // dura al menos uno). Si ningun camino llega a un lector con esa condicion, la operacion no calcula
    // banderas (el resultado se normaliza igual). El final del programa y los saltos dinamicos cuentan
    // como lectores.
    // --------------------------------------------------------------------------------------------
    bool writesFlags(const Pair &p)
    {
        const uint8_t op = static_cast<uint8_t>(p.upper & 0x3Fu);
        const uint8_t sel = op >= 0x3Cu ? vu1rec::upperSpecial(p.upper) : op;
        if (vu1rec::cDEST(p.upper) == 0u || vu1rec::upperUse(p.upper).reserved)
            return false;
        return sel <= 0x0Fu || (sel >= 0x18u && sel <= 0x1Cu) || sel == 0x1Eu || (sel >= 0x20u && sel <= 0x2Au) ||
               sel == 0x2Cu || sel == 0x2Du || sel == 0x2Eu;
    }

    bool readsFlags(const Pair &p)
    {
        if (p.iBit)
            return false;
        const uint8_t opHi = static_cast<uint8_t>((p.lower >> 25) & 0x7Fu);
        return opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu || (opHi >= 0x14u && opHi <= 0x17u);
    }

    const bool g_finMuerto = [] { const char *v = std::getenv("SFN_VU1GEN_FIN"); return v && v[0] == '1'; }();

    std::vector<bool> liveFlags(const std::vector<Pair> &P)
    {
        constexpr int kMaxDepth = 48;
        std::vector<bool> live(kPairs, true);
        for (uint32_t k = 0; k < kPairs; ++k)
        {
            if (!writesFlags(P[k]))
                continue;
            bool isLive = false;
            std::set<uint64_t> seen;
            // pila: (par, paso desde k, paso de la primera escritura posterior o -1)
            std::vector<std::tuple<uint32_t, int, int>> stack;
            auto visibleAt = [](int step, int s1) { return s1 < 0 || step - s1 < 4; };
            auto pushSuccessors = [&](uint32_t p, int step, int s1)
            {
                // Sucesores del par p ya ejecutado (paso 'step'). Devuelve false si llega a un lector implicito.
                const Pair &q = P[p];
                const uint32_t p1 = (p + 1u) % kPairs, p2 = (p + 2u) % kPairs;
                if (isBad(P, p) || q.reserved || q.dtBit)
                    return !visibleAt(step + 1, s1);
                if (!q.branch)
                {
                    if (q.eBit)
                    {
                        // ejecuta el hueco y termina: al vaciar las tuberias gana la ultima entrada
                        stack.emplace_back(p1 | 0x80000000u, step + 1, s1); // hueco del bit E
                        stack.emplace_back(0xFFFFFFFFu, step + 2, s1); // fin
                    }
                    else
                        stack.emplace_back(p1, step + 1, s1);
                    return true;
                }
                // rama: hueco de retardo y luego destino(s)
                stack.emplace_back(p1 | 0x80000000u, step + 1, s1); // hueco (sin seguir desde el)
                if (q.dynBranch || q.eBit)
                {
                    if (q.eBit)
                        stack.emplace_back(0xFFFFFFFFu, step + 2, s1);
                    else
                        stack.emplace_back(0xFFFFFFFEu, step + 2, s1); // destino desconocido
                    return true;
                }
                stack.emplace_back(targetOf(q, p), step + 2, s1);
                if (!q.uncond)
                    stack.emplace_back(p2, step + 2, s1);
                return true;
            };
            if (!pushSuccessors(k, 0, -1))
                isLive = true;
            // SFN (20-12): arreglo traido del port de Fate. Si k es el hueco de retardo de una rama (o del bit E), despues de el se sigue en el destino
            // de la rama, no en k+1. Antes solo se seguia k+1, y una escritura en ese camino falso hacia creer que la
            // bandera de k no tenia lector (en Fate salian triangulos negros en el suelo). Se anaden los destinos; seguir tambien k+1 es conservador.
            {
                const uint32_t pb = (k + kPairs - 1u) % kPairs;
                const Pair &b = P[pb];
                if (!isBad(P, pb) && !b.reserved && !b.dtBit)
                {
                    if (b.eBit)
                        stack.emplace_back(0xFFFFFFFFu, 1, -1);
                    else if (b.branch)
                    {
                        if (b.dynBranch)
                            stack.emplace_back(0xFFFFFFFEu, 1, -1);
                        else
                            stack.emplace_back(targetOf(b, pb), 1, -1);
                    }
                }
            }
            while (!stack.empty() && !isLive)
            {
                auto [node, step, s1] = stack.back();
                stack.pop_back();
                if (s1 >= 0 && step >= s1 + 4)
                    continue; // ya nadie puede ver la entrada de k
                if (node == 0xFFFFFFFFu)
                {
                    // fin del programa: queda como estado final. SFN (9-11): con SFN_VU1GEN_FIN=1 no cuenta como
                    // lector (ningun programa lee al empezar las banderas MAC del anterior; los FMAND del juego
                    // comprueban operaciones del mismo programa). Las banderas eran el camino caro del VU1.
                    if (s1 < 0 && !g_finMuerto)
                        isLive = true;
                    continue;
                }
                if (node == 0xFFFFFFFEu || step > kMaxDepth)
                {
                    if (visibleAt(step, s1))
                        isLive = true;
                    continue;
                }
                const bool delaySlotOnly = (node & 0x80000000u) != 0u;
                const uint32_t p = node & 0x7FFFFFFFu;
                const uint64_t key = (static_cast<uint64_t>(p) << 32) | (static_cast<uint64_t>(step & 0xFFFF) << 16) |
                                     static_cast<uint64_t>((s1 + 1) & 0xFFFF) | (delaySlotOnly ? (1ull << 63) : 0ull);
                if (!seen.insert(key).second)
                    continue;
                const Pair &q = P[p];
                if (readsFlags(q) && visibleAt(step, s1))
                {
                    isLive = true;
                    continue;
                }
                const int ns1 = (s1 < 0 && writesFlags(q)) ? step : s1;
                if (delaySlotOnly)
                {
                    // el hueco de retardo no sigue por si mismo: sus sucesores son los de la rama, ya apilados,
                    // pero una escritura en el hueco cuenta para ellos. Aproximacion conservadora: si escribe,
                    // no se usa para podar (se deja s1 como estaba).
                    continue;
                }
                if (!pushSuccessors(p, step, ns1))
                    isLive = true;
            }
            live[k] = isLive;
        }
        return live;
    }

    std::string pairCall(const Pair &p, uint32_t k, const char *tgt, bool live = true)
    {
        char b[176];
        std::snprintf(b, sizeof b, "pair<0x%08Xu, 0x%08Xu, 0x%Xu%s>(c, %s)", p.upper, p.lower, pcOf(k), live ? "" : ", false", tgt);
        return b;
    }

    std::vector<bool> g_live;

    void emitPair(std::ostringstream &o, const std::vector<Pair> &P, uint32_t k)
    {
        const Pair &p = P[k];
        const uint32_t k1 = (k + 1u) % kPairs, k2 = (k + 2u) % kPairs;
        const Pair &n = P[k1];
        o << "L" << k << ":\n";
        o << "    if (!ok[" << k << "]) { c.switchPc = 0x" << std::hex << pcOf(k) << std::dec << "u; return; }\n";
        if (isBad(P, k))
        {
            o << "    c.switchPc = 0x" << std::hex << pcOf(k) << std::dec << "u;\n    return;\n";
            return;
        }
        const char *ret = "return;";
        if (!p.branch)
        {
            o << "    " << pairCall(p, k, "t", g_live[k]) << ";\n";
            if (p.reserved)
            {
                o << "    " << ret << "\n";
                return;
            }
            if (p.dtBit)
            {
                // Parada por bit D/T si el EE la tiene activada (FBRST): termina tras este par.
                const bool d = (p.upper & 0x10000000u) != 0u, tb = (p.upper & 0x08000000u) != 0u;
                o << "    if (" << (d ? "c.s->dBitEnabled" : "false") << " || " << (tb ? "c.s->tBitEnabled" : "false") << ")\n    {\n"
                  << "        c.s->stoppedByD = " << (d ? "c.s->dBitEnabled" : "false") << ";\n"
                  << "        c.s->stoppedByT = " << (tb ? "c.s->tBitEnabled" : "false") << ";\n"
                  << "        c.endPc = 0x" << std::hex << pcOf(k1) << std::dec << "u;\n        return;\n    }\n";
            }
            if (p.eBit)
            {
                o << "    " << pairCall(n, k1, "d", g_live[k1]) << ";\n";
                if (n.reserved)
                    o << "    " << ret << "\n";
                else
                    o << "    c.endPc = 0x" << std::hex << pcOf(k2) << std::dec << "u;\n    return;\n";
            }
            else
                o << "    goto L" << k1 << ";\n";
            return;
        }
        // Rama: el par k decide, el k+1 (hueco de retardo) se ejecuta siempre, luego se salta.
        o << "    tk = " << pairCall(p, k, "t", g_live[k]) << ";\n";
        if (p.reserved)
        {
            o << "    " << ret << "\n";
            return;
        }
        o << "    " << pairCall(n, k1, "d", g_live[k1]) << ";\n";
        if (n.reserved)
        {
            o << "    " << ret << "\n";
            return;
        }
        if (p.dynBranch)
        {
            if (p.eBit)
                o << "    c.endPc = t;\n    return;\n";
            else
                o << "    if (c.cyc > c.limit) { budget(c, t); return; }\n    pc = t;\n    goto dispatch;\n";
            return;
        }
        const uint32_t target = targetOf(p, k);
        if (p.eBit)
        {
            o << "    c.endPc = tk ? 0x" << std::hex << pcOf(target) << "u : 0x" << pcOf(k2) << std::dec << "u;\n    return;\n";
            return;
        }
        if (p.uncond)
            o << "    if (c.cyc > c.limit) { budget(c, 0x" << std::hex << pcOf(target) << std::dec << "u); return; }\n    goto L" << target << ";\n";
        else
            o << "    if (tk)\n    {\n        if (c.cyc > c.limit) { budget(c, 0x" << std::hex << pcOf(target) << std::dec
              << "u); return; }\n        goto L" << target << ";\n    }\n    goto L" << k2 << ";\n";
    }

    bool generate(const std::vector<Pair> &P, uint32_t hash, const std::string &path)
    {
        g_live = liveFlags(P);
        {
            int writers = 0, dead = 0;
            for (uint32_t k = 0; k < kPairs; ++k)
                if (writesFlags(P[k]))
                {
                    ++writers;
                    dead += g_live[k] ? 0 : 1;
                }
            std::printf("  banderas: %d operaciones FMAC, %d sin lector (se omiten)\n", writers, dead);
        }
        std::ostringstream o;
        o << "// Generado por tools/vu1gen a partir de vu1code_" << std::hex << hash << std::dec << ".bin. No editar.\n";
        o << "#include \"../ps2_vu1_rec.h\"\n\nnamespace vu1rec\n{\n";
        char name[32];
        std::snprintf(name, sizeof name, "prog_%08x", hash);
        o << "void " << name << "(Ctx &c, uint32_t pc)\n{\n";
        o << "    uint32_t t = 0, d = 0;\n    bool tk = false;\n    (void)tk; (void)d; (void)t;\n";
        o << "    const uint8_t *const ok = c.ok; // en local: no se vuelve a leer de c en cada par\n";
        o << "dispatch:\n    switch ((pc & 0x3FFFu) >> 3)\n    {\n";
        for (uint32_t k = 0; k < kPairs; ++k)
            o << "    case " << k << ": goto L" << k << ";\n";
        o << "    default: c.switchPc = pc; return;\n    }\n";
        for (uint32_t k = 0; k < kPairs; ++k)
            emitPair(o, P, k);
        o << "}\n}\n";
        std::ofstream f(path, std::ios::binary);
        if (!f)
            return false;
        f << o.str();
        return true;
    }
}

#include "vu1gen2.inl"

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "uso: vu1gen <carpeta_salida> vu1code_*.bin...\n");
        return 1;
    }
    const std::string outDir = argv[1];
    // SFN (9-11): el segundo traductor (vu1gen2.inl) escribe en la carpeta hermana "<carpeta_salida>2" (src/lib/vu/rec2).
    const std::string outDir2 = outDir + "2";
    std::filesystem::create_directories(outDir2);
    std::vector<uint32_t> hashes;
    std::ostringstream data;
    for (int i = 2; i < argc; ++i)
    {
        std::ifstream in(argv[i], std::ios::binary);
        std::vector<uint8_t> code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (code.size() != 0x4000u)
        {
            std::fprintf(stderr, "%s: tamano %zu, se esperaban 16384 bytes\n", argv[i], code.size());
            continue;
        }
        uint32_t h = 2166136261u;
        for (uint8_t b : code)
        {
            h ^= b;
            h *= 16777619u;
        }
        bool dup = false;
        for (uint32_t q : hashes)
            dup = dup || q == h;
        if (dup)
            continue;
        const std::vector<Pair> P = decode(code);
        char file[64];
        std::snprintf(file, sizeof file, "/vu1rec_%08x.cpp", h);
        if (!generate(P, h, outDir + file))
        {
            std::fprintf(stderr, "no se pudo escribir %s%s\n", outDir.c_str(), file);
            return 1;
        }
        {
            gen2::Gen g2(P, g_live);
            g2.hash = h;
            std::snprintf(file, sizeof file, "/vu1rec2_%08x.cpp", h);
            if (!g2.generar(outDir2 + file))
            {
                std::fprintf(stderr, "no se pudo escribir %s%s\n", outDir2.c_str(), file);
                return 1;
            }
        }
        int bad = 0;
        char b[96];
        std::snprintf(b, sizeof b, "static const uint32_t image_%08x[4096] = {", h);
        data << b;
        for (uint32_t w = 0; w < 4096u; ++w)
        {
            uint32_t v;
            std::memcpy(&v, code.data() + w * 4u, 4);
            std::snprintf(b, sizeof b, "%s0x%x,", (w % 12u == 0u) ? "\n    " : " ", v);
            data << b;
        }
        data << "\n};\n";
        std::snprintf(b, sizeof b, "static const uint8_t flags_%08x[2048] = {", h);
        data << b;
        for (uint32_t k = 0; k < kPairs; ++k)
        {
            const uint8_t f = pairFlags(P, k);
            bad += (f & 2u) ? 1 : 0;
            data << ((k % 48u == 0u) ? "\n    " : "") << static_cast<int>(f) << ",";
        }
        data << "\n};\n";
        std::printf("%s -> %08x (pares no soportados: %d)\n", argv[i], h, bad);
        hashes.push_back(h);
    }
    std::ofstream t(outDir + "/vu1rec_table.cpp", std::ios::binary);
    t << "// Generado por tools/vu1gen. No editar.\n#include \"../ps2_vu1_rec.h\"\n\nnamespace vu1rec\n{\n";
    for (uint32_t h : hashes)
    {
        char b[64];
        std::snprintf(b, sizeof b, "void prog_%08x(Ctx &c, uint32_t pc);\n", h);
        t << b;
    }
    t << data.str();
    t << "\nconst ProgramEntry kPrograms[] = {\n";
    for (uint32_t h : hashes)
    {
        char b[128];
        std::snprintf(b, sizeof b, "    {0x%08xu, &prog_%08x, image_%08x, flags_%08x},\n", h, h, h, h);
        t << b;
    }
    if (hashes.empty())
        t << "    {0u, nullptr, nullptr, nullptr},\n";
    t << "};\nconst uint32_t kProgramCount = " << hashes.size() << "u;\n}\n";
    // Tabla del segundo traductor: mismo orden y hashes (la imagen y las banderas por par son las de kPrograms).
    std::ofstream t2(outDir2 + "/vu1rec2_table.cpp", std::ios::binary);
    t2 << "// Generado por tools/vu1gen (segundo traductor). No editar.\n#include \"../ps2_vu1_rec2.h\"\n\nnamespace vu1rec\n{\n";
    for (uint32_t h : hashes)
    {
        char b[64];
        std::snprintf(b, sizeof b, "void prog2_%08x(Ctx &c, uint32_t pc);\n", h);
        t2 << b;
    }
    t2 << "\nconst ProgramEntry kPrograms2[] = {\n";
    for (uint32_t h : hashes)
    {
        char b[128];
        std::snprintf(b, sizeof b, "    {0x%08xu, &prog2_%08x, nullptr, nullptr},\n", h, h);
        t2 << b;
    }
    if (hashes.empty())
        t2 << "    {0u, nullptr, nullptr, nullptr},\n";
    t2 << "};\nconst uint32_t kProgramCount2 = " << hashes.size() << "u;\n}\n";
    return 0;
}
