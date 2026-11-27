// SFN (9-11): segundo traductor del VU1 (tools/vu1gen2.cpp, codigo en src/lib/vu/rec2).
//
// Mismo resultado bit a bit que el primero (ps2_vu1_rec.h, plantilla pair), pero:
//   - Los registros del VU (VF, VI, ACC, Q, P, I, R, MAC, CLIP, STATUS) viven en variables locales de la funcion
//     traducida (struct Regs2, que el compilador descompone en registros): ya no se recargan de memoria tras cada
//     escritura en la memoria de datos del VU.
//   - Los tiempos (esperas por dependencias, latencias, colas de banderas, Q y P) se calculan al generar: cada
//     par se traduce para un estado de tiempos concreto, y si a un par se llega con estados distintos hay una copia
//     por estado. En ejecucion solo queda sumar constantes al contador de ciclos.
//   - Al salir (fin, limite de ciclos, cambio de traduccion) el estado se vuelca al Ctx con los mismos campos que
//     usa el primer traductor (materializar2), y si el programa no ha terminado sigue el primer traductor.
// La semantica de cada instruccion es una copia de upper()/lower() de ps2_vu1_rec.h; si se cambia una, cambiar
// la otra (el banco tools/vu1banco compara las dos con programas reales).
#pragma once

#include "ps2_vu1_rec.h"

namespace vu1rec
{
    struct Regs2
    {
        __m128 v[32];
        int32_t vi[16];
        __m128 acc;
        float q, p, i;
        uint32_t r, mac, clip, wclip, status;
    };

    // Estado de tiempos de un punto del programa (tabla generada; solo para materializar al salir).
    struct FlPend2
    {
        uint8_t rem, kind, slot, pad; // kind: 0 MAC+STATUS (valor en fq[slot]), 1 solo MAC, 2 FCSET (imm), 3 FSSET (imm)
        uint32_t imm;
    };
    struct Est2
    {
        uint8_t vf[32][4];
        uint8_t vi[16];
        uint8_t acc[4];
        uint8_t fdiv, efu0, efu1, efuRes, pend, bk, nfl, pad;
        FlPend2 fl[8];
    };
    // Valores pendientes (variables locales de la funcion traducida) que acompanan a un Est2.
    struct Pend2
    {
        uint32_t fq[4];
        float qPend;
        uint32_t diPend;
        float pPend[2];
        int32_t bkVal;
        uint64_t pmax;
    };
    // Vuelca el estado de tiempos al Ctx (vfR/viR/accR, colas de banderas, Q, P, pendMax, bk). tiempos=false omite
    // vfR/viR/accR (al terminar el programa no se usan).
    void materializar2(Ctx &c, const Est2 &e, uint64_t cyc, const Pend2 &p, bool tiempos);

    template <uint8_t dest>
    VU1REC_INLINE __m128 blendDest(__m128 old, __m128 nw)
    {
        // dest: bit 3 = x (carril 0) ... bit 0 = w (carril 3); _mm_blend_ps: bit i = carril i
        constexpr int m = ((dest & 8u) ? 1 : 0) | ((dest & 4u) ? 2 : 0) | ((dest & 2u) ? 4 : 0) | ((dest & 1u) ? 8 : 0);
        if constexpr (m == 0)
            return old;
        else if constexpr (m == 15)
            return nw;
        else
            return _mm_blend_ps(old, nw, m);
    }

    VU1REC_INLINE float lane(__m128 v, uint32_t k)
    {
        alignas(16) float t[4];
        _mm_store_ps(t, v);
        return t[k];
    }

    // ------------------------------------------------------------------------------------------------
    // Banderas FMAC (copia de fmacFlags/fmacFlagsLento sobre valores en vez de c.s).
    // Devuelve el resultado normalizado; en fl (si Live) MAC en los bits 0-15 y los bits de STATUS en 16-19.
    // ------------------------------------------------------------------------------------------------
    struct ResFl2
    {
        __m128 res;
        uint32_t fl;
    };
    // Devuelve resultado y banderas por valor: con un puntero, la variable de banderas del codigo traducido iba a
    // memoria en cada par (su direccion "escapaba").
    template <uint32_t U, bool Live>
    __declspec(noinline) ResFl2 fmacLento2(__m128 vs, __m128 vt, __m128 acc, float q, float i, __m128 res)
    {
        uint32_t flOut = 0u;
        // fmacExactT lee los operandos de un VU1State: se arma uno temporal con los que usa esta operacion.
        VU1State t;
        _mm_storeu_ps(t.vf[cFS(U)], vs);
        _mm_storeu_ps(t.vf[cFT(U)], vt);
        if constexpr (cFS(U) == cFT(U))
            _mm_storeu_ps(t.vf[cFS(U)], vs);
        _mm_storeu_ps(t.acc, acc);
        t.q = q;
        t.i = i;
        float result[4];
        _mm_storeu_ps(result, res);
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
                (void)fmacExactT<U>(t, k, result[k], handled);
                if (!handled)
                    (void)normResultFlags(result[k]);
            }
            (void)flOut;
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
                const uint8_t f = fmacExactT<U>(t, k, result[k], handled);
                if (handled)
                {
                    lf[k] = f;
                    continue;
                }
                lf[k] = static_cast<uint8_t>(normResultFlags(result[k]));
            }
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
            flOut = mac | (status << 16);
        }
        return ResFl2{_mm_loadu_ps(result), flOut};
    }

    // Requiere DAZ (g_vuDaz): runRecompiled solo usa este traductor con DAZ activo.
    template <uint32_t U, bool Live>
    VU1REC_INLINE __m128 fmacFlags2(const Regs2 &R, __m128 res, uint32_t &fl)
    {
        constexpr uint8_t dest = cDEST(U);
        if constexpr (dest == 0u)
            return res;
        constexpr int carriles = ((dest & 8u) ? 1 : 0) | ((dest & 4u) ? 2 : 0) | ((dest & 2u) ? 4 : 0) | ((dest & 1u) ? 8 : 0);
        const __m128i rb = _mm_castps_si128(res);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i e = _mm_and_si128(rb, expMask);
        const __m128i esExp255 = _mm_cmpeq_epi32(e, expMask);
        const __m128i raro = !Live ? esExp255 : _mm_or_si128(_mm_cmpeq_epi32(e, _mm_setzero_si128()), esExp255);
        if ((_mm_movemask_ps(_mm_castsi128_ps(raro)) & carriles) == 0) [[likely]]
        {
            if constexpr (Live)
            {
                const int signos = _mm_movemask_ps(_mm_castsi128_ps(rb)) & carriles;
                // movemask: bit k = carril k; en MAC el carril x es el bit 3: se invierten los 4 bits (tabla).
                static constexpr uint8_t kInv4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
                const uint32_t mac = static_cast<uint32_t>(kInv4[signos]) << 4;
                fl = mac | ((signos != 0 ? 0x2u : 0u) << 16);
            }
            return res;
        }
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
                if (m255 == 0)
                {
                    const __m128 vsv = R.v[cFS(U)];
                    __m128 vtv;
                    if constexpr (tipoT == 1) vtv = _mm_set1_ps(lane(R.v[cFT(U)], sel & 3u));
                    else if constexpr (tipoT == 2) vtv = _mm_set1_ps(R.q);
                    else if constexpr (tipoT == 3) vtv = _mm_set1_ps(R.i);
                    else vtv = R.v[cFT(U)];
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
                        fl = mac | (status << 16);
                        return res;
                    }
                }
            }
        }
        const ResFl2 x = fmacLento2<U, Live>(R.v[cFS(U)], R.v[cFT(U)], R.acc, R.q, R.i, res);
        if constexpr (Live)
            fl = x.fl;
        return x.res;
    }

    // normA/normAv con DAZ: solo se recorta el exponente 255.
    VU1REC_INLINE float normA2(float value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        if ((bits & 0x7F800000u) == 0x7F800000u)
        {
            bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
            std::memcpy(&value, &bits, 4);
        }
        return value;
    }
    // min_epu32 del valor absoluto con 0x7F7FFFFF recorta exactamente los de exponente 255 (y solo esos).
    VU1REC_INLINE __m128 normAv2(__m128 v)
    {
        const __m128i b = _mm_castps_si128(v);
        const __m128i abs = _mm_and_si128(b, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i sign = _mm_xor_si128(b, abs);
        return _mm_castsi128_ps(_mm_or_si128(sign, _mm_min_epu32(abs, _mm_set1_epi32(0x7F7FFFFF))));
    }
    // norm() en los 4 carriles: exponente 0 -> +-0, exponente 255 -> +-maximo.
    VU1REC_INLINE __m128 norm4(__m128 v)
    {
        const __m128i b = _mm_castps_si128(v);
        const __m128i abs = _mm_and_si128(b, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i sign = _mm_xor_si128(b, abs);
        __m128i m = _mm_min_epu32(abs, _mm_set1_epi32(0x7F7FFFFF));
        m = _mm_and_si128(m, _mm_cmpgt_epi32(abs, _mm_set1_epi32(0x007FFFFF)));
        return _mm_castsi128_ps(_mm_or_si128(sign, m));
    }

    // Lm (vu1gen2): bit 0 = fs limpio en los carriles de dest, 1 = ft limpio, 2 = ACC limpio, 3 = Q o I limpio. Un
    // registro limpio no tiene exponente 255 en esos carriles: normAv2 no lo cambiaria y se omite.
    template <int Kind, uint8_t Lm = 0>
    VU1REC_INLINE __m128 fmacV2(const Regs2 &R, uint8_t fs, __m128 b)
    {
        const __m128 a = (Lm & 1u) ? R.v[fs] : normAv2(R.v[fs]);
        if constexpr (Kind == 0) return _mm_add_ps(a, b);
        else if constexpr (Kind == 1) return _mm_sub_ps(a, b);
        else if constexpr (Kind == 2) return _mm_fmadd_ps(a, b, (Lm & 4u) ? R.acc : normAv2(R.acc));
        else if constexpr (Kind == 3) return _mm_fnmadd_ps(a, b, (Lm & 4u) ? R.acc : normAv2(R.acc));
        else return _mm_mul_ps(a, b);
    }

    // ------------------------------------------------------------------------------------------------
    // Upper (copia de upper<U, Live>). Devuelve el resultado (los 4 carriles; se aplica con dest despues de la
    // lower). fl: banderas si Live (ver fmacFlags2). CLIP escribe R.wclip y R.clip al momento.
    // ------------------------------------------------------------------------------------------------
    template <uint32_t U, bool Live, uint8_t Lm = 0>
    VU1REC_INLINE __m128 up2(Regs2 &R, uint32_t &fl)
    {
        constexpr uint8_t op = static_cast<uint8_t>(U & 0x3Fu);
        constexpr uint8_t fs = cFS(U), ft = cFT(U);
        float r[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        // Las lambdas capturan copias (no R): aunque el compilador no las inlinee, R no "escapa" y sigue en registros.
        const __m128 VS = R.v[fs], VT = R.v[ft], ACC = R.acc;
        auto vs = [VS](uint32_t k) __attribute__((always_inline)) { return norm(lane(VS, k)); };
        auto vt = [VT](uint32_t k) __attribute__((always_inline)) { return norm(lane(VT, k)); };
        auto vsA = [VS](uint32_t k) __attribute__((always_inline)) { return normA2(lane(VS, k)); };
        auto vtA = [VT](uint32_t k) __attribute__((always_inline)) { return normA2(lane(VT, k)); };
        auto accA = [ACC](uint32_t k) __attribute__((always_inline)) { return normA2(lane(ACC, k)); };
        (void)vs; (void)vt; (void)vsA; (void)vtA; (void)accA;
        if constexpr (op <= 0x0Fu || (op >= 0x18u && op <= 0x1Bu))
            return fmacFlags2<U, Live>(R, fmacV2<kindBC(op), Lm>(R, fs, _mm_set1_ps((Lm & 2u) ? lane(VT, op & 3u) : vtA(op & 3u))), fl);
        else if constexpr (op >= 0x10u && op <= 0x17u)
        {
            // SIMD: _mm_max_ps(a, b) = (a > b) ? a : b y _mm_min_ps(a, b) = (a < b) ? a : b, carril a carril (como el escalar).
            const __m128 A = norm4(VS), B = _mm_set1_ps(vt(op & 3u));
            if constexpr (op <= 0x13u) return _mm_max_ps(A, B);
            else return _mm_min_ps(A, B);
        }
        else if constexpr (op == 0x1Du || op == 0x1Fu)
        {
            const __m128 A = norm4(VS), B = _mm_set1_ps(norm(R.i));
            if constexpr (op == 0x1Du) return _mm_max_ps(A, B);
            else return _mm_min_ps(A, B);
        }
        else if constexpr (op == 0x1Cu || op == 0x1Eu || (op >= 0x20u && op <= 0x27u))
        {
            constexpr bool useQ = op == 0x1Cu || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u;
            const float x = (Lm & 8u) ? (useQ ? R.q : R.i) : (useQ ? normA2(R.q) : normA2(R.i));
            return fmacFlags2<U, Live>(R, fmacV2<kindQI(op), Lm>(R, fs, _mm_set1_ps(x)), fl);
        }
        else if constexpr (op == 0x28u || op == 0x29u || op == 0x2Au || op == 0x2Cu || op == 0x2Du)
            return fmacFlags2<U, Live>(R, fmacV2<kindVV(op), Lm>(R, fs, (Lm & 2u) ? VT : normAv2(VT)), fl);
        else if constexpr (op == 0x2Bu || op == 0x2Fu)
        {
            const __m128 A = norm4(VS), B = norm4(VT);
            if constexpr (op == 0x2Bu) return _mm_max_ps(A, B);
            else return _mm_min_ps(A, B);
        }
        else if constexpr (op == 0x2Eu)
        {
            // Escalar era acc - vs*vt fusionado (vfnmadd) por carril: igual que _mm_fnmadd_ps. Carril w = 0.
            const __m128 nS = normAv2(VS), nT = normAv2(VT);
            const __m128 res = _mm_fnmadd_ps(_mm_shuffle_ps(nS, nS, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(nT, nT, _MM_SHUFFLE(3, 1, 0, 2)), normAv2(ACC));
            return fmacFlags2<U, Live>(R, _mm_blend_ps(res, _mm_setzero_ps(), 8), fl);
        }
        else if constexpr (op >= 0x3Cu)
        {
            constexpr uint8_t sp = upperSpecial(U);
            if constexpr (sp <= 0x0Fu || (sp >= 0x18u && sp <= 0x1Bu))
                return fmacFlags2<U, Live>(R, fmacV2<kindBC(sp), Lm>(R, fs, _mm_set1_ps((Lm & 2u) ? lane(VT, sp & 3u) : vtA(sp & 3u))), fl);
            else if constexpr (sp >= 0x10u && sp <= 0x13u)
            {
                constexpr float div = sp == 0x10u ? 1.0f : sp == 0x11u ? 16.0f : sp == 0x12u ? 4096.0f : 32768.0f;
                const __m128 x = _mm_cvtepi32_ps(_mm_castps_si128(VS)); // mismo redondeo (MXCSR) que cvtsi2ss
                if constexpr (sp == 0x10u) return x;
                else return _mm_div_ps(x, _mm_set1_ps(div));
            }
            else if constexpr (sp >= 0x14u && sp <= 0x17u)
            {
                constexpr float scale = sp == 0x14u ? 1.0f : sp == 0x15u ? 16.0f : sp == 0x16u ? 4096.0f : 32768.0f;
                // floatToInt en 4 carriles: double(valor) * escala es exacto; recorte a INT_MAX/INT_MIN y truncado.
                const __m256d d = _mm256_mul_pd(_mm256_cvtps_pd(norm4(VS)), _mm256_set1_pd(static_cast<double>(scale)));
                const __m256d maxI = _mm256_set1_pd(2147483647.0), minI = _mm256_set1_pd(-2147483648.0);
                __m256d t = _mm256_blendv_pd(d, maxI, _mm256_cmp_pd(d, maxI, _CMP_GE_OQ));
                t = _mm256_blendv_pd(t, minI, _mm256_cmp_pd(t, minI, _CMP_LE_OQ));
                return _mm_castsi128_ps(_mm256_cvttpd_epi32(t));
            }
            else if constexpr (sp == 0x1Cu || sp == 0x1Eu || (sp >= 0x20u && sp <= 0x27u))
            {
                constexpr bool useQ = sp == 0x1Cu || sp == 0x20u || sp == 0x21u || sp == 0x24u || sp == 0x25u;
                const float x = (Lm & 8u) ? (useQ ? R.q : R.i) : (useQ ? normA2(R.q) : normA2(R.i));
                return fmacFlags2<U, Live>(R, fmacV2<kindQI(sp), Lm>(R, fs, _mm_set1_ps(x)), fl);
            }
            else if constexpr (sp == 0x1Du)
            {
                return _mm_andnot_ps(_mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000u))), norm4(VS));
            }
            else if constexpr (sp == 0x1Fu)
            {
                uint32_t wBits;
                const float w = lane(VT, 3);
                std::memcpy(&wBits, &w, 4);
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
                const float x = lane(VS, 0), y = lane(VS, 1), z = lane(VS, 2);
                if (exceeds(x, 0u)) flags |= 0x01u;
                if (exceeds(x, 0x80000000u)) flags |= 0x02u;
                if (exceeds(y, 0u)) flags |= 0x04u;
                if (exceeds(y, 0x80000000u)) flags |= 0x08u;
                if (exceeds(z, 0u)) flags |= 0x10u;
                if (exceeds(z, 0x80000000u)) flags |= 0x20u;
                R.wclip = ((R.wclip << 6) | flags) & 0xFFFFFFu;
                R.clip = R.wclip;
            }
            else if constexpr ((sp >= 0x28u && sp <= 0x2Au) || sp == 0x2Cu || sp == 0x2Du)
                return fmacFlags2<U, Live>(R, fmacV2<kindVV(sp), Lm>(R, fs, (Lm & 2u) ? VT : normAv2(VT)), fl);
            else if constexpr (sp == 0x2Eu)
            {
                const __m128 nS = normAv2(VS), nT = normAv2(VT);
                const __m128 res = _mm_mul_ps(_mm_shuffle_ps(nS, nS, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(nT, nT, _MM_SHUFFLE(3, 1, 0, 2)));
                return fmacFlags2<U, Live>(R, _mm_blend_ps(res, _mm_setzero_ps(), 8), fl);
            }
        }
        return _mm_loadu_ps(r);
    }

    // ------------------------------------------------------------------------------------------------
    // Lower (copia de lower<L, PC, SuppressVf>). Las colas (Q, P, banderas) y los tiempos los pone el codigo
    // generado: aqui solo se calculan los valores. mem: memoria de datos de 16 KB.
    // ------------------------------------------------------------------------------------------------
    struct LowOut2
    {
        float qv = 0.0f;  // DIV/SQRT/RSQRT: valor para Q (ya normalizado como en queueQ)
        uint32_t di = 0u; // DIV/SQRT/RSQRT: bits D/I (& 0x30)
        float pv = 0.0f;  // EFU: valor para P (normalizado como en queueP)
        uint32_t tgt = 0u;
        bool taken = false;
    };

    template <uint8_t dest>
    VU1REC_INLINE void storeLanes(uint8_t *p, __m128 v)
    {
        if constexpr (dest == 0xFu)
            _mm_storeu_ps(reinterpret_cast<float *>(p), v);
        else
        {
            alignas(16) uint32_t w[4];
            _mm_store_ps(reinterpret_cast<float *>(w), v);
            if constexpr (dest & 8u) std::memcpy(p + 0, &w[0], 4);
            if constexpr (dest & 4u) std::memcpy(p + 4, &w[1], 4);
            if constexpr (dest & 2u) std::memcpy(p + 8, &w[2], 4);
            if constexpr (dest & 1u) std::memcpy(p + 12, &w[3], 4);
        }
    }

    VU1REC_INLINE __m128 loadq(const uint8_t *p) { return _mm_loadu_ps(reinterpret_cast<const float *>(p)); }

    // Bk: registro VI que el par anterior acaba de escribir (las ramas ven el valor anterior, bkVal).
    template <uint8_t Bk>
    VU1REC_INLINE int32_t brVi2(const Regs2 &R, int32_t bkVal, uint8_t reg)
    {
        if (reg == 0u)
            return 0;
        if (Bk != 0u && reg == Bk)
            return bkVal;
        return R.vi[reg];
    }

    template <uint32_t L, uint32_t PC, uint8_t SuppressVf, uint8_t Bk>
    VU1REC_INLINE void lo2(Regs2 &R, Ctx &c, uint8_t *mem, uint64_t cyc, int32_t bkVal, LowOut2 &o)
    {
        constexpr uint8_t opHi = static_cast<uint8_t>((L >> 25) & 0x7Fu);
        constexpr uint8_t vfT = cFT(L), vfS = cFS(L), viT = cVIT(L), viS = cVIS(L), viD = cVID(L);
        constexpr uint8_t dest = cDEST(L);
        constexpr uint32_t pcMask = 0x3FFFu;
        constexpr uint32_t dataMask = 0x3FFFu;
        constexpr bool vfOk = vfT != 0u && vfT != SuppressVf;
        auto setVi = [&R](uint8_t reg, int32_t value) __attribute__((always_inline)) { if (reg != 0u) R.vi[reg] = static_cast<int16_t>(value); };
        (void)viD; (void)vfS; (void)cyc; (void)bkVal; (void)mem; (void)c;
        (void)setVi;
        if constexpr (L == 0u || L == 0x8000033Cu)
            return;
        else if constexpr (opHi == 0x00u) // LQ
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(R.vi[viS] + cIMM11(L))) * 16u) & dataMask;
            if constexpr (vfOk)
                R.v[vfT] = blendDest<dest>(R.v[vfT], loadq(mem + addr));
        }
        else if constexpr (opHi == 0x01u) // SQ
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(R.vi[viT] + cIMM11(L))) * 16u) & dataMask;
            if (c.xgA)
                xgTo(c, cyc);
            storeLanes<dest>(mem + addr, R.v[vfS]);
        }
        else if constexpr (opHi == 0x04u || opHi == 0x05u) // ILW / ISW
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<int32_t>(R.vi[viS] + cIMM11(L))) * 16u) & dataMask;
            if constexpr (opHi == 0x04u)
            {
                constexpr int comp = (dest & 8u) ? 0 : (dest & 4u) ? 1 : (dest & 2u) ? 2 : 3;
                uint32_t v;
                std::memcpy(&v, mem + addr + comp * 4, 4);
                setVi(viT, static_cast<int16_t>(v & 0xFFFFu));
            }
            else
            {
                const uint32_t val = static_cast<uint16_t>(R.vi[viT] & 0xFFFF);
                if (c.xgA)
                    xgTo(c, cyc);
                storeLanes<dest>(mem + addr, _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(val))));
            }
        }
        else if constexpr (opHi == 0x08u || opHi == 0x09u) // IADDIU / ISUBIU
        {
            constexpr int16_t imm = static_cast<int16_t>(static_cast<int16_t>(L & 0x7FFu) | ((L >> 10) & 0x7800u));
            if constexpr (opHi == 0x08u) setVi(viT, static_cast<int16_t>(R.vi[viS] + imm));
            else setVi(viT, static_cast<int16_t>(R.vi[viS] - imm));
        }
        else if constexpr (opHi == 0x10u || opHi == 0x12u || opHi == 0x13u) // FCEQ / FCAND / FCOR
        {
            constexpr uint32_t imm24 = L & 0xFFFFFFu;
            if constexpr (opHi == 0x10u) setVi(1, ((R.clip & 0xFFFFFFu) == imm24) ? 1 : 0);
            else if constexpr (opHi == 0x12u) setVi(1, ((R.clip & imm24) != 0u) ? 1 : 0);
            else setVi(1, ((R.clip | imm24) == 0xFFFFFFu) ? 1 : 0);
        }
        else if constexpr (opHi == 0x11u) // FCSET (la entrada de la cola la pone el codigo generado)
            R.wclip = L & 0xFFFFFFu;
        else if constexpr (opHi == 0x14u || opHi == 0x16u || opHi == 0x17u) // FSEQ / FSAND / FSOR
        {
            constexpr uint16_t imm12 = static_cast<uint16_t>((((L >> 21) & 1u) << 11) | (L & 0x7FFu));
            if constexpr (opHi == 0x14u) setVi(viT, ((R.status & 0xFFFu) == imm12) ? 1 : 0);
            else if constexpr (opHi == 0x16u) setVi(viT, static_cast<int32_t>((R.status & 0xFFFu) & imm12));
            else setVi(viT, static_cast<int32_t>((R.status & 0xFFFu) | imm12));
        }
        else if constexpr (opHi == 0x15u) // FSSET: solo cola (codigo generado)
        {
        }
        else if constexpr (opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu) // FMEQ / FMAND / FMOR
        {
            const uint32_t v = static_cast<uint16_t>(R.vi[viS]);
            if constexpr (opHi == 0x18u) setVi(viT, ((R.mac & 0xFFFFu) == v) ? 1 : 0);
            else if constexpr (opHi == 0x1Au) setVi(viT, static_cast<int32_t>(R.mac & v));
            else setVi(viT, static_cast<int32_t>(R.mac | v));
        }
        else if constexpr (opHi == 0x1Cu) // FCGET
            setVi(viT, static_cast<int32_t>(R.clip & 0x0FFFu));
        else if constexpr (opHi == 0x20u || opHi == 0x21u) // B / BAL
        {
            o.tgt = (PC + 8u + static_cast<uint32_t>(static_cast<int32_t>(cIMM11(L)) * 8)) & pcMask;
            if constexpr (opHi == 0x21u) setVi(viT, static_cast<int32_t>((PC + 16u) / 8u));
            o.taken = true;
        }
        else if constexpr (opHi == 0x24u || opHi == 0x25u) // JR / JALR
        {
            o.tgt = (static_cast<uint32_t>(static_cast<uint16_t>(brVi2<Bk>(R, bkVal, viS))) * 8u) & pcMask;
            if constexpr (opHi == 0x25u) setVi(viT, static_cast<int32_t>((PC + 16u) / 8u));
            o.taken = true;
        }
        else if constexpr (opHi >= 0x28u && opHi <= 0x2Fu) // IBxx
        {
            const int16_t a = static_cast<int16_t>(brVi2<Bk>(R, bkVal, viS));
            if constexpr (opHi == 0x28u) o.taken = a == static_cast<int16_t>(brVi2<Bk>(R, bkVal, viT));
            else if constexpr (opHi == 0x29u) o.taken = a != static_cast<int16_t>(brVi2<Bk>(R, bkVal, viT));
            else if constexpr (opHi == 0x2Cu) o.taken = a < 0;
            else if constexpr (opHi == 0x2Du) o.taken = a > 0;
            else if constexpr (opHi == 0x2Eu) o.taken = a <= 0;
            else o.taken = a >= 0;
        }
        else if constexpr (opHi == 0x40u)
        {
            constexpr uint8_t funct = static_cast<uint8_t>(L & 0x3Fu);
            if constexpr (funct == 0x30u) setVi(viD, static_cast<int16_t>(R.vi[viS] + R.vi[viT]));
            else if constexpr (funct == 0x31u) setVi(viD, static_cast<int16_t>(R.vi[viS] - R.vi[viT]));
            else if constexpr (funct == 0x32u)
            {
                constexpr int16_t imm5 = static_cast<int16_t>(static_cast<int32_t>(((L >> 6) & 0x1Fu) << 27) >> 27);
                setVi(viT, static_cast<int16_t>(R.vi[viS] + imm5));
            }
            else if constexpr (funct == 0x34u) setVi(viD, R.vi[viS] & R.vi[viT]);
            else if constexpr (funct == 0x35u) setVi(viD, R.vi[viS] | R.vi[viT]);
            else if constexpr (funct >= 0x3Cu)
            {
                constexpr uint8_t f2 = static_cast<uint8_t>((L & 3u) | ((L >> 4) & 0x7Cu));
                if constexpr (f2 == 0x30u) // MOVE
                {
                    if constexpr (vfOk) R.v[vfT] = blendDest<dest>(R.v[vfT], R.v[vfS]);
                }
                else if constexpr (f2 == 0x31u) // MR32
                {
                    if constexpr (vfOk) R.v[vfT] = blendDest<dest>(R.v[vfT], _mm_shuffle_ps(R.v[vfS], R.v[vfS], _MM_SHUFFLE(0, 3, 2, 1)));
                }
                else if constexpr (f2 == 0x34u || f2 == 0x36u) // LQI / LQD
                {
                    if constexpr (f2 == 0x36u) setVi(viS, static_cast<int16_t>(R.vi[viS] - 1));
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(R.vi[viS])) * 16u) & dataMask;
                    if constexpr (vfOk) R.v[vfT] = blendDest<dest>(R.v[vfT], loadq(mem + addr));
                    if constexpr (f2 == 0x34u) setVi(viS, static_cast<int16_t>(R.vi[viS] + 1));
                }
                else if constexpr (f2 == 0x35u || f2 == 0x37u) // SQI / SQD
                {
                    if constexpr (f2 == 0x37u) setVi(viT, static_cast<int16_t>(R.vi[viT] - 1));
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(R.vi[viT])) * 16u) & dataMask;
                    if (c.xgA)
                        xgTo(c, cyc);
                    storeLanes<dest>(mem + addr, R.v[vfS]);
                    if constexpr (f2 == 0x35u) setVi(viT, static_cast<int16_t>(R.vi[viT] + 1));
                }
                else if constexpr (f2 == 0x38u) // DIV
                {
                    const float num = norm(lane(R.v[vfS], (L >> 21) & 3u));
                    const float den = norm(lane(R.v[vfT], (L >> 23) & 3u));
                    uint32_t di = 0u;
                    float res;
                    if (den == 0.0f)
                    {
                        di = num == 0.0f ? 0x10u : 0x20u;
                        res = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
                    }
                    else
                        res = num / den;
                    o.qv = normResult(normResult(res));
                    o.di = di & 0x30u;
                }
                else if constexpr (f2 == 0x39u) // SQRT
                {
                    const float val = norm(lane(R.v[vfT], (L >> 23) & 3u));
                    o.qv = normResult(std::sqrt(std::fabs(val)));
                    o.di = (val < 0.0f ? 0x10u : 0u) & 0x30u;
                }
                else if constexpr (f2 == 0x3Au) // RSQRT
                {
                    const float num = norm(lane(R.v[vfS], (L >> 21) & 3u));
                    const float rad = norm(lane(R.v[vfT], (L >> 23) & 3u));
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
                    o.qv = normResult(normResult(res));
                    o.di = di & 0x30u;
                }
                else if constexpr (f2 == 0x3Bu || f2 == 0x7Bu) // WAITQ / WAITP
                {
                }
                else if constexpr (f2 == 0x3Cu) // MTIR
                {
                    uint32_t v;
                    const float f = lane(R.v[vfS], (L >> 21) & 3u);
                    std::memcpy(&v, &f, 4);
                    setVi(viT, static_cast<int16_t>(v & 0xFFFFu));
                }
                else if constexpr (f2 == 0x3Du) // MFIR
                {
                    const int32_t v = static_cast<int16_t>(R.vi[viS] & 0xFFFF);
                    if constexpr (vfOk) R.v[vfT] = blendDest<dest>(R.v[vfT], _mm_castsi128_ps(_mm_set1_epi32(v)));
                }
                else if constexpr (f2 == 0x3Eu || f2 == 0x3Fu) // ILWR / ISWR
                {
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(R.vi[viS])) * 16u) & dataMask;
                    if constexpr (f2 == 0x3Eu)
                    {
                        constexpr int comp = (dest & 8u) ? 0 : (dest & 4u) ? 1 : (dest & 2u) ? 2 : 3;
                        uint32_t v;
                        std::memcpy(&v, mem + addr + comp * 4, 4);
                        setVi(viT, static_cast<int16_t>(v & 0xFFFFu));
                    }
                    else
                    {
                        const uint32_t val = static_cast<uint16_t>(R.vi[viT] & 0xFFFF);
                        if (c.xgA)
                            xgTo(c, cyc);
                        storeLanes<dest>(mem + addr, _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(val))));
                    }
                }
                else if constexpr (f2 == 0x40u || f2 == 0x41u) // RNEXT / RGET
                {
                    if constexpr (f2 == 0x40u)
                    {
                        const uint32_t x = (R.r >> 4) & 1u, y = (R.r >> 22) & 1u;
                        R.r = ((R.r << 1) ^ x ^ y) & 0x007FFFFFu;
                        R.r |= 0x3F800000u;
                    }
                    if constexpr (vfOk) R.v[vfT] = blendDest<dest>(R.v[vfT], _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(R.r))));
                }
                else if constexpr (f2 == 0x42u || f2 == 0x43u) // RINIT / RXOR
                {
                    uint32_t bits;
                    const float f = lane(R.v[vfS], (L >> 21) & 3u);
                    std::memcpy(&bits, &f, 4);
                    if constexpr (f2 == 0x42u) R.r = 0x3F800000u | (bits & 0x007FFFFFu);
                    else R.r = 0x3F800000u | ((R.r ^ bits) & 0x007FFFFFu);
                }
                else if constexpr (f2 == 0x64u) // MFP
                {
                    if constexpr (vfOk) R.v[vfT] = blendDest<dest>(R.v[vfT], _mm_set1_ps(R.p));
                }
                else if constexpr (f2 == 0x68u) setVi(viT, static_cast<int32_t>(c.s->top & 0x3FFu));
                else if constexpr (f2 == 0x69u) setVi(viT, static_cast<int32_t>(c.s->itop & 0x3FFu));
                else if constexpr (f2 == 0x6Cu) // XGKICK
                {
                    c.cyc = cyc;
                    xgStart(c, static_cast<uint16_t>(R.vi[viS]));
                }
                else if constexpr (f2 >= 0x70u && f2 <= 0x73u) // ESADD / ERSADD / ELENG / ERLENG
                {
                    const __m128 V = R.v[vfS];
                    const float x = norm(lane(V, 0)), y = norm(lane(V, 1)), z = norm(lane(V, 2));
                    const float sum = x * x + y * y + z * z;
                    if constexpr (f2 == 0x70u) o.pv = normResult(sum);
                    else if constexpr (f2 == 0x71u) o.pv = normResult(sum != 0.0f ? 1.0f / sum : sum);
                    else if constexpr (f2 == 0x72u) o.pv = normResult(std::sqrt(sum));
                    else
                    {
                        const float len = std::sqrt(sum);
                        o.pv = normResult(len != 0.0f ? 1.0f / len : len);
                    }
                }
                else if constexpr (f2 == 0x74u || f2 == 0x75u)
                {
                    const float x = norm(lane(R.v[vfS], 0));
                    const float oo = norm(lane(R.v[vfS], f2 == 0x74u ? 1 : 2));
                    o.pv = normResult(x != 0.0f ? eatan(oo / x) : 0.0f);
                }
                else if constexpr (f2 == 0x76u)
                {
                    float sum = 0.0f;
                    for (uint32_t k = 0; k < 4u; ++k)
                        sum += norm(lane(R.v[vfS], k));
                    o.pv = normResult(sum);
                }
                else if constexpr (f2 >= 0x77u && f2 <= 0x7Du)
                {
                    const float v = norm(lane(R.v[vfS], (L >> 21) & 3u));
                    if constexpr (f2 == 0x77u)
                    {
                        float res = v;
                        if (res >= 0.0f)
                        {
                            res = std::sqrt(res);
                            if (res != 0.0f)
                                res = 1.0f / res;
                        }
                        o.pv = normResult(res);
                    }
                    else if constexpr (f2 == 0x78u) o.pv = normResult(v >= 0.0f ? std::sqrt(v) : v);
                    else if constexpr (f2 == 0x79u) o.pv = normResult(esin(v));
                    else if constexpr (f2 == 0x7Au) o.pv = normResult(v != 0.0f ? 1.0f / v : v);
                    else if constexpr (f2 == 0x7Cu) o.pv = normResult(eatan(v));
                    else if constexpr (f2 == 0x7Du) o.pv = normResult(eexp(v));
                }
            }
        }
    }

    // Tabla generada (src/lib/vu/rec2/vu1rec2_table.cpp): mismo orden y hashes que kPrograms.
    extern const ProgramEntry kPrograms2[];
    extern const uint32_t kProgramCount2;
}
