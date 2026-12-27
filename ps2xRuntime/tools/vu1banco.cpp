// SFN: banco de pruebas de los microprogramas del VU1 traducidos (fuera del juego).
//
// Uso: vu1banco sfn_vu1captura.bin [repeticiones] [modo]
//   modo: "ambos" (por defecto) compara el traductor viejo (rec) con el nuevo (rec2) programa a programa, bit a bit;
//         "viejo" / "nuevo" solo mide uno.
// La captura se graba en el juego con sfn_vu1captura.txt ("desde cada max", ver ps2_vu1_rec.cpp): por cada programa,
// el estado del VU1, el ciclo, el limite de ciclos y la memoria de datos; la de codigo cuando cambia.
// La ejecucion copia la de VU1Interpreter::runRecompiled (sin el interprete: los programas que lo necesitarian
// se cuentan y no se comparan).
#include "ps2_vu1_rec.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

#include <algorithm>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <intrin.h>
#include <map>
#include <string>
#include <vector>

namespace vu1rec
{
    extern bool g_vuLotes;
    extern uint64_t g_lotesN[5][2], g_lotesNo[8];
#ifndef BANCO_SIN_NUEVO
    extern const ProgramEntry kPrograms2[];
    extern const uint32_t kProgramCount2;
#endif
}

namespace
{
    struct Prog
    {
        int code = -1; // indice en codigos
        VU1State st{};
        uint64_t cyc = 0;
        uint32_t maxCycles = 0, dataSize = 0;
        std::vector<uint8_t> data;
    };

    struct Resultado
    {
        VU1State st{};
        uint64_t cyc = 0;
        std::vector<uint8_t> data;
        std::vector<std::vector<uint8_t>> paquetes;
        bool interprete = false; // habria hecho falta el interprete
        bool stopped = false;
        uint64_t ticks = 0;
        int32_t salida = -1; // pc donde el traductor nuevo cedio al viejo
    };

    std::vector<std::vector<uint8_t>> codigos;
    std::vector<std::vector<std::vector<uint8_t>>> okPorCodigo; // [codigo][traduccion][par]
    std::vector<int> exactaPorCodigo;                          // traduccion identica a la memoria de codigo (o -1)

    void calcularOk(int ci)
    {
        const uint8_t *code = codigos[ci].data();
        std::vector<std::vector<uint8_t>> ok(vu1rec::kProgramCount, std::vector<uint8_t>(2048u, 0u));
        for (uint32_t i = 0; i < vu1rec::kProgramCount; ++i)
        {
            const vu1rec::ProgramEntry &e = vu1rec::kPrograms[i];
            if (!e.fn)
                continue;
            std::vector<uint8_t> eq(2048u);
            for (uint32_t k = 0; k < 2048u; ++k)
                eq[k] = std::memcmp(code + k * 8u, e.image + k * 2u, 8u) == 0 ? 1u : 0u;
            for (uint32_t k = 0; k < 2048u; ++k)
                ok[i][k] = (eq[k] && ((e.flags[k] & 1u) == 0u || eq[(k + 1u) & 2047u]) && (e.flags[k] & 2u) == 0u) ? 1u : 0u;
        }
        okPorCodigo.push_back(std::move(ok));
        int ex = -1;
        for (uint32_t i = 0; i < vu1rec::kProgramCount && ex < 0; ++i)
            if (vu1rec::kPrograms[i].fn && std::memcmp(code, vu1rec::kPrograms[i].image, 0x4000u) == 0)
                ex = static_cast<int>(i);
        exactaPorCodigo.push_back(ex);
    }

    int pick(int ci, int &cur, uint32_t pc)
    {
        if ((pc & 7u) != 0u)
            return -1;
        const uint32_t k = (pc & 0x3FFFu) >> 3;
        const auto &ok = okPorCodigo[ci];
        const int ex = exactaPorCodigo[ci];
        if (ex >= 0 && ok[ex][k])
            return cur = ex;
        if (cur >= 0 && ok[cur][k])
            return cur;
        for (uint32_t i = 0; i < ok.size(); ++i)
            if (ok[i][k])
                return cur = static_cast<int>(i);
        return -1;
    }

    vu1rec::Ctx g_ctx;

    // Perfilador por muestreo (BANCO_PERFIL=1): otro hilo para el principal cada ~50 us y apunta RIP. Al final, con
    // dbghelp, cada direccion se lleva a fichero:linea; en los ficheros generados, la linea se lleva al nodo ("Nxxx:")
    // anterior y a su pc. Hace falta compilar con /Z7 y enlazar con /DEBUG (banco.ps1 -depurar).
    std::vector<DWORD64> g_muestras;
    std::atomic<bool> g_muestreando{false};

    void hiloMuestreo(HANDLE principal)
    {
        while (g_muestreando.load())
        {
            if (SuspendThread(principal) != static_cast<DWORD>(-1))
            {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(principal, &ctx))
                    g_muestras.push_back(ctx.Rip);
                ResumeThread(principal);
            }
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::microseconds(50))
            {
            }
        }
    }

    void informePerfil()
    {
        HANDLE proc = GetCurrentProcess();
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        if (!SymInitialize(proc, nullptr, TRUE))
            return;
        std::map<std::string, uint64_t> porLinea, porFunc;
        std::map<std::string, std::vector<std::string>> fuentes;
        auto nodoDe = [&](const std::string &file, DWORD line) -> std::string
        {
            auto it = fuentes.find(file);
            if (it == fuentes.end())
            {
                std::vector<std::string> v;
                if (FILE *f = std::fopen(file.c_str(), "r"))
                {
                    char b[4096];
                    while (std::fgets(b, sizeof b, f))
                        v.emplace_back(b);
                    std::fclose(f);
                }
                it = fuentes.emplace(file, std::move(v)).first;
            }
            for (int l = static_cast<int>(line) - 1; l >= 0 && l < static_cast<int>(it->second.size()); --l)
                if (it->second[l].size() > 1 && it->second[l][0] == 'N' && it->second[l].find(": // pc") != std::string::npos)
                {
                    std::string s = it->second[l];
                    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
                        s.pop_back();
                    return s;
                }
            return "?";
        };
        std::map<std::string, uint64_t> porNodo, porPcVu;
        for (DWORD64 a : g_muestras)
        {
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256]{};
            auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 255;
            DWORD64 d = 0;
            porFunc[SymFromAddr(proc, a, &d, si) ? si->Name : "?"]++;
            IMAGEHLP_LINE64 ln{};
            ln.SizeOfStruct = sizeof(ln);
            DWORD dd = 0;
            if (SymGetLineFromAddr64(proc, a, &dd, &ln) && ln.FileName)
            {
                std::string file = ln.FileName;
                const char *base = std::strrchr(ln.FileName, '\\');
                porLinea[std::string(base ? base + 1 : ln.FileName) + ":" + std::to_string(ln.LineNumber)]++;
                if (file.find("vu1rec2_") != std::string::npos)
                {
                    const std::string n = nodoDe(file, ln.LineNumber);
                    porNodo[n]++;
                    const size_t q = n.find("pc ");
                    porPcVu[q != std::string::npos ? n.substr(q + 3, 7) : "?"]++;
                }
            }
            else
                porLinea["?"]++;
        }
        auto top = [&](const char *t, const std::map<std::string, uint64_t> &m, size_t n)
        {
            std::vector<std::pair<uint64_t, std::string>> v;
            for (const auto &kv : m)
                v.emplace_back(kv.second, kv.first);
            std::sort(v.rbegin(), v.rend());
            std::printf("-- %s (%zu muestras)\n", t, g_muestras.size());
            for (size_t i = 0; i < v.size() && i < n; ++i)
                std::printf("%6.2f%%  %s\n", 100.0 * v[i].first / g_muestras.size(), v[i].second.c_str());
        };
        top("funciones", porFunc, 25);
        top("lineas", porLinea, 40);
        top("pc del VU (codigo generado)", porPcVu, 40);
        top("nodos", porNodo, 30);
    }

    // nuevo: 0 = traductor viejo, 1 = nuevo (y viejo tras una salida por cambio)
    void ejecutar(const Prog &p, int nuevo, Resultado &out, std::vector<uint8_t> &mem)
    {
        out.st = p.st;
        mem = p.data;
        out.paquetes.clear();
        out.salida = -1;
        out.interprete = false;
        int cur = -1;
        int sel = pick(p.code, cur, out.st.pc & 0x3FFFu);
        if (sel < 0)
        {
            out.interprete = true;
            return;
        }
        vu1rec::Ctx &c = g_ctx;
        c.s = &out.st;
        c.mem = mem.data();
        c.memSize = p.dataSize;
        c.memory = nullptr;
        c.gs = nullptr;
        c.capture = &out.paquetes;
        c.cyc = p.cyc;
        c.limit = p.cyc + p.maxCycles;
        c.pendMax = p.cyc;
        std::memset(c.vfR, 0, sizeof(c.vfR));
        std::memset(c.viR, 0, sizeof(c.viR));
        std::memset(c.accR, 0, sizeof(c.accR));
        c.flHead = c.flTail = 0;
        c.fdivV = false;
        c.efuV[0] = c.efuV[1] = false;
        c.efuRes = 0;
        c.workingClip = out.st.clip;
        c.bkReg = 0;
        c.xgA = false;
        c.xgLast = 0;
        c.endPc = out.st.pc;
        c.stopped = false;
        uint32_t pc = out.st.pc & 0x3FFFu;
        bool usarNuevo = nuevo != 0 && sel == exactaPorCodigo[p.code] && out.st.vf[0][0] == 0.0f && out.st.vf[0][1] == 0.0f &&
                         out.st.vf[0][2] == 0.0f && out.st.vf[0][3] == 1.0f;
        const uint64_t t0 = __rdtsc();
        for (;;)
        {
            c.ok = okPorCodigo[p.code][sel].data();
            c.switchPc = ~0u;
#ifndef BANCO_SIN_NUEVO
            if (usarNuevo && vu1rec::kPrograms2[sel].fn)
            {
                c.salidaNueva = 0;
                vu1rec::kPrograms2[sel].fn(c, pc);
                if (c.salidaNueva != 0)
                {
                    usarNuevo = false; // el estado ya esta en el Ctx (dinamico): sigue el traductor viejo
                    out.salida = static_cast<int32_t>(c.switchPc);
                }
            }
            else
#endif
                vu1rec::kPrograms[sel].fn(c, pc);
            if (c.switchPc == ~0u)
                break;
            pc = c.switchPc;
            sel = pick(p.code, cur, pc);
            if (sel < 0)
                break;
        }
        if (c.switchPc != ~0u)
        {
            out.interprete = true;
            return;
        }
        if (!c.stopped)
        {
            vu1rec::xgFinishAll(c);
            uint64_t end = std::max(c.cyc, c.pendMax);
            if (c.xgLast > end)
                end = c.xgLast;
            vu1rec::commitTo(c, ~0ull);
            c.cyc = end;
        }
        else
            vu1rec::commitTo(c, c.cyc);
        out.ticks = __rdtsc() - t0;
        out.st.vf[0][0] = 0.0f;
        out.st.vf[0][1] = 0.0f;
        out.st.vf[0][2] = 0.0f;
        out.st.vf[0][3] = 1.0f;
        out.st.vi[0] = 0;
        out.st.pc = c.endPc & 0x3FFFu;
        out.cyc = c.cyc;
        out.stopped = c.stopped;
    }

    std::string diferencias(const Resultado &a, const std::vector<uint8_t> &ma, const Resultado &b, const std::vector<uint8_t> &mb)
    {
        std::string d;
        auto add = [&](const char *what, unsigned idx, uint32_t x, uint32_t y)
        {
            if (d.size() < 500u)
            {
                char t[96];
                std::snprintf(t, sizeof t, " %s[%u] viejo=%08x nuevo=%08x", what, idx, x, y);
                d += t;
            }
        };
        auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
        for (unsigned i = 0; i < 32u; ++i)
            for (unsigned k = 0; k < 4u; ++k)
                if (bits(a.st.vf[i][k]) != bits(b.st.vf[i][k]))
                    add("vf", i * 4 + k, bits(a.st.vf[i][k]), bits(b.st.vf[i][k]));
        for (unsigned i = 0; i < 16u; ++i)
            if (a.st.vi[i] != b.st.vi[i])
                add("vi", i, static_cast<uint32_t>(a.st.vi[i]), static_cast<uint32_t>(b.st.vi[i]));
        for (unsigned k = 0; k < 4u; ++k)
            if (bits(a.st.acc[k]) != bits(b.st.acc[k]))
                add("acc", k, bits(a.st.acc[k]), bits(b.st.acc[k]));
        if (bits(a.st.q) != bits(b.st.q)) add("q", 0, bits(a.st.q), bits(b.st.q));
        if (bits(a.st.p) != bits(b.st.p)) add("p", 0, bits(a.st.p), bits(b.st.p));
        if (bits(a.st.i) != bits(b.st.i)) add("i", 0, bits(a.st.i), bits(b.st.i));
        if (a.st.r != b.st.r) add("r", 0, a.st.r, b.st.r);
        if (a.st.mac != b.st.mac) add("mac", 0, a.st.mac, b.st.mac);
        if ((a.st.status ^ b.st.status) & 0x3Fu) // SFN (20-12): los bits acumulados no los llevan los lotes (nadie los lee)
             add("status", 0, a.st.status, b.st.status);
        if (a.st.clip != b.st.clip) add("clip", 0, a.st.clip, b.st.clip);
        if (a.st.pc != b.st.pc) add("pc", 0, a.st.pc, b.st.pc);
        if (a.st.stoppedByD != b.st.stoppedByD || a.st.stoppedByT != b.st.stoppedByT) add("parada", 0, a.st.stoppedByD, b.st.stoppedByD);
        if (a.cyc != b.cyc) add("ciclos", 0, static_cast<uint32_t>(a.cyc), static_cast<uint32_t>(b.cyc));
        if (a.stopped != b.stopped) add("stopped", 0, a.stopped, b.stopped);
        for (size_t o = 0; o + 4u <= ma.size() && o + 4u <= mb.size(); o += 4u)
        {
            uint32_t x, y;
            std::memcpy(&x, ma.data() + o, 4);
            std::memcpy(&y, mb.data() + o, 4);
            if (x != y)
            {
                add("mem", static_cast<unsigned>(o), x, y);
                break;
            }
        }
        if (a.paquetes.size() != b.paquetes.size())
            add("paquetes", 0, static_cast<uint32_t>(a.paquetes.size()), static_cast<uint32_t>(b.paquetes.size()));
        else
            for (size_t i = 0; i < a.paquetes.size(); ++i)
                if (a.paquetes[i] != b.paquetes[i])
                {
                    add("paquete", static_cast<unsigned>(i), static_cast<uint32_t>(a.paquetes[i].size()), static_cast<uint32_t>(b.paquetes[i].size()));
                    break;
                }
        return d;
    }
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "uso: vu1banco captura.bin [repeticiones] [ambos|viejo|nuevo]\n");
        return 1;
    }
    const int reps = argc > 2 ? std::atoi(argv[2]) : 3;
    const std::string modo = argc > 3 ? argv[3] : "ambos";
    // Mismo modo de coma flotante que el hilo del VU1 (ps2_memory.cpp): redondeo hacia cero, FTZ y DAZ.
    _mm_setcsr((_mm_getcsr() & ~0x6000u) | 0x6000u | 0x8040u);
    vu1rec::g_vuDaz = true;
    vu1rec::g_vuLotes = std::getenv("BANCO_SIN_LOTES") == nullptr;

    FILE *f = std::fopen(argv[1], "rb");
    if (!f)
    {
        std::fprintf(stderr, "no se puede abrir %s\n", argv[1]);
        return 1;
    }
    std::vector<Prog> progs;
    for (;;)
    {
        const int tag = std::fgetc(f);
        if (tag == EOF)
            break;
        if (tag == 'C')
        {
            std::vector<uint8_t> code(0x4000u);
            if (std::fread(code.data(), 1, 0x4000u, f) != 0x4000u)
                break;
            codigos.push_back(std::move(code));
            calcularOk(static_cast<int>(codigos.size()) - 1);
        }
        else if (tag == 'P')
        {
            Prog p;
            p.code = static_cast<int>(codigos.size()) - 1;
            if (std::fread(&p.st, sizeof(VU1State), 1, f) != 1 || std::fread(&p.cyc, 8, 1, f) != 1 ||
                std::fread(&p.maxCycles, 4, 1, f) != 1 || std::fread(&p.dataSize, 4, 1, f) != 1)
                break;
            p.data.resize(p.dataSize);
            if (std::fread(p.data.data(), 1, p.dataSize, f) != p.dataSize)
                break;
            progs.push_back(std::move(p));
        }
        else
        {
            std::fprintf(stderr, "registro desconocido %d\n", tag);
            break;
        }
    }
    std::fclose(f);
    std::printf("%zu programas, %zu imagenes de codigo\n", progs.size(), codigos.size());
    {
        // Imagenes de codigo distintas de la captura: hash (como vu1code_*.bin), programas y si hay traduccion exacta.
        std::map<uint32_t, std::pair<int, int>> hs; // hash -> (programas, primer codigo)
        std::vector<uint32_t> hashDe(codigos.size());
        for (size_t i = 0; i < codigos.size(); ++i)
        {
            uint32_t h = 2166136261u;
            for (uint8_t b : codigos[i])
            {
                h ^= b;
                h *= 16777619u;
            }
            hashDe[i] = h;
            hs.emplace(h, std::make_pair(0, static_cast<int>(i)));
        }
        for (const Prog &p : progs)
            ++hs[hashDe[p.code]].first;
        for (const auto &kv : hs)
        {
            bool exacta = false;
            for (uint32_t i = 0; i < vu1rec::kProgramCount; ++i)
                exacta = exacta || vu1rec::kPrograms[i].hash == kv.first;
            std::printf("  codigo %08x: %d programas%s\n", kv.first, kv.second.first, exacta ? " (traducido)" : "");
            if (std::getenv("BANCO_VOLCAR") && !exacta)
            {
                char n[64];
                std::snprintf(n, sizeof n, "vu1code_%08x.bin", kv.first);
                if (FILE *g = std::fopen(n, "wb"))
                {
                    std::fwrite(codigos[kv.second.second].data(), 1, 0x4000u, g);
                    std::fclose(g);
                }
            }
        }
    }

    const bool conLotes = vu1rec::g_vuLotes;
    Resultado ra, rb;
    std::vector<uint8_t> ma, mb;
    uint64_t tv = 0, tn = 0, ciclosVU = 0, interp = 0, malos = 0;
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> porPc; // pc0 -> ticks viejo, nuevo
    std::map<uint32_t, uint64_t> nPorPc;
    std::map<uint64_t, uint64_t> salidas; // (pc0 << 32 | pc de salida) -> veces que el nuevo cedio al viejo
    const bool perfil = std::getenv("BANCO_PERFIL") != nullptr;
    const char *soloPc = std::getenv("BANCO_PC0");
    const uint32_t soloPc0 = soloPc ? static_cast<uint32_t>(std::strtoul(soloPc, nullptr, 16)) : ~0u;
    std::thread muestreo;
    if (perfil)
    {
        HANDLE h = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
        g_muestras.reserve(1u << 22);
        g_muestreando = true;
        muestreo = std::thread(hiloMuestreo, h);
    }
    for (int rep = 0; rep < reps; ++rep)
    {
        for (size_t i = 0; i < progs.size(); ++i)
        {
            const Prog &p = progs[i];
            const uint32_t pc0 = p.st.pc & 0x3FFFu;
            if (soloPc0 != ~0u && pc0 != soloPc0)
                continue;
            if (modo != "nuevo")
            {
                vu1rec::g_vuLotes = false;
                ejecutar(p, modo == "lotes" ? 1 : 0, ra, ma); // "lotes": rec2 sin y con bucles nativos, alternando
                vu1rec::g_vuLotes = conLotes;
                if (ra.interprete)
                {
                    if (rep == 0)
                        ++interp;
                    continue;
                }
                tv += ra.ticks;
                porPc[pc0].first += ra.ticks;
                if (rep == 0)
                {
                    ciclosVU += ra.cyc - p.cyc;
                    ++nPorPc[pc0];
                }
            }
            if (modo != "viejo")
            {
                ejecutar(p, 1, rb, mb);
                if (rb.interprete)
                {
                    if (rep == 0 && modo == "nuevo")
                        ++interp;
                    continue;
                }
                tn += rb.ticks;
                porPc[pc0].second += rb.ticks;
                if (rep == 0 && rb.salida >= 0)
                    ++salidas[(static_cast<uint64_t>(pc0) << 32) | static_cast<uint32_t>(rb.salida)];
                if (rep == 0 && modo == "nuevo")
                {
                    ciclosVU += rb.cyc - p.cyc;
                    ++nPorPc[pc0];
                }
            }
            if ((modo == "ambos" || modo == "lotes") && rep == 0)
            {
                const std::string d = diferencias(ra, ma, rb, mb);
                if (!d.empty())
                {
                    ++malos;
                    if (malos <= 20)
                        std::printf("DIFERENCIA prog %zu pc0=0x%x:%s\n", i, pc0, d.c_str());
                }
            }
        }
    }
    if (perfil)
    {
        g_muestreando = false;
        muestreo.join();
        informePerfil();
    }
    {
        static const char *const nombres[5] = {"", "color", "luz", "dos huesos", "un hueso"};
        for (int l = 1; l < 5; ++l)
            if (vu1rec::g_lotesN[l][0])
                std::printf("lote %s: %.0f veces y %.0f vertices por pasada\n", nombres[l], double(vu1rec::g_lotesN[l][0]) / std::max(reps, 1), double(vu1rec::g_lotesN[l][1]) / std::max(reps, 1));
    }
    std::printf("lotes no hechos (todas las pasadas): zona %llu, registros %llu, constantes %llu, paquete saliendo %llu, infinitos %llu, hueso %llu\n",
                (unsigned long long)vu1rec::g_lotesNo[0], (unsigned long long)vu1rec::g_lotesNo[1], (unsigned long long)vu1rec::g_lotesNo[2],
                (unsigned long long)vu1rec::g_lotesNo[3], (unsigned long long)vu1rec::g_lotesNo[4], (unsigned long long)vu1rec::g_lotesNo[5]);
    std::printf("necesitan interprete: %llu; diferentes=%llu\n", (unsigned long long)interp, (unsigned long long)malos);
    const double r = reps > 0 ? reps : 1;
    std::printf("ciclos VU (1 pasada): %llu\n", (unsigned long long)ciclosVU);
    if (tv)
        std::printf("viejo: %.1f Mticks por pasada, %.2f ticks por ciclo VU\n", tv / r / 1e6, tv / r / (double)ciclosVU);
    if (tn)
        std::printf("nuevo: %.1f Mticks por pasada, %.2f ticks por ciclo VU\n", tn / r / 1e6, tn / r / (double)ciclosVU);
    if (tv && tn)
        std::printf("aceleracion: x%.2f\n", (double)tv / (double)tn);
    std::printf("por pc0 (n, ticks/programa viejo, nuevo):\n");
    for (const auto &kv : porPc)
    {
        const uint64_t n = nPorPc[kv.first];
        if (n * 200 < progs.size())
            continue;
        std::printf("  0x%04x n=%llu viejo=%.0f nuevo=%.0f\n", kv.first, (unsigned long long)n, kv.second.first / r / n, kv.second.second / r / n);
    }
    if (!salidas.empty())
    {
        std::printf("salidas del nuevo al viejo (pc0 -> pc: veces):\n");
        for (const auto &kv : salidas)
            std::printf("  0x%04x -> 0x%04x: %llu\n", static_cast<uint32_t>(kv.first >> 32), static_cast<uint32_t>(kv.first & 0xFFFFFFFFu),
                        (unsigned long long)kv.second);
    }
    return malos != 0 ? 2 : 0;
}
