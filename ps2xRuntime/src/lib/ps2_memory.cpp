#include <chrono>
#include "sfn_diag.h" // SFN: kSfnDiag (trazas solo en la version de desarrollo)
#include "runtime/ps2_memory.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <vector>
#include <cfenv>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <immintrin.h>
namespace vu1rec { extern bool g_vuDaz; } // ps2_vu1_rec.cpp
bool sfnPuedeBombearIop(); // ps2_runtime.cpp
void sfnBombearIop();      // ps2_runtime.cpp
void sfnAcreditarEsperaEe(uint64_t nanos); // ps2_runtime.cpp
void sfnIopOlvidarRetraso();               // ps2_runtime.cpp
void sfnPerfilRegistrarHilo(const char *nombre); // sfn_profiler.cpp

namespace
{
    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

uint32_t g_sfnTmrRd[4];
uint32_t g_sfnTmrWr[4];
uint32_t g_sfnTmrIrq[4];

struct SfnTagLog { uint32_t at, id, qwc, raw, bufPos; };
std::vector<SfnTagLog> g_sfnVif1Tags;

// SFN: hilo del VU1 (lo que PCSX2 llama MTVU). En la PS2 el VU1 trabaja en paralelo con el EE; aqui el VIF1 y
// el VU1 se ejecutaban dentro del hilo del juego (~65% de su tiempo). Con el hilo, el juego solo deja en una
// cola, en orden, los datos que van al VIF1 y todos los paquetes GIF que salen del hilo del juego (PATH3 y
// escrituras A+D), asi el orden de dibujo es el mismo. El hilo del juego espera a que la cola se vacie
// (sfnVuWaitIdle) antes de leer o escribir estado del VIF1, del GIF, de la memoria del VU1 o del GS.
// Desactivar: sfn_mtvu_off.txt en la carpeta de trabajo.
thread_local bool t_sfnVuWorker = false;
thread_local const std::vector<SfnTagLog> *t_sfnVif1TagsJob = nullptr;
// El intÃ©rprete del VIF1 consulta las etiquetas de la cadena que esta procesando: en el hilo del VU1 son las
// copiadas con el trabajo (las globales ya pueden ser de una cadena posterior).
const std::vector<SfnTagLog> &sfnVif1TagsActuales() { return t_sfnVif1TagsJob ? *t_sfnVif1TagsJob : g_sfnVif1Tags; }

bool sfnMtvuOn()
{
    static const bool on = []
    {
        FILE *f = std::fopen("sfn_mtvu_off.txt", "r");
        if (f)
            std::fclose(f);
        return f == nullptr;
    }();
    return on;
}

extern std::atomic<uint32_t> g_sfnLecturaMando; // lecturas del mando del juego (una por fotograma de la partida)

// SFN (22-11): 60 fps DIBUJADOS con la logica a 30 (sfn_60_dibujado.txt). La logica del juego va por fotograma fijo
// (notas_gs §20), asi que no se toca: por cada lista de fotograma N se dibuja antes una lista intermedia, copia de N
// con las matrices de cada dibujo a medio camino entre N-1 y N. Cada dibujo sube su matriz objeto->pantalla a la
// direccion 0x1FC del VU1 (UNPACK V4-32 de 4 QW) y, los personajes, sus huesos a 0x180-0x1EF; se empareja con el
// dibujo de N-1 que usa la misma malla (direccion de la etiqueta REF; las mallas hechas en el momento, por tamano) y
// tiene la matriz mas parecida. Sin pareja o con un salto grande (corte de camara) el dibujo se queda como en N.
// Como cada lista empieza copiando a pantalla lo ultimo dibujado, el orden visible es N-1, intermedio, N.
#include <cmath>
#include <unordered_map>
#include "sfn_options.h"
namespace sfn60
{
    struct Subida { uint32_t off; uint16_t dst; uint16_t nq; };
    struct Dibujo { uint64_t clave = 0; uint32_t mat = 0; std::vector<Subida> huesos; bool usado = false; };
    struct Fotograma { std::vector<uint8_t> datos; std::vector<Dibujo> dibujos; bool valido = false; uint64_t num = 0; };

    inline uint32_t rd32(const std::vector<uint8_t> &v, size_t p) { uint32_t x; std::memcpy(&x, v.data() + p, 4); return x; }
    inline const float *flt(const std::vector<uint8_t> &v, uint32_t off) { return reinterpret_cast<const float *>(v.data() + off); }
    // Contenido de la bandera (pruebas): "alfa huesos extra reparto" (por defecto "0.5 1 1 1"); alfa 1 = copia exacta de N,
    // extra 0 = no dibuja la intermedia, reparto 0 = sin esperar a media cadencia. Sin bandera manda la opcion fotogramas=60r.
    // 22-11 (via B): "... via medir": via 0 = mezclar los vertices que saca el VU1 (por defecto), 1 = matrices (la primera
    // prueba, el VU1 trabaja el doble); juntar 0 = un envio por paquete; medir 1 = compara el intermedio de N-2 y N con N-1 real ([sfn:60m]).
    // alfa <= 0 = automatico (lo que tarda en llegar la siguiente imagen).
    struct Ajustes { int on = 0; float alfa = -1.f; int huesos = 1; int extra = 1; int sinReparto = 0; int via = 0; int medir = 0; int juntar = 1; };
    inline const Ajustes &ajustes()
    {
        static const Ajustes a = [] { Ajustes r; FILE *f = std::fopen("sfn_60_dibujado.txt", "r"); if (!f) return r; r.on = 1;
            float x = -1.f; int h = 1, e = 1, rp = 1, v = 0, m = 0, j = 1; const int k = std::fscanf(f, "%f %d %d %d %d %d %d", &x, &h, &e, &rp, &v, &m, &j); if (k >= 1) r.alfa = x; if (k >= 2) r.huesos = h; if (k >= 3) r.extra = e; if (k >= 4) r.sinReparto = rp ? 0 : 1; if (k >= 5) r.via = v; if (k >= 6) r.medir = m; if (k >= 7) r.juntar = j; std::fclose(f); return r; }();
        return a;
    }
    inline int modo() { return ajustes().on || sfnOpciones().fotogramas == 2; }

    // Parte la lista aplanada en dibujos. tags = etiquetas DMA con su posicion en el bufer (bufPos).
    inline void partir(Fotograma &f, const std::vector<SfnTagLog> &tags)
    {
        f.dibujos.clear();
        f.valido = false;
        const std::vector<uint8_t> &b = f.datos;
        const size_t n = b.size();
        if (tags.empty() || n < 16u)
            return;
        // zona de datos del propio fotograma: donde estan las etiquetas CNT (alli van las matrices)
        uint32_t zIni = 0xFFFFFFFFu, zFin = 0u;
        for (const SfnTagLog &t : tags)
            if (t.id == 1u) { zIni = std::min(zIni, t.at & 0x1FFFFFFu); zFin = std::max(zFin, t.at & 0x1FFFFFFu); }
        if (zIni > zFin) return;
        zIni = zIni > 0x10000u ? zIni - 0x10000u : 0u;
        zFin += 0x100000u;
        size_t ti = 0;
        int cl = 1, wl = 1;
        Dibujo *d = nullptr;
        bool conClave = true;
        size_t p = 0;
        while (p + 4u <= n)
        {
            const size_t pc = p;
            const uint32_t c = rd32(b, p);
            p += 4u;
            const uint32_t op = (c >> 24) & 0x7Fu, num = (c >> 16) & 0xFFu, imm = c & 0xFFFFu;
            switch (op)
            {
            case 0x01: cl = static_cast<int>(imm & 0xFFu); wl = static_cast<int>((imm >> 8) & 0xFFu); break;
            case 0x20: p += 4u; break;
            case 0x30: case 0x31: p += 16u; break;
            case 0x4A: p += static_cast<size_t>(num ? num : 256u) * 8u; break;
            case 0x50: case 0x51: p += static_cast<size_t>(imm ? imm : 65536u) * 16u; break;
            default:
                if (op >= 0x60u)
                {
                    const uint32_t vn = (op >> 2) & 3u, vl = op & 3u, nn = num ? num : 256u;
                    const uint32_t bpv = (vn == 3u && vl == 3u) ? 2u : ((32u >> vl) * (vn + 1u)) / 8u;
                    uint32_t src = nn;
                    if (cl < wl && wl > 0) { uint32_t blo = nn / wl, re = nn % wl; if (re > static_cast<uint32_t>(cl)) re = cl; src = blo * cl + re; }
                    const size_t bytes = (static_cast<size_t>(src) * bpv + 3u) & ~static_cast<size_t>(3u);
                    const uint32_t dst = imm & 0x3FFu;
                    const bool tops = (imm & 0x8000u) != 0u, v4_32 = vn == 3u && vl == 0u && cl >= wl && (op & 0x10u) == 0u;
                    if (p + bytes > n) { p = n; break; }
                    if (!tops && v4_32 && dst == 0x1FCu && nn == 4u)
                    {
                        f.dibujos.emplace_back();
                        d = &f.dibujos.back();
                        d->mat = static_cast<uint32_t>(p);
                        conClave = false;
                    }
                    else
                    {
                        if (d && !tops && v4_32 && dst >= 0x180u && dst + nn <= 0x1F0u)
                            d->huesos.push_back({static_cast<uint32_t>(p), static_cast<uint16_t>(dst), static_cast<uint16_t>(nn)});
                        if (d && !conClave)
                        {
                            while (ti + 1u < tags.size() && tags[ti + 1u].bufPos <= pc) ++ti;
                            const SfnTagLog &t = tags[ti];
                            if ((t.id == 0u || t.id == 3u || t.id == 4u) && t.qwc >= 8u && t.bufPos <= pc)
                            {
                                const uint32_t a = t.raw & 0x1FFFFFFu;
                                d->clave = (a >= zIni && a <= zFin) ? (0x100000000ull | t.qwc) : a;
                                conClave = true;
                            }
                        }
                    }
                    p += bytes;
                }
                break;
            }
        }
        f.valido = !f.dibujos.empty();
    }

    // Copia de N con las matrices a medio camino. Devuelve cuantos dibujos se interpolaron.
    inline uint32_t intermedio(Fotograma &ant, Fotograma &act, std::vector<uint8_t> &sal, float alfa)
    {
        sal = act.datos;
        if (!ant.valido || !act.valido)
            return 0u;
        std::unordered_multimap<uint64_t, uint32_t> porClave;
        for (uint32_t i = 0; i < ant.dibujos.size(); ++i) { ant.dibujos[i].usado = false; if (ant.dibujos[i].clave) porClave.emplace(ant.dibujos[i].clave, i); }
        auto mezclar = [&](uint32_t offA, uint32_t offN, uint32_t nf, float tope) -> bool
        {
            const float *a = flt(ant.datos, offA), *b = flt(act.datos, offN);
            float dif = 0.f, mag = 0.f;
            for (uint32_t k = 0; k < nf; ++k)
            {
                if (!std::isfinite(a[k]) || !std::isfinite(b[k])) return false;
                dif += std::fabs(a[k] - b[k]); mag += std::fabs(b[k]);
            }
            if (dif > tope * mag) return false; // salto grande: corte de camara u otro objeto
            float *o = reinterpret_cast<float *>(sal.data() + offN);
            for (uint32_t k = 0; k < nf; ++k) o[k] = b[k] + (a[k] - b[k]) * (1.f - alfa);
            return true;
        };
        uint32_t hechos = 0;
        for (Dibujo &d : act.dibujos)
        {
            if (!d.clave) continue;
            auto r = porClave.equal_range(d.clave);
            Dibujo *mejor = nullptr; float md = 1e30f;
            for (auto it = r.first; it != r.second; ++it)
            {
                Dibujo &e = ant.dibujos[it->second];
                if (e.usado) continue;
                const float *x = flt(ant.datos, e.mat), *y = flt(act.datos, d.mat);
                float s = 0.f; for (int k = 0; k < 16; ++k) s += std::fabs(x[k] - y[k]);
                if (s < md) { md = s; mejor = &e; }
            }
            if (!mejor) continue;
            mejor->usado = true;
            if (!mezclar(mejor->mat, d.mat, 16u, 0.3f)) continue;
            ++hechos;
            if (ajustes().huesos && mejor->huesos.size() == d.huesos.size())
                for (size_t h = 0; h < d.huesos.size(); ++h)
                    if (mejor->huesos[h].dst == d.huesos[h].dst && mejor->huesos[h].nq == d.huesos[h].nq)
                        mezclar(mejor->huesos[h].off, d.huesos[h].off, d.huesos[h].nq * 4u, 0.5f);
        }
        return hechos;
    }

    // ---- Via B (22-11): mezclar los vertices que ya calculo el VU1 ----
    // Mientras el hilo del VU1 procesa la lista N, los paquetes GIF que irian al GS se guardan (t_captura). Al acabar se
    // manda primero una copia con la geometria a medio camino entre N-1 y N y despues los de N tal cual: el VU1 trabaja
    // una sola vez; lo que se dobla es el dibujo del GS. Cada bloque GIF (etiqueta + datos, modo PACKED) con XYZ se
    // empareja con el de N-1 que tiene la misma etiqueta y registros, las mismas coordenadas de textura en todos sus
    // vertices y la posicion mas cercana. Sin pareja, o con un salto grande, el bloque se queda como en N.
    struct PaqGif { uint32_t off, len; uint8_t path; bool drain, hl, limpio = false; };
    struct Bloque { uint64_t lo, regs; uint32_t off, nloop, nreg, ordinal; bool usado; };
    struct Captura
    {
        std::vector<uint8_t> datos;
        std::vector<PaqGif> paq;
        std::vector<Bloque> bloques;
        std::unordered_map<uint64_t, std::vector<uint32_t>> porSig;
        uint64_t num = 0, vertices = 0;
        void limpiar() { datos.clear(); paq.clear(); bloques.clear(); porSig.clear(); vertices = 0; }
    };
    thread_local Captura *t_captura = nullptr; // hilo del VU1: guardar en vez de mandar al GS
    thread_local bool t_repro = false;          // hilo del VU1: mandando lo guardado
    inline void guardar(uint8_t path, const uint8_t *d, uint32_t n, bool drain, bool hl)
    {
        Captura &c = *t_captura;
        const uint32_t off = static_cast<uint32_t>(c.datos.size());
        c.datos.insert(c.datos.end(), d, d + n);
        c.paq.push_back({off, n, path, drain, hl});
    }
    // Paquete que pone FRAME_1/FRAME_2 con fbp 0x68 (la copia final a pantalla) por A+D en modo PACKED.
    inline bool tieneCopiaFinal(const uint8_t *d, uint32_t n)
    {
        uint32_t o = 0;
        while (o + 16u <= n)
        {
            uint64_t lo, hi;
            std::memcpy(&lo, d + o, 8);
            std::memcpy(&hi, d + o + 8, 8);
            o += 16u;
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
            const uint32_t nreg = ((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
            if (flg != 0u) { o += (flg == 1u ? (nloop * nreg + 1u) / 2u : nloop) * 16u; continue; }
            for (uint32_t i = 0; i < nloop * nreg && o + 16u <= n; ++i, o += 16u)
                if (((hi >> ((i % nreg) * 4u)) & 0xFu) == 0xEu)
                {
                    uint64_t v, a;
                    std::memcpy(&v, d + o, 8);
                    std::memcpy(&a, d + o + 8, 8);
                    if (((a & 0xFFu) == 0x4Cu || (a & 0xFFu) == 0x4Du) && (v & 0x1FFu) == 0x68u)
                        return true;
                }
        }
        return false;
    }
    inline uint64_t clave(uint64_t lo, uint64_t regs) { return ((lo & ~(1ull << 15)) * 0x9E3779B97F4A7C15ull) ^ regs; }
    inline bool esXyz(uint32_t r) { return r == 4u || r == 5u || r == 0xCu || r == 0xDu; }
    inline uint32_t regDe(uint64_t regs, uint32_t r) { return static_cast<uint32_t>((regs >> (r * 4u)) & 0xFu); }
    inline uint32_t w32(const uint8_t *q, int i) { uint32_t x; std::memcpy(&x, q + i * 4, 4); return x; }
    inline float f32(const uint8_t *q, int i) { float x; std::memcpy(&x, q + i * 4, 4); return x; }
    inline void pon32(uint8_t *q, int i, uint32_t x) { std::memcpy(q + i * 4, &x, 4); }
    inline void ponF(uint8_t *q, int i, float x) { std::memcpy(q + i * 4, &x, 4); }

    inline void indexar(Captura &c)
    {
        c.bloques.clear();
        c.porSig.clear();
        c.vertices = 0;
        uint32_t resto[4] = {0, 0, 0, 0}; // QW de un bloque que sigue en el siguiente paquete del mismo camino
        for (PaqGif &p : c.paq)
        {
            const uint32_t pa = p.path & 3u, fin = p.off + p.len;
            uint32_t o = p.off;
            bool limpio = resto[pa] == 0u;
            if (resto[pa]) { const uint32_t s = std::min(resto[pa], (fin - o) / 16u); o += s * 16u; resto[pa] -= s; }
            while (o + 16u <= fin)
            {
                uint64_t lo, hi;
                std::memcpy(&lo, c.datos.data() + o, 8);
                std::memcpy(&hi, c.datos.data() + o + 8, 8);
                o += 16u;
                const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
                const uint32_t nreg = ((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
                const uint32_t qw = flg == 0u ? nloop * nreg : (flg == 1u ? (nloop * nreg + 1u) / 2u : nloop);
                const uint32_t hay = (fin - o) / 16u;
                if (qw > hay) { resto[pa] = qw - hay; limpio = false; break; }
                if (flg >= 2u) limpio = false;
                if (flg == 0u && nloop)
                {
                    const uint64_t regs = nreg == 16u ? hi : (hi & ((1ull << (nreg * 4u)) - 1ull));
                    bool xyz = false;
                    for (uint32_t r = 0; r < nreg; ++r) xyz |= esXyz(regDe(regs, r));
                    if (xyz)
                    {
                        std::vector<uint32_t> &v = c.porSig[clave(lo, regs)];
                        c.bloques.push_back({lo, regs, o, nloop, nreg, static_cast<uint32_t>(v.size()), false});
                        v.push_back(static_cast<uint32_t>(c.bloques.size() - 1u));
                        c.vertices += nloop;
                    }
                }
                o += qw * 16u;
            }
            p.limpio = limpio && o == fin && (p.path == 1u || p.path == 2u) && p.drain && !p.hl;
        }
    }

    // Misma coordenada de textura (ST: s/q y t/q; UV: exacta).
    inline bool texIgual(const uint8_t *a, const uint8_t *b, uint32_t reg)
    {
        if (reg == 3u) return (w32(a, 0) & 0x3FFFu) == (w32(b, 0) & 0x3FFFu) && (w32(a, 1) & 0x3FFFu) == (w32(b, 1) & 0x3FFFu);
        if (reg != 2u) return true;
        const float sa = f32(a, 0), ta = f32(a, 1), qa = f32(a, 2), sb = f32(b, 0), tb = f32(b, 1), qb = f32(b, 2);
        if (!std::isfinite(sa) || !std::isfinite(ta) || !std::isfinite(qa) || !std::isfinite(sb) || !std::isfinite(tb) || !std::isfinite(qb)) return false;
        if (qa == 0.f || qb == 0.f) return sa == sb && ta == tb;
        const float ua = sa / qa, ub = sb / qb, va = ta / qa, vb = tb / qb;
        return std::fabs(ua - ub) <= 2e-3f * (1.f + std::fabs(ub)) && std::fabs(va - vb) <= 2e-3f * (1.f + std::fabs(vb));
    }
    inline float distXy(const uint8_t *a, const uint8_t *b)
    {
        const int dx = static_cast<int>(w32(a, 0) & 0xFFFFu) - static_cast<int>(w32(b, 0) & 0xFFFFu);
        const int dy = static_cast<int>(w32(a, 1) & 0xFFFFu) - static_cast<int>(w32(b, 1) & 0xFFFFu);
        return (std::abs(dx) + std::abs(dy)) / 16.f;
    }
    // SFN 22-11 (segunda pasada del emparejado): movimiento de camara esperado (12.4) que se descuenta al medir la
    // distancia; asi, entre baldosas iguales, gana la que se ha movido como la camara y no la mas cercana.
    thread_local int32_t t_ofx = 0, t_ofy = 0;
    // Distancia media en pixeles en unos pocos vertices; 1e30 si las coordenadas de textura no coinciden.
    inline float coste(const uint8_t *A, const uint8_t *B, const Bloque &b)
    {
        const uint32_t ls[3] = {0u, b.nloop / 2u, b.nloop - 1u};
        float s = 0.f; uint32_t n = 0;
        for (uint32_t l : ls)
            for (uint32_t r = 0; r < b.nreg; ++r)
            {
                const uint32_t reg = regDe(b.regs, r), q = (l * b.nreg + r) * 16u;
                if (esXyz(reg))
                {
                    const int dx = static_cast<int>(w32(A + q, 0) & 0xFFFFu) + t_ofx - static_cast<int>(w32(B + q, 0) & 0xFFFFu);
                    const int dy = static_cast<int>(w32(A + q, 1) & 0xFFFFu) + t_ofy - static_cast<int>(w32(B + q, 1) & 0xFFFFu);
                    s += (std::abs(dx) + std::abs(dy)) / 16.f;
                    ++n;
                }
                else if (!texIgual(A + q, B + q, reg)) return 1e30f;
            }
        return n ? s / n : 1e30f;
    }
    inline int32_t li(int32_t a, int32_t b, float t) { return a + static_cast<int32_t>(std::lround((b - a) * t)); }
    // Escribe en O el bloque a medio camino (t = 0: A, t = 1: B). Falso si algun vertice salta mas de topePx o cambia
    // de coordenada de textura (otro trozo de malla).
    inline bool mezclarBloque(const uint8_t *A, const uint8_t *B, uint8_t *O, const Bloque &b, float t, float topePx)
    {
        const uint32_t nq = b.nloop * b.nreg;
        for (uint32_t i = 0; i < nq; ++i)
        {
            const uint32_t reg = regDe(b.regs, i % b.nreg), q = i * 16u;
            if (esXyz(reg)) { if (distXy(A + q, B + q) > topePx) return false; }
            else if (!texIgual(A + q, B + q, reg)) return false;
        }
        for (uint32_t i = 0; i < nq; ++i)
        {
            const uint32_t reg = regDe(b.regs, i % b.nreg), q = i * 16u;
            const uint8_t *a = A + q, *c = B + q;
            uint8_t *o = O + q;
            switch (reg)
            {
            case 5u: case 0xDu: // XYZ2/XYZ3: X, Y (12.4), Z de 32 bits
            case 4u: case 0xCu: // XYZF2/XYZF3: Z de 24 bits y niebla
                for (int w = 0; w < 2; ++w)
                    pon32(o, w, (w32(c, w) & ~0xFFFFu) | (static_cast<uint32_t>(li(static_cast<int32_t>(w32(a, w) & 0xFFFFu), static_cast<int32_t>(w32(c, w) & 0xFFFFu), t)) & 0xFFFFu));
                if (reg == 5u || reg == 0xDu)
                {
                    const int64_t za = w32(a, 2), zc = w32(c, 2);
                    pon32(o, 2, static_cast<uint32_t>(za + std::llround(static_cast<double>(zc - za) * t)));
                }
                else
                {
                    const int32_t za = static_cast<int32_t>((w32(a, 2) >> 4) & 0xFFFFFFu), zc = static_cast<int32_t>((w32(c, 2) >> 4) & 0xFFFFFFu);
                    pon32(o, 2, (w32(c, 2) & ~(0xFFFFFFu << 4)) | ((static_cast<uint32_t>(li(za, zc, t)) & 0xFFFFFFu) << 4));
                    const int32_t fa = static_cast<int32_t>((w32(a, 3) >> 4) & 0xFFu), fc = static_cast<int32_t>((w32(c, 3) >> 4) & 0xFFu);
                    pon32(o, 3, (w32(c, 3) & ~(0xFFu << 4)) | ((static_cast<uint32_t>(li(fa, fc, t)) & 0xFFu) << 4));
                }
                break;
            case 2u: // ST + Q: s/q no cambia al mezclar S y Q por separado
                for (int w = 0; w < 3; ++w)
                    ponF(o, w, f32(a, w) + (f32(c, w) - f32(a, w)) * t);
                break;
            case 1u: // RGBAQ
                for (int w = 0; w < 4; ++w)
                    pon32(o, w, (w32(c, w) & ~0xFFu) | (static_cast<uint32_t>(li(static_cast<int32_t>(w32(a, w) & 0xFFu), static_cast<int32_t>(w32(c, w) & 0xFFu), t)) & 0xFFu));
                break;
            case 0xAu: // FOG
                {
                    const int32_t fa = static_cast<int32_t>((w32(a, 3) >> 4) & 0xFFu), fc = static_cast<int32_t>((w32(c, 3) >> 4) & 0xFFu);
                    pon32(o, 3, (w32(c, 3) & ~(0xFFu << 4)) | ((static_cast<uint32_t>(li(fa, fc, t)) & 0xFFu) << 4));
                }
                break;
            default: break; // UV y el resto, como en N
            }
        }
        return true;
    }
    // Bloque de ant que mejor casa con act.bloques[i] (por orden entre los de la misma etiqueta, +-kVent); -1 si ninguno.
    inline int32_t buscar(Captura &ant, const uint8_t *datosAct, const Bloque &b, float *costeSal = nullptr, float *segundoSal = nullptr)
    {
        constexpr uint32_t kVent = 32u;
        auto it = ant.porSig.find(clave(b.lo, b.regs));
        if (it == ant.porSig.end()) return -1;
        const std::vector<uint32_t> &v = it->second;
        const uint32_t ini = b.ordinal > kVent ? b.ordinal - kVent : 0u, fin = std::min<uint32_t>(static_cast<uint32_t>(v.size()), b.ordinal + kVent + 1u);
        int32_t mejor = -1; float mc = 1e30f, m2 = 1e30f;
        for (uint32_t j = ini; j < fin; ++j)
        {
            const Bloque &a = ant.bloques[v[j]];
            if (a.usado || ((a.lo ^ b.lo) & ~(1ull << 15)) || a.regs != b.regs) continue;
            const float c = coste(ant.datos.data() + a.off, datosAct + b.off, b);
            if (c < mc) { m2 = mc; mc = c; mejor = static_cast<int32_t>(v[j]); }
            else if (c < m2) m2 = c;
        }
        if (costeSal) *costeSal = mc;
        if (segundoSal) *segundoSal = m2;
        return mc < 96.f ? mejor : -1;
    }
    // SFN 22-11 (intermedias con defectos en la ciudad): desplazamiento medio en pantalla (12.4) de un bloque de A a B.
    inline void despBloque(const uint8_t *A, const uint8_t *B, const Bloque &b, float &dx, float &dy)
    {
        const uint32_t nq = b.nloop * b.nreg;
        double sx = 0.0, sy = 0.0; uint32_t n = 0;
        for (uint32_t i = 0; i < nq; ++i)
            if (esXyz(regDe(b.regs, i % b.nreg)))
            {
                const uint32_t q = i * 16u;
                sx += static_cast<int32_t>(w32(B + q, 0) & 0xFFFFu) - static_cast<int32_t>(w32(A + q, 0) & 0xFFFFu);
                sy += static_cast<int32_t>(w32(B + q, 1) & 0xFFFFu) - static_cast<int32_t>(w32(A + q, 1) & 0xFFFFu);
                ++n;
            }
        dx = n ? static_cast<float>(sx / n) : 0.f;
        dy = n ? static_cast<float>(sy / n) : 0.f;
    }
    // Filtro (sfn_60_filtro_off.txt = sin filtro; sfn_60_filtro.txt = porcentaje maximo sin mezclar, 4 por defecto).
    // sfn_60_filtro.txt: "porcentaje topePx fraccion dosPasadas" (por defecto 1 1.5 0.2 1).
    struct Filtro { bool on = true; float maxSin = 0.01f, topePx = 1.5f, frac = 0.2f; int dosPasadas = 1; };
    inline const Filtro &filtro()
    {
        static const Filtro f = []
        {
            Filtro r;
            if (FILE *x = std::fopen("sfn_60_filtro_off.txt", "r")) { std::fclose(x); r.on = false; }
            if (FILE *x = std::fopen("sfn_60_filtro.txt", "r"))
            {
                float p = r.maxSin * 100.f, tp = r.topePx, fr = r.frac; int dp = r.dosPasadas;
                const int n = std::fscanf(x, "%f %f %f %d", &p, &tp, &fr, &dp);
                if (n >= 1 && p >= 0.f) r.maxSin = p / 100.f;
                if (n >= 2 && tp > 0.f) r.topePx = tp;
                if (n >= 3 && fr >= 0.f) r.frac = fr;
                if (n >= 4) r.dosPasadas = dp;
                std::fclose(x);
            }
            std::fprintf(stderr, "[sfn:60g-filtro] %s (maximo sin mezclar con la camara moviendose %.1f%%, tope %.1f px o %.2f del movimiento, dos pasadas %d)\n",
                         r.on ? "activo" : "apagado", r.maxSin * 100.f, r.topePx, r.frac, r.dosPasadas);
            return r;
        }();
        return f;
    }
    std::atomic<uint64_t> g_filtroListas{0}, g_filtroDescartadas{0}, g_filtroDudosos{0};
    // Copia de act con la geometria mezclada; devuelve cuantos bloques se mezclaron (vertices en *verts).
    inline uint32_t mezclarGif(Captura &ant, Captura &act, std::vector<uint8_t> &sal, float t, uint64_t *verts = nullptr, std::vector<int32_t> *parejas = nullptr)
    {
        uint32_t hechos = 0; uint64_t vs = 0;
        const bool conFiltro = parejas == nullptr && filtro().on;
        struct Hecho { size_t i; int32_t j; float dx, dy; bool dudoso; };
        static thread_local std::vector<Hecho> s_hechos;
        static thread_local std::vector<float> s_mx, s_my;
        auto emparejar = [&]
        {
            sal = act.datos;
            for (Bloque &a : ant.bloques) a.usado = false;
            if (parejas) parejas->assign(act.bloques.size(), -1);
            hechos = 0; vs = 0;
            s_hechos.clear();
            for (size_t i = 0; i < act.bloques.size(); ++i)
            {
                const Bloque &b = act.bloques[i];
                float c1 = 1e30f, c2 = 1e30f;
                const int32_t j = buscar(ant, act.datos.data(), b, &c1, &c2);
                if (j < 0) continue;
                Bloque &a = ant.bloques[j];
                a.usado = true;
                if (!mezclarBloque(ant.datos.data() + a.off, act.datos.data() + b.off, sal.data() + b.off, b, t, 160.f)) continue;
                ++hechos; vs += b.nloop;
                if (parejas) (*parejas)[i] = j;
                if (conFiltro)
                {
                    Hecho h{i, j, 0.f, 0.f, c2 < c1 * 1.5f + 2.f}; // dudoso: otro candidato casi igual de bueno (baldosas repetidas)
                    despBloque(ant.datos.data() + a.off, act.datos.data() + b.off, b, h.dx, h.dy);
                    s_hechos.push_back(h);
                }
            }
        };
        auto mediana = [&](float &mx, float &my)
        {
            s_mx.clear(); s_my.clear();
            for (const Hecho &h : s_hechos) if (!h.dudoso) { s_mx.push_back(h.dx); s_my.push_back(h.dy); }
            if (s_mx.empty()) for (const Hecho &h : s_hechos) { s_mx.push_back(h.dx); s_my.push_back(h.dy); }
            if (s_mx.empty()) { mx = my = 0.f; return; }
            std::nth_element(s_mx.begin(), s_mx.begin() + s_mx.size() / 2u, s_mx.end());
            std::nth_element(s_my.begin(), s_my.begin() + s_my.size() / 2u, s_my.end());
            mx = s_mx[s_mx.size() / 2u]; my = s_my[s_my.size() / 2u];
        };
        t_ofx = t_ofy = 0;
        emparejar();
        // SFN 22-11: segunda pasada con el movimiento de la camara descontado (ver t_ofx): las baldosas repetidas lejanas,
        // a pocos pixeles unas de otras, ya no se emparejan con la de al lado.
        if (conFiltro && filtro().dosPasadas && hechos > 0u)
        {
            float mx0, my0;
            mediana(mx0, my0);
            if (std::fabs(mx0) + std::fabs(my0) > 8.f)
            {
                t_ofx = static_cast<int32_t>(std::lround(mx0));
                t_ofy = static_cast<int32_t>(std::lround(my0));
                emparejar();
                t_ofx = t_ofy = 0;
            }
        }
        // SFN 22-11 (defectos en las intermedias de la ciudad, vistos por el usuario): en escenas donde muchos bloques no
        // tienen pareja (suelos grandes recortados por el borde de la pantalla, que cambian cada fotograma) o se emparejan
        // con la baldosa de al lado (misma textura), al mezclar solo una parte se separan el suelo y sus capas de luz y
        // sombra: rendijas y manchas oscuras durante la imagen intermedia. Ahora: 1) las parejas dudosas cuyo movimiento no
        // cuadra con el de la camara (mediana) se deshacen; 2) si la camara se mueve y queda mas de un 4 % de vertices sin
        // mezclar, no hay intermedia en ese fotograma (se ve el real). sfn_60_filtro_off.txt: como antes.
        if (conFiltro && hechos > 0u)
        {
            float mx, my;
            mediana(mx, my);
            const float mov = std::fabs(mx) + std::fabs(my); // 12.4
            const float tope = std::max(filtro().topePx * 16.f, filtro().frac * mov);
            uint64_t dudososMal = 0;
            for (const Hecho &h : s_hechos)
                if (h.dudoso && std::fabs(h.dx - mx) + std::fabs(h.dy - my) > tope)
                {
                    const Bloque &b = act.bloques[h.i];
                    std::memcpy(sal.data() + b.off, act.datos.data() + b.off, static_cast<size_t>(b.nloop) * b.nreg * 16u);
                    --hechos;
                    vs -= b.nloop;
                    ++dudososMal;
                }
            g_filtroDudosos += dudososMal;
            ++g_filtroListas;
            const uint64_t sin = act.vertices > vs ? act.vertices - vs : 0u;
            if (mov > 16.f && act.vertices > 0u && static_cast<float>(sin) > filtro().maxSin * static_cast<float>(act.vertices))
            {
                ++g_filtroDescartadas;
                hechos = 0u; // sin intermedia: se manda N tal cual
                vs = 0u;
            }
        }
        if (verts) *verts = vs;
        return hechos;
    }
    // Prueba (medir=1): el intermedio de A (N-2) y C (N) frente a B (N-1), que es lo que deberia salir.
    inline void medirGif(Captura &A, Captura &B, Captura &C)
    {
        static std::vector<uint8_t> M;
        static std::vector<float> err, err0;
        static uint64_t s_bloq = 0, s_mezcl = 0, s_vert = 0, s_vmezcl = 0, s_sinB = 0, s_n = 0;
        std::vector<int32_t> par;
        uint64_t vs = 0;
        s_mezcl += mezclarGif(A, C, M, 0.5f, &vs, &par);
        s_bloq += C.bloques.size(); s_vert += C.vertices; s_vmezcl += vs;
        for (Bloque &x : B.bloques) x.usado = false;
        for (size_t i = 0; i < C.bloques.size(); ++i)
        {
            if (par[i] < 0) continue;
            const Bloque &c = C.bloques[i];
            const int32_t j = buscar(B, M.data(), c);
            if (j < 0) { ++s_sinB; continue; }
            Bloque &b = B.bloques[j];
            b.usado = true;
            float e = 0.f, e0 = 0.f; uint32_t n = 0;
            for (uint32_t q = 0; q < c.nloop * c.nreg; ++q)
                if (esXyz(regDe(c.regs, q % c.nreg)))
                {
                    e += distXy(M.data() + c.off + q * 16u, B.datos.data() + b.off + q * 16u);
                    e0 += distXy(C.datos.data() + c.off + q * 16u, B.datos.data() + b.off + q * 16u);
                    ++n;
                }
            if (n && e0 > 0.f) { err.push_back(e / n); err0.push_back(e0 / n); }
        }
        if ((++s_n % 60u) == 0u && !err.empty())
        {
            std::sort(err.begin(), err.end()); std::sort(err0.begin(), err0.end());
            auto pc = [](const std::vector<float> &v, double p) { return v[std::min(v.size() - 1u, static_cast<size_t>(v.size() * p))]; };
            std::fprintf(stderr, "[sfn:60m] bloques=%.0f/lista mezclados=%.1f%% vertices mezclados=%.1f%% sin pareja en N-1=%llu | error px del medio: mediana %.2f p90 %.2f p99 %.2f max %.1f | sin mezclar: mediana %.2f p90 %.2f max %.1f (que se mueven: %zu)\n",
                         s_bloq / double(s_n), 100.0 * s_mezcl / std::max<uint64_t>(1u, s_bloq), 100.0 * s_vmezcl / std::max<uint64_t>(1u, s_vert), (unsigned long long)s_sinB,
                         pc(err, 0.5), pc(err, 0.9), pc(err, 0.99), err.back(), pc(err0, 0.5), pc(err0, 0.9), err0.back(), err.size());
            err.clear(); err0.clear();
        }
    }

}

// SFN 22-11 (aligerar el juego): los paquetes GIF que el hilo del VU1 manda directos al GS (XGKICK: ~16 000 por
// fotograma en la plataforma) se juntan en envios de hasta 64 KB. El GS lee cada envio de principio a fin igual que leia
// los paquetes uno tras otro (no guarda nada de un paquete al siguiente) y se ahorra el coste por paquete en los dos hilos:
// cerrojo, reloj y reserva de memoria al encolar; cerrojo, aviso y llamada al GS al sacarlo. Solo paquetes de los caminos
// 1 y 2 con bloques enteros en modo PACKED o REGLIST (sin subidas de imagen, que el GS reconoce paquete a paquete). Lo
// juntado sale antes de cualquier otro envio, al acabar cada trabajo del hilo del VU1 y antes de esperar al VU1 o al GS.
// sfn_juntar_off.txt en la carpeta del juego lo apaga (como antes del cambio); sfn_juntar_kb.txt cambia el tope (pruebas).
extern void (*g_sfnGifDirect)(const uint8_t *, uint32_t);
namespace sfnJunto
{
    struct Cfg { bool on = true; uint32_t tope = 64u << 10; };
    inline const Cfg &cfg()
    {
        static const Cfg c = []
        {
            Cfg r;
            if (FILE *f = std::fopen("sfn_juntar_off.txt", "r")) { std::fclose(f); r.on = false; }
            if (FILE *f = std::fopen("sfn_juntar_kb.txt", "r"))
            {
                int kb = 0;
                if (std::fscanf(f, "%d", &kb) == 1 && kb > 0 && kb <= 4096) r.tope = static_cast<uint32_t>(kb) << 10;
                std::fclose(f);
            }
            std::fprintf(stderr, "[sfn:juntar] %s (tope %u KB)\n", r.on ? "activo" : "apagado (sfn_juntar_off.txt)", r.tope >> 10);
            return r;
        }();
        return c;
    }
    thread_local std::vector<uint8_t> t_buf;
    thread_local uint64_t t_paq = 0, t_envios = 0;
    // true si el paquete son bloques enteros sin datos de imagen (se puede leer pegado a otros).
    inline bool limpio(const uint8_t *d, uint32_t n)
    {
        uint32_t o = 0;
        while (o + 16u <= n)
        {
            uint64_t lo;
            std::memcpy(&lo, d + o, 8);
            o += 16u;
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
            const uint32_t nreg = ((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
            if (flg >= 2u)
                return false;
            const uint32_t qw = flg == 0u ? nloop * nreg : (nloop * nreg + 1u) / 2u;
            if (qw > (n - o) / 16u)
                return false;
            o += qw * 16u;
        }
        return o == n;
    }
    inline void soltar()
    {
        if (t_buf.empty())
            return;
        g_sfnGifDirect(t_buf.data(), static_cast<uint32_t>(t_buf.size()));
        t_buf.clear();
        if ((++t_envios % 20000u) == 1u)
            std::fprintf(stderr, "[sfn:juntar] envios=%llu paquetes=%llu (%.1f por envio)\n", (unsigned long long)t_envios,
                         (unsigned long long)t_paq, double(t_paq) / double(t_envios));
    }
}

namespace
{
    struct SfnVuJob
    {
        enum class Tipo : uint8_t { Vif1, Gif, Drain };
        Tipo tipo = Tipo::Vif1;
        GifPathId path = GifPathId::Path3;
        bool drainImmediately = true;
        bool path2DirectHl = false;
        GifArbiter *arbiter = nullptr;
        std::vector<uint8_t> datos;
        std::vector<SfnTagLog> tags;
    };

    // SFN (8-11): mientras el hilo del juego espera al VU1, el IOP (que solo avanza cuando el juego cuenta ciclos) se
    // quedaba sin tiempo y el audio se cortaba (huecos de 130-260 ms medidos). Cada ~4 ms de espera se le da tiempo
    // real al IOP (sfnBombearIop, ps2_runtime.cpp). sfn_sin_bomba.txt lo desactiva (pruebas).
    template <class Pred>
    void sfnEsperarBombeando(std::condition_variable &cv, std::unique_lock<std::mutex> &l, Pred pred)
    {
        static const bool s_on = [] { FILE *f = std::fopen("sfn_sin_bomba.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
        if (!s_on || !sfnPuedeBombearIop())
        {
            cv.wait(l, pred);
            return;
        }
        // SFN (13-11): red de seguridad para parones largos. Mientras el juego espera, el IOP sigue a tiempo real y
        // consume la musica que el EE (parado) no puede decodificar. Con un paron de ~0,5 s (medidos varios por minuto
        // con la interpolacion activa: el GS se queda sin turno en la grafica) se vaciaba el anillo de CRI: silencio de
        // una vuelta entera (~340 ms) y, a veces, los canales L y R desincronizados despues (ruido en un oido). Ahora,
        // pasados kLimite de espera seguida, el IOP y el reloj del EE dejan de avanzar hasta que la espera termina: el
        // sonido hace una pausa corta y sigue por donde iba. sfn_sin_congelar.txt (o sfn_congelar_ms.txt con otro
        // limite) lo cambia.
        static const int64_t kLimiteNs = [] {
            int ms = 100;
            if (FILE *f = std::fopen("sfn_sin_congelar.txt", "r")) { std::fclose(f); ms = 1000000; }
            else if (FILE *g = std::fopen("sfn_congelar_ms.txt", "r")) { if (std::fscanf(g, "%d", &ms) != 1) ms = 100; std::fclose(g); }
            return static_cast<int64_t>(ms) * 1000000;
        }();
        const auto tIni = std::chrono::steady_clock::now();
        auto t0 = tIni;
        bool congelado = false;
        for (;;)
        {
            const bool listo = cv.wait_for(l, std::chrono::milliseconds(4), pred);
            const auto t1 = std::chrono::steady_clock::now();
            l.unlock();
            if (!congelado && std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - tIni).count() > kLimiteNs)
                congelado = true;
            if (!congelado)
            {
                // SFN (9-11): el tiempo esperado cuenta como ciclos del EE (vblank a 60/s aunque el juego vaya lento)
                sfnAcreditarEsperaEe(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
                if (!listo)
                    sfnBombearIop();
            }
            t0 = t1;
            l.lock();
            if (listo)
                break;
        }
        if (congelado)
        {
            static uint32_t s_n = 0;
            const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tIni).count();
            if (++s_n <= 200u)
                std::fprintf(stderr, "[sfn:congelado] espera de %lld ms: el IOP y el reloj del EE se han parado %lld ms\n", ms, ms - kLimiteNs / 1000000);
            sfnIopOlvidarRetraso(); // el IOP no corre despues para recuperar lo que no avanzo
        }
    }

    class SfnVuWorker
    {
    public:
        void push(PS2Memory *mem, SfnVuJob &&job)
        {
            std::unique_lock<std::mutex> l(m_m);
            if (!m_started)
            {
                m_started = true;
                m_mem = mem;
                std::thread([this] { loop(); }).detach();
            }
            // Freno: si el VU1 va por detras, el juego espera. Ademas del tamano, por tiempo: lo mas antiguo de la cola
            // no puede llevar mas de kMaxRetraso esperando. Si no, cuando el dibujo es el que limita (resolucion x4)
            // la cola se llenaba con muchos fotogramas y lo que se pulsaba tardaba ~0,7 s en verse (medido).
            auto hayHueco = [this]
            {
                return m_q.size() < kMaxJobs && m_bytes < kMaxBytes &&
                       (m_tiempos.empty() || std::chrono::steady_clock::now() - m_tiempos.front() < kMaxRetraso);
            };
            if (!hayHueco())
            {
                const auto t0 = std::chrono::steady_clock::now();
                // Lo que libera hueco es sacar un trabajo (m_space avisa entonces): sin esperas por tiempo, que en
                // Windows duran hasta 15 ms.
                m_productorEspera = true;
                sfnEsperarBombeando(m_space, l, hayHueco);
                m_productorEspera = false;
                const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                m_esperaColaNs += ns;
                if (ns >= 60000000ull) // SFN diagnostico (13-11): parones
                    std::fprintf(stderr, "[sfn:atasco] el juego espera a la cola del VU1 %llu ms (lectura %u, quedan %zu trabajos, %zu KB)\n",
                                 static_cast<unsigned long long>(ns / 1000000u), g_sfnLecturaMando.load(std::memory_order_relaxed), m_q.size(), m_bytes / 1024u);
            }
            m_bytes += job.datos.size();
            m_q.push_back(std::move(job));
            m_tiempos.push_back(std::chrono::steady_clock::now());
            informar();
            l.unlock();
            m_cv.notify_one();
        }

        // Vector para los datos de un trabajo (reutiliza los ya usados para no reservar memoria cada vez).
        std::vector<uint8_t> vector()
        {
            std::lock_guard<std::mutex> l(m_m);
            if (m_pool.empty())
                return {};
            std::vector<uint8_t> v = std::move(m_pool.back());
            m_pool.pop_back();
            return v;
        }

        // motivo/addr: de donde viene la espera (diagnostico; se resume cada 5 s en [sfn:vu1hilo]).
        void waitIdle(uint32_t motivo, uint32_t addr)
        {
            std::unique_lock<std::mutex> l(m_m);
            if (!m_started || (m_q.empty() && !m_busy && !m_pend))
                return;
            const auto t0 = std::chrono::steady_clock::now();
            m_juegoEspera = true;
            m_cv.notify_one(); // SFN 22-11: si hay un fotograma pendiente (60 dibujados), que lo suelte ya
            sfnEsperarBombeando(m_idle, l, [this] { return m_q.empty() && !m_busy && !m_pend; });
            m_juegoEspera = false;
            m_esperaIdleNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            ++m_esperaIdleN;
            const uint64_t clave = (static_cast<uint64_t>(motivo) << 32) | addr;
            for (auto &m : m_motivos)
                if (m.first == clave || m.second == 0u)
                {
                    m.first = clave;
                    ++m.second;
                    break;
                }
        }

    private:
        static constexpr size_t kMaxJobs = 16384u;
        static constexpr size_t kMaxBytes = 32u << 20;
        // 20 ms (antes 70): con el VU1 al limite (escena de Graham) la cola siempre estaba llena y eso era retraso del
        // mando; con 15-35 ms rinde igual (medido 6-11). sfn_cola_ms.txt con un numero lo cambia (pruebas).
        static inline const std::chrono::milliseconds kMaxRetraso{[] { int ms = 20; if (FILE *f = std::fopen("sfn_cola_ms.txt", "r")) { if (std::fscanf(f, "%d", &ms) != 1) ms = 20; std::fclose(f); } return ms; }()};

        void informar()
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - m_t0 >= std::chrono::seconds(5))
            {
                m_t0 = now;
                std::fprintf(stderr, "[sfn:vu1hilo] espera del juego: cola=%llums idle=%llums (%llu veces)\n",
                             static_cast<unsigned long long>(m_esperaColaNs / 1000000u),
                             static_cast<unsigned long long>(m_esperaIdleNs / 1000000u),
                             static_cast<unsigned long long>(m_esperaIdleN));
                // motivo: 0 GS, 1 memoria VU1, 2 escritura de registro, 3-4 atajos GIF, 5 lectura de registro
                for (auto &m : m_motivos)
                    if (m.second != 0u)
                    {
                        std::fprintf(stderr, "[sfn:vu1hilo]   motivo %u dir=0x%08x: %u veces\n", static_cast<uint32_t>(m.first >> 32),
                                     static_cast<uint32_t>(m.first), m.second);
                        m.second = 0u;
                    }
                m_esperaColaNs = m_esperaIdleNs = m_esperaIdleN = 0;
            }
        }

        // SFN 22-11 (60 dibujados, via B): manda al GS lo guardado. Los paquetes seguidos del mismo camino que se leen
        // enteros (sin bloques partidos ni subidas de imagen) van juntos en un envio: el GS los lee igual uno tras otro
        // y se ahorra el coste por paquete (~16 000 por fotograma en la plataforma: de ~23 a ~12 ms por lista).
        void mandarCaptura(const std::vector<uint8_t> &d, const std::vector<sfn60::PaqGif> &paq)
        {
            sfn60::Captura *cap = sfn60::t_captura;
            sfn60::t_captura = nullptr;
            sfnJunto::soltar();
            sfn60::t_repro = true;
            uint8_t caminoJ = 0;
            auto soltarJunto = [&]
            {
                if (!m_junto.empty())
                    m_mem->submitGifPacket(static_cast<GifPathId>(caminoJ), m_junto.data(), static_cast<uint32_t>(m_junto.size()), true, false);
                m_junto.clear();
            };
            for (const sfn60::PaqGif &p : paq)
            {
                if (sfn60::ajustes().juntar && p.limpio)
                {
                    if (p.path != caminoJ || m_junto.size() + p.len > (256u << 10)) soltarJunto();
                    caminoJ = p.path;
                    m_junto.insert(m_junto.end(), d.data() + p.off, d.data() + p.off + p.len);
                    continue;
                }
                soltarJunto();
                m_mem->submitGifPacket(static_cast<GifPathId>(p.path), d.data() + p.off, p.len, p.drain, p.hl);
            }
            soltarJunto();
            sfn60::t_repro = false;
            sfn60::t_captura = cap;
        }
        // Suelta N pendiente y lo que los trabajos posteriores mandaron al GS mientras tanto, en su orden.
        void soltarPendiente()
        {
            const auto ahora = std::chrono::steady_clock::now();
            m_esperaSum += std::chrono::duration<double>(ahora - m_pendDesde).count();
            ++m_esperaN;
            if (m_esperaN > 300u) { m_esperaSum *= 0.5; m_esperaN /= 2u; }
            mandarCaptura(m_pendN->datos, m_pendN->paq);
            mandarCaptura(m_post.datos, m_post.paq);
            m_post.limpiar();
            std::lock_guard<std::mutex> l(m_m);
            m_pend = false;
            m_pendN = nullptr;
            if (m_q.empty())
                m_idle.notify_all();
        }

        void loop()
        {
            t_sfnVuWorker = true;
            sfnPerfilRegistrarHilo("VU1");
            // El VU1 trabaja con las mismas reglas de coma flotante que tenia en el hilo del juego (ps2_runtime.cpp:
            // redondeo hacia cero y DAZ/FTZ, salvo con sfn_redondeo_ieee.txt, que deja g_vuDaz a false).
            if (vu1rec::g_vuDaz)
            {
                std::fesetround(FE_TOWARDZERO);
                _mm_setcsr(_mm_getcsr() | 0x8040u);
            }
            for (;;)
            {
                SfnVuJob job;
                bool avisarHueco;
                bool conPost = false; // SFN 22-11: N pendiente; lo que este trabajo mande al GS va detras
                {
                    std::unique_lock<std::mutex> l(m_m);
                    if (m_pend)
                    {
                        m_cv.wait_until(l, m_pendHasta, [this] { return !m_q.empty() || m_juegoEspera; });
                        if (m_q.empty() || m_juegoEspera || std::chrono::steady_clock::now() >= m_pendHasta ||
                            (m_q.front().tipo == SfnVuJob::Tipo::Vif1 && m_q.front().datos.size() >= 65536u))
                        {
                            m_busy = true;
                            l.unlock();
                            soltarPendiente();
                            l.lock();
                            m_busy = false;
                            if (m_q.empty())
                                m_idle.notify_all();
                            continue;
                        }
                        conPost = true;
                    }
                    m_cv.wait(l, [this] { return !m_q.empty(); });
                    job = std::move(m_q.front());
                    m_q.pop_front();
                    m_tiempos.pop_front();
                    m_bytes -= job.datos.size();
                    m_busy = true;
                    // SFN: solo se despierta al juego si espera y ya tiene hueco (antes, en cada trabajo; con la cola
                    // frenada por antiguedad casi todos esos avisos eran en balde y costaban una llamada al sistema).
                    avisarHueco = m_productorEspera &&
                                  m_q.size() < kMaxJobs && m_bytes < kMaxBytes &&
                                  (m_tiempos.empty() || std::chrono::steady_clock::now() - m_tiempos.front() < kMaxRetraso);
                }
                if (avisarHueco)
                    m_space.notify_one();
                if (conPost)
                    sfn60::t_captura = &m_post;
                switch (job.tipo)
                {
                case SfnVuJob::Tipo::Vif1:
                    {
                        // SFN diagnostico (8-11): etiquetas de la cadena que el juego cambio despues de que el port la
                        // copiara (las relee al acabar de procesarla). Si cambian, el juego rellena la lista con la DMA
                        // ya lanzada y el port leyo datos de otro sitio.
                        static uint64_t s_cad = 0, s_camb = 0, s_tags = 0;
                        static auto s_t = std::chrono::steady_clock::now();
                        const uint8_t *ram = m_mem->getRDRAM();
                        uint32_t camb = 0;
                        for (const SfnTagLog &t : job.tags)
                        {
                            if (t.at >= 0x02000000u)
                                continue;
                            uint64_t ahora = 0;
                            std::memcpy(&ahora, ram + (t.at & 0x1FFFFF0u), 8);
                            const uint32_t qwc = static_cast<uint32_t>(ahora & 0xFFFFu), id = static_cast<uint32_t>((ahora >> 28) & 7u);
                            if (qwc != t.qwc || id != t.id || static_cast<uint32_t>(ahora >> 32) != t.raw)
                            {
                                if (kSfnDiag && camb < 3u && s_camb < 40u)
                                    std::fprintf(stderr, "[sfn:tagtarde] %08x antes id=%u qwc=%u addr=%08x, ahora id=%u qwc=%u addr=%08x\n", t.at, t.id,
                                                 t.qwc, t.raw, id, qwc, static_cast<uint32_t>(ahora >> 32));
                                ++camb;
                            }
                        }
                        ++s_cad; s_tags += job.tags.size(); s_camb += camb;
                        if (kSfnDiag && std::chrono::steady_clock::now() - s_t > std::chrono::seconds(5))
                        {
                            s_t = std::chrono::steady_clock::now();
                            std::fprintf(stderr, "[sfn:tagtarde] cadenas=%llu etiquetas=%llu cambiadas=%llu\n", (unsigned long long)s_cad,
                                         (unsigned long long)s_tags, (unsigned long long)s_camb);
                            s_cad = s_tags = s_camb = 0;
                        }
                    }
                    t_sfnVif1TagsJob = &job.tags;
                    {
                        // SFN diagnostico (12-11), estudio de «60 fps dibujados con la logica a 30»: con sfn_doble.txt cada
                        // lista de fotograma (cadena VIF1 de >= 64 KB) se procesa DOS veces tal cual. No interpola nada:
                        // solo sirve para medir si el VU1 y el GS aguantan el doble de trabajo. La lista empieza copiando
                        // el fotograma anterior a pantalla, asi que [sfn:fps] cuenta el doble (60 si aguanta).
                        // [sfn:cadena] (siempre, cada 5 s): lecturas del mando por segundo = fps reales del juego, y lo
                        // que tarda el hilo del VU1 en cada pasada (incluye esperar hueco en la cola del GS).
                        static const bool s_doble = [] { FILE *f = std::fopen("sfn_doble.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
                        static auto s_t0 = std::chrono::steady_clock::now();
                        static uint32_t s_lect0 = 0, s_cadenas = 0, s_pasadas = 0;
                        static uint64_t s_ns = 0;
                        const bool esFotograma = job.datos.size() >= 65536u;
                        const int pasadas = (s_doble && esFotograma) ? 2 : 1;
                        const auto a = std::chrono::steady_clock::now();
                        // SFN (22-11): 60 fps dibujados (fotogramas=60r o sfn_60_dibujado.txt): lista intermedia antes de
                        // la real (ver sfn60 arriba). Reparto: la copia a pantalla de cada lista ensena lo dibujado antes,
                        // asi que tras la intermedia se espera hasta media cadencia del juego para que las imagenes
                        // lleguen a la ventana cada ~16 ms. Si el VU1 no llega a las dos pasadas en un fotograma (zonas
                        // pesadas), la siguiente se salta: el juego nunca baja de su ritmo por esto.
                        static uint64_t s_numLista = 0;
                        if (esFotograma) ++s_numLista;
                        if (sfn60::modo() && esFotograma && sfn60::ajustes().via == 0)
                        {
                            // Via B: el VU1 procesa N una vez guardando sus paquetes GIF; despues se manda al GS la copia
                            // mezclada con N-1 y, a su hora, N. t = cuanto de N-1 a N: lo que se espera entre las dos
                            // entregas (la imagen intermedia se ve hasta que llega N), medio periodo si da tiempo.
                            static sfn60::Captura s_c[3];
                            static uint32_t s_i = 0;
                            static std::vector<uint8_t> s_medio;
                            static uint64_t s_n = 0, s_hechos = 0, s_bloq = 0, s_saltadas = 0, s_vm = 0, s_vt = 0, s_a60 = 0, s_reg = 0;
                            static auto s_llegAnt = a;
                            static double s_periodo = 1.0 / 30.0, s_tVu = 0.02, s_tCoste = 0.0, s_alfaSum = 0.0;
                            static bool s_saltar = false;
                            const double dtL = std::chrono::duration<double>(a - s_llegAnt).count();
                            if (dtL > 0.008 && dtL < 0.060) s_periodo += (dtL - s_periodo) * 0.1; // menus a 60, partida a 30
                            s_llegAnt = a;
                            sfn60::Captura &act = s_c[s_i], &ant = s_c[(s_i + 2u) % 3u], &ant2 = s_c[(s_i + 1u) % 3u];
                            act.limpiar();
                            act.num = s_numLista;
                            sfn60::t_captura = &act;
                            m_mem->processVIF1Data(job.datos.data(), static_cast<uint32_t>(job.datos.size()));
                            sfn60::t_captura = nullptr;
                            const auto c = std::chrono::steady_clock::now();
                            const double tVu = std::chrono::duration<double>(c - a).count();
                            s_tVu += (tVu - s_tVu) * 0.2;
                            sfn60::indexar(act);
                            const sfn60::Ajustes &aj = sfn60::ajustes();
                            float t = aj.alfa;
                            if (t <= 0.f) t = 0.5f;
                            uint32_t h = 0; uint64_t vm = 0;
                            // Con el juego ya a 60 (titulo, menus: intervalo 1) no hace falta intermedia.
                            // Regulador (prueba con ventana 22-11: el hilo del GS no daba para dos imagenes por fotograma y el
                            // juego bajaba a 20-23 fps): solo la fraccion de intermedias que cabe sin que la cadencia del
                            // juego pase de ~34,5 ms. extra 2 = siempre (pruebas).
                            static double s_frac = 1.0, s_acu = 0.0;
                            if (aj.extra != 2 && s_periodo >= 0.025)
                            {
                                if (s_periodo > 0.0345) s_frac = std::max(0.0, s_frac - 0.02);
                                else if (s_periodo < 0.0338) s_frac = std::min(1.0, s_frac + 0.005);
                            }
                            bool toca = true;
                            if (aj.extra != 2) { s_acu += s_frac; toca = s_acu >= 1.0; if (toca) s_acu -= 1.0; }
                            if (s_saltar) ++s_saltadas;
                            else if (s_periodo < 0.025) ++s_a60;
                            else if (!toca) ++s_reg;
                            else if (ant.num + 1u == act.num) h = sfn60::mezclarGif(ant, act, s_medio, t, &vm);
                            if (aj.medir && ant.num + 1u == act.num && ant2.num + 2u == act.num) sfn60::medirGif(ant2, ant, act);
                            double tMandar = 0.0;
                            if (h > 0u && aj.extra)
                            {
                                const auto m0 = std::chrono::steady_clock::now();
                                mandarCaptura(s_medio, act.paq);
                                if (!m_copia.empty()) // la intermedia a pantalla
                                {
                                    sfn60::t_repro = true;
                                    m_mem->submitGifPacket(m_copiaPath, m_copia.data(), static_cast<uint32_t>(m_copia.size()), true, false);
                                    sfn60::t_repro = false;
                                }
                                ++s_pasadas;
                                const auto m1 = std::chrono::steady_clock::now();
                                tMandar = std::chrono::duration<double>(m1 - m0).count();
                                // N queda pendiente hasta media cadencia (ver loop): el hilo sigue con los trabajos pequeños
                                // (guardando lo que mandan al GS detras de N) y la suelta antes si llega la siguiente lista
                                // de fotograma o el juego espera al VU1.
                                std::lock_guard<std::mutex> l(m_m);
                                m_pendN = &act;
                                m_pendDesde = m1;
                                m_pendHasta = aj.sinReparto ? m1 : m1 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(s_periodo * t));
                                m_pend = true;
                            }
                            else
                            {
                                const auto m2 = std::chrono::steady_clock::now();
                                mandarCaptura(act.datos, act.paq);
                                tMandar = std::chrono::duration<double>(std::chrono::steady_clock::now() - m2).count();
                            }
                            // coste propio de un fotograma con intermedia (VU1 + dos envios); el envio de N se estima igual
                            const double est = tVu + 2.0 * tMandar;
                            s_tCoste += (est - s_tCoste) * 0.3;
                            s_saltar = aj.extra != 2 && s_tCoste > std::min(s_periodo, 1.0 / 30.0) * 0.9; // extra 2 = no saltar nunca (pruebas) // el periodo medido crece si el juego se frena
                            ++s_n; s_hechos += h; s_bloq += act.bloques.size(); s_vm += vm; s_vt += act.vertices; s_alfaSum += t;
                            const double espera = m_esperaN ? m_esperaSum / m_esperaN : 0.0;
                            if ((s_n % 150u) == 1u)
                                std::fprintf(stderr, "[sfn:60g-filtro] listas=%llu sin intermedia por el filtro=%llu parejas dudosas deshechas=%llu\n", (unsigned long long)sfn60::g_filtroListas.load(),
                                             (unsigned long long)sfn60::g_filtroDescartadas.load(), (unsigned long long)sfn60::g_filtroDudosos.load()),
                                std::fprintf(stderr, "[sfn:60g] listas=%llu bloques/lista=%.0f mezclados=%.1f%% vertices mezclados=%.1f%% saltadas=%llu ya60=%llu regulador=%llu (fraccion %.2f) vu1=%.1fms coste=%.1fms espera=%.1fms t=%.2f periodo=%.1fms paquetes=%zu KB=%zu (lectura %u)\n",
                                             (unsigned long long)s_n, s_bloq / double(s_n), 100.0 * s_hechos / std::max<uint64_t>(1u, s_bloq),
                                             100.0 * s_vm / std::max<uint64_t>(1u, s_vt), (unsigned long long)s_saltadas, (unsigned long long)s_a60, (unsigned long long)s_reg, s_frac, s_tVu * 1000.0, s_tCoste * 1000.0,
                                             espera * 1000.0, s_alfaSum / s_n, s_periodo * 1000.0, act.paq.size(), act.datos.size() / 1024u,
                                             g_sfnLecturaMando.load(std::memory_order_relaxed));
                            s_i = (s_i + 1u) % 3u;
                        }
                        else if (sfn60::modo() && esFotograma)
                        {
                            static sfn60::Fotograma s_ant, s_act;
                            static std::vector<uint8_t> s_medio;
                            static uint64_t s_n = 0, s_hechos = 0, s_dib = 0, s_saltadas = 0;
                            static auto s_llegAnt = a;
                            static double s_periodo = 1.0 / 30.0, s_tProc = 0.0;
                            static bool s_saltar = false;
                            const double dtL = std::chrono::duration<double>(a - s_llegAnt).count();
                            if (dtL > 0.020 && dtL < 0.060) s_periodo += (dtL - s_periodo) * 0.1;
                            s_llegAnt = a;
                            s_act.datos.swap(job.datos); // el trabajo se queda con el bufer viejo; se devuelve abajo
                            s_act.num = s_numLista;
                            sfn60::partir(s_act, job.tags);
                            uint32_t h = 0;
                            if (s_saltar) ++s_saltadas;
                            else if (s_ant.num + 1u == s_act.num) h = sfn60::intermedio(s_ant, s_act, s_medio, sfn60::ajustes().alfa > 0.f ? sfn60::ajustes().alfa : 0.5f);
                            double tProc = 0.0;
                            if (h > 0u && sfn60::ajustes().extra)
                            {
                                m_mem->processVIF1Data(s_medio.data(), static_cast<uint32_t>(s_medio.size()));
                                ++s_pasadas;
                                const auto c = std::chrono::steady_clock::now();
                                tProc += std::chrono::duration<double>(c - a).count();
                                const auto objetivo = a + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(s_periodo * 0.5));
                                while (std::chrono::steady_clock::now() < objetivo && !sfn60::ajustes().sinReparto)
                                {
                                    bool otra = false; // otra lista de fotograma ya esperando: no esperar mas
                                    {
                                        std::lock_guard<std::mutex> l(m_m);
                                        for (const SfnVuJob &q : m_q)
                                            if (q.tipo == SfnVuJob::Tipo::Vif1 && q.datos.size() >= 65536u) { otra = true; break; }
                                    }
                                    if (otra) break;
                                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                                }
                            }
                            const auto c2 = std::chrono::steady_clock::now();
                            m_mem->processVIF1Data(s_act.datos.data(), static_cast<uint32_t>(s_act.datos.size()));
                            const double tN = std::chrono::duration<double>(std::chrono::steady_clock::now() - c2).count();
                            // coste de un fotograma con intermedia: medido, o el doble de la real si se salto
                            const double est = h > 0u ? tProc + tN : 2.0 * tN;
                            s_tProc += (est - s_tProc) * 0.3;
                            s_saltar = s_tProc > s_periodo * 0.85;
                            ++s_n; s_hechos += h; s_dib += s_act.dibujos.size();
                            if ((s_n % 150u) == 1u)
                                std::fprintf(stderr, "[sfn:60d] listas=%llu dibujos/lista=%.0f interpolados/lista=%.0f saltadas=%llu coste=%.1fms periodo=%.1fms (lectura %u)\n",
                                             (unsigned long long)s_n, s_dib / double(s_n), s_hechos / double(s_n), (unsigned long long)s_saltadas,
                                             s_tProc * 1000.0, s_periodo * 1000.0, g_sfnLecturaMando.load(std::memory_order_relaxed));
                            std::swap(s_ant, s_act);
                        }
                        else
                        for (int pasada = 0; pasada < pasadas; ++pasada)
                            m_mem->processVIF1Data(job.datos.data(), static_cast<uint32_t>(job.datos.size()));
                        const auto b = std::chrono::steady_clock::now();
                        if (b - a >= std::chrono::milliseconds(60)) // SFN diagnostico (13-11): parones
                            std::fprintf(stderr, "[sfn:atasco] el VU1 tarda %lld ms en una lista de %zu KB (lectura %u)\n",
                                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count()), job.datos.size() / 1024u,
                                         g_sfnLecturaMando.load(std::memory_order_relaxed));
                        if (esFotograma)
                        {
                            ++s_cadenas;
                            s_pasadas += static_cast<uint32_t>(pasadas);
                            s_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
                        }
                        const double dt = std::chrono::duration<double>(b - s_t0).count();
                        if (dt >= 5.0)
                        {
                            const uint32_t lect = g_sfnLecturaMando.load(std::memory_order_relaxed);
                            std::fprintf(stderr, "[sfn:cadena] lectura=%u juego=%.1f fps listas=%.1f/s pasadas=%.1f/s ms/pasada=%.2f%s\n", lect,
                                         (lect - s_lect0) / dt, s_cadenas / dt, s_pasadas / dt,
                                         s_pasadas ? s_ns / 1e6 / s_pasadas : 0.0, s_doble ? " (doble)" : "");
                            s_t0 = b; s_lect0 = lect; s_cadenas = s_pasadas = 0; s_ns = 0;
                        }
                    }
                    t_sfnVif1TagsJob = nullptr;
                    break;
                case SfnVuJob::Tipo::Gif:
                    // SFN 22-11 (60 dibujados): se guarda la copia final a pantalla (PATH3 de 256 bytes desde el juego) para
                    // repetirla tras la intermedia; si no, la tapaba el fotograma real sin llegar a verse.
                    if (sfn60::modo() && sfn60::tieneCopiaFinal(job.datos.data(), static_cast<uint32_t>(job.datos.size())))
                    {
                        m_copia.assign(job.datos.begin(), job.datos.end());
                        m_copiaPath = job.path;
                    }
                    m_mem->submitGifPacket(job.path, job.datos.data(), static_cast<uint32_t>(job.datos.size()), job.drainImmediately, job.path2DirectHl);
                    break;
                case SfnVuJob::Tipo::Drain:
                    if (job.arbiter)
                        job.arbiter->drain();
                    break;
                }
                sfn60::t_captura = nullptr;
                sfnJunto::soltar(); // SFN 22-11: lo juntado en este trabajo sale antes de darlo por acabado
                {
                    std::lock_guard<std::mutex> l(m_m);
                    m_busy = false;
                    if (m_pool.size() < 64u && job.datos.capacity() != 0u)
                    {
                        job.datos.clear();
                        m_pool.push_back(std::move(job.datos));
                    }
                    if (m_q.empty() && !m_pend)
                        m_idle.notify_all();
                }
            }
        }

        PS2Memory *m_mem = nullptr;
        bool m_started = false, m_busy = false;
        bool m_productorEspera = false; // el juego espera hueco en m_space
        bool m_juegoEspera = false;     // SFN 22-11: el juego espera a que el VU1 acabe (waitIdle)
        // SFN 22-11 (60 dibujados, via B): fotograma N guardado que aun no se ha mandado al GS (ver loop)
        bool m_pend = false;
        sfn60::Captura *m_pendN = nullptr;
        sfn60::Captura m_post;
        std::chrono::steady_clock::time_point m_pendDesde, m_pendHasta;
        double m_esperaSum = 0.0;
        uint32_t m_esperaN = 0;
        std::vector<uint8_t> m_junto;
        std::vector<uint8_t> m_copia; // ultima copia final a pantalla (60 dibujados)
        GifPathId m_copiaPath = GifPathId::Path3;
        size_t m_bytes = 0;
        std::mutex m_m;
        std::condition_variable m_cv, m_idle, m_space;
        std::deque<SfnVuJob> m_q;
        std::deque<std::chrono::steady_clock::time_point> m_tiempos; // cuando entro cada trabajo
        std::vector<std::vector<uint8_t>> m_pool;
        uint64_t m_esperaColaNs = 0, m_esperaIdleNs = 0, m_esperaIdleN = 0;
        std::pair<uint64_t, uint32_t> m_motivos[16]{};
        std::chrono::steady_clock::time_point m_t0 = std::chrono::steady_clock::now();
    };

    SfnVuWorker &sfnVuWorker()
    {
        static SfnVuWorker w;
        return w;
    }

    // true si la llamada viene del hilo del juego con el hilo del VU1 activo: hay que encolar en vez de ejecutar.
    inline bool sfnVuEncolar() { return sfnMtvuOn() && !t_sfnVuWorker; }

    void sfnVuPushVif1(PS2Memory *mem, std::vector<uint8_t> &&datos)
    {
        SfnVuJob job;
        job.tipo = SfnVuJob::Tipo::Vif1;
        job.datos = std::move(datos);
        job.tags = g_sfnVif1Tags;
        sfnVuWorker().push(mem, std::move(job));
    }
}

// SFN (7-11): arranque diferido de las cadenas DMA del VIF1. La PS2 lee la cadena poco a poco mientras el EE sigue
// trabajando; el port la copiaba entera en el instante del arranque. En el bosque de GAIA el juego lanza la cadena
// cuando otro hilo aun esta escribiendo el ultimo objeto: la copia sacaba su cabecera a cero, el VIF1 se
// desincronizaba ([sfn:vifdesync]) y se perdia geometria (y salian estelas). Ahora la copia se hace un poco despues:
// cuando el juego consulta o toca registros de DMA/VIF/GIF, cuando espera al hilo del VU1, cuando el EE se queda
// sin trabajo o, como mucho, tras kSfnVifDifCiclos de EE (lo que tardaria la DMA real en ir avanzando).
// sfn_vif_inmediato.txt vuelve a la copia en el acto.
namespace
{
    struct SfnVifDiferido
    {
        bool activo = false;
        uint32_t address = 0, value = 0;
        int64_t presupuesto = 0;
        PS2Memory *mem = nullptr;
    };
    SfnVifDiferido g_sfnVifDif;
    bool g_sfnVifVaciando = false;
    uint64_t g_sfnVifDifN = 0, g_sfnVifDifMotivo[6] = {}; // 0 lectura, 1 escritura, 2 espera VU1, 3 tiempo, 4 EE inactivo, 5 otro
    // 8-11: plazo configurable (sfn_vifdif_ms.txt, pruebas). En las plataformas de Greensleeves el juego sigue
    // escribiendo la lista (etiquetas REF) despues de lanzar la DMA y con 2 ms el port la copiaba a medias.
    const int64_t kSfnVifDifCiclos = [] {
        double ms = 2.0;
        if (FILE *f = std::fopen("sfn_vifdif_ms.txt", "r")) { if (std::fscanf(f, "%lf", &ms) != 1) ms = 2.0; std::fclose(f); }
        return static_cast<int64_t>(294912000.0 * ms / 1000.0);
    }();
    bool sfnVifDiferirOn()
    {
        static const bool on = [] { FILE *f = std::fopen("sfn_vif_inmediato.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
        return on;
    }
}

void sfnVifDiferidoVaciar(uint32_t motivo)
{
    if (!g_sfnVifDif.activo || g_sfnVifVaciando || t_sfnVuWorker)
        return;
    g_sfnVifDif.activo = false;
    ++g_sfnVifDifMotivo[motivo < 6u ? motivo : 5u];
    g_sfnVifVaciando = true;
    g_sfnVifDif.mem->writeIORegister(g_sfnVifDif.address, g_sfnVifDif.value);
    g_sfnVifVaciando = false;
}

// Desde el planificador del EE (cada lote de ciclos); ciclos = ~0 cuando el EE se queda sin trabajo.
void sfnVifDiferidoAvanzar(uint64_t ciclos)
{
    if (!g_sfnVifDif.activo)
        return;
    if (ciclos == ~0ull)
    {
        sfnVifDiferidoVaciar(4u);
        return;
    }
    g_sfnVifDif.presupuesto -= static_cast<int64_t>(ciclos);
    if (g_sfnVifDif.presupuesto <= 0)
        sfnVifDiferidoVaciar(3u);
}

void sfnVuWaitIdleMotivo(uint32_t motivo, uint32_t addr)
{
    if (t_sfnVuWorker)
        sfnJunto::soltar(); // SFN 22-11: desde el propio hilo del VU1, lo juntado sale antes de seguir
    sfnVifDiferidoVaciar(2u);
    if (sfnVuEncolar())
        sfnVuWorker().waitIdle(motivo, addr);
}

void sfnVuWaitIdle() { sfnVuWaitIdleMotivo(0u, 0u); }

// processVIF1Data (ps2_vif1_interpreter.cpp): desde el hilo del juego, copia los datos a la cola y devuelve true.
bool sfnVuEncolarVif1(PS2Memory *mem, const uint8_t *data, uint32_t sizeBytes)
{
    if (!sfnVuEncolar())
        return false;
    std::vector<uint8_t> v = sfnVuWorker().vector();
    v.assign(data, data + sizeBytes);
    sfnVuPushVif1(mem, std::move(v));
    return true;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
}

PS2Memory::~PS2Memory()
{
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    constexpr uint32_t kGifStat = 0x10003020u;
    constexpr uint32_t kGifFqcMask = 0x1F000000u;
    auto gifStatIt = m_ioRegisters.find(kGifStat);
    if (gifStatIt != m_ioRegisters.end())
        gifStatIt->second &= ~kGifFqcMask;

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    for (int ti = 0; ti < 4; ++ti) if (interruptMask & (1u << ti)) ++g_sfnTmrIrq[ti];
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (physAddr >= PS2_VU1_CODE_BASE && physAddr < PS2_VU1_DATA_BASE + PS2_VU1_DATA_SIZE)
        sfnVuWaitIdleMotivo(1u, physAddr); // SFN: la memoria del VU1 la usa el hilo del VU1
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    // SFN: antes de tocar DMA, VIF o GIF, la cadena del VIF1 diferida (si hay) se copia y se envia.
    if (g_sfnVifDif.activo && ((address >= 0x10008000u && address < 0x1000F000u) || (address >= 0x10003000u && address < 0x10004000u)))
        sfnVifDiferidoVaciar(1u);
    if ((address >= 0x10003000u && address < 0x10003100u) || (address >= 0x10003C00u && address < 0x10003E00u))
        sfnVuWaitIdleMotivo(2u, address); // SFN: el estado del GIF y del VIF1 lo lleva el hilo del VU1
    {   // SFN diagnostico: D_CTRL (MFIFO), D_RBOR/D_RBSR y arranques de fromSPR
        static int sfnN = 0;
        if ((address == 0x1000E000u || address == 0x1000E040u || address == 0x1000E050u || (address == 0x1000D000u && (value & 0x100u))) && sfnN < 60)
        {
            ++sfnN;
            std::fprintf(stderr, "[sfn:mfifo] W %08x = %08x (madr=%08x qwc=%x sadr=%08x)\n", address, value,
                         m_ioRegisters[0x1000D010u], m_ioRegisters[0x1000D020u], m_ioRegisters[0x1000D080u]);
        }
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        EeTimer &timer = m_eeTimers[timerIndex];
        ++g_sfnTmrWr[timerIndex & 3u];
        {
            static int sfnTmrLog = 0;
            if (kSfnDiag && sfnTmrLog < 60) { ++sfnTmrLog; std::fprintf(stderr, "[sfn:tmr] W t=%zu off=%x val=%x\n", timerIndex, timerOffset, value); }
        }
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (address == 0x10002010)
        {
            m_ioRegisters[address] = value & ~(1u << 31);
            if (value & (1u << 30))
            {
                m_ioRegisters[0x10002000] = 0;
                m_ioRegisters[0x10002020] = 0;
                m_ioRegisters[0x10002030] = 0;
            }
        }
        else
        {
            m_ioRegisters[address] = value;
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                static int s_sfnDrop = 0;
                if (s_sfnDrop++ < 50)
                    std::cerr << "[sfn:dma] arranque IGNORADO (D_CTRL.DMAE=0) canal=0x" << std::hex << (address & 0xFFFFFF00u) << " chcr=0x" << value << std::dec << std::endl;
                return true;
            }

            if ((address & 0xFFFFFF00u) == 0x10009000u && ((value >> 2) & 0x3u) == 1u && !g_sfnVifVaciando && !t_sfnVuWorker &&
                sfnVifDiferirOn())
            {
                // SFN: cadena del VIF1: se copia un poco mas tarde (sfnVifDiferidoVaciar). Mientras, el canal sigue
                // ocupado (STR=1), como en la PS2.
                g_sfnVifDif.activo = true;
                g_sfnVifDif.address = address;
                g_sfnVifDif.value = value;
                g_sfnVifDif.presupuesto = kSfnVifDifCiclos;
                g_sfnVifDif.mem = this;
                m_ioRegisters[address] = value;
                if ((++g_sfnVifDifN % 500u) == 0u)
                    std::fprintf(stderr, "[sfn:vifdif] diferidas=%llu enviadas por: lectura=%llu escritura=%llu esperaVU1=%llu tiempo=%llu inactivo=%llu\n",
                                 (unsigned long long)g_sfnVifDifN, (unsigned long long)g_sfnVifDifMotivo[0], (unsigned long long)g_sfnVifDifMotivo[1],
                                 (unsigned long long)g_sfnVifDifMotivo[2], (unsigned long long)g_sfnVifDifMotivo[3], (unsigned long long)g_sfnVifDifMotivo[4]);
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            {
                static int s_sfnKick = 0;
                if (kSfnDiag && s_sfnKick++ < 1500 && channelBase != 0x1000D000u && channelBase != 0x1000C000u)
                    std::cerr << "[sfn:kick] ch=0x" << std::hex << channelBase << " chcr=0x" << value << " madr=0x" << madr << " qwc=0x" << qwc
                              << " tadr=0x" << m_ioRegisters[channelBase + 0x30] << std::dec << std::endl;
            }
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = m_ioRegisters[channelBase + 0x30];
                    uint32_t asr0 = m_ioRegisters[channelBase + 0x40];
                    uint32_t asr1 = m_ioRegisters[channelBase + 0x50];
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    // SFN (8-11): antes 4096. En la pelea con GAIA la lista del VIF1 lleva ~4500 etiquetas y se cortaba
                    // justo el final (brillo, borrado del alfa de la pantalla y HUD): sin HUD y con lineas negras en la
                    // hierba. El limite solo protege de cadenas en bucle.
                    const int kMaxChainTags = 1 << 18;
                    // SFN (8-11): la cadena del VIF1 (1-2 MB por fotograma) reutiliza los vectores que devuelve el hilo
                    // del VU1, en vez de reservar memoria nueva (y que el hilo del VU1 la libere) en cada arranque.
                    static const bool s_sinPool = [] { FILE *f = std::fopen("sfn_sin_pool.txt", "r"); if (f) std::fclose(f); return f != nullptr; }(); // pruebas
                    std::vector<uint8_t> chainBuf = (!s_sinPool && channelBase == 0x10009000u && sfnVuEncolar()) ? sfnVuWorker().vector() : std::vector<uint8_t>{};
                    chainBuf.clear();

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        src = translateAddress(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            chainBuf.insert(chainBuf.end(), base2 + src, base2 + src + chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    auto appendVifTagData = [&](uint32_t localTagAddr)
                    {
                        uint32_t tagPhys = 0u;
                        const bool tagScratch = isScratchpad(localTagAddr);
                        tagPhys = translateAddress(localTagAddr);

                        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
                        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        if (tagPhys + 16u > localMax)
                            return;

                        // CHCR.TTE sends the DMAtag's upper 64 bits to the channel before
                        // the tag payload. VIF chains use those bytes for two VIFcodes.
                        chainBuf.insert(chainBuf.end(), localBase + tagPhys + 8u, localBase + tagPhys + 16u);
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    int tagsProcessed = 0;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;
                    std::vector<SfnTagLog> &sfnTags = g_sfnVif1Tags;
                    // SFN diagnostico: el port lee toda la cadena al arrancar la DMA; la PS2 lee cada etiqueta al
                    // llegar a ella. Se guardan las etiquetas REF grandes y, en la siguiente cadena, se mira si el
                    // juego las cambio despues (es decir, si completaba la lista con la DMA en marcha).
                    static std::vector<std::pair<uint32_t, uint64_t>> s_sfnBigTags;
                    if (channelBase == 0x10009000u)
                    {
                        static int s_sfnTagChanged = 0, s_sfnTagSame = 0;
                        for (const auto &bt : s_sfnBigTags)
                        {
                            uint64_t now = 0;
                            std::memcpy(&now, m_rdram + bt.first, 8);
                            if (now != bt.second)
                            {
                                if (s_sfnTagChanged++ < 30)
                                    std::fprintf(stderr, "[sfn:tagmod] etiqueta en %08x cambio tras leerla: antes id=%u qwc=%u addr=%08x, ahora id=%u qwc=%u addr=%08x\n",
                                                 bt.first, static_cast<uint32_t>((bt.second >> 28) & 7u), static_cast<uint32_t>(bt.second & 0xFFFFu), static_cast<uint32_t>(bt.second >> 32),
                                                 static_cast<uint32_t>((now >> 28) & 7u), static_cast<uint32_t>(now & 0xFFFFu), static_cast<uint32_t>(now >> 32));
                            }
                            else if (s_sfnTagSame++ % 2000 == 0)
                                std::fprintf(stderr, "[sfn:tagmod] etiqueta en %08x sin cambios (%d veces)\n", bt.first, s_sfnTagSame);
                        }
                        s_sfnBigTags.clear();
                    }
                    if (channelBase == 0x10009000u) sfnTags.clear();
                    static std::vector<uint8_t> s_sfnSnap; static uint32_t s_sfnSnapAddr = 0; static int s_sfnSnapN = 0;
                    if (channelBase == 0x10009000u && !s_sfnSnap.empty() && s_sfnSnapN < 12)
                    {
                        // Compara el bloque grande de la cadena anterior con la memoria actual: si el juego lo escribio despues del arranque, cambia.
                        const uint32_t phys = s_sfnSnapAddr & 0x1FFFFFFu;
                        uint32_t first = 0xFFFFFFFFu, last = 0u, ndiff = 0u;
                        for (uint32_t i = 0; i < s_sfnSnap.size() && phys + i < PS2_RAM_SIZE; ++i)
                            if (m_rdram[phys + i] != s_sfnSnap[i]) { if (first == 0xFFFFFFFFu) first = i; last = i; ++ndiff; }
                        ++s_sfnSnapN;
                        std::fprintf(stderr, "[sfn:snap] bloque %08x (%zu bytes): %u bytes cambiaron tras el arranque, del %u al %u\n", s_sfnSnapAddr, s_sfnSnap.size(), ndiff, first, last);
                        s_sfnSnap.clear();
                    }

                    while (tagsProcessed < kMaxChainTags)
                    {
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        try
                        {
                            physTag = translateAddress(tagAddr);
                        }
                        catch (...)
                        {
                            break;
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                            break;

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        if (channelBase == 0x10009000u) sfnTags.push_back({currentTagAddr, id, tagQwc, static_cast<uint32_t>(tag >> 32), static_cast<uint32_t>(chainBuf.size())});
                        if (channelBase == 0x10009000u && !tagInSPR && tagQwc >= 1024u && s_sfnBigTags.size() < 8u)
                            s_sfnBigTags.emplace_back(physTag, tag);
                        if (channelBase == 0x10009000u && id == 3u && tagQwc >= 4096u && s_sfnSnap.empty() && s_sfnSnapN < 12)
                        {
                            const uint32_t phys = addr & 0x1FFFFFFu;
                            const uint32_t len = static_cast<uint32_t>(tagQwc) * 16u;
                            if (phys + len <= PS2_RAM_SIZE && (addr & 0x0C000000u) == 0u && addr >= 0x600000u && addr < 0x800000u)
                            { s_sfnSnap.assign(m_rdram + phys, m_rdram + phys + len); s_sfnSnapAddr = addr; }
                        }
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (transferTagData)
                            appendVifTagData(currentTagAddr);

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                            break;
                    }

                    {
                        static int s_sfnTagDump = 0;
                        if (channelBase == 0x10009000u && chainBuf.size() > 1000000u && kSfnDiag && s_sfnTagDump < 1)
                        {
                            ++s_sfnTagDump;
                            std::fprintf(stderr, "[sfn:tags] cadena VIF1 de %zu bytes, %zu etiquetas. Etiquetas con >= 64 QW o direccion con bit31:\n", chainBuf.size(), sfnTags.size());
                            for (size_t k = 0; k < sfnTags.size(); ++k)
                            {
                                const auto &t = sfnTags[k];
                                if (t.qwc >= 64u || (t.raw & 0x80000000u) || k < 12u)
                                    std::fprintf(stderr, "[sfn:tags] #%zu en=%08x id=%u qwc=%u addr=%08x buf=%u\n", k, t.at, t.id, t.qwc, t.raw, t.bufPos);
                            }
                        }
                        static uint64_t s_sfnVb = 0, s_sfnVn = 0, s_sfnGb = 0, s_sfnGn = 0; static auto s_sfnVt = std::chrono::steady_clock::now();
                        if (channelBase == 0x10009000u) { s_sfnVb += chainBuf.size(); ++s_sfnVn; } else if (channelBase == 0x1000A000u) { s_sfnGb += chainBuf.size(); ++s_sfnGn; }
                        if (kSfnDiag && std::chrono::steady_clock::now() - s_sfnVt > std::chrono::seconds(5))
                        {
                            s_sfnVt = std::chrono::steady_clock::now();
                            std::cerr << "[sfn:dmasum] vif1 n=" << s_sfnVn << " KB=" << (s_sfnVb >> 10) << " gif n=" << s_sfnGn << " KB=" << (s_sfnGb >> 10) << std::endl;
                            s_sfnVb = s_sfnVn = s_sfnGb = s_sfnGn = 0;
                        }
                        static int s_sfnCh = 0;
                        if (kSfnDiag && channelBase == 0x10009000u && s_sfnCh++ < 400)
                            std::cerr << "[sfn:chain] vif1 tags=" << tagsProcessed << " bytes=" << chainBuf.size() << " fin=0x" << std::hex << tagAddr << " asp=" << asp << std::dec << std::endl;
                    }
                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (!chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode != 0u)
        return false;

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    try
    {
        mainOffset = translateAddress(originalMadr);
    }
    catch (const std::exception &)
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    {
        static int s_n = 0;
        if (fromScratchpad && mainOffset < 0x1FF6E00u && mainOffset + byteCount > 0x1FF6600u && s_n++ < 20)
            std::fprintf(stderr, "[sfn:machaca] DMA fromSPR madr=0x%x bytes=%u sadr=0x%x\n", mainOffset, byteCount, originalSadr);
    }
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    uint32_t dstat = m_ioRegisters.count(kDStat) ? m_ioRegisters[kDStat] : 0u;
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

void PS2Memory::processPendingTransfers()
{
    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
    }

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    const bool hadVif1 = !m_pendingVif1Transfers.empty();
    for (auto &p : m_pendingVif1Transfers)
    {
        if (!p.chainData.empty())
        {
            if (sfnVuEncolar())
                sfnVuPushVif1(this, std::move(p.chainData)); // SFN: al hilo del VU1, sin copiar
            else
                processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif1Transfers.clear();

    if (m_gifArbiter)
    {
        if (sfnVuEncolar())
        {
            // SFN: el arbitro solo se toca desde el hilo del VU1; el vaciado va en la cola, en el mismo punto.
            SfnVuJob job;
            job.tipo = SfnVuJob::Tipo::Drain;
            job.arbiter = m_gifArbiter;
            sfnVuWorker().push(this, std::move(job));
        }
        else
            m_gifArbiter->drain();
    }

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;
    if (!sfn60::t_captura)
        sfnJunto::soltar(); // SFN 22-11: lo juntado va antes
    {
        static uint64_t s_sfnF = 0;
        if ((++s_sfnF % 200u) == 1u)
            std::cerr << "[sfn:p3] vaciado #" << s_sfnF << " paquetes=" << m_path3MaskedFifo.size() << std::endl;
    }

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
        {
            if (sfn60::t_captura) // SFN 22-11: en la captura de la via B, en su orden
                sfn60::guardar(static_cast<uint8_t>(GifPathId::Path3), packet.data(), static_cast<uint32_t>(packet.size()), drainImmediately && &packet == &m_path3MaskedFifo.back(), false);
            else
                emit(packet.data(), static_cast<uint32_t>(packet.size()));
        }
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}
// SFN: entrega directa al hilo del GS (la fija ps2_runtime.cpp en modo asincrono).
void (*g_sfnGifDirect)(const uint8_t *, uint32_t) = nullptr;

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;
    {
        // SFN diagnostico 22-11 (sfn_60_copia_diag.txt): de donde llega la copia final a pantalla (FRAME fbp 0x68).
        static const bool s_diag = [] { FILE *f = std::fopen("sfn_60_copia_diag.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        static uint32_t s_n = 0;
        if (s_diag && s_n < 40u && !sfn60::t_repro && sfn60::tieneCopiaFinal(data, sizeBytes))
            std::fprintf(stderr, "[sfn:60copia] #%u camino=%u bytes=%u hiloVU1=%d encolar=%d captura=%d drain=%d lectura=%u\n", ++s_n, static_cast<uint32_t>(pathId), sizeBytes,
                         t_sfnVuWorker ? 1 : 0, sfnVuEncolar() ? 1 : 0, sfn60::t_captura ? 1 : 0, drainImmediately ? 1 : 0, g_sfnLecturaMando.load(std::memory_order_relaxed));
    }
    if (sfnVuEncolar())
    {
        // SFN: desde el hilo del juego, a la cola del hilo del VU1 (mismo orden respecto al dibujo del VU1).
        SfnVuJob job;
        job.tipo = SfnVuJob::Tipo::Gif;
        job.path = pathId;
        job.drainImmediately = drainImmediately;
        job.path2DirectHl = path2DirectHl;
        job.datos = sfnVuWorker().vector();
        job.datos.assign(data, data + sizeBytes);
        sfnVuWorker().push(this, std::move(job));
        return;
    }
    {
        // SFN diagnostico (7-11): durante el listado de primitivas con traza de pixel, cada paquete GIF en el orden en
        // que va al GS: camino y los registros FRAME/ZBUF/ALPHA/PRIM que pone (listado_paquetes.txt).
        extern std::atomic<bool> g_sfnPixOn;
        if (g_sfnPixOn.load(std::memory_order_relaxed))
            if (FILE *f = std::fopen("listado_paquetes.txt", "a"))
            {
                std::fprintf(f, "PATH%u bytes=%u m3=%d:", static_cast<uint32_t>(pathId), sizeBytes, m_path3Masked ? 1 : 0);
                uint32_t o = 0, prims = 0;
                while (o + 16u <= sizeBytes)
                {
                    uint64_t tag = 0, regs = 0;
                    std::memcpy(&tag, data + o, 8);
                    std::memcpy(&regs, data + o + 8, 8);
                    o += 16u;
                    const uint32_t nloop = static_cast<uint32_t>(tag & 0x7FFFu), flg = static_cast<uint32_t>((tag >> 58) & 3u);
                    uint32_t nreg = static_cast<uint32_t>((tag >> 60) & 0xFu);
                    if (nreg == 0u) nreg = 16u;
                    if ((tag >> 46) & 1u)
                        std::fprintf(f, " pre=%llx", (unsigned long long)((tag >> 47) & 0x7FFu));
                    if (flg == 0u)
                    {
                        for (uint32_t l = 0; l < nloop && o + 16u <= sizeBytes; ++l)
                            for (uint32_t r = 0; r < nreg && o + 16u <= sizeBytes; ++r, o += 16u)
                            {
                                const uint32_t reg = static_cast<uint32_t>((regs >> (r * 4u)) & 0xFu);
                                uint64_t lo = 0, hi = 0;
                                std::memcpy(&lo, data + o, 8);
                                std::memcpy(&hi, data + o + 8, 8);
                                if (reg == 0xEu)
                                {
                                    const uint32_t a = static_cast<uint32_t>(hi & 0xFFu);
                                    if (a == 0x42u || a == 0x43u || a == 0x4Cu || a == 0x4Du || a == 0x4Eu || a == 0x4Fu || a == 0x1Au || a == 0x1Bu || a == 0x00u)
                                        std::fprintf(f, " %02x=%llx", a, (unsigned long long)lo);
                                }
                                else if (reg == 0x5u || reg == 0xDu || reg == 0x4u || reg == 0xCu)
                                    ++prims;
                            }
                    }
                    else if (flg == 1u)
                        o += ((nloop * nreg) + 1u) / 2u * 16u;
                    else
                        o += nloop * 16u;
                    if ((tag >> 15) & 1u)
                        break; // EOP
                }
                std::fprintf(f, " vertices=%u\n", prims);
                std::fclose(f);
            }
    }
    {
        // SFN diagnostico (sfn_texlog.txt): de que camino llegan las subidas a la ranura de texturas 0x3CF8/0x3DF8
        // y cuantos paquetes del VU1 (PATH1) salen entre ellas.
        static const bool s_on = [] { FILE *f = std::fopen("sfn_texlog.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        static uint32_t s_path1 = 0, s_n = 0;
        if (s_on && s_n < 80u)
        {
            if (pathId == GifPathId::Path1)
                ++s_path1;
            for (uint32_t o = 0; o + 16u <= sizeBytes && o < 512u; o += 16u)
            {
                uint64_t lo = 0, hi = 0;
                std::memcpy(&lo, data + o, 8);
                std::memcpy(&hi, data + o + 8, 8);
                if ((hi & 0xFFull) != 0x50ull || (hi >> 8) != 0ull)
                    continue;
                const uint32_t dbp = static_cast<uint32_t>((lo >> 32) & 0x3FFFu);
                if (dbp == 0x3cf8u || dbp == 0x3df8u)
                {
                    ++s_n;
                    std::fprintf(stderr, "[sfn:camino] subida dbp=0x%x por PATH%d (paquetes PATH1 desde la anterior: %u, path3 enmascarado=%d)\n",
                                 dbp, static_cast<int>(pathId) + (static_cast<int>(GifPathId::Path1) == 0 ? 1 : 0), s_path1, m_path3Masked ? 1 : 0);
                    s_path1 = 0;
                }
            }
        }
    }

    if (pathId == GifPathId::Path3 && !sfn60::t_repro)
    {
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            static uint64_t s_sfnQ = 0;
            if ((++s_sfnQ % 200u) == 1u)
                std::cerr << "[sfn:p3] encolado con PATH3 enmascarado #" << s_sfnQ << " cola=" << m_path3MaskedFifo.size() << " bytes=" << sizeBytes << std::endl;
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (sfn60::t_captura) // SFN 22-11 (60 dibujados, via B): se guarda; se manda al acabar la lista (despues de
                          // PATH3 enmascarado, que va a su cola como siempre)
    {
        sfn60::guardar(static_cast<uint8_t>(pathId), data, sizeBytes, drainImmediately, path2DirectHl);
        return;
    }

    // SFN: si el arbitro no tiene nada pendiente y el paquete se procesa ya, el orden no puede cambiar: se pasa
    // directamente al hilo del GS (sin la copia y la reserva de memoria del arbitro).
    if (m_gifArbiter && drainImmediately && g_sfnGifDirect && m_gifArbiter->empty())
    {
        // SFN 22-11: en el hilo del VU1 se juntan (ver sfnJunto)
        if (t_sfnVuWorker && !sfn60::t_repro && !path2DirectHl && (pathId == GifPathId::Path1 || pathId == GifPathId::Path2) &&
            sfnJunto::cfg().on && sfnJunto::limpio(data, sizeBytes))
        {
            if (sfnJunto::t_buf.size() + sizeBytes > sfnJunto::cfg().tope)
                sfnJunto::soltar();
            sfnJunto::t_buf.insert(sfnJunto::t_buf.end(), data, data + sizeBytes);
            ++sfnJunto::t_paq;
            return;
        }
        sfnJunto::soltar();
        g_sfnGifDirect(data, sizeBytes);
        return;
    }
    sfnJunto::soltar();

    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    sfnVuWaitIdleMotivo(3u, 0u); // SFN: este atajo habla con el GS directamente; antes debe salir lo que hay en la cola del VU1
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    sfnVuWaitIdleMotivo(4u, 0u); // SFN: como arriba
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    // SFN: si el juego mira el estado de DMA, VIF o GIF, la cadena del VIF1 diferida se envia antes (ver arriba).
    if (g_sfnVifDif.activo && ((address >= 0x10008000u && address < 0x1000F000u) || (address >= 0x10003000u && address < 0x10004000u)))
        sfnVifDiferidoVaciar(0u);
    // SFN: las lecturas de los registros GIF/VIF1 no esperan al hilo del VU1: salen de m_ioRegisters, que solo escribe
    // el hilo del juego, salvo el bit M3P de GIF_STAT (mascara de PATH3, se lee tal como este). El juego los lee unas
    // 3 veces por fotograma (sceGsSyncPath); esperar ahi anulaba el paralelismo, igual que pasaria esperando al GS.
    // Con sfn_mtvu_sync_stat.txt se vuelve a esperar en cada lectura (para comparar).
    static const bool s_syncStat = [] { FILE *f = std::fopen("sfn_mtvu_sync_stat.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (s_syncStat && ((address >= 0x10003000u && address < 0x10003100u) || (address >= 0x10003C00u && address < 0x10003E00u)))
        sfnVuWaitIdleMotivo(5u, address);
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        const EeTimer &timer = m_eeTimers[timerIndex];
        if (timerOffset == kEeTimerCountOffset) ++g_sfnTmrRd[timerIndex & 3u];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = m_ioRegisters[address];
            break;
        case 0x10002010:
            val = m_ioRegisters[address] & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = m_ioRegisters[address];
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
