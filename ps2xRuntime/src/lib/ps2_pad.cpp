#include "runtime/ps2_pad.h"
#include "sfn_diag.h" // SFN: kSfnDiag (trazas solo en la version de desarrollo)
#include "ps2_host_backend.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include "sfn_options.h"
#include "sfn_controller.h"
#if defined(_WIN32)
#include "sfn_mando_generico.h"
// De GLFW, que va dentro de raylib (raylib no trae glfw3.h a la vista).
extern "C"
{
    int glfwJoystickPresent(int jid);
    int glfwJoystickIsGamepad(int jid);
    const char *glfwGetJoystickGUID(int jid);
    const float *glfwGetJoystickAxes(int jid, int *count);
    const unsigned char *glfwGetJoystickButtons(int jid, int *count);
    const unsigned char *glfwGetJoystickHats(int jid, int *count);
    int glfwUpdateGamepadMappings(const char *string);
}
#endif

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    // Bits de la palabra de botones del mando de PS2 (el numero de bit es el numero de accion de sfn_controller.h).
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_SELECT = 0x0001u;

    // SFN (12-11): direcciones del stick izquierdo desde el teclado (WASD). Van aparte de la cruceta (flechas): en el
    // juego la cruceta cambia de habilidad y el stick mueve a Max; antes cada tecla hacia las dos cosas a la vez y al
    // andar sonaba el cambio de habilidad. (15-11: tambien las del stick derecho, sin tecla por defecto.)
    constexpr uint32_t SFN_STICK_LEFT = 1u << 16;
    constexpr uint32_t SFN_STICK_DOWN = 1u << 17;
    constexpr uint32_t SFN_STICK_RIGHT = 1u << 18;
    constexpr uint32_t SFN_STICK_UP = 1u << 19;
    constexpr int kSfnPulsaciones = 24; // 16 botones + 4 direcciones de cada stick
    constexpr int kMandos = 4;          // posiciones de mando que mira raylib
}

// ------------------------------------------------------------------------------------------------------------------
// SFN (15-11): asignacion configurable (sfn_controller.h). Vale cualquier mando conectado (se suman todos) y el teclado a la
// vez. Antes la asignacion era fija y, con un mando conectado, el teclado no se leia.
namespace
{
    constexpr const char *kFicheroMando = "controller.ini"; // SFN (23-11): antes mando.ini (sfnMigrarNombres lo renombra)
    // Clave de cada accion en controller.ini (23-11: en ingles; las de antes, en kClavesViejas, se siguen leyendo).
    constexpr const char *kClaves[kSfnAcciones] = {
        "select", "l3", "r3", "start", "up", "right", "down", "left", "l2", "r2", "l1", "r1",
        "triangle", "circle", "cross", "square", "lstick_left", "lstick_down", "lstick_right", "lstick_up",
        "rstick_left", "rstick_down", "rstick_right", "rstick_up", "menu"};
    constexpr const char *kClavesViejas[kSfnAcciones] = {
        "select", "l3", "r3", "start", "arriba", "derecha", "abajo", "izquierda", "l2", "r2", "l1", "r1",
        "triangulo", "circulo", "cruz", "cuadrado", "izq_izquierda", "izq_abajo", "izq_derecha", "izq_arriba",
        "der_izquierda", "der_abajo", "der_derecha", "der_arriba", "menu"};

    SfnMando mandoInicial()
    {
        SfnMando m;
        sfnMandoPorDefecto(m);
        return m;
    }
    SfnMando g_mando = mandoInicial();

    bool codigoValido(int cod, int accion)
    {
        if (cod == kSfnMandoNada || (cod >= 1 && cod <= 31) || (cod >= kSfnMandoEje && cod < kSfnMandoEje + 8))
            return true;
        return cod == kSfnMandoCombo && accion == kSfnAccionMenu;
    }

    // Lo que marca en este momento un codigo de mando, de 0 a 1, sumando todos los mandos conectados.
    float valorCodigo(int cod)
    {
        float v = 0.0f;
        if (cod >= 1 && cod <= 31)
        {
            for (int g = 0; g < kMandos; ++g)
                if (IsGamepadAvailable(g) && IsGamepadButtonDown(g, cod))
                    v = 1.0f;
        }
        else if (cod >= kSfnMandoEje && cod < kSfnMandoEje + 8)
        {
            const int eje = (cod - kSfnMandoEje) >> 1;
            const float signo = ((cod - kSfnMandoEje) & 1) ? 1.0f : -1.0f;
            for (int g = 0; g < kMandos; ++g)
                if (IsGamepadAvailable(g))
                    v = std::max(v, signo * GetGamepadAxisMovement(g, eje));
        }
        return v;
    }
    bool codigoPulsado(int cod) { return valorCodigo(cod) > 0.5f; }

    // Start + Select a la vez en el mando (la combinacion por defecto para abrir el menu).
    bool comboMenu()
    {
        return g_mando.boton[kSfnAccionMenu] == kSfnMandoCombo && codigoPulsado(g_mando.boton[0]) && codigoPulsado(g_mando.boton[3]);
    }

    // Acciones activas ahora (bits 0..23) por botones del mando y teclas. En ana[8], lo que piden los ejes del mando
    // para las ocho direcciones de los sticks (acciones 16..23), de 0 a 1 y ya con la zona muerta: un stick que no
    // vuelve exactamente al centro movia la camara o al personaje solo.
    uint32_t accionesActivas(float *ana)
    {
        const SfnMando &c = g_mando;
        const float zona = static_cast<float>(std::clamp(c.zonaMuerta, 0, 90)) / 100.0f;
        uint32_t m = 0u;
        for (int a = 0; a < kSfnAccionMenu; ++a)
        {
            const int cod = c.boton[a];
            bool pulsada = false;
            if (a >= 16 && cod >= kSfnMandoEje && cod < kSfnMandoEje + 8)
            {
                const float v = valorCodigo(cod);
                ana[a - 16] = v <= zona ? 0.0f : (v - zona) / (1.0f - zona);
            }
            else
                pulsada = codigoPulsado(cod);
            for (int t = 0; t < 2; ++t)
                if (c.tecla[a][t] > 0 && IsKeyDown(c.tecla[a][t]))
                    pulsada = true;
            if (pulsada)
                m |= 1u << a;
        }
        return m;
    }

    int64_t sfnAhoraNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}

SfnMando &sfnMando() { return g_mando; }

void sfnMandoPorDefecto(SfnMando &m)
{
    for (int a = 0; a < kSfnAcciones; ++a)
    {
        m.boton[a] = kSfnMandoNada;
        m.tecla[a][0] = m.tecla[a][1] = 0;
    }
    m.zonaMuerta = 15;
    auto poner = [&m](int accion, int boton, int t0 = 0, int t1 = 0)
    {
        m.boton[accion] = boton;
        m.tecla[accion][0] = t0;
        m.tecla[accion][1] = t1;
    };
    poner(0, GAMEPAD_BUTTON_MIDDLE_LEFT, KEY_TAB);
    poner(1, GAMEPAD_BUTTON_LEFT_THUMB);
    poner(2, GAMEPAD_BUTTON_RIGHT_THUMB);
    poner(3, GAMEPAD_BUTTON_MIDDLE_RIGHT, KEY_ENTER);
    // Flechas = cruceta (menus y cambio de habilidad); WASD = stick izquierdo (mover a Max).
    poner(4, GAMEPAD_BUTTON_LEFT_FACE_UP, KEY_UP);
    poner(5, GAMEPAD_BUTTON_LEFT_FACE_RIGHT, KEY_RIGHT);
    poner(6, GAMEPAD_BUTTON_LEFT_FACE_DOWN, KEY_DOWN);
    poner(7, GAMEPAD_BUTTON_LEFT_FACE_LEFT, KEY_LEFT);
    poner(8, GAMEPAD_BUTTON_LEFT_TRIGGER_2, KEY_LEFT_SHIFT);
    poner(9, GAMEPAD_BUTTON_RIGHT_TRIGGER_2, KEY_RIGHT_SHIFT);
    poner(10, GAMEPAD_BUTTON_LEFT_TRIGGER_1, KEY_Q);
    poner(11, GAMEPAD_BUTTON_RIGHT_TRIGGER_1, KEY_E);
    poner(12, GAMEPAD_BUTTON_RIGHT_FACE_UP, KEY_V, KEY_KP_1);
    poner(13, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, KEY_C, KEY_ESCAPE);
    poner(14, GAMEPAD_BUTTON_RIGHT_FACE_DOWN, KEY_X, KEY_SPACE);
    poner(15, GAMEPAD_BUTTON_RIGHT_FACE_LEFT, KEY_Z, KEY_KP_0);
    poner(16, kSfnMandoEje + GAMEPAD_AXIS_LEFT_X * 2, KEY_A);
    poner(17, kSfnMandoEje + GAMEPAD_AXIS_LEFT_Y * 2 + 1, KEY_S);
    poner(18, kSfnMandoEje + GAMEPAD_AXIS_LEFT_X * 2 + 1, KEY_D);
    poner(19, kSfnMandoEje + GAMEPAD_AXIS_LEFT_Y * 2, KEY_W);
    poner(20, kSfnMandoEje + GAMEPAD_AXIS_RIGHT_X * 2);
    poner(21, kSfnMandoEje + GAMEPAD_AXIS_RIGHT_Y * 2 + 1);
    poner(22, kSfnMandoEje + GAMEPAD_AXIS_RIGHT_X * 2 + 1);
    poner(23, kSfnMandoEje + GAMEPAD_AXIS_RIGHT_Y * 2);
    poner(kSfnAccionMenu, kSfnMandoCombo);
}

// controller.ini: una linea por accion, "clave=codigo_del_mando tecla1 tecla2" (numeros; ver sfn_controller.h), y dead_zone.
void sfnMandoCargar()
{
    sfnMandoPorDefecto(g_mando);
    FILE *f = std::fopen(kFicheroMando, "r");
    if (!f)
        return;
    char linea[256];
    while (std::fgets(linea, sizeof linea, f))
    {
        char *p = linea;
        while (*p == ' ' || *p == '\t')
            ++p;
        char *igual = std::strchr(p, '=');
        if (*p == ';' || *p == '#' || !igual)
            continue;
        *igual = '\0';
        char *fin = igual;
        while (fin > p && (fin[-1] == ' ' || fin[-1] == '\t'))
            *--fin = '\0';
        int v[3] = {kSfnMandoNada, 0, 0};
        const int n = std::sscanf(igual + 1, "%d %d %d", &v[0], &v[1], &v[2]);
        if (n < 1)
            continue;
        if (std::strcmp(p, "dead_zone") == 0 || std::strcmp(p, "zona_muerta") == 0)
        {
            g_mando.zonaMuerta = std::clamp(v[0], 0, 50);
            continue;
        }
        for (int a = 0; a < kSfnAcciones; ++a)
        {
            if (std::strcmp(p, kClaves[a]) != 0 && std::strcmp(p, kClavesViejas[a]) != 0)
                continue;
            if (codigoValido(v[0], a))
                g_mando.boton[a] = v[0];
            if (a != kSfnAccionMenu)
                for (int t = 0; t < 2; ++t)
                    g_mando.tecla[a][t] = (v[t + 1] >= 32 && v[t + 1] <= 348) ? v[t + 1] : 0;
        }
    }
    std::fclose(f);
    std::fprintf(stderr, "[sfn:mando] asignacion leida de %s (zona muerta %d %%)\n", kFicheroMando, g_mando.zonaMuerta);
}

void sfnMandoGuardar()
{
    FILE *f = std::fopen(kFicheroMando, "w");
    if (!f)
        return;
    std::fprintf(f, "; Shining Force Neo (PC) controller and keyboard mapping. Change it in \"Controller setup\"\n");
    std::fprintf(f, "; (launcher or F1). Delete this file to go back to the default mapping.\n");
    std::fprintf(f, "; action=controller key1 key2. Controller: -1 none, 1..17 button, 100..107 stick half-axis, 200 Start+Select.\n");
    std::fprintf(f, "; Keys: key code (0 = none).\n");
    std::fprintf(f, "dead_zone=%d\n", g_mando.zonaMuerta);
    for (int a = 0; a < kSfnAcciones; ++a)
        std::fprintf(f, "%s=%d %d %d\n", kClaves[a], g_mando.boton[a], g_mando.tecla[a][0], g_mando.tecla[a][1]);
    std::fclose(f);
}

int sfnMandoCapturar(bool reiniciar)
{
    static bool s_centrado[kMandos][4];
    if (reiniciar)
    {
        std::memset(s_centrado, 0, sizeof s_centrado);
        return kSfnMandoNada;
    }
    for (int g = 0; g < kMandos; ++g)
    {
        if (!IsGamepadAvailable(g))
            continue;
        for (int b = 1; b <= 31; ++b)
            if (IsGamepadButtonPressed(g, b))
                return b;
        // Sticks: cuenta al pasar de 0,65 despues de haber estado cerca del centro (un stick que ya estaba empujado
        // al empezar no vale). Los gatillos analogicos llegan como botones (L2/R2).
        for (int eje = 0; eje < 4; ++eje)
        {
            const float v = GetGamepadAxisMovement(g, eje);
            if (v > -0.3f && v < 0.3f)
                s_centrado[g][eje] = true;
            else if (s_centrado[g][eje] && (v > 0.65f || v < -0.65f))
                return kSfnMandoEje + eje * 2 + (v > 0.0f ? 1 : 0);
        }
    }
    return kSfnMandoNada;
}

bool sfnMandoMenuPulsado()
{
    static bool s_antes = false;
    const int cod = g_mando.boton[kSfnAccionMenu];
    const bool ahora = cod == kSfnMandoCombo ? comboMenu() : codigoPulsado(cod);
    const bool pulsado = ahora && !s_antes;
    s_antes = ahora;
    return pulsado;
}

// SFN: pulsaciones que la ventana ha visto. El juego lee el mando una vez por fotograma (o menos si va justo); un
// toque corto que empezara y acabara entre dos lecturas se perdia. La ventana (hilo principal, cada refresco) las
// apunta aqui y las lecturas las siguen viendo pulsadas al menos 60 ms.
namespace
{
    // Hasta cuando (steady_clock, ns) sigue "pulsado" cada boton tras verse pulsado en la ventana: al menos 60 ms, dos
    // lecturas del juego a 30 fps, para que llegue tanto el boton como la direccion del stick que simula.
    std::atomic<int64_t> g_sfnPadHasta[kSfnPulsaciones]{};
    // Fotograma del juego en que se vio cada pulsacion: se mantiene tambien hasta que el juego haya dibujado dos mas
    // (si va lento, 60 ms no bastan: a 12 fps entre dos lecturas del mando pasan ~80 ms), como mucho 0,4 s mas (con el
    // juego sin dibujar, p. ej. cargando, no se queda pulsada).
    std::atomic<uint32_t> g_sfnPadFoto[kSfnPulsaciones]{};
    // SFN (15-11): el menu de opciones ha estado abierto. Lo que siga pulsado al cerrarlo (el boton de aceptar o de
    // volver, Esc, Start + Select...) no llega al juego hasta que se suelte.
    std::atomic<bool> g_sfnBloquearPulsado{false};
}

#if defined(_WIN32)
namespace
{
    // SFN (22-12): da botones a los mandos conectados que GLFW no conoce (sfn_mando_generico.h). Espera a que el mando
    // mande su primer dato (algo distinto de cero): antes de eso no se sabe que ejes son gatillos.
    void repartirDesconocidos()
    {
        static std::string s_hecho[kMandos];
        for (int g = 0; g < kMandos; ++g)
        {
            if (!glfwJoystickPresent(g))
            {
                s_hecho[g].clear();
                continue;
            }
            if (glfwJoystickIsGamepad(g))
                continue;
            const char *guid = glfwGetJoystickGUID(g);
            if (!guid || s_hecho[g] == guid)
                continue;
            int nEjes = 0, nBotones = 0, nCrucetas = 0;
            const float *ejes = glfwGetJoystickAxes(g, &nEjes);
            const unsigned char *botones = glfwGetJoystickButtons(g, &nBotones);
            glfwGetJoystickHats(g, &nCrucetas);
            if (!ejes || !botones)
                continue;
            bool vivo = false;
            for (int e = 0; e < nEjes; ++e)
                vivo = vivo || ejes[e] > 0.001f || ejes[e] < -0.001f;
            for (int b = 0; b < nBotones; ++b)
                vivo = vivo || botones[b] != 0;
            if (!vivo)
                continue;
            s_hecho[g] = guid;
            const std::string linea = sfnMandoGenerico(guid, ejes, nEjes, nBotones - 4 * nCrucetas, nCrucetas);
            if (!linea.empty())
                glfwUpdateGamepadMappings(linea.c_str());
            std::fprintf(stderr, "[sfn:mandos] \"%s\" no esta en la lista (%d ejes, %d botones, %d crucetas): %s -> %s\n",
                         GetGamepadName(g), nEjes, nBotones - 4 * nCrucetas, nCrucetas,
                         linea.empty() ? "sin reparto" : linea.c_str(), glfwJoystickIsGamepad(g) ? "vale" : "no vale");
        }
    }
}
#endif

void sfnPadMuestrearVentana()
{
#if defined(_WIN32)
    repartirDesconocidos();
#endif
    uint32_t m = 0u;
    {
        // SFN diagnostico (7-11): que mandos ve el port (cada 10 s) y que teclas llegan (las 300 primeras). Si el mando
        // llega traducido a teclado (Steam Input, software del fabricante) o en otra posicion, se ve aqui.
        static double s_t = -100.0;
        if (GetTime() - s_t > 10.0)
        {
            s_t = GetTime();
            for (int g = 0; g < kMandos; ++g)
                if (IsGamepadAvailable(g))
                    std::fprintf(stderr, "[sfn:mandos] posicion %d: \"%s\" ejes=%d\n", g, GetGamepadName(g), GetGamepadAxisCount(g));
        }
    }
    const SfnMando &c = g_mando;
    // Cola de teclas pulsadas de raylib: incluye las que se pulsan y sueltan entre dos refrescos.
    for (int k = GetKeyPressed(); k != 0; k = GetKeyPressed())
    {
        static int s_nt = 0;
        if (kSfnDiag && s_nt++ < 300)
            std::fprintf(stderr, "[sfn:tecla] %d t=%.2f\n", k, GetTime());
        for (int a = 0; a < kSfnPulsaciones; ++a)
            if (c.tecla[a][0] == k || c.tecla[a][1] == k)
                m |= 1u << a;
    }
    for (int a = 0; a < kSfnPulsaciones; ++a)
    {
        const int cod = c.boton[a];
        if (cod < 1 || cod > 31)
            continue;
        for (int g = 0; g < kMandos; ++g)
            if (IsGamepadAvailable(g) && IsGamepadButtonPressed(g, cod))
                m |= 1u << a;
    }
    if (g_sfnMenuAbierto.load(std::memory_order_relaxed)) // lo pulsado en el menu de opciones no va al juego
    {
        g_sfnBloquearPulsado.store(true, std::memory_order_relaxed);
        for (auto &h : g_sfnPadHasta)
            h.store(0);
        return;
    }
    if (m)
    {
        const int64_t hasta = sfnAhoraNs() + 60000000;
        for (int i = 0; i < kSfnPulsaciones; ++i)
            if (m & (1u << i))
            {
                g_sfnPadHasta[i].store(hasta);
                g_sfnPadFoto[i].store(g_sfnFotogramasJuego.load(std::memory_order_relaxed));
            }
    }
}

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    // SFN: con el menu de opciones (F1) abierto, el juego ve el mando en reposo.
    if (g_sfnMenuAbierto.load(std::memory_order_relaxed))
        return true;

    float ana[8] = {};
    uint32_t m = accionesActivas(ana);
    {
        // SFN diagnostico (7-11): ejes del mando cada 5 s (un eje que no vuelve a 0 es un stick "empujado" siempre).
        static int64_t s_t = 0;
        const int64_t ahora = sfnAhoraNs();
        if (ahora - s_t > 5000000000ll)
        {
            s_t = ahora;
            for (int g = 0; g < kMandos; ++g)
                if (IsGamepadAvailable(g))
                    std::fprintf(stderr, "[sfn:ejes] mando=\"%s\" ejes=%d LX=%.2f LY=%.2f RX=%.2f RY=%.2f LT=%.2f RT=%.2f\n", GetGamepadName(g),
                                 GetGamepadAxisCount(g), GetGamepadAxisMovement(g, GAMEPAD_AXIS_LEFT_X), GetGamepadAxisMovement(g, GAMEPAD_AXIS_LEFT_Y),
                                 GetGamepadAxisMovement(g, GAMEPAD_AXIS_RIGHT_X), GetGamepadAxisMovement(g, GAMEPAD_AXIS_RIGHT_Y),
                                 GetGamepadAxisMovement(g, GAMEPAD_AXIS_LEFT_TRIGGER), GetGamepadAxisMovement(g, GAMEPAD_AXIS_RIGHT_TRIGGER));
        }
    }
    // Start + Select abre el menu: mientras esten los dos pulsados, el juego no ve ninguno.
    if (comboMenu())
        m &= ~static_cast<uint32_t>(PAD_START | PAD_SELECT);
    // Lo que seguia pulsado al cerrar el menu de opciones no cuenta hasta que se suelte.
    static uint32_t s_bloqueado = 0u;
    if (g_sfnBloquearPulsado.exchange(false, std::memory_order_relaxed))
        s_bloqueado = 0xFFFFFFFFu;
    s_bloqueado &= m;

    // SFN: mas las pulsaciones cortas que la ventana vio desde la ultima lectura (ver sfnPadMuestrearVentana).
    {
        const int64_t ahora = sfnAhoraNs();
        const uint32_t foto = g_sfnFotogramasJuego.load(std::memory_order_relaxed);
        for (int i = 0; i < kSfnPulsaciones; ++i)
            if (g_sfnPadHasta[i].load(std::memory_order_relaxed) > ahora ||
                (g_sfnPadHasta[i].load(std::memory_order_relaxed) + 400000000 > ahora && foto - g_sfnPadFoto[i].load(std::memory_order_relaxed) < 2u))
                m |= 1u << i;
    }
    m &= ~s_bloqueado;

    const uint16_t btns = static_cast<uint16_t>(~m & 0xFFFFu);
    // Sticks analogicos del mando (ana: izquierda, abajo, derecha, arriba de cada stick).
    data[6] = static_cast<uint8_t>(128 + (ana[2] - ana[0]) * 127);
    data[7] = static_cast<uint8_t>(128 + (ana[1] - ana[3]) * 127);
    data[4] = static_cast<uint8_t>(128 + (ana[6] - ana[4]) * 127);
    data[5] = static_cast<uint8_t>(128 + (ana[5] - ana[7]) * 127);

    // SFN: el juego mueve a Max con el stick izquierdo; si el del mando esta centrado, las teclas (WASD) o los botones
    // asignados a sus direcciones lo simulan. (Hasta el 12-11 lo simulaba tambien la cruceta, y el juego recibia
    // cruceta + stick a la vez: cambiaba de habilidad al andar.) Lo mismo con el stick derecho.
    for (int s = 0; s < 2; ++s)
    {
        uint8_t &x = data[s == 0 ? 6 : 4], &y = data[s == 0 ? 7 : 5];
        const uint32_t d = m >> (s * 4);
        if (x > 0x70 && x < 0x90 && y > 0x70 && y < 0x90)
        {
            if (d & SFN_STICK_LEFT) x = 0x00;
            if (d & SFN_STICK_RIGHT) x = 0xFF;
            if (d & SFN_STICK_UP) y = 0x00;
            if (d & SFN_STICK_DOWN) y = 0xFF;
        }
    }
    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
