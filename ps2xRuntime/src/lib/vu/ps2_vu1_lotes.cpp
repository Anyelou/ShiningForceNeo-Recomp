// SFN (20-12): geometria nativa; ver ps2_vu1_lotes.h. Codigo propio: las cuentas se han sacado del microcodigo del juego.
// El orden de las operaciones importa (el VU redondea en cada una) y se respeta.
#include "ps2_vu1_lotes.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <limits>

namespace vu1rec
{
#ifdef VU1REC_BANCO
    bool g_vuLotes = true;
    uint64_t g_lotesN[5][2]{}; // banco: llamadas con exito y vueltas de cada lote
    uint64_t g_lotesNo[8]{};   // banco: motivos por los que un lote no se hace
#define SFN_NO(i) (++g_lotesNo[i])
#else
#define SFN_NO(i) ((void)0)
    bool g_vuLotes = [] { FILE *f = std::fopen("sfn_vu1lotes_off.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
#endif

    namespace
    {
        using V = __m128;
        using I = __m128i;
        inline V leer(const uint8_t *m, int32_t q) { return _mm_loadu_ps(reinterpret_cast<const float *>(m + q * 16)); }
        inline void poner(uint8_t *m, int32_t q, V v) { _mm_storeu_ps(reinterpret_cast<float *>(m + q * 16), v); }
        inline V todo(float f) { return _mm_set1_ps(f); }
        template <int k> inline V car(V v) { return _mm_shuffle_ps(v, v, k * 0x55); } // carril k en los cuatro
        inline V mas(V a, V b, V c) { return _mm_fmadd_ps(a, b, c); }                 // a * b + c con un solo redondeo
        inline I ent(V v) { return _mm_castps_si128(v); }
        inline V flo(I v) { return _mm_castsi128_ps(v); }
        inline V itof(V v) { return _mm_cvtepi32_ps(ent(v)); }
        // FTOI: trunca y satura (cvttps da 0x80000000 si se pasa: por arriba hay que dar 0x7FFFFFFF).
        inline I ftoi(V v) { return _mm_xor_si128(_mm_cvttps_epi32(v), ent(_mm_cmpge_ps(v, todo(2147483648.0f)))); }
        inline V sinDesn(V v) { return _mm_add_ps(v, _mm_setzero_ps()); } // constantes de MAX/MIN: los desnormales valen 0
        inline bool igual(V a, V b) { return _mm_movemask_epi8(_mm_cmpeq_epi32(ent(a), ent(b))) == 0xFFFF; }
        inline V xyz(V nuevo, V w) { return _mm_blend_ps(nuevo, w, 8); } // xyz de uno y w del otro

        struct M4 // matriz por columnas con cada elemento repetido en los cuatro carriles
        {
            V e[4][4]; // [fila del registro][componente del resultado]
            void poner4(const V *r)
            {
                for (int i = 0; i < 4; ++i)
                {
                    e[i][0] = car<0>(r[i]);
                    e[i][1] = car<1>(r[i]);
                    e[i][2] = car<2>(r[i]);
                    e[i][3] = car<3>(r[i]);
                }
            }
            inline V por(int c, V x, V y, V z, V w) const
            {
                return mas(e[3][c], w, mas(e[2][c], z, mas(e[1][c], y, _mm_mul_ps(e[0][c], x))));
            }
        };
        struct Raro // mayor valor absoluto visto (como entero): exponente 255 = infinito o NaN
        {
            I m = _mm_setzero_si128();
            void ver(V v) { m = _mm_max_epu32(m, _mm_and_si128(ent(v), _mm_set1_epi32(0x7FFFFFFF))); }
            bool hay() const { return _mm_movemask_epi8(_mm_cmpgt_epi32(m, _mm_set1_epi32(0x7F7FFFFF))) != 0; }
        };
        // [a, b) en dobles palabras dentro de la memoria de datos, sin dar la vuelta.
        inline bool dentro(int32_t a, int32_t b) { return a >= 0 && b <= 1024; }
        inline bool separados(int32_t a, int32_t b, int32_t c, int32_t d) { return b <= c || d <= a; } // [a, b) y [c, d)
        // Si hay un paquete saliendo (XGKICK va leyendo la memoria mientras el programa sigue), solo se puede escribir de
        // golpe donde ese paquete ya no vaya a leer.
        inline bool paqueteLibre(Ctx &c, uint64_t cyc, int32_t a, int32_t b, int32_t a2, int32_t b2)
        {
            if (!c.xgA)
                return true;
            xgTo(c, cyc);
            if (!c.xgA)
                return true;
            if (c.xgTagEnd == 0u || !c.xgEop)
                return false;
            const uint32_t ini = c.xgSrc + c.xgCopied, fin = c.xgSrc + c.xgTagEnd;
            const auto libre = [&](int32_t x, int32_t y) { return fin <= static_cast<uint32_t>(x) * 16u || ini >= static_cast<uint32_t>(y) * 16u; };
            return fin <= c.memSize && libre(a, b) && libre(a2, b2);
        }

        // Banderas MAC (bits 0-15) y STATUS (16-19) de un resultado de cuatro carriles, como fmacFlags2.
        inline uint32_t mac4(V x)
        {
            static constexpr uint8_t kInv4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
            const uint32_t s = kInv4[_mm_movemask_ps(x)], z = kInv4[_mm_movemask_ps(_mm_cmpeq_ps(x, _mm_setzero_ps()))];
            return s << 4 | z | (s != 0u ? 0x20000u : 0u) | (z != 0u ? 0x10000u : 0u);
        }

        template <int N>
        uint32_t hacer(LoteE &e, Ctx &cx, uint8_t *mem, uint64_t cyc, uint64_t tope)
        {
            constexpr bool huesos = N >= 3;
            const int32_t n = static_cast<int32_t>(std::min<uint64_t>(static_cast<uint64_t>(std::clamp(e.vi2, 0, 60)), tope));
            const int32_t ori = e.vi5 - (huesos ? 0 : 3), sal = e.vi4, sal2 = e.vi8, n4 = (n + 3) & ~3;
            if (n <= 0 || !dentro(ori, ori + 3 * n4 + 3) || !dentro(sal, sal + 3 * n) || !dentro(sal2, sal2 + n) ||
                !separados(ori, ori + 3 * n + 3, sal, sal + 3 * n) || !separados(ori, ori + 3 * n + 3, sal2, sal2 + n) ||
                !separados(sal, sal + 3 * n, sal2, sal2 + n))
            {
                SFN_NO(0);
                return 0;
            }
            V esc, desp;
            if constexpr (huesos)
            {
                if (!separados(sal, sal + 3 * n, 730, 732) || !separados(sal2, sal2 + n, 730, 732))
                    return 0;
                esc = e.esc = leer(mem, 730);
                desp = e.desp = leer(mem, 731);
            }
            else
            {
                esc = e.esc;
                desp = e.desp;
                if (!igual(e.v20, leer(mem, ori)) || !igual(e.v21, leer(mem, ori + 1)) || !igual(e.v22, leer(mem, ori + 2)))
                {
                    SFN_NO(1);
                    return 0;
                }
            }
            Raro k;
            for (int i = 0; i < 4; ++i)
                k.ver(e.m[i]);
            if constexpr (N == 1)
            {
                k.ver(e.n[0]);
                k.ver(e.n[1]);
            }
            else
                for (int i = 0; i < 4; ++i)
                {
                    k.ver(e.n[i]);
                    k.ver(e.l[i]);
                }
            k.ver(e.v16); k.ver(e.v17); k.ver(e.v18); k.ver(e.ka); k.ver(e.kb); k.ver(esc); k.ver(desp); k.ver(e.p1); k.ver(e.p2);
            const float s0 = _mm_cvtss_f32(car<2>(e.v16));
            if (k.hay() || !(s0 >= 1.0f || s0 <= -1.0f || s0 == 0.0f)) // 0 = piezas que se ven por las dos caras
            {
                SFN_NO(2);
                return 0;
            }
            if (!paqueteLibre(cx, cyc, sal, sal + 3 * n, sal2, sal2 + n))
            {
                SFN_NO(3);
                return 0;
            }

            M4 mp, mn, ml;
            mp.poner4(e.m);
            if constexpr (N != 1)
            {
                mn.poner4(e.n);
                ml.poner4(e.l);
            }
            const V cero = _mm_setzero_ps(), uno = todo(1.0f), v255 = todo(255.0f);
            const V ex = car<0>(esc), ey = car<1>(esc), ez = car<2>(esc), ew = car<3>(esc);
            const V dx = car<0>(desp), dy = car<1>(desp), dz = car<2>(desp);
            const V ax = car<0>(e.v16), ay = car<1>(e.v16), aw = car<3>(e.v16);
            const V bx = car<0>(e.v17), by = car<1>(e.v17), bw = car<3>(e.v17);
            const V nieA = car<3>(e.ka), nieB = car<3>(e.kb);
            const V topeRGB = sinDesn(car<1>(e.v18)), topeA = sinDesn(car<2>(e.v18));
            const V signo = _mm_set_ps(s0, -s0, s0, -s0); // se cambia de signo antes de usarlo
            const I idx = _mm_setr_epi32(0, 1, 2, 3);

            V pX = _mm_shuffle_ps(_mm_unpacklo_ps(e.p2, e.p1), _mm_unpacklo_ps(e.p2, e.p1), 0x44); // carriles 2 y 3: los dos anteriores
            V pY = _mm_shuffle_ps(_mm_unpacklo_ps(e.p2, e.p1), _mm_unpacklo_ps(e.p2, e.p1), 0xEE);
            V pZ = _mm_shuffle_ps(_mm_unpackhi_ps(e.p2, e.p1), _mm_unpackhi_ps(e.p2, e.p1), 0x44);
            I cuenta = _mm_setzero_si128();
            uint64_t adc = 0;
            int32_t hechos = 0;
            e.fin = false;
            while (hechos < n)
            {
                const int32_t i = hechos, m = std::min(4, n - i), p = ori + 3 * i;
                V px, py, pz, pw, nx, ny, nz, nw;
                // en un grupo a medias, los carriles de sobra repiten el primer vertice
                const int32_t p1 = p + (m > 1 ? 3 : 0), p2 = p + (m > 2 ? 6 : 0), p3 = p + (m > 3 ? 9 : 0);
                V tu = leer(mem, p + 2), tv = leer(mem, p1 + 2), tz = leer(mem, p2 + 2), tw = leer(mem, p3 + 2);
                Raro r;
                if constexpr (!huesos)
                {
                    px = leer(mem, p); py = leer(mem, p1); pz = leer(mem, p2); pw = leer(mem, p3);
                    nx = leer(mem, p + 1); ny = leer(mem, p1 + 1); nz = leer(mem, p2 + 1); nw = leer(mem, p3 + 1);
                    r.ver(px); r.ver(py); r.ver(pz); r.ver(pw);
                    if constexpr (N == 2)
                    {
                        r.ver(nx); r.ver(ny); r.ver(nz); r.ver(nw);
                    }
                }
                else
                {
                    V pos[4], nor[4];
                    bool mal = false;
                    for (int j = 0; j < 4; ++j)
                    {
                        const int32_t q = j == 0 ? p : j == 1 ? p1 : j == 2 ? p2 : p3;
                        const V v = leer(mem, q), no = leer(mem, q + 1);
                        const V vx = car<0>(v), vy = car<1>(v), vz = car<2>(v), px1 = car<0>(no), py1 = car<1>(no), pz1 = car<2>(no);
                        r.ver(v);
                        r.ver(no);
                        const auto hueso = [&](int comp, V &pp, V &nn) {
                            int32_t h;
                            std::memcpy(&h, mem + (q + 2) * 16 + comp * 4, 4);
                            const int32_t h0 = static_cast<int16_t>(static_cast<int16_t>(h) + 384);
                            h = h0 & 1023;
                            if (h > 1020 || !separados(h, h + 4, sal, sal + 3 * n) || !separados(h, h + 4, sal2, sal2 + n))
                            {
                                mal = true;
                                h = 0;
                            }
                            if (i + j == n - 1)
                            {
                                (comp == 2 || N == 4 ? e.vi11 : e.vi12) = h0;
                                e.v24 = leer(mem, h);
                                e.v25 = leer(mem, h + 1);
                            }
                            const V a = leer(mem, h), b = leer(mem, h + 1), c = leer(mem, h + 2), d = leer(mem, h + 3);
                            r.ver(a); r.ver(b); r.ver(c); r.ver(d);
                            pp = mas(d, uno, mas(c, vz, mas(b, vy, _mm_mul_ps(a, vx))));
                            nn = mas(c, pz1, mas(b, py1, _mm_mul_ps(a, px1)));
                        };
                        V a1, b1;
                        if constexpr (N == 3)
                        {
                            V a2, b2;
                            hueso(2, a1, b1);
                            hueso(3, a2, b2);
                            const V w1 = car<3>(v), w2 = _mm_sub_ps(uno, w1);
                            a2 = _mm_mul_ps(a2, w2);
                            if (i + j == n - 1)
                            {
                                e.v19 = a2;
                                e.v30 = xyz(e.v30, w1);
                                e.v31 = xyz(e.v31, w2);
                            }
                            a1 = _mm_add_ps(_mm_mul_ps(a1, w1), a2);
                            b1 = _mm_add_ps(_mm_mul_ps(b1, w1), _mm_mul_ps(b2, w2));
                        }
                        else
                        {
                            hueso(3, a1, b1);
                            a1 = _mm_add_ps(a1, cero);
                            b1 = _mm_add_ps(b1, cero);
                        }
                        pos[j] = a1;
                        nor[j] = xyz(b1, no);
                    }
                    if (mal)
                    {
                        SFN_NO(5);
                        break;
                    }
                    px = pos[0]; py = pos[1]; pz = pos[2]; pw = pos[3];
                    nx = nor[0]; ny = nor[1]; nz = nor[2]; nw = nor[3];
                }
                r.ver(xyz(tu, cero)); r.ver(xyz(tv, cero)); r.ver(xyz(tz, cero)); r.ver(xyz(tw, cero)); // w se copia tal cual
                if (r.hay())
                {
                    SFN_NO(4);
                    break;
                }
                _MM_TRANSPOSE4_PS(px, py, pz, pw);
                const V cw = mp.por(3, px, py, pz, pw);
                _MM_TRANSPOSE4_PS(nx, ny, nz, nw);
                _MM_TRANSPOSE4_PS(tu, tv, tz, tw);

                // posicion: recorte aparte (x escala) y pantalla
                // DIV entre cero: el maximo con el signo del divisor
                const V maximo = _mm_or_ps(_mm_and_ps(cw, todo(-0.0f)), todo(std::numeric_limits<float>::max()));
                const V q = _mm_blendv_ps(_mm_div_ps(uno, cw), maximo, _mm_cmpeq_ps(cw, cero));
                const V cx1 = _mm_mul_ps(mp.por(0, px, py, pz, pw), ex), cy1 = _mm_mul_ps(mp.por(1, px, py, pz, pw), ey);
                const V cz1 = _mm_mul_ps(mp.por(2, px, py, pz, pw), ez), cw1 = _mm_mul_ps(cw, ew);
                const V X = _mm_add_ps(_mm_mul_ps(cx1, q), dx), Y = _mm_add_ps(_mm_mul_ps(cy1, q), dy), Z = _mm_add_ps(_mm_mul_ps(cz1, q), dz);

                // dentro del margen de dibujo: suma 0x80 (x) + 0x40 (y) + 0x10 (w) por vertice
                const V t1x = _mm_sub_ps(ax, X), t1y = _mm_sub_ps(ay, Y), t1w = _mm_sub_ps(aw, cw1);
                const V t2x = _mm_sub_ps(X, bx), t2y = _mm_sub_ps(Y, by), t2w = _mm_sub_ps(cw1, bw);
                const I valido = _mm_cmpgt_epi32(_mm_set1_epi32(m), idx);
                I c1 = _mm_and_si128(_mm_srli_epi32(ent(_mm_and_ps(t1x, t2x)), 24), _mm_set1_epi32(0x80));
                c1 = _mm_or_si128(c1, _mm_and_si128(_mm_srli_epi32(ent(_mm_and_ps(t1y, t2y)), 25), _mm_set1_epi32(0x40)));
                c1 = _mm_or_si128(c1, _mm_and_si128(_mm_srli_epi32(ent(_mm_and_ps(t1w, t2w)), 27), _mm_set1_epi32(0x10)));
                cuenta = _mm_add_epi32(cuenta, _mm_and_si128(c1, valido));

                // cara: producto vectorial con los dos vertices anteriores de la tira
                const V X1 = flo(_mm_alignr_epi8(ent(X), ent(pX), 12)), X2 = flo(_mm_alignr_epi8(ent(X), ent(pX), 8));
                const V Y1 = flo(_mm_alignr_epi8(ent(Y), ent(pY), 12)), Y2 = flo(_mm_alignr_epi8(ent(Y), ent(pY), 8));
                const V ux = _mm_sub_ps(X1, X2), uy = _mm_sub_ps(Y1, Y2), wx = _mm_sub_ps(X, X2), wy = _mm_sub_ps(Y, Y2);
                const V cara = _mm_mul_ps(_mm_fnmadd_ps(wx, uy, _mm_mul_ps(ux, wy)), signo);
                const I fuera = _mm_and_si128(ent(_mm_cmpgt_ps(cara, cero)), valido);
                adc |= static_cast<uint64_t>(_mm_movemask_ps(flo(fuera))) << i;

                // niebla y vertice en coma fija
                const V nie = _mm_min_ps(_mm_max_ps(mas(nieB, q, nieA), cero), v255);
                const V dieciseis = todo(16.0f);
                I f0 = ftoi(_mm_mul_ps(nie, dieciseis));
                const I f0antes = f0;
                f0 = _mm_blendv_epi8(f0, _mm_or_si128(_mm_and_si128(f0, _mm_set1_epi32(0xFFFF)), _mm_set1_epi32(0x8000)), fuera);
                V o0 = flo(ftoi(_mm_mul_ps(X, dieciseis))), o1 = flo(ftoi(_mm_mul_ps(Y, dieciseis))), o2 = flo(ftoi(_mm_mul_ps(Z, dieciseis))), o3 = flo(f0);

                // color
                V r0, r1, r2, r3, luz3 = cero;
                if constexpr (N == 1)
                {
                    r0 = _mm_add_ps(_mm_mul_ps(itof(nx), car<0>(e.n[1])), car<0>(e.n[0]));
                    r1 = _mm_add_ps(_mm_mul_ps(itof(ny), car<1>(e.n[1])), car<1>(e.n[0]));
                    r2 = _mm_add_ps(_mm_mul_ps(itof(nz), car<2>(e.n[1])), car<2>(e.n[0]));
                    r3 = _mm_add_ps(_mm_mul_ps(itof(nw), car<3>(e.n[1])), car<3>(e.n[0]));
                    r0 = _mm_min_ps(_mm_max_ps(r0, cero), topeRGB);
                    r1 = _mm_min_ps(_mm_max_ps(r1, cero), topeRGB);
                    r2 = _mm_min_ps(_mm_max_ps(r2, cero), topeRGB);
                    r3 = _mm_min_ps(r3, topeA);
                }
                else
                {
                    const V lx = _mm_max_ps(mn.por(0, nx, ny, nz, nw), cero), ly = _mm_max_ps(mn.por(1, nx, ny, nz, nw), cero);
                    const V lz = _mm_max_ps(mn.por(2, nx, ny, nz, nw), cero), lw = _mm_max_ps(mn.por(3, nx, ny, nz, nw), cero);
                    luz3 = mas(ml.e[2][3], lz, mas(ml.e[1][3], ly, _mm_mul_ps(ml.e[0][3], lx))); // ACC.w que queda
                    r0 = _mm_max_ps(_mm_min_ps(ml.por(0, lx, ly, lz, lw), topeRGB), cero);
                    r1 = _mm_max_ps(_mm_min_ps(ml.por(1, lx, ly, lz, lw), topeRGB), cero);
                    r2 = _mm_max_ps(_mm_min_ps(ml.por(2, lx, ly, lz, lw), topeRGB), cero);
                    r3 = _mm_max_ps(_mm_min_ps(ml.por(3, lx, ly, lz, lw), topeA), cero);
                }
                r0 = flo(ftoi(r0)); r1 = flo(ftoi(r1)); r2 = flo(ftoi(r2)); r3 = flo(ftoi(r3));

                // textura
                if constexpr (huesos)
                {
                    tu = _mm_mul_ps(tu, q);
                    tv = _mm_mul_ps(tv, q);
                    tz = q;
                }
                else
                {
                    tu = _mm_mul_ps(mas(car<0>(e.ka), uno, _mm_mul_ps(tu, car<0>(e.kb))), q);
                    tv = _mm_mul_ps(mas(car<1>(e.ka), uno, _mm_mul_ps(tv, car<1>(e.kb))), q);
                    tz = _mm_mul_ps(tz, q);
                }

                V c0 = cx1, c4 = cy1, c2 = cz1, c3 = cw1;
                _MM_TRANSPOSE4_PS(c0, c4, c2, c3);
                _MM_TRANSPOSE4_PS(o0, o1, o2, o3);
                _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
                _MM_TRANSPOSE4_PS(tu, tv, tz, tw);
                const V fp[4] = {tu, tv, tz, tw}, fr[4] = {r0, r1, r2, r3}, fo[4] = {o0, o1, o2, o3}, fc[4] = {c0, c4, c2, c3};
                for (int j = 0; j < m; ++j)
                {
                    poner(mem, sal + 3 * (i + j), fp[j]);
                    poner(mem, sal + 3 * (i + j) + 1, fr[j]);
                    poner(mem, sal + 3 * (i + j) + 2, fo[j]);
                    poner(mem, sal2 + i + j, fc[j]);
                }
                hechos += m;
                if (hechos == e.vi2)
                {
                    // Ultima vuelta: los registros de trabajo que deja (los usa, si acaso, la rutina de recorte).
                    const int u = m - 1;
                    alignas(16) float t[10][4];
                    const V guardar[10] = {X, Y, Z, nie, q, cara, X1, Y1, _mm_shuffle_ps(pZ, pZ, 0xFF), luz3};
                    for (int j = 0; j < 10; ++j)
                        _mm_store_ps(t[j], guardar[j]);
                    alignas(16) float zz[8];
                    _mm_store_ps(zz, pZ);
                    _mm_store_ps(zz + 4, Z);
                    alignas(16) float xx[4], yy[4];
                    _mm_store_ps(xx, X2);
                    _mm_store_ps(yy, Y2);
                    const V a = _mm_setr_ps(t[6][u], t[7][u], zz[3 + u], 0.0f), b = _mm_setr_ps(xx[u], yy[u], zz[2 + u], 0.0f);
                    const V este = _mm_setr_ps(t[0][u], t[1][u], t[2][u], t[3][u]);
                    const V d1 = _mm_sub_ps(a, b), d2 = _mm_sub_ps(este, b);
                    const V acc = _mm_mul_ps(_mm_shuffle_ps(d1, d1, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(d2, d2, _MM_SHUFFLE(3, 1, 0, 2)));
                    const V prod = _mm_fnmadd_ps(_mm_shuffle_ps(d2, d2, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(d1, d1, _MM_SHUFFLE(3, 1, 0, 2)), acc);
                    e.v30 = xyz(prod, e.v30);
                    e.v31 = xyz(d2, e.v31);
                    e.q = t[4][u];
                    e.niebla = t[3][u];
                    uint32_t bc;
                    std::memcpy(&bc, &t[5][u], 4);
                    e.mac = ((bc & 0x80000000u) ? 0x20020u : 0u) | ((bc & 0x7FFFFFFFu) == 0u ? 0x10002u : 0u);
                    e.vi1 = static_cast<int32_t>(e.mac & 0x22u);
                    alignas(16) int32_t fi[4];
                    _mm_store_si128(reinterpret_cast<I *>(fi), f0antes);
                    const int32_t ilw = static_cast<int16_t>(fi[u]), marca = -32768;
                    const bool marcado = ((adc >> (n - 1)) & 1u) != 0u;
                    (N == 1 ? e.vi13 : e.vi14) = marca;
                    (N == 1 ? e.vi14 : e.vi13) = ilw;
                    if (marcado)
                        e.vi14 = ilw | marca;
                    e.v13 = xyz(fo[u], flo(_mm_set1_epi32(fi[u])));
                    e.v14 = fr[u];
                    e.v15 = este;
                    if constexpr (huesos)
                    {
                        e.acc = xyz(acc, todo(t[9][u]));
                        e.mac = 0u; // la ultima cuenta con banderas es "vf22.z = 0 + 1"
                    }
                    e.fin = true;
                }
                if (m == 4)
                {
                    pX = X; pY = Y; pZ = Z;
                }
                else
                {
                    // ultimo grupo, a medias: los dos ultimos vertices hechos, a los carriles 2 y 3
                    alignas(16) float t[8];
                    const auto mover = [&](V &ant, V v) {
                        _mm_store_ps(t, ant);
                        _mm_store_ps(t + 4, v);
                        ant = _mm_set_ps(t[3 + m], t[2 + m], 0.0f, 0.0f);
                    };
                    mover(pX, X); mover(pY, Y); mover(pZ, Z);
                }
            }
            if (hechos == 0)
                return 0;

            // Estado con el que empieza la vuelta siguiente.
            const V xy2 = _mm_unpackhi_ps(pX, pY);            // x-2 y-2 x-1 y-1
            e.p2 = xyz(_mm_shuffle_ps(xy2, pZ, _MM_SHUFFLE(3, 2, 1, 0)), e.p2);
            e.p1 = xyz(_mm_shuffle_ps(xy2, pZ, _MM_SHUFFLE(3, 3, 3, 2)), e.p1);
            if (hechos & 1)
                e.v16 = _mm_xor_ps(e.v16, _mm_castsi128_ps(_mm_setr_epi32(0, 0, static_cast<int>(0x80000000u), 0)));
            const bool fin = e.fin;
            const int32_t s = ori + 3 * hechos;
            e.v20 = leer(mem, s); e.v21 = leer(mem, s + 1); e.v22 = leer(mem, s + 2);
            if constexpr (huesos)
            {
                e.v20 = xyz(e.v20, uno);
                e.v22 = _mm_blend_ps(e.v22, uno, 4);
            }
            else
            {
                const V v = e.v20;
                const V a3 = mas(e.m[2], car<2>(v), mas(e.m[1], car<1>(v), _mm_mul_ps(e.m[0], car<0>(v))));
                e.v15 = mas(e.m[3], car<3>(v), a3);
                if constexpr (N == 1)
                {
                    e.v14 = itof(e.v21);
                    e.acc = a3;
                    if (fin)
                        e.mac = mac4(e.v15); // la ultima cuenta con banderas es la del vertice siguiente
                }
                else
                {
                    const V a2 = mas(e.n[1], car<1>(e.v21), _mm_mul_ps(e.n[0], car<0>(e.v21)));
                    e.acc = mas(e.n[2], car<2>(e.v21), a2);
                    if (fin)
                    {
                        // banderas de las dos ultimas MADDA, que llegan ya fuera del bucle
                        e.fq[0] = mac4(a2);
                        e.fq[1] = mac4(e.acc);
                    }
                }
            }
            cuenta = _mm_add_epi32(cuenta, _mm_shuffle_epi32(cuenta, 0x4E));
            cuenta = _mm_add_epi32(cuenta, _mm_shuffle_epi32(cuenta, 0xB1));
            e.vi2 = static_cast<int16_t>(e.vi2 - hechos);
            e.vi4 = static_cast<int16_t>(e.vi4 + 3 * hechos);
            e.vi5 = static_cast<int16_t>(e.vi5 + 3 * hechos);
            e.vi6 = static_cast<int16_t>(e.vi6 + _mm_cvtsi128_si32(cuenta));
            e.vi8 = static_cast<int16_t>(e.vi8 + hechos);
            e.adc = adc;
#ifdef VU1REC_BANCO
            ++g_lotesN[N][0];
            g_lotesN[N][1] += static_cast<uint64_t>(hechos);
#endif
            return static_cast<uint32_t>(hechos);
        }
    }

    uint32_t loteHacer(int num, LoteE &e, Ctx &c, uint8_t *mem, uint64_t cyc, uint64_t tope)
    {
        switch (num)
        {
        case 1: return hacer<1>(e, c, mem, cyc, tope);
        case 2: return hacer<2>(e, c, mem, cyc, tope);
        case 3: return hacer<3>(e, c, mem, cyc, tope);
        case 4: return hacer<4>(e, c, mem, cyc, tope);
        default: return 0;
        }
    }
}
