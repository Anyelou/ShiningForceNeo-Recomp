// SFN: perfilador por muestreo (se activa con sfn_perfil.txt en la carpeta de trabajo).
// Cada milisegundo detiene un instante los hilos registrados (juego y GS), apunta en que instruccion estaban y,
// cada 30 s, escribe en perfil.txt las funciones donde mas tiempo pasan (nombres sacados del .pdb con dbghelp).
// Va en su propio fichero (fuera de los unity) porque necesita windows.h, que choca con raylib.
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>
#pragma comment(lib, "dbghelp.lib")

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
    struct SfnHiloPerfil
    {
        HANDLE h = nullptr;
        std::string nombre;
        std::unordered_map<DWORD64, uint32_t> muestras;
        std::unordered_map<DWORD64, uint32_t> inclusivo; // inicio de funcion -> muestras con ella en la pila
        uint64_t total = 0;
    };

    // Recorre la pila del hilo parado (codigo con tablas de desenrollado x64). Devuelve cuantas funciones
    // distintas ha apuntado en inicios[] (direccion de inicio; sin tabla, bloque de 4 KB de la direccion).
    int recorrerPila(const CONTEXT &c0, DWORD64 *inicios, int max)
    {
        int n = 0;
        __try
        {
            CONTEXT u = c0;
            for (int prof = 0; prof < 48 && n < max && u.Rip != 0; ++prof)
            {
                DWORD64 base = 0;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(u.Rip, &base, nullptr);
                const DWORD64 clave = rf ? base + rf->BeginAddress : (u.Rip & ~0xFFFull);
                bool repetida = false;
                for (int i = 0; i < n; ++i)
                    repetida = repetida || inicios[i] == clave;
                if (!repetida)
                    inicios[n++] = clave;
                if (!rf)
                {
                    u.Rip = *reinterpret_cast<DWORD64 *>(u.Rsp);
                    u.Rsp += 8;
                }
                else
                {
                    void *hd = nullptr;
                    DWORD64 est = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, u.Rip, rf, &u, &hd, &est, nullptr);
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        return n;
    }

    std::mutex g_mtx;
    std::vector<SfnHiloPerfil *> g_hilos;
    std::atomic<bool> g_arrancado{false};

    bool perfilActivo()
    {
        static const bool on = [] { FILE *f = std::fopen("sfn_perfil.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        return on;
    }

    void volcar(int ronda)
    {
        static bool symOk = false;
        HANDLE proc = GetCurrentProcess();
        if (!symOk)
        {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
            symOk = SymInitialize(proc, nullptr, TRUE) != FALSE;
        }
        FILE *f = std::fopen("perfil.txt", "a");
        if (!f)
            return;
        std::lock_guard<std::mutex> l(g_mtx);
        for (SfnHiloPerfil *t : g_hilos)
        {
            // Se agrupan las muestras por funcion (direccion de inicio del simbolo).
            std::unordered_map<DWORD64, std::pair<uint64_t, std::string>> porFuncion;
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
            for (const auto &kv : t->muestras)
            {
                auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
                std::memset(buf, 0, sizeof buf);
                si->SizeOfStruct = sizeof(SYMBOL_INFO);
                si->MaxNameLen = 255;
                DWORD64 disp = 0;
                DWORD64 clave = kv.first;
                std::string nombre;
                if (symOk && SymFromAddr(proc, kv.first, &disp, si) && (si->Size == 0 || disp < si->Size))
                {
                    clave = si->Address;
                    nombre = si->Name;
                    static const char *s_detalle = std::getenv("SFN_PERFIL_DETALLE"); // funcion a desglosar por direccion
                    if (s_detalle && std::strstr(si->Name, s_detalle))
                    {
                        // Diagnostico: el nombre puede ser de una funcion plegada; se apunta la direccion relativa.
                        char tmp[400];
                        clave = kv.first & ~0x3Full;
                        std::snprintf(tmp, sizeof tmp, "%s +0x%llx (rva 0x%llx, tam %u)", si->Name, static_cast<unsigned long long>(disp),
                                      static_cast<unsigned long long>(kv.first - SymGetModuleBase64(proc, kv.first)), si->Size);
                        nombre = tmp;
                    }
                }
                else if (symOk && si->Name[0])
                {
                    // Fuera del simbolo mas cercano (codigo sin simbolo propio): se agrupa por bloques de 4 KB.
                    char tmp[360];
                    clave = kv.first & ~0xFFFull;
                    std::snprintf(tmp, sizeof tmp, "[sin simbolo] rva 0x%llx (tras %s)",
                                  static_cast<unsigned long long>(clave - SymGetModuleBase64(proc, kv.first)), si->Name);
                    nombre = tmp;
                }
                else
                {
                    char tmp[32];
                    std::snprintf(tmp, sizeof tmp, "0x%llx", static_cast<unsigned long long>(kv.first & ~0xFFFull));
                    nombre = tmp;
                    clave = kv.first & ~0xFFFull;
                }
                auto &e = porFuncion[clave];
                e.first += kv.second;
                if (e.second.empty())
                    e.second = nombre;
            }
            std::vector<std::pair<uint64_t, std::string>> lista;
            lista.reserve(porFuncion.size());
            for (auto &kv : porFuncion)
                lista.push_back(kv.second);
            std::sort(lista.begin(), lista.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            std::fprintf(f, "== ronda %d, hilo %s: %llu muestras\n", ronda, t->nombre.c_str(), static_cast<unsigned long long>(t->total));
            for (size_t i = 0; i < lista.size() && i < 45u; ++i)
                std::fprintf(f, "%6.2f%%  %s\n", t->total ? 100.0 * lista[i].first / t->total : 0.0, lista[i].second.c_str());
            // Lineas de codigo mas calientes (el nombre de funcion puede engañar si el codigo esta inlineado).
            {
                std::unordered_map<std::string, uint64_t> porLinea;
                for (const auto &kv : t->muestras)
                {
                    IMAGEHLP_LINE64 ln{};
                    ln.SizeOfStruct = sizeof(ln);
                    DWORD d = 0;
                    std::string clave = "?";
                    if (symOk && SymGetLineFromAddr64(proc, kv.first, &d, &ln) && ln.FileName)
                    {
                        const char *fn = std::strrchr(ln.FileName, '\\');
                        clave = std::string(fn ? fn + 1 : ln.FileName) + ":" + std::to_string(ln.LineNumber);
                    }
                    porLinea[clave] += kv.second;
                }
                std::vector<std::pair<uint64_t, std::string>> ll;
                for (auto &kv : porLinea)
                    ll.emplace_back(kv.second, kv.first);
                std::sort(ll.begin(), ll.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
                std::fprintf(f, "-- lineas, hilo %s\n", t->nombre.c_str());
                for (size_t i = 0; i < ll.size() && i < 40u; ++i)
                    std::fprintf(f, "%6.2f%%  %s\n", t->total ? 100.0 * ll[i].first / t->total : 0.0, ll[i].second.c_str());
            }
            // Tiempo inclusivo: muestras en las que la funcion estaba en la pila (ella o lo que llama).
            {
                std::vector<std::pair<uint64_t, DWORD64>> li;
                for (const auto &kv : t->inclusivo)
                    li.emplace_back(kv.second, kv.first);
                std::sort(li.begin(), li.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
                std::fprintf(f, "-- inclusivo, hilo %s\n", t->nombre.c_str());
                for (size_t i = 0; i < li.size() && i < 50u; ++i)
                {
                    auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
                    std::memset(buf, 0, sizeof buf);
                    si->SizeOfStruct = sizeof(SYMBOL_INFO);
                    si->MaxNameLen = 255;
                    DWORD64 disp = 0;
                    const char *nombre = (symOk && SymFromAddr(proc, li[i].second, &disp, si)) ? si->Name : "?";
                    std::fprintf(f, "%6.2f%%  %s\n", t->total ? 100.0 * li[i].first / t->total : 0.0, nombre);
                }
            }
            t->muestras.clear();
            t->inclusivo.clear();
            t->total = 0;
        }
        std::fclose(f);
    }

    void bucle()
    {
        int ronda = 0;
        auto proximo = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        timeBeginPeriod(1);
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            {
                std::lock_guard<std::mutex> l(g_mtx);
                for (SfnHiloPerfil *t : g_hilos)
                {
                    if (SuspendThread(t->h) == static_cast<DWORD>(-1))
                        continue;
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_FULL;
                    const bool ok = GetThreadContext(t->h, &c) != FALSE;
                    DWORD64 inicios[48];
                    const int n = ok ? recorrerPila(c, inicios, 48) : 0;
                    // Reanudar ANTES de apuntar: el mapa reserva memoria y, si el hilo parado tenia el cerrojo del
                    // monton, el perfilador se quedaba esperando para siempre (y el juego, parado).
                    ResumeThread(t->h);
                    if (ok)
                    {
                        ++t->muestras[c.Rip];
                        ++t->total;
                        for (int i = 0; i < n; ++i)
                            ++t->inclusivo[inicios[i]];
                    }
                }
            }
            if (std::chrono::steady_clock::now() >= proximo)
            {
                proximo += std::chrono::seconds(30);
                volcar(++ronda);
            }
        }
    }
}

#pragma comment(lib, "winmm.lib")

// SFN: diagnostico de CVT.W.S (modo 5). Cuenta, por funcion traducida, las conversiones en que truncar y
// redondear dan distinto. Cada pulsacion de F9 guarda el tramo en cvt_tramo_N.txt (nombres del .pdb) y empieza otro.
void sfnCvtNotar(void *ret)
{
    static std::unordered_map<DWORD64, uint32_t> s_cnt; // solo lo llama el hilo del juego
    static uint32_t s_n = 0, s_tramo = 0;
    static bool s_f9 = false;
    ++s_cnt[reinterpret_cast<DWORD64>(ret)];
    if ((++s_n & 0x3Fu) != 0u)
        return;
    // Bit 0: pulsada desde la ultima consulta (para no perder pulsaciones cortas entre consultas).
    const SHORT k = GetAsyncKeyState(VK_F9);
    const bool f9 = (k & 0x8001) != 0;
    if (f9 && !s_f9)
    {
        HANDLE proc = GetCurrentProcess();
        static bool symOk = false;
        if (!symOk)
        {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            symOk = SymInitialize(proc, nullptr, TRUE) != FALSE;
        }
        std::unordered_map<std::string, uint64_t> porFuncion;
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        for (const auto &kv : s_cnt)
        {
            auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
            std::memset(buf, 0, sizeof buf);
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 255;
            DWORD64 disp = 0;
            porFuncion[symOk && SymFromAddr(proc, kv.first, &disp, si) ? std::string(si->Name) : std::string("?")] += kv.second;
        }
        std::vector<std::pair<uint64_t, std::string>> lista;
        for (auto &kv : porFuncion)
            lista.emplace_back(kv.second, kv.first);
        std::sort(lista.begin(), lista.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        char nombre[40];
        std::snprintf(nombre, sizeof nombre, "cvt_tramo_%u.txt", s_tramo);
        if (FILE *f = std::fopen(nombre, "w"))
        {
            for (const auto &e : lista)
                std::fprintf(f, "%llu %s\n", static_cast<unsigned long long>(e.first), e.second.c_str());
            std::fclose(f);
        }
        std::fprintf(stderr, "[sfn:cvt] tramo %u guardado en %s (%zu funciones)\n", s_tramo, nombre, lista.size());
        ++s_tramo;
        s_cnt.clear();
    }
    s_f9 = f9;
}

// SFN: modo 6 de CVT.W.S: las funciones de sfn_cvt_redondear.txt (un nombre por linea) redondean; el resto trunca.
bool sfnCvtRedondearAqui(void *ret)
{
    // Cada direccion de vuelta se resuelve una vez a su nombre de funcion (SymFromAddr) y se guarda la respuesta.
    static std::vector<std::string> s_nombres;
    static std::unordered_map<DWORD64, bool> s_cache;
    static bool s_cargado = false, s_symOk = false;
    HANDLE proc = GetCurrentProcess();
    if (!s_cargado)
    {
        s_cargado = true;
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        s_symOk = SymInitialize(proc, nullptr, TRUE) != FALSE;
        if (FILE *f = std::fopen("sfn_cvt_redondear.txt", "r"))
        {
            char linea[300];
            while (std::fgets(linea, sizeof linea, f))
            {
                linea[std::strcspn(linea, "\r\n ")] = 0;
                if (linea[0])
                    s_nombres.emplace_back(linea);
            }
            std::fclose(f);
        }
        std::fprintf(stderr, "[sfn:cvt] %zu funciones redondean\n", s_nombres.size());
    }
    const DWORD64 a = reinterpret_cast<DWORD64>(ret);
    const auto it = s_cache.find(a);
    if (it != s_cache.end())
        return it->second;
    bool r = false;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
    std::memset(buf, 0, sizeof buf);
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (s_symOk && SymFromAddr(proc, a, &disp, si))
    {
        for (const auto &n : s_nombres)
            if (n == si->Name)
            {
                r = true;
                std::fprintf(stderr, "[sfn:cvt] redondea en %s\n", si->Name);
                break;
            }
    }
    s_cache.emplace(a, r);
    return r;
}

// SFN: con sfn_afinidad.txt, cada hilo principal (juego, VU1, GS) va a un nucleo fisico propio y los auxiliares del
// GS a los nucleos restantes, para que ningun hilo principal comparta nucleo (hyperthreading) con otro ocupado.
// Supone la numeracion habitual de Windows: los dos procesadores logicos de un nucleo son 2n y 2n+1.
void sfnFijarHilo(const char *papel)
{
    static const bool on = [] { FILE *f = std::fopen("sfn_afinidad.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (!on)
        return;
    const DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (n < 8u || n > 64u)
        return;
    DWORD_PTR mask = 0;
    if (std::strcmp(papel, "Juego") == 0)
        mask = 1ull << 0;
    else if (std::strcmp(papel, "VU1") == 0)
        mask = 1ull << 2;
    else if (std::strcmp(papel, "GS") == 0)
        mask = 1ull << 4;
    else // auxiliares: del nucleo 3 en adelante
        for (DWORD i = 6; i < n; ++i)
            mask |= static_cast<DWORD_PTR>(1ull << i);
    SetThreadAffinityMask(GetCurrentThread(), mask);
}

// SFN (18-11): Windows 11 aplica "EcoQoS" (ahorro de energia: reloj bajo, nucleos lentos) a los procesos que no
// considera importantes, p. ej. cuando la ventana no tiene el foco. Medido en la plataforma a x3: los hilos del juego,
// VU1 y GS iban a ratos a la mitad de velocidad (ns por instruccion del VU1 x2) y el juego bajaba a 15-27 fps con la
// GPU a pleno reloj. Aqui el proceso y sus hilos principales piden siempre velocidad completa y que se respete la
// resolucion del temporizador. No cambia nada del juego. sfn_ecoqos.txt deja que Windows decida (como antes).
static void sfnSinEcoQos(bool proceso)
{
    static const bool off = [] { FILE *f = std::fopen("sfn_ecoqos.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (off)
        return;
    if (proceso)
    {
        PROCESS_POWER_THROTTLING_STATE ps{};
        ps.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        ps.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4u; // 0x4 = IGNORE_TIMER_RESOLUTION (Win11)
        ps.StateMask = 0; // 0 = no reducir
        if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &ps, sizeof ps))
        {
            ps.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED; // Windows 10: sin el bit del temporizador
            SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &ps, sizeof ps);
        }
        std::fprintf(stderr, "[sfn:ecoqos] ahorro de energia de Windows desactivado para el juego\n");
    }
    THREAD_POWER_THROTTLING_STATE ts{};
    ts.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    ts.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    ts.StateMask = 0;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &ts, sizeof ts);
}

void sfnPerfilRegistrarHilo(const char *nombre)
{
    static std::once_flag s_proc;
    std::call_once(s_proc, [] { sfnSinEcoQos(true); });
    sfnSinEcoQos(false);
    {
        // SFN (23-11): nombre del hilo visible desde fuera (GetThreadDescription), para medir la CPU de cada hilo con
        // la ventana sin perfilador. No cambia nada del juego.
        wchar_t w[32] = L"sfn_";
        for (int i = 0; nombre[i] && i < 26; ++i)
            w[4 + i] = static_cast<wchar_t>(nombre[i]), w[5 + i] = 0;
        SetThreadDescription(GetCurrentThread(), w);
    }
    sfnFijarHilo(nombre);
    if (!perfilActivo())
        return;
    HANDLE h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
        return;
    {
        std::lock_guard<std::mutex> l(g_mtx);
        auto *t = new SfnHiloPerfil();
        t->h = h;
        t->nombre = nombre;
        g_hilos.push_back(t);
    }
    if (!g_arrancado.exchange(true))
        std::thread(bucle).detach();
}

// SFN (7-11): vigilancia de escrituras en una zona de la RAM del EE (sfn_vigia.txt: "inicio_s dir_hex long_hex",
// por defecto "60 6E0000 1000"). La zona se protege contra escritura; cada escritura salta a un manejador que
// apunta que codigo escribio (direccion de la CPU del PC -> funcion traducida FUN_xxx), donde y que valor habia
// antes y despues, la deja pasar (paso a paso) y vuelve a proteger. sfnVigiaVolcar() lo escribe en sfn_vigia_N.txt
// (se llama al detectar una desincronizacion del VIF1). Lento, pero con la grabacion exacta del mando la partida
// se repite igual aunque el juego vaya mas lento.
namespace
{
    struct SfnVigiaEv { uint64_t rip; uint32_t addr; uint32_t hilo; uint32_t antes[4]; uint32_t despues[4]; };
    constexpr size_t kVigiaN = 1u << 16;
    SfnVigiaEv *g_vEv = nullptr;
    std::atomic<uint64_t> g_vIdx{0};
    uint8_t *g_vRam = nullptr;   // base de la RAM del EE en el PC
    uint8_t *g_vIni = nullptr;   // zona vigilada (alineada a pagina)
    size_t g_vLen = 0;
    bool g_vArmada = false;
    thread_local bool t_vPend = false;
    thread_local SfnVigiaEv t_vEv;

    LONG CALLBACK sfnVigiaManejador(PEXCEPTION_POINTERS ep)
    {
        const DWORD code = ep->ExceptionRecord->ExceptionCode;
        if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2 && ep->ExceptionRecord->ExceptionInformation[0] == 1)
        {
            uint8_t *p = reinterpret_cast<uint8_t *>(ep->ExceptionRecord->ExceptionInformation[1]);
            if (p < g_vIni || p >= g_vIni + g_vLen)
                return EXCEPTION_CONTINUE_SEARCH;
            t_vEv.rip = ep->ContextRecord->Rip;
            t_vEv.addr = static_cast<uint32_t>(p - g_vRam);
            t_vEv.hilo = GetCurrentThreadId();
            std::memcpy(t_vEv.antes, g_vRam + (t_vEv.addr & ~15u), 16);
            t_vPend = true;
            DWORD viejo;
            VirtualProtect(g_vIni, g_vLen, PAGE_READWRITE, &viejo);
            ep->ContextRecord->EFlags |= 0x100; // un paso y vuelve aqui
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (code == EXCEPTION_SINGLE_STEP && t_vPend)
        {
            t_vPend = false;
            std::memcpy(t_vEv.despues, g_vRam + (t_vEv.addr & ~15u), 16);
            g_vEv[g_vIdx.fetch_add(1) & (kVigiaN - 1u)] = t_vEv;
            DWORD viejo;
            VirtualProtect(g_vIni, g_vLen, PAGE_READONLY, &viejo);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
}

// Desde el planificador del EE: arma la vigilancia cuando toca (una vez).
void sfnVigiaVolcar(uint32_t n);
void sfnVigiaTick(uint8_t *rdram)
{
    static int estado = -1; // -1 sin leer, 0 apagada, 1 esperando
    static double inicio = 60.0;
    static uint32_t dir = 0x6E0000u, len = 0x1000u;
    static std::chrono::steady_clock::time_point t0;
    static double finVolcado = 0.0; // 9-11: cuarto campo opcional: volcar (sfn_vigia_0.txt) en esa lectura (negativo) o segundo
    static bool volcado = false;
    extern std::atomic<uint32_t> g_sfnLecturaMando;
    if (g_vArmada)
    {
        if (finVolcado != 0.0 && !volcado &&
            (finVolcado < 0.0 ? g_sfnLecturaMando.load(std::memory_order_relaxed) >= static_cast<uint32_t>(-finVolcado)
                              : std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= finVolcado))
        {
            volcado = true;
            sfnVigiaVolcar(0u);
        }
        return;
    }
    if (estado == 0)
        return;
    if (estado < 0)
    {
        FILE *f = std::fopen("sfn_vigia.txt", "r");
        if (!f) { estado = 0; return; }
        unsigned a = 0, b = 0; double s = 0, e = 0;
        const int leidos = std::fscanf(f, "%lf %x %x %lf", &s, &a, &b, &e);
        if (leidos >= 3) { inicio = s; dir = a; len = b; }
        if (leidos == 4) finVolcado = e;
        std::fclose(f);
        estado = 1;
        t0 = std::chrono::steady_clock::now();
        return;
    }
    // 8-11: inicio negativo = lectura del mando (repeticion exacta), mas fiable que los segundos.
    extern std::atomic<uint32_t> g_sfnLecturaMando;
    if (inicio < 0.0 ? g_sfnLecturaMando.load(std::memory_order_relaxed) < static_cast<uint32_t>(-inicio)
                     : std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < inicio)
        return;
    g_vRam = rdram;
    const uintptr_t ini = reinterpret_cast<uintptr_t>(rdram + dir) & ~uintptr_t(0xFFF);
    const uintptr_t fin = (reinterpret_cast<uintptr_t>(rdram + dir + len) + 0xFFF) & ~uintptr_t(0xFFF);
    g_vIni = reinterpret_cast<uint8_t *>(ini);
    g_vLen = fin - ini;
    g_vEv = new SfnVigiaEv[kVigiaN]();
    AddVectoredExceptionHandler(1, sfnVigiaManejador);
    DWORD viejo;
    VirtualProtect(g_vIni, g_vLen, PAGE_READONLY, &viejo);
    g_vArmada = true;
    std::fprintf(stderr, "[sfn:vigia] vigilando RAM del EE 0x%x-0x%x\n", static_cast<unsigned>(ini - reinterpret_cast<uintptr_t>(rdram)),
                 static_cast<unsigned>(fin - reinterpret_cast<uintptr_t>(rdram)));
}

void sfnVigiaVolcar(uint32_t n)
{
    if (!g_vArmada)
        return;
    char nombre[64];
    std::snprintf(nombre, sizeof nombre, "sfn_vigia_%u.txt", n);
    FILE *f = std::fopen(nombre, "w");
    if (!f)
        return;
    HANDLE proc = GetCurrentProcess();
    static bool symOk = [&] { SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); return SymInitialize(proc, nullptr, TRUE) != FALSE; }();
    (void)symOk;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    std::unordered_map<uint64_t, std::string> cache;
    auto nombreDe = [&](uint64_t rip) -> const std::string &
    {
        auto it = cache.find(rip);
        if (it != cache.end())
            return it->second;
        SYMBOL_INFO *si = reinterpret_cast<SYMBOL_INFO *>(buf);
        std::memset(buf, 0, sizeof buf);
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        std::string s = SymFromAddr(proc, rip, &disp, si) ? std::string(si->Name) + "+" + std::to_string(disp) : std::string("?");
        return cache.emplace(rip, s).first->second;
    };
    const uint64_t fin = g_vIdx.load();
    const uint64_t ini = fin > kVigiaN ? fin - kVigiaN : 0;
    std::fprintf(f, "# %llu escrituras vigiladas en total; ultimas %llu. Formato: n hilo funcion dir antes->despues (16 bytes)\n",
                 (unsigned long long)fin, (unsigned long long)(fin - ini));
    std::unordered_map<std::string, uint32_t> porFuncion;
    for (uint64_t i = ini; i < fin; ++i)
    {
        const SfnVigiaEv &e = g_vEv[i & (kVigiaN - 1u)];
        const std::string &fn = nombreDe(e.rip);
        ++porFuncion[fn];
        std::fprintf(f, "%llu %u %s %08x %08x%08x%08x%08x -> %08x%08x%08x%08x\n", (unsigned long long)i, e.hilo, fn.c_str(), e.addr,
                     e.antes[0], e.antes[1], e.antes[2], e.antes[3], e.despues[0], e.despues[1], e.despues[2], e.despues[3]);
    }
    std::fprintf(f, "# por funcion:\n");
    for (const auto &kv : porFuncion)
        std::fprintf(f, "# %8u %s\n", kv.second, kv.first.c_str());
    std::fclose(f);
    std::fprintf(stderr, "[sfn:vigia] volcado %s\n", nombre);
}
#else
void sfnFijarHilo(const char *) {}
void sfnPerfilRegistrarHilo(const char *) {}
void sfnCvtNotar(void *) {}
bool sfnCvtRedondearAqui(void *) { return false; }
void sfnVigiaTick(uint8_t *) {}
void sfnVigiaVolcar(uint32_t) {}
#endif
