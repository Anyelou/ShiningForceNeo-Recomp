// SFN: microprogramas del VU1 traducidos a C++ (ver tools/vu1gen y src/lib/vu/rec).
//
// Cada imagen de microcodigo (16 KB) se traduce a una funcion C++ que ejecuta los pares de instrucciones
// en orden, con el mismo modelo de tiempos que VU1Interpreter (ps2_vu1_core.cpp):
//   - Los resultados se escriben al momento. Es equivalente al interprete porque cualquier lectura de un
//     registro con escritura pendiente espera (stall) hasta que esta lista, igual que alli.
//   - Lo que se ve "con retraso" se modela con colas: banderas MAC/STATUS (y FCSET), Q, P y la copia
//     del XGKICK (un qword cada 2 ciclos). Se procesan de forma perezosa, solo antes de leerlas.
// La semantica de cada instruccion es una copia de execUpper/execLower; si se cambia una, cambiar la otra.
#pragma once

#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <limits>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#define VU1REC_INLINE __forceinline
#else
#define VU1REC_INLINE inline __attribute__((always_inline))
#endif

// SFN (19-11): repeticion con indice constante (en vez de un bucle de 2-16 vueltas). El compilador ya desplegaba
// estos bucles; asi los recibe desplegados y con k constante, y no los analiza miles de veces en cada programa del
// VU1 (compilacion mas rapida). Mismo orden y mismo cuerpo.
#if defined(__clang__)
#define VU1REC_LAMBDA_INLINE __attribute__((always_inline))
#else
#define VU1REC_LAMBDA_INLINE
#endif
#include <utility>
namespace vu1rec
{
    template <uint32_t A, uint32_t B, class F>
    VU1REC_INLINE void repetir(F &&f)
    {
        [&]<uint32_t... K>(std::integer_sequence<uint32_t, K...>) VU1REC_LAMBDA_INLINE
        {
            (f(std::integral_constant<uint32_t, A + K>{}), ...);
        }(std::make_integer_sequence<uint32_t, B - A>{});
    }
}

class PS2Memory;

namespace vu1rec
{
    constexpr uint8_t lane(uint32_t component) { return static_cast<uint8_t>(1u << (3u - component)); }

    // ------------------------------------------------------------------------------------------------
    // Uso de registros por instruccion (copia constexpr de decodeUpperUsage/decodeLowerUsage).
    // ------------------------------------------------------------------------------------------------
    enum Pipe : uint8_t
    {
        PNone = 0,
        PFmac,
        PLsu,
        PFdiv,
        PEfu,
        PIalu,
        PBranch,
        PXgkick
    };

    struct Use
    {
        uint8_t rReg[2]{0, 0};
        uint8_t rLanes[2]{0, 0};
        uint8_t rCount = 0;
        uint8_t wReg = 0;
        uint8_t wLanes = 0;
        uint16_t viRead = 0;
        uint16_t viWrite = 0;
        uint8_t accRead = 0;
        uint8_t accWrite = 0;
        uint8_t latency = 0;
        uint8_t vfLatency = 0;
        uint8_t viLatency = 0;
        Pipe pipe = PNone;
        bool waitQ = false;
        bool waitP = false;
        bool delaysBranch = false;
        bool reserved = false;

        constexpr void read(uint8_t reg, uint8_t lanes)
        {
            if (lanes == 0u)
                return;
            for (uint32_t i = 0; i < rCount; ++i)
                if (rReg[i] == reg)
                {
                    rLanes[i] = static_cast<uint8_t>(rLanes[i] | lanes);
                    return;
                }
            if (rCount < 2u)
            {
                rReg[rCount] = reg;
                rLanes[rCount] = lanes;
                ++rCount;
            }
        }
        constexpr void write(uint8_t reg, uint8_t lanes)
        {
            if (reg == 0u || lanes == 0u)
                return;
            if (wReg == 0u)
            {
                wReg = reg;
                wLanes = lanes;
            }
            else if (wReg == reg)
                wLanes = static_cast<uint8_t>(wLanes | lanes);
        }
        constexpr uint8_t readLanes(uint8_t reg) const
        {
            for (uint32_t i = 0; i < rCount; ++i)
                if (rReg[i] == reg)
                    return rLanes[i];
            return 0u;
        }
        constexpr void readVi(uint8_t reg)
        {
            if (reg != 0u)
                viRead = static_cast<uint16_t>(viRead | (1u << reg));
        }
        constexpr void writeVi(uint8_t reg)
        {
            if (reg != 0u)
                viWrite = static_cast<uint16_t>(viWrite | (1u << reg));
        }
    };

    constexpr uint8_t cDEST(uint32_t i) { return static_cast<uint8_t>((i >> 21) & 0xF); }
    constexpr uint8_t cFT(uint32_t i) { return static_cast<uint8_t>((i >> 16) & 0x1F); }
    constexpr uint8_t cFS(uint32_t i) { return static_cast<uint8_t>((i >> 11) & 0x1F); }
    constexpr uint8_t cFD(uint32_t i) { return static_cast<uint8_t>((i >> 6) & 0x1F); }
    constexpr uint8_t cVIT(uint32_t i) { return static_cast<uint8_t>((i >> 16) & 0xF); }
    constexpr uint8_t cVIS(uint32_t i) { return static_cast<uint8_t>((i >> 11) & 0xF); }
    constexpr uint8_t cVID(uint32_t i) { return static_cast<uint8_t>((i >> 6) & 0xF); }
    constexpr int16_t cIMM11(uint32_t i) { return static_cast<int16_t>(static_cast<int32_t>(i << 21) >> 21); }
    constexpr uint8_t upperSpecial(uint32_t u) { return static_cast<uint8_t>((u & 3u) | ((u >> 4) & 0x7Cu)); }

    constexpr Use upperUse(uint32_t upper)
    {
        Use u;
        u.pipe = PFmac;
        u.latency = 4u;
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        const uint8_t dest = cDEST(upper), fs = cFS(upper), ft = cFT(upper), fd = cFD(upper);
        if (op <= 0x2Fu)
        {
            u.read(fs, dest);
            u.write(fd, dest);
            if (op <= 0x1Bu)
                u.read(ft, lane(op & 3u));
            else if (op >= 0x28u)
                u.read(ft, op == 0x2Eu ? 0xEu : dest);
            if ((op >= 0x08u && op <= 0x0Fu) || op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
                op == 0x29u || op == 0x2Du || op == 0x2Eu)
                u.accRead = dest;
            return u;
        }
        if (op >= 0x3Cu)
        {
            const uint8_t sp = upperSpecial(upper);
            const bool writesAcc = sp <= 0x0Fu || (sp >= 0x18u && sp <= 0x1Cu) || sp == 0x1Eu ||
                                   (sp >= 0x20u && sp <= 0x2Au) || (sp >= 0x2Cu && sp <= 0x2Eu);
            if (writesAcc)
            {
                u.read(fs, dest);
                if (sp <= 0x1Bu)
                    u.read(ft, lane(sp & 3u));
                else if (sp >= 0x28u && sp <= 0x2Eu)
                    u.read(ft, sp == 0x2Eu ? 0xEu : dest);
                u.accWrite = dest;
                if ((sp >= 0x08u && sp <= 0x0Fu) || sp == 0x21u || sp == 0x23u || sp == 0x25u || sp == 0x27u ||
                    sp == 0x29u || sp == 0x2Du)
                    u.accRead = dest;
            }
            else if ((sp >= 0x10u && sp <= 0x17u) || sp == 0x1Du)
            {
                u.read(fs, dest);
                u.write(ft, dest);
            }
            else if (sp == 0x1Fu)
            {
                u.read(fs, 0xEu);
                u.read(ft, 0x1u);
            }
            else if (sp != 0x2Fu && sp != 0x30u)
                u.reserved = true;
            return u;
        }
        u.reserved = true;
        return u;
    }

    constexpr Use lowerUse(uint32_t lower)
    {
        Use u;
        if (lower == 0u || lower == 0x8000033Cu)
            return u;
        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        const uint8_t vfT = cFT(lower), vfS = cFS(lower), viT = cVIT(lower), viS = cVIS(lower), viD = cVID(lower);
        const uint8_t dest = cDEST(lower);
        switch (opHi)
        {
        case 0x00: u.pipe = PLsu; u.latency = 4; u.readVi(viS); u.write(vfT, dest); return u;
        case 0x01: u.pipe = PLsu; u.latency = 1; u.readVi(viT); u.read(vfS, dest); return u;
        case 0x04: u.pipe = PLsu; u.latency = 4; u.readVi(viS); u.writeVi(viT); return u;
        case 0x05: u.pipe = PLsu; u.latency = 1; u.readVi(viS); u.readVi(viT); return u;
        case 0x08:
        case 0x09: u.pipe = PIalu; u.latency = 1; u.delaysBranch = true; u.readVi(viS); u.writeVi(viT); return u;
        case 0x10:
        case 0x12:
        case 0x13: u.pipe = PIalu; u.latency = 1; u.writeVi(1); return u;
        case 0x11: u.pipe = PFmac; u.latency = 4; return u;
        case 0x14:
        case 0x16:
        case 0x17: u.pipe = PIalu; u.latency = 1; u.writeVi(viT); return u;
        case 0x15: u.pipe = PFmac; u.latency = 4; return u;
        case 0x18:
        case 0x1A:
        case 0x1B: u.pipe = PIalu; u.latency = 1; u.readVi(viS); u.writeVi(viT); return u;
        case 0x1C: u.pipe = PIalu; u.latency = 1; u.writeVi(viT); return u;
        case 0x20: u.pipe = PBranch; return u;
        case 0x21: u.pipe = PBranch; u.latency = 1; u.writeVi(viT); return u;
        case 0x24: u.pipe = PBranch; u.readVi(viS); return u;
        case 0x25: u.pipe = PBranch; u.latency = 1; u.readVi(viS); u.writeVi(viT); return u;
        case 0x28:
        case 0x29: u.pipe = PBranch; u.readVi(viS); u.readVi(viT); return u;
        case 0x2C:
        case 0x2D:
        case 0x2E:
        case 0x2F: u.pipe = PBranch; u.readVi(viS); return u;
        case 0x40: break;
        default: u.reserved = true; return u;
        }
        const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
        if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
        {
            u.pipe = PIalu; u.latency = 1; u.delaysBranch = true;
            u.readVi(viS); u.readVi(viT); u.writeVi(viD);
            return u;
        }
        if (direct == 0x32u)
        {
            u.pipe = PIalu; u.latency = 1; u.delaysBranch = true;
            u.readVi(viS); u.writeVi(viT);
            return u;
        }
        if (direct < 0x3Cu)
        {
            u.reserved = true;
            return u;
        }
        const uint8_t sp = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
        switch (sp)
        {
        case 0x30:
        case 0x31: u.pipe = PFmac; u.latency = 4; u.read(vfS, sp == 0x31u ? 0xFu : dest); u.write(vfT, dest); break;
        case 0x34:
        case 0x36: u.pipe = PLsu; u.latency = 4; u.viLatency = 1; u.delaysBranch = true; u.readVi(viS); u.writeVi(viS); u.write(vfT, dest); break;
        case 0x35:
        case 0x37: u.pipe = PLsu; u.latency = 1; u.delaysBranch = true; u.readVi(viT); u.writeVi(viT); u.read(vfS, dest); break;
        case 0x38: u.pipe = PFdiv; u.latency = 7; u.read(vfS, lane((lower >> 21) & 3u)); u.read(vfT, lane((lower >> 23) & 3u)); break;
        case 0x39: u.pipe = PFdiv; u.latency = 7; u.read(vfT, lane((lower >> 23) & 3u)); break;
        case 0x3A: u.pipe = PFdiv; u.latency = 13; u.read(vfS, lane((lower >> 21) & 3u)); u.read(vfT, lane((lower >> 23) & 3u)); break;
        case 0x3B: u.pipe = PFdiv; u.waitQ = true; break;
        case 0x3C: u.pipe = PIalu; u.latency = 1; u.delaysBranch = true; u.read(vfS, lane((lower >> 21) & 3u)); u.writeVi(viT); break;
        case 0x3D: u.pipe = PFmac; u.latency = 4; u.readVi(viS); u.write(vfT, dest); break;
        case 0x3E: u.pipe = PLsu; u.latency = 4; u.readVi(viS); u.writeVi(viT); break;
        case 0x3F: u.pipe = PLsu; u.latency = 1; u.readVi(viS); u.readVi(viT); break;
        case 0x40:
        case 0x41: u.pipe = PFmac; u.latency = 4; u.write(vfT, dest); break;
        case 0x42:
        case 0x43: u.pipe = PIalu; u.latency = 1; u.read(vfS, lane((lower >> 21) & 3u)); break;
        case 0x64: u.pipe = PFmac; u.latency = 4; u.write(vfT, dest); break;
        case 0x68:
        case 0x69: u.pipe = PIalu; u.latency = 1; u.writeVi(viT); break;
        case 0x6C: u.pipe = PXgkick; u.latency = 2; u.readVi(viS); break;
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76:
        case 0x77: case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D:
            u.pipe = PEfu;
            switch (sp)
            {
            case 0x70: u.latency = 11; break;
            case 0x71: case 0x72: case 0x77: u.latency = 18; break;
            case 0x73: u.latency = 24; break;
            case 0x74: case 0x75: case 0x7C: u.latency = 54; break;
            case 0x76: case 0x78: case 0x7A: u.latency = 12; break;
            case 0x79: u.latency = 29; break;
            case 0x7D: u.latency = 44; break;
            default: break;
            }
            if (sp >= 0x70u && sp <= 0x73u) u.read(vfS, 0xEu);
            else if (sp == 0x74u) u.read(vfS, 0xCu);
            else if (sp == 0x75u) u.read(vfS, 0xAu);
            else if (sp == 0x76u) u.read(vfS, 0xFu);
            else u.read(vfS, lane((lower >> 21) & 3u));
            break;
        case 0x7B: u.pipe = PEfu; u.waitP = true; break;
        default: u.reserved = true; break;
        }
        return u;
    }

    // ------------------------------------------------------------------------------------------------
    // Estado de ejecucion
    // ------------------------------------------------------------------------------------------------
    struct FlagEntry
    {
        uint64_t ready, issue;
        uint32_t mac, status, extraSticky, clip;
        bool writesMac, writesStatus, writesSticky, writesClip;
    };

    struct Ctx
    {
        VU1State *s = nullptr;
        uint8_t *mem = nullptr;
        uint32_t memSize = 0;
        PS2Memory *memory = nullptr;
        GS *gs = nullptr;
        std::vector<std::vector<uint8_t>> *capture = nullptr; // modo comparacion: guarda los paquetes en vez de enviarlos

        uint64_t cyc = 0;
        uint64_t limit = 0;      // ciclo maximo (proteccion contra bucles infinitos)
        uint64_t pendMax = 0;    // ultimo ciclo en el que termina algo pendiente
        uint64_t vfR[32][4]{};
        uint64_t viR[16]{};
        uint64_t accR[4]{};

        FlagEntry fl[16]{};
        uint32_t flHead = 0, flTail = 0; // cola circular (orden de emision = orden de llegada)

        bool fdivV = false;
        uint64_t fdivReady = 0;
        float fdivVal = 0.0f;
        uint32_t fdivDi = 0;

        bool efuV[2]{false, false};
        uint64_t efuReady[2]{0, 0};
        float efuVal[2]{0.0f, 0.0f};
        uint64_t efuRes = 0;

        uint32_t workingClip = 0;
        int32_t bkReg = 0, bkVal = 0; // VI escrito por el par anterior (lo que lee una rama justo detras)

        // XGKICK
        bool xgA = false;
        uint32_t xgSrc = 0, xgCopied = 0, xgTagEnd = 0, xgTotal = 0;
        bool xgEop = false;
        uint64_t xgNext = 0; // ciclo de la siguiente copia
        uint64_t xgLast = 0; // ciclo de la ultima copia hecha
        uint8_t xgPkt[0x10000];

        const uint8_t *ok = nullptr; // por par: la traduccion vale para la memoria de codigo actual
        uint32_t switchPc = ~0u;     // != ~0u: el par switchPc no vale aqui, seguir en otra traduccion
        uint32_t endPc = 0;
        bool stopped = false; // instruccion reservada o error: termina sin vaciar tuberias
        int salidaNueva = 0;  // SFN (9-11): el segundo traductor (rec2) ha salido con el estado volcado aqui; sigue el primero
    };

    // Funciones fuera de linea (ps2_vu1_rec.cpp)
    void commitToLento(Ctx &c, uint64_t t);
    void xgTo(Ctx &c, uint64_t t);

    // SFN: la mayoria de las veces no hay nada listo en las colas; esa comprobacion va en linea y solo se llama a
    // la funcion completa si hay algo que confirmar (era ~5% del hilo del juego como llamada).
    VU1REC_INLINE void commitTo(Ctx &c, uint64_t t)
    {
        if ((c.flHead != c.flTail && c.fl[c.flHead & 15u].ready <= t) || (c.fdivV && c.fdivReady <= t) ||
            (c.efuV[0] && c.efuReady[0] <= t) || (c.efuV[1] && c.efuReady[1] <= t))
            commitToLento(c, t);
    }
    void xgFinishAll(Ctx &c);
    void xgStart(Ctx &c, uint32_t qwordAddress);
    void reserved(Ctx &c, uint32_t pc, bool upper, uint32_t instr);
    void budget(Ctx &c, uint32_t pc);
    uint8_t fmacExactFlags(const VU1State &s, uint32_t upper, uint32_t component, float &value, bool &handled);
    uint32_t fmacProductSticky(const VU1State &s, uint32_t upper, uint8_t dest);

    VU1REC_INLINE float norm(float value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        const uint32_t e = (bits >> 23) & 0xFFu;
        if (e == 0u)
            bits &= 0x80000000u;
        else if (e == 0xFFu)
            bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
        std::memcpy(&value, &bits, 4);
        return value;
    }

    // SFN: normalizacion para los operandos de las operaciones aritmeticas de la upper (ADD/SUB/MUL/MADD/MSUB...).
    // El hilo del juego trabaja con DAZ (desnormales como cero) y redondeo hacia cero, asi que la aritmetica ya
    // trata los desnormales como norm(); solo hace falta recortar exponente 255 (la PS2 no tiene infinitos).
    // Sin DAZ (sfn_redondeo_ieee.txt) se usa norm() completa. MAX/MIN, ABS, FTOI y lo que se guarda siguen con norm().
    extern bool g_vuDaz; // ps2_vu1_rec.cpp: true si el hilo del juego tiene DAZ activo
    VU1REC_INLINE float normA(float value)
    {
        if (!g_vuDaz)
            return norm(value);
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        if ((bits & 0x7F800000u) == 0x7F800000u)
        {
            bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
            std::memcpy(&value, &bits, 4);
        }
        return value;
    }

    // SFN: lo mismo que normA/norm, pero en los 4 carriles a la vez (SSE4.1).
    VU1REC_INLINE __m128 normAv(__m128 v)
    {
        const __m128i b = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i e = _mm_and_si128(b, expMask);
        const __m128i sign = _mm_and_si128(b, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        const __m128i esInf = _mm_cmpeq_epi32(e, expMask);
        __m128i out = _mm_blendv_epi8(b, _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF)), esInf);
        if (!g_vuDaz)
            out = _mm_blendv_epi8(out, sign, _mm_cmpeq_epi32(e, _mm_setzero_si128())); // desnormales -> +-0 (como norm)
        return _mm_castsi128_ps(out);
    }

    // Operacion FMAC de la upper en los 4 carriles: 0 suma, 1 resta, 2 MADD (acc + a*b), 3 MSUB (acc - a*b), 4 MUL.
    // MADD/MSUB fusionados (FMA, un solo redondeo): el compilador ya fusionaba "acc + a*b" en la version escalar y
    // en el interprete (/arch:AVX2), y con producto y suma separados salian distintos en el ultimo bit.
    template <int Kind>
    VU1REC_INLINE void fmacV(const VU1State &s, uint8_t fs, __m128 b, float *r)
    {
        const __m128 a = normAv(_mm_loadu_ps(s.vf[fs]));
        __m128 res;
        if constexpr (Kind == 0) res = _mm_add_ps(a, b);
        else if constexpr (Kind == 1) res = _mm_sub_ps(a, b);
        else if constexpr (Kind == 2) res = _mm_fmadd_ps(a, b, normAv(_mm_loadu_ps(s.acc)));
        else if constexpr (Kind == 3) res = _mm_fnmadd_ps(a, b, normAv(_mm_loadu_ps(s.acc)));
        else res = _mm_mul_ps(a, b);
        _mm_storeu_ps(r, res);
    }
    // Tipo de operacion segun el codigo (bc: x/y/z/w de un registro; qi: Q o I; vv: vector completo).
    constexpr int kindBC(uint8_t o) { return o <= 0x03u ? 0 : o <= 0x07u ? 1 : o <= 0x0Bu ? 2 : o <= 0x0Fu ? 3 : 4; }
    constexpr int kindQI(uint8_t o)
    {
        return (o == 0x1Cu || o == 0x1Eu) ? 4 : (o == 0x20u || o == 0x22u) ? 0 : (o == 0x21u || o == 0x23u) ? 2 : (o == 0x24u || o == 0x26u) ? 1 : 3;
    }
    constexpr int kindVV(uint8_t o) { return o == 0x28u ? 0 : o == 0x29u ? 2 : o == 0x2Au ? 4 : o == 0x2Cu ? 1 : 3; }

    VU1REC_INLINE float normResult(float value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        const uint32_t sign = bits & 0x80000000u;
        const uint32_t e = (bits >> 23) & 0xFFu;
        if ((bits & 0x7FFFFFFFu) != 0u)
        {
            if (e == 0u)
                bits = sign;
            else if (e == 0xFFu)
                bits = sign | 0x7F7FFFFFu;
        }
        std::memcpy(&value, &bits, 4);
        return value;
    }

    inline uint32_t normResultFlags(float &value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        const uint32_t sign = bits & 0x80000000u;
        const uint32_t magnitude = bits & 0x7FFFFFFFu;
        const uint32_t e = (bits >> 23) & 0xFFu;
        uint32_t f = sign != 0u ? 0x2u : 0u;
        if (magnitude == 0u)
            f |= 0x1u;
        else if (e == 0u)
        {
            f |= 0x5u;
            bits = sign;
        }
        else if (e == 0xFFu)
        {
            f |= 0x8u;
            bits = sign | 0x7F7FFFFFu;
        }
        std::memcpy(&value, &bits, 4);
        return f;
    }

    VU1REC_INLINE void pushFlag(Ctx &c, const FlagEntry &e)
    {
        if (c.flTail - c.flHead >= 16u)
            commitTo(c, c.cyc);
        c.fl[c.flTail & 15u] = e;
        ++c.flTail;
        if (e.ready > c.pendMax)
            c.pendMax = e.ready;
    }

    // normalizeFmacResult + updateFmacFlags del interprete. Se llama antes de escribir ningun resultado del par.
    // Copia en plantilla de fmacExactFlags (calculateFmacExactResult + normalizeFmacExactResult): la operacion se
    // resuelve al compilar. Se usa cuando el resultado en float no es normal (cero, desnormal o infinito), que en
    // este juego pasa decenas de veces por programa (sobre todo resultados cero).
    template <uint32_t U>
    VU1REC_INLINE uint8_t fmacExactT(const VU1State &s, uint32_t component, float &value, bool &handled)
    {
        constexpr uint8_t op = static_cast<uint8_t>(U & 0x3Fu);
        constexpr uint8_t sel = op < 0x3Cu ? op : upperSpecial(U);
        constexpr uint8_t fs = cFS(U), ft = cFT(U);
        auto vs = [&](uint32_t l) { return static_cast<long double>(norm(s.vf[fs][l])); };
        auto vt = [&](uint32_t l) { return static_cast<long double>(norm(s.vf[ft][l])); };
        auto acc = [&](uint32_t l) { return static_cast<long double>(norm(s.acc[l])); };
        long double result = 0.0L;
        handled = true;
        if constexpr (sel <= 0x03u) result = vs(component) + vt(sel & 3u);
        else if constexpr (sel <= 0x07u) result = vs(component) - vt(sel & 3u);
        else if constexpr (sel <= 0x0Bu) result = acc(component) + vs(component) * vt(sel & 3u);
        else if constexpr (sel <= 0x0Fu) result = acc(component) - vs(component) * vt(sel & 3u);
        else if constexpr (sel >= 0x18u && sel <= 0x1Bu) result = vs(component) * vt(sel & 3u);
        else if constexpr (sel == 0x1Cu) result = vs(component) * static_cast<long double>(norm(s.q));
        else if constexpr (sel == 0x1Eu) result = vs(component) * static_cast<long double>(norm(s.i));
        else if constexpr (sel == 0x20u) result = vs(component) + static_cast<long double>(norm(s.q));
        else if constexpr (sel == 0x21u) result = acc(component) + vs(component) * static_cast<long double>(norm(s.q));
        else if constexpr (sel == 0x22u) result = vs(component) + static_cast<long double>(norm(s.i));
        else if constexpr (sel == 0x23u) result = acc(component) + vs(component) * static_cast<long double>(norm(s.i));
        else if constexpr (sel == 0x24u) result = vs(component) - static_cast<long double>(norm(s.q));
        else if constexpr (sel == 0x25u) result = acc(component) - vs(component) * static_cast<long double>(norm(s.q));
        else if constexpr (sel == 0x26u) result = vs(component) - static_cast<long double>(norm(s.i));
        else if constexpr (sel == 0x27u) result = acc(component) - vs(component) * static_cast<long double>(norm(s.i));
        else if constexpr (sel == 0x28u) result = vs(component) + vt(component);
        else if constexpr (sel == 0x29u) result = acc(component) + vs(component) * vt(component);
        else if constexpr (sel == 0x2Au) result = vs(component) * vt(component);
        else if constexpr (sel == 0x2Cu) result = vs(component) - vt(component);
        else if constexpr (sel == 0x2Du) result = acc(component) - vs(component) * vt(component);
        else if constexpr (sel == 0x2Eu)
        {
            constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            if constexpr (op < 0x3Cu)
                result = component == 3u ? 0.0L : acc(component) - vs(left[component]) * vt(right[component]);
            else
                result = component == 3u ? 0.0L : vs(left[component]) * vt(right[component]);
        }
        else
        {
            handled = false;
            return 0u;
        }
        // 8-11: signo y magnitud con bits (long double = double aqui); std::signbit/fabs en long double eran una llamada.
        const double rd = static_cast<double>(result);
        uint64_t rb;
        std::memcpy(&rb, &rd, 8);
        const bool negative = (rb >> 63) != 0u;
        rb &= 0x7FFFFFFFFFFFFFFFull;
        double md;
        std::memcpy(&md, &rb, 8);
        const long double magnitude = md;
        uint8_t flags = negative ? 0x2u : 0u;
        uint32_t bits = negative ? 0x80000000u : 0u;
        if (magnitude == 0.0L)
        {
            flags |= 0x1u;
            std::memcpy(&value, &bits, 4);
        }
        else if (magnitude > static_cast<long double>(std::numeric_limits<float>::max()))
        {
            flags |= 0x8u;
            bits |= 0x7F7FFFFFu;
            std::memcpy(&value, &bits, 4);
        }
        else if (magnitude < static_cast<long double>(std::numeric_limits<float>::min()))
        {
            flags |= 0x5u;
            std::memcpy(&value, &bits, 4);
        }
        return flags;
    }

    template <uint32_t U, bool Live>
    __declspec(noinline) void fmacFlagsLento(Ctx &c, float *result);

    // Live = false: ningun lector puede ver estas banderas (lo decide vu1gen); solo se normaliza el resultado.
    template <uint32_t U, bool Live>
    VU1REC_INLINE void fmacFlags(Ctx &c, float *result)
    {
        constexpr uint8_t dest = cDEST(U);
        if constexpr (dest == 0u)
            return;
        {
            // SFN: camino rapido (SIMD). Si los carriles de dest son todos numeros normales (lo habitual), el resultado no
            // se toca y las banderas salen solo del signo (S en STATUS, bit de signo en MAC). Ceros, desnormales y
            // exponente 255 siguen por el camino exacto de abajo.
            constexpr int carriles = ((dest & 8u) ? 1 : 0) | ((dest & 4u) ? 2 : 0) | ((dest & 2u) ? 4 : 0) | ((dest & 1u) ? 8 : 0);
            const __m128i rb = _mm_castps_si128(_mm_loadu_ps(result));
            const __m128i expMask = _mm_set1_epi32(0x7F800000);
            const __m128i e = _mm_and_si128(rb, expMask);
            // 8-11: sin lectores de banderas (Live = false) y con DAZ/FTZ, un resultado cero ya sale con el signo exacto
            // (el desbordamiento por abajo se queda en +-0 con su signo, igual que el camino exacto): solo el exponente
            // 255 necesita el camino lento.
            const __m128i esExp255 = _mm_cmpeq_epi32(e, expMask);
            const __m128i raro = (!Live && g_vuDaz) ? esExp255 : _mm_or_si128(_mm_cmpeq_epi32(e, _mm_setzero_si128()), esExp255);
            if ((_mm_movemask_ps(_mm_castsi128_ps(raro)) & carriles) == 0)
            {
                if constexpr (Live)
                {
                    // movemask: bit k = carril k (x = 0); en MAC el carril x es el bit 3 (lane(0) = 8).
                    const int signos = _mm_movemask_ps(_mm_castsi128_ps(rb)) & carriles;
                    const uint32_t mac = ((((signos & 1) ? 8u : 0u) | ((signos & 2) ? 4u : 0u) | ((signos & 4) ? 2u : 0u) |
                                           ((signos & 8) ? 1u : 0u))
                                          << 4);
                    pushFlag(c, FlagEntry{c.cyc + 4u, c.cyc, mac, signos != 0 ? 0x2u : 0u, 0u, 0u, true, true, false, false});
                }
                return;
            }
            // 8-11: productos (MUL*) y productos con acumulador (MADD*/MSUB*) con un factor cero en los carriles que dan
            // cero: el resultado es un cero exacto (producto cero, o acc +- 0 = acc exacto), no un desbordamiento por
            // abajo, y su signo ya es el exacto. Banderas: Z en esos carriles y S por el signo. Sin camino lento.
            if constexpr (Live)
            {
                constexpr uint8_t op6 = static_cast<uint8_t>(U & 0x3Fu);
                constexpr uint8_t sel = op6 < 0x3Cu ? op6 : upperSpecial(U);
                constexpr int tipoT = ((sel >= 0x08u && sel <= 0x0Fu) || (sel >= 0x18u && sel <= 0x1Bu)) ? 1
                                      : (sel == 0x1Cu || sel == 0x21u || sel == 0x25u)                    ? 2
                                      : (sel == 0x1Eu || sel == 0x23u || sel == 0x27u)                    ? 3
                                      : (sel == 0x29u || sel == 0x2Au || sel == 0x2Du)                    ? 4
                                                                                                           : 0;
                if constexpr (tipoT != 0)
                {
                    const int mRaro = _mm_movemask_ps(_mm_castsi128_ps(raro)) & carriles;
                    const int m255 = _mm_movemask_ps(_mm_castsi128_ps(esExp255)) & carriles;
                    if (g_vuDaz && m255 == 0)
                    {
                        const VU1State &s = *c.s;
                        const __m128 vsv = _mm_loadu_ps(s.vf[cFS(U)]);
                        __m128 vtv;
                        if constexpr (tipoT == 1) vtv = _mm_set1_ps(s.vf[cFT(U)][sel & 3u]);
                        else if constexpr (tipoT == 2) vtv = _mm_set1_ps(s.q);
                        else if constexpr (tipoT == 3) vtv = _mm_set1_ps(s.i);
                        else vtv = _mm_loadu_ps(s.vf[cFT(U)]);
                        const __m128i zs = _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(vsv), expMask), _mm_setzero_si128());
                        const __m128i zt = _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(vtv), expMask), _mm_setzero_si128());
                        const int fz = _mm_movemask_ps(_mm_castsi128_ps(_mm_or_si128(zs, zt)));
                        if ((mRaro & ~fz) == 0)
                        {
                            auto empaquetar = [](int m) {
                                return ((m & 1) ? 8u : 0u) | ((m & 2) ? 4u : 0u) | ((m & 4) ? 2u : 0u) | ((m & 8) ? 1u : 0u);
                            };
                            const int signos = _mm_movemask_ps(_mm_castsi128_ps(rb)) & carriles;
                            const uint32_t mac = empaquetar(mRaro) | (empaquetar(signos) << 4);
                            const uint32_t status = (mRaro != 0 ? 0x1u : 0u) | (signos != 0 ? 0x2u : 0u);
                            pushFlag(c, FlagEntry{c.cyc + 4u, c.cyc, mac, status, 0u, 0u, true, true, false, false});
                            return;
                        }
                    }
                }
            }
        }
        fmacFlagsLento<U, Live>(c, result);
    }

    // SFN: camino exacto (ceros, desnormales, exponente 255) fuera de linea. En linea, cada par con banderas llevaba
    // ~2 KB de codigo frio (calculos en long double por carril) y el programa del VU1 ocupaba ~400 KB: no cabia en la
    // cache de instrucciones y la CPU se pasaba el tiempo trayendo codigo.
    template <uint32_t U, bool Live>
    __declspec(noinline) void fmacFlagsLento(Ctx &c, float *result)
    {
        constexpr uint8_t dest = cDEST(U);
        if constexpr (!Live)
        {
            for (uint32_t k = 0; k < 4u; ++k)
            {
                if ((dest & lane(k)) == 0u)
                    continue;
                uint32_t bits;
                std::memcpy(&bits, &result[k], 4);
                const uint32_t e = (bits >> 23) & 0xFFu;
                if (e != 0u && e != 0xFFu)
                    continue;
                bool handled = false;
                (void)fmacExactT<U>(*c.s, k, result[k], handled);
                if (!handled)
                    (void)normResultFlags(result[k]);
            }
        }
        else
        {
            uint8_t lf[4]{0, 0, 0, 0};
            for (uint32_t k = 0; k < 4u; ++k)
            {
                if ((dest & lane(k)) == 0u)
                    continue;
                uint32_t bits;
                std::memcpy(&bits, &result[k], 4);
                const uint32_t e = (bits >> 23) & 0xFFu;
                if (e != 0u && e != 0xFFu)
                {
                    lf[k] = static_cast<uint8_t>((bits & 0x80000000u) ? 0x2u : 0u);
                    continue;
                }
                bool handled = false;
                const uint8_t f = fmacExactT<U>(*c.s, k, result[k], handled);
                if (handled)
                {
                    lf[k] = f;
                    continue;
                }
                lf[k] = static_cast<uint8_t>(normResultFlags(result[k]));
            }
            constexpr uint8_t op = static_cast<uint8_t>(U & 0x3Fu);
            constexpr uint8_t sp = op >= 0x3Cu ? upperSpecial(U) : 0xFFu;
            constexpr bool productSum =
                (op >= 0x08u && op <= 0x0Fu) || op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
                op == 0x29u || op == 0x2Du || op == 0x2Eu || (sp >= 0x08u && sp <= 0x0Fu) || sp == 0x21u ||
                sp == 0x23u || sp == 0x25u || sp == 0x27u || sp == 0x29u || sp == 0x2Du;
            // SFN: estos bits extra solo van a los "sticky" de STATUS, y ningun microprograma del juego lee STATUS
            // (ver vu1gen.cpp): calcularlos costaba ~5% del hilo del juego. kStickyProducto los vuelve a activar.
            constexpr bool kStickyProducto = false;
            uint32_t extra = 0u;
            if constexpr (productSum && kStickyProducto)
                extra = fmacProductSticky(*c.s, U, dest);
            uint32_t mac = 0u, status = 0u;
            for (uint32_t k = 0; k < 4u; ++k)
            {
                const uint8_t l = lane(k);
                if ((dest & l) == 0u)
                    continue;
                const uint32_t f = lf[k];
                if (f & 0x1u) mac |= l;
                if (f & 0x2u) mac |= static_cast<uint32_t>(l) << 4;
                if (f & 0x4u) mac |= static_cast<uint32_t>(l) << 8;
                if (f & 0x8u) mac |= static_cast<uint32_t>(l) << 12;
                status |= f;
            }
            pushFlag(c, FlagEntry{c.cyc + 4u, c.cyc, mac, status, extra, 0u, true, true, false, false});
        }
    }

    template <uint8_t dest>
    VU1REC_INLINE void applyDest(float *dst, const float *r)
    {
        if constexpr ((dest & 8u) != 0u) dst[0] = r[0];
        if constexpr ((dest & 4u) != 0u) dst[1] = r[1];
        if constexpr ((dest & 2u) != 0u) dst[2] = r[2];
        if constexpr ((dest & 1u) != 0u) dst[3] = r[3];
    }

    inline int32_t floatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    // Resultado de la parte upper: se calcula antes de ejecutar la lower y se aplica despues.
    struct UpperOut
    {
        float r[4];
    };

    // Devuelve en o.r el resultado (si escribe VF o ACC). Banderas y CLIP se emiten aqui, como en execUpper.
    template <uint32_t U, bool Live>
    VU1REC_INLINE void upper(Ctx &c, UpperOut &o)
    {
        constexpr uint8_t op = static_cast<uint8_t>(U & 0x3Fu);
        constexpr uint8_t dest = cDEST(U);
        constexpr uint8_t fs = cFS(U), ft = cFT(U);
        VU1State &s = *c.s;
        float *r = o.r;
        auto vs = [&](uint32_t k) { return norm(s.vf[fs][k]); };
        auto vt = [&](uint32_t k) { return norm(s.vf[ft][k]); };
        auto acc = [&](uint32_t k) { return norm(s.acc[k]); };
        // Operandos de las operaciones aritmeticas (ver normA).
        auto vsA = [&](uint32_t k) { return normA(s.vf[fs][k]); };
        auto vtA = [&](uint32_t k) { return normA(s.vf[ft][k]); };
        auto accA = [&](uint32_t k) { return normA(s.acc[k]); };
        (void)vsA; (void)vtA; (void)accA;
        if constexpr (op <= 0x0Fu || (op >= 0x18u && op <= 0x1Bu))
        {
            fmacV<kindBC(op)>(s, fs, _mm_set1_ps(vtA(op & 3u)), r);
            fmacFlags<U, Live>(c, r);
        }
        else if constexpr (op >= 0x10u && op <= 0x17u)
        {
            const float bc = vt(op & 3u);
            vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); {
                const float a = vs(k);
                if constexpr (op <= 0x13u) r[k] = (a > bc) ? a : bc;
                else r[k] = (a < bc) ? a : bc;
            } });
        }
        else if constexpr (op == 0x1Du || op == 0x1Fu)
        {
            const float i = norm(s.i);
            vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); {
                const float a = vs(k);
                if constexpr (op == 0x1Du) r[k] = (a > i) ? a : i;
                else r[k] = (a < i) ? a : i;
            } });
        }
        else if constexpr (op == 0x1Cu || op == 0x1Eu || (op >= 0x20u && op <= 0x27u))
        {
            constexpr bool useQ = op == 0x1Cu || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u;
            const float x = useQ ? normA(s.q) : normA(s.i);
            fmacV<kindQI(op)>(s, fs, _mm_set1_ps(x), r);
            fmacFlags<U, Live>(c, r);
        }
        else if constexpr (op == 0x28u || op == 0x29u || op == 0x2Au || op == 0x2Cu || op == 0x2Du)
        {
            fmacV<kindVV(op)>(s, fs, normAv(_mm_loadu_ps(s.vf[ft])), r);
            fmacFlags<U, Live>(c, r);
        }
        else if constexpr (op == 0x2Bu || op == 0x2Fu)
        {
            vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); {
                const float a = vs(k), b = vt(k);
                if constexpr (op == 0x2Bu) r[k] = (a > b) ? a : b;
                else r[k] = (a < b) ? a : b;
            } });
        }
        else if constexpr (op == 0x2Eu)
        {
            r[0] = accA(0) - vsA(1) * vtA(2);
            r[1] = accA(1) - vsA(2) * vtA(0);
            r[2] = accA(2) - vsA(0) * vtA(1);
            r[3] = 0.0f;
            fmacFlags<U, Live>(c, r);
        }
        else if constexpr (op >= 0x3Cu)
        {
            constexpr uint8_t sp = upperSpecial(U);
            if constexpr (sp <= 0x0Fu || (sp >= 0x18u && sp <= 0x1Bu))
            {
                fmacV<kindBC(sp)>(s, fs, _mm_set1_ps(vtA(sp & 3u)), r);
                fmacFlags<U, Live>(c, r);
            }
            else if constexpr (sp >= 0x10u && sp <= 0x13u)
            {
                constexpr float div = sp == 0x10u ? 1.0f : sp == 0x11u ? 16.0f : sp == 0x12u ? 4096.0f : 32768.0f;
                vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); {
                    int32_t iv;
                    std::memcpy(&iv, &s.vf[fs][k], 4);
                    if constexpr (sp == 0x10u) r[k] = static_cast<float>(iv);
                    else r[k] = static_cast<float>(iv) / div;
                } });
            }
            else if constexpr (sp >= 0x14u && sp <= 0x17u)
            {
                constexpr float scale = sp == 0x14u ? 1.0f : sp == 0x15u ? 16.0f : sp == 0x16u ? 4096.0f : 32768.0f;
                vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); {
                    const int32_t iv = floatToInt(vs(k), scale);
                    std::memcpy(&r[k], &iv, 4);
                } });
            }
            else if constexpr (sp == 0x1Cu || sp == 0x1Eu || (sp >= 0x20u && sp <= 0x27u))
            {
                constexpr bool useQ = sp == 0x1Cu || sp == 0x20u || sp == 0x21u || sp == 0x24u || sp == 0x25u;
                const float x = useQ ? normA(s.q) : normA(s.i);
                fmacV<kindQI(sp)>(s, fs, _mm_set1_ps(x), r);
                fmacFlags<U, Live>(c, r);
            }
            else if constexpr (sp == 0x1Du)
            {
                vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); r[k] = std::fabs(vs(k)); });
            }
            else if constexpr (sp == 0x1Fu)
            {
                uint32_t wBits;
                std::memcpy(&wBits, &s.vf[ft][3], 4);
                const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
                auto exceeds = [limit](float value, uint32_t signMask)
                {
                    uint32_t bits;
                    std::memcpy(&bits, &value, 4);
                    bits ^= signMask;
                    int32_t ordered;
                    std::memcpy(&ordered, &bits, 4);
                    return ordered > limit;
                };
                uint32_t flags = 0u;
                if (exceeds(s.vf[fs][0], 0u)) flags |= 0x01u;
                if (exceeds(s.vf[fs][0], 0x80000000u)) flags |= 0x02u;
                if (exceeds(s.vf[fs][1], 0u)) flags |= 0x04u;
                if (exceeds(s.vf[fs][1], 0x80000000u)) flags |= 0x08u;
                if (exceeds(s.vf[fs][2], 0u)) flags |= 0x10u;
                if (exceeds(s.vf[fs][2], 0x80000000u)) flags |= 0x20u;
                // queueClip: la bandera CLIP se escribe al momento (parche SFN del interprete)
                c.workingClip = ((c.workingClip << 6) | flags) & 0xFFFFFFu;
                s.clip = c.workingClip;
            }
            else if constexpr ((sp >= 0x28u && sp <= 0x2Au) || sp == 0x2Cu || sp == 0x2Du)
            {
                fmacV<kindVV(sp)>(s, fs, normAv(_mm_loadu_ps(s.vf[ft])), r);
                fmacFlags<U, Live>(c, r);
            }
            else if constexpr (sp == 0x2Eu)
            {
                r[0] = vsA(1) * vtA(2);
                r[1] = vsA(2) * vtA(0);
                r[2] = vsA(0) * vtA(1);
                r[3] = 0.0f;
                fmacFlags<U, Live>(c, r);
            }
        }
        (void)dest;
    }

    // Lectura de VI para las ramas (ve el valor anterior si el par previo lo acaba de escribir).
    VU1REC_INLINE int32_t brVi(const Ctx &c, uint8_t reg)
    {
        if (reg == 0u)
            return 0;
        return c.bkReg == reg ? c.bkVal : c.s->vi[reg];
    }

    VU1REC_INLINE void setVi(Ctx &c, uint8_t reg, int32_t value)
    {
        if (reg != 0u)
            c.s->vi[reg] = static_cast<int16_t>(value);
    }

    VU1REC_INLINE void store(Ctx &c, uint32_t addr, const uint32_t words[4], uint8_t laneMask)
    {
        if (c.xgA)
            xgTo(c, c.cyc);
        uint8_t *p = c.mem + addr;
        if (laneMask & 8u) std::memcpy(p + 0, &words[0], 4);
        if (laneMask & 4u) std::memcpy(p + 4, &words[1], 4);
        if (laneMask & 2u) std::memcpy(p + 8, &words[2], 4);
        if (laneMask & 1u) std::memcpy(p + 12, &words[3], 4);
        if (c.cyc + 1u > c.pendMax)
            c.pendMax = c.cyc + 1u;
    }

    VU1REC_INLINE void queueQ(Ctx &c, float value, uint32_t latency, uint32_t di)
    {
        commitTo(c, c.cyc); // el interprete confirma lo listo al empezar el ciclo
        c.fdivV = true;
        c.fdivReady = c.cyc + latency;
        c.fdivVal = normResult(value);
        c.fdivDi = di & 0x30u;
        if (c.fdivReady > c.pendMax)
            c.pendMax = c.fdivReady;
    }

    VU1REC_INLINE void queueP(Ctx &c, float value, uint32_t latency)
    {
        commitTo(c, c.cyc);
        value = normResult(value);
        for (int k = 0; k < 2; ++k)
        {
            if (!c.efuV[k])
            {
                c.efuV[k] = true;
                c.efuReady[k] = c.cyc + latency;
                c.efuVal[k] = value;
                c.efuRes = c.cyc + (latency > 0u ? latency - 1u : 0u);
                if (c.efuReady[k] > c.pendMax)
                    c.pendMax = c.efuReady[k];
                return;
            }
        }
        reserved(c, c.s->pc, false, 0xFFFFFFF9u);
    }

    float eatan(float value);
    float esin(float value);
    float eexp(float value);

    // Lower: devuelve true si es una rama tomada (target en tgt). Escribe VF en lw (temporal) si wTmp.
    // PC es la direccion del par.
    template <uint32_t L, uint32_t PC, uint8_t SuppressVf>
    VU1REC_INLINE bool lower(Ctx &c, uint32_t &tgt)
    {
        VU1State &s = *c.s;
        constexpr uint8_t opHi = static_cast<uint8_t>((L >> 25) & 0x7Fu);
        constexpr uint8_t vfT = cFT(L), vfS = cFS(L), viT = cVIT(L), viS = cVIS(L), viD = cVID(L);
        constexpr uint8_t dest = cDEST(L);
        constexpr uint32_t pcMask = 0x3FFFu;
        const uint32_t dataMask = c.memSize - 1u;
        // Destino VF: si la upper escribe el mismo registro, la escritura de la lower se pierde.
        float dummy[4];
        float *vfDst = (vfT == 0u || vfT == SuppressVf) ? dummy : s.vf[vfT];
        (void)vfDst; (void)dataMask; (void)viD; (void)dest;

        if constexpr (L == 0u || L == 0x8000033Cu)
            return false;
        else if constexpr (opHi == 0x00u) // LQ
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(s.vi[viS] + cIMM11(L))) * 16u) & dataMask;
            if (addr + 16u <= c.memSize)
            {
                float tmp[4];
                std::memcpy(tmp, c.mem + addr, 16);
                applyDest<dest>(vfDst, tmp);
            }
            return false;
        }
        else if constexpr (opHi == 0x01u) // SQ
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(s.vi[viT] + cIMM11(L))) * 16u) & dataMask;
            if (addr + 16u <= c.memSize)
            {
                uint32_t w[4];
                std::memcpy(w, s.vf[vfS], 16);
                store(c, addr, w, dest);
            }
            return false;
        }
        else if constexpr (opHi == 0x04u || opHi == 0x05u) // ILW / ISW
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(s.vi[viS] + cIMM11(L))) * 16u) & dataMask;
            if (addr + 16u <= c.memSize)
            {
                if constexpr (opHi == 0x04u)
                {
                    constexpr int comp = (dest & 8u) ? 0 : (dest & 4u) ? 1 : (dest & 2u) ? 2 : 3;
                    uint32_t v;
                    std::memcpy(&v, c.mem + addr + comp * 4, 4);
                    setVi(c, viT, static_cast<int16_t>(v & 0xFFFFu));
                }
                else
                {
                    const uint32_t val = static_cast<uint16_t>(s.vi[viT] & 0xFFFF);
                    const uint32_t w[4] = {val, val, val, val};
                    store(c, addr, w, dest);
                }
            }
            return false;
        }
        else if constexpr (opHi == 0x08u || opHi == 0x09u) // IADDIU / ISUBIU
        {
            constexpr int16_t imm = static_cast<int16_t>(static_cast<int16_t>(L & 0x7FFu) | ((L >> 10) & 0x7800u));
            if constexpr (opHi == 0x08u) setVi(c, viT, static_cast<int16_t>(s.vi[viS] + imm));
            else setVi(c, viT, static_cast<int16_t>(s.vi[viS] - imm));
            return false;
        }
        else if constexpr (opHi == 0x10u || opHi == 0x12u || opHi == 0x13u) // FCEQ / FCAND / FCOR
        {
            commitTo(c, c.cyc);
            constexpr uint32_t imm24 = L & 0xFFFFFFu;
            if constexpr (opHi == 0x10u) setVi(c, 1, ((s.clip & 0xFFFFFFu) == imm24) ? 1 : 0);
            else if constexpr (opHi == 0x12u) setVi(c, 1, ((s.clip & imm24) != 0u) ? 1 : 0);
            else setVi(c, 1, ((s.clip | imm24) == 0xFFFFFFu) ? 1 : 0);
            return false;
        }
        else if constexpr (opHi == 0x11u) // FCSET
        {
            c.workingClip = L & 0xFFFFFFu;
            for (uint32_t k = c.flHead; k != c.flTail; ++k)
                if (c.fl[k & 15u].issue == c.cyc)
                    c.fl[k & 15u].writesClip = false;
            pushFlag(c, FlagEntry{c.cyc + 4u, c.cyc, 0u, 0u, 0u, c.workingClip, false, false, false, true});
            return false;
        }
        else if constexpr (opHi == 0x14u || opHi == 0x16u || opHi == 0x17u) // FSEQ / FSAND / FSOR
        {
            commitTo(c, c.cyc);
            constexpr uint16_t imm12 = static_cast<uint16_t>((((L >> 21) & 1u) << 11) | (L & 0x7FFu));
            if constexpr (opHi == 0x14u) setVi(c, viT, ((s.status & 0xFFFu) == imm12) ? 1 : 0);
            else if constexpr (opHi == 0x16u) setVi(c, viT, static_cast<int32_t>((s.status & 0xFFFu) & imm12));
            else setVi(c, viT, static_cast<int32_t>((s.status & 0xFFFu) | imm12));
            return false;
        }
        else if constexpr (opHi == 0x15u) // FSSET
        {
            constexpr uint16_t imm12 = static_cast<uint16_t>((((L >> 21) & 1u) << 11) | (L & 0x7FFu));
            // queueFsset: las entradas emitidas en este ciclo dejan de escribir STATUS (MAC si).
            for (uint32_t k = c.flHead; k != c.flTail; ++k)
                if (c.fl[k & 15u].issue == c.cyc)
                    c.fl[k & 15u].writesStatus = false;
            pushFlag(c, FlagEntry{c.cyc + 4u, c.cyc, 0u, static_cast<uint32_t>(imm12) & 0xFC0u, 0u, 0u, false, false, true, false});
            return false;
        }
        else if constexpr (opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu) // FMEQ / FMAND / FMOR
        {
            commitTo(c, c.cyc);
            const uint32_t v = static_cast<uint16_t>(s.vi[viS]);
            if constexpr (opHi == 0x18u) setVi(c, viT, ((s.mac & 0xFFFFu) == v) ? 1 : 0);
            else if constexpr (opHi == 0x1Au) setVi(c, viT, static_cast<int32_t>(s.mac & v));
            else setVi(c, viT, static_cast<int32_t>(s.mac | v));
            return false;
        }
        else if constexpr (opHi == 0x1Cu) // FCGET
        {
            commitTo(c, c.cyc);
            setVi(c, viT, static_cast<int32_t>(s.clip & 0x0FFFu));
            return false;
        }
        else if constexpr (opHi == 0x20u || opHi == 0x21u) // B / BAL
        {
            tgt = (PC + 8u + static_cast<uint32_t>(static_cast<int32_t>(cIMM11(L)) * 8)) & pcMask;
            if constexpr (opHi == 0x21u) setVi(c, viT, static_cast<int32_t>((PC + 16u) / 8u));
            return true;
        }
        else if constexpr (opHi == 0x24u || opHi == 0x25u) // JR / JALR
        {
            tgt = (static_cast<uint32_t>(static_cast<uint16_t>(brVi(c, viS))) * 8u) & pcMask;
            if constexpr (opHi == 0x25u) setVi(c, viT, static_cast<int32_t>((PC + 16u) / 8u));
            return true;
        }
        else if constexpr (opHi >= 0x28u && opHi <= 0x2Fu) // IBxx
        {
            tgt = (PC + 8u + static_cast<uint32_t>(static_cast<int32_t>(cIMM11(L)) * 8)) & pcMask;
            const int16_t a = static_cast<int16_t>(brVi(c, viS));
            if constexpr (opHi == 0x28u) return a == static_cast<int16_t>(brVi(c, viT));
            else if constexpr (opHi == 0x29u) return a != static_cast<int16_t>(brVi(c, viT));
            else if constexpr (opHi == 0x2Cu) return a < 0;
            else if constexpr (opHi == 0x2Du) return a > 0;
            else if constexpr (opHi == 0x2Eu) return a <= 0;
            else return a >= 0;
        }
        else if constexpr (opHi == 0x40u)
        {
            constexpr uint8_t funct = static_cast<uint8_t>(L & 0x3Fu);
            if constexpr (funct == 0x30u) setVi(c, viD, static_cast<int16_t>(s.vi[viS] + s.vi[viT]));
            else if constexpr (funct == 0x31u) setVi(c, viD, static_cast<int16_t>(s.vi[viS] - s.vi[viT]));
            else if constexpr (funct == 0x32u)
            {
                constexpr int16_t imm5 = static_cast<int16_t>(static_cast<int32_t>(((L >> 6) & 0x1Fu) << 27) >> 27);
                setVi(c, viT, static_cast<int16_t>(s.vi[viS] + imm5));
            }
            else if constexpr (funct == 0x34u) setVi(c, viD, s.vi[viS] & s.vi[viT]);
            else if constexpr (funct == 0x35u) setVi(c, viD, s.vi[viS] | s.vi[viT]);
            else if constexpr (funct >= 0x3Cu)
            {
                constexpr uint8_t f2 = static_cast<uint8_t>((L & 3u) | ((L >> 4) & 0x7Cu));
                if constexpr (f2 == 0x30u) // MOVE
                {
                    float tmp[4];
                    std::memcpy(tmp, s.vf[vfS], 16);
                    applyDest<dest>(vfDst, tmp);
                }
                else if constexpr (f2 == 0x31u) // MR32
                {
                    const float tmp[4] = {s.vf[vfS][1], s.vf[vfS][2], s.vf[vfS][3], s.vf[vfS][0]};
                    applyDest<dest>(vfDst, tmp);
                }
                else if constexpr (f2 == 0x34u || f2 == 0x36u) // LQI / LQD
                {
                    if constexpr (f2 == 0x36u) setVi(c, viS, static_cast<int16_t>(s.vi[viS] - 1));
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(s.vi[viS])) * 16u) & dataMask;
                    if (addr + 16u <= c.memSize)
                    {
                        float tmp[4];
                        std::memcpy(tmp, c.mem + addr, 16);
                        applyDest<dest>(vfDst, tmp);
                    }
                    if constexpr (f2 == 0x34u) setVi(c, viS, static_cast<int16_t>(s.vi[viS] + 1));
                }
                else if constexpr (f2 == 0x35u || f2 == 0x37u) // SQI / SQD
                {
                    if constexpr (f2 == 0x37u) setVi(c, viT, static_cast<int16_t>(s.vi[viT] - 1));
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(s.vi[viT])) * 16u) & dataMask;
                    if (addr + 16u <= c.memSize)
                    {
                        uint32_t w[4];
                        std::memcpy(w, s.vf[vfS], 16);
                        store(c, addr, w, dest);
                    }
                    if constexpr (f2 == 0x35u) setVi(c, viT, static_cast<int16_t>(s.vi[viT] + 1));
                }
                else if constexpr (f2 == 0x38u) // DIV
                {
                    const float num = norm(s.vf[vfS][(L >> 21) & 3u]);
                    const float den = norm(s.vf[vfT][(L >> 23) & 3u]);
                    uint32_t di = 0u;
                    float res;
                    if (den == 0.0f)
                    {
                        di = num == 0.0f ? 0x10u : 0x20u;
                        res = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
                    }
                    else
                        res = num / den;
                    queueQ(c, normResult(res), 7u, di);
                }
                else if constexpr (f2 == 0x39u) // SQRT
                {
                    const float val = norm(s.vf[vfT][(L >> 23) & 3u]);
                    queueQ(c, std::sqrt(std::fabs(val)), 7u, val < 0.0f ? 0x10u : 0u);
                }
                else if constexpr (f2 == 0x3Au) // RSQRT
                {
                    const float num = norm(s.vf[vfS][(L >> 21) & 3u]);
                    const float rad = norm(s.vf[vfT][(L >> 23) & 3u]);
                    const float den = std::sqrt(std::fabs(rad));
                    uint32_t di = rad < 0.0f ? 0x10u : 0u;
                    float res;
                    if (den != 0.0f)
                        res = num / den;
                    else
                    {
                        di = num == 0.0f ? 0x10u : 0x20u;
                        res = std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
                    }
                    queueQ(c, normResult(res), 13u, di);
                }
                else if constexpr (f2 == 0x3Bu || f2 == 0x7Bu) // WAITQ / WAITP
                {
                }
                else if constexpr (f2 == 0x3Cu) // MTIR
                {
                    uint32_t v;
                    std::memcpy(&v, &s.vf[vfS][(L >> 21) & 3u], 4);
                    setVi(c, viT, static_cast<int16_t>(v & 0xFFFFu));
                }
                else if constexpr (f2 == 0x3Du) // MFIR
                {
                    float tmp[4];
                    const int32_t v = static_cast<int16_t>(s.vi[viS] & 0xFFFF);
                    std::memcpy(&tmp[0], &v, 4);
                    tmp[1] = tmp[0]; tmp[2] = tmp[0]; tmp[3] = tmp[0];
                    applyDest<dest>(vfDst, tmp);
                }
                else if constexpr (f2 == 0x3Eu || f2 == 0x3Fu) // ILWR / ISWR
                {
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(s.vi[viS])) * 16u) & dataMask;
                    if (addr + 16u <= c.memSize)
                    {
                        if constexpr (f2 == 0x3Eu)
                        {
                            constexpr int comp = (dest & 8u) ? 0 : (dest & 4u) ? 1 : (dest & 2u) ? 2 : 3;
                            uint32_t v;
                            std::memcpy(&v, c.mem + addr + comp * 4, 4);
                            setVi(c, viT, static_cast<int16_t>(v & 0xFFFFu));
                        }
                        else
                        {
                            const uint32_t val = static_cast<uint16_t>(s.vi[viT] & 0xFFFF);
                            const uint32_t w[4] = {val, val, val, val};
                            store(c, addr, w, dest);
                        }
                    }
                }
                else if constexpr (f2 == 0x40u || f2 == 0x41u) // RNEXT / RGET
                {
                    if constexpr (f2 == 0x40u)
                    {
                        const uint32_t x = (s.r >> 4) & 1u, y = (s.r >> 22) & 1u;
                        s.r = ((s.r << 1) ^ x ^ y) & 0x007FFFFFu;
                        s.r |= 0x3F800000u;
                    }
                    float v;
                    std::memcpy(&v, &s.r, 4);
                    const float tmp[4] = {v, v, v, v};
                    applyDest<dest>(vfDst, tmp);
                }
                else if constexpr (f2 == 0x42u || f2 == 0x43u) // RINIT / RXOR
                {
                    uint32_t bits;
                    std::memcpy(&bits, &s.vf[vfS][(L >> 21) & 3u], 4);
                    if constexpr (f2 == 0x42u) s.r = 0x3F800000u | (bits & 0x007FFFFFu);
                    else s.r = 0x3F800000u | ((s.r ^ bits) & 0x007FFFFFu);
                }
                else if constexpr (f2 == 0x64u) // MFP
                {
                    commitTo(c, c.cyc);
                    const float tmp[4] = {s.p, s.p, s.p, s.p};
                    applyDest<dest>(vfDst, tmp);
                }
                else if constexpr (f2 == 0x68u) setVi(c, viT, static_cast<int32_t>(s.top & 0x3FFu));
                else if constexpr (f2 == 0x69u) setVi(c, viT, static_cast<int32_t>(s.itop & 0x3FFu));
                else if constexpr (f2 == 0x6Cu) xgStart(c, static_cast<uint16_t>(s.vi[viS]));
                else if constexpr (f2 >= 0x70u && f2 <= 0x73u) // ESADD / ERSADD / ELENG / ERLENG
                {
                    const float x = norm(s.vf[vfS][0]), y = norm(s.vf[vfS][1]), z = norm(s.vf[vfS][2]);
                    const float sum = x * x + y * y + z * z;
                    if constexpr (f2 == 0x70u) queueP(c, sum, 11u);
                    else if constexpr (f2 == 0x71u) queueP(c, sum != 0.0f ? 1.0f / sum : sum, 18u);
                    else if constexpr (f2 == 0x72u) queueP(c, std::sqrt(sum), 18u);
                    else
                    {
                        const float len = std::sqrt(sum);
                        queueP(c, len != 0.0f ? 1.0f / len : len, 24u);
                    }
                }
                else if constexpr (f2 == 0x74u || f2 == 0x75u)
                {
                    const float x = norm(s.vf[vfS][0]);
                    const float o = norm(s.vf[vfS][f2 == 0x74u ? 1 : 2]);
                    queueP(c, x != 0.0f ? eatan(o / x) : 0.0f, 54u);
                }
                else if constexpr (f2 == 0x76u)
                {
                    float sum = 0.0f;
                    vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); sum += norm(s.vf[vfS][k]); });
                    queueP(c, sum, 12u);
                }
                else if constexpr (f2 >= 0x77u && f2 <= 0x7Du)
                {
                    const float v = norm(s.vf[vfS][(L >> 21) & 3u]);
                    if constexpr (f2 == 0x77u)
                    {
                        float res = v;
                        if (res >= 0.0f)
                        {
                            res = std::sqrt(res);
                            if (res != 0.0f)
                                res = 1.0f / res;
                        }
                        queueP(c, res, 18u);
                    }
                    else if constexpr (f2 == 0x78u) queueP(c, v >= 0.0f ? std::sqrt(v) : v, 12u);
                    else if constexpr (f2 == 0x79u) queueP(c, esin(v), 29u);
                    else if constexpr (f2 == 0x7Au) queueP(c, v != 0.0f ? 1.0f / v : v, 12u);
                    else if constexpr (f2 == 0x7Cu) queueP(c, eatan(v), 54u);
                    else if constexpr (f2 == 0x7Du) queueP(c, eexp(v), 44u);
                }
            }
            return false;
        }
        else
            return false;
    }

    constexpr uint8_t firstVi(uint16_t mask)
    {
        for (uint8_t k = 1; k < 16u; ++k)
            if ((mask & (1u << k)) != 0u)
                return k;
        return 0u;
    }

    // Un par completo: espera (stall), upper, lower, escrituras y avance de ciclo.
    // Devuelve si la lower es una rama tomada (tgt = destino).
    template <uint32_t U, uint32_t L, uint32_t PC, bool LiveFlags = true>
    VU1REC_INLINE bool pair(Ctx &c, uint32_t &tgt)
    {
        constexpr bool iBit = (U & 0x80000000u) != 0u;
        constexpr Use uu = upperUse(U);
        constexpr Use lu = iBit ? Use{} : lowerUse(L);
        VU1State &s = *c.s;

        // --- espera por dependencias (calculatePairReadyCycle) ---
        // (Medido: quitar estas esperas no acelera nada, 11,2 frente a 11,35 fps; el coste no esta aqui.)
        // SFN: el maximo empieza en 0 y solo al final se compara con c.cyc. Empezando en c.cyc, la cadena de
        // comparaciones (hasta ~12 por par) dependia del ciclo del par anterior y la CPU no podia adelantarla: era
        // la ruta critica del hilo del VU1. Asi solo queda una comparacion en esa cadena. Mismo resultado.
        uint64_t r = 0;
#ifndef SFN_EXP_SINESPERA
        {
        auto waitVf = [&](const Use &u)
        {
            for (uint32_t i = 0; i < u.rCount; ++i)
                vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); if ((u.rLanes[i] & lane(k)) != 0u && c.vfR[u.rReg[i]][k] > r)
                        r = c.vfR[u.rReg[i]][k]; });
        };
        if constexpr (uu.rCount > 0u) waitVf(uu);
        if constexpr (lu.rCount > 0u) waitVf(lu);
        if constexpr ((uu.viRead | lu.viRead) != 0u)
        {
            vu1rec::repetir<1, 16>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); if (((uu.viRead | lu.viRead) & (1u << k)) != 0u && c.viR[k] > r)
                    r = c.viR[k]; });
        }
        if constexpr ((uu.accRead | lu.accRead) != 0u)
        {
            vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); if (((uu.accRead | lu.accRead) & lane(k)) != 0u && c.accR[k] > r)
                    r = c.accR[k]; });
        }
        if constexpr ((lu.pipe == PFdiv && !lu.waitQ) || lu.waitQ)
        {
            if (c.fdivV && c.fdivReady > r)
                r = c.fdivReady;
        }
        if constexpr (lu.pipe == PEfu && !lu.waitP)
        {
            if (c.efuRes > r)
                r = c.efuRes;
        }
        if constexpr (lu.waitP)
        {
            vu1rec::repetir<0, 2>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr int k = static_cast<int>(decltype(k_c)::value); if (c.efuV[k] && c.efuReady[k] > r)
                    r = c.efuReady[k]; });
        }
        }
#endif
        if constexpr (lu.pipe == PXgkick)
        {
            if (c.xgA)
            {
                xgFinishAll(c);
                if (c.xgLast > r)
                    r = c.xgLast;
            }
        }
        if (r > c.cyc)
            c.cyc = r;
        s.pc = PC;

        if constexpr (uu.reserved || lu.reserved)
        {
            reserved(c, PC, uu.reserved, uu.reserved ? U : L);
            return false;
        }
        else
        {
            // --- upper (y Q confirmada si la usa) ---
            constexpr uint8_t uop = static_cast<uint8_t>(U & 0x3Fu);
            constexpr uint8_t usp = uop >= 0x3Cu ? upperSpecial(U) : 0xFFu;
            constexpr bool readsQ = uop == 0x1Cu || uop == 0x20u || uop == 0x21u || uop == 0x24u || uop == 0x25u ||
                                    usp == 0x1Cu || usp == 0x20u || usp == 0x21u || usp == 0x24u || usp == 0x25u;
            if constexpr (readsQ)
                commitTo(c, c.cyc);
            UpperOut uo;
            upper<U, LiveFlags>(c, uo);

            // --- lower ---
            int32_t oldVi = 0;
            constexpr uint8_t viW = firstVi(lu.viWrite);
            if constexpr (viW != 0u)
                oldVi = s.vi[viW];
            bool taken = false;
            if constexpr (iBit)
            {
                float imm;
                constexpr uint32_t li = L;
                std::memcpy(&imm, &li, 4);
                s.i = norm(imm);
            }
            else
                taken = lower<L, PC, uu.wReg>(c, tgt);

            // --- escritura de la upper ---
            if constexpr (uu.wReg != 0u)
                applyDest<cDEST(U)>(s.vf[uu.wReg], uo.r);
            if constexpr (uu.accWrite != 0u)
                applyDest<cDEST(U)>(s.acc, uo.r);

            // --- marcas de disponibilidad (markPairWrites) ---
            if constexpr (lu.wReg != 0u && lu.wReg != uu.wReg)
            {
                constexpr uint8_t lat = lu.vfLatency != 0u ? lu.vfLatency : lu.latency;
                vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); if ((lu.wLanes & lane(k)) != 0u)
                        c.vfR[lu.wReg][k] = c.cyc + lat; });
                if (c.cyc + lat > c.pendMax)
                    c.pendMax = c.cyc + lat;
            }
            if constexpr (uu.wReg != 0u)
            {
                vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); if ((uu.wLanes & lane(k)) != 0u)
                        c.vfR[uu.wReg][k] = c.cyc + 4u; });
                if (c.cyc + 4u > c.pendMax)
                    c.pendMax = c.cyc + 4u;
            }
            if constexpr (viW != 0u)
            {
                constexpr uint8_t lat = lu.viLatency != 0u ? lu.viLatency : lu.latency;
                c.viR[viW] = c.cyc + lat;
                if (c.cyc + lat > c.pendMax)
                    c.pendMax = c.cyc + lat;
            }
            if constexpr (uu.accWrite != 0u)
            {
                vu1rec::repetir<0, 4>([&](auto k_c) VU1REC_LAMBDA_INLINE { constexpr uint32_t k = static_cast<uint32_t>(decltype(k_c)::value); if ((uu.accWrite & lane(k)) != 0u)
                        c.accR[k] = c.cyc + 1u; });
                if (c.cyc + 1u > c.pendMax)
                    c.pendMax = c.cyc + 1u;
            }
            if constexpr (viW != 0u && lu.delaysBranch)
            {
                c.bkReg = viW;
                c.bkVal = oldVi;
            }
            else
                c.bkReg = 0;

            ++c.cyc;
            return taken;
        }
    }

    using ProgramFn = void (*)(Ctx &c, uint32_t startPc);
    struct ProgramEntry
    {
        uint32_t hash;         // FNV-1a de la imagen (nombre vu1code_*.bin)
        ProgramFn fn;
        const uint32_t *image; // imagen traducida (16 KB)
        const uint8_t *flags;  // por par: bit0 = ejecuta tambien el siguiente, bit1 = no soportado
    };
    // Tabla generada (src/lib/vu/rec/vu1rec_table.cpp)
    extern const ProgramEntry kPrograms[];
    extern const uint32_t kProgramCount;
}
