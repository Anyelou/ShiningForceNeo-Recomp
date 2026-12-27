#include <chrono>
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "sfn_options.h"
#include "ps2_log.h"
#include "runtime/ps2_memory.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <sstream>

namespace
{
    static constexpr uint32_t kHostFrameWidth = 640u;

    GSPrimReg decodePrimRegister(uint64_t value)
    {
        GSPrimReg prim{};
        prim.type = static_cast<GSPrimType>(value & 0x7u);
        prim.iip = ((value >> 3) & 1u) != 0u;
        prim.tme = ((value >> 4) & 1u) != 0u;
        prim.fge = ((value >> 5) & 1u) != 0u;
        prim.abe = ((value >> 6) & 1u) != 0u;
        prim.aa1 = ((value >> 7) & 1u) != 0u;
        prim.fst = ((value >> 8) & 1u) != 0u;
        prim.ctxt = ((value >> 9) & 1u) != 0u;
        prim.fix = ((value >> 10) & 1u) != 0u;
        return prim;
    }

    static inline uint64_t loadLE64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    struct PackedGifPacketTag
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint32_t payloadOffset = 0u;
        uint32_t nloop = 0u;
        uint32_t nreg = 0u;
        uint8_t regs[16]{};
    };

    template <typename Visitor>
    bool visitPackedGifPacket(const uint8_t *data, uint32_t sizeBytes, Visitor &&visitor)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            PackedGifPacketTag tag{};
            tag.lo = loadLE64(data + offset);
            tag.hi = loadLE64(data + offset + 8u);

            const uint8_t flg = static_cast<uint8_t>((tag.lo >> 58u) & 0x3u);
            if (flg != GIF_FMT_PACKED)
                return false;

            tag.nloop = static_cast<uint32_t>(tag.lo & 0x7FFFu);
            tag.nreg = static_cast<uint32_t>((tag.lo >> 60u) & 0xFu);
            if (tag.nreg == 0u)
                tag.nreg = 16u;

            const uint64_t payloadBytes64 =
                static_cast<uint64_t>(tag.nloop) * static_cast<uint64_t>(tag.nreg) * 16ull;
            if (payloadBytes64 > 0xFFFFFFFFull)
                return false;

            offset += 16u;
            const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);
            if (payloadBytes > sizeBytes - offset)
                return false;

            tag.payloadOffset = offset;
            for (uint32_t i = 0u; i < tag.nreg; ++i)
                tag.regs[i] = static_cast<uint8_t>((tag.hi >> (i * 4u)) & 0xFu);

            if (!visitor(tag))
                return false;

            offset += payloadBytes;
        }

        return offset == sizeBytes;
    }

    bool validatePackedGifPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        return visitPackedGifPacket(data, sizeBytes, [](const PackedGifPacketTag &)
                                    { return true; });
    }

    std::atomic<uint32_t> s_debugGifPacketCount{0};
    std::atomic<uint32_t> s_debugGsRegisterCount{0};
    std::atomic<uint32_t> s_debugGsPackedVertexCount{0};
    std::atomic<uint32_t> s_debugGsVertexKickCount{0};
    std::atomic<uint32_t> s_debugCopyRegCount{0};
    std::atomic<uint32_t> s_debugTexaWriteCount{0};
    std::atomic<uint32_t> s_debugCvFontUploadCount{0};
    std::atomic<uint32_t> s_debugLocalCopyCount{0};
}


// SFN: 16:9 panoramica (opciones). La escena 3D ya sale con mas campo de vision (parche de camara del juego), pero
// la interfaz (vidas, minimapa, anillo, menus, textos) se dibuja en coordenadas de pantalla 4:3 y al mostrar la
// imagen en 16:9 saldria estirada un 33%. Se reconoce por su profundidad: el juego la dibuja con la Z al maximo
// (0xFFFFD-0xFFFFF), o con Z 0 y sin test de profundidad (2D puro), en un buffer del tamano de la pantalla. La escena,
// los efectos y el minimapa salen de la proyeccion de la camara (Z < 0x40000), que el parche ya ensancha: el minimapa
// se dibuja sin test de profundidad pero con Z de 371 a 423, y corregirlo lo dejaria ovalado (medido).
// Se estrecha al 75% (recupera su forma) respecto a un punto de anclaje, como en un juego panoramico de verdad:
//  - lo que esta en una esquina (vida y PM arriba a la izquierda, habilidad abajo a la izquierda, minimapa abajo a la
//    derecha) respecto a su borde, asi queda pegado al borde de la pantalla 16:9 con el mismo margen que en 4:3;
//  - lo demas (dialogos, menus, textos centrados) respecto al centro.
// Para que un elemento hecho de varias piezas no se separe, cada pieza que toca o queda dentro de otra ya dibujada
// (en el mismo grupo, entre dos primitivas de pantalla completa) usa el mismo anclaje: los numeros de la vida van con
// su barra y el texto de un dialogo con su recuadro, aunque caigan cerca de una esquina.
// No se tocan las primitivas que cubren casi toda la pantalla (fundidos, efectos, la copia final) ni las de buffers
// pequenos (texturas que dibuja el propio juego).
//
// El minimapa es especial: el juego lo proyecta con la camara (Z pequena, sin test de profundidad), asi que ya sale
// con su forma, pero sus letras y su marco son interfaz fija. Para que todo encaje, el minimapa entero se desplaza
// (sin deformarlo) al sitio donde caen sus letras. El desplazamiento se calcula con el centro del minimapa del grupo
// anterior, que es estable de un fotograma a otro.
namespace
{
    enum class SfnAncla : uint8_t
    {
        Centro,
        Izquierda,
        Derecha,
    };

    struct SfnZonaMapa
    {
        float x0 = 0.0f, x1 = 0.0f, y0 = 0.0f, y1 = 0.0f;
        bool valida = false;
    };
    SfnZonaMapa s_mapaConstruyendo, s_mapaUsado;
    // SFN (7-11): piezas fijas de interfaz que caen sobre el minimapa (sus letras W/N/S/E y el aro). Su centro no
    // cambia de un fotograma a otro, a diferencia del de la malla del mapa (que crece o mengua al girar la camara):
    // usarlo para desplazar el mapa evita que tiemble unos pixeles a los lados.
    SfnZonaMapa s_aroConstruyendo, s_aroUsado;
    // SFN (2-12, solo 21:9): barras de vida de los enemigos (flotan sobre ellos; Z 0xFFFFC, que el HUD fijo no usa).
    // Su sitio sale de la proyeccion de la camara ensanchada: no se pegan a un borde ni se unen a los grupos del HUD
    // (arrastraban la vida del jugador al centro). Cada barra se estrecha respecto a su propio centro, tomado de la
    // barra del fotograma anterior que toca (la primera pieza es el tope izquierdo, aun no se sabe el ancho).
    std::vector<SfnZonaMapa> s_barrasConstruyendo, s_barrasUsadas;
    // Factor con el que se estrecha la interfaz: 0,75 en 16:9; en 21:9 0,5625 = (4/3) / (64/27), o 0,75 mientras hay un
    // menu a pantalla completa (la imagen se muestra entonces a 16:9; ver g_sfnMenu2DT). Se fija al empezar cada tanda.
    float s_kHud = 0.75f;

    struct SfnGrupoHud
    {
        float x0, y0, x1, y1; // en pantalla (0..ancho, 0..alto), antes de corregir
        SfnAncla ancla;
    };
    std::vector<SfnGrupoHud> s_gruposHud;

    // Anclaje segun donde esta (coordenadas de pantalla, antes de corregir).
    SfnAncla sfnAnclaPorZona(float x0, float y0, float x1, float y1, float ancho, float alto)
    {
        const bool arriba = y1 <= alto * 0.25f, abajo = y0 >= alto * 0.6f;
        if (!arriba && !abajo)
            return SfnAncla::Centro;
        if (x1 <= ancho * 0.45f)
            return SfnAncla::Izquierda;
        if (x0 >= ancho * 0.55f)
            return SfnAncla::Derecha;
        return SfnAncla::Centro;
    }

    // SFN (23-11): columna de habilidades. Con varias habilidades la columna de huecos (abajo a la izquierda) sube hasta
    // media pantalla (el hueco de arriba empieza en y ~214 de 416), fuera de la zona "abajo" de sfnAnclaPorZona. El grupo
    // tomaba el anclaje de su primera pieza, y el juego empieza a dibujar la columna por la habilidad elegida: si era la
    // de arriba, toda la columna quedaba centrada (posicion de 4:3) y se movia al cambiar de habilidad. Lo que esta
    // pegado a un borde de la mitad baja de la pantalla va con ese borde.
    SfnAncla sfnAnclaLateral(float x0, float y0, float x1, float y1, float ancho, float alto, float maxAncho)
    {
        if (y0 < alto * 0.35f || x1 - x0 > ancho * maxAncho)
            return SfnAncla::Centro;
        if (x0 <= ancho * 0.1f)
            return SfnAncla::Izquierda;
        if (x1 >= ancho * 0.9f)
            return SfnAncla::Derecha;
        return SfnAncla::Centro;
    }

    // Grupos laterales (la columna entera) vistos hace poco, en pantalla y antes de corregir. Una pieza que cae sobre uno
    // usa su anclaje aunque sea la primera de su grupo (p. ej. el rotulo con el nombre de la habilidad, que es mas ancho).
    struct SfnRastroLateral
    {
        float x0, y0, x1, y1;
        SfnAncla ancla;
        std::chrono::steady_clock::time_point visto;
        bool alta = false; // 22-12: columna de 5 o mas habilidades (ver sfnColumnaAlta): solo vale para piezas pequenas
    };
    std::vector<SfnRastroLateral> s_rastrosLaterales;

    // SFN (22-12, aviso #2 de GitHub): con 5 o mas habilidades (bastones con muchos hechizos) la columna pasa del 35 % de
    // alto, sfnAnclaLateral la daba por centrada y los iconos se partian entre el borde y el centro. Un grupo estrecho,
    // pegado a un borde, que baja hasta la zona de las habilidades, es la columna. sfn_columna_alta_off.txt: como antes.
    SfnAncla sfnColumnaAlta(float x0, float y0, float x1, float y1, float ancho, float alto)
    {
        static const bool s_off = [] { FILE *f = std::fopen("sfn_columna_alta_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_off || y0 >= alto * 0.35f || y1 < alto * 0.7f || x1 - x0 > ancho * 0.45f)
            return SfnAncla::Centro;
        if (x0 <= ancho * 0.1f)
            return SfnAncla::Izquierda;
        if (x1 >= ancho * 0.9f)
            return SfnAncla::Derecha;
        return SfnAncla::Centro;
    }

    void sfnGuardarRastrosLaterales(float ancho, float alto)
    {
        if (s_gruposHud.empty())
            return;
        // Une los grupos que se tocan (una pieza puede haber abierto un grupo antes de unirse a otro).
        std::vector<SfnGrupoHud> u(s_gruposHud.begin(), s_gruposHud.end());
        for (bool cambio = true; cambio;)
        {
            cambio = false;
            for (size_t i = 0; i < u.size() && !cambio; ++i)
                for (size_t j = i + 1; j < u.size(); ++j)
                    if (u[i].x0 <= u[j].x1 + 3.0f && u[i].x1 >= u[j].x0 - 3.0f && u[i].y0 <= u[j].y1 + 3.0f && u[i].y1 >= u[j].y0 - 3.0f)
                    {
                        u[i].x0 = std::min(u[i].x0, u[j].x0);
                        u[i].x1 = std::max(u[i].x1, u[j].x1);
                        u[i].y0 = std::min(u[i].y0, u[j].y0);
                        u[i].y1 = std::max(u[i].y1, u[j].y1);
                        u.erase(u.begin() + static_cast<std::ptrdiff_t>(j));
                        cambio = true;
                        break;
                    }
        }
        const auto ahora = std::chrono::steady_clock::now();
        s_rastrosLaterales.erase(std::remove_if(s_rastrosLaterales.begin(), s_rastrosLaterales.end(),
                                                [&](const SfnRastroLateral &r) { return ahora - r.visto > std::chrono::milliseconds(250); }),
                                 s_rastrosLaterales.end());
        for (const SfnGrupoHud &g : u)
        {
            SfnAncla a = sfnAnclaLateral(g.x0, g.y0, g.x1, g.y1, ancho, alto, 0.45f);
            const bool alta = a == SfnAncla::Centro && (a = sfnColumnaAlta(g.x0, g.y0, g.x1, g.y1, ancho, alto)) != SfnAncla::Centro;
            if (a == SfnAncla::Centro)
                continue;
            s_rastrosLaterales.erase(std::remove_if(s_rastrosLaterales.begin(), s_rastrosLaterales.end(),
                                                    [&](const SfnRastroLateral &r)
                                                    { return r.x0 <= g.x1 && r.x1 >= g.x0 && r.y0 <= g.y1 && r.y1 >= g.y0; }),
                                     s_rastrosLaterales.end());
            if (s_rastrosLaterales.size() < 32u)
                s_rastrosLaterales.push_back(SfnRastroLateral{g.x0, g.y0, g.x1, g.y1, a, ahora, alta});
        }
    }

    // Coordenada x (de vertice) corregida segun el anclaje. izq/der: bordes de la pantalla en coordenadas de vertice.
    float sfnAnclarX(float x, SfnAncla a, float izq, float der)
    {
        // SFN (2-12): 21:9 (g_sfnPantallaAncha 2, pantalla 64:27 como 2560x1080) estrecha a (4/3) / (64/27) = 0,5625.
        const float k = s_kHud;
        switch (a)
        {
        case SfnAncla::Izquierda: return izq + (x - izq) * k;
        case SfnAncla::Derecha: return der - (der - x) * k;
        default: return (izq + der) * 0.5f + (x - (izq + der) * 0.5f) * k;
        }
    }
}

// SFN (24-11): buferes de la imagen que se ve: origen y destino de la ultima copia a pantalla completa (la que hace el
// juego al final de cada fotograma). Los retratos de los dialogos se componen (cara + ojos/boca animados) en otro bufer
// y luego se copian: estrechar esos dibujos dejaba piezas movidas dentro del retrato (un rectangulo oscuro sobre el
// visor del soldado Mosby), y el retrato asi compuesto seguia mal hasta que cambiaba, aun en 4:3.
namespace
{
    struct SfnCopiaPantalla
    {
        uint32_t origen = 0, destino = 0;
        std::chrono::steady_clock::time_point cuando{};
        bool valida = false;
    };
    SfnCopiaPantalla s_copiasPantalla[2];
}
void sfnApuntarCopiaPantalla(uint32_t origenFbp, uint32_t destinoFbp)
{
    SfnCopiaPantalla &a = s_copiasPantalla[0];
    if (a.valida && a.origen == origenFbp && a.destino == destinoFbp)
    {
        a.cuando = std::chrono::steady_clock::now();
        return;
    }
    s_copiasPantalla[1] = a; // doble bufer: el juego alterna entre dos
    a = SfnCopiaPantalla{origenFbp, destinoFbp, std::chrono::steady_clock::now(), true};
}
static bool sfnBuferDePantalla(uint32_t fbp)
{
    // 25-11: NO arreglo el rectangulo de Mosby (nunca salto: la composicion va en los mismos buferes). Queda apagado;
    // sfn_hud_solo_pantalla.txt lo activa para pruebas.
    static const bool s_activo = [] { FILE *f = std::fopen("sfn_hud_solo_pantalla.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (!s_activo)
        return true;
    const auto ahora = std::chrono::steady_clock::now();
    bool hay = false;
    for (const SfnCopiaPantalla &c : s_copiasPantalla)
        if (c.valida && ahora - c.cuando < std::chrono::seconds(2))
        {
            hay = true;
            if (fbp == c.origen || fbp == c.destino)
                return true;
        }
    return !hay; // sin copias recientes (no se sabe): como antes
}

static void sfnCorregirInterfaz(GSPrimitiveBatch &b)
{
    GSContext &c = b.state.context;
    if (c.frame.fbw * 64u < 512u || b.vertexCount == 0u)
        return;
    if (!sfnBuferDePantalla(c.frame.fbp))
    {
        static const bool s_diagBuf = [] { FILE *f = std::fopen("sfn_anclas_lateral.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        static uint32_t s_nBuf = 0;
        if (s_diagBuf && s_nBuf++ < 200u)
            std::fprintf(stderr, "[sfn:hudbufer] no se corrige: fbp=%u (pantalla %u/%u y %u/%u)\n", c.frame.fbp, s_copiasPantalla[0].origen,
                         s_copiasPantalla[0].destino, s_copiasPantalla[1].origen, s_copiasPantalla[1].destino);
        return;
    }
    const bool zte = ((c.test >> 16) & 1u) != 0u;
    const uint32_t ztst = static_cast<uint32_t>((c.test >> 17) & 3u);
    const bool siempre = !zte || ztst == 1u;
    bool zMax = true, zCero = true, mapaGrande = true;
    for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
    {
        if (b.vertices[i].z < 983040.0) // 0xF0000
            zMax = false;
        if (b.vertices[i].z != 0.0)
            zCero = false;
        if (b.vertices[i].z <= 1048575.0 || b.vertices[i].z >= 16777200.0)
            mapaGrande = false;
    }
    // SFN (27-12): el mapa grande (malla del suelo y niebla marron) sale de la camara, que el parche ya ensancha, pero su Z
    // es ~6,8 millones, por encima de la de los menus (0xFFFFC-0xFFFFF): se tomaba por interfaz, cada triangulo se movia por
    // su cuenta (mapa a trozos) y sus grupos arrastraban al titulo, los botones y el cursor. No se toca.
    // sfn_mapa_grande_off.txt: como antes. Medido con sfn_listado_prims.txt (notas_gs.md, 35).
    static const bool s_mapaOff = [] { FILE *f = std::fopen("sfn_mapa_grande_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    // Fases de los iconos: 0 no hay mapa; 1 recien dibujada la malla (la cara del personaje); 2 botones, titulo y brujula;
    // 3 desde el cursor, que cierra el fotograma, hasta la malla del siguiente (flechas y rombos, que van antes que ella).
    static int s_faseMapa = 0;
    static uint32_t s_laminaIconos = 0u; // tbp + 1 de la lamina de los iconos en esta fase
    if (mapaGrande && !s_mapaOff)
    {
        s_faseMapa = 1;
        s_laminaIconos = 0u;
        return;
    }
    const float ofx = static_cast<float>(c.xyoffset.ofx >> 4), ofy = static_cast<float>(c.xyoffset.ofy >> 4);
    // Tamano de la pantalla: el del recorte cuando ocupa todo el ancho del buffer. Las barras de vida y PM se rellenan
    // con un recorte estrecho (la parte llena), que no es el borde de la pantalla: entonces vale el ultimo visto.
    static float s_anchoPantalla = 512.0f, s_altoPantalla = 416.0f;
    const bool recorteCompleto = c.scissor.x0 == 0u && c.scissor.x1 + 1u >= c.frame.fbw * 64u;
    if (recorteCompleto)
    {
        s_anchoPantalla = static_cast<float>(c.scissor.x1 + 1u);
        s_altoPantalla = static_cast<float>(c.scissor.y1 - c.scissor.y0 + 1u);
    }
    const float anchoP = s_anchoPantalla, altoP = s_altoPantalla;
    float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
    for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
    {
        x0 = std::min(x0, b.vertices[i].x);
        x1 = std::max(x1, b.vertices[i].x);
        y0 = std::min(y0, b.vertices[i].y - ofy);
        y1 = std::max(y1, b.vertices[i].y - ofy);
    }
    const float izq = ofx, der = izq + anchoP; // bordes, en coordenadas de vertice
    if (g_sfnPantallaAncha == 2)
    {
        // Diagnostico (sfn_menu219_diag.txt): piezas grandes con textura, una linea por tipo distinto.
        static const bool s_diagMenu = [] { FILE *f = std::fopen("sfn_menu219_diag.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_diagMenu && zMax && b.state.prim.tme && x1 - x0 >= anchoP * 0.45f && y1 - y0 >= altoP * 0.3f)
        {
            static std::vector<uint64_t> s_vistos;
            const uint64_t clave = (static_cast<uint64_t>(c.tex0.tbp0) << 40) | (static_cast<uint64_t>(c.tex0.psm) << 32) | (static_cast<uint64_t>(b.state.prim.abe) << 31) | (static_cast<uint64_t>(std::max(0.0f, x0 - izq) / 8.0f) << 16) | static_cast<uint64_t>(std::max(0.0f, y0) / 8.0f);
            if (s_vistos.size() < 4000u && std::find(s_vistos.begin(), s_vistos.end(), clave) == s_vistos.end())
            {
                s_vistos.push_back(clave);
                std::fprintf(stderr, "[sfn:menudiag] x %.0f-%.0f y %.0f-%.0f (pant %.0fx%.0f) z0=%.0f zte=%d ztst=%u nv=%u prim=%u tbp=%x psm=%x abe=%d\n", x0 - izq, x1 - izq,
                             y0, y1, anchoP, altoP, b.vertices[0].z, zte ? 1 : 0, ztst, b.vertexCount, static_cast<unsigned>(b.state.prim.type),
                             static_cast<unsigned>(c.tex0.tbp0), static_cast<unsigned>(c.tex0.psm), b.state.prim.abe ? 1 : 0);
            }
        }
        // SFN (2-12): panel de un menu a pantalla completa (diario, guardar...): con textura, Z 0 en los tres vertices
        // y test GEQUAL (el HUD va con la Z al maximo; la escena nunca tiene todo a 0), de mas de medio ancho y 0,4 de
        // alto sin ocupar toda la pantalla (las franjas de 64 px y los fundidos no cuentan).
        // 2-12: el estado (y equipo) lleva dos paneles mas estrechos: el izquierdo mide 0,34 del ancho y 0,65 del alto. El
        // menu en anillo (0,29 x 0,36) no cuenta: se ve bien ensanchado.
        // El logotipo del titulo va con Z 1 (no 0) y mide 0,70 x 0,23: unica pieza grande con Z 1 vista en las pruebas.
        const float wP = x1 - x0, hP = y1 - y0;
        bool zUno = b.vertexCount >= 3u;
        for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
            if (b.vertices[i].z != 1.0)
                zUno = false;
        // La pantalla de titulo (fondo blanco) son 4 cuadrados de 256 con Z maxima y textura de 8 bits con paleta (psm
        // 0x13); los efectos de pantalla completa del juego van en franjas de 512x128 de 24 bits (psm 1): no cuentan.
        const bool cuadroPaleta = zMax && b.state.prim.type == GS_PRIM_SPRITE && (c.tex0.psm == 0x13u || c.tex0.psm == 0x14u) &&
                                  wP >= anchoP * 0.45f && hP >= altoP * 0.3f;
        if (zte && ztst == 2u && b.state.prim.tme && wP < anchoP * 0.97f &&
            ((zCero && ((wP >= anchoP * 0.5f && hP >= altoP * 0.4f) || (wP >= anchoP * 0.3f && hP >= altoP * 0.55f))) ||
             (zUno && wP >= anchoP * 0.6f && hP >= altoP * 0.2f) || cuadroPaleta))
            g_sfnMenu2DT.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                               std::memory_order_relaxed);
        s_kHud = sfnMenu2DReciente() ? 0.75f : 0.5625f;
    }
    else
        s_kHud = 0.75f;
    if (x1 - x0 >= anchoP * 0.97f || y1 - y0 >= altoP * 0.85f || (x1 - x0 >= anchoP * 0.45f && y1 - y0 >= altoP * 0.3f))
    {
        // Ocupa la pantalla, todo su alto o todo su ancho, o un cuarto de ella (fundidos, la copia final y los
        // efectos de pantalla completa, que el juego hace por franjas de 64 pixeles o por cuadrantes de 256x256 con
        // la Z al maximo): no se toca, y cierra los grupos.
        if (s_mapaConstruyendo.valida)
        {
            s_mapaUsado = s_mapaConstruyendo;
            s_mapaConstruyendo.valida = false;
        }
        if (s_aroConstruyendo.valida)
        {
            s_aroUsado = s_aroConstruyendo;
            s_aroConstruyendo.valida = false;
        }
        if (s_faseMapa == 2)
            s_faseMapa = 0;
        sfnGuardarRastrosLaterales(anchoP, altoP);
        s_gruposHud.clear();
        if (!s_barrasConstruyendo.empty())
        {
            s_barrasUsadas.swap(s_barrasConstruyendo);
            s_barrasConstruyendo.clear();
        }
        return;
    }
    // Sin test de profundidad y con Z pequena: el minimapa (proyectado, abajo) y tambien el relleno de las barras de
    // vida y PM (arriba), que es interfaz fija. Solo lo de la parte baja se trata como minimapa.
    const bool proyectado = siempre && !zMax && !zCero;
    if (proyectado && y0 >= altoP * 0.6f)
    {
        // Proyectado sin test de profundidad (el minimapa): se desplaza entero, segun su zona.
        SfnZonaMapa &z = s_mapaConstruyendo;
        if (!z.valida)
            z = SfnZonaMapa{x0, x1, y0, y1, true};
        else
        {
            z.x0 = std::min(z.x0, x0);
            z.x1 = std::max(z.x1, x1);
            z.y0 = std::min(z.y0, y0);
            z.y1 = std::max(z.y1, y1);
        }
        if (s_mapaUsado.valida)
        {
            const SfnAncla a = sfnAnclaPorZona(s_mapaUsado.x0 - izq, s_mapaUsado.y0, s_mapaUsado.x1 - izq, s_mapaUsado.y1, anchoP, altoP);
            // El mapa se mueve lo mismo que su aro de letras (fijo); si aun no se ha visto, como antes.
            const float cm = s_aroUsado.valida ? (s_aroUsado.x0 + s_aroUsado.x1) * 0.5f : (s_mapaUsado.x0 + s_mapaUsado.x1) * 0.5f;
            const float desplazamiento = sfnAnclarX(cm, a, izq, der) - cm;
            for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
                b.vertices[i].x += desplazamiento;
        }
        return;
    }
    if (!zMax && !(siempre && zCero) && !proyectado)
        return; // escena 3D y efectos

    // SFN (27-12): iconos sobre el mapa grande, con la Z de los menus y todos de la misma lamina. Orden del juego: flechas
    // y rombos, malla, cara del personaje, botones, rotulo, titulo, brujula (misma lamina, pero fija) y cursor (24x24,
    // siempre en el centro). Su sitio sale de la camara ya ensanchada: cada uno se estrecha respecto a su propio centro
    // (rectangulo: su mitad; pareja de triangulos: la mitad del lado mas largo, que es la diagonal del cuadrado) y no abre
    // grupo, para no arrastrar a los botones ni al titulo.
    if (s_faseMapa != 0 && zMax && b.state.prim.tme)
    {
        const bool rect = b.state.prim.type == GS_PRIM_SPRITE;
        const uint32_t lamina = c.tex0.tbp0 + 1u;
        if (s_faseMapa == 1 && s_laminaIconos == 0u && x1 - x0 <= 40.0f && y1 - y0 <= 40.0f)
            s_laminaIconos = lamina;
        if (s_faseMapa == 1 && lamina != s_laminaIconos)
            s_faseMapa = 2;
        else if (s_faseMapa == 3 && lamina != s_laminaIconos)
            s_faseMapa = 0; // se ha cerrado el mapa
        if (s_faseMapa == 2 && rect && std::fabs(x1 - x0 - 24.0f) <= 1.0f && std::fabs(y1 - y0 - 24.0f) <= 1.0f &&
            std::fabs((x0 + x1) * 0.5f - (izq + der) * 0.5f) <= 1.0f && std::fabs((y0 + y1) * 0.5f - altoP * 0.47f) <= altoP * 0.05f)
        {
            s_faseMapa = 3;
            s_laminaIconos = lamina;
        }
        if ((s_faseMapa == 1 || s_faseMapa == 3) && lamina == s_laminaIconos && b.vertexCount >= (rect ? 2u : 3u))
        {
            const uint32_t n = rect ? 2u : 3u;
            float mejor = -1.0f, cx = 0.0f;
            for (uint32_t i = 0; i < n; ++i)
            {
                const GSVertex &p = b.vertices[i], &q = b.vertices[(i + 1u) % n];
                const float d = (p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y);
                if (d > mejor)
                {
                    mejor = d;
                    cx = (p.x + q.x) * 0.5f;
                }
            }
            for (uint32_t i = 0; i < n; ++i)
            {
                b.vertices[i].x = cx + (b.vertices[i].x - cx) * s_kHud;
                if (rect) // en pixeles enteros, como los demas rectangulos
                    b.vertices[i].x = std::round(b.vertices[i].x);
            }
            return;
        }
    }

    // SFN (2-12): barras de vida de los enemigos en 21:9 (ver s_barrasUsadas). sfn_barras_enemigos_off.txt: como el HUD.
    static const bool s_barrasOff = [] { FILE *f = std::fopen("sfn_barras_enemigos_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (g_sfnPantallaAncha == 2 && !s_barrasOff && zMax)
    {
        bool barra = true;
        for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
            if (b.vertices[i].z != 1048572.0)
                barra = false;
        if (barra)
        {
            constexpr float kH = 3.0f;
            auto toca = [&](const SfnZonaMapa &r) { return x0 <= r.x1 + kH && x1 >= r.x0 - kH && y0 <= r.y1 + kH && y1 >= r.y0 - kH; };
            SfnZonaMapa *g = nullptr;
            for (SfnZonaMapa &r : s_barrasConstruyendo)
                if (toca(r))
                {
                    g = &r;
                    break;
                }
            if (!g && s_barrasConstruyendo.size() < 256u)
            {
                s_barrasConstruyendo.push_back(SfnZonaMapa{x0, x1, y0, y1, true});
                g = &s_barrasConstruyendo.back();
            }
            if (g)
            {
                g->x0 = std::min(g->x0, x0);
                g->x1 = std::max(g->x1, x1);
                g->y0 = std::min(g->y0, y0);
                g->y1 = std::max(g->y1, y1);
            }
            // Centro: el de la barra del fotograma anterior que toca a esta (la de mas solape vertical); si no hay, el
            // de lo que va de esta barra.
            float cx = g ? (g->x0 + g->x1) * 0.5f : (x0 + x1) * 0.5f;
            const SfnZonaMapa ref = g ? *g : SfnZonaMapa{x0, x1, y0, y1, true};
            float mejor = -1.0f;
            for (const SfnZonaMapa &r : s_barrasUsadas)
                if (ref.x0 <= r.x1 + kH && ref.x1 >= r.x0 - kH && ref.y0 <= r.y1 + kH && ref.y1 >= r.y0 - kH)
                {
                    const float s = std::min(ref.y1, r.y1) - std::max(ref.y0, r.y0) - std::fabs((r.x0 + r.x1) - (ref.x0 + ref.x1)) * 0.01f;
                    if (s > mejor)
                    {
                        mejor = s;
                        cx = (r.x0 + r.x1) * 0.5f;
                    }
                }
            const float k = s_kHud;
            const bool rect = b.state.prim.type == GS_PRIM_SPRITE;
            for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
            {
                b.vertices[i].x = cx + (b.vertices[i].x - cx) * k;
                if (rect)
                    b.vertices[i].x = std::round(b.vertices[i].x);
            }
            if (!recorteCompleto)
            {
                const float rx0 = std::floor(cx + (ofx + static_cast<float>(c.scissor.x0) - cx) * k - ofx);
                const float rx1 = std::ceil(cx + (ofx + static_cast<float>(c.scissor.x1) + 1.0f - cx) * k - ofx) - 1.0f;
                c.scissor.x0 = static_cast<uint16_t>(std::clamp(rx0, 0.0f, 2047.0f));
                c.scissor.x1 = static_cast<uint16_t>(std::clamp(rx1, rx0, 2047.0f));
            }
            return;
        }
    }

    // Interfaz fija: anclaje del grupo al que pertenece (toca o esta dentro de una pieza ya dibujada), o por su zona.
    const float sx0 = x0 - izq, sx1 = x1 - izq;
    constexpr float kHolgura = 3.0f;
    // sfn_columna_off.txt: sin el anclaje lateral del 23-11 (como antes), para comparar.
    static const bool s_sinLateral = [] { FILE *f = std::fopen("sfn_columna_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    SfnAncla ancla = SfnAncla::Centro;
    SfnGrupoHud *grupo = nullptr;
    // SFN (23-11): una pieza que por su sitio va a una esquina no se une a un grupo centrado que no llega a tocar (a 1-3 px,
    // dentro de la holgura). El aro del retrato del companero (centrado) se mueve un pixel y a veces quedaba a 3 de
    // la barra de vida (x 199 / 202): la vida y los PM tomaban su anclaje y saltaban a la posicion de 4:3.
    // sfn_hud_grupo_viejo.txt: como antes.
    static const bool s_grupoViejo = [] { FILE *f = std::fopen("sfn_hud_grupo_viejo.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    const SfnAncla anclaPropia = sfnAnclaPorZona(sx0, y0, sx1, y1, anchoP, altoP);
    // SFN (28-11, PRUEBA, sfn_hud_grupo_solape.txt): entre los grupos que toca, el de mas superficie en comun en vez del
    // mas reciente. En el dialogo con Mosby la pieza del visor (320,116)-(364,162) se unia al marco de arriba (anclado a
    // la izquierda) y no al retrato (centrado): rectangulo oscuro. Sin el fichero, como siempre.
    static const bool s_grupoSolape = [] { FILE *f = std::fopen("sfn_hud_grupo_solape.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (s_grupoSolape && !s_grupoViejo)
    {
        float mejorA = -1.0f;
        for (auto it = s_gruposHud.rbegin(); it != s_gruposHud.rend(); ++it)
        {
            if (!(sx0 <= it->x1 + kHolgura && sx1 >= it->x0 - kHolgura && y0 <= it->y1 + kHolgura && y1 >= it->y0 - kHolgura))
                continue;
            if (it->ancla == SfnAncla::Centro && anclaPropia != SfnAncla::Centro && (sx1 < it->x0 || sx0 > it->x1 || y1 < it->y0 || y0 > it->y1))
                continue;
            const float w = std::min(sx1, it->x1) - std::max(sx0, it->x0), h = std::min(y1, it->y1) - std::max(y0, it->y0);
            const float a = (w > 0.0f && h > 0.0f) ? w * h : 0.0f;
            if (a > mejorA)
            {
                mejorA = a;
                grupo = &*it;
            }
        }
    }
    else
    for (auto it = s_gruposHud.rbegin(); it != s_gruposHud.rend(); ++it)
        if (sx0 <= it->x1 + kHolgura && sx1 >= it->x0 - kHolgura && y0 <= it->y1 + kHolgura && y1 >= it->y0 - kHolgura)
        {
            // Solo si no llega a tocarlo (queda a 1-3 px): las baldosas de 64 px del fondo de los dialogos comparten
            // borde con las de encima y deben seguir en su grupo (si no, los retratos se partian).
            if (!s_grupoViejo && it->ancla == SfnAncla::Centro && anclaPropia != SfnAncla::Centro &&
                (sx1 < it->x0 || sx0 > it->x1 || y1 < it->y0 || y0 > it->y1))
            {
                static const bool s_diagGrupo = [] { FILE *f = std::fopen("sfn_anclas_lateral.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
                static uint32_t s_nGr = 0;
                if (s_diagGrupo && s_nGr++ < 4000u)
                {
                    extern std::atomic<uint32_t> g_sfnLecturaMando;
                    std::fprintf(stderr, "[sfn:grupo] lect=%u pieza (%.0f,%.0f)-(%.0f,%.0f) zona=%d no se une a (%.0f,%.0f)-(%.0f,%.0f)\n",
                                 g_sfnLecturaMando.load(std::memory_order_relaxed), sx0, y0, sx1, y1, static_cast<int>(anclaPropia),
                                 it->x0, it->y0, it->x1, it->y1);
                }
                continue;
            }
            // SFN (2-12, 16:9 y 21:9; el usuario pidio tambien 16:9): ni aunque se solape un poco. La cuna del anillo del
            // companero (triangulo, x ~194-233 de 512) pisa 5 px el marco de la vida (x ~43-199) y la vida y los PM se
            // iban al centro en las peleas. No se une si solo se solapa de lado, en una franja fina (menos del 25 % de su
            // ancho). Las baldosas de los retratos y del recuadro de los dialogos comparten borde (solape 0) o se apilan
            // (solape horizontal completo): siguen en su grupo. Una primera version ("al menos la mitad dentro") partia
            // los dialogos: simulado con salidas\anclas_mosby.txt (scratchpad de la sesion del 2-12, sim_mitad.pl).
            static const bool s_mitadOff = [] { FILE *f = std::fopen("sfn_hud_mitad_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            if (!s_grupoViejo && !s_mitadOff && it->ancla == SfnAncla::Centro && anclaPropia != SfnAncla::Centro)
            {
                const float w = std::min(sx1, it->x1) - std::max(sx0, it->x0), h = std::min(y1, it->y1) - std::max(y0, it->y0);
                if (w > 0.0f && w < 0.25f * (sx1 - sx0) && h > 0.0f)
                    continue;
            }
            grupo = &*it;
            break;
        }
    if (grupo)
    {
        ancla = grupo->ancla;
        grupo->x0 = std::min(grupo->x0, sx0);
        grupo->x1 = std::max(grupo->x1, sx1);
        grupo->y0 = std::min(grupo->y0, y0);
        grupo->y1 = std::max(grupo->y1, y1);
    }
    else
    {
        ancla = sfnAnclaPorZona(sx0, y0, sx1, y1, anchoP, altoP);
        if (ancla == SfnAncla::Centro && !s_sinLateral)
        {
            // 23-11: pegado a un borde (columna de habilidades), o sobre una columna vista hace poco.
            // 23-11 noche: solo piezas pequenas (los huecos de habilidad miden ~56x58). Los retratos de los dialogos se
            // dibujan por franjas (~78x100) y el fondo del dialogo por bandas: su franja baja tocaba un lado y se iba al
            // borde mientras la de arriba seguia centrada (retrato partido). sfn_columna_grande.txt: sin este limite.
            static const bool s_columnaGrande = [] { FILE *f = std::fopen("sfn_columna_grande.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            if (s_columnaGrande || (sx1 - sx0 <= anchoP * 0.15f && y1 - y0 <= altoP * 0.2f))
                ancla = sfnAnclaLateral(sx0, y0, sx1, y1, anchoP, altoP, 0.25f);
            if (ancla == SfnAncla::Centro && sx1 - sx0 <= anchoP * 0.45f)
            {
                const auto ahora = std::chrono::steady_clock::now();
                // Los huecos (~56x58) y el rotulo; las franjas de los retratos (~78x100) no.
                const float wP = sx1 - sx0, hP = y1 - y0;
                const bool pequena = (wP <= anchoP * 0.15f && hP <= altoP * 0.2f) || hP <= altoP * 0.1f;
                for (const SfnRastroLateral &r : s_rastrosLaterales)
                    if (ahora - r.visto <= std::chrono::milliseconds(250) && (!r.alta || pequena) && sx0 <= r.x1 + kHolgura && sx1 >= r.x0 - kHolgura &&
                        y0 <= r.y1 + kHolgura && y1 >= r.y0 - kHolgura)
                    {
                        ancla = r.ancla;
                        break;
                    }
            }
            // SFN diagnostico (24-11, sfn_anclas_lateral.txt): piezas que la regla lateral (o un rastro) saca del centro.
            static const bool s_diagLateral = [] { FILE *f = std::fopen("sfn_anclas_lateral.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            static uint32_t s_nLat = 0;
            if (s_diagLateral && ancla != SfnAncla::Centro && s_nLat++ < 4000u)
            {
                extern std::atomic<uint32_t> g_sfnLecturaMando;
                std::fprintf(stderr, "[sfn:lateral] lect=%u (%.0f,%.0f)-(%.0f,%.0f) ancla=%d\n", g_sfnLecturaMando.load(std::memory_order_relaxed),
                             sx0, y0, sx1, y1, static_cast<int>(ancla));
            }
        }
        if (s_gruposHud.size() < 256u)
            s_gruposHud.push_back(SfnGrupoHud{sx0, y0, sx1, y1, ancla});
    }
    if (s_mapaUsado.valida && ancla == SfnAncla::Derecha && x0 <= s_mapaUsado.x1 && x1 >= s_mapaUsado.x0 &&
        y0 <= s_mapaUsado.y1 && y1 >= s_mapaUsado.y0)
    {
        // Pieza fija sobre el minimapa (letras, aro): se recuerda su zona (coordenadas de vertice, antes de corregir).
        SfnZonaMapa &z = s_aroConstruyendo;
        if (!z.valida)
            z = SfnZonaMapa{x0, x1, y0, y1, true};
        else
        {
            z.x0 = std::min(z.x0, x0);
            z.x1 = std::max(z.x1, x1);
            z.y0 = std::min(z.y0, y0);
            z.y1 = std::max(z.y1, y1);
        }
    }
    {
        // SFN diagnostico (sfn_anclas.txt): decisiones de anclaje de la interfaz.
        static int s_desde = 100; // 23-11: el fichero puede llevar el inicio: segundos (< 1000) o lectura del mando (>= 1000)
        extern std::atomic<uint32_t> g_sfnLecturaMando;
        static const bool s_diag = [] { FILE *f = std::fopen("sfn_anclas.txt", "r"); if (f) { if (std::fscanf(f, "%d", &s_desde) != 1) s_desde = 100; std::fclose(f); } return f != nullptr; }();
        static uint32_t s_n = 0;
        static const auto s_t0 = std::chrono::steady_clock::now();
        // 24-11: con sfn_anclas_ahora.txt en la carpeta (sin cerrar el juego), apunta las 3000 piezas siguientes desde
        // ese momento (se mira una vez por segundo). Para pillar un dialogo concreto mientras se juega.
        static bool s_ahora = false;
        static uint32_t s_nAhora = 0;
        static auto s_ultMirada = std::chrono::steady_clock::now();
        if (!s_ahora && std::chrono::steady_clock::now() - s_ultMirada > std::chrono::seconds(1))
        {
            s_ultMirada = std::chrono::steady_clock::now();
            if (FILE *f = std::fopen("sfn_anclas_ahora.txt", "r")) { std::fclose(f); s_ahora = true; std::fprintf(stderr, "[sfn:ancla] empieza (sfn_anclas_ahora.txt)\n"); }
        }
        if (s_ahora && s_nAhora < 3000u && ++s_nAhora)
            std::fprintf(stderr, "[sfn:ancla] (%.0f,%.0f)-(%.0f,%.0f) pantalla=%.0fx%.0f izq=%.0f ancla=%d grupo=%d recorte=%d-%d prim=%d fbp=%u\n", sx0, y0, sx1, y1,
                         anchoP, altoP, izq, static_cast<int>(ancla), grupo ? 1 : 0, static_cast<int>(c.scissor.x0), static_cast<int>(c.scissor.x1),
                         static_cast<int>(b.state.prim.type), c.frame.fbp);
        if (s_diag && s_n < 3000u && (s_desde >= 1000 ? g_sfnLecturaMando.load(std::memory_order_relaxed) >= static_cast<uint32_t>(s_desde) : std::chrono::steady_clock::now() - s_t0 > std::chrono::seconds(s_desde)) && ++s_n)
            std::fprintf(stderr, "[sfn:ancla] (%.0f,%.0f)-(%.0f,%.0f) pantalla=%.0fx%.0f izq=%.0f ancla=%d grupo=%d z=%.0f ztst=%u tbp=%x tipo=%u\n", sx0, y0, sx1, y1,
                         anchoP, altoP, izq, static_cast<int>(ancla), grupo ? 1 : 0, b.vertices[0].z, ztst, static_cast<unsigned>(c.tex0.tbp0), static_cast<unsigned>(b.state.prim.type));
    }
    // SFN (20-11): los rectangulos se dejan en pixeles enteros. Con decimales (p. ej. 254,5) el GS en GPU muestrea la
    // textura en la rejilla del pixel original y, a resolucion interna, las submuestras del borde izquierdo caen antes del
    // primer texel: con REPEAT el filtro bilineal mezcla la columna del otro lado del atlas. Era la linea oscura que cruzaba
    // el arco verde del anillo del companero (borde izquierdo de la cara, la columna 127 del atlas es negra opaca). Un
    // borde compartido por dos piezas se redondea igual en las dos, asi que no se abren huecos.
    const bool rectangulo = b.state.prim.type == GS_PRIM_SPRITE;
    // SFN (28-11): al redondear cada rectangulo por separado, su textura se corria hasta medio pixel del juego. Los
    // retratos de los dialogos son una cara con ojos y boca animados dibujados encima: quedaban desplazados respecto a
    // la cara (cortes visibles alrededor de ojos y boca, ~3 px a x3). Ahora la coordenada de textura se corrige en lo
    // mismo que se movio el borde, sin salir de su rango (para no volver a mezclar la columna del otro lado del atlas).
    // sfn_hud_redondeo_viejo.txt: como antes.
    // 28-11 (dia): los cortes siguen igual en 4:3 y a resolucion nativa: no venian de aqui. Queda solo como prueba,
    // con sfn_hud_redondeo_textura.txt; sin el fichero, como antes.
    static const bool s_redondeoTextura = [] { FILE *f = std::fopen("sfn_hud_redondeo_textura.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (rectangulo && b.vertexCount >= 2u && b.state.prim.tme && s_redondeoTextura)
    {
        GSVertex &a = b.vertices[0], &z = b.vertices[1];
        const float fa = sfnAnclarX(a.x, ancla, izq, der), fz = sfnAnclarX(z.x, ancla, izq, der);
        const float ra = std::round(fa), rz = std::round(fz);
        if (std::fabs(fz - fa) > 0.5f)
        {
            if (b.state.prim.fst)
            {
                const float ua = static_cast<float>(a.u), uz = static_cast<float>(z.u);
                const float k = (uz - ua) / (fz - fa), lo = std::min(ua, uz), hi = std::max(ua, uz);
                a.u = static_cast<uint16_t>(std::lround(std::clamp(ua + (ra - fa) * k, lo, hi)));
                z.u = static_cast<uint16_t>(std::lround(std::clamp(uz + (rz - fz) * k, lo, hi)));
            }
            else
            {
                const float k = (z.s - a.s) / (fz - fa), lo = std::min(a.s, z.s), hi = std::max(a.s, z.s);
                const float sa = std::clamp(a.s + (ra - fa) * k, lo, hi), sz = std::clamp(z.s + (rz - fz) * k, lo, hi);
                a.s = sa;
                z.s = sz;
            }
        }
        a.x = ra;
        z.x = rz;
    }
    else
        for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
        {
            b.vertices[i].x = sfnAnclarX(b.vertices[i].x, ancla, izq, der);
            if (rectangulo)
                b.vertices[i].x = std::round(b.vertices[i].x);
        }
    if (!recorteCompleto)
    {
        // El recorte (lo lleno de las barras) se mueve con la pieza.
        const float rx0 = std::floor(sfnAnclarX(ofx + static_cast<float>(c.scissor.x0), ancla, izq, der) - ofx);
        const float rx1 = std::ceil(sfnAnclarX(ofx + static_cast<float>(c.scissor.x1) + 1.0f, ancla, izq, der) - ofx) - 1.0f;
        c.scissor.x0 = static_cast<uint16_t>(std::clamp(rx0, 0.0f, 2047.0f));
        c.scissor.x1 = static_cast<uint16_t>(std::clamp(rx1, rx0, 2047.0f));
    }
}

GS::GS()
    : m_backend(sfnGsGpuPedido() ? std::unique_ptr<GSRasterBackend>(std::make_unique<GSGpuBackend>())
                                 : std::unique_ptr<GSRasterBackend>(std::make_unique<GSCpuBackend>())) // SFN: GS en GPU salvo con sfn_gs_cpu.txt
{
    reset();
}

void GS::init(uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs)
{
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    if (!m_backend)
        m_backend = std::make_unique<GSCpuBackend>();
    m_backend->Initialize(vram, vramSize);
    reset();
}

void GS::reset()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::memset(m_ctx, 0, sizeof(m_ctx));
    m_prim = {};
    m_primRegister = {};
    m_prmodeRegister = {};
    m_curR = 0x80;
    m_curG = 0x80;
    m_curB = 0x80;
    m_curA = 0x80;
    m_curQ = 1.0f;
    m_curS = 0.0f;
    m_curT = 0.0f;
    m_curU = 0;
    m_curV = 0;
    m_curFog = 0;
    m_fogR = 0;
    m_fogG = 0;
    m_fogB = 0;
    m_prmodecont = true;
    m_pabe = false;
    m_scanmsk = 0u;
    m_dimx = 0u;
    m_dthe = 0u;
    m_colclamp = 0u;
    m_texa = {0u, false, 0u};
    m_texclut = {0u, 0u, 0u};
    m_bitbltbuf = {};
    m_trxpos = {};
    m_trxreg = {};
    m_trxdir = 3;
    m_vtxCount = 0;
    m_vtxIndex = 0;
    m_preferredDisplaySourceFrame = {};
    m_preferredDisplayDestFbp = 0;
    m_hasPreferredDisplaySource = false;
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        m_backend->Reset();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }

    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;

    for (int i = 0; i < 2; ++i)
    {
        m_ctx[i].frame.fbw = 10;
        m_ctx[i].scissor = {0, 639, 0, 447};
        m_ctx[i].xyoffset = {0, 0};
    }
}

GSContext &GS::activeContext()
{
    return m_ctx[m_prim.ctxt ? 1 : 0];
}

void GS::snapshotVRAM()
{
    // Presentation/debug snapshots run outside m_stateMutex so the EE can keep
    // feeding the GS while a backend performs host-side conversion. Keep the
    // selected backend alive and unswappable for the duration of the call.
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return;
    std::vector<uint8_t> snapshot;
    m_backend->Sync(GSSyncReason::DebugReadback);
    m_backend->SnapshotVram(snapshot);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_displaySnapshot.swap(snapshot);
}

const uint8_t *GS::lockDisplaySnapshot(uint32_t &outSize)
{
    m_snapshotMutex.lock();
    if (m_displaySnapshot.empty())
    {
        outSize = 0;
        return nullptr;
    }

    outSize = static_cast<uint32_t>(m_displaySnapshot.size());
    return m_displaySnapshot.data();
}

GSDebugSnapshot GS::getDebugSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    GSDebugSnapshot snapshot{};
    snapshot.ctx[0] = m_ctx[0];
    snapshot.ctx[1] = m_ctx[1];
    snapshot.prim = m_prim;
    snapshot.texa = m_texa;
    snapshot.texclut = m_texclut;
    snapshot.scanmsk = m_scanmsk;
    snapshot.dimx = m_dimx;
    snapshot.dthe = m_dthe;
    snapshot.colclamp = m_colclamp;
    snapshot.bitbltbuf = m_bitbltbuf;
    snapshot.trxpos = m_trxpos;
    snapshot.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    snapshot.trxdir = transfer.direction;
    snapshot.transferX = transfer.x;
    snapshot.transferY = transfer.y;
    snapshot.transferTotalPixels = transfer.totalPixels;
    snapshot.transferCopiedPixels = transfer.copiedPixels;
    snapshot.lastDisplayBaseBytes = m_lastDisplayBaseBytes;
    snapshot.preferredDisplaySourceFrame = m_preferredDisplaySourceFrame;
    snapshot.preferredDisplayDestFbp = m_preferredDisplayDestFbp;
    snapshot.hasPreferredDisplaySource = m_hasPreferredDisplaySource;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        snapshot.hostPresentationWidth = m_hostPresentationWidth;
        snapshot.hostPresentationHeight = m_hostPresentationHeight;
        snapshot.hostPresentationDisplayFbp = m_hostPresentationDisplayFbp;
        snapshot.hostPresentationSourceFbp = m_hostPresentationSourceFbp;
        snapshot.hostPresentationUsedPreferred = m_hostPresentationUsedPreferred;
        snapshot.hasHostPresentationFrame = m_hasHostPresentationFrame;
    }
    snapshot.localToHostPendingBytes = transfer.localToHostPendingBytes;
    return snapshot;
}

std::vector<GSDebugHistoryEntry> GS::getDebugHistory() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    std::vector<GSDebugHistoryEntry> out;
    out.reserve(m_debugHistoryCount);
    const size_t first = (m_debugHistoryWrite + kDebugHistoryCapacity - m_debugHistoryCount) % kDebugHistoryCapacity;
    for (size_t i = 0; i < m_debugHistoryCount; ++i)
    {
        out.push_back(m_debugHistory[(first + i) % kDebugHistoryCapacity]);
    }
    return out;
}

void GS::clearDebugHistory()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
}

bool GS::isDebugHistoryPaused() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_debugHistoryPaused;
}

void GS::setDebugHistoryPaused(bool paused)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryPaused = paused;
}

GSDebugHistoryEntry GS::makeDebugEventUnlocked(GSDebugEventKind kind) const
{
    GSDebugHistoryEntry entry{};
    entry.kind = kind;
    entry.prim = m_prim;
    const uint32_t ci = m_prim.ctxt ? 1u : 0u;
    entry.frame = m_ctx[ci].frame;
    entry.zbuf = m_ctx[ci].zbuf;
    entry.tex0 = m_ctx[ci].tex0;
    entry.scissor = m_ctx[ci].scissor;
    entry.test = m_ctx[ci].test;
    entry.alpha = m_ctx[ci].alpha;
    entry.bitbltbuf = m_bitbltbuf;
    entry.trxpos = m_trxpos;
    entry.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    entry.trxdir = transfer.direction;
    entry.transferPixels = transfer.totalPixels;
    return entry;
}

void GS::recordDebugEventUnlocked(GSDebugHistoryEntry entry)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    const uint64_t tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    if (m_debugLastVsyncTick == UINT64_MAX)
    {
        m_debugLastVsyncTick = tick;
    }
    else if (tick != m_debugLastVsyncTick)
    {
        ++m_debugFrameIndex;
        m_debugLastVsyncTick = tick;
    }

    entry.seq = m_debugNextSeq++;
    entry.vsyncTick = tick;
    entry.frameIndex = m_debugFrameIndex;

    m_debugHistory[m_debugHistoryWrite] = entry;
    m_debugHistoryWrite = (m_debugHistoryWrite + 1u) % kDebugHistoryCapacity;
    if (m_debugHistoryCount < kDebugHistoryCapacity)
    {
        ++m_debugHistoryCount;
    }
}

void GS::recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::GifTag);
    entry.gifSizeBytes = sizeBytes;
    entry.gifNloop = nloop;
    entry.gifFlg = flg;
    entry.gifNreg = static_cast<uint8_t>(std::min<uint32_t>(nreg, 16u));
    recordDebugEventUnlocked(entry);
}

void GS::recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    case GS_REG_TEXA:
    case GS_REG_TEXCLUT:
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
        break;
    default:
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Register);
    entry.reg = regAddr;
    entry.regValue = value;
    recordDebugEventUnlocked(entry);
}

void GS::recordDrawDebugEventUnlocked(int vertexCount)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    if (vertexCount <= 0)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Draw);
    entry.vertexCount = static_cast<uint32_t>(vertexCount);

    const int count = std::min(vertexCount, kMaxVerts);
    entry.xMin = entry.xMax = m_vtxQueue[0].x;
    entry.yMin = entry.yMax = m_vtxQueue[0].y;
    entry.zMin = entry.zMax = m_vtxQueue[0].z;
    entry.aMin = entry.aMax = m_vtxQueue[0].a;

    for (int i = 1; i < count; ++i)
    {
        const GSVertex &v = m_vtxQueue[i];
        entry.xMin = std::min(entry.xMin, v.x);
        entry.xMax = std::max(entry.xMax, v.x);
        entry.yMin = std::min(entry.yMin, v.y);
        entry.yMax = std::max(entry.yMax, v.y);
        entry.zMin = std::min(entry.zMin, v.z);
        entry.zMax = std::max(entry.zMax, v.z);
        entry.aMin = std::min(entry.aMin, v.a);
        entry.aMax = std::max(entry.aMax, v.a);
    }

    recordDebugEventUnlocked(entry);
}

void GS::recordTransferDebugEventUnlocked()
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Transfer);
    entry.transferPixels = m_backend ? m_backend->GetTransferSnapshot().totalPixels : 0u;
    recordDebugEventUnlocked(entry);
}

void GS::recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Present);
    entry.displayFbp = displayFbp;
    entry.sourceFbp = sourceFbp;
    entry.width = width;
    entry.height = height;
    entry.usedPreferred = usedPreferred;
    recordDebugEventUnlocked(entry);
}

bool GS::getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!m_hasPreferredDisplaySource)
    {
        outSource = {};
        outDestFbp = 0u;
        return false;
    }

    outSource = m_preferredDisplaySourceFrame;
    outDestFbp = m_preferredDisplayDestFbp;
    return true;
}

void GS::unlockDisplaySnapshot()
{
    m_snapshotMutex.unlock();
}

uint32_t GS::getLastDisplayBaseBytes() const
{
    return m_lastDisplayBaseBytes;
}

void GS::refreshDisplaySnapshot()
{
    snapshotVRAM();
}

GSPresentationRequest GS::buildPresentationRequestUnlocked() const
{
    GSPresentationRequest request{};
    if (!m_privRegs)
        return request;
    request.pmode = m_privRegs->pmode;
    request.smode2 = m_privRegs->smode2;
    request.dispfb1 = m_privRegs->dispfb1;
    request.display1 = m_privRegs->display1;
    request.dispfb2 = m_privRegs->dispfb2;
    request.display2 = m_privRegs->display2;
    request.bgcolor = m_privRegs->bgcolor;
    request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
    request.contextFrames[0] = m_ctx[0].frame;
    request.contextFrames[1] = m_ctx[1].frame;
    request.preferredSource = m_preferredDisplaySourceFrame;
    request.preferredDestFbp = m_preferredDisplayDestFbp;
    // SFN (sfn_sin_preferida.txt): no usar la "fuente preferida" (el origen de la ultima copia a pantalla completa)
    // y mostrar lo que indica DISPFB, para comprobar si esa heuristica es la que hace parpadear y ocultar ventanas.
    static const bool s_sinPreferida = [] { FILE *f = std::fopen("sfn_sin_preferida.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    request.hasPreferredSource = m_hasPreferredDisplaySource && !s_sinPreferida;
    return request;
}

void GS::latchHostPresentationFrame()
{
    GSPresentationRequest request{};
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        if (!m_backend || !m_privRegs)
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            return;
        }
        request = buildPresentationRequestUnlocked();
    }

    PresentationFrame frame{};
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Presentation);
            frame = m_backend->Present(request);
        }
    }

    const bool hasFrame = static_cast<bool>(frame);
    const uint32_t displayFbp = frame.displayFbp;
    const uint32_t sourceFbp = frame.sourceFbp;
    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    const bool usedPreferred = frame.usedPreferred;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame = std::move(frame.pixels);
        m_hostPresentationWidth = width;
        m_hostPresentationHeight = height;
        m_hostPresentationDisplayFbp = displayFbp;
        m_hostPresentationSourceFbp = sourceFbp;
        m_hostPresentationUsedPreferred = usedPreferred;
        m_hasHostPresentationFrame = hasFrame;
    }

    if (hasFrame)
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        recordPresentDebugEventUnlocked(displayFbp, sourceFbp, width, height, usedPreferred);
    }
}

bool GS::copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp,
                                          uint32_t *outSourceFbp,
                                          bool *outUsedPreferred) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }

    outWidth = m_hostPresentationWidth;
    outHeight = m_hostPresentationHeight;
    if (outDisplayFbp)
        *outDisplayFbp = m_hostPresentationDisplayFbp;
    if (outSourceFbp)
        *outSourceFbp = m_hostPresentationSourceFbp;
    if (outUsedPreferred)
        *outUsedPreferred = m_hostPresentationUsedPreferred;

    const size_t packedRowBytes = static_cast<size_t>(outWidth) * 4u;
    outPixels.resize(packedRowBytes * static_cast<size_t>(outHeight));
    if (outWidth != 0u && outHeight != 0u)
    {
        const size_t sourceRowBytes = static_cast<size_t>(kHostFrameWidth) * 4u;
        for (uint32_t y = 0; y < outHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * sourceRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * packedRowBytes;
            if (srcOffset + packedRowBytes > m_hostPresentationFrame.size() ||
                dstOffset + packedRowBytes > outPixels.size())
            {
                outPixels.clear();
                outWidth = 0u;
                outHeight = 0u;
                if (outDisplayFbp)
                    *outDisplayFbp = 0u;
                if (outSourceFbp)
                    *outSourceFbp = 0u;
                if (outUsedPreferred)
                    *outUsedPreferred = false;
                return false;
            }

            std::memcpy(outPixels.data() + dstOffset,
                        m_hostPresentationFrame.data() + srcOffset,
                        packedRowBytes);
        }
    }
    return true;
}

uint64_t g_sfnTGs = 0, g_sfnGsN = 0, g_sfnTSub = 0, g_sfnSubN = 0;
void GS::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    extern const bool g_sfnTiempos; // ps2_runtime.cpp (sfn_tiempos.txt)
    struct SfnT { std::chrono::steady_clock::time_point a = g_sfnTiempos ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}; ~SfnT() { if (g_sfnTiempos) g_sfnTGs += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count(); ++g_sfnGsN; } } sfnT;
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16 || !m_backend)
        return;

    if (tryProcessNativeImageUploadPacket(data, sizeBytes))
        return;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t packetIndex = s_debugGifPacketCount.fetch_add(1, std::memory_order_relaxed);
        if (packetIndex < 48u)
        {
            const uint64_t tagLo = loadLE64(data);
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            RUNTIME_LOG("[gs:gif] idx=" << packetIndex
                                        << " size=" << sizeBytes
                                        << " nloop=" << nloop
                                        << " flg=" << static_cast<uint32_t>(flg)
                                        << " nreg=" << nreg
                                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                                        << std::endl);
        }
    });

    uint32_t offset = 0;
    while (offset + 16 <= sizeBytes)
    {
        uint64_t tagLo = loadLE64(data + offset);
        uint64_t tagHi = loadLE64(data + offset + 8);
        offset += 16;

        m_curQ = 1.0f;

        uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFF);
        uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xF);
        if (nreg == 0)
            nreg = 16;

        recordGifTagDebugEventUnlocked(sizeBytes, nloop, flg, nreg);

        bool pre = ((tagLo >> 46) & 1) != 0;
        if (pre)
        {
            writeRegisterUnlocked(GS_REG_PRIM, (tagLo >> 47) & 0x7FF);
        }

        uint8_t regs[16];
        for (uint32_t i = 0; i < nreg; ++i)
            regs[i] = static_cast<uint8_t>((tagHi >> (i * 4)) & 0xF);

        if (flg == GIF_FMT_PACKED)
        {
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 16 > sizeBytes)
                        return;
                    uint64_t lo = loadLE64(data + offset);
                    uint64_t hi = loadLE64(data + offset + 8);
                    offset += 16;
                    writeRegisterPacked(regs[r], lo, hi);
                }
            }
        }
        else if (flg == GIF_FMT_REGLIST)
        {
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (offset + 8 > sizeBytes)
                        return;
                    writeRegisterUnlocked(regs[r], loadLE64(data + offset));
                    offset += 8;
                }
            }
            if ((nloop * nreg) & 1)
                offset += 8;
        }
        else if (flg == GIF_FMT_IMAGE || flg == GIF_FMT_DISABLED)
        {
            // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            uint32_t imageBytes = nloop * 16;
            if (offset + imageBytes > sizeBytes)
                imageBytes = sizeBytes - offset;
            processImageData(data + offset, imageBytes);
            offset += imageBytes;
        }
    }
}

bool GS::processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16u || !m_backend)
        return false;

    if (!validatePackedGifPacket(data, sizeBytes))
        return false;

    const bool processed = visitPackedGifPacket(data, sizeBytes, [&](const PackedGifPacketTag &tag)
                                                {
        m_curQ = 1.0f;

        recordGifTagDebugEventUnlocked(sizeBytes, tag.nloop, GIF_FMT_PACKED, tag.nreg);

        const bool pre = ((tag.lo >> 46u) & 1u) != 0u;
        if (pre)
            writeRegisterUnlocked(GS_REG_PRIM, (tag.lo >> 47u) & 0x7FFu);

        uint32_t offset = tag.payloadOffset;
        for (uint32_t loop = 0u; loop < tag.nloop; ++loop)
        {
            for (uint32_t r = 0u; r < tag.nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8u);
                offset += 16u;
                writeRegisterPacked(tag.regs[r], lo, hi);
            }
        }

        return true; });

    if (!processed)
        return false;

    ++m_nativePackedGIFPacketCount;
    return true;
}

void GS::uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    uploadImageNativeUnlocked(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
}

void GS::uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0 || !m_backend)
        return;

    writeRegisterUnlocked(GS_REG_BITBLTBUF, bitbltbuf);
    writeRegisterUnlocked(GS_REG_TRXPOS, trxpos);
    writeRegisterUnlocked(GS_REG_TRXREG, trxreg);
    writeRegisterUnlocked(GS_REG_TRXDIR, trxdir);
    processImageData(data, sizeBytes);
    ++m_nativeImageUploadCount;
}

bool GS::tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes)
{
    constexpr uint32_t kSetupRegisters = 4u;
    constexpr uint32_t kPackedAdPayloadBytes = kSetupRegisters * 16u;
    constexpr uint64_t kPackedAdDescriptor = 0x0Eull;

    if (!data || sizeBytes < 16u + kPackedAdPayloadBytes + 16u)
        return false;

    const uint64_t setupTagLo = loadLE64(data);
    const uint64_t setupTagHi = loadLE64(data + 8u);
    const uint32_t setupNloop = static_cast<uint32_t>(setupTagLo & 0x7FFFu);
    const uint8_t setupFlg = static_cast<uint8_t>((setupTagLo >> 58u) & 0x3u);
    uint32_t setupNreg = static_cast<uint32_t>((setupTagLo >> 60u) & 0xFu);
    if (setupNreg == 0u)
        setupNreg = 16u;

    if (setupNloop != kSetupRegisters ||
        setupFlg != GIF_FMT_PACKED ||
        setupNreg != 1u ||
        (setupTagHi & 0xFull) != kPackedAdDescriptor)
    {
        return false;
    }

    uint64_t regs[kSetupRegisters] = {};
    uint32_t offset = 16u;
    constexpr uint8_t expectedRegs[kSetupRegisters] = {
        GS_REG_BITBLTBUF,
        GS_REG_TRXPOS,
        GS_REG_TRXREG,
        GS_REG_TRXDIR,
    };

    for (uint32_t i = 0; i < kSetupRegisters; ++i)
    {
        regs[i] = loadLE64(data + offset);
        const uint64_t reg = loadLE64(data + offset + 8u);
        if ((reg & 0xFFu) != expectedRegs[i])
            return false;
        offset += 16u;
    }

    const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
    const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
    const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
    if (trxdirMode != 0u || rrw == 0u || rrh == 0u)
        return false;

    if (offset + 16u > sizeBytes)
        return false;

    const uint64_t imageTagLo = loadLE64(data + offset);
    const uint8_t imageFlg = static_cast<uint8_t>((imageTagLo >> 58u) & 0x3u);
    const uint32_t imageNloop = static_cast<uint32_t>(imageTagLo & 0x7FFFu);
    if (imageFlg != GIF_FMT_IMAGE || imageNloop == 0u)
        return false;

    offset += 16u;
    const uint64_t imageBytes64 = static_cast<uint64_t>(imageNloop) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);
    if (offset + imageBytes != sizeBytes)
        return false;

    uploadImageNativeUnlocked(regs[0], regs[1], regs[2], regs[3], data + offset, imageBytes);
    return true;
}

void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)
{
    switch (regDesc)
    {
    case 0x00:
        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FF);
        break;
    case 0x01:
        m_curR = static_cast<uint8_t>(lo & 0xFF);
        m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
        m_curB = static_cast<uint8_t>(hi & 0xFF);
        m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
        break;
    case 0x02:
    {
        uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
        uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case 0x03:
        m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
        m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
        break;
    case 0x04:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>((hi >> 4) & 0xFFFFFF);
        uint8_t f = static_cast<uint8_t>((hi >> 36) & 0xFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf] idx=" << debugIndex
                                                    << " x=" << x
                                                    << " y=" << y
                                                    << " z=0x" << std::hex << z
                                                    << std::dec
                                                    << " fog=" << static_cast<uint32_t>(f)
                                                    << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = f;
        vertexKick(!adk);
        break;
    }
    case 0x05:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz] idx=" << debugIndex
                                                   << " x=" << x
                                                   << " y=" << y
                                                   << " z=0x" << std::hex << z
                                                   << std::dec
                                                   << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                   << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                   << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(!adk);
        break;
    }
    case 0x0A:
        m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        break;
    case 0x0C:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf3] idx=" << debugIndex
                                                     << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                     << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                     << " kick=0"
                                                     << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                     << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>((hi >> 4) & 0xFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        vertexKick(false);
        break;
    }
    case 0x0D:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz3] idx=" << debugIndex
                                                    << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                    << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                    << " kick=0"
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>(hi & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(false);
        break;
    }
    case 0x0E:
    {
        uint8_t addr = static_cast<uint8_t>(hi & 0xFF);
        writeRegisterUnlocked(addr, lo);
        break;
    }
    case 0x0F:
        break;
    default:
        writeRegisterUnlocked(regDesc, lo);
        break;
    }
}

void GS::writeRegister(uint8_t regAddr, uint64_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    writeRegisterUnlocked(regAddr, value);
}

void GS::writeRegisterUnlocked(uint8_t regAddr, uint64_t value)
{
    {
        // SFN diagnostico (7-11): durante el listado de primitivas con traza de pixel, escrituras de ZBUF/ALPHA/PRMODE*
        // y PRIM (con su contexto) en listado_regs.txt.
        extern std::atomic<bool> g_sfnPixOn;
        if (g_sfnPixOn.load(std::memory_order_relaxed) &&
            (regAddr == GS_REG_ZBUF_1 || regAddr == GS_REG_ZBUF_2 || regAddr == GS_REG_ALPHA_1 || regAddr == GS_REG_ALPHA_2 ||
             regAddr == GS_REG_PRMODE || regAddr == GS_REG_PRMODECONT || regAddr == GS_REG_PRIM || regAddr == GS_REG_FRAME_1 ||
             regAddr == GS_REG_FRAME_2))
            if (FILE *f = std::fopen("listado_regs.txt", "a"))
            {
                std::fprintf(f, "reg=%02x valor=%016llx ctxtActual=%u prmodecont=%u\n", regAddr, (unsigned long long)value,
                             static_cast<uint32_t>(m_prim.ctxt), m_prmodecont ? 1u : 0u);
                std::fclose(f);
            }
    }
    const bool interestingReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_RGBAQ ||
        regAddr == GS_REG_ST ||
        regAddr == GS_REG_UV ||
        regAddr == GS_REG_XYZ2 ||
        regAddr == GS_REG_XYZ3 ||
        regAddr == GS_REG_XYZF2 ||
        regAddr == GS_REG_XYZF3 ||
        regAddr == GS_REG_TEX0_1 ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX2_1 ||
        regAddr == GS_REG_TEX2_2 ||
        regAddr == GS_REG_TEXCLUT ||
        regAddr == GS_REG_TEXA ||
        regAddr == GS_REG_XYOFFSET_1 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_1 ||
        regAddr == GS_REG_SCISSOR_2 ||
        regAddr == GS_REG_FRAME_1 ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_ALPHA_1 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_1 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_BITBLTBUF ||
        regAddr == GS_REG_TRXPOS ||
        regAddr == GS_REG_TRXREG ||
        regAddr == GS_REG_TRXDIR;

    PS2_IF_AGRESSIVE_LOGS({
        if (interestingReg)
        {
            const uint32_t debugIndex = s_debugGsRegisterCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 128u)
            {
                RUNTIME_LOG("[gs:reg] idx=" << debugIndex
                                            << " reg=0x" << std::hex << static_cast<uint32_t>(regAddr)
                                            << " value=0x" << value
                                            << std::dec
                                            << std::endl);
            }
        }
    });

    const bool isCopyRelevantReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX1_2 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_PABE ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_2;
    PS2_IF_AGRESSIVE_LOGS({
        if (isCopyRelevantReg &&
            s_debugCopyRegCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
        {
            RUNTIME_LOG("[gs:copy-reg] reg=0x"
                        << std::hex << static_cast<uint32_t>(regAddr)
                        << " value=0x" << value
                        << std::dec
                        << " primCtxt=" << static_cast<uint32_t>(m_prim.ctxt)
                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                        << std::endl);
        }
    });

    switch (regAddr)
    {
    case GS_REG_PRIM:
    {
        m_primRegister = decodePrimRegister(value);
        if (m_prmodecont)
        {
            m_prim = m_primRegister;
        }
        else
        {
            // PRIM always selects the primitive topology. With AC=0, all
            // rendering attributes remain sourced from PRMODE.
            m_prim.type = m_primRegister.type;
        }
        m_vtxCount = 0;
        m_vtxIndex = 0;
        break;
    }
    case GS_REG_RGBAQ:
    {
        m_curR = static_cast<uint8_t>(value & 0xFF);
        m_curG = static_cast<uint8_t>((value >> 8) & 0xFF);
        m_curB = static_cast<uint8_t>((value >> 16) & 0xFF);
        m_curA = static_cast<uint8_t>((value >> 24) & 0xFF);
        uint32_t qBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case GS_REG_ST:
    {
        uint32_t sBits = static_cast<uint32_t>(value & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        break;
    }
    case GS_REG_UV:
    {
        m_curU = static_cast<uint16_t>(value & 0x3FFFu);
        m_curV = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        break;
    }
    case GS_REG_XYZF2:
    case GS_REG_XYZF3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFF);
        vtx.fog = static_cast<uint8_t>((value >> 56) & 0xFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vertexKick(regAddr == GS_REG_XYZF2);
        break;
    }
    case GS_REG_XYZ2:
    case GS_REG_XYZ3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(regAddr == GS_REG_XYZ2);
        break;
    }
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    {
        int ci = (regAddr == GS_REG_TEX0_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.tbp0 = static_cast<uint32_t>(value & 0x3FFF);
        t.tbw = static_cast<uint8_t>((value >> 14) & 0x3F);
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.tw = static_cast<uint8_t>((value >> 26) & 0xF);
        t.th = static_cast<uint8_t>((value >> 30) & 0xF);
        t.tcc = static_cast<uint8_t>((value >> 34) & 0x1);
        t.tfx = static_cast<uint8_t>((value >> 35) & 0x3);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_CLAMP_1:
    case GS_REG_CLAMP_2:
    {
        int ci = (regAddr == GS_REG_CLAMP_2) ? 1 : 0;
        m_ctx[ci].clamp = value;
        break;
    }
    case GS_REG_FOG:
        m_curFog = static_cast<uint8_t>((value >> 56) & 0xFF);
        break;
    case GS_REG_TEX1_1:
    case GS_REG_TEX1_2:
    {
        int ci = (regAddr == GS_REG_TEX1_2) ? 1 : 0;
        m_ctx[ci].tex1 = value;
        break;
    }
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    {
        int ci = (regAddr == GS_REG_TEX2_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    {
        int ci = (regAddr == GS_REG_XYOFFSET_2) ? 1 : 0;
        m_ctx[ci].xyoffset.ofx = static_cast<uint16_t>(value & 0xFFFF);
        m_ctx[ci].xyoffset.ofy = static_cast<uint16_t>((value >> 32) & 0xFFFF);
        break;
    }
    case GS_REG_PRMODECONT:
    {
        m_prmodecont = (value & 1) != 0;
        const GSPrimType type = m_primRegister.type;
        m_prim = m_prmodecont ? m_primRegister : m_prmodeRegister;
        m_prim.type = type;
        break;
    }
    case GS_REG_PRMODE:
    {
        m_prmodeRegister = decodePrimRegister(value);
        if (!m_prmodecont)
        {
            const GSPrimType type = m_primRegister.type;
            m_prim = m_prmodeRegister;
            m_prim.type = type;
        }
        break;
    }
    case GS_REG_TEXCLUT:
        m_texclut.cbw = static_cast<uint8_t>(value & 0x3Fu);
        m_texclut.cou = static_cast<uint8_t>((value >> 6) & 0x3Fu);
        m_texclut.cov = static_cast<uint16_t>((value >> 12) & 0x3FFu);
        break;
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    {
        int ci = (regAddr == GS_REG_SCISSOR_2) ? 1 : 0;
        m_ctx[ci].scissor.x0 = static_cast<uint16_t>(value & 0x7FF);
        m_ctx[ci].scissor.x1 = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_ctx[ci].scissor.y0 = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_ctx[ci].scissor.y1 = static_cast<uint16_t>((value >> 48) & 0x7FF);
        break;
    }
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    {
        int ci = (regAddr == GS_REG_ALPHA_2) ? 1 : 0;
        m_ctx[ci].alpha = value;
        break;
    }
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    {
        int ci = (regAddr == GS_REG_TEST_2) ? 1 : 0;
        m_ctx[ci].test = value;
        break;
    }
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    {
        int ci = (regAddr == GS_REG_FRAME_2) ? 1 : 0;
        m_ctx[ci].frame.fbp = static_cast<uint32_t>(value & 0x1FF);
        m_ctx[ci].frame.fbw = static_cast<uint32_t>((value >> 16) & 0x3F);
        m_ctx[ci].frame.psm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_ctx[ci].frame.fbmsk = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        break;
    }
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    {
        int ci = (regAddr == GS_REG_ZBUF_2) ? 1 : 0;
        m_ctx[ci].zbuf.zbp = value & 0x1FF;
        m_ctx[ci].zbuf.psm = ((value >> 24) & 0xF) | 0x30;
        m_ctx[ci].zbuf.zmask = (value >> 32) & 1;
        break;
    }
    case GS_REG_FBA_1:
    case GS_REG_FBA_2:
    {
        int ci = (regAddr == GS_REG_FBA_2) ? 1 : 0;
        m_ctx[ci].fba = value;
        break;
    }
    case GS_REG_BITBLTBUF:
    {
        m_bitbltbuf.sbp = static_cast<uint32_t>(value & 0x3FFF);
        m_bitbltbuf.sbw = static_cast<uint8_t>((value >> 16) & 0x3F);
        m_bitbltbuf.spsm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_bitbltbuf.dbp = static_cast<uint32_t>((value >> 32) & 0x3FFF);
        m_bitbltbuf.dbw = static_cast<uint8_t>((value >> 48) & 0x3F);
        m_bitbltbuf.dpsm = static_cast<uint8_t>((value >> 56) & 0x3F);
        break;
    }
    case GS_REG_TRXPOS:
    {
        m_trxpos.ssax = static_cast<uint16_t>(value & 0x7FF);
        m_trxpos.ssay = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_trxpos.dsax = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_trxpos.dsay = static_cast<uint16_t>((value >> 48) & 0x7FF);
        m_trxpos.dir = static_cast<uint8_t>((value >> 59) & 0x3);
        break;
    }
    case GS_REG_TRXREG:
    {
        m_trxreg.rrw = static_cast<uint16_t>(value & 0xFFF);
        m_trxreg.rrh = static_cast<uint16_t>((value >> 32) & 0xFFF);
        break;
    }
    case GS_REG_TRXDIR:
    {
        m_trxdir = static_cast<uint32_t>(value & 0x3);

        if (m_backend)
        {
            GSTransferCommand command{};
            command.bitbltbuf = m_bitbltbuf;
            command.trxpos = m_trxpos;
            command.trxreg = m_trxreg;
            command.direction = m_trxdir;
            m_backend->BeginTransfer(command);
        }
        recordTransferDebugEventUnlocked();
        break;
    }
    case GS_REG_HWREG:
    {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        processImageData(buf, 8);
        break;
    }
    case GS_REG_PABE:
        m_pabe = (value & 1u) != 0u;
        break;
    case GS_REG_FOGCOL:
        m_fogR = static_cast<uint8_t>(value & 0xFFu);
        m_fogG = static_cast<uint8_t>((value >> 8) & 0xFFu);
        m_fogB = static_cast<uint8_t>((value >> 16) & 0xFFu);
        break;
    case GS_REG_TEXFLUSH:
        if (m_backend)
            m_backend->TextureFlush();
        break;
    case GS_REG_SCANMSK:
        m_scanmsk = value;
        break;
    case GS_REG_DIMX:
        m_dimx = value;
        break;
    case GS_REG_DTHE:
        m_dthe = value;
        break;
    case GS_REG_COLCLAMP:
        m_colclamp = value;
        break;
    case GS_REG_MIPTBP1_1:
    case GS_REG_MIPTBP1_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP1_2) ? 1 : 0;
        m_ctx[ci].miptbp1 = value;
        break;
    }
    case GS_REG_MIPTBP2_1:
    case GS_REG_MIPTBP2_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP2_2) ? 1 : 0;
        m_ctx[ci].miptbp2 = value;
        break;
    }
    case GS_REG_TEXA:
    {
        m_texa.ta0 = static_cast<uint8_t>(value & 0xFFu);
        m_texa.aem = ((value >> 15) & 0x1u) != 0u;
        m_texa.ta1 = static_cast<uint8_t>((value >> 32) & 0xFFu);
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t texaIndex = s_debugTexaWriteCount.fetch_add(1u, std::memory_order_relaxed);
            if (texaIndex < 24u)
            {
                RUNTIME_LOG("[gs:texa] idx=" << texaIndex
                                             << " value=0x" << std::hex << value
                                             << " ta0=0x" << ((value >> 0) & 0xFFu)
                                             << " aem=" << ((value >> 15) & 0x1u)
                                             << " ta1=0x" << ((value >> 32) & 0xFFu)
                                             << std::dec
                                             << std::endl);
            }
        });
        break;
    }
    case GS_REG_SIGNAL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t lo = static_cast<uint32_t>(m_privRegs->siglblid & 0xFFFFFFFF);
            lo = (lo & ~mask) | (id & mask);
            m_privRegs->siglblid = (m_privRegs->siglblid & 0xFFFFFFFF00000000ULL) | lo;
            m_privRegs->csr.fetch_or(0x1);
        }
        break;
    }
    case GS_REG_FINISH:
    {
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Finish);
        }
        if (m_privRegs)
            m_privRegs->csr.fetch_or(0x2);
        break;
    }
    case GS_REG_LABEL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t hi = static_cast<uint32_t>(m_privRegs->siglblid >> 32);
            hi = (hi & ~mask) | (id & mask);
            m_privRegs->siglblid = (static_cast<uint64_t>(hi) << 32) | (m_privRegs->siglblid & 0xFFFFFFFF);
        }
        break;
    }
    case 0x59:
        if (m_privRegs)
            m_privRegs->dispfb1 = value;
        break;
    case 0x5a:
        if (m_privRegs)
            m_privRegs->display1 = value;
        break;
    case 0x5b:
        if (m_privRegs)
            m_privRegs->dispfb2 = value;
        break;
    case 0x5c:
        if (m_privRegs)
            m_privRegs->display2 = value;
        break;
    case 0x5f:
        if (m_privRegs)
            m_privRegs->bgcolor = value;
        break;
    default:
        break;
    }

    recordRegisterDebugEventUnlocked(regAddr, value);
}

void GS::vertexKick(bool drawing)
{
    ++m_vtxCount;
    ++m_vtxIndex;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t debugIndex = s_debugGsVertexKickCount.fetch_add(1, std::memory_order_relaxed);
        if (debugIndex < 96u)
        {
            RUNTIME_LOG("[gs:kick] idx=" << debugIndex
                                         << " drawing=" << static_cast<uint32_t>(drawing ? 1u : 0u)
                                         << " prim=" << static_cast<uint32_t>(m_prim.type)
                                         << " vtxCount=" << m_vtxCount
                                         << std::endl);
        }
    });

    int needed = 0;
    switch (m_prim.type)
    {
    case GS_PRIM_POINT:
        needed = 1;
        break;
    case GS_PRIM_LINE:
        needed = 2;
        break;
    case GS_PRIM_LINESTRIP:
        needed = 2;
        break;
    case GS_PRIM_TRIANGLE:
        needed = 3;
        break;
    case GS_PRIM_TRISTRIP:
        needed = 3;
        break;
    case GS_PRIM_TRIFAN:
        needed = 3;
        break;
    case GS_PRIM_SPRITE:
        needed = 2;
        break;
    default:
        return;
    }

    if (m_vtxCount < needed)
        return;

    if (drawing && m_backend)
    {
        GSPrimitiveBatch batch = buildDrawBatch(needed);
        if (g_sfnPantallaAncha && g_sfnInterfazCorregida)
            sfnCorregirInterfaz(batch);
        updatePreferredDisplaySourceForDraw(batch);
        extern const bool g_sfnTiempos;
        if (g_sfnTiempos)
        {
            const auto sfnS0 = std::chrono::steady_clock::now();
            m_backend->Submit(batch);
            g_sfnTSub += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sfnS0).count();
        }
        else
            m_backend->Submit(batch);
        ++g_sfnSubN;
        recordDrawDebugEventUnlocked(needed);
    }

    switch (m_prim.type)
    {
    case GS_PRIM_LINE:
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_SPRITE:
    case GS_PRIM_POINT:
        m_vtxCount = 0;
        break;
    case GS_PRIM_LINESTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxCount = 1;
        break;
    case GS_PRIM_TRISTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    case GS_PRIM_TRIFAN:
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    default:
        m_vtxCount = 0;
        break;
    }
}

void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_backend)
        m_backend->UploadImage(data, sizeBytes);
}


bool GS::clearFramebufferContext(uint32_t contextIndex, uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(m_ctx[(contextIndex != 0u) ? 1 : 0], rgba);
}

bool GS::clearActiveFramebuffer(uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
}

uint32_t GS::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

void GS::setRasterBackend(std::unique_ptr<GSRasterBackend> backend)
{
    if (!backend)
        backend = std::make_unique<GSCpuBackend>();

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);

        // The external 4 MiB GS allocation is the backend hand-off format.
        // This keeps hot backend replacement deterministic even when a future
        // GPU backend keeps a private/mirrored local-memory representation.
        if (m_localMemoryStorage && m_localMemorySize != 0u)
        {
            std::vector<uint8_t> localMemory;
            m_backend->SnapshotVram(localMemory);
            const size_t bytes = std::min<size_t>(localMemory.size(), m_localMemorySize);
            if (bytes != 0u)
                std::memcpy(m_localMemoryStorage, localMemory.data(), bytes);
        }
    }

    m_backend = std::move(backend);
    m_backend->Initialize(m_localMemoryStorage, m_localMemorySize);
}

uint32_t GS::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ReadVram(psm, base, bw, x, y) : 0u;
}

void GS::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (m_backend)
        m_backend->WriteVram(psm, base, bw, x, y, value);
}

GSPrimitiveBatch GS::buildDrawBatch(int vertexCount) const
{
    GSPrimitiveBatch batch{};
    batch.vertexCount = static_cast<uint8_t>(std::min(vertexCount, 3));
    for (int i = 0; i < batch.vertexCount; ++i)
        batch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
    batch.state.context = m_ctx[m_prim.ctxt ? 1 : 0];
    batch.state.prim = m_prim;
    batch.state.texa = m_texa;
    batch.state.texclut = m_texclut;
    batch.state.pabe = m_pabe;
    batch.state.scanmsk = m_scanmsk;
    batch.state.dimx = m_dimx;
    batch.state.dthe = m_dthe;
    batch.state.colclamp = m_colclamp;
    batch.state.fogR = m_fogR;
    batch.state.fogG = m_fogG;
    batch.state.fogB = m_fogB;
    batch.state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.tw, 10u));
    batch.state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.th, 10u));
    const uint64_t tex1 = batch.state.context.tex1;
    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
    batch.state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
    return batch;
}

void GS::updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;
    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
        m_hasPreferredDisplaySource = false;
    if (state.prim.type != GS_PRIM_SPRITE || batch.vertexCount < 2u)
        return;

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    int x0 = static_cast<int>(v0.x) - (ctx.xyoffset.ofx >> 4);
    int y0 = static_cast<int>(v0.y) - (ctx.xyoffset.ofy >> 4);
    int x1 = static_cast<int>(v1.x) - (ctx.xyoffset.ofx >> 4);
    int y1 = static_cast<int>(v1.y) - (ctx.xyoffset.ofy >> 4);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const int xEnd = x0 + std::max(1, x1 - x0) - 1;
    const int yEnd = y0 + std::max(1, y1 - y0) - 1;
    const uint8_t alphaMode = static_cast<uint8_t>(ctx.alpha & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
    const bool displayCopy = state.prim.tme && state.prim.abe && state.prim.fst && state.prim.ctxt &&
                             ctx.frame.fbp != ctx.tex0.tbp0 && alphaMode == 0x64u &&
                             (alphaFix == 0x60u || alphaFix == 0x80u) &&
                             x0 <= 0 && y0 <= 0 && xEnd >= 639 && yEnd >= 447;
    if (displayCopy)
    {
        sfnApuntarCopiaPantalla(ctx.tex0.tbp0 / 32u, ctx.frame.fbp);
        m_preferredDisplaySourceFrame = {ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u};
        m_preferredDisplayDestFbp = ctx.frame.fbp;
        m_hasPreferredDisplaySource = true;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// SFN 11-11: reproduce en nuestro GS un volcado GS de un fotograma guardado por PCSX2 (fichero .gs sin comprimir).
// Codigo propio. El formato se ha deducido mirando los bytes de los volcados (ver notas_gs.md, apartado 6):
//   +0 FFFFFFFF, +4 tamano de la cabecera (cuenta desde +8), +8 version, +0xC tamano del estado, ... ; tras la
//   cabecera: estado (u32 version, 15 registros generales u64, 2 x 12 registros de contexto, RGBAQ/ST/UV/XYZ...,
//   y la VRAM de 4 MB en estado+0x1A9, comprobado con la interfaz); despues 8 KB de registros privilegiados; despues paquetes:
//   0 = transferencia (u8 path, u32 tamano, datos GIF), 1 = VSync (u8), 2 = lectura FIFO (u32), 3 = registros (8 KB).
// Se activa con sfn_volcado_gs.txt: linea 1 = ruta del .gs, linea 2 = prefijo de salida. Escribe un BMP del
// buffer que se muestra al principio y en cada VSync, y termina el proceso.
static void sfnVolcadoBmp(GS &gs, const std::string &ruta, uint64_t dispfb, uint64_t display)
{
    const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
    const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
    const uint32_t psm = static_cast<uint32_t>((dispfb >> 15) & 0x1Fu);
    const uint32_t dbx = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
    const uint32_t dby = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
    const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0xFu);
    const uint32_t magv = static_cast<uint32_t>((display >> 27) & 0x3u);
    const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0xFFFu);
    const uint32_t dh = static_cast<uint32_t>((display >> 44) & 0x7FFu);
    uint32_t w = (dw + 1u) / (magh + 1u), h = (dh + 1u) / (magv + 1u);
    if (w == 0u || w > 1024u) w = fbw * 64u;
    if (h == 0u || h > 1024u) h = 448u;
    std::fprintf(stderr, "[sfn:volcado] %s fbp=%u fbw=%u psm=%u dbx=%u dby=%u %ux%u\n", ruta.c_str(), fbp, fbw, psm, dbx, dby, w, h);
    FILE *f = std::fopen(ruta.c_str(), "wb");
    if (!f)
        return;
    const uint32_t fila = (w * 3u + 3u) & ~3u;
    const uint32_t tam = 54u + fila * h;
    uint8_t cab[54] = {'B', 'M'};
    auto p32 = [&](int o, uint32_t v) { std::memcpy(cab + o, &v, 4); };
    p32(2, tam); p32(10, 54); p32(14, 40); p32(18, w); p32(22, h);
    cab[26] = 1; cab[28] = 24; p32(34, fila * h);
    std::fwrite(cab, 1, 54, f);
    std::vector<uint8_t> lin(fila, 0);
    for (int y = static_cast<int>(h) - 1; y >= 0; --y)
    {
        for (uint32_t x = 0; x < w; ++x)
        {
            const uint32_t c = gs.ReadVram(psm, fbp * 32u, fbw, dbx + x, dby + static_cast<uint32_t>(y));
            uint32_t r, g, b;
            if (psm == 0x02u || psm == 0x0Au) // 16 bits
            { r = (c & 31u) << 3; g = ((c >> 5) & 31u) << 3; b = ((c >> 10) & 31u) << 3; }
            else
            { r = c & 0xFFu; g = (c >> 8) & 0xFFu; b = (c >> 16) & 0xFFu; }
            lin[x * 3u] = static_cast<uint8_t>(b); lin[x * 3u + 1u] = static_cast<uint8_t>(g); lin[x * 3u + 2u] = static_cast<uint8_t>(r);
        }
        std::fwrite(lin.data(), 1, fila, f);
    }
    std::fclose(f);
}

bool sfnReproducirVolcadoGS(GS &gs, uint8_t *vram, uint32_t vramSize)
{
    FILE *cfg = std::fopen("sfn_volcado_gs.txt", "r");
    if (!cfg)
        return false;
    char l1[1024] = {}, l2[1024] = {}, l3[64] = {};
    if (!std::fgets(l1, sizeof(l1), cfg)) l1[0] = 0;
    if (!std::fgets(l2, sizeof(l2), cfg)) std::strcpy(l2, "volcado");
    if (!std::fgets(l3, sizeof(l3), cfg)) l3[0] = 0;
    std::fclose(cfg);
    auto limpia = [](char *s) { size_t n = std::strlen(s); while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = 0; };
    limpia(l1); limpia(l2); limpia(l3);
    const size_t despVram = l3[0] ? std::strtoul(l3, nullptr, 0) : 0x1A9u; // linea 3 opcional: desplazamiento de la VRAM en el estado
    const std::string pref = l2;
    FILE *f = std::fopen(l1, "rb");
    if (!f) { std::fprintf(stderr, "[sfn:volcado] no se abre %s\n", l1); std::fflush(stderr); std::_Exit(2); }
    std::vector<uint8_t> d;
    std::fseek(f, 0, SEEK_END); d.resize(static_cast<size_t>(std::ftell(f))); std::fseek(f, 0, SEEK_SET);
    std::fread(d.data(), 1, d.size(), f); std::fclose(f);
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, d.data() + o, 4); return v; };
    auto u64 = [&](size_t o) { uint64_t v; std::memcpy(&v, d.data() + o, 8); return v; };
    if (d.size() < 64 || u32(0) != 0xFFFFFFFFu) { std::fprintf(stderr, "[sfn:volcado] formato desconocido\n"); std::fflush(stderr); std::_Exit(3); }
    const size_t H = 8u + u32(4), est = u32(12);
    if (u32(H) != 9u || est < 0x1A9u + 0x400000u || vramSize < 0x400000u) { std::fprintf(stderr, "[sfn:volcado] version de estado %u no prevista\n", u32(H)); std::fflush(stderr); std::_Exit(3); }
    std::memcpy(vram, d.data() + H + despVram, 0x400000u);
    size_t priv = H + est;
    uint64_t pmode = u64(priv), dispfb1 = u64(priv + 0x70), display1 = u64(priv + 0x80), dispfb2 = u64(priv + 0x90), display2 = u64(priv + 0xA0);
    // registros de dibujo del estado (orden observado; los de transferencia no se escriben)
    const size_t r = H + 4u;
    static const uint8_t generales[] = {GS_REG_PRIM, 0xFF, GS_REG_TEXCLUT, GS_REG_SCANMSK, GS_REG_TEXA, GS_REG_FOGCOL, GS_REG_DIMX,
                                        GS_REG_DTHE, GS_REG_COLCLAMP, GS_REG_PABE};
    static const uint8_t ctx[] = {GS_REG_XYOFFSET_1, GS_REG_TEX0_1, GS_REG_TEX1_1, GS_REG_CLAMP_1, GS_REG_MIPTBP1_1, GS_REG_MIPTBP2_1,
                                  GS_REG_SCISSOR_1, GS_REG_ALPHA_1, GS_REG_TEST_1, GS_REG_FBA_1, GS_REG_FRAME_1, GS_REG_ZBUF_1};
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 12; ++i)
            gs.writeRegister(static_cast<uint8_t>(ctx[i] + c), u64(r + 8u * (15u + 12u * c + i)));
    for (int i = 2; i < 10; ++i)
        gs.writeRegister(generales[i], u64(r + 8u * i));
    gs.writeRegister(GS_REG_RGBAQ, u64(r + 8u * 39u));
    gs.writeRegister(GS_REG_ST, u64(r + 8u * 40u));
    gs.writeRegister(GS_REG_UV, u64(r + 8u * 41u));
    gs.writeRegister(GS_REG_PRIM, u64(r));
    auto mostrar = [&](const char *suf)
    {
        gs.writeRegister(GS_REG_FINISH, 0);
        const bool usa2 = (pmode & 2u) != 0u;
        sfnVolcadoBmp(gs, pref + suf + ".bmp", usa2 ? dispfb2 : dispfb1, usa2 ? display2 : display1);
    };
    mostrar("_ini");
    size_t o = priv + 0x2000u;
    uint32_t nv = 0, ntr = 0;
    while (o < d.size())
    {
        const uint8_t t = d[o];
        if (t == 0u)
        {
            const uint32_t sz = u32(o + 2u);
            if (o + 6u + sz > d.size()) break;
            gs.processGIFPacket(d.data() + o + 6u, sz);
            o += 6u + sz; ++ntr;
        }
        else if (t == 1u)
        {
            char suf[16]; std::snprintf(suf, sizeof(suf), "_v%u", ++nv);
            mostrar(suf);
            o += 2u;
        }
        else if (t == 2u) o += 5u;
        else if (t == 3u)
        {
            pmode = u64(o + 1u); dispfb1 = u64(o + 1u + 0x70); display1 = u64(o + 1u + 0x80);
            dispfb2 = u64(o + 1u + 0x90); display2 = u64(o + 1u + 0xA0);
            o += 1u + 0x2000u;
        }
        else { std::fprintf(stderr, "[sfn:volcado] paquete desconocido %u en %zu\n", t, o); break; }
    }
    std::fprintf(stderr, "[sfn:volcado] fin: %u transferencias, %u vsync\n", ntr, nv);
    std::fflush(stderr);
    std::_Exit(0);
}
