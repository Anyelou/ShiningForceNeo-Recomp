// SFN (20-12): geometria nativa. Los bucles de vertices del juego, hechos en C++ de cuatro en cuatro vertices en vez de par a par.
//
// Son cuatro (ver tools/vu1_lotes_patrones.inl): 1 = vertice con color, 2 = iluminado, 3 = personaje con dos huesos por vertice,
// 4 = con un hueso. vu1gen2.inl los reconoce por su contenido y llama a lote<N>() en el nodo en el que empieza cada vuelta.
// La funcion hace vueltas completas. Si hace todas (fin), deja TODOS los registros como los dejaria el codigo traducido al salir del
// bucle; si no, los que la vuelta siguiente lee de la anterior, y sigue el codigo traducido. Devuelve las vueltas hechas (0 = ninguna).
// Ante un dato raro (infinitos, huesos fuera de sitio) se para antes de ese grupo de cuatro.
// STATUS no se lleva (ningun programa del juego lo lee: no hay FSAND/FSEQ/FSOR en las 76 imagenes).
// Encendido; se apaga con sfn_vu1lotes_off.txt. El banco (tools/vu1banco.cpp) y sfn_vu1cmp2.txt comparan bit a bit.
#pragma once

#include "ps2_vu1_rec2.h"

#include <bit>

namespace vu1rec
{
    extern bool g_vuLotes;

    // Registros que usa un lote. Se copian a mano para que la direccion de R no salga de la funcion traducida (si no, el
    // compilador dejaria de tener sus registros en los del procesador).
    struct LoteE
    {
        __m128 m[4];        // matriz de la posicion (vf1-4)
        __m128 n[4], l[4];  // 2-4: matriz de la normal (vf5-8) y luces (vf9-12). 1: n[0] = vf6, n[1] = vf7
        __m128 v15, v14, acc;
        __m128 v16, v17, v18, v20, v21, v22;
        __m128 ka, kb;      // niebla y textura: vf24, vf25 (1, 2) o vf28, vf29 (3, 4)
        __m128 esc, desp;   // vf26, vf27 (1, 2)
        __m128 p1, p2;      // vertices anteriores en pantalla: vf28, vf29
        int32_t vi2, vi4, vi5, vi6, vi8;
        uint64_t adc;       // bit j: la vuelta j marco el vertice (camino largo del bucle)
        // Solo si se han hecho todas las vueltas (fin): el resto de registros que escribe la ultima.
        bool fin;
        __m128 v13, v19, v24, v25, v30, v31;
        float q, niebla;
        int32_t vi1, vi11, vi12, vi13, vi14;
        uint32_t mac, fq[2]; // banderas MAC (fq: las dos que quedan por llegar en el lote 2)
    };
    uint32_t loteHacer(int num, LoteE &e, Ctx &c, uint8_t *mem, uint64_t cyc, uint64_t tope);

    template <int N>
    VU1REC_INLINE uint32_t lote(Regs2 &R, Ctx &c, uint8_t *mem, uint64_t cyc, uint64_t tope, uint64_t &adc, bool &fin, uint32_t *fq)
    {
        LoteE e;
        for (int i = 0; i < 4; ++i)
            e.m[i] = R.v[1 + i];
        if constexpr (N == 1)
        {
            e.n[0] = R.v[6];
            e.n[1] = R.v[7];
        }
        else
            for (int i = 0; i < 4; ++i)
            {
                e.n[i] = R.v[5 + i];
                e.l[i] = R.v[9 + i];
            }
        e.v16 = R.v[16]; e.v17 = R.v[17]; e.v18 = R.v[18];
        e.v20 = R.v[20]; e.v21 = R.v[21]; e.v22 = R.v[22];
        e.p1 = R.v[28]; e.p2 = R.v[29];
        e.v30 = R.v[30]; e.v31 = R.v[31];
        e.acc = R.acc;
        if constexpr (N <= 2)
        {
            e.ka = R.v[24]; e.kb = R.v[25];
            e.esc = R.v[26]; e.desp = R.v[27];
        }
        else
        {
            e.ka = R.v[28]; e.kb = R.v[29];
        }
        e.vi2 = R.vi[2]; e.vi4 = R.vi[4]; e.vi5 = R.vi[5]; e.vi6 = R.vi[6]; e.vi8 = R.vi[8];
        const uint32_t n = loteHacer(N, e, c, mem, cyc, tope);
        if (n == 0u)
            return 0u;
        R.v[16] = e.v16;
        R.v[20] = e.v20; R.v[21] = e.v21; R.v[22] = e.v22;
        R.v[28] = e.p1; R.v[29] = e.p2;
        if constexpr (N <= 2)
            R.v[15] = e.v15;
        if constexpr (N == 1)
            R.v[14] = e.v14;
        if constexpr (N == 2)
            R.acc = e.acc;
        R.vi[2] = e.vi2; R.vi[4] = e.vi4; R.vi[5] = e.vi5; R.vi[6] = e.vi6; R.vi[8] = e.vi8;
        adc = e.adc;
        fin = e.fin;
        if (e.fin)
        {
            R.v[13] = e.v13; R.v[30] = e.v30; R.v[31] = e.v31;
            R.acc = e.acc;
            R.q = e.q;
            R.mac = e.mac & 0xFFFFu;
            R.status = (R.status & 0xFF0u) | (e.mac >> 16);
            R.vi[1] = e.vi1; R.vi[7] = 34; R.vi[13] = e.vi13; R.vi[14] = e.vi14;
            if constexpr (N == 1)
                R.v[5] = _mm_blend_ps(R.v[5], _mm_set1_ps(e.niebla), 8);
            else
                R.v[14] = e.v14;
            if constexpr (N == 2)
            {
                fq[0] = e.fq[0];
                fq[1] = e.fq[1];
            }
            if constexpr (N >= 3)
            {
                R.v[15] = e.v15; R.v[24] = e.v24; R.v[25] = e.v25; R.v[26] = e.esc; R.v[27] = e.desp;
                R.vi[11] = e.vi11;
                R.i = -1.0f;
            }
            else
                R.i = 255.0f;
            if constexpr (N == 3)
            {
                R.v[19] = e.v19;
                R.vi[12] = e.vi12;
            }
        }
        return n;
    }
}
