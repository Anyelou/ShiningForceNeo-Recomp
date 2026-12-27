// Parches de enlace y trazas para Shining Force Neo (USA, SLUS_212.06).
// - Enlaza direcciones del ELF a manejadores que ya trae el runtime (sin regenerar el C++).
// - Anade trazas por la consola (stderr) a las llamadas de arranque del IOP / CD.
#include "game_overrides.h"
#include "sfn_diag.h" // SFN: kSfnDiag (trazas solo en la version de desarrollo)
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include <filesystem>
#include "sfn_voices.h"   // SFN (19-12): doblaje japones
#include "sfn_gamedata.h" // SFN (17-11): modo release (sin ficheros de prueba)
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <iostream>
#include <iomanip>
#include <vector>
#include <string>
#include <chrono>
#include <cstdio>
#ifdef _WIN32
#include <io.h>
#endif

// El juego se cerraba con "desbordamiento de pila" (0xC00000FD, en __chkstk) justo despues de que el
// driver de audio (CRI ADX) llamara a sceSdInit. El hilo del juego (std::thread) usa la pila por defecto
// del ejecutable (1 MB). Se reservan 256 MB (solo espacio de direcciones; no consume RAM hasta usarse).
void sfnRegisterMissingFunctions(PS2Runtime &runtime);
bool sfnMovieStart(int id);
int sfnMovieState();
void sfnMovieSkip();
uint32_t g_sfnMovieId = 0u;
static const auto g_sfnT00 = std::chrono::steady_clock::now();
double g_sfnVid0T = -1.0; // SFN: segundo en que el juego pidio el primer video (autopad relativo con "+")
bool g_sfnMovieNew = false;
extern const uint8_t *g_sfnRdramBase; // sfn_missing.cpp (generado)
extern volatile uint32_t g_sfnCurPc;
extern uint64_t g_sfnTVu0, g_sfnNVu0, g_sfnTVu1, g_sfnNVu1, g_sfnTGif;
extern uint64_t g_sfnVu1Cyc, g_sfnVu1Pairs, g_sfnVu1Ended, g_sfnVu1Budget, g_sfnVu1Other;
#include <thread>
#include <unordered_map>
#include <map>
#include <algorithm>
#include <vector>
#include <atomic>
extern std::atomic<bool> g_sfnRealtimeClock; // EeScheduler.cpp
#pragma comment(linker, "/STACK:268435456")

// advanceIopEeCycles es privado en PS2Runtime. La instanciacion explicita de plantillas no comprueba el
// acceso (es C++ estandar), asi que se usa para poder dar tiempo de ejecucion al IOP desde aqui.
struct SfnAccessAdvanceIop
{
    using type = void (PS2Runtime::*)(uint64_t) noexcept;
};
template <typename Tag, typename Tag::type Member>
struct SfnRobber
{
    friend typename Tag::type sfnGetMember(Tag) { return Member; }
};
template struct SfnRobber<SfnAccessAdvanceIop, &PS2Runtime::advanceIopEeCycles>;
SfnAccessAdvanceIop::type sfnGetMember(SfnAccessAdvanceIop);

extern uint32_t g_sfnProfPc[8192];
extern uint32_t g_sfnProfCnt[8192];
extern std::atomic<bool> g_sfnProfOn;
extern uint32_t g_sfnSysCnt[256];
extern uint32_t g_sfnTmrRd[4];
extern uint32_t g_sfnTmrWr[4];
extern uint32_t g_sfnTmrIrq[4];
extern uint64_t g_sfnPcKey[16384];
extern uint64_t g_sfnIdleCyc;
void sfnAcreditarEsperaEe(uint64_t nanos); // ps2_runtime.cpp
extern uint64_t g_sfnCalls;
extern uint64_t g_sfnTIop, g_sfnTTmr, g_sfnTGs, g_sfnGsN;
extern uint64_t g_sfnTSub, g_sfnSubN;
extern uint64_t g_sfnGuestNs, g_sfnAcctNs, g_sfnCkTrue, g_sfnCkAll;
extern unsigned long long g_sfnIopIdleIt, g_sfnIopIdleCyc, g_sfnIopSlices, g_sfnIopSkips;
extern uint64_t g_sfnBusyCyc[16];
extern uint32_t g_sfnPcCnt[16384];
namespace ps2_syscalls
{
    void sceSifCallRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}

extern std::atomic<uint32_t> g_sfnWinFrame; // ps2_runtime.cpp

// SFN (diagnostico, sfn_dtx.txt): fichero sfn_dtx.raw con las transferencias SIF en orden. Registros
// {src, dst, size, datos}; las del IOP al EE llevan src | 0x40000000.
FILE *sfnDtxRaw()
{
    static FILE *raw = [] { FILE *t = std::fopen("sfn_dtx.txt", "r"); if (!t) return (FILE *)nullptr; std::fclose(t); return std::fopen("sfn_dtx.raw", "wb"); }();
    return raw;
}
void sfnDtxRegistrarIop(uint32_t src, uint32_t dst, uint32_t size, const void *datos)
{
    FILE *raw = sfnDtxRaw();
    if (!raw || size > 0x40000u)
        return;
    const uint32_t hdr[3] = {src | 0x40000000u, dst, size};
    std::fwrite(hdr, 4, 3, raw);
    std::fwrite(datos, 1, size, raw);
}
extern void (*g_sfnDtxHookIop)(uint32_t, uint32_t, uint32_t, const void *); // ps2xIOP iop_rpc.cpp
static const bool s_sfnDtxHookPuesto = [] { if (sfnDtxRaw()) g_sfnDtxHookIop = &sfnDtxRegistrarIop; return true; }();
// SFN (7-11): numero de lecturas del mando hechas por el juego (para diagnosticos deterministas con autopad_exacto).
std::atomic<uint32_t> g_sfnLecturaMando{0};

namespace
{
    // Traza una llamada: muestra argumentos y resultado. Las llamadas que el juego repite
    // en bucle se limitan: las 12 primeras y luego una de cada 20000.
#define SFN_TRACE_STUB(NAME)                                                                          \
    void sfnTrace_##NAME(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                      \
    {                                                                                                 \
        static uint32_t count = 0;                                                                    \
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5), a2 = GPR_U32(ctx, 6),              \
                       a3 = GPR_U32(ctx, 7), ra = GPR_U32(ctx, 31);                                   \
        ps2_stubs::NAME(rdram, ctx, runtime);                                                         \
        ++count;                                                                                      \
        if (count <= 12u || (count % 20000u) == 0u)                                                   \
        {                                                                                             \
            std::cerr << "[sfn] " #NAME " #" << std::dec << count << std::hex                         \
                      << " ra=0x" << ra << " a0=0x" << a0 << " a1=0x" << a1                           \
                      << " a2=0x" << a2 << " a3=0x" << a3                                             \
                      << " -> v0=0x" << GPR_U32(ctx, 2) << std::dec << std::endl;                     \
        }                                                                                             \
    }

    SFN_TRACE_STUB(sceSifRebootIop)
    SFN_TRACE_STUB(sceSifSyncIop)
    SFN_TRACE_STUB(sceSifInitIopHeap)
    SFN_TRACE_STUB(sceSifAllocIopHeap)
    SFN_TRACE_STUB(sceSifSetDma)
    // SFN (diagnostico): con sfn_dtx.txt se guardan los bloques que el EE manda al IOP por DTX (CRI ADX).
    void sfnTrace_sceSifSetDmaDtx(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        FILE *raw = sfnDtxRaw();
        if (raw)
        {
            // a0 = lista de sceSifDmaData {src, dst, size, attr} (16 bytes cada una), a1 = numero de entradas.
            const uint32_t lista = GPR_U32(ctx, 4) & 0x1FFFFFFu;
            const uint32_t cuantas = GPR_U32(ctx, 5);
            static uint32_t n = 0;
            for (uint32_t i = 0; i < cuantas && i < 32u; ++i)
            {
                const uint32_t d = lista + 16u * i;
                uint32_t src, dst, size;
                std::memcpy(&src, rdram + d, 4); std::memcpy(&dst, rdram + d + 4, 4); std::memcpy(&size, rdram + d + 8, 4);
                src &= 0x1FFFFFFu;
                if (size <= 0x40000u && src + size < 0x2000000u && n++ < 200000u)
                {
                    static FILE *txt = std::fopen("sfn_dtx_llamadas.txt", "w");
                    if (txt)
                        std::fprintf(txt, "%u src=%x dst=%x size=%x ra=%x sp=%x st=%x\n", n - 1, src, dst, size,
                                     GPR_U32(ctx, 31), GPR_U32(ctx, 29), ctx->cop0_status);
                    const uint32_t hdr[3] = {src, dst | (i << 28), size};
                    std::fwrite(hdr, 4, 3, raw);
                    std::fwrite(rdram + src, 1, size, raw);
                }
            }
            std::fflush(raw);
        }
        sfnTrace_sceSifSetDma(rdram, ctx, runtime);
    }
    SFN_TRACE_STUB(sceSifDmaStat)
    SFN_TRACE_STUB(sceCdInit)
    SFN_TRACE_STUB(sceCdDiskReady)
    // SFN: registra todas las lecturas de disco y las traduce a fichero de DIRIMAGE.DAT (indice) cuando aplica.
    void sfnTrace_sceCdRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static std::vector<std::pair<uint32_t, uint32_t>> ents; static bool loaded = false;
        if (!loaded)
        {
            loaded = true;
            if (FILE *f = std::fopen((std::string(sfnCarpetaJuego(0)) + "/DIRINFO.BIN").c_str(), "rb"))
            {
                std::vector<uint8_t> d(1 << 16); const size_t n = std::fread(d.data(), 1, d.size(), f); std::fclose(f);
                uint32_t cnt = 0; std::memcpy(&cnt, d.data() + 8, 4);
                for (uint32_t i = 0; i < cnt && 0x20 + 16 * i + 16 <= n; ++i)
                {
                    uint32_t o = 0, z = 0; std::memcpy(&o, d.data() + 0x20 + 16 * i + 8, 4); std::memcpy(&z, d.data() + 0x20 + 16 * i + 12, 4);
                    ents.emplace_back(o, z);
                }
            }
        }
        const uint32_t lsn = GPR_U32(ctx, 4), sec = GPR_U32(ctx, 5), dst = GPR_U32(ctx, 6), ra = GPR_U32(ctx, 31);
        ps2_stubs::sceCdRead(rdram, ctx, runtime);
        static uint32_t count = 0; ++count;
        constexpr uint32_t kDirBase = 0x1eacdfu;
        int idx = -1;
        if (lsn >= kDirBase)
        {
            const uint64_t off = static_cast<uint64_t>(lsn - kDirBase) * 2048u;
            for (size_t i = 0; i < ents.size(); ++i)
                if (off >= ents[i].first && off < static_cast<uint64_t>(ents[i].first) + ents[i].second + 2047u) { idx = static_cast<int>(i); break; }
        }
        if (kSfnDiag && count <= 600u)
            std::cerr << "[sfn:cd] #" << count << std::hex << " lsn=0x" << lsn << " sec=0x" << sec << " dst=0x" << dst << " ra=0x" << ra << std::dec
                      << " fichero=" << idx << " -> " << GPR_U32(ctx, 2) << std::endl;
    }
    SFN_TRACE_STUB(sceCdSync)

    // Traza de sceSifCallRpc: cuenta las llamadas y cada cierto numero vuelca el estado del emulador de IOP
    // (ciclos, instrucciones, hilos, servidores RPC) para ver si los modulos del IOP avanzan.
    void sfnTraceCallRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t count = 0;
        const uint32_t clientAddr = GPR_U32(ctx, 4);
        const uint32_t rpcNum = GPR_U32(ctx, 5);
        const auto sfnR0 = std::chrono::steady_clock::now();
        if (count < 40u)
            std::cerr << "[sfn:rpcPre] #" << (count + 1) << " client=0x" << std::hex << clientAddr << " rpc#=0x" << rpcNum << " mode=" << GPR_U32(ctx, 6) << " ssize=" << GPR_U32(ctx, 8) << " rsize=" << GPR_U32(ctx, 10) << " endf=0x" << GPR_U32(ctx, 11) << std::dec << std::endl;
        ps2_syscalls::sceSifCallRpc(rdram, ctx, runtime);
        if (count < 40u)
            std::cerr << "[sfn:rpcPost] #" << (count + 1) << " us=" << std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - sfnR0).count() << std::endl;
        {
            static uint64_t tot = 0, n = 0, mx = 0; static auto last = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            const uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(now - sfnR0).count();
            tot += us; ++n; if (us > mx) mx = us;
            static std::map<uint64_t, uint32_t> hist;
            ++hist[(static_cast<uint64_t>(clientAddr) << 32) | (static_cast<uint64_t>(GPR_U32(ctx, 6) & 0xFFu) << 24) | (rpcNum & 0xFFFFFFu)];
            if (now - last > std::chrono::seconds(5))
            {
                std::cerr << "[sfn:rpcT] n=" << n << " totMs=" << tot / 1000 << " maxUs=" << mx << " last rpc#=0x" << std::hex << rpcNum << " client=0x" << clientAddr << " |";
                for (const auto &[k, c] : hist) std::cerr << " " << (k >> 32) << "/" << ((k >> 24) & 0xFF) << "/" << (k & 0xFFFFFF) << "x" << std::dec << c << std::hex;
                std::cerr << std::dec << std::endl;
                hist.clear();
                tot = 0; n = 0; mx = 0; last = now;
            }
        }
        ++count;
        if (count <= 5u || (count % 4000u) == 0u)
        {
            const auto snap = runtime->iopDebugSnapshot();
            std::cerr << "[sfn] CallRpc #" << std::dec << count << " client=0x" << std::hex << clientAddr
                      << " rpc#=0x" << rpcNum << std::dec
                      << " | IOP cycles=" << snap.emulatorCycles << " instr=" << snap.emulatorInstructions
                      << " modules=" << snap.emulatorLoadedModules << " threads=" << snap.emulatorThreads
                      << " rpcServers=" << snap.emulatorRpcServers << std::endl;
            if (count == 4000u || count == 20000u)
            {
                for (const auto &d : snap.diagnostics)
                    std::cerr << "[sfn]   diag: " << d << std::endl;
            }
        }
    }

    // El bucle de espera de lectura de "dirinfo.bin" (0x1AAF8C) llama a FUN_0013BA58 en cada vuelta y
    // nunca cede tiempo al IOP: los modulos CRI del IOP no se ejecutan, no registran su servidor RPC y la
    // lectura no termina. Aqui se da tiempo de ejecucion al IOP en cada vuelta antes de llamar a la
    // funcion original.
    void sfnDumpKernel(PS2Runtime *runtime, const char *why)
    {
        const auto ks = runtime->eeScheduler().snapshot();
        std::cerr << "[sfn] KERNEL (" << why << ") EE ciclo=" << ks.eeCycle << " proximoEvento=" << ks.nextEventCycle
                  << " ejecutando=" << ks.runningThreadId << std::endl;
        for (const auto &t : ks.threads)
            std::cerr << "[sfn]   hilo " << t.id << " pc=0x" << std::hex << t.pc << " ra=0x" << t.ra << " sp=0x" << t.sp << " entrada=0x" << t.entry << std::dec
                      << " prio=" << t.currentPriority << " estado=" << static_cast<int>(t.status)
                      << " espera=" << static_cast<int>(t.waitReason) << " waitId=" << t.waitId
                      << " wakeups=" << t.wakeupCount << std::endl;
        for (const auto &m : ks.semaphores)
            std::cerr << "[sfn]   sema " << m.id << " cuenta=" << m.count << "/" << m.maxCount
                      << " esperando=" << m.waiters << std::endl;
    }

    void sfnVsyncHook(PS2Runtime *runtime);
    bool sfnPadSample(uint8_t *st);
    PS2Runtime::RecompiledFunction g_origLock = nullptr;
    void sfnLock13a380(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t n = 0;
        sfnVsyncHook(runtime);
        ++n;
        if (n == 2000u || n == 20000u || n == 200000u)
        {
            std::cerr << "[sfn] LOCK13A380 #" << std::dec << n << " ra=0x" << std::hex << GPR_U32(ctx, 31)
                      << " sp=0x" << GPR_U32(ctx, 29) << std::dec << std::endl;
            sfnDumpKernel(runtime, "bucle de lock");
        }
        if (g_origLock) g_origLock(rdram, ctx, runtime);
    }

    // SFN: bucle de espera del sonido (0x18A9D8: do { 18c030(n); st = 18bee0(n); } while (st == 1)).
    // Cada vuelta apenas avanzaba el reloj virtual, asi que el IOP casi no avanzaba y el juego iba a 3 fps.
    // SFN: el runtime no emula el IPU, asi que los videos Sofdec no avanzan (pantalla negra).
    // Hasta reproducirlos en el PC, mwSfdGetStat informa de PLAYEND (3) tras 1,5 s en PREP/PLAYING.
    // SFN: sceGsExecLoadImage del juego (0x1018F8): a0 = paquete sceGsLoadImage (6 QW: GIFtag A+D, BITBLTBUF,
    // TRXPOS, TRXREG, TRXDIR, GIFtag IMAGE), a1 = datos. El stub del runtime lo leia como otra estructura y
    // no subia nada (faltaban Si/No, barra HP/MP, numeros y fuente). Aqui se envia tal cual por el canal GIF.
    void sfnGsExecLoadImage(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // a0/a1 pueden estar en el scratchpad (0x70000000): se leen con read32 de la memoria emulada.
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5);
        auto &mem = runtime->memory();
        static uint32_t n = 0;
        uint32_t hdr[24];
        for (uint32_t i = 0; i < 24u; ++i) hdr[i] = mem.read32(a0 + i * 4u);
        const uint32_t qwc = hdr[20] & 0x7FFFu;
        const uint32_t tot = 6u + qwc;
        static std::vector<uint8_t> buf;
        buf.resize(tot * 16u);
        uint8_t *dst = buf.data();
        std::memcpy(dst, hdr, 96u);
        if ((a1 >> 28) == 7u)
            for (uint32_t i = 0; i < qwc * 4u; ++i) { const uint32_t w = mem.read32(a1 + i * 4u); std::memcpy(dst + 96u + i * 4u, &w, 4); }
        else
            std::memcpy(dst + 96u, rdram + (a1 & 0x1FFFFFFu), qwc * 16u);
        if (++n <= 5u)
            std::cerr << "[sfn:li] a0=0x" << std::hex << a0 << " a1=0x" << a1 << " dbp=0x" << (hdr[5] & 0x3FFFu) << " psm=0x" << ((hdr[5] >> 24) & 0x3Fu) << " qwc=0x" << qwc << std::dec << std::endl;
        // SFN diagnostico (22-12, sfn_li_diag.txt): guarda los datos de cada subida grande tal como los da el juego.
        static const bool s_diagLi = [] { FILE *f = std::fopen("sfn_li_diag.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_diagLi && qwc >= 0x800u)
        {
            char nom[64];
            std::snprintf(nom, sizeof nom, "sfn_li_%04u_%04x.raw", n, hdr[5] & 0x3FFFu);
            std::fprintf(stderr, "[sfn:lidiag] #%u dbp=%x a1=%x qwc=%x\n", n, hdr[5] & 0x3FFFu, a1, qwc);
            if (FILE *f = std::fopen(nom, "wb")) { std::fwrite(dst + 96u, 1, qwc * 16u, f); std::fclose(f); }
        }
        mem.submitGifPacket(GifPathId::Path3, dst, tot * 16u, true);
        SET_GPR_U32(ctx, 2, 0u);
    }
    PS2Runtime::RecompiledFunction g_origSfdGetStat = nullptr;
    void sfnSfdGetStat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t h = GPR_U32(ctx, 4);
        if (g_origSfdGetStat) g_origSfdGetStat(rdram, ctx, runtime);
        static uint32_t lastH = 0; static bool timing = false; static std::chrono::steady_clock::time_point t0;
        const uint32_t st = GPR_U32(ctx, 2);
        static bool started = false;
        if (st == 1u || st == 2u)
        {
            if (!timing || lastH != h || g_sfnMovieNew)
            {
                timing = true; lastH = h; t0 = std::chrono::steady_clock::now(); g_sfnMovieNew = false;
                started = sfnMovieStart(static_cast<int>(g_sfnMovieId));
                std::cerr << "[sfn] video Sofdec en marcha h=0x" << std::hex << h << std::dec << " st=" << st << " pc=" << started << std::endl;
            }
            else if (started ? (sfnMovieState() >= 2) : (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(1500)))
            {
                SET_GPR_U32(ctx, 2, 3u);
                static int n = 0; if (n++ < 3) std::cerr << "[sfn] video Sofdec: se informa PLAYEND (sin IPU)" << std::endl;
            }
        }
        else timing = false;
    }
    PS2Runtime::RecompiledFunction g_origSndStatus = nullptr;
    void sfnSndStatus(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_origSndStatus) g_origSndStatus(rdram, ctx, runtime);
        static uint64_t busy = 0, calls = 0;
        if (++calls < 10u || (calls % 20000u) == 0u) std::cerr << "[sfn] snd-status #" << calls << " a0=" << GPR_U32(ctx, 4) << " -> " << GPR_U32(ctx, 2) << std::endl;
        if (GPR_U32(ctx, 2) == 1u)
        {
            runtime->eeScheduler().accountCycles(20000u);
            if ((++busy % 5000u) == 1u || busy < 5u) std::cerr << "[sfn] snd-wait #" << busy << std::endl;
        }
    }
    // SFN: voces/musica ADX. En el port el audio del juego aun no avanza (los ADXT se quedan en PLAYING para
    // siempre), y algunos guiones esperan a que acabe una voz antes de seguir (tras la batalla con Graham el
    // juego se quedaba en "For that, I thank you..."). La funcion nativa de guion 0x19c (0x20AE50) pregunta
    // el estado del canal n con 0x1DC1A0: 1-4 = sonando, 0/5/6 = terminado. Si un canal lleva mucho "sonando"
    // dentro de esa espera, se informa PLAYEND (5) para que el guion continue. (Antes 1,5 s; desde que el IOP reparte bien
    // el tiempo, el audio avanza y esto solo es una red de seguridad.)
    PS2Runtime::RecompiledFunction g_origEspSonido = nullptr, g_origEstSonido = nullptr;
    bool g_sfnEnEspSonido = false;
    void sfnEstSonido(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t canal = GPR_U32(ctx, 4);
        if (g_origEstSonido) g_origEstSonido(rdram, ctx, runtime);
        if (!g_sfnEnEspSonido || canal >= 8u) return;
        static std::chrono::steady_clock::time_point t0[8], ultimo[8];
        const auto ahora = std::chrono::steady_clock::now();
        const uint32_t st = GPR_U32(ctx, 2);
        if (st < 1u || st > 4u) { t0[canal] = {}; return; }
        if (t0[canal] == std::chrono::steady_clock::time_point{} || ahora - ultimo[canal] > std::chrono::milliseconds(500))
            t0[canal] = ahora; // espera nueva
        ultimo[canal] = ahora;
        if (ahora - t0[canal] > std::chrono::milliseconds(30000)) // 19-12: 30 s (la voz japonesa mas larga dura 22,9 s); red de seguridad: con el IOP arreglado las voces ya terminan solas
        {
            SET_GPR_U32(ctx, 2, 5u);
            static int n = 0;
            if (n++ < 20) std::cerr << "[sfn:adx] el guion espera el canal " << canal << " (estado " << st << "): se informa terminado" << std::endl;
        }
    }
    void sfnEspSonido(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_sfnEnEspSonido = true;
        if (g_origEspSonido) g_origEspSonido(rdram, ctx, runtime);
        g_sfnEnEspSonido = false;
    }
    // SFN (19-12): doblaje japones (sfn_voices.cpp).
    // 0x139218(particion a0, entrada a1, fname a2, *dir a3, *sector t0, *sectores t1): sitio de una entrada de un AFS; lo
    // usan todas las voces al arrancar. Devuelve 0 si va bien. El unico AFS del juego es SFBGM.AFS.
    PS2Runtime::RecompiledFunction g_origAfsSitio = nullptr, g_origDirSitio = nullptr, g_origDirTam = nullptr;
    void sfnAfsSitio(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // La original suma los tamanos de todas las entradas anteriores (hasta 5486 vueltas) y el planificador la puede
        // cortar a la mitad: no se puede cambiar su resultado al volver. Con voz japonesa se hace aqui todo lo que hace ella.
        const uint32_t particion = GPR_U32(ctx, 4), entrada = GPR_U32(ctx, 5);
        const auto u32 = [rdram](uint32_t d) { uint32_t v; std::memcpy(&v, rdram + (d & 0x1FFFFFFu), 4); return v; };
        const uint32_t afs = particion < 256u ? u32(0x00357040u + particion * 4u) : 0u; // 0x350000 + 28736
        uint32_t sector = 0, sectores = 0;
        if (afs < 0x00100000u || afs >= 0x01FFF000u || entrada >= u32(afs + 8u) || !sfnVocesVoz(entrada, sector, sectores))
        {
            g_origAfsSitio(rdram, ctx, runtime);
            return;
        }
        const auto poner = [rdram](uint32_t d, uint32_t v) { std::memcpy(rdram + (d & 0x1FFFFFFu), &v, 4); };
        char *nombre = reinterpret_cast<char *>(rdram + (GPR_U32(ctx, 6) & 0x1FFFFFFu));
        const char *origen = reinterpret_cast<const char *>(rdram + ((afs + 16u) & 0x1FFFFFFu));
        size_t n = 0;
        while (n < 256u && origen[n]) ++n;
        std::memmove(nombre, origen, n);
        std::memset(nombre + n, 0, 256u - n);
        poner(GPR_U32(ctx, 7), u32(afs + 272u));
        poner(GPR_U32(ctx, 8), u32(afs + 276u) + sector);
        poner(GPR_U32(ctx, 9), sectores);
        SET_GPR_U32(ctx, 2, 0u);
        ctx->pc = GPR_U32(ctx, 31);
    }
    // Tabla de DIRINFO.BIN en memoria: *(gp-29284) -> cabecera cuyo primer dato es la lista (16 bytes por entrada:
    // 0, 0, desplazamiento, tamano).
    uint32_t sfnDirDato(const uint8_t *rdram, const R5900Context *ctx, uint32_t entrada, uint32_t campo)
    {
        uint32_t p = 0;
        std::memcpy(&p, rdram + ((GPR_U32(ctx, 28) - 29284u) & 0x1FFFFFCu), 4);
        std::memcpy(&p, rdram + (p & 0x1FFFFFCu), 4);
        std::memcpy(&p, rdram + ((p + entrada * 16u + campo) & 0x1FFFFFCu), 4);
        return p;
    }
    // 0x1AAEA0(entrada a0, *fichero a1, *desplazamiento a2, *tamano a3): lo primero que hace el cargador (de uno en uno).
    void sfnDirSitio(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entrada = GPR_U32(ctx, 4), pTam = GPR_U32(ctx, 7);
        const uint32_t despl = sfnDirDato(rdram, ctx, entrada, 8u), tam = sfnDirDato(rdram, ctx, entrada, 12u);
        g_origDirSitio(rdram, ctx, runtime);
        if (const uint32_t nuevo = sfnVocesEntrada(entrada, despl, tam))
        {
            const uint32_t r = (nuevo + 2047u) & ~2047u;
            std::memcpy(rdram + (pTam & 0x1FFFFFFu), &r, 4);
        }
    }
    // 0x1AB460(entrada a0) -> tamano redondeado a sectores: para reservar memoria antes de cargar.
    void sfnDirTam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entrada = GPR_U32(ctx, 4), tam = sfnDirDato(rdram, ctx, entrada, 12u);
        g_origDirTam(rdram, ctx, runtime);
        const uint32_t r = sfnVocesTamReserva(entrada, tam);
        if (r != tam)
            SET_GPR_U32(ctx, 2, (r + 2047u) & ~2047u);
    }
    PS2Runtime::RecompiledFunction g_origPoll = nullptr;

    void sfnPollWithIopTime(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t count = 0;
        {
            // Durante el arranque: 300000 ciclos por llamada. Despues: el reloj del EE sigue al reloj real
            // (el codigo recompilado va mas lento que la consola; sin esto vblank/temporizadores iban ~10x lentos).
            uint64_t cycles = 300000u;
            if (g_sfnRealtimeClock.load(std::memory_order_acquire))
            {
                static bool started = false;
                static auto last = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();
                if (started)
                {
                    (void)now; (void)last;
                    cycles = 3000u; // SFN: tras el arranque, un sondeo cuesta solo lo que cuesta (antes >=300000 ciclos y el hilo dormia ~70 %)
                }
                started = true;
                last = now;
            }
            runtime->eeScheduler().accountCycles(static_cast<uint32_t>(cycles)); // avanza EE (vblank, timers) y el IOP
        }
        ++count;
        if (count <= 3u || count == 300u || (count % 2000u) == 0u)
        {
            uint32_t state = 0xFFFFFFFFu;
            std::memcpy(&state, rdram + 0x377E2Cu, 4);
            const auto snap = runtime->iopDebugSnapshot();
            std::cerr << "[sfn] poll #" << std::dec << count << " estado[5]=" << state
                      << " | IOP cycles=" << snap.emulatorCycles << " instr=" << snap.emulatorInstructions
                      << " threads=" << snap.emulatorThreads << " rpcServers=" << snap.emulatorRpcServers << std::endl;
            const auto ks = runtime->eeScheduler().snapshot();
            std::cerr << "[sfn]   EE ciclo=" << ks.eeCycle << " proximoEvento=" << ks.nextEventCycle
                      << " ejecutando=" << ks.runningThreadId << std::endl;
            for (const auto &t : ks.threads)
                std::cerr << "[sfn]   hilo " << t.id << " pc=0x" << std::hex << t.pc << " entrada=0x" << t.entry << std::dec
                          << " prio=" << t.currentPriority << " estado=" << static_cast<int>(t.status)
                          << " espera=" << static_cast<int>(t.waitReason) << " waitId=" << t.waitId
                          << " wakeups=" << t.wakeupCount << std::endl;
            for (const auto &m : ks.semaphores)
                std::cerr << "[sfn]   sema " << m.id << " cuenta=" << m.count << "/" << m.maxCount
                          << " esperando=" << m.waiters << std::endl;
        }
        if (count == 1u || count == 3000u)
        {
            // Tabla de funciones de servidor de CRI para la ranura 5 (5 entradas {funcion, argumento} de 8 bytes,
            // cada ranura ocupa 48 bytes) a partir de 0x40FC20.
            for (uint32_t slot = 0; slot < 7u; ++slot)
            {
                std::cerr << "[sfn] CRI ranura " << slot << ":";
                for (uint32_t i = 0; i < 5u; ++i)
                {
                    uint32_t fn = 0u, arg = 0u;
                    std::memcpy(&fn, rdram + 0x40FC20u + slot * 48u + i * 8u, 4);
                    std::memcpy(&arg, rdram + 0x40FC20u + slot * 48u + i * 8u + 4u, 4);
                    if (fn != 0u)
                        std::cerr << " [fn=0x" << std::hex << fn << " arg=0x" << arg << std::dec << "]";
                }
                std::cerr << std::endl;
            }
        }
        if (count == 2u || count == 3000u)
        {
            auto dump = [&](const char *name, uint32_t addr, uint32_t bytes)
            {
                std::cerr << "[sfn] volcado " << name << " @0x" << std::hex << addr << ":";
                for (uint32_t i = 0; i < bytes; i += 4u)
                {
                    uint32_t w = 0u;
                    std::memcpy(&w, rdram + addr + i, 4);
                    std::cerr << " " << w;
                }
                std::cerr << std::dec << std::endl;
            };
            dump("handle-0x356c00", 0x356C00u, 0x60u);
            dump("handle-0x3680c8", 0x3680C8u, 0x60u);
            for (uint32_t i = 0; i < 4u; ++i)
                dump("ranura-servidor", 0x368A80u + i * 568u, 0x50u);
        }
        if (g_origPoll)
            g_origPoll(rdram, ctx, runtime);
    }

    // FUN_001502B8: rutina de la libreria CRI para informar de errores (a0 = codigo, a1 = texto). Se imprime
    // el texto antes de llamar a la original, para ver que esta fallando en la lectura de archivos.
    PS2Runtime::RecompiledFunction g_origCriError = nullptr;

    void sfnTraceCriError(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t count = 0;
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        if (count < 40u)
        {
            ++count;
            char text[200] = {};
            if ((a1 & 0x1FFFFFFFu) + sizeof(text) < 0x2000000u)
            {
                std::memcpy(text, rdram + (a1 & 0x1FFFFFFFu), sizeof(text) - 1);
                for (char &c : text)
                    if (static_cast<unsigned char>(c) < 32u && c != 0)
                        c = '?';
            }
            std::cerr << "[sfn] CRI error a0=" << std::dec << static_cast<int32_t>(a0) << " texto=\"" << text << "\"" << std::endl;
        }
        if (g_origCriError)
            g_origCriError(rdram, ctx, runtime);
    }

    void sfnProfDump(double secs)
    {
        std::vector<std::pair<uint32_t,uint32_t>> v;
        for (int i = 0; i < 8192; ++i) { if (g_sfnProfPc[i]) v.emplace_back(g_sfnProfCnt[i], g_sfnProfPc[i]); g_sfnProfCnt[i] = 0; }
        std::sort(v.begin(), v.end(), [](auto &x, auto &y){ return x.first > y.first; });
        {
            std::vector<std::pair<uint32_t,uint64_t>> pv;
            for (int i = 0; i < 16384; ++i) { if (g_sfnPcKey[i]) pv.emplace_back(g_sfnPcCnt[i], g_sfnPcKey[i]); g_sfnPcCnt[i] = 0; }
            std::sort(pv.begin(), pv.end(), [](auto &x, auto &y){ return x.first > y.first; });
            std::cerr << "[sfn:pc] t=" << secs << " top:";
            for (size_t i = 0; i < pv.size() && i < 30; ++i) std::cerr << " " << (pv[i].second >> 32) << ":" << std::hex << (pv[i].second & 0xFFFFFFFFu) << std::dec << "x" << pv[i].first;
            std::cerr << std::endl;
        }
        std::cerr << "[sfn:prof] t=" << secs << " top:";
        for (size_t i = 0; i < v.size() && i < 40; ++i) std::cerr << " " << std::hex << v[i].second << std::dec << "x" << v[i].first;
        std::cerr << std::endl;
    }

    // Volcado de la VRAM del GS (4 MB) en momentos concretos para estudiar texturas/fuente.
    void sfnVsyncHook(PS2Runtime *runtime)
    {
        if (g_sfnRealtimeClock.load(std::memory_order_acquire)) { uint8_t padSt[32]; sfnPadSample(padSt); }
        static uint32_t n = 0;
        static const auto t0 = std::chrono::steady_clock::now();
        static int stage = 0;
        ++n;
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        {
            static double lastStat = 0.0;
            if (kSfnDiag && secs - lastStat >= 5.0)
            {
                lastStat = secs;
                const auto ks = runtime->eeScheduler().snapshot();
                std::cerr << "[sfn:perf] t=" << std::fixed << std::setprecision(1) << secs << "s hook=" << n
                          << " vsyncTick=" << runtime->eeScheduler().currentVSyncTick()
                          << " eeCycle=" << ks.eeCycle;
                { const auto is = runtime->iopDebugSnapshot(); std::cerr << " iopCyc=" << is.emulatorCycles << " iopInstr=" << is.emulatorInstructions << " iopThreads=" << is.emulatorThreads; }
                std::cerr << std::defaultfloat << std::endl;
                { static uint64_t pidle = 0, pb[16]; static uint64_t pcalls = 0; { static uint64_t pI=0,pT=0,pG=0,pN=0; { static uint64_t w0=0,w1=0,w2=0,w3=0; std::cerr << "[sfn:gst] guestMs=" << (g_sfnGuestNs-w0)/1000000 << " acctMs=" << (g_sfnAcctNs-w1)/1000000 << " ckTrue=" << (g_sfnCkTrue-w2) << " ckAll=" << (g_sfnCkAll-w3) << std::endl; w0=g_sfnGuestNs; w1=g_sfnAcctNs; w2=g_sfnCkTrue; w3=g_sfnCkAll; } { static unsigned long long q0=0,q1=0,q2=0,q3=0; std::cerr << "[sfn:iop] idleIt=" << (g_sfnIopIdleIt-q0) << " idleCyc=" << (g_sfnIopIdleCyc-q1) << " slices=" << (g_sfnIopSlices-q2) << " skips=" << (g_sfnIopSkips-q3) << std::endl; q0=g_sfnIopIdleIt; q1=g_sfnIopIdleCyc; q2=g_sfnIopSlices; q3=g_sfnIopSkips; } std::cerr << "[sfn:ms] iop=" << (g_sfnTIop-pI)/1000000 << " tmr=" << (g_sfnTTmr-pT)/1000000 << " gs=" << (g_sfnTGs-pG)/1000000 << " gsN=" << (g_sfnGsN-pN) << " subMs=" << g_sfnTSub/1000000 << " subN=" << g_sfnSubN << std::endl; pI=g_sfnTIop; pT=g_sfnTTmr; pG=g_sfnTGs; pN=g_sfnGsN; } std::cerr << "[sfn:cyc] calls=" << (g_sfnCalls - pcalls) << " idle=" << (g_sfnIdleCyc - pidle); pcalls = g_sfnCalls; pidle = g_sfnIdleCyc; for (int i = 0; i < 16; ++i) { if (g_sfnBusyCyc[i] != pb[i]) std::cerr << " t" << i << "=" << (g_sfnBusyCyc[i] - pb[i]); pb[i] = g_sfnBusyCyc[i]; } std::cerr << std::endl; }
                { static uint32_t pr[4], pw[4], pi[4]; std::cerr << "[sfn:tmr]"; for (int i = 0; i < 4; ++i) { std::cerr << " T" << i << " rd=" << (g_sfnTmrRd[i]-pr[i]) << " wr=" << (g_sfnTmrWr[i]-pw[i]) << " irq=" << (g_sfnTmrIrq[i]-pi[i]); pr[i]=g_sfnTmrRd[i]; pw[i]=g_sfnTmrWr[i]; pi[i]=g_sfnTmrIrq[i]; } std::cerr << std::endl; }
                { static uint32_t prevSys[256]; std::cerr << "[sfn:sys]"; for (int i = 0; i < 256; ++i) { const uint32_t c = g_sfnSysCnt[i]; if (c != prevSys[i]) std::cerr << " " << std::hex << i << std::dec << "x" << (c - prevSys[i]); prevSys[i] = c; } std::cerr << std::endl; }
            }
        }
        {
            static double lastProf = 0.0;
            if (secs >= 20.0) g_sfnProfOn.store(true, std::memory_order_relaxed);
            if (secs >= 20.0 && secs - lastProf >= 20.0) { lastProf = secs; sfnProfDump(secs); }
        }
        {
            static double lastKs = 0.0;
            if (secs >= 100.0 && secs - lastKs >= 50.0)
            {
                lastKs = secs;
                const auto ks = runtime->eeScheduler().snapshot();
                std::cerr << "[sfn:ks] t=" << secs << " running=" << ks.runningThreadId << std::endl;
                for (const auto &t : ks.threads)
                    std::cerr << "[sfn:ks]  thr id=" << t.id << " st=" << static_cast<int>(t.status) << " wait=" << static_cast<int>(t.waitReason)
                              << " wid=" << t.waitId << " pc=" << std::hex << t.pc << " ra=" << t.ra << " entry=" << t.entry << std::dec
                              << " prio=" << t.currentPriority << " wake=" << t.wakeupCount << " susp=" << t.suspendCount << std::endl;
                for (const auto &m : ks.semaphores)
                    std::cerr << "[sfn:ks]  sema id=" << m.id << " cnt=" << m.count << "/" << m.maxCount << " waiters=" << m.waiters << std::endl;
                for (const auto &f : ks.eventFlags)
                    std::cerr << "[sfn:ks]  flag id=" << f.id << " bits=" << std::hex << f.bits << std::dec << " waiters=" << f.waiters << std::endl;
            }
        }
        {
            // SFN: vigila si ciertas zonas de la VRAM (texturas que faltan) llegan a tener datos
            static double lastW = 0.0;
            if (secs - lastW >= 0.5)
            {
                lastW = secs;
                const uint8_t *vr = runtime->memory().getGSVRAM();
                struct Z { const char *n; uint32_t b, nb; int last; };
                static Z zs[] = {{"fnt16b0", 0x16b0, 0x40, -1}, {"t1670", 0x1670, 0x40, -1}, {"t1760", 0x1760, 0x40, -1},
                                 {"clut35b2", 0x35b2, 1, -1}, {"yesno3bd0", 0x3bd0, 0x100, -1}, {"clut3cd0", 0x3cd0, 4, -1}};
                if (vr)
                    for (Z &z : zs)
                    {
                        int nzc = 0;
                        for (uint32_t i = z.b * 256u; i < (z.b + z.nb) * 256u; i += 4) if (vr[i] | vr[i + 1] | vr[i + 2] | vr[i + 3]) ++nzc;
                        const int st = nzc == 0 ? 0 : (nzc < 64 ? 1 : 2);
                        if (st != z.last) { std::cerr << "[sfn:vw] t=" << secs << " " << z.n << " palabras!=0: " << nzc << std::endl; z.last = st; }
                    }
            }
        }
        const double marks[6] = {3.9, 4.2, 4.5, 4.8, 9.0, 10.0};
        if (stage < 6 && secs >= marks[stage] && !sfnModoRelease()) // 17-11: no en la version publicada
        {
            const uint8_t *v = runtime->memory().getGSVRAM();
            const std::string name = "gsvram_" + std::to_string(stage + 1) + ".bin";
            if (v)
            {
                if (FILE *f = std::fopen(name.c_str(), "wb"))
                {
                    std::fwrite(v, 1, PS2_GS_VRAM_SIZE, f);
                    std::fclose(f);
                    std::cerr << "[sfn] VRAM volcada en " << name << " (llamadas hook=" << n << ")" << std::endl;
                }
            }
            if (stage < 0)
            {
                const std::string rn = "eeram_" + std::to_string(stage + 1) + ".bin";
                if (FILE *f = std::fopen(rn.c_str(), "wb"))
                {
                    std::fwrite(runtime->memory().getRDRAM(), 1, 32u * 1024u * 1024u, f);
                    std::fclose(f);
                    std::cerr << "[sfn] RAM volcada en " << rn << std::endl;
                }
            }
            ++stage;
        }
    }

    // Traza generica de funciones del juego (recompiladas): imprime argumentos y resultado de las primeras
    // llamadas y luego una de cada 5000. Se guarda la funcion original para llamarla despues.
    void sfnMovieNote(uint8_t *rdram, uint32_t a0)
    {
        if (a0 >= 0x100000u && a0 < 0x1FFFFF0u) { std::memcpy(&g_sfnMovieId, rdram + a0, 4); g_sfnMovieNew = true; if (g_sfnVid0T < 0) g_sfnVid0T = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_sfnT00).count(); std::cerr << "[sfn:mov] el juego pide el video " << g_sfnMovieId << std::endl; }
    }
    // Prueba (19-12, sfn_voces_estres.txt, solo desarrollo): con una partida en marcha arranca voces al azar en su canal
    // (1) por las funciones del juego; un tercio enteras y el resto cortadas enseguida, como al saltar los dialogos.
    // Una llamada por fotograma. El planificador puede cortarlas: se vuelve por una direccion libre (kVuelta) que repone los
    // registros y repite la funcion de la que se partio.
    constexpr uint32_t kEstresVuelta = 0x1DC108u, kEstresDesde = 0x1ACC60u;
    R5900Context g_estresAntes{};
    int g_estresLlamada = 0; // 0 libre, 1 en marcha, 2 ha vuelto
    uint32_t g_estresV0 = 0;
    void sfnEstresVuelta(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_estresV0 = GPR_U32(ctx, 2);
        *ctx = g_estresAntes;
        ctx->pc = kEstresDesde;
        g_estresLlamada = 2;
    }
    // true: hay una llamada a medias y el gancho debe volver sin hacer nada mas.
    bool sfnVocesEstres(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool prueba = !sfnModoRelease() && std::filesystem::exists("sfn_voces_estres.txt");
        if (!prueba || g_sfnLecturaMando.load() < 3600u || sfnMovieState() == 1)
            return false;
        using reloj = std::chrono::steady_clock;
        static uint32_t azar = 20261219u, entrada = 0, marco = 0, limite = 0, pedida = 0;
        static uint32_t enteras = 0, cortadas = 0, colgadas = 0;
        static bool sonando = false;
        static reloj::time_point t0;
        const auto otro = [] { azar = azar * 1664525u + 1013904223u; return azar >> 8; };
        const auto llamar = [&](uint32_t dir) -> bool
        {
            pedida = dir;
            g_estresAntes = *ctx;
            g_estresLlamada = 1;
            SET_GPR_U32(ctx, 4, 1u);
            SET_GPR_U32(ctx, 29, GPR_U32(ctx, 29) - 512u);
            SET_GPR_U32(ctx, 31, kEstresVuelta);
            ctx->pc = dir;
            runtime->lookupFunction(dir)(rdram, ctx, runtime);
            return true;
        };
        if (g_estresLlamada == 2)
        {
            g_estresLlamada = 0;
            if (pedida != 0x1DC1A0u) return false;
            const uint32_t st = g_estresV0;
            const double s = std::chrono::duration<double>(reloj::now() - t0).count();
            const bool fin = st == 0u || st == 5u || st == 6u;
            if (!fin && limite == 0u && s < 40.0) return false;
            if (!fin && limite != 0u && marco < limite) return false;
            if (fin) ++enteras;
            else if (limite != 0u) ++cortadas;
            else ++colgadas;
            if (limite == 0u || fin)
                std::fprintf(stderr, "[sfn:estres] voz %u %s en %.2f s (estado %u)\n", entrada, fin ? "termina" : "COLGADA", s, st);
            if (((enteras + cortadas + colgadas) % 25u) == 0u)
                std::fprintf(stderr, "[sfn:estres] enteras %u, cortadas %u, colgadas %u\n", enteras, cortadas, colgadas);
            sonando = false;
            return false;
        }
        if (g_estresLlamada != 0) return false;
        ++marco;
        if (sonando) return llamar(0x1DC1A0u);
        entrada = 26u + otro() % 5461u;
        limite = (otro() % 3u) == 0u ? 0u : marco + 1u + otro() % 25u;
        std::memcpy(rdram + 0x00451420u + 36u + 104u + 16u, &entrada, 4); // lo que hace 0x1DBFC0; 0x1DC020 para la anterior
        t0 = reloj::now();
        sonando = true;
        return llamar(0x1DC020u);
    }

#define SFN_TRACE_GUEST(TAG, ADDR)                                                                          \
    PS2Runtime::RecompiledFunction g_orig_##TAG = nullptr;                                                   \
    void sfnGuest_##TAG(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                              \
    {                                                                                                        \
        static uint32_t count = 0;                                                                           \
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5), a2 = GPR_U32(ctx, 6), a3 = GPR_U32(ctx, 7), \
                       ra = GPR_U32(ctx, 31);                                                                \
        if ((ADDR) == 0x19EFC0) sfnVsyncHook(runtime);                                                       \
        if ((ADDR) == 0x1AF430) sfnMovieNote(rdram, a0);                                                     \
        if ((ADDR) == kEstresDesde && sfnVocesEstres(rdram, ctx, runtime)) return;                           \
        static uint32_t entries = 0;                                                                         \
        if (kSfnDiag && #TAG[0] == 'V' && ++entries <= 8u)                                                               \
            std::cerr << "[sfn] ENTRA " #TAG " #" << std::dec << entries << std::hex << " ra=0x" << ra     \
                      << " a0=0x" << a0 << " sp=0x" << GPR_U32(ctx, 29) << " gp=0x" << GPR_U32(ctx, 28)    \
                      << std::dec << std::endl;                                                              \
        if (g_orig_##TAG)                                                                                    \
            g_orig_##TAG(rdram, ctx, runtime);                                                               \
        ++count;                                                                                             \
        if (kSfnDiag && (count <= 6u || (count % 5000u) == 0u || (#TAG[0] == 'U' && count <= 300u)))                     \
        {                                                                                                    \
            std::cerr << "[sfn] " #TAG " #" << std::dec << count << std::hex << " ra=0x" << ra               \
                      << " a0=0x" << a0 << " a1=0x" << a1 << " a2=0x" << a2 << " a3=0x" << a3               \
                      << " -> v0=0x" << GPR_U32(ctx, 2) << std::dec << std::endl;                            \
            if (a0 >= 0x100000u && a0 < 0x1F00000u && #TAG[0] == 'S')                                        \
            {                                                                                                \
                std::cerr << "[sfn]   slot@a0:";                                                             \
                for (uint32_t i = 0; i < 0x60u; i += 4u)                                                     \
                {                                                                                            \
                    uint32_t w = 0u;                                                                         \
                    std::memcpy(&w, rdram + a0 + i, 4);                                                      \
                    std::cerr << " " << std::hex << w;                                                       \
                }                                                                                            \
                std::cerr << std::dec << std::endl;                                                          \
            }                                                                                                \
        }                                                                                                    \
    }

    SFN_TRACE_GUEST(Slot, 0x1501A0)
    SFN_TRACE_GUEST(F14ffd0, 0x14FFD0)
    SFN_TRACE_GUEST(F150098, 0x150098)
    SFN_TRACE_GUEST(F14fea8, 0x14FEA8)
    SFN_TRACE_GUEST(F138888, 0x138888)
    SFN_TRACE_GUEST(F137e18, 0x137E18)
    SFN_TRACE_GUEST(F139098, 0x139098)
    SFN_TRACE_GUEST(F138448, 0x138448)
    SFN_TRACE_GUEST(F138308, 0x138308)
    SFN_TRACE_GUEST(F1383c0, 0x1383C0)
    SFN_TRACE_GUEST(F136b28, 0x136B28)
    SFN_TRACE_GUEST(F157290, 0x157290)
    SFN_TRACE_GUEST(F14f810, 0x14F810)
    SFN_TRACE_GUEST(F1410b0, 0x1410B0)
    SFN_TRACE_GUEST(F141c80, 0x141C80)
    SFN_TRACE_GUEST(F140d40, 0x140D40)

#define SFN_TRACE_THR(TAG, ADDR, LIMIT)                                                                     \
    PS2Runtime::RecompiledFunction g_orig_##TAG = nullptr;                                                   \
    void sfnGuest_##TAG(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                              \
    {                                                                                                        \
        static uint32_t count = 0;                                                                           \
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5), ra = GPR_U32(ctx, 31);                   \
        uint32_t w4 = 0u, w8 = 0u;                                                                           \
        if (a0 >= 0x100000u && a0 < 0x1FFFFF0u) { std::memcpy(&w4, rdram + a0 + 4, 4); std::memcpy(&w8, rdram + a0 + 20, 4); } \
        if (g_orig_##TAG)                                                                                    \
            g_orig_##TAG(rdram, ctx, runtime);                                                               \
        ++count;                                                                                             \
        if (kSfnDiag && count <= (LIMIT))                                                                                \
            std::cerr << "[sfn] THR " #TAG " #" << std::dec << count << std::hex << " ra=0x" << ra         \
                      << " a0=0x" << a0 << " a1=0x" << a1 << " [a0+4]=0x" << w4 << " [prio+20]=0x" << w8      \
                      << " -> v0=0x" << GPR_U32(ctx, 2) << std::dec << std::endl;                            \
    }

    // 0x102320: ReferThreadStatus(tid, status*). El runtime da prioridad 0 al hilo principal, pero el juego
    // copia esa prioridad a los hilos que crea (servidores CRI) y CreateThread rechaza 0 (KE_ILLEGAL_PRIORITY).
    PS2Runtime::RecompiledFunction g_origReferThreadStatus = nullptr;
    void sfnReferThreadStatus(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t status = GPR_U32(ctx, 5);
        if (g_origReferThreadStatus)
            g_origReferThreadStatus(rdram, ctx, runtime);
        static uint32_t n = 0;
        if (status >= 0x100000u && status < 0x1FFFFC0u)
        {
            uint32_t cur = 0u, ini = 0u;
            std::memcpy(&cur, rdram + status + 24, 4);
            std::memcpy(&ini, rdram + status + 20, 4);
            if (cur == 0u)
            {
                const uint32_t one = 1u;
                std::memcpy(rdram + status + 24, &one, 4);
                if (ini == 0u)
                    std::memcpy(rdram + status + 20, &one, 4);
                if (++n <= 5u)
                    std::cerr << "[sfn] ReferThreadStatus: prioridad 0 -> 1" << std::endl;
            }
        }
    }
    SFN_TRACE_THR(ThCreate, 0x102220, 60)

#define SFN_TRACE_ENTRY(TAG, ADDR)                                                                          \
    PS2Runtime::RecompiledFunction g_orig_##TAG = nullptr;                                                   \
    void sfnGuest_##TAG(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                              \
    {                                                                                                        \
        if (kSfnDiag) std::cerr << "[sfn] ENTRADA " #TAG " ra=0x" << std::hex << GPR_U32(ctx, 31) << " a0=0x" << GPR_U32(ctx, 4) \
                  << " sp=0x" << GPR_U32(ctx, 29) << std::dec << " hiloActual=" << runtime->eeScheduler().snapshot().runningThreadId << std::endl; \
        if (g_orig_##TAG) g_orig_##TAG(rdram, ctx, runtime);                                                 \
    }
    SFN_TRACE_ENTRY(XExitThread, 0x102250)
    SFN_TRACE_ENTRY(XExitDelete, 0x102260)
    SFN_TRACE_ENTRY(XTerminate, 0x102270)
    SFN_TRACE_ENTRY(XITerminate, 0x102280)
    SFN_TRACE_ENTRY(XSuspend, 0x1023A0)


    // Traza generica de syscalls: primeras 4 llamadas de cada stub (numero, a0-a2, ra).
#define SFN_SYS(ADDR, NUM)                                                                                   \
    PS2Runtime::RecompiledFunction g_origSys_##ADDR = nullptr;                                               \
    void sfnSys_##ADDR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                               \
    {                                                                                                        \
        static uint32_t count = 0;                                                                           \
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5), a2 = GPR_U32(ctx, 6), ra = GPR_U32(ctx, 31); \
        if (g_origSys_##ADDR)                                                                                \
            g_origSys_##ADDR(rdram, ctx, runtime);                                                           \
        if (++count <= 4u)                                                                                   \
            std::cerr << "[sfn] SYS " << std::dec << (NUM) << std::hex << " stub=0x" << (0x##ADDR) << " ra=0x" << ra \
                      << " a0=0x" << a0 << " a1=0x" << a1 << " a2=0x" << a2 << " -> v0=0x" << GPR_U32(ctx, 2) \
                      << std::dec << std::endl;                                                              \
    }
    SFN_SYS(1001C4, 60)
    SFN_SYS(1001E0, 61)
    SFN_SYS(100220, 35)
    SFN_SYS(100D20, 128)
    SFN_SYS(102000, 0)
    SFN_SYS(102010, 1)
    SFN_SYS(102020, 2)
    SFN_SYS(102030, 3)
    SFN_SYS(102040, 4)
    SFN_SYS(102050, 5)
    SFN_SYS(102060, 6)
    SFN_SYS(102070, 7)
    SFN_SYS(102080, 8)
    SFN_SYS(102090, 9)
    SFN_SYS(1020A0, 10)
    SFN_SYS(1020B0, 11)
    SFN_SYS(1020C0, 12)
    SFN_SYS(1020D0, 13)
    SFN_SYS(1020E0, 14)
    SFN_SYS(1020F0, 15)
    SFN_SYS(102120, 17)
    SFN_SYS(102150, 19)
    SFN_SYS(102170, 21)
    SFN_SYS(102180, 22)
    SFN_SYS(102190, 23)
    SFN_SYS(1021A0, 252)
    SFN_SYS(1021B0, 253)
    SFN_SYS(1021C0, -26)
    SFN_SYS(1021D0, -27)
    SFN_SYS(1021E0, -28)
    SFN_SYS(1021F0, -29)
    SFN_SYS(102200, -254)
    SFN_SYS(102210, -255)
    SFN_SYS(102230, 33)
    SFN_SYS(102240, 34)
    SFN_SYS(102250, 35)
    SFN_SYS(102260, 36)
    SFN_SYS(102270, 37)
    SFN_SYS(102280, -38)
    SFN_SYS(102290, 39)
    SFN_SYS(1022A0, 40)
    SFN_SYS(1022C0, -42)
    SFN_SYS(1022D0, 43)
    SFN_SYS(1022E0, -44)
    SFN_SYS(1022F0, 45)
    SFN_SYS(102300, -46)
    SFN_SYS(102310, 47)
    SFN_SYS(102330, -49)
    SFN_SYS(102370, 53)
    SFN_SYS(102380, -54)
    SFN_SYS(102390, 55)
    SFN_SYS(1023A0, -56)
    SFN_SYS(1023B0, 57)
    SFN_SYS(1023C0, -58)
    SFN_SYS(1023D0, 59)
    SFN_SYS(1023E0, 60)
    SFN_SYS(1023F0, 61)
    SFN_SYS(102400, 62)
    SFN_SYS(102410, 63)
    SFN_SYS(102420, 64)
    SFN_SYS(102430, 65)
    SFN_SYS(102470, 69)
    SFN_SYS(102480, -70)
    SFN_SYS(102490, 71)
    SFN_SYS(1024A0, -72)
    SFN_SYS(1024B0, 73)
    SFN_SYS(1024C0, 74)
    SFN_SYS(1024D0, 75)
    SFN_SYS(1024E0, 76)
    SFN_SYS(1024F0, 77)
    SFN_SYS(102500, 78)
    SFN_SYS(102510, 79)
    SFN_SYS(102520, 80)
    SFN_SYS(102530, 81)
    SFN_SYS(102540, 82)
    SFN_SYS(102550, -83)
    SFN_SYS(102560, 84)
    SFN_SYS(102570, -85)
    SFN_SYS(102580, 86)
    SFN_SYS(102590, 87)
    SFN_SYS(1025A0, -88)
    SFN_SYS(1025B0, 89)
    SFN_SYS(1025C0, -90)
    SFN_SYS(1025D0, 91)
    SFN_SYS(1025E0, 92)
    SFN_SYS(1025F0, -92)
    SFN_SYS(102600, 93)
    SFN_SYS(102610, -93)
    SFN_SYS(102620, 94)
    SFN_SYS(102630, -94)
    SFN_SYS(102640, 95)
    SFN_SYS(102650, -95)
    SFN_SYS(102660, 96)
    SFN_SYS(102670, 97)
    SFN_SYS(102680, 98)
    SFN_SYS(102690, 99)
    SFN_SYS(1026A0, 100)
    SFN_SYS(1026B0, 102)
    SFN_SYS(1026C0, -103)
    SFN_SYS(1026D0, -104)
    SFN_SYS(1026E0, -106)
    SFN_SYS(1026F0, 107)
    SFN_SYS(102700, 108)
    SFN_SYS(102710, 109)
    SFN_SYS(102720, 110)
    SFN_SYS(102730, 111)
    SFN_SYS(102740, 112)
    SFN_SYS(102750, -112)
    SFN_SYS(102760, 113)
    SFN_SYS(102770, -113)
    SFN_SYS(102780, 114)
    SFN_SYS(102790, 115)
    SFN_SYS(1027A0, 116)
    SFN_SYS(1027B0, 117)
    SFN_SYS(1027C0, 118)
    SFN_SYS(1027D0, -118)
    SFN_SYS(1027E0, 119)
    SFN_SYS(1027F0, -119)
    SFN_SYS(102800, 120)
    SFN_SYS(102810, -120)
    SFN_SYS(102820, 121)
    SFN_SYS(102830, 122)
    SFN_SYS(102840, 123)
    SFN_SYS(102850, 124)
    SFN_SYS(102860, 125)
    SFN_SYS(102870, 126)
    SFN_SYS(102880, 127)
    SFN_SYS(102890, 130)
    SFN_SYS(1032F4, -47)
    SFN_SYS(10340C, -47)
    SFN_TRACE_THR(ThChgPri, 0x1022B0, 12)
    SFN_TRACE_GUEST(Tick13b918, 0x13B918)
    SFN_TRACE_GUEST(Mode13b018, 0x13B018)
    SFN_TRACE_GUEST(F13ba70, 0x13BA70)
    SFN_TRACE_GUEST(F13bba0, 0x13BBA0)
    SFN_TRACE_GUEST(F13bb78, 0x13BB78)
    SFN_TRACE_THR(IntcA, 0x102100, 30)
    SFN_TRACE_THR(IntcB, 0x102110, 30)
    SFN_TRACE_THR(DmacA, 0x102130, 30)
    SFN_TRACE_THR(DmacB, 0x102140, 30)
    SFN_TRACE_THR(EnIntc, 0x102160, 30)
    SFN_TRACE_THR(SemaWait, 0x102460, 30)
    SFN_TRACE_THR(SemaSig, 0x102440, 30)
    SFN_TRACE_THR(SemaISig, 0x102450, 30)
    SFN_TRACE_GUEST(H1032e8, 0x1032E8)
    SFN_TRACE_GUEST(T103120, 0x103120)
    SFN_TRACE_GUEST(W13baf8, 0x13BAF8)
    SFN_TRACE_GUEST(W13ab10, 0x13AB10)
    SFN_TRACE_GUEST(W13ab78, 0x13AB78)
    SFN_TRACE_GUEST(Sd13b2b0, 0x13B2B0)
    SFN_TRACE_GUEST(Sd13b300, 0x13B300)
    SFN_TRACE_GUEST(Sd13bf38, 0x13BF38)
    SFN_TRACE_GUEST(Sd13b608, 0x13B608)
    SFN_TRACE_GUEST(Sd13b468, 0x13B468)
    SFN_TRACE_THR(ThEntry5C8, 0x13A5C8, 5)
    SFN_TRACE_THR(ThEntry6B8, 0x13A6B8, 5)

    PS2Runtime::RecompiledFunction g_origSrv7C0 = nullptr;
    void sfnSrv7C0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint64_t f0 = 0, f1 = 0, st = 0;
        std::memcpy(&f0, rdram + 0x35A878u, 8);
        std::memcpy(&f1, rdram + 0x35A880u, 8);
        std::memcpy(&st, rdram + 0x35A880u + 0x8u, 8);
        std::cerr << "[sfn] SRV7C0 entrada: flagSalida[0x35A878]=" << f0 << " [0x35A880]=" << f1 << " [0x35A888]=" << st << std::endl;
        if (g_origSrv7C0)
            g_origSrv7C0(rdram, ctx, runtime);
        std::cerr << "[sfn] SRV7C0 SALE (el hilo servidor termino)" << std::endl;
    }
    SFN_TRACE_THR(ThEntry8B0, 0x13A8B0, 5)
    SFN_TRACE_THR(ThIWakeup, 0x102360, 60)
    SFN_TRACE_THR(ThStart, 0x103560, 60)
    SFN_TRACE_THR(ThWakeup, 0x102350, 60)
    SFN_TRACE_THR(ThSleep, 0x102340, 60)
    SFN_TRACE_GUEST(F136c18, 0x136C18)
    SFN_TRACE_GUEST(G14A220, 0x14A220)
    SFN_TRACE_GUEST(G14A5E8, 0x14A5E8)
    SFN_TRACE_GUEST(G14C570, 0x14C570)
    SFN_TRACE_GUEST(G14C718, 0x14C718)
    SFN_TRACE_GUEST(G14E190, 0x14E190)
    SFN_TRACE_GUEST(G14E320, 0x14E320)
    SFN_TRACE_GUEST(G1395A0, 0x1395A0)
    SFN_TRACE_GUEST(G14F380, 0x14F380)
    SFN_TRACE_GUEST(G142498, 0x142498)
    SFN_TRACE_GUEST(G142850, 0x142850)
    SFN_TRACE_GUEST(G1420A0, 0x1420A0)
    SFN_TRACE_GUEST(G142040, 0x142040)
    SFN_TRACE_GUEST(G14D3E0, 0x14D3E0)
    SFN_TRACE_GUEST(G14CDF8, 0x14CDF8)
    SFN_TRACE_GUEST(G1672D8, 0x1672D8)
    SFN_TRACE_GUEST(G1AF430, 0x1AF430)
    SFN_TRACE_GUEST(H1667a8, 0x1667A8)
    SFN_TRACE_GUEST(H1672b0, 0x1672B0)
    SFN_TRACE_GUEST(H153a50, 0x153A50)
    SFN_TRACE_GUEST(H16f958, 0x16F958)
    SFN_TRACE_GUEST(H167780, 0x167780)
    SFN_TRACE_GUEST(H16bf10, 0x16BF10)
    SFN_TRACE_GUEST(H16ca48, 0x16CA48)
    SFN_TRACE_GUEST(H167718, 0x167718)
    SFN_TRACE_GUEST(H167670, 0x167670)
    SFN_TRACE_GUEST(H166f28, 0x166F28)
    SFN_TRACE_GUEST(H16a718, 0x16A718)
    SFN_TRACE_GUEST(H17ff40, 0x17FF40)
    SFN_TRACE_GUEST(H17ffa8, 0x17FFA8)
    SFN_TRACE_GUEST(H17ffe8, 0x17FFE8)
    SFN_TRACE_GUEST(H17fea8, 0x17FEA8)
    SFN_TRACE_GUEST(H171bf0, 0x171BF0)
    SFN_TRACE_GUEST(H180430, 0x180430)
    SFN_TRACE_GUEST(H15fc60, 0x15FC60)
    SFN_TRACE_GUEST(H184468, 0x184468)
    SFN_TRACE_GUEST(H181260, 0x181260)
    SFN_TRACE_GUEST(U1a7dc0, 0x1A7DC0)
    SFN_TRACE_GUEST(U1a7d50, 0x1A7D50)
    SFN_TRACE_GUEST(U1a7b00, 0x1A7B00)
    SFN_TRACE_GUEST(U1a7c40, 0x1A7C40)
    SFN_TRACE_GUEST(U1a70e0, 0x1A70E0)
    SFN_TRACE_GUEST(U1a5340, 0x1A5340)
    SFN_TRACE_GUEST(U199ec0, 0x199EC0)
    SFN_TRACE_GUEST(U199c60, 0x199C60)
    SFN_TRACE_GUEST(U1018f8, 0x1018F8)
    SFN_TRACE_GUEST(U199900, 0x199900)
    SFN_TRACE_GUEST(U199560, 0x199560)
    SFN_TRACE_GUEST(U26daf0, 0x26DAF0)
    SFN_TRACE_GUEST(U1a8040, 0x1A8040)
    SFN_TRACE_GUEST(U1a8110, 0x1A8110)
    SFN_TRACE_GUEST(U26d720, 0x26D720)
    SFN_TRACE_GUEST(U26d740, 0x26D740)
    SFN_TRACE_GUEST(U1a6770, 0x1A6770)
    SFN_TRACE_GUEST(U1b0860, 0x1B0860)
    SFN_TRACE_GUEST(U1b3fb0, 0x1B3FB0)
    SFN_TRACE_GUEST(U1afeb0, 0x1AFEB0)
    SFN_TRACE_GUEST(U1a12c0, 0x1A12C0)
    SFN_TRACE_GUEST(U1a7630, 0x1A7630)
    SFN_TRACE_GUEST(U1a77b0, 0x1A77B0)
    SFN_TRACE_GUEST(U1a78e0, 0x1A78E0)
    SFN_TRACE_GUEST(U1a8990, 0x1A8990)
    SFN_TRACE_GUEST(U1a7a20, 0x1A7A20)
    SFN_TRACE_GUEST(U1a8330, 0x1A8330)
    SFN_TRACE_GUEST(U1d7480, 0x1D7480)
    SFN_TRACE_GUEST(U1309e0, 0x1309E0)
    SFN_TRACE_GUEST(Hmov16a3f8, 0x16A3F8)
    SFN_TRACE_GUEST(Hmov169d00, 0x169D00)
    SFN_TRACE_GUEST(H1757a8, 0x1757A8)
    SFN_TRACE_GUEST(H161e18, 0x161E18)
    SFN_TRACE_GUEST(H161e90, 0x161E90)
    SFN_TRACE_GUEST(H169188, 0x169188)
    SFN_TRACE_GUEST(H169678, 0x169678)
    SFN_TRACE_GUEST(H1750d8, 0x1750D8)
    SFN_TRACE_GUEST(H175140, 0x175140)
    SFN_TRACE_GUEST(H175200, 0x175200)
    SFN_TRACE_GUEST(H175558, 0x175558)
    SFN_TRACE_GUEST(H175590, 0x175590)
    SFN_TRACE_GUEST(H1750c8, 0x1750C8)
    SFN_TRACE_GUEST(V1a0f20, 0x1A0F20)
    SFN_TRACE_GUEST(V1a0e50, 0x1A0E50)
    SFN_TRACE_GUEST(V1a9da0, 0x1A9DA0)
    SFN_TRACE_GUEST(V1acab0, 0x1ACAB0)
    SFN_TRACE_GUEST(V1aa1e0, 0x1AA1E0)
    SFN_TRACE_GUEST(V1a1360, 0x1A1360)
    SFN_TRACE_GUEST(V1ab050, 0x1AB050)
    SFN_TRACE_GUEST(V1aa9f0, 0x1AA9F0)
    SFN_TRACE_GUEST(V118458, 0x118458)
    SFN_TRACE_GUEST(V18a9a8, 0x18A9A8)
    SFN_TRACE_GUEST(V18c030, 0x18C030)
    SFN_TRACE_GUEST(V1180d0, 0x1180D0)
    SFN_TRACE_GUEST(V18c278, 0x18C278)
    SFN_TRACE_GUEST(V1ad550, 0x1AD550)
    SFN_TRACE_GUEST(V18a828, 0x18A828)
    SFN_TRACE_GUEST(V1acc60, 0x1ACC60)



    PS2Runtime::RecompiledFunction g_orig_MpsGet = nullptr;
    void sfnGuest_MpsGet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t p = 0; std::memcpy(&p, rdram + 0x379758u, 4);
        std::cerr << "[sfn:mps] pool=0x" << std::hex << p;
        if (p && (p & 0x1FFFFFFu) + 16u + 8u * 256u < 0x2000000u)
        {
            p &= 0x1FFFFFFu; uint32_t c = 0; std::memcpy(&c, rdram + p + 12u, 4); std::cerr << " n=" << std::dec << c << " st:";
            for (uint32_t i = 0; i < 8u; ++i) { uint32_t w = 0; std::memcpy(&w, rdram + p + 16u + 256u * i, 4); std::cerr << " " << w; }
        }
        if (g_orig_MpsGet) g_orig_MpsGet(rdram, ctx, runtime);
        std::cerr << " -> 0x" << std::hex << GPR_U32(ctx, 2) << std::dec << std::endl;
    }

    PS2Runtime::RecompiledFunction g_orig_SfdInit = nullptr;
    void sfnGuest_SfdInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4) & 0x1FFFFFFu;
        static int n = 0;
        if (++n <= 5)
        {
            uint32_t g = 0; std::memcpy(&g, rdram + 0x37B610u, 4);
            std::cerr << "[sfn:sfdinit] g37b610=0x" << std::hex << g << " prm:";
            for (uint32_t i = 0; i < 0x48u; i += 4u) { uint32_t w = 0; std::memcpy(&w, rdram + a0 + i, 4); std::cerr << " " << w; }
            std::cerr << std::dec << std::endl;
        }
        if (g_orig_SfdInit) g_orig_SfdInit(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction g_orig_SfdErr = nullptr;
    void sfnGuest_SfdErr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static int n = 0;
        if (++n <= 20)
        {
            std::cerr << "[sfn:sfderr] ra=0x" << std::hex << GPR_U32(ctx, 31) << " a0=0x" << GPR_U32(ctx, 4) << " a1=0x" << GPR_U32(ctx, 5) << " slots:";
            for (uint32_t i = 0; i < 8u; ++i) { uint32_t w = 0; std::memcpy(&w, rdram + 0x37B5CCu + 4u * i, 4); std::cerr << " " << w; }
            std::cerr << std::dec << std::endl;
        }
        if (g_orig_SfdErr) g_orig_SfdErr(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction g_orig_Err16ea50 = nullptr;
    void sfnGuest_Err16ea50(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static int n = 0;
        const uint32_t a0 = GPR_U32(ctx, 4);
        if (++n <= 80 && a0 < 0x1FF0000u)
        {
            char buf[160]; size_t i = 0;
            for (; i < 159 && rdram[a0 + i]; ++i) buf[i] = static_cast<char>(rdram[a0 + i]);
            buf[i] = 0;
            std::cerr << "[sfn:err] ra=0x" << std::hex << GPR_U32(ctx, 31) << std::dec << " " << buf << std::endl;
        }
        if (g_orig_Err16ea50) g_orig_Err16ea50(rdram, ctx, runtime);
    }

    SFN_TRACE_GUEST(G1ACAC0, 0x1ACAC0)
    SFN_TRACE_GUEST(V19efc0, 0x19EFC0)
    SFN_TRACE_GUEST(V1afd30, 0x1AFD30)
    SFN_TRACE_GUEST(V13ba40, 0x13BA40)
    SFN_TRACE_GUEST(V1573e8, 0x1573E8)
    SFN_TRACE_GUEST(V13aac0, 0x13AAC0)
    SFN_TRACE_GUEST(V19f920, 0x19F920)
    SFN_TRACE_GUEST(V1acbe0, 0x1ACBE0)

    // 0x10B3B8: sceSifLoadModuleBuffer(iopAddr, argLen, args)
    // 0x10B3D8: variante con 4 argumentos (a3 = int* resultado del arranque del modulo).
    //
    // OJO: este juego copia el IRX por DMA a la memoria del IOP y luego pide cargarlo pasando una
    // direccion del IOP. El runtime, en cambio, interpreta ese argumento como direccion de la RAM
    // de la EE. Aqui se lee el IRX de la memoria del IOP, se copia a un buffer temporal de la EE y
    // se le pasa al emulador de IOP con esa direccion.
    void sfnLoadModuleBuffer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t iopAddr = GPR_U32(ctx, 4);
        const uint32_t argLen = GPR_U32(ctx, 5);
        const uint32_t caller = GPR_U32(ctx, 31);

        int32_t moduleId = -1;
        int32_t startResult = -1;
        const char *why = "ok";

        // Cabecera ELF32 (52 bytes) y tamano total = max(fin de tablas, fin de segmentos/secciones).
        uint8_t hdr[52] = {};
        if (!runtime->readIopMemory(iopAddr, hdr, sizeof(hdr)))
        {
            why = "no se pudo leer la cabecera en memoria del IOP";
        }
        else
        {
            auto rd16 = [&](size_t o) { return static_cast<uint32_t>(hdr[o] | (hdr[o + 1] << 8)); };
            auto rd32 = [&](size_t o) { return static_cast<uint32_t>(hdr[o] | (hdr[o + 1] << 8) | (hdr[o + 2] << 16) | (static_cast<uint32_t>(hdr[o + 3]) << 24)); };
            const uint32_t phoff = rd32(28), shoff = rd32(32);
            const uint32_t phentsize = rd16(42), phnum = rd16(44), shentsize = rd16(46), shnum = rd16(48);
            uint64_t total = 52u;
            total = std::max<uint64_t>(total, uint64_t(phoff) + uint64_t(phentsize) * phnum);
            total = std::max<uint64_t>(total, uint64_t(shoff) + uint64_t(shentsize) * shnum);
            // Los segmentos pueden terminar mas alla de las tablas.
            for (uint32_t i = 0; i < phnum && phentsize >= 32u && total < (1u << 20); ++i)
            {
                uint8_t ph[32] = {};
                if (!runtime->readIopMemory(iopAddr + phoff + i * phentsize, ph, sizeof(ph)))
                    break;
                const uint32_t off = static_cast<uint32_t>(ph[4] | (ph[5] << 8) | (ph[6] << 16) | (static_cast<uint32_t>(ph[7]) << 24));
                const uint32_t fsz = static_cast<uint32_t>(ph[16] | (ph[17] << 8) | (ph[18] << 16) | (static_cast<uint32_t>(ph[19]) << 24));
                total = std::max<uint64_t>(total, uint64_t(off) + fsz);
            }
            for (uint32_t i = 0; i < shnum && shentsize >= 40u && total < (1u << 20); ++i)
            {
                uint8_t sh[40] = {};
                if (!runtime->readIopMemory(iopAddr + shoff + i * shentsize, sh, sizeof(sh)))
                    break;
                const uint32_t type = static_cast<uint32_t>(sh[4] | (sh[5] << 8) | (sh[6] << 16) | (static_cast<uint32_t>(sh[7]) << 24));
                if (type == 8u) // SHT_NOBITS
                    continue;
                const uint32_t off = static_cast<uint32_t>(sh[16] | (sh[17] << 8) | (sh[18] << 16) | (static_cast<uint32_t>(sh[19]) << 24));
                const uint32_t sz = static_cast<uint32_t>(sh[20] | (sh[21] << 8) | (sh[22] << 16) | (static_cast<uint32_t>(sh[23]) << 24));
                total = std::max<uint64_t>(total, uint64_t(off) + sz);
            }

            if (total > (1u << 20))
            {
                why = "tamano de IRX absurdo";
            }
            else
            {
                const uint32_t size = static_cast<uint32_t>(total);
                std::vector<uint8_t> image(size);
                // Zona de la RAM de la EE que se usa solo de forma temporal. NO se usa guestMalloc porque
                // su monton empieza junto al buffer donde el juego tiene la tabla de MODULES.BIN y la
                // pisaba. Se guarda lo que haya y se restaura al terminar.
                constexpr uint32_t kScratchEe = 0x01D00000u;
                if (!runtime->readIopMemory(iopAddr, image.data(), size))
                {
                    why = "no se pudo leer el IRX completo";
                }
                else
                {
                    std::vector<uint8_t> saved(rdram + kScratchEe, rdram + kScratchEe + size);
                    std::memcpy(rdram + kScratchEe, image.data(), size);
                    std::vector<uint8_t> args;
                    const uint32_t argAddr = GPR_U32(ctx, 6);
                    if (argLen != 0u && argLen < 4096u && (argAddr & 0x1FFFFFFFu) + argLen < 0x2000000u)
                    {
                        const uint8_t *src = rdram + (argAddr & 0x1FFFFFFFu);
                        args.assign(src, src + argLen);
                    }
                    const auto res = runtime->loadIopModuleBuffer(kScratchEe, args.empty() ? nullptr : args.data(), argLen);
                    moduleId = res.moduleId;
                    startResult = res.startResult;
                    if (!res.handled || res.moduleId <= 0)
                        why = "el emulador de IOP rechazo el IRX";
                    std::memcpy(rdram + kScratchEe, saved.data(), size);
                }
            }
        }

        std::cerr << "[sfn] LoadModuleBuffer iopAddr=0x" << std::hex << iopAddr
                  << " argLen=" << std::dec << argLen
                  << " ra=0x" << std::hex << caller << std::dec
                  << " -> moduleId=" << moduleId << " start=" << startResult << " (" << why << ")" << std::endl;
        SET_GPR_S32(ctx, 2, moduleId);
    }

    void sfnLoadStartModuleBuffer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t resultPtr = GPR_U32(ctx, 7);
        sfnLoadModuleBuffer(rdram, ctx, runtime);
        const int32_t moduleId = static_cast<int32_t>(GPR_U32(ctx, 2));
        if (resultPtr != 0u)
        {
            WRITE32(resultPtr, moduleId > 0 ? 0u : 0xFFFFFFFFu);
        }
    }

    // Funciones que el analizador no detecto (destinos de llamadas indirectas): versiones nativas.
    uint32_t sfnRd32(uint8_t *rdram, uint32_t a) { uint32_t v = 0; std::memcpy(&v, rdram + (a & 0x1FFFFFFFu), 4); return v; }
    void sfnWr32(uint8_t *rdram, uint32_t a, uint32_t v) { std::memcpy(rdram + (a & 0x1FFFFFFFu), &v, 4); }

    // 0x1B6370: lw a2,36(a0); a2=[a2]; if (a2==64) [a0+52]=a1 else { a0=0; [52]=a1 }; [a0+48]=0
    void sfnFn1B6370(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        uint32_t a2 = sfnRd32(rdram, sfnRd32(rdram, a0 + 36u) + 0u);
        (void)a2;
        a2 = sfnRd32(rdram, sfnRd32(rdram, GPR_U32(ctx, 4) + 36u));
        if (a2 == 64u) sfnWr32(rdram, a0 + 52u, a1);
        else { a0 = 0u; sfnWr32(rdram, a0 + 52u, a1); }
        sfnWr32(rdram, a0 + 48u, 0u);
        SET_GPR_U32(ctx, 4, a0);
        SET_GPR_U32(ctx, 6, a2);
        SET_GPR_U32(ctx, 3, 64u);
    }

    // ---- libpad2 / libdbc del juego (hablan por RPC con modulos del IOP que no emulamos) ----
    // Se sustituyen las funciones de alto nivel por versiones nativas que leen teclado / mando de Windows.
    //  0x11A020 init de DBC, 0x11B218 scePad2Init, 0x11B2C0 scePad2CreateSocket(param, buf),
    //  0x11B5C8 scePad2GetState(socket) (1 = conectado), 0x11B420 lectura de botones (6 bytes: btnHi, btnLo, rx, ry, lx, ly),
    //  0x11BAD0 lectura de flags de perfil, 0x11BB50 actuadores (vibracion).
    void sfnPad2Ret0(uint8_t *, R5900Context *ctx, PS2Runtime *) { SET_GPR_S32(ctx, 2, 0); }
    void sfnPad2Create(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t param = GPR_U32(ctx, 4);
        const uint32_t buf = GPR_U32(ctx, 5);
        if ((buf & 0x3Fu) != 0u) { SET_GPR_S32(ctx, 2, -1); return; }
        const uint32_t port = sfnRd32(rdram, param + 4u) & 1u;
        g_sfnRealtimeClock.store(true, std::memory_order_release);
        std::cerr << "[sfn] pad2 CreateSocket port=" << port << " buf=0x" << std::hex << buf << std::dec << std::endl;
        SET_GPR_S32(ctx, 2, static_cast<int32_t>(port));
    }
    void sfnPad2GetState(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        static uint32_t gs = 0; if (++gs <= 3u) std::cerr << "[sfn] pad2 GetState sock=" << GPR_U32(ctx, 4) << std::endl;
        SET_GPR_S32(ctx, 2, GPR_U32(ctx, 4) == 0u ? 1 : 0);
    }
    // SFN: el juego lee el mando muy pocas veces por segundo; una pulsacion corta se perdia.
    // Se muestrea en cada vsync y se retiene hasta que el juego la lee (bits activos = pulsados).
    uint8_t g_padLatch2 = 0, g_padLatch3 = 0;
    bool sfnPadSample(uint8_t *st)
    {
        static PSPadBackend pad;
        if (!pad.readState(0, 0, st, 32)) return false;
        // Entrada automatica opcional para pruebas sin nadie delante: fichero autopad.txt (cwd) con lineas
        // "t0 t1 boton[,boton]" (segundos desde el inicio del proceso).
        {
            struct Ev { double t0, t1; uint8_t m2, m3; bool rel; };
            static std::vector<Ev> evs; static bool loaded = false;
            const auto t00 = g_sfnT00;
            if (!loaded)
            {
                loaded = true;
                // SFN: indice de SFBGM.AFS y volcado de la entrada del opening (sector 0xc2ccc), una sola vez.
                if (FILE *af = sfnModoRelease() ? nullptr : std::fopen((std::string(sfnCarpetaJuego(0)) + "/SFBGM.AFS").c_str(), "rb")) // 17-11: no en la version publicada
                {
                    uint32_t hd[2] = {0, 0};
                    if (std::fread(hd, 4, 2, af) == 2 && hd[0] == 0x00534641u && hd[1] < 100000u)
                    {
                        std::vector<uint32_t> tb(hd[1] * 2u);
                        std::fread(tb.data(), 4, tb.size(), af);
                        if (FILE *c = std::fopen("afs_toc.csv", "w"))
                        {
                            std::fprintf(c, "id,offset,size,sector,magic\n");
                            for (uint32_t i = 0; i < hd[1]; ++i)
                            {
                                uint8_t m[16] = {0};
                                _fseeki64(af, (long long)tb[2 * i], SEEK_SET); std::fread(m, 1, 16, af);
                                std::fprintf(c, "%u,0x%08x,%u,0x%x,", i, tb[2 * i], tb[2 * i + 1], tb[2 * i] / 2048u);
                                for (int k = 0; k < 16; ++k) std::fprintf(c, "%02x", m[k]);
                                std::fprintf(c, "\n");
                            }
                            std::fclose(c);
                        }
                        const unsigned long long want = 0xc2cccull * 2048ull;
                        for (uint32_t i = 0; i < hd[1]; ++i)
                        {
                            const unsigned long long o = tb[2 * i], z = tb[2 * i + 1];
                            if (want >= o && want < o + z && z < 380000000ull)
                            {
                                if (FILE *t = std::fopen("opening.sfd", "rb")) { std::fclose(t); break; }
                                if (FILE *t = std::fopen("opening.sfd", "wb"))
                                {
                                    std::vector<char> buf(1 << 20);
                                    _fseeki64(af, (long long)o, SEEK_SET);
                                    unsigned long long left = z;
                                    while (left) { size_t k = (size_t)(left < buf.size() ? left : (unsigned long long)buf.size()); std::fread(buf.data(), 1, k, af); std::fwrite(buf.data(), 1, k, t); left -= k; }
                                    std::fclose(t);
                                    std::cerr << "[sfn] opening.sfd = entrada AFS " << i << " (" << z << " bytes)" << std::endl;
                                }
                                break;
                            }
                        }
                    }
                    std::fclose(af);
                }
                if (FILE *f = std::fopen("autopad.txt", "r"))
                {
                    char line[256];
                    while (std::fgets(line, sizeof line, f))
                    {
                        double a = 0, b = 0; char names[200] = {0};
                        if (std::sscanf(line, "%lf %lf %199s", &a, &b, names) != 3) continue;
                        Ev e{a, b, 0, 0, line[0] == '+'};
                        std::string n = names;
                        auto has = [&](const char *k) { return n.find(k) != std::string::npos; };
                        if (has("left")) e.m2 |= 0x80; if (has("down")) e.m2 |= 0x40; if (has("right")) e.m2 |= 0x20; if (has("up")) e.m2 |= 0x10;
                        if (has("start")) e.m2 |= 0x08; if (has("select")) e.m2 |= 0x01;
                        if (has("square")) e.m3 |= 0x80; if (has("cross")) e.m3 |= 0x40; if (has("circle")) e.m3 |= 0x20; if (has("triangle")) e.m3 |= 0x10;
                        if (has("r1")) e.m3 |= 0x08; if (has("l1")) e.m3 |= 0x04; if (has("r2")) e.m3 |= 0x02; if (has("l2")) e.m3 |= 0x01;
                        evs.push_back(e);
                    }
                    std::fclose(f);
                    std::cerr << "[sfn] autopad.txt: " << evs.size() << " eventos" << std::endl;
                }
            }
            const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - t00).count();
            for (const Ev &e : evs)
            {
                const double tt = e.rel ? (g_sfnVid0T < 0 ? -1e9 : now - g_sfnVid0T) : now;
                if (tt >= e.t0 && tt <= e.t1)
                {
                    st[2] &= ~e.m2; st[3] &= ~e.m3;
                    // La cruceta del autopad tambien mueve el stick izquierdo (Max anda con el stick).
                    if (e.m2 & 0x80) st[6] = 0x00; if (e.m2 & 0x20) st[6] = 0xFF;
                    if (e.m2 & 0x10) st[7] = 0x00; if (e.m2 & 0x40) st[7] = 0xFF;
                }
            }
        }
        if (sfnMovieState() == 1 && !(st[2] & 0x08u)) sfnMovieSkip();
        g_padLatch2 |= static_cast<uint8_t>(~st[2]);
        g_padLatch3 |= static_cast<uint8_t>(~st[3]);
        return true;
    }
    // SFN: grabacion del mando (mando_grabado.txt, cada partida): lo que se pulsa, con el formato de autopad.txt y la
    // hora relativa al video de introduccion ("+t0 +t1 botones"). Copiado como autopad.txt, repite la partida (para
    // llegar en las pruebas a una escena concreta). El stick se graba como cruceta (el autopad la convierte en stick).
    void sfnGrabarMando(const uint8_t *st)
    {
        if (g_sfnVid0T < 0)
            return;
        static FILE *s_f = sfnModoRelease() ? nullptr : std::fopen("mando_grabado.txt", "w"); // 17-11: no en la version publicada
        if (!s_f)
            return;
        static const char *kNombres[16] = {"select", nullptr, nullptr, "start", "up", "right", "down", "left",
                                           "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
        static double s_inicio[16];
        static bool s_pulsado[16] = {};
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_sfnT00).count() - g_sfnVid0T;
        const uint16_t botones = static_cast<uint16_t>(~(st[2] | (st[3] << 8)));
        for (int i = 0; i < 16; ++i)
        {
            if (!kNombres[i])
                continue;
            bool p = (botones >> i) & 1u;
            // Stick izquierdo como cruceta
            if (i == 7) p = p || st[6] < 0x40;
            if (i == 5) p = p || st[6] > 0xC0;
            if (i == 4) p = p || st[7] < 0x40;
            if (i == 6) p = p || st[7] > 0xC0;
            if (p && !s_pulsado[i])
                s_inicio[i] = t;
            else if (!p && s_pulsado[i])
            {
                std::fprintf(s_f, "+%.3f +%.3f %s\n", s_inicio[i], std::max(t, s_inicio[i] + 0.05), kNombres[i]);
                std::fflush(s_f);
            }
            s_pulsado[i] = p;
        }
    }
    // SFN (16-11): red de seguridad de la vsync. En una partida del usuario (16-11, tras subir unas escaleras) el bucle
    // principal del juego (0x1A12C0) dejo de esperar al vblank en 0x19F5C0 y daba ~1 millon de vueltas por segundo
    // leyendo el mando, sin dibujar. Cada vuelta cuesta muy pocos ciclos y el reloj virtual del EE (que es el que trae
    // el vblank) solo avanza con lo ejecutado: llegaban ~2 vblank/s en vez de 60 y el juego, que espera algo que va por
    // vblank, se quedaba parado para siempre (y la ventana, sin imagen nueva, mostraba la copia a resolucion nativa).
    // En la consola el reloj sigue corriendo mientras el EE da vueltas. Aqui: si el juego lee el mando 8 veces o mas sin
    // que llegue un vblank, se suma al reloj del EE el tiempo real transcurrido (como en la espera al VU1). Jugando
    // normal se lee una vez por fotograma, asi que no actua. sfn_vsync_red_off.txt lo quita.
    void sfnRedVsync(PS2Runtime *runtime)
    {
        static const bool s_off = [] { FILE *f = std::fopen("sfn_vsync_red_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_off || !runtime)
            return;
        static uint64_t s_tick = ~0ull;
        static uint32_t s_lecturas = 0;
        static int64_t s_t = 0;
        static bool s_activa = false;
        static uint32_t s_avisos = 0;
        const int64_t ahora = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const uint64_t tick = runtime->eeScheduler().currentVSyncTick();
        if (tick != s_tick)
        {
            if (s_lecturas < 8u) // vblank con el ritmo normal de lecturas: se vuelve a avisar si se repite
                s_activa = false;
            s_tick = tick;
            s_lecturas = 0;
            s_t = ahora;
            return;
        }
        if (++s_lecturas < 8u)
            return;
        const int64_t dt = ahora - s_t;
        s_t = ahora;
        if (!s_activa && s_avisos < 50u)
        {
            ++s_avisos;
            std::fprintf(stderr, "[sfn:vsync-red] el juego lee el mando sin esperar al vblank (tick %llu): el reloj del EE sigue al reloj real\n",
                         static_cast<unsigned long long>(tick));
        }
        s_activa = true;
        if (dt > 0)
            sfnAcreditarEsperaEe(static_cast<uint64_t>(std::min<int64_t>(dt, 50000000)));
    }
    void sfnPad2ReadButtons(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        sfnRedVsync(runtime);
        uint8_t st[32];
        if (GPR_U32(ctx, 4) != 0u || !sfnPadSample(st)) { SET_GPR_S32(ctx, 2, -1); return; }
        sfnGrabarMando(st);
        {
            // SFN diagnostico (sfn_lag.txt): hora a la que el juego ve un cambio en el mando.
            static const bool s_lag = [] { FILE *f = std::fopen("sfn_lag.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            static uint32_t s_ant = 0xFFFFFFFFu;
            const uint32_t v = st[2] | (st[3] << 8) | (st[6] << 16) | (static_cast<uint32_t>(st[7]) << 24);
            if (s_lag && v != s_ant)
                std::fprintf(stderr, "[sfn:lag] mando %08x t=%.3f\n", v, std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
            s_ant = v;
        }
        st[2] = static_cast<uint8_t>(~g_padLatch2); st[3] = static_cast<uint8_t>(~g_padLatch3);
        g_padLatch2 = 0; g_padLatch3 = 0;
        {
            // SFN (7-11): grabacion EXACTA del mando. En cada lectura del juego se guarda lo que ve (botones y los dos
            // sticks con su valor real) numerado por lectura: mando_exacto.txt (cada partida, solo los cambios).
            // Con autopad_exacto.txt (una copia de ese fichero) el juego recibe lo mismo en la misma lectura, sin
            // depender del reloj ni de la velocidad del PC. (El autopad.txt antiguo iba por tiempo y pasaba el stick
            // a cruceta: Max se desviaba y la repeticion no llegaba.)
            struct Fila { uint32_t n; uint8_t b[6]; };
            static uint32_t s_lect = 0;
            const uint32_t lect = s_lect++;
            g_sfnLecturaMando.store(lect + 1u, std::memory_order_relaxed);
            if (lect % 500u == 0u)
                std::fprintf(stderr, "[sfn:lectura] %u\n", lect);
            {
                // 8-11: sfn_volcar_lecturas.txt (lecturas separadas por espacios): RAM del EE en esas lecturas del
                // mando -> rdram_lNNNNN.bin (para comparar con estados de PCSX2 en el mismo sitio).
                static std::vector<uint32_t> s_volc = [] {
                    std::vector<uint32_t> v;
                    if (FILE *f = std::fopen("sfn_volcar_lecturas.txt", "r")) { unsigned x; while (std::fscanf(f, "%u", &x) == 1) v.push_back(x); std::fclose(f); }
                    return v;
                }();
                if (std::find(s_volc.begin(), s_volc.end(), lect) != s_volc.end())
                {
                    char nombre[64];
                    std::snprintf(nombre, sizeof nombre, "rdram_l%05u.bin", lect);
                    if (FILE *f = std::fopen(nombre, "wb")) { std::fwrite(rdram, 1, 32u * 1024u * 1024u, f); std::fclose(f); }
                    std::fprintf(stderr, "[sfn:volcado] %s\n", nombre);
                }
            }
            static std::vector<Fila> s_rep;
            static size_t s_pos = 0;
            static uint8_t s_cur[6] = {0xFF, 0xFF, 0x80, 0x80, 0x80, 0x80};
            static const bool s_hayRep = []
            {
                FILE *f = std::fopen("autopad_exacto.txt", "r");
                if (!f)
                    return false;
                char line[128];
                while (std::fgets(line, sizeof line, f))
                {
                    unsigned n = 0, v[6] = {0};
                    if (std::sscanf(line, "%u %x %x %x %x %x %x", &n, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 7)
                        s_rep.push_back(Fila{n, {(uint8_t)v[0], (uint8_t)v[1], (uint8_t)v[2], (uint8_t)v[3], (uint8_t)v[4], (uint8_t)v[5]}});
                }
                std::fclose(f);
                std::fprintf(stderr, "[sfn] autopad_exacto.txt: %zu cambios\n", s_rep.size());
                return true;
            }();
            if (s_hayRep)
            {
                while (s_pos < s_rep.size() && s_rep[s_pos].n <= lect)
                    std::memcpy(s_cur, s_rep[s_pos++].b, 6);
                std::memcpy(st + 2, s_cur, 6);
                if (sfnMovieState() == 1 && !(st[2] & 0x08u))
                    sfnMovieSkip();
            }
            static FILE *s_g = sfnModoRelease() ? nullptr : std::fopen("mando_exacto.txt", "w"); // 17-11: no en la version publicada
            static uint8_t s_ult[6] = {0, 0, 0, 0, 0, 0};
            if (s_g && (lect == 0u || std::memcmp(s_ult, st + 2, 6) != 0))
            {
                std::memcpy(s_ult, st + 2, 6);
                std::fprintf(s_g, "%u %02x %02x %02x %02x %02x %02x\n", lect, st[2], st[3], st[4], st[5], st[6], st[7]);
                std::fflush(s_g);
            }
        }
        const uint32_t dst = GPR_U32(ctx, 5) & 0x1FFFFFFFu;
        if (dst + 8u < 0x2000000u)
            std::memcpy(rdram + dst, st + 2, 6);
        static uint32_t n = 0;
        if (((st[2] != 0xFF) || (st[3] != 0xFF)) && n++ < 40u)
            std::cerr << "[sfn] pad2 botones " << std::hex << int(st[2]) << " " << int(st[3]) << std::dec << std::endl;
        SET_GPR_S32(ctx, 2, 6);
    }
    void sfnPad2Flags(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t dst = GPR_U32(ctx, 5) & 0x1FFFFFFFu;
        if (dst < 0x2000000u) rdram[dst] = 0;
        SET_GPR_S32(ctx, 2, 1);
    }

    // SFN diagnostico (sfn_bocadillos.txt): 0x1C4E50 recorre cada fotograma los personajes y dibuja el bocadillo de
    // dialogo (actor+0x2A8) solo si: +0xE&2, tipo +0xA en 1..2, !(+0xE&0x8000), estado global &0x200, !(+0xE&0x100),
    // (+0x484>0 o -(+0x494)<105), +0x801==0. Tras subir y bajar escaleras los bocadillos dejan de dibujarse: se anotan
    // esos campos de cada personaje con bocadillo cuando cambian.
    PS2Runtime::RecompiledFunction g_orig1c4e50 = nullptr;
    void sfnBocadillos(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t gp = GPR_U32(ctx, 28);
        if (g_orig1c4e50)
            g_orig1c4e50(rdram, ctx, runtime);
        auto rd32 = [&](uint32_t a) { uint32_t v = 0; std::memcpy(&v, rdram + (a & 0x1FFFFFCu), 4); return v; };
        auto rd16 = [&](uint32_t a) { uint16_t v = 0; std::memcpy(&v, rdram + (a & 0x1FFFFFEu), 2); return v; };
        const uint32_t base = rd32(gp - 0x7230u);
        if (base < 0x100000u || base >= 0x2000000u)
            return;
        static std::string s_last[0x148];
        // Prueba (sfn_soldados.txt): los personajes de tipo 2 (soldados aliados) no bajan de su vida maxima (+0x480).
        static const bool s_soldados = [] { FILE *f = std::fopen("sfn_soldados.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        for (uint32_t i = 0; i < 0x148u; ++i)
        {
            const uint32_t a = base + i * 0xAB0u;
            if (s_soldados && rd16(a + 0xAA0u) != 0u && rd16(a + 0xAu) == 2u)
            {
                const int32_t vida = static_cast<int32_t>(rd32(a + 0x484u)), maxima = static_cast<int32_t>(rd32(a + 0x480u));
                if (maxima > 0 && vida < maxima)
                {
                    std::memcpy(rdram + ((a + 0x484u) & 0x1FFFFFCu), &maxima, 4);
                    static uint32_t s_n = 0;
                    if (s_n++ < 30u)
                        std::fprintf(stderr, "[sfn:soldados] actor %u: vida %d -> %d\n", i, vida, maxima);
                }
            }
            if (rd16(a + 0xAA0u) == 0u)
            {
                if (!s_last[i].empty())
                {
                    std::fprintf(stderr, "[sfn:bocadillo] f=%u actor %u: sin bocadillo\n", g_sfnWinFrame.load(), i);
                    s_last[i].clear();
                }
                continue;
            }
            // Solo los campos que deciden si se dibuja la ventana (no la vida exacta, que cambia en cada golpe).
            char buf[200];
            const int32_t vida = static_cast<int32_t>(rd32(a + 0x484u));
            std::snprintf(buf, sizeof buf, "tipo=%u fl&8102=%04x vivo=%d b801=%u ventana0=%08x",
                          rd16(a + 0xAu), rd16(a + 0xEu) & 0x8102u, vida > 0 ? 1 : 0,
                          rdram[(a + 0x801u) & 0x1FFFFFFu], rd32(a + 0x2A8u));
            if (s_last[i] != buf)
            {
                s_last[i] = buf;
                std::fprintf(stderr, "[sfn:bocadillo] f=%u actor %u: %s\n", g_sfnWinFrame.load(), i, buf);
            }
        }
    }

    // Trazas del bucle de actualizacion del mando del juego
    PS2Runtime::RecompiledFunction g_origPadStep = nullptr, g_origPadUpd = nullptr, g_origPadOne = nullptr;
    void sfnTracePadStep(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    { static uint32_t n = 0; if (++n <= 3u || n % 2000u == 0u) std::cerr << "[sfn] padStep #" << n << std::endl; g_origPadStep(rdram, ctx, runtime); }
    void sfnTracePadUpd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    { static uint32_t n = 0; if (++n <= 3u || n % 2000u == 0u) std::cerr << "[sfn] padUpd #" << n << std::endl; g_origPadUpd(rdram, ctx, runtime); }
    void sfnTracePadOne(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    { static uint32_t n = 0; if (++n <= 3u || n % 2000u == 0u) std::cerr << "[sfn] padOne #" << n << " flags138=0x" << std::hex << sfnRd32(rdram, GPR_U32(ctx, 4) + 0x138u) << std::dec << std::endl; g_origPadOne(rdram, ctx, runtime); }

    // SFN: trampolines de 0x2A6C00 y 0x2A6C10 (justo detras de FUN_002a6bf0). El analizador no los vio porque
    // solo se llega desde sfn_missing_2b4410; sin ellos el juego se congelaba al terminar de romper barriles.
    //   2a6c00: addiu a0,a0,0x50 / addiu a1,zero,10 / j 0x2586d0 / addiu a2,zero,0x20
    void sfnThunk2a6c00(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        { static int n = 0; if (n++ < 5) std::cerr << "[sfn:restos] 0x2a6c00 (antes se congelaba aqui)" << std::endl; }
        SET_GPR_S32(ctx, 4, static_cast<int32_t>(ADD32(GPR_U32(ctx, 4), 0x50u)));
        SET_GPR_S32(ctx, 5, 10);
        SET_GPR_S32(ctx, 6, 0x20);
        ctx->pc = 0x2586D0u;
        (void)runtime->dispatchGuestBranch(rdram, ctx, 0x2586D0u, 0x2A6C08u, 0u, PS2Runtime::GuestBranchKind::DirectJump, "J");
    }
    //   2a6c10: lui v0,0x4140 / addiu a0,a0,0x50 / mtc1 v0,$f12 / lui v0,0x3f80 / mtc1 v0,$f14 / nop
    //           j 0x261070 / mov.s $f13,$f12
    void sfnThunk2a6c10(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        { static int n = 0; if (n++ < 5) std::cerr << "[sfn:restos] 0x2a6c10" << std::endl; }
        SET_GPR_S32(ctx, 4, static_cast<int32_t>(ADD32(GPR_U32(ctx, 4), 0x50u)));
        { const uint32_t bits = 0x41400000u; std::memcpy(&ctx->f[12], &bits, sizeof(bits)); }
        SET_GPR_S32(ctx, 2, static_cast<int32_t>(0x3F800000u));
        { const uint32_t bits = 0x3F800000u; std::memcpy(&ctx->f[14], &bits, sizeof(bits)); }
        ctx->f[13] = FPU_MOV_S(ctx->f[12]);
        ctx->pc = 0x261070u;
        (void)runtime->dispatchGuestBranch(rdram, ctx, 0x261070u, 0x2A6C28u, 0u, PS2Runtime::GuestBranchKind::DirectJump, "J");
    }

    void applySfnOverrides(PS2Runtime &runtime)
    {
        using ps2_game_overrides::bindAddressHandler;
        g_sfnRdramBase = runtime.memory().getRDRAM();
        sfnRegisterMissingFunctions(runtime);
        if (!runtime.hasFunction(0x2A6C00u)) runtime.registerFunction(0x2A6C00u, &sfnThunk2a6c00);
        if (!runtime.hasFunction(0x2A6C10u)) runtime.registerFunction(0x2A6C10u, &sfnThunk2a6c10);
        // Traza de 0x271510 (generada con ps2xRecomp v4; antes faltaba y el juego se congelaba al romper barriles)
        runtime.registerFunction(0x271510u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                                 {
                                     static int n = 0;
                                     if (n++ < 5)
                                         std::cerr << "[sfn:restos] 0x271510 (antes faltaba)" << std::endl;
                                     entry_271510_0x271580(rdram, ctx, rt);
                                 });
        // SFN (22-11, estudio de 60 fps reales, sfn_60_real.txt): el juego fija su ritmo con el intervalo de fotograma de
        // 0x3FCC04 (gp-0x7FEC; 1 = 60 fps, 2 = 30): la espera 0x19F5C0 aguarda a que el contador de vblank (0x3FD8F8)
        // llegue al intervalo. Con la bandera se fuerza 1 antes de cada espera (prototipo de la opcion «quitar el
        // limitador», sin escalar nada) y cada 300 fotogramas se apunta el vblank: [sfn:60r] lectura / tick. Solo pruebas.
        // Contenido "medir": solo apunta (no fuerza nada), para la pasada de referencia.
        static bool s_60forzar = true;
        if (FILE *t = std::fopen("sfn_60_real.txt", "r"))
        {
            char m[16] = {};
            if (std::fscanf(t, "%15s", m) == 1 && std::strcmp(m, "medir") == 0) s_60forzar = false;
            std::fclose(t);
            runtime.replaceFunction(0x19F5C0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                                    {
                                        if (ctx->pc == 0x19F5C0u)
                                        {
                                            const uint32_t dir = (GPR_U32(ctx, 28) - 0x7FECu) & 0x1FFFFFFu;
                                            uint32_t iv; std::memcpy(&iv, rdram + dir, 4);
                                            static uint32_t s_n = 0, s_ivAnt = 0u, s_avisos = 0;
                                            if (iv != s_ivAnt && s_avisos < 200u)
                                            {
                                                ++s_avisos;
                                                std::fprintf(stderr, "[sfn:60r] el juego pide intervalo %u (lectura %u)\n", iv, g_sfnLecturaMando.load());
                                            }
                                            s_ivAnt = iv;
                                            if (s_60forzar && iv != 1u) { const uint32_t uno = 1u; std::memcpy(rdram + dir, &uno, 4); s_ivAnt = 1u; }
                                            if ((s_n++ % 300u) == 0u)
                                                std::fprintf(stderr, "[sfn:60r] fotograma %u lectura %u tick %llu\n", s_n - 1u, g_sfnLecturaMando.load(),
                                                             static_cast<unsigned long long>(rt->eeScheduler().currentVSyncTick()));
                                        }
                                        FUN_0019f5c0_0x19f5c0(rdram, ctx, rt);
                                    });
        }
        // SFN (diagnostico, sfn_luces.txt): FUN_001aea10 elige los objetos cercanos (lista en 0x43d82c). En la zona
        // alta de Greensleeves la lista sale vacia en el port y no en PCSX2: se registran llamadas y resultado.
        if (FILE *t = std::fopen("sfn_luces.txt", "r"))
        {
            std::fclose(t);
            runtime.replaceFunction(0x1AEA10u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                                    {
                                        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5), a2 = GPR_U32(ctx, 6), a3 = GPR_U32(ctx, 7), ra = GPR_U32(ctx, 31);
                                        FUN_001aea10_0x1aea10(rdram, ctx, rt);
                                        static uint32_t n = 0, vacias = 0;
                                        ++n;
                                        const uint32_t cnt = a3 ? rdram[a3 & 0x1FFFFFFu] : 0xFFu;
                                        if (cnt == 0u) ++vacias;
                                        if (n <= 60u || (n % 3000u) == 0u)
                                        {
                                            float p[3] = {0, 0, 0};
                                            if (a0) std::memcpy(p, rdram + (a0 & 0x1FFFFFFu), 12);
                                            std::fprintf(stderr, "[sfn:luces] #%u ra=%x a0=%x (%.1f,%.1f,%.1f) mask=%x rango=%d n=%u vacias=%u pcfin=%x lectura=%u\n",
                                                         n, ra, a0, p[0], p[1], p[2], a1, (int)a2, cnt, vacias, ctx->pc, g_sfnLecturaMando.load());
                                        }
                                    });
        }
        // SFN (diagnostico, sfn_malla.txt: "dir_hex" de una cabecera PXVB): FUN_0019d3e0 convierte, al cargar el mapa,
        // cada malla indexada en paquetes VIF. En el port, la malla de 0x14B6240 (Greensleeves) sale rota (29772 QW
        // en vez de 426). Se apunta cada llamada en sfn_malla_llamadas.txt y, para la llamada que escribe la cabecera
        // vigilada, se guarda la RAM de antes (sfn_malla_antes.bin) y de despues (sfn_malla_despues.bin).
        if (FILE *t = std::fopen("sfn_malla.txt", "r"))
        {
            static uint32_t s_cab = 0x14B6240u;
            unsigned x = 0;
            if (std::fscanf(t, "%x", &x) == 1 && x != 0u) s_cab = x;
            std::fclose(t);
            runtime.replaceFunction(0x19D3E0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                                    {
                                        static std::vector<uint8_t> s_antes(32u * 1024u * 1024u);
                                        static FILE *s_log = std::fopen("sfn_malla_llamadas.txt", "w");
                                        static uint32_t n = 0;
                                        const uint32_t a0 = GPR_U32(ctx, 4) & 0x1FFFFFFu, a1 = GPR_U32(ctx, 5) & 0x1FFFFFFu, ra = GPR_U32(ctx, 31);
                                        auto r32 = [&](uint32_t d) { uint32_t v; std::memcpy(&v, rdram + (d & 0x1FFFFFFu), 4); return v; };
                                        auto r16 = [&](uint32_t d) { uint16_t v; std::memcpy(&v, rdram + (d & 0x1FFFFFFu), 2); return v; };
                                        const uint32_t qwcAntes = r32(s_cab + 0x14u);
                                        std::memcpy(s_antes.data(), rdram, s_antes.size());
                                        const uint32_t tiras = r16(a0 + 0x24u), pTiras = r32(a0 + 0x2Cu);
                                        const uint32_t pPos = r32(a1 + 0x1Cu), pCol = r32(a1 + 0x24u), pUv = r32(a1 + 0x28u), pAlfa = r32(a1 + 0x2Cu);
                                        FUN_0019d3e0_0x19d3e0(rdram, ctx, rt);
                                        ++n;
                                        const uint32_t qwcDespues = r32(s_cab + 0x14u);
                                        const bool esta = qwcDespues != qwcAntes;
                                        if (s_log)
                                        {
                                            std::fprintf(s_log, "#%u lectura=%u ra=%x a0=%x a1=%x tiras=%u pTiras=%x pos=%x col=%x uv=%x alfa=%x v0=%x%s\n", n, g_sfnLecturaMando.load(), ra,
                                                         a0, a1, tiras, pTiras, pPos, pCol, pUv, pAlfa, GPR_U32(ctx, 2), esta ? " <== cabecera vigilada" : "");
                                            std::fflush(s_log);
                                        }
                                        if (esta)
                                        {
                                            if (FILE *f = std::fopen("sfn_malla_antes.bin", "wb")) { std::fwrite(s_antes.data(), 1, s_antes.size(), f); std::fclose(f); }
                                            if (FILE *f = std::fopen("sfn_malla_despues.bin", "wb")) { std::fwrite(rdram, 1, 32u * 1024u * 1024u, f); std::fclose(f); }
                                            std::fprintf(stderr, "[sfn:malla] llamada #%u escribe la cabecera 0x%x: qwc %u -> %u (a0=%x a1=%x)\n", n, s_cab, qwcAntes, qwcDespues, a0, a1);
                                        }
                                    });
        }
        // La salida estandar no se guardaba en el log (solo stderr): se redirige a stderr.
        std::cout.flush(); std::fflush(stdout);
        std::cout.rdbuf(std::cerr.rdbuf());
#ifdef _WIN32
        _dup2(_fileno(stderr), _fileno(stdout));
#endif

        // libcdvd: sceCdLayerSearchFile(fp, name, layer) y su envoltorio sceCdSearchFile(fp, name).
        bindAddressHandler(runtime, 0x00116A78u, "sceCdSearchFile");
        bindAddressHandler(runtime, 0x00116D78u, "sceCdSearchFile");

        // Carga de modulos del IOP desde un buffer ya copiado a la memoria del IOP.
        runtime.replaceFunction(0x0010B3B8u, &sfnLoadModuleBuffer);
        runtime.replaceFunction(0x0010B3D8u, &sfnLoadStartModuleBuffer);

        // Liberar memoria del IOP (envoltorio de 0x10A848).
        bindAddressHandler(runtime, 0x0010A8C0u, "sceSifFreeIopHeap");

        runtime.replaceFunction(0x00106368u, &sfnTraceCallRpc);

        g_origPadStep = runtime.lookupFunction(0x1A0F50u); if (g_origPadStep) runtime.replaceFunction(0x1A0F50u, &sfnTracePadStep);
        if (FILE *f = std::fopen("sfn_bocadillos.txt", "r"))
        {
            std::fclose(f);
            g_orig1c4e50 = runtime.lookupFunction(0x1C4E50u);
            if (g_orig1c4e50)
                runtime.replaceFunction(0x1C4E50u, &sfnBocadillos);
        }
        g_origPadUpd = runtime.lookupFunction(0x1AAA70u); if (g_origPadUpd) runtime.replaceFunction(0x1AAA70u, &sfnTracePadUpd);
        g_origPadOne = runtime.lookupFunction(0x1AA7F0u); if (g_origPadOne) runtime.replaceFunction(0x1AA7F0u, &sfnTracePadOne);
        runtime.replaceFunction(0x0011A020u, &sfnPad2Ret0);
        runtime.replaceFunction(0x0011B218u, &sfnPad2Ret0);
        runtime.replaceFunction(0x0011B2C0u, &sfnPad2Create);
        runtime.replaceFunction(0x0011B5C8u, &sfnPad2GetState);
        runtime.replaceFunction(0x0011B420u, &sfnPad2ReadButtons);
        runtime.replaceFunction(0x0011BAD0u, &sfnPad2Flags);
        runtime.replaceFunction(0x0011BB50u, &sfnPad2Ret0);


        g_origPoll = runtime.lookupFunction(0x0013BA58u);
        std::cerr << "[sfn] funcion original 0x13BA58: " << (g_origPoll ? "encontrada" : "NO encontrada") << std::endl;
        runtime.replaceFunction(0x0013BA58u, &sfnPollWithIopTime);
        // SFN: perfil por tiempo real: muestrea cada ~0,25 ms la funcion del juego en curso (g_sfnCurPc).
        std::thread([]() {
            std::unordered_map<uint32_t, uint32_t> hist;
            auto last = std::chrono::steady_clock::now();
            uint64_t v0 = 0, v1 = 0, n0 = 0, n1 = 0, samples = 0;
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(250));
                { const uint32_t cur = g_sfnCurPc; ++hist[cur]; }
                ++samples;
                const auto now = std::chrono::steady_clock::now();
                if (now - last >= std::chrono::seconds(5))
                {
                    last = now;
                    std::vector<std::pair<uint32_t, uint32_t>> v(hist.begin(), hist.end());
                    std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
                    std::cerr << "[sfn:tprof] muestras=" << samples << " vu0Ms=" << (g_sfnTVu0 - v0) / 1000000 << " vu0N=" << (g_sfnNVu0 - n0)
                              << " vu1Ms=" << (g_sfnTVu1 - v1) / 1000000 << " vu1N=" << (g_sfnNVu1 - n1);
                    { static uint64_t g0 = 0; std::cerr << " gifMs=" << (g_sfnTGif - g0) / 1000000; g0 = g_sfnTGif; }
                    { static uint64_t c0=0,p0=0,e0=0,b0=0,o0=0; std::cerr << " vu1Cyc=" << (g_sfnVu1Cyc-c0) << " vu1Pairs=" << (g_sfnVu1Pairs-p0) << " fin=" << (g_sfnVu1Ended-e0) << " presup=" << (g_sfnVu1Budget-b0) << " otro=" << (g_sfnVu1Other-o0); c0=g_sfnVu1Cyc;p0=g_sfnVu1Pairs;e0=g_sfnVu1Ended;b0=g_sfnVu1Budget;o0=g_sfnVu1Other; }
                    std::cerr << " top:";
                    for (size_t i = 0; i < v.size() && i < 30; ++i)
                        std::cerr << " " << std::hex << v[i].first << std::dec << "x" << v[i].second;
                    std::cerr << std::endl;
                    v0 = g_sfnTVu0; v1 = g_sfnTVu1; n0 = g_sfnNVu0; n1 = g_sfnNVu1;
                    hist.clear(); samples = 0;
                }
            }
        }).detach();
        g_origSfdGetStat = runtime.lookupFunction(0x0016B090u);
        if (g_origSfdGetStat) runtime.replaceFunction(0x0016B090u, &sfnSfdGetStat); else std::cerr << "[sfn] sin 0x16B090" << std::endl;
        g_origSndStatus = runtime.lookupFunction(0x0018BEE0u);
        if (g_origSndStatus) runtime.replaceFunction(0x0018BEE0u, &sfnSndStatus); else std::cerr << "[sfn] sin 0x18BEE0" << std::endl;
        // SFN (diagnostico): comandos de bancos de efectos al driver de sonido del IOP.
        {
            static PS2Runtime::RecompiledFunction o800 = runtime.lookupFunction(0x0018AC88u), oA00 = runtime.lookupFunction(0x0018ACF0u),
                                                  o300 = runtime.lookupFunction(0x0018A888u), o700 = runtime.lookupFunction(0x0018AD50u);
            if (o800) runtime.replaceFunction(0x0018AC88u, [](uint8_t *rd, R5900Context *c, PS2Runtime *rt) { static int n = 0; if (n++ < 30) std::cerr << "[sfn:banco] 0x800 canal=" << GPR_U32(c, 4) << " a1=0x" << std::hex << GPR_U32(c, 5) << std::dec << " ra=0x" << std::hex << GPR_U32(c, 31) << std::dec << std::endl; o800(rd, c, rt); if (n <= 30) std::cerr << "[sfn:banco]   -> " << GPR_S32(c, 2) << std::endl; });
            if (oA00) runtime.replaceFunction(0x0018ACF0u, [](uint8_t *rd, R5900Context *c, PS2Runtime *rt) { static int n = 0; if (n++ < 30) std::cerr << "[sfn:banco] 0xA00 canal=" << GPR_U32(c, 4) << " ra=0x" << std::hex << GPR_U32(c, 31) << std::dec << std::endl; oA00(rd, c, rt); });
            if (o300) runtime.replaceFunction(0x0018A888u, [](uint8_t *rd, R5900Context *c, PS2Runtime *rt) { static int n = 0; if (n++ < 30) std::cerr << "[sfn:banco] 0x300 a0=0x" << std::hex << GPR_U32(c, 4) << " ra=0x" << GPR_U32(c, 31) << std::dec << std::endl; o300(rd, c, rt); if (n <= 30) std::cerr << "[sfn:banco]   -> " << GPR_S32(c, 2) << std::endl; });
            if (o700) runtime.replaceFunction(0x0018AD50u, [](uint8_t *rd, R5900Context *c, PS2Runtime *rt) { static int n = 0; if (n++ < 30) std::cerr << "[sfn:banco] 0x700 canal=" << GPR_U32(c, 4) << " ra=0x" << std::hex << GPR_U32(c, 31) << std::dec << std::endl; o700(rd, c, rt); });
        }
        g_origEspSonido = runtime.lookupFunction(0x0020AE50u);
        g_origEstSonido = runtime.lookupFunction(0x001DC1A0u);
        if (g_origEspSonido && g_origEstSonido)
        {
            runtime.replaceFunction(0x0020AE50u, &sfnEspSonido);
            runtime.replaceFunction(0x001DC1A0u, &sfnEstSonido);
        }
        else std::cerr << "[sfn] sin 0x20AE50/0x1DC1A0 (espera de voces)" << std::endl;

        // SFN (19-12): doblaje japones
        g_origAfsSitio = runtime.lookupFunction(0x00139218u);
        g_origDirSitio = runtime.lookupFunction(0x001AAEA0u);
        if (!sfnModoRelease() && std::filesystem::exists("sfn_voces_estres.txt")) runtime.replaceFunction(kEstresVuelta, &sfnEstresVuelta);
        g_origDirTam = runtime.lookupFunction(0x001AB460u);
        if (g_origAfsSitio) runtime.replaceFunction(0x00139218u, &sfnAfsSitio); else std::cerr << "[sfn] sin 0x139218 (doblaje)" << std::endl;
        if (g_origDirSitio && g_origDirTam)
        {
            runtime.replaceFunction(0x001AAEA0u, &sfnDirSitio);
            runtime.replaceFunction(0x001AB460u, &sfnDirTam);
        }
        else std::cerr << "[sfn] sin 0x1AAEA0/0x1AB460 (doblaje)" << std::endl;

        g_origCriError = runtime.lookupFunction(0x001502B8u);
        runtime.replaceFunction(0x001502B8u, &sfnTraceCriError);

#define SFN_BIND_GUEST(TAG, ADDR)                                      \
    g_orig_##TAG = runtime.lookupFunction(ADDR);                       \
    if (g_orig_##TAG) runtime.replaceFunction(ADDR, &sfnGuest_##TAG);   \
    else std::cerr << "[sfn] sin funcion recompilada en " #TAG << std::endl;
        SFN_BIND_GUEST(Slot, 0x1501A0u)
        SFN_BIND_GUEST(F14ffd0, 0x14FFD0u)
        SFN_BIND_GUEST(F150098, 0x150098u)
        SFN_BIND_GUEST(F14fea8, 0x14FEA8u)
        SFN_BIND_GUEST(F138888, 0x138888u)
        SFN_BIND_GUEST(F137e18, 0x137E18u)
        SFN_BIND_GUEST(F139098, 0x139098u)
        SFN_BIND_GUEST(F138448, 0x138448u)
        SFN_BIND_GUEST(F138308, 0x138308u)
        SFN_BIND_GUEST(F1383c0, 0x1383C0u)
        SFN_BIND_GUEST(F136b28, 0x136B28u)
        SFN_BIND_GUEST(F157290, 0x157290u)
        SFN_BIND_GUEST(F14f810, 0x14F810u)
        SFN_BIND_GUEST(F1410b0, 0x1410B0u)
        SFN_BIND_GUEST(F141c80, 0x141C80u)
        SFN_BIND_GUEST(F140d40, 0x140D40u)
        SFN_BIND_GUEST(F136c18, 0x136C18u)
        SFN_BIND_GUEST(ThCreate, 0x102220u)
        SFN_BIND_GUEST(ThChgPri, 0x1022B0u)
        SFN_BIND_GUEST(Tick13b918, 0x13B918u)
        SFN_BIND_GUEST(XExitThread, 0x102250u)
        SFN_BIND_GUEST(XExitDelete, 0x102260u)
        SFN_BIND_GUEST(XTerminate, 0x102270u)
        SFN_BIND_GUEST(XITerminate, 0x102280u)
        SFN_BIND_GUEST(XSuspend, 0x1023A0u)
        g_origLock = runtime.lookupFunction(0x13A380u); if (g_origLock) runtime.replaceFunction(0x13A380u, &sfnLock13a380);
        SFN_BIND_GUEST(V19efc0, 0x19EFC0u)
        SFN_BIND_GUEST(V1afd30, 0x1AFD30u)
        SFN_BIND_GUEST(V13ba40, 0x13BA40u)
        SFN_BIND_GUEST(V1573e8, 0x1573E8u)
        SFN_BIND_GUEST(V13aac0, 0x13AAC0u)
        SFN_BIND_GUEST(V19f920, 0x19F920u)
        SFN_BIND_GUEST(V1acbe0, 0x1ACBE0u)
        SFN_BIND_GUEST(Mode13b018, 0x13B018u)
        SFN_BIND_GUEST(F13ba70, 0x13BA70u)
        SFN_BIND_GUEST(F13bba0, 0x13BBA0u)
        SFN_BIND_GUEST(F13bb78, 0x13BB78u)
        g_origSys_1001C4 = runtime.lookupFunction(0x1001C4u); if (g_origSys_1001C4) runtime.replaceFunction(0x1001C4u, &sfnSys_1001C4);
        g_origSys_1001E0 = runtime.lookupFunction(0x1001E0u); if (g_origSys_1001E0) runtime.replaceFunction(0x1001E0u, &sfnSys_1001E0);
        g_origSys_100220 = runtime.lookupFunction(0x100220u); if (g_origSys_100220) runtime.replaceFunction(0x100220u, &sfnSys_100220);
        g_origSys_100D20 = runtime.lookupFunction(0x100D20u); if (g_origSys_100D20) runtime.replaceFunction(0x100D20u, &sfnSys_100D20);
        g_origSys_102000 = runtime.lookupFunction(0x102000u); if (g_origSys_102000) runtime.replaceFunction(0x102000u, &sfnSys_102000);
        g_origSys_102010 = runtime.lookupFunction(0x102010u); if (g_origSys_102010) runtime.replaceFunction(0x102010u, &sfnSys_102010);
        g_origSys_102020 = runtime.lookupFunction(0x102020u); if (g_origSys_102020) runtime.replaceFunction(0x102020u, &sfnSys_102020);
        g_origSys_102030 = runtime.lookupFunction(0x102030u); if (g_origSys_102030) runtime.replaceFunction(0x102030u, &sfnSys_102030);
        g_origSys_102040 = runtime.lookupFunction(0x102040u); if (g_origSys_102040) runtime.replaceFunction(0x102040u, &sfnSys_102040);
        g_origSys_102050 = runtime.lookupFunction(0x102050u); if (g_origSys_102050) runtime.replaceFunction(0x102050u, &sfnSys_102050);
        g_origSys_102060 = runtime.lookupFunction(0x102060u); if (g_origSys_102060) runtime.replaceFunction(0x102060u, &sfnSys_102060);
        g_origSys_102070 = runtime.lookupFunction(0x102070u); if (g_origSys_102070) runtime.replaceFunction(0x102070u, &sfnSys_102070);
        g_origSys_102080 = runtime.lookupFunction(0x102080u); if (g_origSys_102080) runtime.replaceFunction(0x102080u, &sfnSys_102080);
        g_origSys_102090 = runtime.lookupFunction(0x102090u); if (g_origSys_102090) runtime.replaceFunction(0x102090u, &sfnSys_102090);
        g_origSys_1020A0 = runtime.lookupFunction(0x1020A0u); if (g_origSys_1020A0) runtime.replaceFunction(0x1020A0u, &sfnSys_1020A0);
        g_origSys_1020B0 = runtime.lookupFunction(0x1020B0u); if (g_origSys_1020B0) runtime.replaceFunction(0x1020B0u, &sfnSys_1020B0);
        g_origSys_1020C0 = runtime.lookupFunction(0x1020C0u); if (g_origSys_1020C0) runtime.replaceFunction(0x1020C0u, &sfnSys_1020C0);
        g_origSys_1020D0 = runtime.lookupFunction(0x1020D0u); if (g_origSys_1020D0) runtime.replaceFunction(0x1020D0u, &sfnSys_1020D0);
        g_origSys_1020E0 = runtime.lookupFunction(0x1020E0u); if (g_origSys_1020E0) runtime.replaceFunction(0x1020E0u, &sfnSys_1020E0);
        g_origSys_1020F0 = runtime.lookupFunction(0x1020F0u); if (g_origSys_1020F0) runtime.replaceFunction(0x1020F0u, &sfnSys_1020F0);
        g_origSys_102120 = runtime.lookupFunction(0x102120u); if (g_origSys_102120) runtime.replaceFunction(0x102120u, &sfnSys_102120);
        g_origSys_102150 = runtime.lookupFunction(0x102150u); if (g_origSys_102150) runtime.replaceFunction(0x102150u, &sfnSys_102150);
        g_origSys_102170 = runtime.lookupFunction(0x102170u); if (g_origSys_102170) runtime.replaceFunction(0x102170u, &sfnSys_102170);
        g_origSys_102180 = runtime.lookupFunction(0x102180u); if (g_origSys_102180) runtime.replaceFunction(0x102180u, &sfnSys_102180);
        g_origSys_102190 = runtime.lookupFunction(0x102190u); if (g_origSys_102190) runtime.replaceFunction(0x102190u, &sfnSys_102190);
        g_origSys_1021A0 = runtime.lookupFunction(0x1021A0u); if (g_origSys_1021A0) runtime.replaceFunction(0x1021A0u, &sfnSys_1021A0);
        g_origSys_1021B0 = runtime.lookupFunction(0x1021B0u); if (g_origSys_1021B0) runtime.replaceFunction(0x1021B0u, &sfnSys_1021B0);
        g_origSys_1021C0 = runtime.lookupFunction(0x1021C0u); if (g_origSys_1021C0) runtime.replaceFunction(0x1021C0u, &sfnSys_1021C0);
        g_origSys_1021D0 = runtime.lookupFunction(0x1021D0u); if (g_origSys_1021D0) runtime.replaceFunction(0x1021D0u, &sfnSys_1021D0);
        g_origSys_1021E0 = runtime.lookupFunction(0x1021E0u); if (g_origSys_1021E0) runtime.replaceFunction(0x1021E0u, &sfnSys_1021E0);
        g_origSys_1021F0 = runtime.lookupFunction(0x1021F0u); if (g_origSys_1021F0) runtime.replaceFunction(0x1021F0u, &sfnSys_1021F0);
        g_origSys_102200 = runtime.lookupFunction(0x102200u); if (g_origSys_102200) runtime.replaceFunction(0x102200u, &sfnSys_102200);
        g_origSys_102210 = runtime.lookupFunction(0x102210u); if (g_origSys_102210) runtime.replaceFunction(0x102210u, &sfnSys_102210);
        g_origSys_102230 = runtime.lookupFunction(0x102230u); if (g_origSys_102230) runtime.replaceFunction(0x102230u, &sfnSys_102230);
        g_origSys_102240 = runtime.lookupFunction(0x102240u); if (g_origSys_102240) runtime.replaceFunction(0x102240u, &sfnSys_102240);
        g_origSys_102250 = runtime.lookupFunction(0x102250u); if (g_origSys_102250) runtime.replaceFunction(0x102250u, &sfnSys_102250);
        g_origSys_102260 = runtime.lookupFunction(0x102260u); if (g_origSys_102260) runtime.replaceFunction(0x102260u, &sfnSys_102260);
        g_origSys_102270 = runtime.lookupFunction(0x102270u); if (g_origSys_102270) runtime.replaceFunction(0x102270u, &sfnSys_102270);
        g_origSys_102280 = runtime.lookupFunction(0x102280u); if (g_origSys_102280) runtime.replaceFunction(0x102280u, &sfnSys_102280);
        g_origSys_102290 = runtime.lookupFunction(0x102290u); if (g_origSys_102290) runtime.replaceFunction(0x102290u, &sfnSys_102290);
        g_origSys_1022A0 = runtime.lookupFunction(0x1022A0u); if (g_origSys_1022A0) runtime.replaceFunction(0x1022A0u, &sfnSys_1022A0);
        g_origSys_1022C0 = runtime.lookupFunction(0x1022C0u); if (g_origSys_1022C0) runtime.replaceFunction(0x1022C0u, &sfnSys_1022C0);
        g_origSys_1022D0 = runtime.lookupFunction(0x1022D0u); if (g_origSys_1022D0) runtime.replaceFunction(0x1022D0u, &sfnSys_1022D0);
        g_origSys_1022E0 = runtime.lookupFunction(0x1022E0u); if (g_origSys_1022E0) runtime.replaceFunction(0x1022E0u, &sfnSys_1022E0);
        g_origSys_1022F0 = runtime.lookupFunction(0x1022F0u); if (g_origSys_1022F0) runtime.replaceFunction(0x1022F0u, &sfnSys_1022F0);
        g_origSys_102300 = runtime.lookupFunction(0x102300u); if (g_origSys_102300) runtime.replaceFunction(0x102300u, &sfnSys_102300);
        g_origSys_102310 = runtime.lookupFunction(0x102310u); if (g_origSys_102310) runtime.replaceFunction(0x102310u, &sfnSys_102310);
        g_origSys_102330 = runtime.lookupFunction(0x102330u); if (g_origSys_102330) runtime.replaceFunction(0x102330u, &sfnSys_102330);
        g_origSys_102370 = runtime.lookupFunction(0x102370u); if (g_origSys_102370) runtime.replaceFunction(0x102370u, &sfnSys_102370);
        g_origSys_102380 = runtime.lookupFunction(0x102380u); if (g_origSys_102380) runtime.replaceFunction(0x102380u, &sfnSys_102380);
        g_origSys_102390 = runtime.lookupFunction(0x102390u); if (g_origSys_102390) runtime.replaceFunction(0x102390u, &sfnSys_102390);
        g_origSys_1023A0 = runtime.lookupFunction(0x1023A0u); if (g_origSys_1023A0) runtime.replaceFunction(0x1023A0u, &sfnSys_1023A0);
        g_origSys_1023B0 = runtime.lookupFunction(0x1023B0u); if (g_origSys_1023B0) runtime.replaceFunction(0x1023B0u, &sfnSys_1023B0);
        g_origSys_1023C0 = runtime.lookupFunction(0x1023C0u); if (g_origSys_1023C0) runtime.replaceFunction(0x1023C0u, &sfnSys_1023C0);
        g_origSys_1023D0 = runtime.lookupFunction(0x1023D0u); if (g_origSys_1023D0) runtime.replaceFunction(0x1023D0u, &sfnSys_1023D0);
        g_origSys_1023E0 = runtime.lookupFunction(0x1023E0u); if (g_origSys_1023E0) runtime.replaceFunction(0x1023E0u, &sfnSys_1023E0);
        g_origSys_1023F0 = runtime.lookupFunction(0x1023F0u); if (g_origSys_1023F0) runtime.replaceFunction(0x1023F0u, &sfnSys_1023F0);
        g_origSys_102400 = runtime.lookupFunction(0x102400u); if (g_origSys_102400) runtime.replaceFunction(0x102400u, &sfnSys_102400);
        g_origSys_102410 = runtime.lookupFunction(0x102410u); if (g_origSys_102410) runtime.replaceFunction(0x102410u, &sfnSys_102410);
        g_origSys_102420 = runtime.lookupFunction(0x102420u); if (g_origSys_102420) runtime.replaceFunction(0x102420u, &sfnSys_102420);
        g_origSys_102430 = runtime.lookupFunction(0x102430u); if (g_origSys_102430) runtime.replaceFunction(0x102430u, &sfnSys_102430);
        g_origSys_102470 = runtime.lookupFunction(0x102470u); if (g_origSys_102470) runtime.replaceFunction(0x102470u, &sfnSys_102470);
        g_origSys_102480 = runtime.lookupFunction(0x102480u); if (g_origSys_102480) runtime.replaceFunction(0x102480u, &sfnSys_102480);
        g_origSys_102490 = runtime.lookupFunction(0x102490u); if (g_origSys_102490) runtime.replaceFunction(0x102490u, &sfnSys_102490);
        g_origSys_1024A0 = runtime.lookupFunction(0x1024A0u); if (g_origSys_1024A0) runtime.replaceFunction(0x1024A0u, &sfnSys_1024A0);
        g_origSys_1024B0 = runtime.lookupFunction(0x1024B0u); if (g_origSys_1024B0) runtime.replaceFunction(0x1024B0u, &sfnSys_1024B0);
        g_origSys_1024C0 = runtime.lookupFunction(0x1024C0u); if (g_origSys_1024C0) runtime.replaceFunction(0x1024C0u, &sfnSys_1024C0);
        g_origSys_1024D0 = runtime.lookupFunction(0x1024D0u); if (g_origSys_1024D0) runtime.replaceFunction(0x1024D0u, &sfnSys_1024D0);
        g_origSys_1024E0 = runtime.lookupFunction(0x1024E0u); if (g_origSys_1024E0) runtime.replaceFunction(0x1024E0u, &sfnSys_1024E0);
        g_origSys_1024F0 = runtime.lookupFunction(0x1024F0u); if (g_origSys_1024F0) runtime.replaceFunction(0x1024F0u, &sfnSys_1024F0);
        g_origSys_102500 = runtime.lookupFunction(0x102500u); if (g_origSys_102500) runtime.replaceFunction(0x102500u, &sfnSys_102500);
        g_origSys_102510 = runtime.lookupFunction(0x102510u); if (g_origSys_102510) runtime.replaceFunction(0x102510u, &sfnSys_102510);
        g_origSys_102520 = runtime.lookupFunction(0x102520u); if (g_origSys_102520) runtime.replaceFunction(0x102520u, &sfnSys_102520);
        g_origSys_102530 = runtime.lookupFunction(0x102530u); if (g_origSys_102530) runtime.replaceFunction(0x102530u, &sfnSys_102530);
        g_origSys_102540 = runtime.lookupFunction(0x102540u); if (g_origSys_102540) runtime.replaceFunction(0x102540u, &sfnSys_102540);
        g_origSys_102550 = runtime.lookupFunction(0x102550u); if (g_origSys_102550) runtime.replaceFunction(0x102550u, &sfnSys_102550);
        g_origSys_102560 = runtime.lookupFunction(0x102560u); if (g_origSys_102560) runtime.replaceFunction(0x102560u, &sfnSys_102560);
        g_origSys_102570 = runtime.lookupFunction(0x102570u); if (g_origSys_102570) runtime.replaceFunction(0x102570u, &sfnSys_102570);
        g_origSys_102580 = runtime.lookupFunction(0x102580u); if (g_origSys_102580) runtime.replaceFunction(0x102580u, &sfnSys_102580);
        g_origSys_102590 = runtime.lookupFunction(0x102590u); if (g_origSys_102590) runtime.replaceFunction(0x102590u, &sfnSys_102590);
        g_origSys_1025A0 = runtime.lookupFunction(0x1025A0u); if (g_origSys_1025A0) runtime.replaceFunction(0x1025A0u, &sfnSys_1025A0);
        g_origSys_1025B0 = runtime.lookupFunction(0x1025B0u); if (g_origSys_1025B0) runtime.replaceFunction(0x1025B0u, &sfnSys_1025B0);
        g_origSys_1025C0 = runtime.lookupFunction(0x1025C0u); if (g_origSys_1025C0) runtime.replaceFunction(0x1025C0u, &sfnSys_1025C0);
        g_origSys_1025D0 = runtime.lookupFunction(0x1025D0u); if (g_origSys_1025D0) runtime.replaceFunction(0x1025D0u, &sfnSys_1025D0);
        g_origSys_1025E0 = runtime.lookupFunction(0x1025E0u); if (g_origSys_1025E0) runtime.replaceFunction(0x1025E0u, &sfnSys_1025E0);
        g_origSys_1025F0 = runtime.lookupFunction(0x1025F0u); if (g_origSys_1025F0) runtime.replaceFunction(0x1025F0u, &sfnSys_1025F0);
        g_origSys_102600 = runtime.lookupFunction(0x102600u); if (g_origSys_102600) runtime.replaceFunction(0x102600u, &sfnSys_102600);
        g_origSys_102610 = runtime.lookupFunction(0x102610u); if (g_origSys_102610) runtime.replaceFunction(0x102610u, &sfnSys_102610);
        g_origSys_102620 = runtime.lookupFunction(0x102620u); if (g_origSys_102620) runtime.replaceFunction(0x102620u, &sfnSys_102620);
        g_origSys_102630 = runtime.lookupFunction(0x102630u); if (g_origSys_102630) runtime.replaceFunction(0x102630u, &sfnSys_102630);
        g_origSys_102640 = runtime.lookupFunction(0x102640u); if (g_origSys_102640) runtime.replaceFunction(0x102640u, &sfnSys_102640);
        g_origSys_102650 = runtime.lookupFunction(0x102650u); if (g_origSys_102650) runtime.replaceFunction(0x102650u, &sfnSys_102650);
        g_origSys_102660 = runtime.lookupFunction(0x102660u); if (g_origSys_102660) runtime.replaceFunction(0x102660u, &sfnSys_102660);
        g_origSys_102670 = runtime.lookupFunction(0x102670u); if (g_origSys_102670) runtime.replaceFunction(0x102670u, &sfnSys_102670);
        g_origSys_102680 = runtime.lookupFunction(0x102680u); if (g_origSys_102680) runtime.replaceFunction(0x102680u, &sfnSys_102680);
        g_origSys_102690 = runtime.lookupFunction(0x102690u); if (g_origSys_102690) runtime.replaceFunction(0x102690u, &sfnSys_102690);
        g_origSys_1026A0 = runtime.lookupFunction(0x1026A0u); if (g_origSys_1026A0) runtime.replaceFunction(0x1026A0u, &sfnSys_1026A0);
        g_origSys_1026B0 = runtime.lookupFunction(0x1026B0u); if (g_origSys_1026B0) runtime.replaceFunction(0x1026B0u, &sfnSys_1026B0);
        g_origSys_1026C0 = runtime.lookupFunction(0x1026C0u); if (g_origSys_1026C0) runtime.replaceFunction(0x1026C0u, &sfnSys_1026C0);
        g_origSys_1026D0 = runtime.lookupFunction(0x1026D0u); if (g_origSys_1026D0) runtime.replaceFunction(0x1026D0u, &sfnSys_1026D0);
        g_origSys_1026E0 = runtime.lookupFunction(0x1026E0u); if (g_origSys_1026E0) runtime.replaceFunction(0x1026E0u, &sfnSys_1026E0);
        g_origSys_1026F0 = runtime.lookupFunction(0x1026F0u); if (g_origSys_1026F0) runtime.replaceFunction(0x1026F0u, &sfnSys_1026F0);
        g_origSys_102700 = runtime.lookupFunction(0x102700u); if (g_origSys_102700) runtime.replaceFunction(0x102700u, &sfnSys_102700);
        g_origSys_102710 = runtime.lookupFunction(0x102710u); if (g_origSys_102710) runtime.replaceFunction(0x102710u, &sfnSys_102710);
        g_origSys_102720 = runtime.lookupFunction(0x102720u); if (g_origSys_102720) runtime.replaceFunction(0x102720u, &sfnSys_102720);
        g_origSys_102730 = runtime.lookupFunction(0x102730u); if (g_origSys_102730) runtime.replaceFunction(0x102730u, &sfnSys_102730);
        g_origSys_102740 = runtime.lookupFunction(0x102740u); if (g_origSys_102740) runtime.replaceFunction(0x102740u, &sfnSys_102740);
        g_origSys_102750 = runtime.lookupFunction(0x102750u); if (g_origSys_102750) runtime.replaceFunction(0x102750u, &sfnSys_102750);
        g_origSys_102760 = runtime.lookupFunction(0x102760u); if (g_origSys_102760) runtime.replaceFunction(0x102760u, &sfnSys_102760);
        g_origSys_102770 = runtime.lookupFunction(0x102770u); if (g_origSys_102770) runtime.replaceFunction(0x102770u, &sfnSys_102770);
        g_origSys_102780 = runtime.lookupFunction(0x102780u); if (g_origSys_102780) runtime.replaceFunction(0x102780u, &sfnSys_102780);
        g_origSys_102790 = runtime.lookupFunction(0x102790u); if (g_origSys_102790) runtime.replaceFunction(0x102790u, &sfnSys_102790);
        g_origSys_1027A0 = runtime.lookupFunction(0x1027A0u); if (g_origSys_1027A0) runtime.replaceFunction(0x1027A0u, &sfnSys_1027A0);
        g_origSys_1027B0 = runtime.lookupFunction(0x1027B0u); if (g_origSys_1027B0) runtime.replaceFunction(0x1027B0u, &sfnSys_1027B0);
        g_origSys_1027C0 = runtime.lookupFunction(0x1027C0u); if (g_origSys_1027C0) runtime.replaceFunction(0x1027C0u, &sfnSys_1027C0);
        g_origSys_1027D0 = runtime.lookupFunction(0x1027D0u); if (g_origSys_1027D0) runtime.replaceFunction(0x1027D0u, &sfnSys_1027D0);
        g_origSys_1027E0 = runtime.lookupFunction(0x1027E0u); if (g_origSys_1027E0) runtime.replaceFunction(0x1027E0u, &sfnSys_1027E0);
        g_origSys_1027F0 = runtime.lookupFunction(0x1027F0u); if (g_origSys_1027F0) runtime.replaceFunction(0x1027F0u, &sfnSys_1027F0);
        g_origSys_102800 = runtime.lookupFunction(0x102800u); if (g_origSys_102800) runtime.replaceFunction(0x102800u, &sfnSys_102800);
        g_origSys_102810 = runtime.lookupFunction(0x102810u); if (g_origSys_102810) runtime.replaceFunction(0x102810u, &sfnSys_102810);
        g_origSys_102820 = runtime.lookupFunction(0x102820u); if (g_origSys_102820) runtime.replaceFunction(0x102820u, &sfnSys_102820);
        g_origSys_102830 = runtime.lookupFunction(0x102830u); if (g_origSys_102830) runtime.replaceFunction(0x102830u, &sfnSys_102830);
        g_origSys_102840 = runtime.lookupFunction(0x102840u); if (g_origSys_102840) runtime.replaceFunction(0x102840u, &sfnSys_102840);
        g_origSys_102850 = runtime.lookupFunction(0x102850u); if (g_origSys_102850) runtime.replaceFunction(0x102850u, &sfnSys_102850);
        g_origSys_102860 = runtime.lookupFunction(0x102860u); if (g_origSys_102860) runtime.replaceFunction(0x102860u, &sfnSys_102860);
        g_origSys_102870 = runtime.lookupFunction(0x102870u); if (g_origSys_102870) runtime.replaceFunction(0x102870u, &sfnSys_102870);
        g_origSys_102880 = runtime.lookupFunction(0x102880u); if (g_origSys_102880) runtime.replaceFunction(0x102880u, &sfnSys_102880);
        g_origSys_102890 = runtime.lookupFunction(0x102890u); if (g_origSys_102890) runtime.replaceFunction(0x102890u, &sfnSys_102890);
        g_origSys_1032F4 = runtime.lookupFunction(0x1032F4u); if (g_origSys_1032F4) runtime.replaceFunction(0x1032F4u, &sfnSys_1032F4);
        g_origSys_10340C = runtime.lookupFunction(0x10340Cu); if (g_origSys_10340C) runtime.replaceFunction(0x10340Cu, &sfnSys_10340C);
        SFN_BIND_GUEST(IntcA, 0x102100u)
        SFN_BIND_GUEST(IntcB, 0x102110u)
        SFN_BIND_GUEST(DmacA, 0x102130u)
        SFN_BIND_GUEST(DmacB, 0x102140u)
        SFN_BIND_GUEST(EnIntc, 0x102160u)
        SFN_BIND_GUEST(SemaWait, 0x102460u)
        SFN_BIND_GUEST(SemaSig, 0x102440u)
        SFN_BIND_GUEST(SemaISig, 0x102450u)
        SFN_BIND_GUEST(H1032e8, 0x1032E8u)
        SFN_BIND_GUEST(T103120, 0x103120u)
        SFN_BIND_GUEST(W13baf8, 0x13BAF8u)
        SFN_BIND_GUEST(W13ab10, 0x13AB10u)
        SFN_BIND_GUEST(W13ab78, 0x13AB78u)
        SFN_BIND_GUEST(Sd13b2b0, 0x13B2B0u)
        SFN_BIND_GUEST(Sd13b300, 0x13B300u)
        SFN_BIND_GUEST(Sd13bf38, 0x13BF38u)
        SFN_BIND_GUEST(Sd13b608, 0x13B608u)
        SFN_BIND_GUEST(Sd13b468, 0x13B468u)
        SFN_BIND_GUEST(ThEntry5C8, 0x13A5C8u)
        SFN_BIND_GUEST(ThEntry6B8, 0x13A6B8u)
        g_origSrv7C0 = runtime.lookupFunction(0x0013A7C0u);
        if (g_origSrv7C0) runtime.replaceFunction(0x0013A7C0u, &sfnSrv7C0);
        SFN_BIND_GUEST(ThEntry8B0, 0x13A8B0u)
        SFN_BIND_GUEST(ThIWakeup, 0x102360u)
        g_origReferThreadStatus = runtime.lookupFunction(0x00102320u);
        if (g_origReferThreadStatus) runtime.replaceFunction(0x00102320u, &sfnReferThreadStatus);
        else std::cerr << "[sfn] sin ReferThreadStatus" << std::endl;
        SFN_BIND_GUEST(ThStart, 0x103560u)
        SFN_BIND_GUEST(ThWakeup, 0x102350u)
        SFN_BIND_GUEST(ThSleep, 0x102340u)
        SFN_BIND_GUEST(G14A220, 0x14A220u)
        SFN_BIND_GUEST(G14A5E8, 0x14A5E8u)
        SFN_BIND_GUEST(G14C570, 0x14C570u)
        SFN_BIND_GUEST(G14C718, 0x14C718u)
        SFN_BIND_GUEST(G14E190, 0x14E190u)
        SFN_BIND_GUEST(G14E320, 0x14E320u)
        SFN_BIND_GUEST(G1395A0, 0x1395A0u)
        SFN_BIND_GUEST(G14F380, 0x14F380u)
        SFN_BIND_GUEST(G142498, 0x142498u)
        SFN_BIND_GUEST(G142850, 0x142850u)
        SFN_BIND_GUEST(G1420A0, 0x1420A0u)
        SFN_BIND_GUEST(G142040, 0x142040u)
        SFN_BIND_GUEST(G14D3E0, 0x14D3E0u)
        SFN_BIND_GUEST(G14CDF8, 0x14CDF8u)
        SFN_BIND_GUEST(G1672D8, 0x1672D8u)
        SFN_BIND_GUEST(G1AF430, 0x1AF430u)
        SFN_BIND_GUEST(H1667a8, 0x1667A8u)
        SFN_BIND_GUEST(H1672b0, 0x1672B0u)
        SFN_BIND_GUEST(H153a50, 0x153A50u)
        SFN_BIND_GUEST(H16f958, 0x16F958u)
        SFN_BIND_GUEST(H167780, 0x167780u)
        SFN_BIND_GUEST(H16bf10, 0x16BF10u)
        SFN_BIND_GUEST(H16ca48, 0x16CA48u)
        SFN_BIND_GUEST(H167718, 0x167718u)
        SFN_BIND_GUEST(H167670, 0x167670u)
        SFN_BIND_GUEST(H166f28, 0x166F28u)
        SFN_BIND_GUEST(H16a718, 0x16A718u)
        SFN_BIND_GUEST(H17ff40, 0x17FF40u)
        SFN_BIND_GUEST(H17ffa8, 0x17FFA8u)
        SFN_BIND_GUEST(H17fea8, 0x17FEA8u)
        SFN_BIND_GUEST(H171bf0, 0x171BF0u)
        SFN_BIND_GUEST(H180430, 0x180430u)
        SFN_BIND_GUEST(H15fc60, 0x15FC60u)
        SFN_BIND_GUEST(H184468, 0x184468u)
        SFN_BIND_GUEST(H181260, 0x181260u)
        SFN_BIND_GUEST(SfdInit, 0x17FFE8u)
        SFN_BIND_GUEST(H1757a8, 0x1757A8u)
        SFN_BIND_GUEST(H161e18, 0x161E18u)
        SFN_BIND_GUEST(H161e90, 0x161E90u)
        SFN_BIND_GUEST(MpsGet, 0x1621B8u)
        SFN_BIND_GUEST(U1a7dc0, 0x1A7DC0u)
        SFN_BIND_GUEST(U1a7d50, 0x1A7D50u)
        SFN_BIND_GUEST(U1a7b00, 0x1A7B00u)
        SFN_BIND_GUEST(U1a7c40, 0x1A7C40u)
        SFN_BIND_GUEST(U1a70e0, 0x1A70E0u)
        SFN_BIND_GUEST(U1a5340, 0x1A5340u)
        SFN_BIND_GUEST(U199ec0, 0x199EC0u)
        SFN_BIND_GUEST(U199c60, 0x199C60u)
        runtime.replaceFunction(0x001018F8u, &sfnGsExecLoadImage);
        SFN_BIND_GUEST(U199900, 0x199900u)
        SFN_BIND_GUEST(U199560, 0x199560u)
        SFN_BIND_GUEST(U26daf0, 0x26DAF0u)
        SFN_BIND_GUEST(U1a8040, 0x1A8040u)
        SFN_BIND_GUEST(U1a8110, 0x1A8110u)
        SFN_BIND_GUEST(U26d720, 0x26D720u)
        SFN_BIND_GUEST(U26d740, 0x26D740u)
        SFN_BIND_GUEST(U1a6770, 0x1A6770u)
        SFN_BIND_GUEST(U1b0860, 0x1B0860u)
        SFN_BIND_GUEST(U1b3fb0, 0x1B3FB0u)
        SFN_BIND_GUEST(U1afeb0, 0x1AFEB0u)
        SFN_BIND_GUEST(U1a12c0, 0x1A12C0u)
        SFN_BIND_GUEST(U1a7630, 0x1A7630u)
        SFN_BIND_GUEST(U1a77b0, 0x1A77B0u)
        SFN_BIND_GUEST(U1a78e0, 0x1A78E0u)
        SFN_BIND_GUEST(U1a8990, 0x1A8990u)
        SFN_BIND_GUEST(U1a7a20, 0x1A7A20u)
        SFN_BIND_GUEST(U1a8330, 0x1A8330u)
        SFN_BIND_GUEST(U1d7480, 0x1D7480u)
        SFN_BIND_GUEST(U1309e0, 0x1309E0u)
        SFN_BIND_GUEST(Hmov16a3f8, 0x16A3F8u)
        SFN_BIND_GUEST(Hmov169d00, 0x169D00u)
        SFN_BIND_GUEST(H169188, 0x169188u)
        SFN_BIND_GUEST(H169678, 0x169678u)
        SFN_BIND_GUEST(H1750d8, 0x1750D8u)
        SFN_BIND_GUEST(H175140, 0x175140u)
        SFN_BIND_GUEST(H175200, 0x175200u)
        SFN_BIND_GUEST(H175558, 0x175558u)
        SFN_BIND_GUEST(H175590, 0x175590u)
        SFN_BIND_GUEST(H1750c8, 0x1750C8u)
        SFN_BIND_GUEST(V1a0f20, 0x1A0F20u)
        SFN_BIND_GUEST(V1a0e50, 0x1A0E50u)
        SFN_BIND_GUEST(V1a9da0, 0x1A9DA0u)
        SFN_BIND_GUEST(V1acab0, 0x1ACAB0u)
        SFN_BIND_GUEST(V1aa1e0, 0x1AA1E0u)
        SFN_BIND_GUEST(V1a1360, 0x1A1360u)
        SFN_BIND_GUEST(V1ab050, 0x1AB050u)
        SFN_BIND_GUEST(V1aa9f0, 0x1AA9F0u)
        SFN_BIND_GUEST(V118458, 0x118458u)
        SFN_BIND_GUEST(V18a9a8, 0x18A9A8u)
        SFN_BIND_GUEST(V18c030, 0x18C030u)
        SFN_BIND_GUEST(V1180d0, 0x1180D0u)
        SFN_BIND_GUEST(V18c278, 0x18C278u)
        SFN_BIND_GUEST(V1ad550, 0x1AD550u)
        SFN_BIND_GUEST(V18a828, 0x18A828u)
        SFN_BIND_GUEST(V1acc60, 0x1ACC60u)





        SFN_BIND_GUEST(SfdErr, 0x1752E8u)

        SFN_BIND_GUEST(Err16ea50, 0x16EA50u)

        SFN_BIND_GUEST(G1ACAC0, 0x1ACAC0u)


        // Trazas (las mismas funciones que ya estaban enlazadas, pero con registro).
        runtime.replaceFunction(0x0010BB50u, &sfnTrace_sceSifRebootIop);
        runtime.replaceFunction(0x0010BB00u, &sfnTrace_sceSifSyncIop);
        runtime.replaceFunction(0x0010A6D0u, &sfnTrace_sceSifInitIopHeap);
        runtime.replaceFunction(0x0010A758u, &sfnTrace_sceSifAllocIopHeap);
        runtime.replaceFunction(0x001027E0u, &sfnTrace_sceSifSetDmaDtx);
        runtime.replaceFunction(0x001027C0u, &sfnTrace_sceSifDmaStat);
        runtime.replaceFunction(0x001172A0u, &sfnTrace_sceCdInit);
        runtime.replaceFunction(0x001177A0u, &sfnTrace_sceCdDiskReady);
        runtime.replaceFunction(0x001179C0u, &sfnTrace_sceCdRead);
        runtime.replaceFunction(0x00116F88u, &sfnTrace_sceCdSync);
    }
}

PS2_REGISTER_GAME_OVERRIDE("Shining Force Neo (USA)", "SLUS_212.06", 0x00100008u, 0u, applySfnOverrides)
