// SFN: soporte en tiempo de ejecucion de los microprogramas del VU1 traducidos a C++ (ver ps2_vu1_rec.h).
#include "ps2_vu1_rec.h"
#include "ps2_vu1_lotes.h"
#ifndef VU1REC_BANCO // SFN: el banco de pruebas (tools/vu1banco) compila solo el nucleo, sin el resto del runtime
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#endif

#include <algorithm>
#include <atomic>
#include <cfenv>
#include <cstdio>
#include <iostream>
#include <memory>
#include <chrono>
#include <intrin.h>

#ifdef VU1REC_BANCO
static uint64_t g_sfnTGif = 0;
static const bool g_sfnTiempos = false;
#else
extern uint64_t g_sfnTGif; // SFN diagnostico (ps2_runtime.cpp)
void sfnVu1GuardarImagen(const uint8_t *code); // ps2_runtime.cpp
extern const bool g_sfnTiempos; // ps2_runtime.cpp (sfn_tiempos.txt)
#endif
uint64_t g_sfnExactN = 0; // SFN diagnostico: calculos FMAC exactos (camino lento)

namespace vu1rec
{
    bool g_vuDaz = false; // lo activa el hilo del juego al poner DAZ (ps2_runtime.cpp); ver normA()

    // ---------------------------------------------------------------- colas (commitReadyPipelines)
    void commitToLento(Ctx &c, uint64_t t)
    {
        VU1State &s = *c.s;
        // SFN: lo habitual es que solo haya banderas listas (sin Q ni P): se confirman en orden en un bucle simple, igual
        // que haria el bucle general (que elige la mas antigua entre banderas, Q y P en cada vuelta).
        if (!(c.fdivV && c.fdivReady <= t) && !(c.efuV[0] && c.efuReady[0] <= t) && !(c.efuV[1] && c.efuReady[1] <= t))
        {
            while (c.flHead != c.flTail && c.fl[c.flHead & 15u].ready <= t)
            {
                const FlagEntry &e = c.fl[c.flHead & 15u];
                if (e.writesMac)
                    s.mac = e.mac;
                if (e.writesStatus)
                {
                    const uint32_t current = e.status & 0xFu;
                    s.status = (s.status & 0xFF0u) | current | ((current | e.extraSticky) << 6);
                }
                if (e.writesSticky)
                    s.status = (s.status & 0x03Fu) | (e.status & 0xFC0u);
                if (e.writesClip)
                    s.clip = e.clip;
                ++c.flHead;
            }
            return;
        }
        for (;;)
        {
            // El mas antiguo primero; en el mismo ciclo: banderas, Q, P (orden del interprete).
            int kind = -1;
            uint64_t best = ~0ull;
            if (c.flHead != c.flTail && c.fl[c.flHead & 15u].ready <= t)
            {
                kind = 0;
                best = c.fl[c.flHead & 15u].ready;
            }
            if (c.fdivV && c.fdivReady <= t && c.fdivReady < best)
            {
                kind = 1;
                best = c.fdivReady;
            }
            for (int k = 0; k < 2; ++k)
                if (c.efuV[k] && c.efuReady[k] <= t && c.efuReady[k] < best)
                {
                    kind = 2 + k;
                    best = c.efuReady[k];
                }
            if (kind < 0)
                return;
            if (kind == 0)
            {
                const FlagEntry &e = c.fl[c.flHead & 15u];
                if (e.writesMac)
                    s.mac = e.mac;
                if (e.writesStatus)
                {
                    const uint32_t current = e.status & 0xFu;
                    s.status = (s.status & 0xFF0u) | current | ((current | e.extraSticky) << 6);
                }
                if (e.writesSticky)
                    s.status = (s.status & 0x03Fu) | (e.status & 0xFC0u);
                if (e.writesClip)
                    s.clip = e.clip;
                ++c.flHead;
            }
            else if (kind == 1)
            {
                s.q = c.fdivVal;
                s.status = (s.status & 0xFCFu) | c.fdivDi | (c.fdivDi << 6);
                c.fdivV = false;
            }
            else
            {
                s.p = c.efuVal[kind - 2];
                c.efuV[kind - 2] = false;
            }
        }
    }

    // ---------------------------------------------------------------- XGKICK (progressXgkick)
    static void xgSubmit(Ctx &c)
    {
        if (c.capture)
            c.capture->emplace_back(c.xgPkt, c.xgPkt + c.xgTotal);
#ifndef VU1REC_BANCO
        else if (c.memory)
        {
            // SFN diagnostico: tiempo que se va en el GS (dibujo) dentro de la ejecucion del VU1

            if (::g_sfnTiempos)
            {
                const auto t0 = std::chrono::steady_clock::now();
                c.memory->submitGifPacket(GifPathId::Path1, c.xgPkt, c.xgTotal);
                g_sfnTGif += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            }
            else
                c.memory->submitGifPacket(GifPathId::Path1, c.xgPkt, c.xgTotal);
        }
        else if (c.gs)
            c.gs->processGIFPacket(c.xgPkt, c.xgTotal);
#endif
        c.xgA = false;
    }

    // Copia un qword (el que toca en el ciclo c.xgNext).
    static void xgStep(Ctx &c)
    {
        if (c.xgCopied > 0x10000u - 16u)
        {
            reserved(c, c.s->pc, false, 0xFFFFFFFBu);
            c.xgA = false;
            return;
        }
        const uint32_t qwordOffset = c.xgCopied;
        const uint32_t src = (c.xgSrc + c.xgCopied) % c.memSize;
        if (src + 16u <= c.memSize)
            std::memcpy(c.xgPkt + c.xgCopied, c.mem + src, 16u);
        else
            for (uint32_t i = 0; i < 16u; ++i)
                c.xgPkt[c.xgCopied + i] = c.mem[(c.xgSrc + c.xgCopied + i) % c.memSize];
        c.xgCopied += 16u;
        c.xgLast = c.xgNext;
        c.xgNext += 2u;

        if (c.xgTagEnd == 0u)
        {
            uint64_t tagLo;
            std::memcpy(&tagLo, c.xgPkt + qwordOffset, 8);
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            if (tagBytes > 0x10000u - qwordOffset)
            {
                reserved(c, c.s->pc, false, 0xFFFFFFFBu);
                c.xgA = false;
                return;
            }
            c.xgTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            c.xgEop = ((tagLo >> 15) & 1u) != 0u;
            if (c.xgEop)
                c.xgTotal = c.xgTagEnd;
        }
        if (c.xgCopied >= c.xgTagEnd)
        {
            if (c.xgEop)
                xgSubmit(c);
            else
            {
                c.xgTagEnd = 0u;
                c.xgEop = false;
            }
        }
    }

    // SFN: dentro del cuerpo de una etiqueta GIF se copian de golpe todos los qwords cuyo ciclo ya ha llegado
    // (mismo resultado que de uno en uno: un qword cada 2 ciclos). El ultimo qword de cada etiqueta, y la propia
    // etiqueta, siguen por xgStep, que es quien lee la cabecera y envia el paquete.
    VU1REC_INLINE void xgBloque(Ctx &c, uint64_t t)
    {
        const uint64_t porTiempo = (t - c.xgNext) / 2u + 1u;
        const uint32_t hastaFin = (c.xgTagEnd - c.xgCopied) / 16u - 1u;
        const uint32_t k = porTiempo < hastaFin ? static_cast<uint32_t>(porTiempo) : hastaFin;
        const uint32_t src = (c.xgSrc + c.xgCopied) % c.memSize;
        if (src + 16u * k <= c.memSize)
            std::memcpy(c.xgPkt + c.xgCopied, c.mem + src, 16u * k);
        else
            for (uint32_t i = 0; i < 16u * k; ++i)
                c.xgPkt[c.xgCopied + i] = c.mem[(c.xgSrc + c.xgCopied + i) % c.memSize];
        c.xgCopied += 16u * k;
        c.xgNext += 2u * k;
        c.xgLast = c.xgNext - 2u;
    }

    void xgTo(Ctx &c, uint64_t t)
    {
        while (c.xgA && c.xgNext <= t)
        {
            if (c.xgTagEnd != 0u && c.xgCopied + 16u < c.xgTagEnd)
                xgBloque(c, t);
            else
                xgStep(c);
        }
    }

    void xgFinishAll(Ctx &c)
    {
        xgTo(c, ~0ull);
    }

    void xgStart(Ctx &c, uint32_t qwordAddress)
    {
        if (c.memSize < 16u)
            return;
        c.xgA = true;
        c.xgSrc = (qwordAddress * 16u) % c.memSize;
        c.xgCopied = 0u;
        c.xgTagEnd = 0u;
        c.xgTotal = 0u;
        c.xgEop = false;
        c.xgNext = c.cyc + 1u; // el ciclo de emision cuenta: primer qword en el ciclo siguiente
    }

    void reserved(Ctx &c, uint32_t pc, bool upper, uint32_t instr)
    {
        static int n = 0;
        if (n++ < 20)
            std::fprintf(stderr, "[sfn:vu1rec] instruccion reservada %s pc=0x%x instr=0x%08x\n", upper ? "upper" : "lower", pc, instr);
        c.stopped = true;
        c.endPc = pc;
    }

    void budget(Ctx &c, uint32_t pc)
    {
        static int n = 0;
        if (n++ < 20)
            std::fprintf(stderr, "[sfn:vu1rec] limite de ciclos alcanzado en pc=0x%x\n", pc);
        c.endPc = pc;
    }

    // ---------------------------------------------------------------- casos exactos de la FMAC
    // Copia de calculateFmacExactResult + normalizeFmacExactResult.
    uint8_t fmacExactFlags(const VU1State &s, uint32_t upper, uint32_t component, float &value, bool &handled)
    {
        ++g_sfnExactN;
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        const uint8_t special = op >= 0x3Cu ? upperSpecial(upper) : 0xFFu;
        const uint8_t fs = cFS(upper), ft = cFT(upper);
        auto operand = [](float v) { return static_cast<long double>(norm(v)); };
        auto vs = [&](uint32_t l) { return operand(s.vf[fs][l]); };
        auto vt = [&](uint32_t l) { return operand(s.vf[ft][l]); };
        auto acc = [&](uint32_t l) { return operand(s.acc[l]); };
        const long double q = operand(s.q);
        const long double i = operand(s.i);
        long double result = 0.0L;
        const uint8_t sel = op < 0x3Cu ? op : special;
        handled = true;
        if (sel <= 0x03u) result = vs(component) + vt(sel & 3u);
        else if (sel <= 0x07u) result = vs(component) - vt(sel & 3u);
        else if (sel <= 0x0Bu) result = acc(component) + vs(component) * vt(sel & 3u);
        else if (sel <= 0x0Fu) result = acc(component) - vs(component) * vt(sel & 3u);
        else if (sel >= 0x18u && sel <= 0x1Bu) result = vs(component) * vt(sel & 3u);
        else
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            switch (sel)
            {
            case 0x1Cu: result = vs(component) * q; break;
            case 0x1Eu: result = vs(component) * i; break;
            case 0x20u: result = vs(component) + q; break;
            case 0x21u: result = acc(component) + vs(component) * q; break;
            case 0x22u: result = vs(component) + i; break;
            case 0x23u: result = acc(component) + vs(component) * i; break;
            case 0x24u: result = vs(component) - q; break;
            case 0x25u: result = acc(component) - vs(component) * q; break;
            case 0x26u: result = vs(component) - i; break;
            case 0x27u: result = acc(component) - vs(component) * i; break;
            case 0x28u: result = vs(component) + vt(component); break;
            case 0x29u: result = acc(component) + vs(component) * vt(component); break;
            case 0x2Au: result = vs(component) * vt(component); break;
            case 0x2Cu: result = vs(component) - vt(component); break;
            case 0x2Du: result = acc(component) - vs(component) * vt(component); break;
            case 0x2Eu:
                if (op < 0x3Cu)
                    result = component == 3u ? 0.0L : acc(component) - vs(left[component]) * vt(right[component]);
                else
                    result = component == 3u ? 0.0L : vs(left[component]) * vt(right[component]);
                break;
            default:
                handled = false;
                return 0u;
            }
        }
        const bool negative = std::signbit(result);
        const long double magnitude = std::fabs(result);
        const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
        const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
        uint8_t flags = negative ? 0x2u : 0u;
        uint32_t bits = negative ? 0x80000000u : 0u;
        if (magnitude == 0.0L)
        {
            flags |= 0x1u;
            std::memcpy(&value, &bits, 4);
        }
        else if (magnitude > maximum)
        {
            flags |= 0x8u;
            bits |= 0x7F7FFFFFu;
            std::memcpy(&value, &bits, 4);
        }
        else if (magnitude < minimum)
        {
            flags |= 0x5u;
            std::memcpy(&value, &bits, 4);
        }
        return flags;
    }

    // Copia de calculateFmacProductSticky (solo se llama para las de producto-suma).
    uint32_t fmacProductSticky(const VU1State &s, uint32_t upper, uint8_t dest)
    {
        uint32_t extraSticky = 0u;
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        const uint8_t special = op >= 0x3Cu ? upperSpecial(upper) : 0xFFu;
        const uint8_t fs = cFS(upper), ft = cFT(upper);
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((dest & lane(component)) == 0u)
                continue;
            static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
            const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
            const float left = norm(s.vf[fs][leftComponent]);
            float right;
            if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
                right = norm(s.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
            else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
                right = norm(s.q);
            else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
                right = norm(s.i);
            else if (op == 0x2Eu)
                right = norm(s.vf[ft][crossRight[component]]);
            else
                right = norm(s.vf[ft][component]);
            float product = left * right;
            uint8_t productFlags;
            uint32_t bits;
            std::memcpy(&bits, &product, 4);
            const uint32_t e = (bits >> 23) & 0xFFu;
            if (e != 0u && e != 0xFFu)
                productFlags = static_cast<uint8_t>((bits & 0x80000000u) ? 0x2u : 0u);
            else
            {
                const long double exact = static_cast<long double>(left) * static_cast<long double>(right);
                const bool negative = std::signbit(exact);
                const long double magnitude = std::fabs(exact);
                productFlags = negative ? 0x2u : 0u;
                if (magnitude == 0.0L)
                    productFlags |= 0x1u;
                else if (magnitude > static_cast<long double>(std::numeric_limits<float>::max()))
                    productFlags |= 0x8u;
                else if (magnitude < static_cast<long double>(std::numeric_limits<float>::min()))
                    productFlags |= 0x5u;
            }
            extraSticky |= productFlags & 0xFu;
        }
        return extraSticky;
    }

    // ---------------------------------------------------------------- segundo traductor (ps2_vu1_rec2.h)
    // Vuelca al Ctx el estado de tiempos estatico de un punto del programa traducido por vu1gen2, con los mismos
    // campos absolutos que usa el primer traductor (que es quien sigue, o runRecompiled al terminar).
    void materializar2(Ctx &c, const Est2 &e, uint64_t cyc, const Pend2 &p, bool tiempos)
    {
        if (tiempos)
        {
            for (uint32_t r = 0; r < 32u; ++r)
                for (uint32_t k = 0; k < 4u; ++k)
                    c.vfR[r][k] = cyc + e.vf[r][k];
            for (uint32_t r = 0; r < 16u; ++r)
                c.viR[r] = cyc + e.vi[r];
            for (uint32_t k = 0; k < 4u; ++k)
                c.accR[k] = cyc + e.acc[k];
        }
        c.flHead = c.flTail = 0;
        for (uint32_t i = 0; i < e.nfl; ++i)
        {
            const FlPend2 &f = e.fl[i];
            FlagEntry x{};
            x.ready = cyc + f.rem;
            x.issue = x.ready - 4u;
            if (f.kind <= 1u)
            {
                x.mac = p.fq[f.slot] & 0xFFFFu;
                x.status = p.fq[f.slot] >> 16;
                x.writesMac = true;
                x.writesStatus = f.kind == 0u;
            }
            else if (f.kind == 2u)
            {
                x.clip = f.imm;
                x.writesClip = true;
            }
            else
            {
                x.status = f.imm;
                x.writesSticky = true;
            }
            c.fl[c.flTail & 15u] = x;
            ++c.flTail;
        }
        c.fdivV = e.fdiv != 0u;
        c.fdivReady = cyc + e.fdiv;
        c.fdivVal = p.qPend;
        c.fdivDi = p.diPend;
        c.efuV[0] = e.efu0 != 0u;
        c.efuReady[0] = cyc + e.efu0;
        c.efuVal[0] = p.pPend[0];
        c.efuV[1] = e.efu1 != 0u;
        c.efuReady[1] = cyc + e.efu1;
        c.efuVal[1] = p.pPend[1];
        c.efuRes = cyc + e.efuRes;
        uint64_t pm = std::max(c.pendMax, p.pmax);
        if (cyc + e.pend > pm)
            pm = cyc + e.pend;
        c.pendMax = pm;
        c.bkReg = e.bk;
        c.bkVal = p.bkVal;
    }

    // ---------------------------------------------------------------- EFU (copia de ps2_vu1_lower.cpp)
    float eatan(float value)
    {
        constexpr float k[] = {0.999999344348907f, -0.333298563957214f, 0.199465364217758f, -0.13085337519646f,
                               0.096420042216778f, -0.055909886956215f, 0.021861229091883f, -0.004054057877511f};
        const float sq = value * value;
        float p = k[7];
        for (int i = 6; i >= 0; --i)
            p = k[i] + sq * p;
        return 0.785398185253143f + value * p;
    }

    float esin(float value)
    {
        constexpr float k[] = {1.0f, -0.166666567325592f, 0.008333025500178f, -0.000198074136279f, 0.000002601886990f};
        const float sq = value * value;
        float p = k[4];
        for (int i = 3; i >= 0; --i)
            p = k[i] + sq * p;
        return value * p;
    }

    float eexp(float value)
    {
        constexpr float k[] = {0.249998688697815f, 0.031257584691048f, 0.002591371303424f,
                               0.000171562001924f, 0.000005430199963f, 0.000000690600018f};
        float p = k[5];
        for (int i = 4; i >= 0; --i)
            p = k[i] + value * p;
        p = 1.0f + value * p;
        p *= p;
        p *= p;
        return p != 0.0f ? 1.0f / p : std::numeric_limits<float>::max();
    }
}

#ifndef VU1REC_BANCO
// ==================================================================================================
// Integracion con VU1Interpreter
// ==================================================================================================
uint64_t g_sfnVu1RecRuns = 0, g_sfnVu1RecMiss = 0, g_sfnVu1RecCmpBad = 0, g_sfnVu1RecSwitchInterp = 0, g_sfnVu1RecGen = 0, g_sfnVu1RecGenChanged = 0;
uint64_t g_sfnVu1Rec2Salidas = 0; // SFN: salidas del segundo traductor al primero
extern uint64_t g_sfnVu1Cyc, g_sfnVu1Pairs, g_sfnVu1Ended;

namespace
{
    bool fileFlag(const char *name)
    {
        FILE *f = std::fopen(name, "r");
        if (f)
            std::fclose(f);
        return f != nullptr;
    }


    // Que traducciones valen, par a par, para la memoria de codigo actual. Se recalcula al cambiar el
    // microcodigo (generacion). ok[k] = el par k (y el siguiente, si su etiqueta lo ejecuta) coincide.
    struct RecSelector
    {
        uint64_t gen = ~0ull;
        std::vector<std::vector<uint8_t>> ok, eq;
        std::vector<uint8_t> last; // copia de la memoria de codigo de la ultima comprobacion
        int cur = -1;
        int exacta = -1; // traduccion identica a la memoria de codigo, si la hay

        void updatePair(uint32_t i, uint32_t k, const uint8_t *code)
        {
            const vu1rec::ProgramEntry &e = vu1rec::kPrograms[i];
            eq[i][k] = std::memcmp(code + k * 8u, e.image + k * 2u, 8u) == 0 ? 1u : 0u;
        }

        void updateOk(uint32_t i, uint32_t k)
        {
            const vu1rec::ProgramEntry &e = vu1rec::kPrograms[i];
            ok[i][k] = (eq[i][k] && ((e.flags[k] & 1u) == 0u || eq[i][(k + 1u) & 2047u]) && (e.flags[k] & 2u) == 0u) ? 1u : 0u;
        }

        void refresh(const uint8_t *code, uint64_t generation)
        {
            if (generation == gen)
                return;
            gen = generation;
            ++g_sfnVu1RecGen;
            // El juego vuelve a subir microcodigo a menudo, casi siempre el mismo: solo se revisan los pares
            // que han cambiado desde la ultima vez.
            if (last.empty())
            {
                last.assign(code, code + 0x4000u);
                ok.assign(vu1rec::kProgramCount, std::vector<uint8_t>(2048u, 0u));
                eq.assign(vu1rec::kProgramCount, std::vector<uint8_t>(2048u, 0u));
                for (uint32_t i = 0; i < vu1rec::kProgramCount; ++i)
                {
                    if (!vu1rec::kPrograms[i].fn)
                        continue;
                    for (uint32_t k = 0; k < 2048u; ++k)
                        updatePair(i, k, code);
                    for (uint32_t k = 0; k < 2048u; ++k)
                        updateOk(i, k);
                }
            }
            else
            {
                if (std::memcmp(last.data(), code, 0x4000u) == 0)
                    return;
                ++g_sfnVu1RecGenChanged;
                for (uint32_t k = 0; k < 2048u; ++k)
                {
                    if (std::memcmp(last.data() + k * 8u, code + k * 8u, 8u) == 0)
                        continue;
                    for (uint32_t i = 0; i < vu1rec::kProgramCount; ++i)
                    {
                        if (!vu1rec::kPrograms[i].fn)
                            continue;
                        updatePair(i, k, code);
                        updateOk(i, k);
                        updateOk(i, (k - 1u) & 2047u);
                    }
                }
                std::memcpy(last.data(), code, 0x4000u);
            }
            // SFN (9-11): si la memoria de codigo es exactamente una imagen traducida, se prefiere esa. Antes se tomaba la
            // primera de la tabla que coincidiera en el par de entrada, a veces otra imagen parecida, y el programa
            // cambiaba de traduccion a mitad (el segundo traductor no puede seguir en otra con cosas pendientes).
            exacta = -1;
            for (uint32_t i = 0; i < vu1rec::kProgramCount && exacta < 0; ++i)
                if (vu1rec::kPrograms[i].fn && std::memcmp(code, vu1rec::kPrograms[i].image, 0x4000u) == 0)
                    exacta = static_cast<int>(i);
#ifndef VU1REC_BANCO
            if (exacta < 0)
                sfnVu1GuardarImagen(code);
#endif
            bool any = false;
            for (uint32_t i = 0; i < vu1rec::kProgramCount; ++i)
                any = any || ok[i][0];
            static int n = 0;
            if (!any && n++ < 40)
            {
                uint32_t h = 2166136261u; // FNV-1a de la imagen entera, igual que el censo (vu1code_*.bin)
                for (uint32_t i = 0; i < 0x4000u; ++i)
                {
                    h ^= code[i];
                    h *= 16777619u;
                }
                std::fprintf(stderr, "[sfn:vu1rec] imagen %08x: ninguna traduccion vale en PC 0\n", h);
            }
        }

        int pick(uint32_t pc)
        {
            if ((pc & 7u) != 0u)
                return -1;
            const uint32_t k = (pc & 0x3FFFu) >> 3;
            if (exacta >= 0 && ok[exacta][k])
                return cur = exacta;
            if (cur >= 0 && ok[cur][k])
                return cur;
            for (uint32_t i = 0; i < ok.size(); ++i)
                if (ok[i][k])
                    return cur = static_cast<int>(i);
            return -1;
        }
    };

    struct CmpSnapshot
    {
        VU1State state;
        std::vector<uint8_t> mem;
        uint64_t cycle;
        std::vector<std::vector<uint8_t>> packets;
    };
}

std::vector<std::vector<uint8_t>> *g_sfnVu1InterpCapture = nullptr;
// SFN (9-11): ciclos maximos del programa que se esta comparando (sfn_vu1cmp.txt). Un programa cortado por ese limite no se
// puede comparar con el interprete: este se para a mitad de un par con escrituras pendientes en sus colas, y los
// traductores cortan en la siguiente rama tomada y vacian las tuberias. Se cuentan aparte.
static uint32_t s_sfnCmpMaxCiclos = 0;

bool VU1Interpreter::runRecompiled(uint8_t *vuCode, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory,
                                   uint32_t maxCycles)
{
    static const bool s_off = fileFlag("sfn_vu1rec_off.txt");
    // sfn_vu1cmp.txt: compara cada programa con el interprete. 8-11: si lleva un numero, solo desde esa lectura del
    // mando (repeticion exacta), para llegar rapido a la zona que interesa.
    static const bool s_cmpOn = fileFlag("sfn_vu1cmp.txt");
    static const uint32_t s_cmpDesde = [] {
        unsigned n = 0;
        if (FILE *f = std::fopen("sfn_vu1cmp.txt", "r")) { if (std::fscanf(f, "%u", &n) != 1) n = 0; std::fclose(f); }
        return static_cast<uint32_t>(n);
    }();
    extern std::atomic<uint32_t> g_sfnLecturaMando;
    const bool s_cmp = s_cmpOn && g_sfnLecturaMando.load(std::memory_order_relaxed) >= s_cmpDesde;
    m_recCmpPending = false;
    if (s_off || m_unit != Unit::VU1 || !memory || vuCode != memory->getVU1Code())
        return false;
    static RecSelector s_sel;
    s_sel.refresh(vuCode, memory->getVU1CodeGeneration());
    int sel = s_sel.pick(m_state.pc & microAddressMask());
    if (sel < 0)
    {
        ++g_sfnVu1RecMiss;
        return false;
    }
    const uint32_t hash = vu1rec::kPrograms[sel].hash;
    // Estados que el codigo traducido no sabe continuar: se los deja al interprete.
    if (m_state.branchPending || m_state.ebit || m_state.haltAfterDelaySlot || pipelinesPending())
    {
        ++g_sfnVu1RecMiss;
        return false;
    }

    {
        // SFN (9-11, sfn_vu1captura.txt "desde cada max"): guarda la entrada de programas reales (estado, memoria de
        // datos y de codigo) en sfn_vu1captura.bin para el banco de pruebas tools/vu1banco (traductor viejo y nuevo).
        static const bool s_capOn = fileFlag("sfn_vu1captura.txt");
        if (s_capOn)
        {
            static unsigned s_desde = 0, s_cada = 1, s_max = 0, s_cont = 0, s_n = 0;
            static FILE *s_f = nullptr;
            static uint64_t s_gen = ~0ull;
            static bool s_ini = false;
            if (!s_ini)
            {
                s_ini = true;
                if (FILE *f = std::fopen("sfn_vu1captura.txt", "r")) { if (std::fscanf(f, "%u %u %u", &s_desde, &s_cada, &s_max) != 3) s_max = 0; std::fclose(f); }
                if (s_cada == 0) s_cada = 1;
            }
            extern std::atomic<uint32_t> g_sfnLecturaMando;
            if (s_n < s_max && g_sfnLecturaMando.load(std::memory_order_relaxed) >= s_desde && (s_cont++ % s_cada) == 0u)
            {
                if (!s_f)
                    s_f = std::fopen("sfn_vu1captura.bin", "wb");
                if (s_f)
                {
                    const uint64_t gen = memory->getVU1CodeGeneration();
                    if (gen != s_gen)
                    {
                        s_gen = gen;
                        std::fputc('C', s_f);
                        std::fwrite(vuCode, 1, 0x4000u, s_f);
                    }
                    std::fputc('P', s_f);
                    std::fwrite(&m_state, sizeof(VU1State), 1, s_f);
                    const uint64_t cyc = m_cycle;
                    std::fwrite(&cyc, 8, 1, s_f);
                    std::fwrite(&maxCycles, 4, 1, s_f);
                    std::fwrite(&dataSize, 4, 1, s_f);
                    std::fwrite(vuData, 1, dataSize, s_f);
                    if (++s_n == s_max)
                    {
                        std::fclose(s_f);
                        std::fprintf(stderr, "[sfn:vu1captura] %u programas guardados\n", s_n);
                    }
                }
            }
        }
    }

    // SFN (20-12, sfn_vu1lotes_ab.txt): sortea en cada programa si se usan los lotes nativos y suma el tiempo de cada grupo.
    static const bool s_lotesAb = fileFlag("sfn_vu1lotes_ab.txt");
    uint64_t abTsc = 0;
    if (s_lotesAb)
    {
        static uint32_t s_azar = 0x12345678u;
        s_azar ^= s_azar << 13; s_azar ^= s_azar >> 17; s_azar ^= s_azar << 5;
        vu1rec::g_vuLotes = (s_azar & 0x10000u) != 0u;
        abTsc = __rdtsc();
    }
    static std::unique_ptr<vu1rec::Ctx> s_ctx(new vu1rec::Ctx());
    vu1rec::Ctx &c = *s_ctx;
    static CmpSnapshot s_before;
    static uint32_t s_beforeClip = 0;
    std::vector<std::vector<uint8_t>> recPackets;
    if (s_cmp)
    {
        s_sfnCmpMaxCiclos = maxCycles;
        s_before.state = m_state;
        s_before.mem.assign(vuData, vuData + dataSize);
        s_before.cycle = m_cycle;
        s_beforeClip = m_workingClip;
    }

    c.s = &m_state;
    c.mem = vuData;
    c.memSize = dataSize;
    c.memory = memory;
    c.gs = &gs;
    c.capture = s_cmp ? &recPackets : nullptr;
    c.cyc = m_cycle;
    c.limit = m_cycle + maxCycles;
    c.pendMax = m_cycle;
    // SFN (9-11): segundo traductor (rec2, tools/vu1gen2.inl): registros en variables locales y tiempos calculados al
    // generar. Necesita DAZ (g_vuDaz) y la memoria de datos de 16 KB del VU1. Si sale antes de terminar (estado
    // volcado en c), el programa sigue con el primer traductor. Activo por defecto; sfn_vu1rec2_off.txt lo desactiva.
    // Ademas: la memoria de codigo tiene que ser identica a la imagen traducida (el codigo no comprueba par a par) y VF0 el
    // (0,0,0,1) de siempre (el generador cuenta con ello).
    static const bool s_rec2 = !fileFlag("sfn_vu1rec2_off.txt");
    const bool vf0Ok = m_state.vf[0][0] == 0.0f && m_state.vf[0][1] == 0.0f && m_state.vf[0][2] == 0.0f && m_state.vf[0][3] == 1.0f;
    bool nuevo = s_rec2 && vu1rec::g_vuDaz && dataSize == 0x4000u && vu1rec::kProgramCount2 == vu1rec::kProgramCount && sel == s_sel.exacta && vf0Ok;

    // SFN (9-11, sfn_vu1cmp2.txt): compara el segundo traductor con el primero programa a programa, bit a bit (registros,
    // STATUS, memoria de datos, ciclos, paquetes del XGKICK), tambien en los programas cortados por el limite de
    // ciclos. Se ejecuta primero el nuevo sobre una copia y despues el viejo sobre el estado real (el que vale); los
    // paquetes del viejo se envian al GS al final.
    static const bool s_cmp2On = fileFlag("sfn_vu1cmp2.txt");
    struct Cmp2Copia
    {
        VU1State st;
        std::vector<uint8_t> mem;
        std::vector<std::vector<uint8_t>> paquetes;
        uint64_t cyc = 0;
        bool stopped = false;
    };
    static Cmp2Copia s_c2;
    static std::vector<std::vector<uint8_t>> s_c2Viejo;
    bool cmp2 = false;
    if (s_cmp2On && nuevo && !s_cmp)
    {
        static std::unique_ptr<vu1rec::Ctx> s_ctx2(new vu1rec::Ctx());
        vu1rec::Ctx &d = *s_ctx2;
        s_c2.st = m_state;
        s_c2.mem.assign(vuData, vuData + dataSize);
        s_c2.paquetes.clear();
        d.s = &s_c2.st;
        d.mem = s_c2.mem.data();
        d.memSize = dataSize;
        d.memory = memory;
        d.gs = &gs;
        d.capture = &s_c2.paquetes;
        d.cyc = m_cycle;
        d.limit = m_cycle + maxCycles;
        d.pendMax = m_cycle;
        d.flHead = d.flTail = 0;
        d.fdivV = false;
        d.efuV[0] = d.efuV[1] = false;
        d.efuRes = 0;
        d.workingClip = m_state.clip;
        d.bkReg = 0;
        d.xgA = false;
        d.xgLast = 0;
        d.endPc = m_state.pc;
        d.stopped = false;
        int sel2 = sel;
        uint32_t pc2 = m_state.pc & microAddressMask();
        bool nuevo2 = true;
        for (;;)
        {
            d.ok = s_sel.ok[sel2].data();
            d.switchPc = ~0u;
            if (nuevo2)
            {
                d.salidaNueva = 0;
                vu1rec::kPrograms2[sel2].fn(d, pc2);
                if (d.salidaNueva != 0)
                    nuevo2 = false;
            }
            else
                vu1rec::kPrograms[sel2].fn(d, pc2);
            if (d.switchPc == ~0u)
                break;
            pc2 = d.switchPc;
            sel2 = s_sel.pick(pc2);
            if (sel2 < 0)
                break;
        }
        if (d.switchPc == ~0u) // si hace falta el interprete, este programa no se compara
        {
            if (!d.stopped)
            {
                vu1rec::xgFinishAll(d);
                uint64_t end = std::max(d.cyc, d.pendMax);
                if (d.xgLast > end)
                    end = d.xgLast;
                vu1rec::commitTo(d, ~0ull);
                d.cyc = end;
            }
            else
                vu1rec::commitTo(d, d.cyc);
            s_c2.st.vf[0][0] = 0.0f;
            s_c2.st.vf[0][1] = 0.0f;
            s_c2.st.vf[0][2] = 0.0f;
            s_c2.st.vf[0][3] = 1.0f;
            s_c2.st.vi[0] = 0;
            s_c2.st.pc = d.endPc & microAddressMask();
            s_c2.cyc = d.cyc;
            s_c2.stopped = d.stopped;
            cmp2 = true;
            nuevo = false; // el estado real lo calcula el traductor viejo
            s_c2Viejo.clear();
        }
    }
    if (cmp2)
        c.capture = &s_c2Viejo;
    // Las marcas de tiempo solo las usa el primer traductor; el segundo las escribe enteras si le cede el programa.
    if (!nuevo)
    {
        std::memset(c.vfR, 0, sizeof(c.vfR));
        std::memset(c.viR, 0, sizeof(c.viR));
        std::memset(c.accR, 0, sizeof(c.accR));
    }
    c.flHead = c.flTail = 0;
    c.fdivV = false;
    c.efuV[0] = c.efuV[1] = false;
    c.efuRes = 0;
    c.workingClip = m_state.clip;
    c.bkReg = 0;
    c.xgA = false;
    c.xgLast = 0;
    c.endPc = m_state.pc;
    c.stopped = false;

    // SFN: el hilo del VU1 ya trabaja con redondeo hacia cero (ver el bucle de SfnVuWorker): entonces no se toca
    // (fegetround/fesetround leen y escriben x87 y SSE, y eran ~2% del hilo). Solo se usa SSE (long double = double).
    const bool yaHaciaCero = (_mm_getcsr() & 0x6000u) == 0x6000u;
    const int previousRoundingMode = yaHaciaCero ? FE_TOWARDZERO : std::fegetround();
    const bool useVuRounding = !yaHaciaCero && std::fesetround(FE_TOWARDZERO) == 0;
    const uint64_t cyc0 = m_cycle;
    const uint32_t sfnPc0 = m_state.pc;
    uint32_t pc = m_state.pc & microAddressMask();
    for (;;)
    {
        c.ok = s_sel.ok[sel].data();
        c.switchPc = ~0u;
        if (nuevo)
        {
            c.salidaNueva = 0;
            vu1rec::kPrograms2[sel].fn(c, pc);
            if (c.salidaNueva != 0)
            {
                nuevo = false;
                ++g_sfnVu1Rec2Salidas;
            }
        }
        else
            vu1rec::kPrograms[sel].fn(c, pc);
        if (c.switchPc == ~0u)
            break;
        // El par switchPc no coincide con esta traduccion: seguir en otra que valga ahi.
        pc = c.switchPc;
        sel = s_sel.pick(pc);
        if (sel < 0)
            break;
    }
    if (c.switchPc != ~0u)
    {
        if (cmp2)
        {
            // (no deberia pasar: la copia no necesito el interprete) se envia lo capturado y se deja de comparar
            for (const auto &p : s_c2Viejo)
                memory->submitGifPacket(GifPathId::Path1, p.data(), static_cast<uint32_t>(p.size()));
            s_c2Viejo.clear();
            c.capture = nullptr;
            cmp2 = false;
        }
        // Ninguna traduccion vale en pc: se pasa el estado al interprete y continua el.
        static int n = 0;
        if (n++ < 40)
            std::fprintf(stderr, "[sfn:vu1rec] sin traduccion en pc=0x%x, sigue el interprete\n", pc);
        vu1rec::commitTo(c, c.cyc);
        vu1rec::xgTo(c, c.cyc);
        if (useVuRounding && previousRoundingMode != -1)
            std::fesetround(previousRoundingMode);
        resetScheduler();
        m_cycle = c.cyc;
        for (uint32_t r = 0; r < 32u; ++r)
            for (uint32_t k = 0; k < 4u; ++k)
                m_vfReady[r][k] = c.vfR[r][k];
        for (uint32_t r = 0; r < 16u; ++r)
            m_viReady[r] = c.viR[r];
        for (uint32_t k = 0; k < 4u; ++k)
            m_accReady[k] = c.accR[k];
        uint32_t slot = 0;
        for (uint32_t k = c.flHead; k != c.flTail && slot < m_flagPipeline.size(); ++k, ++slot)
        {
            const vu1rec::FlagEntry &e = c.fl[k & 15u];
            FlagPipelineEntry &d = m_flagPipeline[slot];
            d.readyCycle = e.ready;
            d.issueCycle = e.issue;
            d.mac = e.mac;
            d.status = e.status;
            d.extraSticky = e.extraSticky;
            d.clip = e.clip;
            d.valid = true;
            d.writesMac = e.writesMac;
            d.writesStatus = e.writesStatus;
            d.writesSticky = e.writesSticky;
            d.writesClip = e.writesClip;
        }
        if (c.fdivV)
        {
            m_fdiv.valid = true;
            m_fdiv.readyCycle = c.fdivReady;
            m_fdiv.value = c.fdivVal;
            m_fdiv.statusDi = c.fdivDi;
        }
        for (int k = 0; k < 2; ++k)
            if (c.efuV[k])
            {
                m_efu[k].valid = true;
                m_efu[k].readyCycle = c.efuReady[k];
                m_efu[k].value = c.efuVal[k];
            }
        m_efuResourceReady = c.efuRes;
        if (c.xgA)
        {
            m_xgkick.active = true;
            m_xgkick.sourceAddress = c.xgSrc;
            m_xgkick.copiedBytes = c.xgCopied;
            m_xgkick.currentTagEnd = c.xgTagEnd;
            m_xgkick.currentTagEop = c.xgEop;
            m_xgkick.totalBytes = c.xgTotal;
            m_xgkick.cycleCredit = static_cast<uint32_t>(2u - (c.xgNext - c.cyc));
            std::memcpy(m_xgkick.packet.data(), c.xgPkt, c.xgCopied);
        }
        m_workingClip = c.workingClip;
        m_viBranchBackupValid = c.bkReg != 0;
        m_viBranchBackupReg = static_cast<uint8_t>(c.bkReg);
        m_viBranchBackupValue = c.bkVal;
        m_state.pc = pc;
        m_state.branchPending = false;
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        const uint64_t remaining = c.limit > m_cycle ? c.limit - m_cycle : 1u;
        run(vuCode, 0x4000u, vuData, dataSize, gs, memory, static_cast<uint32_t>(std::min<uint64_t>(remaining, 0xFFFFFFFFu)));
        if (m_cycle < c.pendMax)
            m_cycle = c.pendMax; // escrituras del tramo traducido que el interprete no ve como pendientes
        m_state.cycles = m_cycle;
        ++g_sfnVu1RecSwitchInterp;
        if (s_cmp)
        {
            // En modo comparacion el tramo mixto no se compara (el interprete ya ha enviado sus paquetes).
            m_state = s_before.state;
            std::memcpy(vuData, s_before.mem.data(), dataSize);
            m_cycle = s_before.cycle;
            m_workingClip = s_beforeClip;
            resetScheduler();
            return false;
        }
        return true;
    }
    if (!c.stopped)
    {
        // flushPipelines: termina el XGKICK y todo lo pendiente; el ciclo final es el del ultimo en acabar.
        vu1rec::xgFinishAll(c);
        uint64_t end = std::max(c.cyc, c.pendMax);
        if (c.xgLast > end)
            end = c.xgLast;
        vu1rec::commitTo(c, ~0ull);
        c.cyc = end;
    }
    else
        vu1rec::commitTo(c, c.cyc);
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);

    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    m_state.vi[0] = 0;
    m_state.pc = c.endPc & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.branchPending = false;
    m_cycle = c.cyc;
    m_state.cycles = m_cycle;
    m_workingClip = m_state.clip;
    if (cmp2)
    {
        static uint64_t s_n = 0, s_mal = 0, s_cortados = 0;
        ++s_n;
        if (m_cycle - cyc0 > maxCycles)
            ++s_cortados;
        std::string dif;
        auto add = [&](const char *que, unsigned i, uint32_t a, uint32_t b)
        {
            if (dif.size() < 600u)
            {
                char t[96];
                std::snprintf(t, sizeof t, " %s[%u] nuevo=%08x viejo=%08x", que, i, a, b);
                dif += t;
            }
        };
        auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
        const VU1State &a = s_c2.st;
        for (unsigned i = 0; i < 32u; ++i)
            for (unsigned k = 0; k < 4u; ++k)
                if (bits(a.vf[i][k]) != bits(m_state.vf[i][k]))
                    add("vf", i * 4 + k, bits(a.vf[i][k]), bits(m_state.vf[i][k]));
        for (unsigned i = 0; i < 16u; ++i)
            if (a.vi[i] != m_state.vi[i])
                add("vi", i, static_cast<uint32_t>(a.vi[i]), static_cast<uint32_t>(m_state.vi[i]));
        for (unsigned k = 0; k < 4u; ++k)
            if (bits(a.acc[k]) != bits(m_state.acc[k]))
                add("acc", k, bits(a.acc[k]), bits(m_state.acc[k]));
        if (bits(a.q) != bits(m_state.q)) add("q", 0, bits(a.q), bits(m_state.q));
        if (bits(a.p) != bits(m_state.p)) add("p", 0, bits(a.p), bits(m_state.p));
        if (bits(a.i) != bits(m_state.i)) add("i", 0, bits(a.i), bits(m_state.i));
        if (a.r != m_state.r) add("r", 0, a.r, m_state.r);
        if (a.mac != m_state.mac) add("mac", 0, a.mac, m_state.mac);
        if ((a.status ^ m_state.status) & 0x3Fu) add( // SFN (20-12): los bits acumulados no los llevan los lotes nativos (nadie los lee)
            "status", 0, a.status, m_state.status);
        if (a.clip != m_state.clip) add("clip", 0, a.clip, m_state.clip);
        if (a.pc != m_state.pc) add("pc", 0, a.pc, m_state.pc);
        if (a.stoppedByD != m_state.stoppedByD || a.stoppedByT != m_state.stoppedByT) add("parada", 0, a.stoppedByD, m_state.stoppedByD);
        if (s_c2.cyc != m_cycle) add("ciclos", 0, static_cast<uint32_t>(s_c2.cyc - cyc0), static_cast<uint32_t>(m_cycle - cyc0));
        if (s_c2.stopped != c.stopped) add("stopped", 0, s_c2.stopped, c.stopped);
        if (std::memcmp(s_c2.mem.data(), vuData, dataSize) != 0)
            for (uint32_t o = 0; o + 4u <= dataSize; o += 4u)
            {
                uint32_t x, y;
                std::memcpy(&x, s_c2.mem.data() + o, 4);
                std::memcpy(&y, vuData + o, 4);
                if (x != y)
                {
                    add("mem", o, x, y);
                    break;
                }
            }
        if (s_c2.paquetes.size() != s_c2Viejo.size())
            add("paquetes", 0, static_cast<uint32_t>(s_c2.paquetes.size()), static_cast<uint32_t>(s_c2Viejo.size()));
        else
            for (size_t i = 0; i < s_c2Viejo.size(); ++i)
                if (s_c2.paquetes[i] != s_c2Viejo[i])
                {
                    add("paquete", static_cast<unsigned>(i), static_cast<uint32_t>(s_c2.paquetes[i].size()), static_cast<uint32_t>(s_c2Viejo[i].size()));
                    break;
                }
        if (!dif.empty() && ++s_mal <= 40u)
            std::fprintf(stderr, "[sfn:vu1cmp2] DIFERENCIA imagen=%08x pc0=0x%x:%s\n", hash, sfnPc0, dif.c_str());
        if ((s_n & 0xFFFFu) == 0u)
            std::fprintf(stderr, "[sfn:vu1cmp2] comparadas=%llu diferentes=%llu (cortados por el limite de ciclos: %llu)\n",
                         static_cast<unsigned long long>(s_n), static_cast<unsigned long long>(s_mal), static_cast<unsigned long long>(s_cortados));
        for (const auto &p : s_c2Viejo)
            memory->submitGifPacket(GifPathId::Path1, p.data(), static_cast<uint32_t>(p.size()));
        s_c2Viejo.clear();
    }
    if (s_lotesAb)
    {
        static uint64_t s_t[2], s_n[2];
        static uint32_t s_cuenta = 0;
        const int cual = vu1rec::g_vuLotes ? 1 : 0;
        const uint64_t dt = __rdtsc() - abTsc;
        if (dt < 2000000u) // sin los que pillan un cambio de hilo
        {
            s_t[cual] += dt;
            ++s_n[cual];
        }
        if ((++s_cuenta & 0x3FFFFu) == 0u)
        {
            std::fprintf(stderr, "[sfn:lotes_ab] sin=%.0f con=%.0f ticks por programa (%llu + %llu programas)\n", double(s_t[0]) / std::max<uint64_t>(1, s_n[0]),
                         double(s_t[1]) / std::max<uint64_t>(1, s_n[1]), static_cast<unsigned long long>(s_n[0]), static_cast<unsigned long long>(s_n[1]));
            s_t[0] = s_t[1] = s_n[0] = s_n[1] = 0;
        }
    }
    ++g_sfnVu1RecRuns;
    // (cada 1M ejecuciones; antes cada 8192 y llenaba el log)
    if ((g_sfnVu1RecRuns & 0xFFFFFu) == 0u)
        std::fprintf(stderr, "[sfn:vu1rec] exactas=%llu\n", static_cast<unsigned long long>(g_sfnExactN));
    if ((g_sfnVu1RecRuns & 0xFFFFFu) == 0u)
        std::fprintf(stderr, "[sfn:vu1rec] traducidas=%llu interprete=%llu mixtas=%llu gen=%llu cambios=%llu rec2=%d salidas_rec2=%llu\n",
                     static_cast<unsigned long long>(g_sfnVu1RecRuns), static_cast<unsigned long long>(g_sfnVu1RecMiss),
                     static_cast<unsigned long long>(g_sfnVu1RecSwitchInterp), static_cast<unsigned long long>(g_sfnVu1RecGen),
                     static_cast<unsigned long long>(g_sfnVu1RecGenChanged), s_rec2 ? 1 : 0, static_cast<unsigned long long>(g_sfnVu1Rec2Salidas));
    g_sfnVu1Cyc += m_cycle - cyc0;
    {
        // SFN (9-11, sfn_vu1hist.txt): histograma por programa (pc0): ejecuciones, ciclos del VU y tiempo del host.
        static const bool s_hist = [] { FILE *f = std::fopen("sfn_vu1hist.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_hist)
        {
            static uint64_t s_cnt[2048], s_cyc[2048], s_tsc[2048], s_total = 0;
            static thread_local uint64_t s_tsc0 = 0;
            const uint64_t ahora = __rdtsc();
            const uint32_t k = (sfnPc0 >> 3) & 2047u;
            ++s_cnt[k];
            s_cyc[k] += m_cycle - cyc0;
            if (s_tsc0 != 0)
                s_tsc[k] += ahora - s_tsc0; // tiempo desde el final del programa anterior (aprox. el de este)
            s_tsc0 = ahora;
            if ((++s_total % 2000000u) == 0u)
            {
                uint64_t totCyc = 0, totTsc = 0;
                for (uint32_t i = 0; i < 2048u; ++i) { totCyc += s_cyc[i]; totTsc += s_tsc[i]; }
                std::fprintf(stderr, "[sfn:vu1hist] %llu programas, %llu ciclos VU:\n", (unsigned long long)s_total, (unsigned long long)totCyc);
                for (int top = 0; top < 10; ++top)
                {
                    int mejor = -1;
                    for (int i = 0; i < 2048; ++i)
                        if (s_cyc[i] && (mejor < 0 || s_cyc[i] > s_cyc[mejor]))
                            mejor = i;
                    if (mejor < 0)
                        break;
                    std::fprintf(stderr, "  pc0=0x%04x n=%llu ciclos=%.1f%% media=%llu host=%.1f%%\n", mejor * 8,
                                 (unsigned long long)s_cnt[mejor], 100.0 * s_cyc[mejor] / (double)(totCyc ? totCyc : 1),
                                 (unsigned long long)(s_cyc[mejor] / (s_cnt[mejor] ? s_cnt[mejor] : 1)), 100.0 * s_tsc[mejor] / (double)(totTsc ? totTsc : 1));
                    s_cyc[mejor] = 0; // se pone a cero para buscar el siguiente (y reiniciar el periodo)
                    s_cnt[mejor] = 0;
                    s_tsc[mejor] = 0;
                }
                for (int i = 0; i < 2048; ++i) { s_cyc[i] = 0; s_cnt[i] = 0; s_tsc[i] = 0; }
            }
        }
    }
    {
        // 8-11: programas que pasan de 65536 ciclos (el limite antiguo, que los cortaba: no se dibujaban personajes).
        static uint32_t s_n = 0;
        static uint64_t s_max = 0;
        const uint64_t usados = m_cycle - cyc0;
        if (usados > 65536u && (usados > s_max || (++s_n % 2000u) == 0u))
        {
            s_max = std::max(s_max, usados);
            std::fprintf(stderr, "[sfn:vu1largo] programa de %llu ciclos (max %llu) pc0=0x%x\n", (unsigned long long)usados,
                         (unsigned long long)s_max, sfnPc0);
        }
    }
    ++g_sfnVu1Ended;

    if (!s_cmp)
        return true;

    // Modo comparacion: se guarda el resultado, se restaura el estado y se deja ejecutar al interprete.
    static CmpSnapshot s_rec;
    s_rec.state = m_state;
    s_rec.mem.assign(vuData, vuData + dataSize);
    s_rec.cycle = m_cycle;
    s_rec.packets = std::move(recPackets);
    m_state = s_before.state;
    std::memcpy(vuData, s_before.mem.data(), dataSize);
    m_cycle = s_before.cycle;
    m_workingClip = s_beforeClip;
    m_recCmpCycle0 = s_before.cycle;
    m_recCmpPending = true;
    m_recCmpHash = hash;
    m_recCmpStartPc = s_before.state.pc;
    static std::vector<std::vector<uint8_t>> s_interpPackets;
    s_interpPackets.clear();
    g_sfnVu1InterpCapture = &s_interpPackets;
    m_recCmpRec = &s_rec;
    m_recCmpInterpPackets = &s_interpPackets;
    return false;
}

void VU1Interpreter::finishRecompiledCompare(const uint8_t *vuData, uint32_t dataSize)
{
    if (!m_recCmpPending)
        return;
    m_recCmpPending = false;
    g_sfnVu1InterpCapture = nullptr;
    const CmpSnapshot &r = *static_cast<const CmpSnapshot *>(m_recCmpRec);
    const auto &ip = *m_recCmpInterpPackets;
    static uint64_t s_runs = 0, s_bad = 0, s_cortados = 0, s_cortadosDistintos = 0;
    ++s_runs;
    const bool cortado = (m_cycle - m_recCmpCycle0) >= s_sfnCmpMaxCiclos || (r.cycle - m_recCmpCycle0) > s_sfnCmpMaxCiclos;
    if (cortado)
        ++s_cortados;
    std::string diff;
    auto add = [&](const char *what, unsigned idx, uint32_t a, uint32_t b)
    {
        if (diff.size() < 600u)
        {
            char t[96];
            std::snprintf(t, sizeof t, " %s[%u] rec=%08x int=%08x", what, idx, a, b);
            diff += t;
        }
    };
    auto bitsOf = [](float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; };
    for (unsigned i = 0; i < 32u; ++i)
        for (unsigned k = 0; k < 4u; ++k)
            if (bitsOf(r.state.vf[i][k]) != bitsOf(m_state.vf[i][k]))
                add("vf", i * 4 + k, bitsOf(r.state.vf[i][k]), bitsOf(m_state.vf[i][k]));
    for (unsigned i = 0; i < 16u; ++i)
        if (r.state.vi[i] != m_state.vi[i])
            add("vi", i, static_cast<uint32_t>(r.state.vi[i]), static_cast<uint32_t>(m_state.vi[i]));
    for (unsigned k = 0; k < 4u; ++k)
        if (bitsOf(r.state.acc[k]) != bitsOf(m_state.acc[k]))
            add("acc", k, bitsOf(r.state.acc[k]), bitsOf(m_state.acc[k]));
    if (bitsOf(r.state.q) != bitsOf(m_state.q)) add("q", 0, bitsOf(r.state.q), bitsOf(m_state.q));
    if (bitsOf(r.state.p) != bitsOf(m_state.p)) add("p", 0, bitsOf(r.state.p), bitsOf(m_state.p));
    if (bitsOf(r.state.i) != bitsOf(m_state.i)) add("i", 0, bitsOf(r.state.i), bitsOf(m_state.i));
    if (r.state.r != m_state.r) add("r", 0, r.state.r, m_state.r);
    if (r.state.mac != m_state.mac) add("mac", 0, r.state.mac, m_state.mac);
    // STATUS no se compara: ningun microprograma del juego lo lee y vu1gen omite las banderas sin lector.
    if (r.state.clip != m_state.clip) add("clip", 0, r.state.clip, m_state.clip);
    if (r.state.pc != m_state.pc) add("pc", 0, r.state.pc, m_state.pc);
    if (r.cycle != m_cycle) add("ciclos", 0, static_cast<uint32_t>(r.cycle - m_recCmpCycle0), static_cast<uint32_t>(m_cycle - m_recCmpCycle0));
    for (uint32_t o = 0; o + 4u <= dataSize; o += 4u)
    {
        uint32_t a, b;
        std::memcpy(&a, r.mem.data() + o, 4);
        std::memcpy(&b, vuData + o, 4);
        if (a != b)
        {
            add("mem", o, a, b);
            break;
        }
    }
    if (r.packets.size() != ip.size())
        add("paquetes", 0, static_cast<uint32_t>(r.packets.size()), static_cast<uint32_t>(ip.size()));
    else
        for (size_t i = 0; i < ip.size(); ++i)
            if (r.packets[i] != ip[i])
            {
                add("paquete", static_cast<unsigned>(i), static_cast<uint32_t>(r.packets[i].size()), static_cast<uint32_t>(ip[i].size()));
                break;
            }
    if (!diff.empty() && cortado)
        ++s_cortadosDistintos;
    else if (!diff.empty())
    {
        ++s_bad;
        ++g_sfnVu1RecCmpBad;
        if (s_bad <= 40u)
            std::fprintf(stderr, "[sfn:vu1cmp] DIFERENCIA imagen=%08x pc0=0x%x:%s\n", m_recCmpHash, m_recCmpStartPc, diff.c_str());
    }
    if ((s_runs & 0x3FFu) == 0u)
        std::fprintf(stderr, "[sfn:vu1cmp] comparadas=%llu diferentes=%llu (cortados por el limite de ciclos: %llu, de ellos distintos %llu)\n",
                     static_cast<unsigned long long>(s_runs), static_cast<unsigned long long>(s_bad), static_cast<unsigned long long>(s_cortados),
                     static_cast<unsigned long long>(s_cortadosDistintos));
}
#endif // VU1REC_BANCO
