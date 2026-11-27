// SFN: bufer de salida de audio del SPU2 (productor: hilo del IOP; consumidor: hilo de audio del host).
#include "spu2_audio_internal.h"
#include "ps2x/iop/spu2_audio.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <vector>

namespace ps2x::iop
{
    namespace
    {
        // SFN: cola corta con control de ritmo. El IOP va pegado al reloj real pero a tirones (lotes del EE), asi
        // que la salida se lee un poco mas rapido o mas lento (como mucho un 1,5 %, inaudible) para mantener la cola
        // en ~80 ms. Antes la cola crecia hasta 400 ms (retardo visible) y se recortaba de golpe (saltos).
        constexpr size_t kCapacity = 48000u;              // 1 s de margen
        // 7-11: de 80 a 100 ms. Con 80 ms la cola se vaciaba cada 10-30 s jugando (atascos del hilo del juego de
        // mas de 80 ms) y cada vacio sonaba como un golpe seco ("de madera", segun el usuario).
        constexpr size_t kTarget = 48000u * 10u / 100u;   // 100 ms objetivo
        constexpr size_t kPrime = 48000u * 8u / 100u;     // 80 ms antes de sonar (y tras quedarse vacio)
        constexpr size_t kMaxLatency = 48000u / 4u;       // 250 ms: por encima se recorta al objetivo

        std::mutex g_mutex;
        std::vector<int16_t> g_ring(kCapacity * 2u);
        size_t g_read = 0, g_count = 0;
        double g_frac = 0.0;   // posicion fraccionaria entre g_read y la muestra siguiente
        double g_ratio = 1.0;  // ritmo de lectura suavizado
        bool g_primed = false;
        uint64_t g_underruns = 0, g_dropped = 0;
        std::chrono::steady_clock::time_point g_lastPush{};
        uint32_t g_maxGapMs = 0;
    }

    void spu2PushFrames(const int16_t *lr, size_t frames) noexcept
    {
        // Diagnostico: con sfn_wav.txt se guarda la mezcla final en sfn_salida.raw (48 kHz estereo 16 bits).
        static FILE *raw = [] { FILE *t = std::fopen("sfn_wav.txt", "r"); if (!t) return (FILE *)nullptr; std::fclose(t); return std::fopen("sfn_salida.raw", "wb"); }();
        if (raw) { std::fwrite(lr, 4, frames, raw); std::fflush(raw); }
        std::lock_guard<std::mutex> lock(g_mutex);
        {
            // Diagnostico: mayor hueco entre entregas del IOP (un atasco mas largo que la cola es un vacio audible).
            const auto now = std::chrono::steady_clock::now();
            if (g_lastPush.time_since_epoch().count() != 0)
            {
                const uint32_t ms = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastPush).count());
                if (ms > g_maxGapMs)
                    g_maxGapMs = ms;
                // 8-11: estadistica propia cada 5 s (no depende de que haya dispositivo de audio): huecos > 50 y
                // > 100 ms entre entregas del IOP (con la cola de 100 ms, los segundos se oyen como cortes).
                static uint32_t s_max = 0, s_50 = 0, s_100 = 0;
                static auto s_t = now;
                s_max = std::max(s_max, ms);
                if (ms > 50u) ++s_50;
                if (ms > 100u) ++s_100;
                if (now - s_t >= std::chrono::seconds(5))
                {
                    std::fprintf(stderr, "[sfn:audiohueco] max=%u ms >50ms=%u >100ms=%u\n", s_max, s_50, s_100);
                    s_t = now;
                    s_max = s_50 = s_100 = 0;
                }
            }
            g_lastPush = now;
        }
        for (size_t i = 0; i < frames; ++i)
        {
            if (g_count == kCapacity)
            {
                g_read = (g_read + 1u) % kCapacity;
                --g_count;
                ++g_dropped;
            }
            const size_t w = (g_read + g_count) % kCapacity;
            g_ring[w * 2u] = lr[i * 2u];
            g_ring[w * 2u + 1u] = lr[i * 2u + 1u];
            ++g_count;
        }
        if (g_count > kMaxLatency)
        {
            const size_t drop = g_count - kTarget;
            g_read = (g_read + drop) % kCapacity;
            g_count -= drop;
            g_dropped += drop;
        }
    }

    void spu2PullAudio(int16_t *out, size_t frames) noexcept
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_primed && g_count >= kPrime)
            g_primed = true;
        size_t n = 0;
        if (g_primed)
        {
            // Ritmo segun lo lejos que este la cola del objetivo (proporcional, suavizado y acotado).
            const double err = (static_cast<double>(g_count) - static_cast<double>(kTarget)) / static_cast<double>(kTarget);
            const double want = 1.0 + std::clamp(err * 0.02, -0.015, 0.015);
            g_ratio += (want - g_ratio) * 0.1;
            for (; n < frames && g_count >= 2u; ++n)
            {
                const size_t r1 = (g_read + 1u) % kCapacity;
                const double f = g_frac;
                out[n * 2u] = static_cast<int16_t>(g_ring[g_read * 2u] + (g_ring[r1 * 2u] - g_ring[g_read * 2u]) * f);
                out[n * 2u + 1u] = static_cast<int16_t>(g_ring[g_read * 2u + 1u] + (g_ring[r1 * 2u + 1u] - g_ring[g_read * 2u + 1u]) * f);
                g_frac += g_ratio;
                while (g_frac >= 1.0 && g_count >= 2u)
                {
                    g_frac -= 1.0;
                    g_read = (g_read + 1u) % kCapacity;
                    --g_count;
                }
            }
            if (n < frames)
            {
                g_primed = false;
                ++g_underruns;
            }
        }
        // Lo que falte: la ultima muestra se apaga poco a poco (evita el chasquido de cortar en seco a cero).
        int32_t lastL = n ? out[(n - 1u) * 2u] : 0, lastR = n ? out[(n - 1u) * 2u + 1u] : 0;
        for (size_t i = n; i < frames; ++i)
        {
            lastL = lastL * 15 / 16;
            lastR = lastR * 15 / 16;
            out[i * 2u] = static_cast<int16_t>(lastL);
            out[i * 2u + 1u] = static_cast<int16_t>(lastR);
        }
        static uint64_t calls = 0;
        if ((++calls % 500u) == 0u)
        {
            std::fprintf(stderr, "[sfn:audio] cola=%zu ms ritmo=%.4f vacios=%llu descartadas=%llu huecoMax=%u ms\n", g_count * 1000u / 48000u, g_ratio,
                         (unsigned long long)g_underruns, (unsigned long long)g_dropped, g_maxGapMs);
            g_maxGapMs = 0;
        }
    }

    size_t spu2QueuedFrames() noexcept
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_count;
    }
}
