#include "ps2_runtime.h"
#include "ps2x/iop/spu2_audio.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"
#include "sfn_gamedata.h" // SFN (17-11): modo release (sin volcados ni teclas de diagnostico)

#include <cfenv>
#include <xmmintrin.h>
#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <chrono>
uint64_t g_sfnTVu0 = 0, g_sfnNVu0 = 0, g_sfnTVu1 = 0, g_sfnNVu1 = 0, g_sfnTGif = 0;
volatile uint32_t g_sfnCurPc = 0;
std::atomic<uint32_t> g_sfnWinFrame{0};
// SFN: mediciones de tiempo de diagnostico ([sfn:gst], [sfn:ms]...). Cada una lee el reloj y en los caminos
// calientes costaban ~5% del hilo del juego: solo se hacen con sfn_tiempos.txt.
extern const bool g_sfnTiempos = [] { FILE *f = std::fopen("sfn_tiempos.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
std::atomic<uint32_t> g_sfnTexSnap{0}; // F10: el GS vuelca las texturas en uso (gs_cpu_backend.cpp)
// SFN: variantes de CVT.W.S para comparar (0 = la normal: trunca y satura como PCSX2).
//   sfn_cvt_viejo.txt -> 1. sfn_cvt_modo.txt con un numero:
//   1 redondea, desbordes a 0x80000000 (lo de antes)   2 trunca, desbordes a 0x80000000
//   3 redondea y satura como PCSX2                      4 la normal, contando desbordes en el log
int g_sfnCvtModo = []
{
    int m = 0;
    if (FILE *f = std::fopen("sfn_cvt_viejo.txt", "r"))
    {
        std::fclose(f);
        m = 1;
    }
    if (FILE *f = std::fopen("sfn_cvt_modo.txt", "r"))
    {
        if (std::fscanf(f, "%d", &m) != 1)
            m = 0;
        std::fclose(f);
    }
    if (m != 0)
        std::fprintf(stderr, "[sfn:cvt] modo %d\n", m);
    return m;
}();

void sfnCvtNotar(void *ret);          // sfn_profiler.cpp
bool sfnCvtRedondearAqui(void *ret);  // sfn_profiler.cpp
int32_t ps2_cvt_w_s_modo(float a)
{
    uint32_t bits;
    std::memcpy(&bits, &a, sizeof(bits));
    const bool cabe = (bits & 0x7F800000u) <= 0x4E800000u;
    const bool neg = (bits & 0x80000000u) != 0u;
    switch (g_sfnCvtModo)
    {
    case 5: // la normal, anotando donde truncar y redondear dan distinto (F9 guarda tramos)
        if (!cabe)
            return neg ? INT32_MIN : INT32_MAX;
        if (static_cast<int32_t>(a) != static_cast<int32_t>(nearbyintf(a)))
            sfnCvtNotar(__builtin_return_address(0));
        return static_cast<int32_t>(a);
    case 6: // redondea solo en las funciones de sfn_cvt_redondear.txt
        if (!cabe)
            return neg ? INT32_MIN : INT32_MAX;
        return sfnCvtRedondearAqui(__builtin_return_address(0)) ? static_cast<int32_t>(nearbyintf(a)) : static_cast<int32_t>(a);
    case 1:
    {
        if (!cabe)
            return INT32_MIN;
        const float r = nearbyintf(a);
        return (r >= 2147483648.0f || r < -2147483648.0f) ? INT32_MIN : static_cast<int32_t>(r);
    }
    case 2:
        return cabe ? static_cast<int32_t>(a) : INT32_MIN;
    case 3:
    {
        if (!cabe)
            return neg ? INT32_MIN : INT32_MAX;
        const float r = nearbyintf(a);
        if (r >= 2147483648.0f)
            return INT32_MAX;
        return r < -2147483648.0f ? INT32_MIN : static_cast<int32_t>(r);
    }
    default:
    {
        if (!cabe)
        {
            static std::atomic<uint32_t> s_pos{0}, s_negN{0};
            const uint32_t n = neg ? ++s_negN : ++s_pos;
            if (n <= 10u || (n % 10000u) == 0u)
                std::fprintf(stderr, "[sfn:cvt] desborde %s n=%u valor=%08x\n", neg ? "negativo" : "positivo", n, bits);
            return neg ? INT32_MIN : INT32_MAX;
        }
        // Tambien cuenta cuando truncar y redondear dan distinto (cuantas veces importa la diferencia).
        static std::atomic<uint64_t> s_dif{0}, s_tot{0};
        ++s_tot;
        if (static_cast<int32_t>(a) != static_cast<int32_t>(nearbyintf(a)))
            ++s_dif;
        if ((s_tot.load() & 0xFFFFFu) == 0u)
            std::fprintf(stderr, "[sfn:cvt] truncar!=redondear en %llu de %llu\n",
                         static_cast<unsigned long long>(s_dif.load()), static_cast<unsigned long long>(s_tot.load()));
        return static_cast<int32_t>(a);
    }
    }
}
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey); // user32 (sin windows.h: choca con raylib)
void sfnPerfilRegistrarHilo(const char *nombre); // sfn_profiler.cpp
namespace vu1rec { extern bool g_vuDaz; }          // ps2_vu1_rec.cpp

// SFN: hilo del GS. Los paquetes GIF (ya ordenados por el arbitro) se copian a una cola y los procesa un
// hilo aparte, de modo que el dibujo por software se solapa con el EE y el VU1. Quien lea o escriba estado
// del GS desde el hilo del juego debe llamar antes a sfnGsWaitIdle(). Con sfn_gs_sync.txt en la carpeta de
// trabajo se vuelve al modo sincrono.
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include "runtime/gs/gs_gpu_backend.h" // SFN: GS en GPU (sfnGsAvisarLibre, sfnGsGpuCrearContexto)
// SFN 23-11: imagen ampliada directa (gs_gpu_backend.cpp, AltaGpu)
bool sfnGsAltaDirecta();
bool sfnGsAltaGpuInfo(uint64_t serieConocida, uint32_t &ancho, uint32_t &alto, uint32_t &escala, uint32_t &fbp, uint64_t &serie);
uint64_t sfnGsAltaGpuCopiar(unsigned int texId, uint32_t texW, uint32_t texH);
#include "sfn_options.h"               // SFN: opciones de PC, lanzador y presentacion
namespace
{
    class SfnGsWorker
    {
    public:
        using Fn = std::function<void(const uint8_t *, uint32_t)>;

        void start(Fn fn)
        {
            m_fn = std::move(fn);
            m_started = true;
            std::thread([this] { sfnPerfilRegistrarHilo("GS"); loop(); }).detach();
        }

        // SFN diagnostico: tiempo que el hilo del juego pasa esperando al GS (cola llena / esperas a que acabe).
        std::atomic<uint64_t> m_esperaColaNs{0}, m_esperaIdleNs{0}, m_esperaIdleN{0};
        void informarEsperas()
        {
            static auto s_t0 = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            if (now - s_t0 >= std::chrono::seconds(5))
            {
                s_t0 = now;
                std::fprintf(stderr, "[sfn:cola] max=%zu paquetes, retraso max=%.0f ms\n", m_maxCola, m_maxEdadMs);
                m_maxCola = 0;
                m_maxEdadMs = 0.0;
                std::fprintf(stderr, "[sfn:espera] cola=%llums idle=%llums (%llu veces)\n",
                             static_cast<unsigned long long>(m_esperaColaNs.exchange(0) / 1000000u),
                             static_cast<unsigned long long>(m_esperaIdleNs.exchange(0) / 1000000u),
                             static_cast<unsigned long long>(m_esperaIdleN.exchange(0)));
            }
        }

        // SFN: se llama una vez por paquete (decenas de miles por segundo desde el hilo del VU1): un solo cerrojo,
        // una sola lectura del reloj y solo se despierta al hilo del GS si esta dormido (perfil: ~10% del hilo del
        // VU1 se iba aqui en cerrojos, relojes y avisos).
        void push(const uint8_t *data, uint32_t size)
        {
            bool avisar;
            {
                std::unique_lock<std::mutex> l(m_m);
                // Freno: si el GS va muy por detras, el juego espera.
                if (m_q.size() >= kMaxQueued)
                {
                    const auto t0 = std::chrono::steady_clock::now();
                    m_space.wait(l, [this] { return m_q.size() < kMaxQueued; });
                    const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                    m_esperaColaNs += ns;
                    if (ns >= 60000000ull) // SFN diagnostico (13-11): parones
                        std::fprintf(stderr, "[sfn:atasco] el VU1 espera a la cola del GS %llu ms\n", static_cast<unsigned long long>(ns / 1000000u));
                }
                const auto ahora = std::chrono::steady_clock::now();
                m_maxCola = std::max<size_t>(m_maxCola, m_q.size());
                if (!m_q.empty())
                    m_maxEdadMs = std::max<double>(m_maxEdadMs, std::chrono::duration<double, std::milli>(ahora - m_tiempos.front()).count());
                if ((++m_nPush & 255u) == 0u)
                    informarEsperas();
                std::vector<uint8_t> v;
                if (!m_pool.empty())
                {
                    v = std::move(m_pool.back());
                    m_pool.pop_back();
                }
                v.assign(data, data + size);
                m_q.push_back(std::move(v));
                m_tiempos.push_back(ahora);
                avisar = m_gsDuerme;
            }
            if (avisar)
                m_cv.notify_one();
        }

        void waitIdle()
        {
            if (!m_started)
                return;
            std::unique_lock<std::mutex> l(m_m);
            if (sfnGsGpuPedido())
            {
                // Con el GS en GPU, ademas de vaciar la cola hay que traer la VRAM de la GPU.
                m_pedirSync = true;
                m_cv.notify_one();
            }
            else if (m_q.empty() && !m_busy)
                return;
            const auto t0 = std::chrono::steady_clock::now();
            m_idle.wait(l, [this] { return m_q.empty() && !m_busy && !m_pedirSync; });
            m_esperaIdleNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            ++m_esperaIdleN;
        }

    private:
        static constexpr size_t kMaxQueued = 8192u;

        void loop()
        {
            for (;;)
            {
                std::vector<uint8_t> v;
                bool hay = false;
                {
                    std::unique_lock<std::mutex> l(m_m);
                    m_gsDuerme = true;
                    m_cv.wait(l, [this] { return !m_q.empty() || m_pedirSync; });
                    m_gsDuerme = false;
                    if (!m_q.empty())
                    {
                        v = std::move(m_q.front());
                        m_q.pop_front();
                        m_tiempos.pop_front();
                        hay = true;
                    }
                    m_busy = true;
                }
                if (hay)
                {
                    m_space.notify_one();
                    const auto a0 = std::chrono::steady_clock::now();
                    m_fn(v.data(), static_cast<uint32_t>(v.size()));
                    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - a0).count();
                    if (ms >= 60) // SFN diagnostico (13-11): parones
                        std::fprintf(stderr, "[sfn:atasco] el GS tarda %lld ms en un paquete de %zu bytes\n", ms, v.size());
                }
                // SFN: con la cola vacia, el GS en GPU (si lo hay) pone al dia la copia de la VRAM de la CPU.
                bool vacia, pedido;
                {
                    std::lock_guard<std::mutex> l(m_m);
                    vacia = m_q.empty();
                    pedido = vacia && m_pedirSync;
                }
                if (vacia)
                    sfnGsAvisarLibre(pedido);
                {
                    std::lock_guard<std::mutex> l(m_m);
                    m_busy = false;
                    if (pedido)
                        m_pedirSync = false;
                    if (hay && m_pool.size() < 256u)
                        m_pool.push_back(std::move(v));
                    if (m_q.empty())
                        m_idle.notify_all();
                }
            }
        }

        Fn m_fn;
        bool m_started = false;
        bool m_busy = false;
        bool m_pedirSync = false; // SFN: alguien espera a que el GS en GPU deje la VRAM de la CPU al dia
        bool m_gsDuerme = false;  // SFN: el hilo del GS espera en m_cv (solo entonces hay que avisarle)
        uint32_t m_nPush = 0;
        std::mutex m_m;
        std::condition_variable m_cv, m_idle, m_space;
        std::deque<std::vector<uint8_t>> m_q;
        std::deque<std::chrono::steady_clock::time_point> m_tiempos; // cuando entro cada paquete
        size_t m_maxCola = 0;
        double m_maxEdadMs = 0.0;
        std::vector<std::vector<uint8_t>> m_pool;
    };

    SfnGsWorker &sfnGsWorker()
    {
        static SfnGsWorker worker;
        return worker;
    }

    bool sfnGsAsync()
    {
        static const bool async = []
        {
            FILE *f = std::fopen("sfn_gs_sync.txt", "r");
            if (f)
                std::fclose(f);
            return f == nullptr;
        }();
        return async;
    }
}

#ifdef SFN_PGO_GEN
// SFN: compilacion instrumentada para PGO (CMake -DSFN_PGO=gen): el perfil se guarda cada 15 s, porque las pruebas
// terminan matando el proceso y el guardado normal (al salir) no llegaria a hacerse.
extern "C" int __llvm_profile_write_file(void);
static const bool s_sfnPgoVolcado = []
{
    std::thread([]
                {
                    for (;;)
                    {
                        std::this_thread::sleep_for(std::chrono::seconds(15));
                        __llvm_profile_write_file();
                    }
                })
        .detach();
    return true;
}();
#endif

void sfnVuWaitIdle();                  // ps2_memory.cpp: espera a que el hilo del VU1 vacie su cola
extern thread_local bool t_sfnVuWorker; // ps2_memory.cpp: true en el hilo del VU1
void sfnGsWaitIdle()
{
    sfnVuWaitIdle(); // primero lo que el VU1 tenga pendiente de mandar al GS
    if (sfnGsAsync())
        sfnGsWorker().waitIdle();
}

// SFN: modo sin ventana (sfn_headless.txt) para pruebas automaticas: no se crea ventana ni contexto OpenGL
// (sin monitor, raylib falla al crearlos). Con sfn_capturas.txt guarda la imagen mostrada en BMP.
static bool sfnHeadless()
{
    static const bool headless = []
    {
        FILE *f = std::fopen("sfn_headless.txt", "r");
        if (f)
            std::fclose(f);
        return f != nullptr;
    }();
    return headless;
}

// SFN diagnostico: vuelca la RAM principal y la memoria de datos del VU1 (detector de Max gigante).
static PS2Runtime *g_sfnDumpRuntime = nullptr;
void sfnGiantDump(const char *tag)
{
    if (!g_sfnDumpRuntime)
        return;
    char name[64];
    std::snprintf(name, sizeof name, "volcado_%s_ram.bin", tag);
    if (FILE *f = std::fopen(name, "wb"))
    {
        std::fwrite(g_sfnDumpRuntime->memory().getRDRAM(), 1, PS2_RAM_SIZE, f);
        std::fclose(f);
    }
    std::snprintf(name, sizeof name, "volcado_%s_vu1.bin", tag);
    if (FILE *f = std::fopen(name, "wb"))
    {
        std::fwrite(g_sfnDumpRuntime->memory().getVU1Data(), 1, PS2_VU1_DATA_SIZE, f);
        std::fclose(f);
    }
    std::fprintf(stderr, "[sfn:gigante] volcado %s\n", tag);
}

static void sfnWriteBmp(const char *name, const uint8_t *rgba, uint32_t w, uint32_t h)
{
    FILE *f = std::fopen(name, "wb");
    if (!f)
        return;
    const uint32_t row = (w * 3u + 3u) & ~3u;
    const uint32_t dataSize = row * h, fileSize = 54u + dataSize;
    uint8_t hd[54] = {'B', 'M'};
    auto put32 = [&](int o, uint32_t v) { hd[o] = v & 0xFFu; hd[o + 1] = (v >> 8) & 0xFFu; hd[o + 2] = (v >> 16) & 0xFFu; hd[o + 3] = (v >> 24) & 0xFFu; };
    put32(2, fileSize);
    put32(10, 54u);
    put32(14, 40u);
    put32(18, w);
    put32(22, h);
    hd[26] = 1;
    hd[28] = 24;
    put32(34, dataSize);
    std::fwrite(hd, 1, 54, f);
    std::vector<uint8_t> line(row, 0u);
    for (uint32_t y = h; y-- > 0u;)
    {
        for (uint32_t x = 0; x < w; ++x)
        {
            const uint8_t *p = rgba + (static_cast<size_t>(y) * w + x) * 4u;
            line[x * 3u] = p[2];
            line[x * 3u + 1u] = p[1];
            line[x * 3u + 2u] = p[0];
        }
        std::fwrite(line.data(), 1, line.size(), f);
    }
    std::fclose(f);
}
// SFN: guarda en vu1code_*.bin cada imagen del microcodigo del VU1 (16 KB) sin traduccion exacta, para traducirla despues. La
// llama ps2_vu1_rec.cpp al cambiar el microcodigo. Hasta el 19-12 habia un censo en cada MSCAL (resumen de los 16 KB en cada
// cambio, mapa y reloj): 1-2 ms por fotograma del hilo del VU1 solo para diagnostico.
#include <map>
#include <cstdio>
void sfnVu1GuardarImagen(const uint8_t *code)
{
    static std::map<uint32_t, int> dumped;
    if (sfnModoRelease() || dumped.size() >= 400u) // 17-11: no en la version publicada
        return;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 0x4000u; ++i) { h ^= code[i]; h *= 16777619u; }
    if (!dumped.emplace(h, 1).second)
        return;
    char name[64];
    std::snprintf(name, sizeof(name), "vu1code_%08x.bin", h);
    if (FILE *f = std::fopen(name, "wb")) { std::fwrite(code, 1, 0x4000u, f); std::fclose(f); }
    std::cerr << "[sfn:vu1] imagen de microcodigo sin traduccion exacta " << name << std::endl;
}
#include <sstream>

uint32_t g_sfnProfPc[8192];
uint32_t g_sfnProfCnt[8192];
std::atomic<bool> g_sfnProfOn{false};

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// SFN: reproductor de videos del PC (sfn_movie.cpp). Si devuelve true, se muestra su fotograma RGBA.
bool (*g_sfnMovieFrameHook)(const uint8_t **px, uint32_t *w, uint32_t *h, uint64_t *seq) = nullptr;
int (*g_sfnMovieAudioPull)(int16_t *out, int frames) = nullptr;
uint32_t g_sfnMovieAudioRate = 0u;
static void sfnMovieAudioCallback(void *buffer, unsigned int frames)
{
    int16_t *o = static_cast<int16_t *>(buffer);
    const int got = g_sfnMovieAudioPull ? g_sfnMovieAudioPull(o, static_cast<int>(frames)) : 0;
    if (got < static_cast<int>(frames))
        std::memset(o + static_cast<size_t>(got) * 2u, 0, (static_cast<size_t>(frames) - static_cast<size_t>(got)) * 4u);
}

// SFN diagnostico: cuanto tarda la tarjeta en terminar cada fotograma de la ventana desde que se envia (con el GS en
// GPU muy cargado, los fotogramas de la ventana esperan su turno y la imagen llega tarde).
using SfnGlProc = void (*)(void);
extern "C" SfnGlProc glfwGetProcAddress(const char *nombre);
static void sfnVentanaGlFinish()
{
    static auto fin = reinterpret_cast<void(__stdcall *)(void)>(glfwGetProcAddress("glFinish"));
    if (fin)
        fin();
}
static void sfnMedirLatenciaVentana()
{
    using GLsync = void *;
    static auto fence = reinterpret_cast<GLsync(__stdcall *)(unsigned, unsigned)>(glfwGetProcAddress("glFenceSync"));
    static auto esperar = reinterpret_cast<unsigned(__stdcall *)(GLsync, unsigned, unsigned long long)>(glfwGetProcAddress("glClientWaitSync"));
    static auto borrar = reinterpret_cast<void(__stdcall *)(GLsync)>(glfwGetProcAddress("glDeleteSync"));
    if (!fence || !esperar || !borrar)
        return;
    struct Pendiente { GLsync valla; std::chrono::steady_clock::time_point t; };
    static std::deque<Pendiente> s_pend;
    static double s_suma = 0.0, s_max = 0.0;
    static uint32_t s_n = 0;
    static auto s_t0 = std::chrono::steady_clock::now();
    const auto ahora = std::chrono::steady_clock::now();
    while (!s_pend.empty() && esperar(s_pend.front().valla, 0u, 0ull) != 0x911Bu) // GL_TIMEOUT_EXPIRED
    {
        const double ms = std::chrono::duration<double, std::milli>(ahora - s_pend.front().t).count();
        s_suma += ms;
        s_max = std::max(s_max, ms);
        ++s_n;
        borrar(s_pend.front().valla);
        s_pend.pop_front();
    }
    if (s_pend.size() < 64u)
        s_pend.push_back({fence(0x9117u, 0u), ahora}); // GL_SYNC_GPU_COMMANDS_COMPLETE
    if (ahora - s_t0 >= std::chrono::seconds(5))
    {
        std::fprintf(stderr, "[sfn:latencia-ventana] media=%.0f ms max=%.0f ms pendientes=%zu\n", s_n ? s_suma / s_n : 0.0, s_max, s_pend.size());
        s_suma = s_max = 0.0;
        s_n = 0;
        s_t0 = ahora;
    }
}

void sfnPadMuestrearVentana(); // ps2_pad.cpp
static uint32_t g_sfnDisplayFbp = 0u; // SFN: buffer de la ultima imagen mostrada (para la resolucion interna)
static bool g_sfnVentanaEnAlta = false; // SFN 23-11: el ultimo refresco mostro la imagen ampliada y es reciente (UploadFrame)
static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight, bool &nueva)
{
    nueva = false;
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    // SFN 23-11 (rendimiento): mientras la ventana muestra la imagen ampliada del GS en GPU (resolucion interna), la
    // nativa no se ve: solo hacen falta su tamano y su fbp para seguir eligiendo la ampliada. Entonces se convierte una
    // vez cada 4 vsyncs en vez de en cada uno (era ~0,2 nucleos del hilo de la ventana y cogia el cerrojo del GS).
    // sfn_ventana_nativa_siempre.txt: en cada vsync (antes); sfn_ventana_nativa_cada.txt con N cambia el 4.
    static const uint64_t s_cadaNativa = []
    {
        if (FILE *f = std::fopen("sfn_ventana_nativa_siempre.txt", "r")) { std::fclose(f); return 1ull; }
        int n = 4;
        if (FILE *f = std::fopen("sfn_ventana_nativa_cada.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 4; std::fclose(f); }
        return static_cast<uint64_t>(std::clamp(n, 1, 8));
    }();
    if (g_sfnVentanaEnAlta && s_hasUploadedFrame && s_hasLatchedInitialFrame && currentTick != s_lastPresentationTick &&
        currentTick - s_lastPresentationTick < s_cadaNativa)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLACK); // SFN 27-12: era MAGENTA
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    g_sfnDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    {
        // SFN: imagen distinta de la anterior (para los 60 fps interpolados): huella de una muestra de pixeles.
        static uint64_t s_huella = 0;
        uint64_t h = 1469598103934665603ull;
        const uint32_t *p32 = reinterpret_cast<const uint32_t *>(s_uploadBuffer.data());
        for (size_t i = 0, n = s_uploadBuffer.size() / 4u; i < n; i += 7u)
            h = (h ^ p32[i]) * 1099511628211ull;
        nueva = h != s_huella;
        s_huella = h;
    }
    {
        // SFN diagnostico (sfn_lag.txt): hora a la que la imagen empieza o deja de desplazarse en horizontal (la camara
        // sigue al personaje), para medir el retraso entre el mando y la pantalla.
        static const bool s_lag = [] { FILE *f = std::fopen("sfn_lag.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        static std::vector<uint8_t> s_prev;
        static bool s_mueve = false;
        if (s_lag && nueva && width >= 400u && height >= 300u)
        {
            auto lum = [&](const std::vector<uint8_t> &img, uint32_t x, uint32_t y) { return static_cast<int>(img[(static_cast<size_t>(y) * FB_WIDTH + x) * 4u + 1u]); };
            if (!s_prev.empty())
            {
                int mejorS = 0;
                long mejor = -1, cero = 0;
                for (int s = -8; s <= 8; ++s)
                {
                    long sad = 0;
                    for (uint32_t y : {120u, 200u, 280u})
                        for (uint32_t x = 100; x < 400; x += 2)
                            sad += std::abs(lum(s_uploadBuffer, x, y) - lum(s_prev, static_cast<uint32_t>(static_cast<int>(x) + s), y));
                    if (s == 0)
                        cero = sad;
                    if (mejor < 0 || sad < mejor)
                    {
                        mejor = sad;
                        mejorS = s;
                    }
                }
                const bool mueve = mejorS != 0 && mejor < cero * 7 / 10;
                if (mueve != s_mueve)
                    std::fprintf(stderr, "[sfn:lag] camara %s (desplazamiento %d) t=%.3f\n", mueve ? "se mueve" : "quieta", mejorS,
                                 std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
                s_mueve = mueve;
            }
            s_prev = s_uploadBuffer;
        }
    }
    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

// SFN (8-11): ciclos maximos de un microprograma del VU1 por MSCAL/MSCNT (proteccion contra bucles infinitos).
// En las plataformas de Greensleeves un programa (pc0=0x328) pasa de 65536: sin limite dura 2,8 millones de ciclos
// (unos 19 ms del VU1 real, imposible a 30 fps en la PS2: casi seguro un contador basura por datos mal calculados).
// Sin limite no se dibujaba nada mas y el juego bajaba de 20 a 14 fps, asi que se mantiene 65536.
// sfn_vu1_ciclos.txt con un numero lo cambia (pruebas).
static const uint32_t kSfnVu1MaxCiclos = [] {
    unsigned n = 65536u;
    if (FILE *f = std::fopen("sfn_vu1_ciclos.txt", "r")) { if (std::fscanf(f, "%u", &n) != 1 || n < 1024u) n = 65536u; std::fclose(f); }
    return static_cast<uint32_t>(n);
}();
extern std::atomic<bool> g_sfnRealtimeClock;
// SFN (8-11): bomba del IOP para las esperas largas del hilo del juego (ps2_memory.cpp, sfnEsperarBombeando).
static PS2Runtime *s_sfnRuntimeIop = nullptr;
static std::atomic<std::thread::id> s_sfnHiloIop{};
static thread_local bool t_sfnEnIop = false;
static void (*s_sfnBomba)(PS2Runtime *) = nullptr; // se fija dentro del metodo (es privado)
bool sfnPuedeBombearIop()
{
    return s_sfnRuntimeIop && !t_sfnEnIop && g_sfnRealtimeClock.load(std::memory_order_relaxed) &&
           s_sfnHiloIop.load(std::memory_order_relaxed) == std::this_thread::get_id();
}
void sfnBombearIop()
{
    if (sfnPuedeBombearIop() && s_sfnBomba)
        s_sfnBomba(s_sfnRuntimeIop);
}
// SFN (9-11): el reloj virtual del EE (vblank, temporizadores) solo avanza con los ciclos ejecutados. Mientras el hilo
// del juego espera al VU1 no avanzaba, asi que en las escenas lentas llegaban 42-50 vblank/s (24 sin ventana) en vez de
// 60. El decodificador ADX del EE trabaja por vblank: producia menos musica de la que el IOP (a tiempo real) consumia y
// la mezcla de CRI se quedaba en silencio a bloques de 512 muestras (petardeo; 16% de silencio medido). En la consola el
// EE tambien cuenta ciclos mientras espera, asi que el tiempo real de espera se suma aqui. sfn_sin_credito.txt lo quita.
void sfnAcreditarEsperaEe(uint64_t nanos)
{
    static const bool s_on = [] { FILE *f = std::fopen("sfn_sin_credito.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
    if (!s_on || !sfnPuedeBombearIop() || nanos == 0u)
        return;
    s_sfnRuntimeIop->eeScheduler().acreditarCiclosEspera(nanos * 294912ull / 1000000ull); // 294,912 MHz
}
// SFN (13-11): tras un paron largo en el que el IOP no ha avanzado (ps2_memory.cpp, sfnEsperarBombeando), la referencia
// de tiempo real se vuelve a tomar: el IOP no corre para recuperar ese tiempo.
static std::atomic<bool> g_sfnIopOlvidar{false};
void sfnIopOlvidarRetraso() { g_sfnIopOlvidar.store(true, std::memory_order_relaxed); }
void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    s_sfnRuntimeIop = this;
    s_sfnBomba = [](PS2Runtime *r) { r->advanceIopEeCycles(1u); };
    s_sfnHiloIop.store(std::this_thread::get_id(), std::memory_order_relaxed);
    if (t_sfnEnIop)
        return;
    struct SfnEnIop { SfnEnIop() { t_sfnEnIop = true; } ~SfnEnIop() { t_sfnEnIop = false; } } sfnEnIop;
    // SFN: el reloj del EE sigue al trabajo ejecutado; si el juego va por debajo de 30 fps (escenas pesadas), el
    // IOP iba igual de lento y el audio (que sale del IOP a 48 kHz) se cortaba. Aqui el IOP nunca se queda mas de
    // unos ms por detras del reloj real: se le dan ciclos extra (como mucho 4 veces el lote) hasta alcanzarlo.
    // Si se queda muy atras (pausa, carga larga) se olvida el retraso en vez de correr para recuperarlo.
    static bool s_on = false;
    static std::chrono::steady_clock::time_point s_t0;
    static uint64_t s_hechos = 0; // ciclos de EE dados al IOP desde s_t0
    static const bool s_frenoIop = [] { FILE *t = std::fopen("sfn_sinfreno.txt", "r"); if (t) std::fclose(t); return t == nullptr; }(); // pruebas
    uint64_t extra = 0;
    if (g_sfnRealtimeClock.load(std::memory_order_relaxed))
    {
        const auto ahora = std::chrono::steady_clock::now();
        if (g_sfnIopOlvidar.exchange(false, std::memory_order_relaxed))
            s_on = false;
        if (!s_on) { s_on = true; s_t0 = ahora; s_hechos = 0; }
        const double seg = std::chrono::duration<double>(ahora - s_t0).count();
        const uint64_t objetivo = static_cast<uint64_t>(seg * 294912000.0);
        if (objetivo > s_hechos + eeCycles)
        {
            const uint64_t falta = objetivo - s_hechos - eeCycles;
            if (falta > 294912000ull / 5u) // >200 ms atras: se rebasa la referencia
            {
                s_t0 = ahora; s_hechos = 0;
            }
            else
                // 7-11: antes como mucho 4 veces el lote. Con el juego casi siempre esperando al VU1 (pocos ciclos de
                // EE por segundo) el IOP no alcanzaba el reloj real: el audio llegaba con huecos de 60-140 ms y la
                // cola se vaciaba (golpes secos). Ahora recupera hasta 20 ms de golpe.
                extra = std::min<uint64_t>(falta, std::max<uint64_t>(eeCycles * 4u, 294912000ull / 50u));
        }
        else if (s_frenoIop && s_hechos + eeCycles > objetivo + 294912000ull / 50u)
        {
            // SFN: mas de 20 ms por delante del reloj real (el EE cuenta mas ciclos que tiempo pasa): el IOP espera.
            // Si no, el audio se generaba mas rapido de lo que suena, se acumulaba (retardo) y se tiraba a trozos.
            return;
        }
        s_hechos += eeCycles + extra;
    }
    m_iopSubsystem->runEeCycles(eeCycles + extra);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    { extern bool sfnReproducirVolcadoGS(GS &, uint8_t *, uint32_t); sfnReproducirVolcadoGS(m_gs, gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE)); } // SFN 11-11: volcado GS de PCSX2 (sfn_volcado_gs.txt)
    g_sfnDumpRuntime = this;
    if (sfnGsAsync())
    {
        // SFN: el GS dibuja en su propio hilo, en paralelo con el EE y el VU1 (ver SfnGsWorker).
        sfnGsWorker().start([this](const uint8_t *data, uint32_t size) { m_gs.processGIFPacket(data, size); });
        m_gifArbiter.setProcessPacketFn([](const uint8_t *data, uint32_t size) { sfnGsWorker().push(data, size); });
        extern void (*g_sfnGifDirect)(const uint8_t *, uint32_t); // ps2_memory.cpp
        g_sfnGifDirect = [](const uint8_t *data, uint32_t size) { sfnGsWorker().push(data, size); };
    }
    else
        m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                        { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    // SFN: en el hilo del VU1 (sfnMtvuOn) no se toca el contexto del EE, que es del hilo del juego: los bits D y T
    // de FBRST quedan apagados (solo sirven para depurar) y no se apuntan en VPU_STAT.
    auto sfnVu1Contexto = [this]() -> R5900Context *
    {
        if (t_sfnVuWorker)
            return nullptr;
        R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
        return cpuContext ? cpuContext : &m_cpuContext;
    };
    auto sfnVu1Antes = [this](R5900Context *cpuContext)
    {
        m_vu1.state().dBitEnabled = cpuContext && (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
        m_vu1.state().tBitEnabled = cpuContext && (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
    };
    auto sfnVu1Despues = [this](R5900Context *cpuContext)
    {
        if (cpuContext)
            cpuContext->vu0_vpu_stat =
                (cpuContext->vu0_vpu_stat & ~0x0600u) |
                (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                (m_vu1.state().stoppedByT ? 0x0400u : 0u);
    };
    m_memory.setVu1MscalCallback([this, sfnVu1Contexto, sfnVu1Antes, sfnVu1Despues](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = sfnVu1Contexto();
                                     sfnVu1Antes(cpuContext);
                                     const bool sfnMide = (g_sfnNVu1 & 7u) == 0u; const auto sfnV0 = sfnMide ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, kSfnVu1MaxCiclos);
                                     if (sfnMide) g_sfnTVu1 += 8u * std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sfnV0).count(); ++g_sfnNVu1; // SFN: se mide 1 de cada 8
                                     sfnVu1Despues(cpuContext); });
    m_memory.setVu1MscntCallback([this, sfnVu1Contexto, sfnVu1Antes, sfnVu1Despues](uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = sfnVu1Contexto();
                                     sfnVu1Antes(cpuContext);
                                     const bool sfnMide = (g_sfnNVu1 & 7u) == 0u; const auto sfnV0 = sfnMide ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, kSfnVu1MaxCiclos);
                                     if (sfnMide) g_sfnTVu1 += 8u * std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sfnV0).count(); ++g_sfnNVu1;
                                     sfnVu1Despues(cpuContext); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        sfnOpcionesCargar(); // SFN: opciones de PC (options.ini)
        if (!sfnHeadless())
        {
            // SFN: captura del lanzador sin ventana visible; 23-11: sfn_ventana_oculta.txt = la partida entera con la ventana
            // oculta (GS en GPU, capturas con sfn_captura_lecturas.txt) para pruebas sin molestar.
            const bool oculta = sfnLanzadorCaptura() || [] { FILE *f = std::fopen("sfn_ventana_oculta.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            SetConfigFlags(FLAG_WINDOW_RESIZABLE | (oculta ? FLAG_WINDOW_HIDDEN : 0));
            InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
            SetExitKey(KEY_NULL); // SFN: Esc es un boton del mando; antes cerraba el juego
            SetTargetFPS(60);
            // SFN: lanzador de opciones antes de arrancar el juego (todavia no corre nada del juego).
            if (!sfnLanzador())
            {
                CloseWindow();
                std::fflush(stderr);
                std::_Exit(0);
            }
            if (sfnOpciones().dibujo == 0)
            {
                sfnGsGpuCrearContexto(); // SFN: contexto de OpenGL 4.3 para el GS en GPU
                if (sfnGsGpuPedido())
                    sfnPantallaCargando(&sfnGsGpuPreparar); // SFN 27-12: antes se hacia ya con el juego en marcha
            }
        }
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        if (IsAudioDeviceReady())
        {
            // SFN: audio del juego: lo que el SPU2 emulado saca por los altavoces (48 kHz estereo).
            SetAudioStreamBufferSizeDefault(512); // SFN: bufer corto (menos retardo); la cola propia absorbe los tirones
            static AudioStream s_sfnSpu2 = LoadAudioStream(48000, 16, 2);
            SetAudioStreamBufferSizeDefault(1024);
            SetAudioStreamCallback(s_sfnSpu2, [](void *buffer, unsigned int frames)
                                   { ps2x::iop::spu2PullAudio(static_cast<int16_t *>(buffer), frames); });
            PlayAudioStream(s_sfnSpu2);
            if (FILE *f = std::fopen("sfn_mudo.txt", "r")) { std::fclose(f); SetAudioStreamVolume(s_sfnSpu2, 0.0f); } // pruebas sin sonido
        }
        sfnOpcionesAplicar(true); // SFN: ventana, vsync, volumen, 16:9...
#endif
        if (m_debugUiInitCallback && !sfnHeadless())
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

// SFN (22-12): ultima parada a mitad de funcion (cuantas y en que pc). Si el bucle empieza en la primera instruccion de la
// funcion, al parar queda pc == entrada, igual que una funcion nativa que no toca el pc, y dispatchGuestBranch la daba por
// terminada: la copia de memoria del juego (0x1A98D0) se quedaba a medias (rotulos de botones rotos en tiendas y mapa).
static uint32_t g_sfnCortes = 0, g_sfnCortePc = 0;
bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);
    {
        // SFN diagnostico (sfn_vigia.txt): vigila la vida (+0x484) de los personajes 20 y 21 (los soldados cuyo
        // dialogo deja de verse tras el combo de Max). Si cambia entre dos saltos, anota desde donde se salta y
        // a donde fue el salto anterior: la escritura esta en una de esas dos funciones.
        {
            // SFN diagnostico (sfn_vigia_pila.txt): la zona 0x1FF6660-0x1FF6720 (monton pequeno de la pila con el texto
            // de los dialogos) aparece machacada con colores (0x80RRGGBB) tras el combo de Max. Se mira en cada salto
            // y se anota el primer momento en que aparece uno de esos valores, con la funcion que se estaba ejecutando.
            static const bool s_vp = [] { FILE *f = std::fopen("sfn_vigia_pila.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            if (s_vp)
            {
                // Descriptor del monton en 0x1FF6FA0 (cabecera 0x6E6D0000): en el port aparece machacado con datos de pila.
                // Se anota cuando deja de valer eso, y el SP mas bajo visto en general (para saber cuanto baja la pila).
                static uint32_t s_cab = 0xFFFFFFFFu, s_minSp = 0xFFFFFFFFu, s_n2 = 0;
                const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
                if (sp >= 0x1F00000u && sp < s_minSp)
                {
                    s_minSp = sp;
                    if (sp < 0x1FF7400u && s_n2 < 40u)
                    {
                        ++s_n2;
                        std::fprintf(stderr, "[sfn:pila] f=%u nuevo SP minimo 0x%x al saltar de 0x%x a 0x%x ra=0x%x\n", g_sfnWinFrame.load(), sp,
                                     sourcePc, targetPc, static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)));
                    }
                }
                uint32_t cab = 0;
                std::memcpy(&cab, rdram + 0x1FF6FA0u, 4);
                if (cab != s_cab)
                {
                    static uint32_t s_n3 = 0;
                    if (s_n3++ < 20u)
                        std::fprintf(stderr, "[sfn:descriptor] f=%u 0x1FF6FA0 %08x -> %08x al saltar de 0x%x a 0x%x ra=0x%x sp=0x%x\n", g_sfnWinFrame.load(),
                                     s_cab, cab, sourcePc, targetPc, static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)), sp);
                    s_cab = cab;
                }
                static uint32_t s_prevT = 0, s_prevS = 0, s_eventos = 0;
                static bool s_sucio = false;
                bool sucio = false;
                uint32_t que = 0, donde = 0;
                for (uint32_t a = 0x1FF6660u; a < 0x1FF6720u; a += 4u)
                {
                    uint32_t v = 0;
                    std::memcpy(&v, rdram + a, 4);
                    if ((v & 0xFF000000u) == 0x80000000u && (v & 0x00FFFFFFu) != 0u)
                    {
                        sucio = true;
                        que = v;
                        donde = a;
                        break;
                    }
                }
                if (sucio && !s_sucio && s_eventos++ < 10)
                    std::fprintf(stderr, "[sfn:vigia_pila] f=%u valor %08x en 0x%x | ahora salta de 0x%x a 0x%x | antes de 0x%x a 0x%x | ra=0x%x sp=0x%x\n",
                                 g_sfnWinFrame.load(), que, donde, sourcePc, targetPc, s_prevS, s_prevT,
                                 static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)), static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0)));
                s_sucio = sucio;
                s_prevT = targetPc;
                s_prevS = sourcePc;
            }
        }
        static const bool s_vigia = [] { FILE *f = std::fopen("sfn_vigia.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_vigia)
        {
            static uint32_t s_prevTarget = 0, s_prevSource = 0;
            static int32_t s_last[2] = {INT32_MIN, INT32_MIN};
            const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
            uint32_t base = 0;
            std::memcpy(&base, rdram + ((gp - 0x7230u) & 0x1FFFFFCu), 4);
            if (base >= 0x100000u && base < 0x2000000u)
            {
                for (int k = 0; k < 2; ++k)
                {
                    const uint32_t a = base + static_cast<uint32_t>(20 + k) * 0xAB0u + 0x484u;
                    int32_t v = 0;
                    std::memcpy(&v, rdram + (a & 0x1FFFFFCu), 4);
                    if (v != s_last[k])
                    {
                        if (s_last[k] != INT32_MIN)
                            std::fprintf(stderr, "[sfn:vigia] f=%u actor %d vida %d -> %d | ahora salta de 0x%x a 0x%x | antes salto de 0x%x a 0x%x | ra=0x%x\n",
                                         g_sfnWinFrame.load(), 20 + k, s_last[k], v, sourcePc, targetPc, s_prevSource, s_prevTarget,
                                         static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)));
                        s_last[k] = v;
                    }
                }
            }
            s_prevTarget = targetPc;
            s_prevSource = sourcePc;
        }
    }
    {
        // SFN diagnostico (9-11, sfn_modo_campo.txt): cambios del modo de campo (FUN_0022dd00, a0 = tipo de zona; en la
        // zona alta de Greensleeves el port acaba en 14 y PCSX2 en 0) y el comando de guion que pone 14 (FUN_0020d890).
        static const bool s_modo = [] { FILE *f = std::fopen("sfn_modo_campo.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_modo && targetPc == 0x20D8B0u)
        {
            // comando de guion que espera a que el modo actual termine: si se llama siempre, el guion esta atascado
            extern std::atomic<uint32_t> g_sfnLecturaMando;
            static uint32_t s_espera = 0;
            if ((++s_espera % 300u) == 1u)
                std::fprintf(stderr, "[sfn:modo] guion esperando al modo (FUN_0020d8b0) llamadas=%u modo=%u lectura=%u\n", s_espera,
                             *reinterpret_cast<const uint32_t *>(rdram + 0x467C90u), g_sfnLecturaMando.load(std::memory_order_relaxed));
        }
        if (s_modo && (targetPc == 0x22DD00u || targetPc == 0x20D890u))
        {
            extern std::atomic<uint32_t> g_sfnLecturaMando;
            static int s_n = 0;
            if (s_n++ < 400)
                std::fprintf(stderr, "[sfn:modo] %s a0=%u desde 0x%x ra=0x%x sp=0x%x lectura=%u f=%u\n",
                             targetPc == 0x22DD00u ? "FUN_0022dd00" : "FUN_0020d890(guion)", static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0)),
                             sourcePc, static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)), static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0)),
                             g_sfnLecturaMando.load(std::memory_order_relaxed), g_sfnWinFrame.load());
        }
    }
    {
        // SFN diagnostico (sfn_llamadas.txt): cuenta las llamadas a cada funcion del juego; cada pulsacion de F9
        // guarda el tramo en llamadas_N.txt (direccion, veces) y empieza otro. Sirve para comparar dos acciones.
        static const bool s_llam = [] { FILE *f = std::fopen("sfn_llamadas.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_llam && isCall)
        {
            static std::vector<uint32_t> s_cnt(0x380000u / 4u, 0u);
            static uint32_t s_n = 0, s_tramo = 0;
            static bool s_f9 = false;
            const uint32_t i = (targetPc - 0x100000u) >> 2;
            if (i < s_cnt.size())
                ++s_cnt[i];
            // 9-11: si sfn_llamadas.txt lleva lecturas del mando ("1300 1500 2050 2150"), en cada una se guarda el tramo
            // (y se empieza otro), sin F9: con la repeticion exacta se comparan dos zonas.
            static std::vector<uint32_t> s_lect = [] {
                std::vector<uint32_t> v;
                if (FILE *f = std::fopen("sfn_llamadas.txt", "r")) { unsigned x; while (std::fscanf(f, "%u", &x) == 1) v.push_back(x); std::fclose(f); }
                return v;
            }();
            static size_t s_sigLect = 0;
            if ((++s_n & 0xFFFu) == 0u)
            {
                extern std::atomic<uint32_t> g_sfnLecturaMando;
                const bool porLectura = s_sigLect < s_lect.size() && g_sfnLecturaMando.load(std::memory_order_relaxed) >= s_lect[s_sigLect];
                if (porLectura)
                    ++s_sigLect;
                const bool f9 = (GetAsyncKeyState(0x78 /* VK_F9 */) & 0x8000) != 0;
                if ((f9 && !s_f9) || porLectura)
                {
                    char nombre[64];
                    std::snprintf(nombre, sizeof(nombre), "llamadas_%u.txt", s_tramo);
                    if (FILE *f = std::fopen(nombre, "w"))
                    {
                        for (uint32_t k = 0; k < s_cnt.size(); ++k)
                            if (s_cnt[k] != 0u)
                                std::fprintf(f, "%06x %u\n", 0x100000u + (k << 2), s_cnt[k]);
                        std::fclose(f);
                    }
                    std::fprintf(stderr, "[sfn:llamadas] tramo %u guardado en %s (f=%u lectura=%u)\n", s_tramo, nombre, g_sfnWinFrame.load(),
                                 g_sfnLecturaMando.load(std::memory_order_relaxed));
                    ++s_tramo;
                    std::fill(s_cnt.begin(), s_cnt.end(), 0u);
                }
                s_f9 = f9;
            }
        }
    }
    {
        // SFN diagnostico (sfn_palwatch.txt): quien escribe la paleta de Max (buffer CBUF en 0xB66840).
        static const bool s_watch = [] { FILE *f = std::fopen("sfn_palwatch.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_watch)
        {
            static uint64_t s_last[4] = {};
            static int s_n = 0;
            uint64_t now[4];
            std::memcpy(now, rdram + 0xB66840u + 0x190u, sizeof(now)); // entradas 100..107
            if (std::memcmp(now, s_last, sizeof(now)) != 0)
            {
                std::memcpy(s_last, now, sizeof(now));
                if (s_n++ < 40)
                    std::fprintf(stderr, "[sfn:palwatch] cambio detectado al saltar de 0x%x a 0x%x (ra=0x%x) entrada100=%02x %02x %02x %02x\n",
                                 sourcePc, targetPc, static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0)),
                                 static_cast<uint32_t>(now[0] & 0xFF), static_cast<uint32_t>((now[0] >> 8) & 0xFF),
                                 static_cast<uint32_t>((now[0] >> 16) & 0xFF), static_cast<uint32_t>((now[0] >> 24) & 0xFF));
            }
        }
    }

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        ++g_sfnCortes;
        g_sfnCortePc = targetPc;
        return false;
    }

    if (g_sfnProfOn.load(std::memory_order_relaxed))
    {
        uint32_t h = (targetPc >> 2) & 8191u;
        for (int k = 0; k < 8; ++k, h = (h + 1) & 8191u)
        {
            if (g_sfnProfPc[h] == targetPc) { ++g_sfnProfCnt[h]; break; }
            if (g_sfnProfPc[h] == 0) { g_sfnProfPc[h] = targetPc; g_sfnProfCnt[h] = 1; break; }
        }
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    RecompiledFunction targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint32_t sfnCortes0 = g_sfnCortes;
    g_sfnCurPc = targetPc;
    targetFn(rdram, ctx, this);
    g_sfnCurPc = sourcePc;

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    if (ctx->pc == entryPc && !(g_sfnCortes != sfnCortes0 && g_sfnCortePc == entryPc))
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    const uint32_t sfnPrevPc = g_sfnCurPc; g_sfnCurPc = 0xF0000000u; const auto sfnV0 = std::chrono::steady_clock::now();
    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
    g_sfnTVu0 += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sfnV0).count(); ++g_sfnNVu0; g_sfnCurPc = sfnPrevPc;
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    // SFN: cargo del borde de retroceso segun la longitud real del bucle (antes 32 fijos x6 = sobrecoste ~15x)
    if (cycles == 32u)
    {
        if (R5900Context *c = m_eeScheduler->currentContext())
        {
            const uint32_t d = c->branch_pc - c->pc;
            if (d < 4096u)
            {
                const uint32_t len = (d >> 2) + 2u;
                cycles = len < 6u ? 6u : len * 2u;
            }
            else
                cycles = 16u;
        }
    }
    if (!m_eeScheduler->checkpointDue(cycles))
        return false;
    const R5900Context *const sfnC = m_eeScheduler->currentContext();
    ++g_sfnCortes;
    g_sfnCortePc = sfnC ? sfnC->pc : 0u;
    return true;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Texture2D frameTex{};
    if (!sfnHeadless())
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
        frameTex = LoadTextureFromImage(blank);
        UnloadImage(blank);
    }

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        sfnPerfilRegistrarHilo("Juego");
        {
            // SFN: la FPU del EE redondea hacia cero y trata los desnormales como cero (PCSX2 lo imita por defecto:
            // "Chop/Zero"). El codigo traducido usa floats del PC, que redondean al mas cercano: algunos calculos daban
            // 0,99999994 donde la PS2 da otro valor. El hilo del juego trabaja asi; sfn_redondeo_ieee.txt lo desactiva.
            FILE *f = std::fopen("sfn_redondeo_ieee.txt", "r");
            if (f)
                std::fclose(f);
            else
            {
                std::fesetround(FE_TOWARDZERO);
                _mm_setcsr(_mm_getcsr() | 0x8040u); // FTZ (bit 15) + DAZ (bit 6)
                vu1rec::g_vuDaz = true;             // el VU1 traducido puede simplificar norm() en la aritmetica
            }
            std::fprintf(stderr, "[sfn:fpu] redondeo del hilo del juego: %s\n", f ? "IEEE (al mas cercano)" : "hacia cero + desnormales a cero");
        }
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    if (sfnHeadless())
    {
        // Sin ventana: el hilo principal solo espera y, si se piden capturas, guarda la imagen mostrada cada
        // 2 s a partir de los 60 s (capturas sN.bmp en la carpeta de trabajo, maximo 120).
        // El fichero puede llevar "inicio intervalo_ms maximo" (por defecto 60 2000 120).
        int capIni = 60, capMs = 2000, capMax = 120;
        bool capture = false;
        if (FILE *f = std::fopen("sfn_capturas.txt", "r"))
        {
            capture = true;
            int a = 0, b = 0, c = 0;
            if (std::fscanf(f, "%d %d %d", &a, &b, &c) == 3 && b > 0 && c > 0)
            {
                capIni = a; capMs = b; capMax = c;
            }
            std::fclose(f);
        }
        const auto t0 = std::chrono::steady_clock::now();
        auto next = t0 + std::chrono::seconds(capIni);
        // sfn_f10.txt con "segundos": a esa hora hace lo mismo que la tecla F10 (volcado de texturas).
        int f10At = -1;
        if (FILE *f = std::fopen("sfn_f10.txt", "r"))
        {
            if (std::fscanf(f, "%d", &f10At) != 1)
                f10At = -1;
            std::fclose(f);
        }
        uint32_t shot = 0;
        std::vector<uint8_t> pixels;
        const bool ramDump = [] { FILE *f = std::fopen("sfn_ramdump.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        bool ramDumped = false;
        while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (f10At >= 0 && std::chrono::steady_clock::now() > t0 + std::chrono::seconds(f10At))
            {
                f10At = -1;
                g_sfnTexSnap.fetch_add(1u);
            }
            if (ramDump && !ramDumped && std::chrono::steady_clock::now() > t0 + std::chrono::seconds(80))
            {
                // SFN diagnostico: copia de la RAM principal (32 MB) para comparar con un estado de PCSX2.
                ramDumped = true;
                if (FILE *f = std::fopen("rdram_port.bin", "wb"))
                {
                    std::fwrite(m_memory.getRDRAM(), 1, PS2_RAM_SIZE, f);
                    std::fclose(f);
                }
            }
            if (!capture || shot >= static_cast<uint32_t>(capMax) || std::chrono::steady_clock::now() < next)
                continue;
            next += std::chrono::milliseconds(capMs);
            gs().latchHostPresentationFrame();
            uint32_t w = 0, h = 0, dfbp = 0, sfbp = 0;
            bool preferred = false;
            pixels.clear();
            if (gs().copyLatchedHostPresentationFrame(pixels, w, h, &dfbp, &sfbp, &preferred) && w && h &&
                pixels.size() >= static_cast<size_t>(w) * h * 4u)
            {
                char name[32];
                std::snprintf(name, sizeof name, "s%03u.bmp", shot);
                sfnWriteBmp(name, pixels.data(), w, h);
            }
            ++shot;
        }
    }

    uint64_t tick = 0;
    if (!sfnHeadless())
        sfnPerfilRegistrarHilo("Ventana"); // SFN 23-11: nombre del hilo y perfilador (sfn_perfil.txt) tambien en la ventana
    while (!sfnHeadless() && !isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        bool sfnNueva = false;
        const auto sfnT0 = std::chrono::steady_clock::now(); // SFN diagnostico: fases lentas del bucle de la ventana
        UploadFrame(frameTex, this, presentWidth, presentHeight, sfnNueva);
        const auto sfnT1 = std::chrono::steady_clock::now();
        static Texture2D s_movTex{};
        static uint32_t s_movW = 0u, s_movH = 0u;
        static uint64_t s_movSeq = ~0ull;
        bool sfnMovie = false;
        {
            const uint8_t *mpx = nullptr; uint32_t mw = 0u, mh = 0u; uint64_t mseq = 0u;
            if (g_sfnMovieFrameHook && g_sfnMovieFrameHook(&mpx, &mw, &mh, &mseq) && mpx && mw && mh)
            {
                if (mw != s_movW || mh != s_movH)
                {
                    if (s_movW) UnloadTexture(s_movTex);
                    Image im = GenImageColor(static_cast<int>(mw), static_cast<int>(mh), BLACK);
                    s_movTex = LoadTextureFromImage(im);
                    UnloadImage(im);
                    s_movW = mw; s_movH = mh; s_movSeq = ~0ull;
                }
                if (mseq != s_movSeq) { UpdateTexture(s_movTex, mpx); s_movSeq = mseq; }
                sfnMovie = true;
            }
        }

        // SFN: opciones de PC (sfn_options.cpp): F1 abre el menu de opciones, F11 pantalla completa.
        // F8 y F10 son diagnosticos (memoria y texturas).
        static double s_vAvisoHasta = 0.0;
        static char s_vAviso[96] = "";
        sfnTeclasPartida();
        if (IsKeyPressed(KEY_F8) && !sfnModoRelease()) // 17-11: no en la version publicada
        {
            // Diagnostico: copia de la RAM principal (32 MB) para compararla con la de un estado de PCSX2.
            static uint32_t s_volcados = 0;
            char name[40];
            std::snprintf(name, sizeof name, "rdram_port_%u.bin", ++s_volcados);
            if (FILE *f = std::fopen(name, "wb"))
            {
                std::fwrite(m_memory.getRDRAM(), 1, PS2_RAM_SIZE, f);
                std::fclose(f);
            }
            std::snprintf(s_vAviso, sizeof s_vAviso, "F8: memoria guardada en %s", name);
            s_vAvisoHasta = GetTime() + 2.0;
        }
        if (IsKeyPressed(KEY_F10) && !sfnModoRelease()) // 17-11: no en la version publicada
        {
            // Diagnostico: captura de la imagen y volcado de las texturas de los siguientes dibujos.
            const uint32_t n = g_sfnTexSnap.fetch_add(1u) + 1u;
            std::vector<uint8_t> px;
            uint32_t w = 0, h = 0, dfbp = 0, sfbp = 0;
            bool pref = false;
            if (gs().copyLatchedHostPresentationFrame(px, w, h, &dfbp, &sfbp, &pref) && w && h && px.size() >= static_cast<size_t>(w) * h * 4u)
            {
                char name[40];
                std::snprintf(name, sizeof name, "f10_pantalla_%u.bmp", n);
                sfnWriteBmp(name, px.data(), w, h);
            }
            std::snprintf(s_vAviso, sizeof s_vAviso, "F10: texturas guardadas (#%u)", n);
            s_vAvisoHasta = GetTime() + 2.0;
        }

        const auto sfnT2 = std::chrono::steady_clock::now();
        // SFN: resolucion interna (GS en GPU, opcion "resolucion"): si la imagen que se muestra es la copia final del
        // juego y hay una version ampliada reciente de ella, se muestra esa.
        static Texture2D s_altaTex{};
        static std::vector<uint8_t> s_altaPx;
        static uint64_t s_altaSerie = 0;
        static uint32_t s_altaW = 0, s_altaH = 0, s_altaEsc = 1, s_altaFbp = 0;
        static double s_altaT = -10.0;
        bool sfnAltaNueva = false;
        if (sfnGsAltaDirecta())
        {
            // SFN 23-11: imagen ampliada directa: el GS la deja en un bufer de la GPU y se copia a la textura alli mismo
            // (gs_gpu_backend.cpp, AltaGpu). Mismos bytes que con UpdateTexture. sfn_alta_cpu.txt: por la CPU (abajo).
            uint32_t w = 0, h = 0, e = 1, fbp = 0;
            uint64_t serie = 0;
            if (sfnGsAltaGpuInfo(s_altaSerie, w, h, e, fbp, serie) && w && h)
            {
                if (!s_altaTex.id || s_altaTex.width != static_cast<int>(w) || s_altaTex.height != static_cast<int>(h))
                {
                    if (s_altaTex.id)
                        UnloadTexture(s_altaTex);
                    Image im = GenImageColor(static_cast<int>(w), static_cast<int>(h), BLACK);
                    s_altaTex = LoadTextureFromImage(im);
                    UnloadImage(im);
                }
                const uint64_t copiada = sfnGsAltaGpuCopiar(s_altaTex.id, w, h);
                if (copiada)
                {
                    s_altaSerie = copiada;
                    s_altaW = w;
                    s_altaH = h;
                    s_altaEsc = e;
                    s_altaFbp = fbp;
                    s_altaT = GetTime();
                    sfnAltaNueva = true;
                }
            }
        }
        else
        {
            uint32_t w = 0, h = 0, e = 1, fbp = 0;
            uint64_t serie = 0;
            if (sfnGsImagenAlta(s_altaSerie, s_altaPx, w, h, e, fbp, serie) && w && h && s_altaPx.size() >= static_cast<size_t>(w) * h * 4u)
            {
                if (!s_altaTex.id || s_altaTex.width != static_cast<int>(w) || s_altaTex.height != static_cast<int>(h))
                {
                    if (s_altaTex.id)
                        UnloadTexture(s_altaTex);
                    Image im = GenImageColor(static_cast<int>(w), static_cast<int>(h), BLACK);
                    s_altaTex = LoadTextureFromImage(im);
                    UnloadImage(im);
                }
                UpdateTexture(s_altaTex, s_altaPx.data());
                s_altaSerie = serie;
                s_altaW = w;
                s_altaH = h;
                s_altaEsc = e;
                s_altaFbp = fbp;
                s_altaT = GetTime();
                sfnAltaNueva = true;
                {
                    // SFN diagnostico (sfn_lag.txt): como en UploadFrame, pero en la imagen ampliada que se muestra.
                    static const bool s_lag = [] { FILE *f = std::fopen("sfn_lag.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
                    static std::vector<uint8_t> s_prevAlta;
                    static bool s_mueve = false;
                    if (s_lag && e > 1u && s_prevAlta.size() == s_altaPx.size())
                    {
                        auto lum = [&](const std::vector<uint8_t> &img, int x, int y) { return static_cast<int>(img[(static_cast<size_t>(y) * w + x) * 4u + 1u]); };
                        const int E = static_cast<int>(e);
                        int mejorS = 0;
                        long mejor = -1, cero = 0;
                        for (int s = -8; s <= 8; ++s)
                        {
                            long sad = 0;
                            for (int y : {120, 200, 280})
                                for (int x = 100; x < 400; x += 2)
                                    sad += std::abs(lum(s_altaPx, x * E, y * E) - lum(s_prevAlta, (x + s) * E, y * E));
                            if (s == 0)
                                cero = sad;
                            if (mejor < 0 || sad < mejor)
                            {
                                mejor = sad;
                                mejorS = s;
                            }
                        }
                        const bool mueve = mejorS != 0 && mejor < cero * 7 / 10;
                        if (mueve != s_mueve)
                            std::fprintf(stderr, "[sfn:lag] camara ampliada %s t=%.3f\n", mueve ? "se mueve" : "quieta",
                                         std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
                        s_mueve = mueve;
                    }
                    if (s_lag)
                        s_prevAlta = s_altaPx;
                }
            }
        }
        // SFN (13-11): la imagen ampliada se da por buena hasta 1 s (antes 0,25 s). Si el GS se retrasa un momento, se
        // sigue mostrando la ultima ampliada en vez de saltar a la nativa (cambio de nitidez y, con la interpolacion,
        // texturas de trabajo rehechas). sfn_alta_ms.txt con un numero lo cambia (pruebas).
        static const double s_altaVale = [] { int ms = 1000; if (FILE *f = std::fopen("sfn_alta_ms.txt", "r")) { if (std::fscanf(f, "%d", &ms) != 1) ms = 1000; std::fclose(f); } return ms / 1000.0; }();
        const bool sfnAlta = !sfnMovie && s_altaTex.id && s_altaEsc > 1u && GetTime() - s_altaT < s_altaVale &&
                             g_sfnDisplayFbp == s_altaFbp && s_altaW == presentWidth * s_altaEsc && s_altaH == presentHeight * s_altaEsc;
        g_sfnVentanaEnAlta = sfnAlta && GetTime() - s_altaT < 0.1; // la nativa se puede convertir menos (UploadFrame)
        {
            static bool s_avisado = false;
            if (!s_avisado && s_altaTex.id)
            {
                s_avisado = true;
                std::fprintf(stderr, "[sfn:alta] imagen %ux%u (x%u, fbp %x); mostrada %ux%u fbp %x\n", s_altaW, s_altaH, s_altaEsc, s_altaFbp,
                             presentWidth, presentHeight, g_sfnDisplayFbp);
            }
        }
        // SFN: 60 fps interpolados (sfn_options.cpp): imagen intermedia entre dos del juego, o la del juego.
        const auto sfnT3 = std::chrono::steady_clock::now();
        const unsigned int sfnImagen = sfnMovie ? frameTex.id
                                       : sfnAlta ? sfnInterpolar(s_altaTex.id, s_altaTex.width, s_altaTex.height, static_cast<int>(s_altaW), static_cast<int>(s_altaH), sfnAltaNueva, static_cast<int>(s_altaEsc))
                                                 : sfnInterpolar(frameTex.id, frameTex.width, frameTex.height, static_cast<int>(presentWidth), static_cast<int>(presentHeight), sfnNueva);
        const auto sfnT4 = std::chrono::steady_clock::now();
        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenHeight = static_cast<float>(GetScreenHeight());
        {
            static AudioStream s_movAs{};
            static uint32_t s_movAsRate = 0u;
            const uint32_t wantRate = (sfnMovie && IsAudioDeviceReady()) ? g_sfnMovieAudioRate : 0u;
            if (wantRate != s_movAsRate)
            {
                if (s_movAsRate) { StopAudioStream(s_movAs); UnloadAudioStream(s_movAs); }
                s_movAsRate = wantRate;
                if (wantRate)
                {
                    s_movAs = LoadAudioStream(wantRate, 16, 2);
                    SetAudioStreamCallback(s_movAs, &sfnMovieAudioCallback);
                    PlayAudioStream(s_movAs);
                }
            }
        }
        // SFN: proporcion, filtro, contador de fps y menu de opciones (sfn_options.cpp).
        if (sfnMovie)
            sfnPresentar(s_movTex.id, s_movTex.width, s_movTex.height, static_cast<float>(s_movW), static_cast<float>(s_movH), true);
        else if (sfnAlta)
            sfnPresentar(sfnImagen, s_altaTex.width, s_altaTex.height, static_cast<float>(s_altaW), static_cast<float>(s_altaH), false);
        else
            sfnPresentar(sfnImagen, frameTex.width, frameTex.height, srcWidth, srcHeight, false);
        if (GetTime() < s_vAvisoHasta)
        {
            const int fs = std::max(20, static_cast<int>(screenHeight / 30.0f));
            DrawRectangle(12, static_cast<int>(screenHeight) - fs * 2 - 12, MeasureText(s_vAviso, fs) + 24, fs + 16, Fade(BLACK, 0.6f));
            DrawText(s_vAviso, 24, static_cast<int>(screenHeight) - fs * 2 - 4, fs, RAYWHITE);
        }
        // SFN: el panel de depuracion solo se ve con F12 (antes ocupaba siempre una barra arriba).
        static bool s_sfnPanelDepuracion = false;
        if (IsKeyPressed(KEY_F12) && !sfnModoRelease()) // 17-11: no en la version publicada
            s_sfnPanelDepuracion = !s_sfnPanelDepuracion;
        if (s_sfnPanelDepuracion && m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        const auto sfnT5 = std::chrono::steady_clock::now();
        EndDrawing();
        {
            // SFN (13-11, pruebas): sfn_ventana_finish.txt hace que la ventana espere a que la grafica termine lo suyo
            // antes de seguir, para que no acumule ordenes pendientes mientras el contexto del GS espera turno.
            static const bool s_finish = [] { FILE *f = std::fopen("sfn_ventana_finish.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            if (s_finish)
                sfnVentanaGlFinish();
        }
        sfnPadMuestrearVentana(); // SFN: guarda las pulsaciones cortas para la siguiente lectura del mando (ps2_pad.cpp)
        {
            const auto sfnT6 = std::chrono::steady_clock::now();
            auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            sfnMedirLatenciaVentana();
            if (ms(sfnT0, sfnT6) > 150.0)
                std::fprintf(stderr, "[sfn:ventana-lenta] subir=%.0f teclas=%.0f alta=%.0f interp=%.0f dibujar=%.0f presentar=%.0f ms\n", ms(sfnT0, sfnT1),
                             ms(sfnT1, sfnT2), ms(sfnT2, sfnT3), ms(sfnT3, sfnT4), ms(sfnT4, sfnT5), ms(sfnT5, sfnT6));
        }
        {
            // SFN diagnostico: con sfn_capturas.txt presente, guarda una captura cada 4 fotogramas de ventana
            // a partir de los 60 s (carpeta capturas\, maximo 300).
            extern std::atomic<uint32_t> g_sfnWinFrame;
            const uint32_t wf = ++g_sfnWinFrame;
            // Mismo formato que sin ventana: "inicio_s intervalo_ms maximo".
            static int s_capIni = 90, s_capCada = 120, s_capMax = 12;
            static const bool s_cap = []
            {
                FILE *f = std::fopen("sfn_capturas.txt", "r");
                if (!f)
                    return false;
                int a = 0, b = 0, c = 0;
                if (std::fscanf(f, "%d %d %d", &a, &b, &c) == 3)
                {
                    s_capIni = a;
                    s_capCada = std::max(1, b * 60 / 1000);
                    s_capMax = c;
                }
                std::fclose(f);
                return true;
            }();
            static const auto s_t0 = std::chrono::steady_clock::now();
            static uint32_t s_capN = 0;
            if (s_cap && s_capN < static_cast<uint32_t>(s_capMax) && (wf % static_cast<uint32_t>(s_capCada)) == 0u &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count() > s_capIni)
            {
                char name[64];
                std::snprintf(name, sizeof name, "f%05u.png", wf);
                TakeScreenshot(name);
                ++s_capN;
            }
            // SFN diagnostico (13-11): sfn_captura_lecturas.txt lleva una lista de lecturas del mando; al llegar a cada
            // una se guarda cNNNNN.png. Con una grabacion exacta sale (casi) el mismo fotograma en cada pasada, para
            // comparar cambios de imagen.
            extern std::atomic<uint32_t> g_sfnLecturaMando;
            static const std::vector<uint32_t> s_lect = []
            {
                std::vector<uint32_t> v;
                if (FILE *f = std::fopen("sfn_captura_lecturas.txt", "r"))
                {
                    unsigned n = 0;
                    while (std::fscanf(f, "%u", &n) == 1)
                        v.push_back(n);
                    std::fclose(f);
                }
                return v;
            }();
            static size_t s_lectI = 0;
            if (s_lectI < s_lect.size() && g_sfnLecturaMando.load(std::memory_order_relaxed) >= s_lect[s_lectI])
            {
                char name[64];
                std::snprintf(name, sizeof name, "c%05u.png", s_lect[s_lectI]);
                TakeScreenshot(name);
                ++s_lectI;
            }
        }

        if (WindowShouldClose() || g_sfnSalirPedido.load()) // SFN: o "Salir del juego" en el menu de opciones
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    if (!sfnHeadless())
    {
        UnloadTexture(frameTex);
        CloseWindow();
    }

    RUNTIME_LOG("[run] exiting loop");
}
