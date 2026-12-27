// SFN: opciones de PC del port: fichero options.ini, lanzador antes de arrancar el juego, menu durante la partida
// (F1) y presentacion de la imagen (proporcion, filtros). Ver include/sfn_options.h.

#include "sfn_options.h"
#include "sfn_controller.h"
#include "sfn_voices.h"   // SFN (19-12): doblaje japones
#include "sfn_gamedata.h" // SFN (17-11): version para publicar (ISO del jugador, modo release)
#include "sfn_update.h"   // SFN (27-12): actualizador

#include "raylib.h"
#include "rlgl.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

volatile int g_sfnPantallaAncha = 0;
volatile int g_sfnInterfazCorregida = 1;
std::atomic<uint32_t> g_sfnFotogramasJuego{0};
std::atomic<int64_t> g_sfnImagenT{0};
std::atomic<int64_t> g_sfnMenu2DT{0};
// SFN (2-12): valor que FUN_0029dce0 escribe en la camara (+0xAC) en 21:9 (en 4:3 1,6; en 16:9 el parche de PCSX2 pone
// 2,5). sfn_recorte219.txt con un numero (p. ej. 6) lo cambia, para comprobar si recorta algo en los laterales.
volatile uint32_t g_sfnRecorte219 = []
{
    float v = 10.0f / 3.0f;
    if (FILE *f = std::fopen("sfn_recorte219.txt", "r"))
    {
        if (std::fscanf(f, "%f", &v) != 1)
            v = 10.0f / 3.0f;
        std::fclose(f);
    }
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    return u;
}();
bool sfnMenu2DReciente()
{
    // sfn_menu219_off.txt: los menus se estiran a 21:9 como el resto (pruebas).
    static const bool s_off = [] { FILE *f = std::fopen("sfn_menu219_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    if (s_off || g_sfnPantallaAncha != 2)
        return false;
    const int64_t t = g_sfnMenu2DT.load(std::memory_order_relaxed);
    const int64_t ahora = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return t != 0 && ahora - t < 150000000; // 150 ms
}
std::atomic<bool> g_sfnMenuAbierto{false};
std::atomic<bool> g_sfnSalirPedido{false};

namespace
{
    SfnOpciones g_op;
    bool g_dibujoAlArrancar = true; // valor de "dibujo" con el que se arranco (cambiarlo exige reiniciar)

    // ------------------------------------------------------------------------------------------ fichero
    // SFN (23-11): claves y valores en ingles en options.ini. Se siguen leyendo los de antes (opciones.ini en espanol,
    // y los ficheros de prueba sfn_opciones_prueba.txt), que van en "claveVieja" y "valoresViejos".
    struct Campo
    {
        const char *clave;
        const char *claveVieja;
        int SfnOpciones::*miembro;
        std::vector<const char *> valores;      // vacio: numero
        std::vector<const char *> valoresViejos; // mismo orden que valores (vacio: los mismos)
    };

    const std::vector<Campo> &campos()
    {
        static const std::vector<Campo> c = {
            {"display", "pantalla", &SfnOpciones::pantalla, {"window", "fullscreen"}, {"ventana", "completa"}},
            {"resolution", "resolucion", &SfnOpciones::resolucion, {"x1", "x2", "x3", "x4"}, {}},
            {"aspect", "proporcion", &SfnOpciones::proporcion, {"4:3", "16:9", "21:9", "16:9-stretched", "window", "pixels"}, {"4:3", "16:9", "21:9", "16:9-estirada", "ventana", "pixeles"}},
            {"filter", "filtro", &SfnOpciones::filtro, {"sharp", "smooth", "fxaa", "crt", "enhanced"}, {"nitido", "suave", "fxaa", "crt", "realce"}},
            {"frame_rate", "fotogramas", &SfnOpciones::fotogramas, {"30", "60", "60r"}, {}}, // "60r" solo se lee (ficheros antiguos): pasa a "60"
            {"show_fps", "mostrar_fps", &SfnOpciones::mostrarFps, {"no", "yes"}, {"no", "si"}},
            {"skip_videos", "saltar_videos", &SfnOpciones::saltarVideos, {"no", "yes"}, {"no", "si"}},
            {"volume", "volumen", &SfnOpciones::volumen, {}, {}},
            {"launcher", "lanzador", &SfnOpciones::lanzador, {"no", "yes"}, {"no", "si"}},
            {"outline", "contorno", &SfnOpciones::contorno, {"original", "soft", "removed"}, {"original", "suave", "quitado"}},
            {"glow", "brillo", &SfnOpciones::brillo, {"original", "full"}, {"original", "completo"}},
            {"contact_shading", "sombreado", &SfnOpciones::sombreado, {"off", "soft", "normal"}, {"apagado", "suave", "normal"}},
            {"textures", "texturas", &SfnOpciones::texturas, {"original", "enhanced"}, {"originales", "mejoradas"}},
            {"language", "idioma", &SfnOpciones::idioma, {"en", "es"}, {}},
            {"hd_videos", "videos_hd", &SfnOpciones::videosHd, {"no", "yes"}, {"no", "si"}},
            {"subtitles", "subtitulos", &SfnOpciones::subtitulos, {"no", "yes"}, {"no", "si"}},
            {"voices", "doblaje", &SfnOpciones::doblaje, {"en", "ja"}, {}},
        };
        return c;
    }

    void normalizar(SfnOpciones &o)
    {
        // Sin opcion en el menu: siempre dibujo en GPU (con CPU no llega a 30 fps; sfn_gs_cpu.txt sigue sirviendo para
        // pruebas), interfaz corregida en 16:9, sin vsync (con el dibujo en GPU frena el juego) y tamano inicial x2.
        o.dibujo = 0;
        o.interfaz = 0;
        o.vsync = 0;
        o.escala = 2;
        o.pantalla = std::clamp(o.pantalla, 0, 1);
        o.proporcion = std::clamp(o.proporcion, 0, 5); // 2-12: 21:9 es el 2 (options.ini guarda el texto, no el numero)
        o.filtro = std::clamp(o.filtro, 0, 4);
        // SFN (28-11): x4 quitado a peticion del usuario (se ve mal; vuelve en una version futura). Un options.ini con
        // x4 pasa a x3. El GS sigue admitiendo x4: para volver a ponerlo, subir este limite a 3 y anadir la fila del menu.
        o.resolucion = std::clamp(o.resolucion, 0, 2);
        o.fotogramas = std::clamp(o.fotogramas, 0, 1); // SFN 23-11: "60 dibujados" (2) quitado a peticion del usuario (al andar bajaba a 30); 60r -> 60
        o.mostrarFps = std::clamp(o.mostrarFps, 0, 1);
        o.saltarVideos = std::clamp(o.saltarVideos, 0, 1);
        o.volumen = std::clamp(o.volumen, 0, 100);
        o.lanzador = std::clamp(o.lanzador, 0, 1);
        o.contorno = std::clamp(o.contorno, 0, 2);
        o.brillo = std::clamp(o.brillo, 0, 1);
        o.sombreado = std::clamp(o.sombreado, 0, 2);
        o.texturas = std::clamp(o.texturas, 0, 1);
        o.videosHd = std::clamp(o.videosHd, 0, 1);
        o.subtitulos = std::clamp(o.subtitulos, 0, 1);
        o.doblaje = std::clamp(o.doblaje, 0, 1);
    }

    bool existe(const char *f)
    {
        FILE *h = std::fopen(f, "r");
        if (h)
            std::fclose(h);
        return h != nullptr;
    }

    // Ejecutable del juego de cada idioma: game\ y game_es\ (juego\ y juego_es\ en el arbol de desarrollo).
    const char *elfDe(int idioma)
    {
        static std::string r[2];
        r[idioma] = std::string(sfnCarpetaJuego(idioma)) + "\\SLUS_212.06";
        return r[idioma].c_str();
    }

    // Idioma sin elegir todavia (options.ini anterior al 14-11): espanol si la traduccion esta generada.
    void normalizarIdioma(SfnOpciones &o)
    {
        if (o.idioma < 0)
            o.idioma = existe(elfDe(1)) ? 1 : 0;
        o.idioma = std::clamp(o.idioma, 0, 1);
    }
}

SfnOpciones &sfnOpciones() { return g_op; }

static void sfnOpcionesLeer(const char *nombre);
static bool g_opcionesPrueba = false; // con sfn_opciones_prueba.txt no se guarda nada en options.ini

const char *sfnElfIdioma()
{
    if (g_op.idioma == 1 && existe(elfDe(1)))
        return elfDe(1);
    if (g_op.idioma == 1)
        std::fprintf(stderr, "[sfn:opciones] idioma=es pero falta %s: se arranca en ingles\n", elfDe(1));
    return elfDe(0);
}

void sfnOpcionesCargar()
{
    sfnOpcionesLeer("options.ini");
    normalizarIdioma(g_op);
    sfnMandoCargar(); // asignacion del mando y del teclado (controller.ini)
    // SFN (9-11): sfn_opciones_prueba.txt (mismo formato) se aplica encima solo para pruebas; nunca se guarda en options.ini.
    if (existe("sfn_opciones_prueba.txt"))
    {
        sfnOpcionesLeer("sfn_opciones_prueba.txt");
        normalizarIdioma(g_op);
        g_opcionesPrueba = true;
        std::fprintf(stderr, "[sfn:opciones] aplicado sfn_opciones_prueba.txt (prueba)\n");
    }
}

static void sfnOpcionesLeer(const char *nombre)
{
    const bool principal = std::strcmp(nombre, "options.ini") == 0;
    FILE *f = std::fopen(nombre, "r");
    if (!f && !principal)
        return;
    if (!f && sfnModoRelease())
    {
        // SFN (17-11): primera vez en la version publicada: x2, 16:9 panoramica, realce, 60 interpolados, sin contorno,
        // brillo a resolucion completa y el idioma de Windows. (22-11 fueron 60 dibujados; 23-11 vuelven los interpolados.)
        g_op.resolucion = 1;
        g_op.proporcion = 1;
        g_op.filtro = 4;
        g_op.fotogramas = 1;
        g_op.contorno = 2;
        g_op.brillo = 1;
        g_op.idioma = sfnIdiomaSistema();
        // SFN (23-11): resolucion, fotogramas y filtro segun la tarjeta grafica (medido a x3 + 60 en notas_gs.md §24:
        // x2 cuesta la mitad que x3; 60 interpolados ~8 puntos de GPU; realce ~1,5). El brillo completo se deja: es mas
        // barato que el original. sfn_perfil_auto_off.txt: siempre x2 + 60 + realce, como antes.
        if (!existe("sfn_perfil_auto_off.txt"))
        {
            const SfnTarjeta t = sfnTarjetaGrafica();
            if (t.encontrada)
            {
                static const int kRes[4] = {0, 1, 1, 2}, kFps[4] = {0, 1, 1, 1}, kFiltro[4] = {1, 0, 4, 4};
                const int n = std::clamp(t.nivel, 0, 3);
                g_op.resolucion = kRes[n];
                g_op.fotogramas = kFps[n];
                g_op.filtro = kFiltro[n];
                std::fprintf(stderr, "[sfn:opciones] tarjeta grafica: %s (%04x, %llu MB%s) -> nivel %d: x%d, %s fps, filtro %d\n",
                             t.nombre.c_str(), t.fabricante, t.memoriaMB, t.integrada ? ", integrada" : "", n,
                             kRes[n] + 1, kFps[n] ? "60" : "30", kFiltro[n]);
            }
            else
                std::fprintf(stderr, "[sfn:opciones] tarjeta grafica sin identificar: opciones por defecto\n");
        }
        normalizar(g_op);
        sfnOpcionesGuardar();
        return;
    }
    if (!f)
    {
        // Primera vez: se aprovechan las opciones de imagen antiguas (sfn_video.txt: "escala filtro aspecto").
        if (FILE *v = std::fopen("sfn_video.txt", "r"))
        {
            int a = 2, b = 1, c = 0;
            if (std::fscanf(v, "%d %d %d", &a, &b, &c) == 3)
            {
                g_op.escala = a;
                g_op.filtro = b;
                g_op.proporcion = c == 1 ? 4 : (c == 2 ? 5 : 0);
            }
            std::fclose(v);
        }
        g_op.saltarVideos = existe("saltar_videos.txt") ? 1 : 0;
        normalizar(g_op);
        normalizarIdioma(g_op);
        sfnOpcionesGuardar();
        return;
    }
    char linea[256];
    while (std::fgets(linea, sizeof linea, f))
    {
        char *p = linea;
        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p == ';' || *p == '#' || *p == '\0' || *p == '\n')
            continue;
        char *igual = std::strchr(p, '=');
        if (!igual)
            continue;
        *igual = '\0';
        std::string clave(p), valor(igual + 1);
        auto recortar = [](std::string &s)
        {
            const size_t c = s.find_first_of(";\r\n");
            if (c != std::string::npos)
                s.resize(c);
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
                s.pop_back();
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
                s.erase(s.begin());
        };
        recortar(clave);
        if (clave == "iso") // SFN (17-11): ruta de la ISO del jugador (texto; puede llevar ';')
        {
            std::string v(igual + 1);
            while (!v.empty() && (v.back() == '\n' || v.back() == '\r'))
                v.pop_back();
            sfnRutaIso() = v;
            continue;
        }
        recortar(valor);
        for (const Campo &c : campos())
        {
            if (clave != c.clave && clave != c.claveVieja)
                continue;
            if (c.valores.empty())
                g_op.*(c.miembro) = std::atoi(valor.c_str());
            else
                for (size_t i = 0; i < c.valores.size(); ++i)
                    if (valor == c.valores[i] || (i < c.valoresViejos.size() && valor == c.valoresViejos[i]))
                        g_op.*(c.miembro) = static_cast<int>(i);
        }
    }
    std::fclose(f);
    normalizar(g_op);
}

void sfnOpcionesGuardar()
{
    if (g_opcionesPrueba)
        return;
    FILE *f = std::fopen("options.ini", "w");
    if (!f)
        return;
    std::fprintf(f, "; Shining Force Neo (PC) options. Change them in the launcher or with F1 while playing.\n");
    std::fprintf(f, "; language (en / es) and launcher (yes / no) can only be changed in the launcher.\n");
    normalizarIdioma(g_op);
    for (const Campo &c : campos())
    {
        const int v = g_op.*(c.miembro);
        if (c.valores.empty())
            std::fprintf(f, "%s=%d\n", c.clave, v);
        else
            std::fprintf(f, "%s=%s\n", c.clave, c.valores[static_cast<size_t>(v)]);
    }
    if (!sfnRutaIso().empty())
        std::fprintf(f, "iso=%s\n", sfnRutaIso().c_str());
    std::fclose(f);
}

namespace
{
    // ------------------------------------------------------------------------------------------ menu
    // Lanzador (antes de arrancar el juego) y menu de la partida (F1): una fila por opcion con su desplegable, al estilo
    // de la configuracion de un juego de PC. Todo se dibuja con formas propias (nada del juego) sobre un lienzo de
    // 1152 de ancho que se escala a la ventana. Los textos salen en el idioma elegido.
    struct Texto2
    {
        const char *es, *en;
    };
    bool ingles() { return g_op.idioma == 0; }
    const char *tr(const Texto2 &t) { return ingles() ? t.en : t.es; }
    const char *tr(const char *es, const char *en) { return ingles() ? en : es; }

    struct Fila
    {
        int seccion; // 0 juego, 1 imagen, 2 sonido
        Texto2 etiqueta;
        int *valor;
        std::vector<Texto2> nombres; // vacio: deslizador de 0 a 100
        Texto2 ayuda;
        int accion = 0;      // fila que al elegirla hace algo, sin valor ni desplegable: 1 la ISO, 2 actualizaciones (27-12)
        int bloqueado = -1;  // valor que sale en gris y no se puede elegir (19-12: japones sin las voces)
    };

    enum Boton
    {
        kNinguno,
        kJugar,
        kSalir,
        kVolver,
        kSalirJuego,
        kMando, // abre el submenu "Configurar mando"
        kElegirIso, // SFN (17-11): dialogo de Windows para elegir la ISO
        kMejorar,   // SFN (23-11): abre la pantalla "Mejorar version" (texturas y videos HD, subtitulos)
        kActualizar, // SFN (27-12): busca una version nueva en GitHub
    };

    // SFN (17-11): estado de la ISO para la fila "Disco del juego" (solo en la version publicada). Se recalcula al
    // arrancar, al elegir otra ISO y al cambiar de idioma.
    struct EstadoIso
    {
        bool valida = false, datos = false;
        std::string caja, ayudaEs, ayudaEn;
    };
    EstadoIso g_iso;

    void actualizarIso()
    {
        const std::string &ruta = sfnRutaIso();
        g_iso.datos = sfnDatosListos(0);
        std::string error = ruta.empty() ? std::string() : sfnComprobarIso(ruta, g_op.idioma == 0);
        g_iso.valida = !ruta.empty() && error.empty();
        const size_t barra = ruta.find_last_of("\\/");
        g_iso.caja = ruta.empty() ? std::string() : ruta.substr(barra == std::string::npos ? 0 : barra + 1);
        if (ruta.empty() && g_iso.datos)
        {
            g_iso.ayudaEs = "Los datos del juego ya están copiados: no hace falta la ISO. Elige una solo si quieres volver a prepararlos.";
            g_iso.ayudaEn = "The game data is already copied: the ISO is not needed. Choose one only to prepare it again.";
        }
        else if (ruta.empty())
        {
            g_iso.ayudaEs = "Elige la imagen ISO de tu copia de Shining Force Neo (EE. UU., SLUS-21206). La primera vez se copian sus ficheros (2,7 GB) a la carpeta del juego; la ISO no se modifica.";
            g_iso.ayudaEn = "Choose the ISO image of your copy of Shining Force Neo (USA, SLUS-21206). The first time, its files (2.7 GB) are copied to the game folder; the ISO is not modified.";
        }
        else if (g_iso.valida)
        {
            g_iso.ayudaEs = "ISO correcta: Shining Force Neo (EE. UU., SLUS-21206). " + ruta;
            g_iso.ayudaEn = "Valid ISO: Shining Force Neo (USA, SLUS-21206). " + ruta;
        }
        else
        {
            g_iso.ayudaEs = "Esta ISO no vale: " + error + " Pulsa para elegir otra.";
            g_iso.ayudaEn = "This ISO cannot be used: " + error + " Click to choose another one.";
        }
    }

    // En la partida solo salen las opciones cuyo cambio se nota al momento. El idioma (decide que version del juego se
    // carga) y "mostrar al arrancar" solo tienen sentido antes de empezar: solo salen en el lanzador.
    std::vector<Fila> filas(bool enPartida)
    {
        std::vector<Fila> f;
        if (!enPartida && sfnModoRelease())
        {
            Fila iso{0, {"Disco del juego (ISO)", "Game disc (ISO)"}, nullptr, {}, {g_iso.ayudaEs.c_str(), g_iso.ayudaEn.c_str()}};
            iso.accion = 1;
            f.push_back(iso);
        }
        if (!enPartida)
            f.push_back({0, {"Idioma", "Language"}, &g_op.idioma, {{"English", "English"}, {"Español", "Español"}},
                         {"Idioma de los textos del juego y de esta ventana. Las voces se eligen aparte, en Doblaje. Solo se puede cambiar aquí, antes de empezar.",
                          "Language of the game text and of this window. The voices are chosen separately, in Voices. It can only be changed here, before starting."}});
        // SFN (19-12): voces japonesas (paquete voices_jp\, creado en MEJORAR VERSION con la copia japonesa del jugador).
        {
            const bool hay = sfnVocesInfo().instaladas;
            Fila v{0, {"Doblaje", "Voices"}, &g_op.doblaje, {{"Inglés", "English"}, {"Japonés", "Japanese"}}, {}};
            if (hay)
                v.ayuda = {"Idioma de las voces, aparte del de los textos. El cambio se nota desde la siguiente frase; los gritos de combate, al cargar la siguiente zona. Las frases sin voz en japonés salen solo con texto.",
                           "Language of the voices, separate from the text. It applies from the next line; battle shouts, when the next area loads. Lines without a Japanese voice show only their text."};
            else
            {
                v.bloqueado = 1;
                v.ayuda = {"Las voces japonesas no están instaladas. Para poder elegirlas, créalas en MEJORAR VERSIÓN (paso 5) a partir de tu propia copia japonesa del juego (ISO o carpeta).",
                           "The Japanese voices are not installed. To be able to choose them, make them in UPGRADE VERSION (step 5) from your own Japanese copy of the game (ISO or folder)."};
            }
            f.push_back(v);
        }
        f.push_back({0, {"Saltar vídeos", "Skip videos"}, &g_op.saltarVideos, {{"No", "No"}, {"Sí", "Yes"}},
                     {"Omite los vídeos del juego.", "Skips the game's videos."}});
        // SFN (22-11): videos HD y subtitulos (paquete videos_hd\, creado con el boton MEJORAR VERSION a partir del disco).
        f.push_back({0, {"Vídeos HD", "HD videos"}, &g_op.videosHd, {{"No", "No"}, {"Sí", "Yes"}},
                     {"Usa los vídeos a 1080p de la carpeta videos_hd si existe (se crean con el botón MEJORAR VERSIÓN, a partir de tu disco). Si no, los originales, ampliados a la pantalla.",
                      "Uses the 1080p videos in the videos_hd folder if it exists (made with the UPGRADE VERSION button, from your disc). Otherwise, the original ones, scaled to the screen."}});
        f.push_back({0, {"Subtítulos", "Subtitles"}, &g_op.subtitulos, {{"No", "No"}, {"Sí", "Yes"}},
                     {"Subtítulos en los vídeos con voces, en el idioma elegido (carpeta videos_hd\\subtitles; se instalan con MEJORAR VERSIÓN).",
                      "Subtitles in the videos with voices, in the chosen language (videos_hd\\subtitles folder; installed with UPGRADE VERSION)."}});
        if (!enPartida)
            f.push_back({0, {"Mostrar al arrancar", "Show at startup"}, &g_op.lanzador, {{"No", "No"}, {"Sí", "Yes"}},
                         {"Muestra esta ventana al arrancar. Si lo quitas, el juego arranca directamente; para volver a verla, pon launcher=yes en el fichero options.ini.",
                          "Shows this window at startup. If turned off, the game starts right away; to see it again, set launcher=yes in the file options.ini."}});
#if !defined(PLATFORM_VITA)
        if (!enPartida && sfnModoRelease())
        {
            Fila act{0, {"Actualizaciones", "Updates"}, nullptr, {},
                     {"Mira en GitHub si hay una versión nueva del port y, si quieres, la descarga y la instala. Solo se conecta a Internet cuando lo pulsas. Tus partidas y opciones no se tocan.",
                      "Checks GitHub for a new version of the port and, if you want, downloads and installs it. It only connects to the Internet when you click it. Your saves and settings are not touched."}};
            act.accion = 2;
            f.push_back(act);
        }
#endif
        // SFN (23-11): el sonido va debajo del juego, en la columna izquierda (el orden de las filas es el de las flechas).
        f.push_back({2, {"Volumen", "Volume"}, &g_op.volumen, {}, {"Volumen general.", "Master volume."}});
        f.push_back({1, {"Pantalla", "Display mode"}, &g_op.pantalla, {{"Ventana", "Windowed"}, {"Pantalla completa", "Fullscreen"}},
                     {"Pantalla completa sin bordes (también con F11). La ventana se puede agrandar o maximizar.",
                      "Borderless fullscreen (also with F11). The window can be resized or maximized."}});
        f.push_back({1, {"Resolución interna", "Internal resolution"}, &g_op.resolucion,
                     {{"Nativa (512x416)", "Native (512x416)"}, {"x2 (1024x832)", "x2 (1024x832)"}, {"x3 (1536x1248)", "x3 (1536x1248)"}}, // SFN 28-11: x4 quitado (ver normalizar)
                     {"El juego se dibuja a más resolución: bordes y texturas más finos, también en los efectos. Cuanto más alta, más trabajo para la tarjeta gráfica.",
                      "The game is drawn at a higher resolution: finer edges and textures, effects included. The higher it is, the more work for the graphics card."}});
        f.push_back({1, {"Proporción", "Aspect ratio"}, &g_op.proporcion,
                     {{"4:3 (original)", "4:3 (original)"}, {"16:9 panorámica", "16:9 widescreen"}, {"21:9 ultrapanorámica", "21:9 ultrawide"}, {"16:9 estirada", "16:9 stretched"}, {"Ocupar la ventana", "Fill the window"}, {"Píxeles exactos", "Exact pixels"}},
                     {"16:9 y 21:9 panorámicas: más campo de visión a los lados, sin deformar la imagen ni la interfaz. 21:9 es para monitores ultrapanorámicos (2560x1080, 3440x1440).",
                      "16:9 and 21:9 widescreen: wider field of view, without distorting the picture or the interface. 21:9 is for ultrawide monitors (2560x1080, 3440x1440)."}});
        f.push_back({1, {"Filtro de imagen", "Image filter"}, &g_op.filtro,
                     {{"Nítido (píxeles)", "Sharp (pixels)"}, {"Suave", "Smooth"}, {"Suavizado FXAA", "FXAA anti-aliasing"}, {"Televisor CRT", "CRT television"}, {"Realce (bordes lisos y nitidez)", "Enhanced (smooth edges, sharp)"}},
                     {"Cómo se lleva la imagen a la ventana. FXAA suaviza los dientes de sierra; CRT imita una tele de tubo; Realce alisa los bordes, recupera detalle y amplía sin emborronar.",
                      "How the picture is scaled to the window. FXAA smooths jagged edges; CRT imitates a tube TV; Enhanced smooths edges, recovers detail and enlarges without blurring."}});
        f.push_back({1, {"Contorno de personajes", "Character outline"}, &g_op.contorno, {{"Original", "Original"}, {"Suave", "Soft"}, {"Quitado", "Removed"}},
                     {"Borde oscuro que el juego dibuja alrededor de personajes y objetos. Al aumentar la resolución se nota más; se puede suavizar o quitar.",
                      "Dark edge the game draws around characters and objects. It stands out more at higher resolutions; it can be softened or removed."}});
        f.push_back({1, {"Brillo de la escena", "Scene glow"}, &g_op.brillo, {{"Original", "Original"}, {"Resolución completa", "Full resolution"}},
                     {"Resplandor de las zonas claras. Resolución completa: se rehace a la resolución interna, liso y sin bordes dobles. Solo con la tarjeta gráfica.",
                      "Glow on bright areas. Full resolution: redone at the internal resolution, smooth and without double edges. Graphics card only."}});
        f.push_back({1, {"Sombreado de contacto", "Contact shading"}, &g_op.sombreado, {{"Apagado", "Off"}, {"Suave", "Soft"}, {"Normal", "Normal"}},
                     {"Oscurece rincones, huecos y el suelo junto a los objetos. No afecta a la interfaz ni a los efectos de luz. Solo con la tarjeta gráfica.",
                      "Darkens corners, gaps and the ground next to objects. It does not affect the interface or light effects. Graphics card only."}});
        f.push_back({1, {"Texturas", "Textures"}, &g_op.texturas, {{"Originales", "Original"}, {"Mejoradas", "Enhanced"}},
                     {"Mejoradas: versiones 4 veces más detalladas de las texturas del juego, si existe la carpeta textures_hd (se crea con el botón MEJORAR VERSIÓN, a partir de tu disco). Solo con la tarjeta gráfica.",
                      "Enhanced: 4x more detailed versions of the game's textures, if the textures_hd folder exists (made with the UPGRADE VERSION button, from your disc). Graphics card only."}});
        f.push_back({1, {"Fotogramas", "Frame rate"}, &g_op.fotogramas, {{"30 (original)", "30 (original)"}, {"60 (interpolados)", "60 (interpolated)"}},
                     {"Interpolados: crea una imagen intermedia a partir de las dos del juego (ligero; puede dejar pequeños defectos en movimientos muy rápidos). El juego sigue a su velocidad.",
                      "Interpolated: builds an in-between image from the game's two frames (light; may leave small flaws in very fast motion). Game speed does not change."}});
        f.push_back({1, {"Mostrar FPS", "Show FPS"}, &g_op.mostrarFps, {{"No", "No"}, {"Sí", "Yes"}},
                     {"Fotogramas por segundo del juego, arriba a la izquierda.", "The game's frames per second, in the top left corner."}});
        return f;
    }

    void texto(const char *t, float x, float y, float tam, Color c)
    {
        DrawTextEx(GetFontDefault(), t, Vector2{x, y}, tam, tam / 10.0f, c);
    }
    float anchoTexto(const char *t, float tam) { return MeasureTextEx(GetFontDefault(), t, tam, tam / 10.0f).x; }

    // Tipos de letra del menu: una romana con remates del sistema (Palatino, Georgia o Times). Si no hay ninguna, la
    // de raylib.
    Font g_fTexto{}, g_fTitulo{};
    bool g_fuentesCargadas = false;

    void cargarFuentes()
    {
        if (g_fuentesCargadas)
            return;
        g_fuentesCargadas = true;
        g_fTexto = g_fTitulo = GetFontDefault();
        static int cps[224];
        for (int i = 0; i < 224; ++i)
            cps[i] = 32 + i; // ASCII y Latin-1 (acentos, enie, signos de apertura)
        auto cargar = [](std::initializer_list<const char *> nombres, int tam) -> Font
        {
            for (const char *n : nombres)
            {
                const std::string ruta = std::string("C:\\Windows\\Fonts\\") + n;
                if (!existe(ruta.c_str()))
                    continue;
                Font f = LoadFontEx(ruta.c_str(), tam, cps, 224);
                if (f.texture.id == 0 || f.glyphCount < 200 || f.texture.id == GetFontDefault().texture.id)
                    continue;
                GenTextureMipmaps(&f.texture);
                SetTextureFilter(f.texture, TEXTURE_FILTER_TRILINEAR);
                return f;
            }
            return GetFontDefault();
        };
        g_fTexto = cargar({"pala.ttf", "georgia.ttf", "times.ttf"}, 40);
        g_fTitulo = cargar({"palab.ttf", "georgiab.ttf", "timesbd.ttf"}, 64);
    }

    void tx(const Font &f, const char *t, float x, float y, float tam, Color c, float esp = 0.0f)
    {
        DrawTextEx(f, t, Vector2{x, y}, tam, esp, c);
    }
    float anchoTx(const Font &f, const char *t, float tam, float esp = 0.0f) { return MeasureTextEx(f, t, tam, esp).x; }

    // Parte un texto en lineas que quepan en el ancho dado.
    std::vector<std::string> partirLineas(const Font &f, const char *t, float tam, float ancho)
    {
        std::vector<std::string> ls;
        std::string linea, palabra;
        for (const char *p = t;; ++p)
        {
            if (*p != ' ' && *p != '\0')
            {
                palabra += *p;
                continue;
            }
            if (!palabra.empty())
            {
                const std::string prueba = linea.empty() ? palabra : linea + " " + palabra;
                if (!linea.empty() && anchoTx(f, prueba.c_str(), tam) > ancho)
                {
                    ls.push_back(linea);
                    linea = palabra;
                }
                else
                    linea = prueba;
                palabra.clear();
            }
            if (*p == '\0')
                break;
        }
        if (!linea.empty())
            ls.push_back(linea);
        return ls;
    }

    const Color kOro{226, 190, 110, 255}, kOroClaro{252, 234, 176, 255}, kOroOscuro{132, 102, 52, 255};
    const Color kTextoClaro{226, 228, 240, 255}, kTextoGris{164, 170, 200, 255};
    Color conAlfa(Color c, int a) { return Color{c.r, c.g, c.b, static_cast<unsigned char>(std::clamp(a, 0, 255))}; }

    // Los triangulos se dibujan sin mirar el sentido de sus vertices (raylib descarta los que van al reves).
    void sinCaras(bool quitar)
    {
        rlDrawRenderBatchActive();
        if (quitar)
            rlDisableBackfaceCulling();
        else
            rlEnableBackfaceCulling();
    }

    void rombo(float x, float y, float r, Color c)
    {
        DrawTriangle(Vector2{x, y - r}, Vector2{x - r, y}, Vector2{x + r, y}, c);
        DrawTriangle(Vector2{x, y + r}, Vector2{x + r, y}, Vector2{x - r, y}, c);
    }

    // Destello de cuatro puntas.
    void destello(float x, float y, float r, Color c)
    {
        const float g = r * 0.17f;
        DrawTriangle(Vector2{x, y - r}, Vector2{x - g, y}, Vector2{x + g, y}, c);
        DrawTriangle(Vector2{x, y + r}, Vector2{x + g, y}, Vector2{x - g, y}, c);
        DrawTriangle(Vector2{x - r, y}, Vector2{x, y + g}, Vector2{x, y - g}, c);
        DrawTriangle(Vector2{x + r, y}, Vector2{x, y - g}, Vector2{x, y + g}, c);
    }

    // Fondo del lanzador: cielo nocturno con un resplandor arriba y destellos que titilan.
    void fondo(float W, float H, double t)
    {
        sinCaras(true);
        DrawRectangleGradientV(0, 0, static_cast<int>(W), static_cast<int>(H), Color{16, 24, 58, 255}, Color{4, 5, 14, 255});
        DrawCircleGradient(static_cast<int>(W * 0.5f), static_cast<int>(H * 0.04f), H * 0.95f, Color{70, 96, 190, 80}, Color{0, 0, 0, 0});
        uint32_t s = 12345u;
        auto azar = [&s]() { s = s * 1664525u + 1013904223u; return static_cast<float>((s >> 8) & 0xFFFFu) / 65535.0f; };
        for (int i = 0; i < 46; ++i)
        {
            const float x = azar() * W, y = azar() * H, r = (2.0f + azar() * azar() * 9.0f) * H / 720.0f;
            const float fase = azar() * 6.28f, vel = 0.5f + azar() * 1.6f;
            const float brillo = 0.45f + 0.55f * static_cast<float>(std::sin(t * vel + fase));
            destello(x, y, r, conAlfa(i % 5 == 0 ? kOroClaro : Color{190, 210, 255, 255}, static_cast<int>(20.0f + 95.0f * brillo)));
        }
        sinCaras(false);
    }

    // Marco dorado de doble linea con rombos en las esquinas.
    void marco(Rectangle r)
    {
        DrawRectangleLinesEx(r, 2.0f, kOroOscuro);
        DrawRectangleLinesEx(Rectangle{r.x + 6.0f, r.y + 6.0f, r.width - 12.0f, r.height - 12.0f}, 1.0f, conAlfa(kOro, 110));
        for (int i = 0; i < 4; ++i)
        {
            const float x = (i & 1) ? r.x + r.width - 1.0f : r.x + 1.0f, y = (i & 2) ? r.y + r.height - 1.0f : r.y + 1.0f;
            rombo(x, y, 9.0f, Color{10, 12, 30, 255});
            rombo(x, y, 7.0f, kOro);
            rombo(x, y, 3.0f, Color{60, 44, 20, 255});
        }
    }

    // Texto centrado de un boton; se encoge si no cabe.
    void botonTexto(const char *t, Rectangle r, Color c, float tam = 21.0f)
    {
        float esp = tam * (3.0f / 21.0f);
        const float w = anchoTx(g_fTitulo, t, tam, esp), hueco = r.width - 24.0f;
        if (w > hueco)
        {
            tam *= hueco / w;
            esp *= hueco / w;
        }
        tx(g_fTitulo, t, r.x + (r.width - anchoTx(g_fTitulo, t, tam, esp)) * 0.5f, r.y + (r.height - tam) * 0.5f, tam, c, esp);
    }

    struct Entrada
    {
        Vector2 raton{-10000.0f, -10000.0f};
        bool ratonMovido = false, clic = false, ratonAbajo = false;
        int dv = 0, dh = 0; // flechas: abajo/arriba, derecha/izquierda
        bool aceptar = false, cancelar = false, start = false;
    };

    // Los menus se manejan con el teclado, el raton o cualquier mando conectado: cruceta o stick izquierdo para
    // moverse, boton inferior (A / Cruz) para aceptar y boton derecho (B / Circulo) para volver. En el mando son
    // siempre esos botones, sea cual sea la asignacion de "Configurar mando": una asignacion rara no deja a nadie
    // encerrado en el menu.
    Entrada leerEntrada()
    {
        Entrada e;
        auto boton = [](int b)
        {
            for (int g = 0; g < 4; ++g)
                if (IsGamepadAvailable(g) && IsGamepadButtonPressed(g, b))
                    return true;
            return false;
        };
        // Direccion que marca algun mando (cruceta o stick izquierdo), con repeticion al mantenerla.
        int mv = 0, mh = 0;
        for (int g = 0; g < 4; ++g)
        {
            if (!IsGamepadAvailable(g))
                continue;
            const float x = GetGamepadAxisMovement(g, GAMEPAD_AXIS_LEFT_X), y = GetGamepadAxisMovement(g, GAMEPAD_AXIS_LEFT_Y);
            if (IsGamepadButtonDown(g, GAMEPAD_BUTTON_LEFT_FACE_DOWN) || y > 0.6f)
                mv = 1;
            if (IsGamepadButtonDown(g, GAMEPAD_BUTTON_LEFT_FACE_UP) || y < -0.6f)
                mv = -1;
            if (IsGamepadButtonDown(g, GAMEPAD_BUTTON_LEFT_FACE_RIGHT) || x > 0.6f)
                mh = 1;
            if (IsGamepadButtonDown(g, GAMEPAD_BUTTON_LEFT_FACE_LEFT) || x < -0.6f)
                mh = -1;
        }
        static int s_mv = 0, s_mh = 0;
        static double s_tv = 0.0, s_th = 0.0;
        const double ahora = GetTime();
        auto repetir = [ahora](int d, int &antes, double &t)
        {
            bool si = false;
            if (d != 0 && (d != antes || ahora >= t))
            {
                si = true;
                t = ahora + (d != antes ? 0.40 : 0.11);
            }
            antes = d;
            return si;
        };
        const bool pasoV = repetir(mv, s_mv, s_tv), pasoH = repetir(mh, s_mh, s_th);
        auto tecla = [](int k) { return IsKeyPressed(k) || IsKeyPressedRepeat(k); };
        if (tecla(KEY_DOWN) || (pasoV && mv > 0))
            e.dv = 1;
        if (tecla(KEY_UP) || (pasoV && mv < 0))
            e.dv = -1;
        if (tecla(KEY_RIGHT) || (pasoH && mh > 0))
            e.dh = 1;
        if (tecla(KEY_LEFT) || (pasoH && mh < 0))
            e.dh = -1;
        e.aceptar = IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER) || IsKeyPressed(KEY_SPACE) || boton(GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
        e.cancelar = IsKeyPressed(KEY_ESCAPE) || boton(GAMEPAD_BUTTON_RIGHT_FACE_RIGHT);
        e.start = boton(GAMEPAD_BUTTON_MIDDLE_RIGHT);
        e.raton = GetMousePosition();
        static Vector2 s_antes{-1.0f, -1.0f};
        e.ratonMovido = e.raton.x != s_antes.x || e.raton.y != s_antes.y;
        s_antes = e.raton;
        e.clic = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
        e.ratonAbajo = IsMouseButtonDown(MOUSE_BUTTON_LEFT);
        return e;
    }

    struct EstadoMenu
    {
        int sel = 0;        // fila o boton con el foco
        int abierto = -1;   // fila con el desplegable abierto
        int resaltado = 0;  // elemento resaltado del desplegable abierto
        int arrastra = -1;  // fila cuyo deslizador se esta arrastrando
        // Submenu "Configurar mando"
        bool enMando = false;
        int mf = 14, mk = 0, mb = 1; // foco: fila (0..12 acciones, 13 zona muerta, 14 botones), casilla (0..3) y boton
        int captura = -1;            // accion que espera un boton o una tecla (-1: ninguna)
        int capturaTipo = 0;         // 0 mando, 1 teclado
        double capturaT0 = 0.0;
        bool arrastraZona = false;
        std::string aviso;           // resultado de la ultima asignacion
        double avisoT = -100.0;
        // SFN (23-11): pantalla "Mejorar version"
        bool enMejorar = false;
        int ms = 0;                  // foco: boton de la pantalla (ver menuMejorar)
        double instaladoT = -100.0;  // cuando se conto por ultima vez lo instalado
    };

    void txAjustado(const Font &f, const char *t, float x, float y, float tam, float ancho, Color c);

    // Dibuja y procesa el menu en una ventana de W x H. Devuelve el boton pulsado (si lo hay) y si alguna opcion ha
    // cambiado. SFN (23-11): lienzo mas estrecho que la ventana pide (letra mas grande) y opciones en dos columnas:
    // JUEGO y SONIDO a la izquierda, IMAGEN a la derecha.
    Boton menu(const Entrada &en, float W, float H, bool enPartida, EstadoMenu &st, bool &cambio)
    {
        cargarFuentes();
        const int kBotones = 4; // jugar o volver, mejorar version (19-12: tambien en la partida), configurar mando, salir
        std::vector<Fila> fs = filas(enPartida);
        const int n = static_cast<int>(fs.size()), total = n + kBotones;
        st.sel = std::clamp(st.sel, 0, total - 1);
        if (st.abierto >= n || (st.abierto >= 0 && fs[static_cast<size_t>(st.abierto)].nombres.empty()))
            st.abierto = -1;
        auto F = [&fs](int i) -> Fila & { return fs[static_cast<size_t>(i)]; };

        // Medidas, en unidades del lienzo.
        constexpr float kW = 1360.0f, kYFilas = 142.0f, kFila = 44.0f, kItem = 38.0f, kSep = 28.0f;
        constexpr float tamEtiq = 25.0f, tamValor = 23.0f, tamAyuda = 21.0f, wCaja = 262.0f, hBot = 58.0f;
        const float wCol = (kW - 80.0f - kSep) * 0.5f;
        auto columna = [&](int i) { return F(i).seccion == 1 ? 1 : 0; };
        auto xPanel = [&](int c) { return 40.0f + static_cast<float>(c) * (wCol + kSep); };
        std::vector<float> yFila(static_cast<size_t>(n));
        std::vector<std::pair<float, int>> cabeceras[2]; // y, seccion
        float yCol[2] = {kYFilas, kYFilas};
        for (int i = 0; i < n; ++i)
        {
            const int c = columna(i);
            if (i == 0 || F(i).seccion != F(i - 1).seccion)
            {
                cabeceras[c].push_back({yCol[c], F(i).seccion});
                yCol[c] += kFila;
            }
            yFila[static_cast<size_t>(i)] = yCol[c];
            yCol[c] += kFila;
        }
        const float yFin = std::max(yCol[0], yCol[1]), yAyuda = yFin + 24.0f, yBot = yAyuda + 3.0f * 26.0f + 16.0f;
        const float kH = yBot + hBot + 34.0f;
        const float s = std::min(W / kW, H / kH) * (enPartida ? 0.97f : 1.0f);
        const float ox = (W - kW * s) * 0.5f, oy = (H - kH * s) * 0.5f;
        const Vector2 m{(en.raton.x - ox) / s, (en.raton.y - oy) / s};
        auto yF = [&](int i) { return yFila[static_cast<size_t>(i)]; };
        auto rFila = [&](int i) { return Rectangle{xPanel(columna(i)) + 10.0f, yF(i) + 1.0f, wCol - 20.0f, kFila - 2.0f}; };
        auto rCaja = [&](int i) { return Rectangle{xPanel(columna(i)) + wCol - 22.0f - wCaja, yF(i) + 4.0f, wCaja, kFila - 8.0f}; };
        auto rLista = [&](int i)
        {
            // Lista desplegada: tan ancha como su valor mas largo (alineada a la derecha de la caja).
            const Rectangle c = rCaja(i);
            float w = c.width;
            for (const Texto2 &t : F(i).nombres)
                w = std::max(w, anchoTx(g_fTexto, tr(t), tamValor) + 52.0f);
            const float h = static_cast<float>(F(i).nombres.size()) * kItem + 6.0f;
            float yl = c.y + c.height + 2.0f;
            if (yl + h > kH - 12.0f)
                yl = c.y - h - 2.0f;
            return Rectangle{c.x + c.width - w, yl, w, h};
        };
        const float sepBot = 18.0f, wBot = (kW - 80.0f - sepBot * static_cast<float>(kBotones - 1)) / static_cast<float>(kBotones);
        Rectangle rBot[4];
        for (int b = 0; b < kBotones; ++b)
            rBot[b] = Rectangle{40.0f + static_cast<float>(b) * (wBot + sepBot), yBot, wBot, hBot};
        const Boton idBot[4] = {enPartida ? kVolver : kJugar, kMejorar, kMando, enPartida ? kSalirJuego : kSalir};
        auto xDesl = [&](int i) { return rCaja(i).x + 8.0f; }; // deslizador del volumen
        const float wDesl = wCaja - 86.0f;

        // ---- entrada
        Boton res = kNinguno;
        if (st.abierto >= 0)
        {
            Fila &f = F(st.abierto);
            const int k = static_cast<int>(f.nombres.size());
            const Rectangle rl = rLista(st.abierto);
            st.resaltado = std::clamp(st.resaltado, 0, k - 1);
            if (en.dv)
                st.resaltado = (st.resaltado + en.dv + k) % k;
            int encima = -1;
            if (CheckCollisionPointRec(m, rl))
                encima = std::clamp(static_cast<int>((m.y - rl.y - 3.0f) / kItem), 0, k - 1);
            if (encima >= 0 && en.ratonMovido)
                st.resaltado = encima;
            if (en.clic)
            {
                if (encima >= 0 && *f.valor != encima && encima != f.bloqueado)
                {
                    *f.valor = encima;
                    cambio = true;
                }
                st.abierto = -1;
            }
            else if (en.aceptar)
            {
                if (*f.valor != st.resaltado && st.resaltado != f.bloqueado)
                {
                    *f.valor = st.resaltado;
                    cambio = true;
                }
                st.abierto = -1;
            }
            else if (en.cancelar || en.dh)
                st.abierto = -1;
        }
        else
        {
            if (en.dv)
                st.sel = (st.sel + en.dv + total) % total;
            for (int i = 0; i < n; ++i)
            {
                Fila &f = F(i);
                const bool encima = CheckCollisionPointRec(m, rFila(i));
                if (encima && en.ratonMovido && st.arrastra < 0)
                    st.sel = i;
                if (f.accion)
                {
                    if ((encima && en.clic) || (st.sel == i && en.aceptar))
                    {
                        st.sel = i;
                        res = f.accion == 2 ? kActualizar : kElegirIso;
                    }
                    continue;
                }
                if (f.nombres.empty())
                {
                    if (encima && en.clic && m.x >= xDesl(i) - 12.0f)
                    {
                        st.arrastra = i;
                        st.sel = i;
                    }
                    int v = *f.valor;
                    if (st.arrastra == i)
                    {
                        if (!en.ratonAbajo)
                            st.arrastra = -1;
                        else
                            v = static_cast<int>(std::lround(std::clamp((m.x - xDesl(i)) / wDesl, 0.0f, 1.0f) * 20.0f)) * 5;
                    }
                    else if (st.sel == i && en.dh)
                        v = std::clamp(v + en.dh * 5, 0, 100);
                    if (v != *f.valor)
                    {
                        *f.valor = v;
                        cambio = true;
                    }
                }
                else if ((encima && en.clic) || (st.sel == i && en.aceptar))
                {
                    st.sel = i;
                    st.abierto = i;
                    st.resaltado = *f.valor;
                }
                else if (st.sel == i && en.dh)
                {
                    const int k = static_cast<int>(f.nombres.size());
                    const int nuevo = ((*f.valor + en.dh) % k + k) % k;
                    if (nuevo != f.bloqueado)
                    {
                        *f.valor = nuevo;
                        cambio = true;
                    }
                }
            }
            for (int b = 0; b < kBotones; ++b)
            {
                const bool encima = CheckCollisionPointRec(m, rBot[b]);
                if (encima && en.ratonMovido && st.arrastra < 0)
                    st.sel = n + b;
                if (st.sel == n + b && en.dh)
                {
                    st.sel = n + (b + en.dh + kBotones) % kBotones;
                    break;
                }
            }
            for (int b = 0; b < kBotones; ++b)
                if ((CheckCollisionPointRec(m, rBot[b]) && en.clic) || (st.sel == n + b && en.aceptar))
                    res = idBot[b];
            if (en.cancelar && enPartida)
                res = kVolver;
            if (en.start && !enPartida)
                res = kJugar;
        }

        // ---- dibujo
        sinCaras(true);
        rlPushMatrix();
        rlTranslatef(ox, oy, 0.0f);
        rlScalef(s, s, 1.0f);
        if (enPartida)
        {
            DrawRectangleGradientV(0, 0, static_cast<int>(kW), static_cast<int>(kH), Color{16, 24, 58, 244}, Color{5, 6, 18, 244});
            DrawCircleGradient(static_cast<int>(kW * 0.5f), 30, 560.0f, Color{70, 96, 190, 60}, Color{0, 0, 0, 0});
        }
        marco(Rectangle{10.0f, 10.0f, kW - 20.0f, kH - 20.0f});

        // Titulo
        const char *titulo = enPartida ? tr("OPCIONES", "OPTIONS") : "SHINING FORCE NEO";
        const float tamT = 56.0f, espT = 8.0f, wT = anchoTx(g_fTitulo, titulo, tamT, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f + 2.0f, 30.0f, tamT, Color{0, 0, 0, 170}, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 27.0f, tamT, kOro, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 26.0f, tamT, conAlfa(kOroClaro, 150), espT);
        const int yl = 92;
        DrawRectangleGradientH(static_cast<int>(kW * 0.5f) - 340, yl, 322, 2, conAlfa(kOro, 0), kOro);
        DrawRectangleGradientH(static_cast<int>(kW * 0.5f) + 18, yl, 322, 2, kOro, conAlfa(kOro, 0));
        rombo(kW * 0.5f, static_cast<float>(yl) + 1.0f, 8.0f, kOro);
        rombo(kW * 0.5f, static_cast<float>(yl) + 1.0f, 3.5f, Color{40, 30, 14, 255});
        const char *sub = enPartida ? tr("Juego en pausa  ·  F1 o Esc para volver", "Game paused  ·  F1 or Esc to return")
                                    : tr("Configuración  ·  Versión para PC", "Settings  ·  PC version");
        tx(g_fTexto, sub, (kW - anchoTx(g_fTexto, sub, 21.0f, 1.0f)) * 0.5f, 104.0f, 21.0f, kTextoGris, 1.0f);

        // Paneles de opciones (uno por columna)
        const Texto2 nombresSeccion[3] = {{"JUEGO", "GAME"}, {"IMAGEN", "DISPLAY"}, {"SONIDO", "SOUND"}};
        for (int c = 0; c < 2; ++c)
        {
            if (cabeceras[c].empty())
                continue;
            const float x0 = xPanel(c);
            const Rectangle panel{x0, kYFilas - 8.0f, wCol, yFin - kYFilas + 14.0f}; // las dos columnas igual de altas
            DrawRectangleRec(panel, Color{6, 9, 28, 175});
            DrawRectangleLinesEx(panel, 1.0f, conAlfa(kOroOscuro, 190));
            for (const auto &cab : cabeceras[c])
            {
                const char *t = tr(nombresSeccion[std::clamp(cab.second, 0, 2)]);
                const float yc = cab.first + 11.0f;
                rombo(x0 + 26.0f, yc + 10.0f, 5.0f, kOro);
                tx(g_fTitulo, t, x0 + 42.0f, yc, 20.0f, kOro, 3.5f);
                const int xl = static_cast<int>(x0 + 56.0f + anchoTx(g_fTitulo, t, 20.0f, 3.5f));
                DrawRectangleGradientH(xl, static_cast<int>(yc + 10.0f), static_cast<int>(x0 + wCol - 22.0f) - xl, 1, conAlfa(kOro, 150), conAlfa(kOro, 0));
            }
        }
        const bool sinLista = st.abierto < 0;
        for (int i = 0; i < n; ++i)
        {
            const Fila &f = F(i);
            const bool foco = st.sel == i;
            const Rectangle rf = rFila(i), rc = rCaja(i);
            const float x0 = xPanel(columna(i)), xEtiq = x0 + 46.0f;
            if (foco)
            {
                DrawRectangleGradientH(static_cast<int>(rf.x), static_cast<int>(rf.y), static_cast<int>(rf.width), static_cast<int>(rf.height), conAlfa(kOro, 52), conAlfa(kOro, 8));
                rombo(x0 + 30.0f, rf.y + rf.height * 0.5f, 5.0f, kOroClaro);
            }
            txAjustado(g_fTexto, tr(f.etiqueta), xEtiq, rf.y + (rf.height - tamEtiq) * 0.5f, tamEtiq, rc.x - xEtiq - 14.0f, foco ? WHITE : kTextoClaro);
            const float yv = rc.y + (rc.height - tamValor) * 0.5f;
            if (f.accion)
            {
                // Caja con el nombre de la ISO (verde si vale, roja si no) y "..." de buscar.
                const bool encimaCaja = sinLista && CheckCollisionPointRec(m, rc);
                DrawRectangleGradientV(static_cast<int>(rc.x), static_cast<int>(rc.y), static_cast<int>(rc.width), static_cast<int>(rc.height),
                                       encimaCaja ? Color{44, 54, 104, 255} : Color{30, 38, 80, 255}, Color{16, 20, 48, 255});
                DrawRectangleLinesEx(rc, 1.0f, foco ? kOro : Color{84, 94, 146, 255});
                std::string v = g_iso.caja;
                Color cv = g_iso.valida ? Color{150, 230, 150, 255} : Color{255, 140, 120, 255};
                if (v.empty())
                {
                    v = g_iso.datos ? tr("Datos ya copiados", "Data already copied") : tr("Sin elegir: pulsa", "Not chosen: click");
                    cv = g_iso.datos ? Color{150, 230, 150, 255} : kOroClaro;
                }
#if !defined(PLATFORM_VITA)
                if (f.accion == 2)
                {
                    v = "v" + sfnVersionActual() + tr("  ·  Buscar", "  ·  Check");
                    cv = WHITE;
                }
#endif
                txAjustado(g_fTexto, v.c_str(), rc.x + 12.0f, yv, tamValor, rc.width - 56.0f, cv);
                DrawRectangleRec(Rectangle{rc.x + rc.width - 38.0f, rc.y + 5.0f, 1.0f, rc.height - 10.0f}, Color{84, 94, 146, 200});
                tx(g_fTexto, "...", rc.x + rc.width - 29.0f, yv - 3.0f, tamValor, foco ? kOroClaro : kOro);
                continue;
            }
            if (f.nombres.empty())
            {
                // Deslizador
                const float xd = xDesl(i), yc = rc.y + rc.height * 0.5f, p = static_cast<float>(std::clamp(*f.valor, 0, 100)) / 100.0f;
                DrawRectangleRec(Rectangle{xd, yc - 3.5f, wDesl, 7.0f}, Color{24, 30, 64, 255});
                DrawRectangleLinesEx(Rectangle{xd, yc - 3.5f, wDesl, 7.0f}, 1.0f, Color{84, 94, 146, 255});
                DrawRectangleRec(Rectangle{xd + 1.0f, yc - 2.5f, (wDesl - 2.0f) * p, 5.0f}, foco ? kOro : kOroOscuro);
                rombo(xd + wDesl * p, yc, 11.0f, Color{10, 12, 30, 255});
                rombo(xd + wDesl * p, yc, 8.5f, foco || st.arrastra == i ? kOroClaro : kOro);
                char v[16];
                std::snprintf(v, sizeof v, "%d %%", *f.valor);
                tx(g_fTexto, v, rc.x + rc.width - anchoTx(g_fTexto, v, tamValor) - 6.0f, yv, tamValor, WHITE);
                continue;
            }
            // Desplegable cerrado
            const bool encimaCaja = sinLista && CheckCollisionPointRec(m, rc);
            DrawRectangleGradientV(static_cast<int>(rc.x), static_cast<int>(rc.y), static_cast<int>(rc.width), static_cast<int>(rc.height),
                                   encimaCaja ? Color{44, 54, 104, 255} : Color{30, 38, 80, 255}, Color{16, 20, 48, 255});
            DrawRectangleLinesEx(rc, 1.0f, (foco || st.abierto == i) ? kOro : Color{84, 94, 146, 255});
            const int kv = std::clamp(*f.valor, 0, static_cast<int>(f.nombres.size()) - 1);
            txAjustado(g_fTexto, tr(f.nombres[static_cast<size_t>(kv)]), rc.x + 12.0f, yv, tamValor, rc.width - 56.0f, kv == f.bloqueado ? Color{255, 140, 120, 255} : WHITE);
            const float xa = rc.x + rc.width - 19.0f, ya = rc.y + rc.height * 0.5f;
            DrawRectangleRec(Rectangle{rc.x + rc.width - 38.0f, rc.y + 5.0f, 1.0f, rc.height - 10.0f}, Color{84, 94, 146, 200});
            const Color ca = (foco || st.abierto == i) ? kOroClaro : kOro;
            if (st.abierto == i)
                DrawTriangle(Vector2{xa, ya - 5.0f}, Vector2{xa - 7.0f, ya + 4.0f}, Vector2{xa + 7.0f, ya + 4.0f}, ca);
            else
                DrawTriangle(Vector2{xa, ya + 5.0f}, Vector2{xa + 7.0f, ya - 4.0f}, Vector2{xa - 7.0f, ya - 4.0f}, ca);
        }

        // Ayuda de la fila o del boton con el foco
        const Boton bFoco = st.sel >= n ? idBot[st.sel - n] : kNinguno;
        const char *ayuda = st.sel < n ? tr(F(st.sel).ayuda)
                            : bFoco == kMando ? tr("Elige qué botón del mando y qué tecla hace cada cosa, la zona muerta de los sticks y el botón del mando que abre este menú.",
                                                   "Choose which controller button and key does each thing, the stick dead zone and the controller button that opens this menu.")
                            : bFoco == kMejorar ? tr("Crea, paso a paso y a partir de tu propio disco, las texturas en alta definición y los vídeos a 1080p, instala los subtítulos de los vídeos y añade las voces japonesas si tienes el disco japonés.",
                                                     "Step by step, makes high-definition textures and 1080p videos from your own disc, installs the video subtitles and adds the Japanese voices if you own the Japanese disc.")
                                                : tr("Flechas o mando: moverse y cambiar.  Intro o botón A/Cruz: desplegar o elegir.  Ratón: clic en una opción para ver sus valores.",
                                                     "Arrows or controller: move and change.  Enter or A/Cross button: open or choose.  Mouse: click an option to see its values.");
        const std::vector<std::string> lineas = partirLineas(g_fTexto, ayuda, tamAyuda, kW - 140.0f);
        for (size_t i = 0; i < lineas.size() && i < 3; ++i)
            tx(g_fTexto, lineas[i].c_str(), (kW - anchoTx(g_fTexto, lineas[i].c_str(), tamAyuda)) * 0.5f, yAyuda + static_cast<float>(i) * 26.0f, tamAyuda, kTextoGris);

        // Botones
        for (int b = 0; b < kBotones; ++b)
        {
            const Rectangle r = rBot[b];
            const bool foco = st.sel == n + b;
            const int x = static_cast<int>(r.x), yb = static_cast<int>(r.y), w = static_cast<int>(r.width), h = static_cast<int>(r.height);
            Color ct;
            const char *nombre = "";
            switch (idBot[b])
            {
            case kJugar: nombre = tr("JUGAR", "PLAY"); break;
            case kVolver: nombre = tr("VOLVER AL JUEGO", "BACK TO GAME"); break;
            case kMejorar:
            {
                // Con un paso en marcha, su avance tambien aqui.
                static char conAvance[64];
                const SfnMejoraEstado e = sfnMejoraEstado();
                nombre = tr("MEJORAR VERSIÓN", "UPGRADE VERSION");
                if (e.enCurso)
                {
                    std::snprintf(conAvance, sizeof conAvance, "%s  %d %%", nombre, static_cast<int>(e.progreso * 100.0f));
                    nombre = conAvance;
                }
                break;
            }
            case kMando: nombre = tr("CONFIGURAR MANDO", "CONTROLLER SETUP"); break;
            case kSalirJuego: nombre = tr("SALIR DEL JUEGO", "QUIT GAME"); break;
            default: nombre = tr("SALIR", "QUIT"); break;
            }
            if (b == 0)
            {
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{255, 238, 180, 255} : Color{206, 172, 98, 255}, foco ? Color{214, 170, 84, 255} : Color{140, 106, 50, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? WHITE : kOroClaro);
                ct = Color{34, 24, 8, 255};
            }
            else if (idBot[b] == kMejorar)
            {
                // Mejorar version: azul con borde dorado, para distinguirlo de los demas.
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{70, 104, 190, 255} : Color{44, 70, 150, 255}, foco ? Color{30, 48, 110, 255} : Color{20, 32, 80, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? kOroClaro : kOro);
                ct = foco ? WHITE : kOroClaro;
            }
            else
            {
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{52, 62, 116, 255} : Color{28, 34, 72, 255}, Color{14, 18, 42, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? kOroClaro : kOroOscuro);
                ct = foco ? kOroClaro : kTextoClaro;
            }
            if (foco)
                DrawRectangleLinesEx(Rectangle{r.x - 4.0f, r.y - 4.0f, r.width + 8.0f, r.height + 8.0f}, 1.0f, conAlfa(kOro, 150));
            botonTexto(nombre, r, ct, 25.0f);
        }

        // Desplegable abierto, por encima de todo
        if (st.abierto >= 0)
        {
            const Fila &f = F(st.abierto);
            const Rectangle rl = rLista(st.abierto);
            DrawRectangleRec(Rectangle{rl.x + 4.0f, rl.y + 5.0f, rl.width, rl.height}, Color{0, 0, 0, 120});
            DrawRectangleRec(rl, Color{14, 18, 44, 252});
            DrawRectangleLinesEx(rl, 1.0f, kOro);
            for (int k = 0; k < static_cast<int>(f.nombres.size()); ++k)
            {
                const Rectangle ri{rl.x + 3.0f, rl.y + 3.0f + static_cast<float>(k) * kItem, rl.width - 6.0f, kItem};
                if (k == st.resaltado)
                    DrawRectangleGradientH(static_cast<int>(ri.x), static_cast<int>(ri.y), static_cast<int>(ri.width), static_cast<int>(ri.height), conAlfa(kOro, 110), conAlfa(kOro, 40));
                if (k == *f.valor)
                    rombo(ri.x + 13.0f, ri.y + ri.height * 0.5f, 5.0f, kOroClaro);
                tx(g_fTexto, tr(f.nombres[static_cast<size_t>(k)]), ri.x + 28.0f, ri.y + (kItem - tamValor) * 0.5f, tamValor,
                   k == f.bloqueado ? Color{118, 122, 144, 255} : k == st.resaltado ? WHITE : kTextoClaro);
            }
        }
        rlPopMatrix();
        sinCaras(false);
        return res;
    }

    // ------------------------------------------------------------------------------------------ configurar mando
    // Submenu del lanzador y del menu de la partida: que boton o eje del mando y que tecla hace cada accion del mando
    // de PS2, mas el boton que abre el menu de opciones y la zona muerta de los sticks. La tabla vive en ps2_pad.cpp
    // (sfn_controller.h) y se guarda en controller.ini.
    const Texto2 kNombreAccion[kSfnAcciones] = {
        {"Select", "Select"}, {"L3", "L3"}, {"R3", "R3"}, {"Start", "Start"},
        {"Cruceta arriba", "D-pad up"}, {"Cruceta derecha", "D-pad right"}, {"Cruceta abajo", "D-pad down"}, {"Cruceta izquierda", "D-pad left"},
        {"L2", "L2"}, {"R2", "R2"}, {"L1", "L1"}, {"R1", "R1"},
        {"Triángulo", "Triangle"}, {"Círculo", "Circle"}, {"Cruz", "Cross"}, {"Cuadrado", "Square"},
        {"Stick izq. izquierda", "L stick left"}, {"Stick izq. abajo", "L stick down"}, {"Stick izq. derecha", "L stick right"}, {"Stick izq. arriba", "L stick up"},
        {"Stick der. izquierda", "R stick left"}, {"Stick der. abajo", "R stick down"}, {"Stick der. derecha", "R stick right"}, {"Stick der. arriba", "R stick up"},
        {"Menú de opciones", "Options menu"}};
    // Accion de cada fila de las dos columnas del submenu (-1: hueco).
    constexpr int kMandoFilas = 13;
    const int kColIzq[kMandoFilas] = {4, 6, 7, 5, 14, 13, 15, 12, 10, 11, 8, 9, 1};
    const int kColDer[kMandoFilas] = {2, 3, 0, 19, 17, 16, 18, 23, 21, 20, 22, kSfnAccionMenu, -1};

    // Nombre de un boton o medio eje del mando (codigos de sfn_controller.h). Los botones se nombran por su sitio en un
    // mando de Xbox y en uno de PlayStation, que es como los numera raylib sea cual sea el mando.
    std::string nombreCodigo(int cod)
    {
        switch (cod)
        {
        case GAMEPAD_BUTTON_LEFT_FACE_UP: return tr("Cruceta arriba", "D-pad up");
        case GAMEPAD_BUTTON_LEFT_FACE_RIGHT: return tr("Cruceta derecha", "D-pad right");
        case GAMEPAD_BUTTON_LEFT_FACE_DOWN: return tr("Cruceta abajo", "D-pad down");
        case GAMEPAD_BUTTON_LEFT_FACE_LEFT: return tr("Cruceta izquierda", "D-pad left");
        case GAMEPAD_BUTTON_RIGHT_FACE_UP: return tr("Y / Triángulo", "Y / Triangle");
        case GAMEPAD_BUTTON_RIGHT_FACE_RIGHT: return tr("B / Círculo", "B / Circle");
        case GAMEPAD_BUTTON_RIGHT_FACE_DOWN: return tr("A / Cruz", "A / Cross");
        case GAMEPAD_BUTTON_RIGHT_FACE_LEFT: return tr("X / Cuadrado", "X / Square");
        case GAMEPAD_BUTTON_LEFT_TRIGGER_1: return "LB / L1";
        case GAMEPAD_BUTTON_LEFT_TRIGGER_2: return "LT / L2";
        case GAMEPAD_BUTTON_RIGHT_TRIGGER_1: return "RB / R1";
        case GAMEPAD_BUTTON_RIGHT_TRIGGER_2: return "RT / R2";
        case GAMEPAD_BUTTON_MIDDLE_LEFT: return "Back / Select";
        case GAMEPAD_BUTTON_MIDDLE: return tr("Central (Guide / PS)", "Middle (Guide / PS)");
        case GAMEPAD_BUTTON_MIDDLE_RIGHT: return "Start";
        case GAMEPAD_BUTTON_LEFT_THUMB: return tr("Clic stick izq. (L3)", "L stick click (L3)");
        case GAMEPAD_BUTTON_RIGHT_THUMB: return tr("Clic stick der. (R3)", "R stick click (R3)");
        case kSfnMandoCombo: return "Start + Select";
        default: break;
        }
        if (cod >= kSfnMandoEje && cod < kSfnMandoEje + 8)
        {
            static const Texto2 d[8] = {{"Stick izq. izquierda", "L stick left"}, {"Stick izq. derecha", "L stick right"}, {"Stick izq. arriba", "L stick up"}, {"Stick izq. abajo", "L stick down"},
                                        {"Stick der. izquierda", "R stick left"}, {"Stick der. derecha", "R stick right"}, {"Stick der. arriba", "R stick up"}, {"Stick der. abajo", "R stick down"}};
            return tr(d[cod - kSfnMandoEje]);
        }
        if (cod >= 1)
            return std::string(tr("Botón ", "Button ")) + std::to_string(cod);
        return tr("(sin asignar)", "(unassigned)");
    }

    std::string nombreTecla(int k)
    {
        if ((k >= KEY_A && k <= KEY_Z) || (k >= KEY_ZERO && k <= KEY_NINE))
            return std::string(1, static_cast<char>(k));
        if (k >= KEY_F1 && k <= KEY_F12)
            return "F" + std::to_string(k - KEY_F1 + 1);
        if (k >= KEY_KP_0 && k <= KEY_KP_9)
            return "Num " + std::to_string(k - KEY_KP_0);
        switch (k)
        {
        case KEY_SPACE: return tr("Espacio", "Space");
        case KEY_ENTER: return tr("Intro", "Enter");
        case KEY_TAB: return "Tab";
        case KEY_ESCAPE: return "Esc";
        case KEY_BACKSPACE: return tr("Retroceso", "Backspace");
        case KEY_INSERT: return "Insert";
        case KEY_DELETE: return tr("Supr", "Delete");
        case KEY_RIGHT: return tr("Flecha derecha", "Right arrow");
        case KEY_LEFT: return tr("Flecha izquierda", "Left arrow");
        case KEY_DOWN: return tr("Flecha abajo", "Down arrow");
        case KEY_UP: return tr("Flecha arriba", "Up arrow");
        case KEY_PAGE_UP: return tr("Re Pág", "Page Up");
        case KEY_PAGE_DOWN: return tr("Av Pág", "Page Down");
        case KEY_HOME: return tr("Inicio", "Home");
        case KEY_END: return tr("Fin", "End");
        case KEY_CAPS_LOCK: return tr("Bloq Mayús", "Caps Lock");
        case KEY_LEFT_SHIFT: return tr("Mayús izq.", "L Shift");
        case KEY_RIGHT_SHIFT: return tr("Mayús der.", "R Shift");
        case KEY_LEFT_CONTROL: return tr("Ctrl izq.", "L Ctrl");
        case KEY_RIGHT_CONTROL: return tr("Ctrl der.", "R Ctrl");
        case KEY_LEFT_ALT: return tr("Alt izq.", "L Alt");
        case KEY_RIGHT_ALT: return tr("Alt der.", "R Alt");
        case KEY_KP_DECIMAL: return "Num .";
        case KEY_KP_DIVIDE: return "Num /";
        case KEY_KP_MULTIPLY: return "Num *";
        case KEY_KP_SUBTRACT: return "Num -";
        case KEY_KP_ADD: return "Num +";
        case KEY_KP_ENTER: return tr("Num Intro", "Num Enter");
        default: break;
        }
        if (k > 32 && k < 127) // signos, con el nombre que tienen en un teclado americano
            return std::string(1, static_cast<char>(k));
        return std::string(tr("Tecla ", "Key ")) + std::to_string(k);
    }

    std::string nombreTeclas(int accion)
    {
        if (accion == kSfnAccionMenu)
            return "F1";
        const SfnMando &md = sfnMando();
        std::string t;
        for (int i = 0; i < 2; ++i)
            if (md.tecla[accion][i] > 0)
                t += (t.empty() ? "" : " / ") + nombreTecla(md.tecla[accion][i]);
        return t.empty() ? std::string(tr("(sin asignar)", "(unassigned)")) : t;
    }

    void guardarMando()
    {
        if (!g_opcionesPrueba)
            sfnMandoGuardar();
    }

    void avisar(EstadoMenu &st, const std::string &t)
    {
        st.aviso = t;
        st.avisoT = GetTime();
    }

    std::string entreComillas(int accion) { return std::string("«") + tr(kNombreAccion[accion]) + "»"; }

    // Da a la accion un boton o eje del mando. Si ya lo tenia otra accion, esta se queda con el que tenia la primera
    // (se intercambian).
    void asignarBoton(EstadoMenu &st, int a, int cod)
    {
        SfnMando &md = sfnMando();
        const int antes = md.boton[a];
        int otra = -1;
        for (int b = 0; b < kSfnAcciones; ++b)
            if (b != a && md.boton[b] == cod)
            {
                otra = b;
                md.boton[b] = antes == kSfnMandoCombo ? kSfnMandoNada : antes; // Start + Select solo vale para el menu
            }
        md.boton[a] = cod;
        std::string t = entreComillas(a) + ": " + nombreCodigo(cod) + ".";
        if (otra >= 0 && md.boton[otra] == kSfnMandoNada)
            t += std::string(tr("  Lo tenía ", "  It belonged to ")) + entreComillas(otra) + tr(", que se queda sin asignar.", ", which is now unassigned.");
        else if (otra >= 0)
            t += std::string(tr("  Intercambiado con ", "  Swapped with ")) + entreComillas(otra) + tr(", que pasa a ", ", which now uses ") + nombreCodigo(md.boton[otra]) + ".";
        avisar(st, t);
    }

    // Lo mismo con una tecla. La accion se queda con esa tecla sola.
    void asignarTecla(EstadoMenu &st, int a, int k)
    {
        SfnMando &md = sfnMando();
        const int antes = (md.tecla[a][0] == k) ? md.tecla[a][1] : md.tecla[a][0];
        int otra = -1;
        for (int b = 0; b < kSfnAccionMenu; ++b)
        {
            if (b == a)
                continue;
            for (int i = 0; i < 2; ++i)
                if (md.tecla[b][i] == k)
                {
                    otra = b;
                    md.tecla[b][i] = antes;
                }
            if (md.tecla[b][0] == 0 || md.tecla[b][0] == md.tecla[b][1])
            {
                md.tecla[b][0] = md.tecla[b][1];
                md.tecla[b][1] = 0;
            }
        }
        md.tecla[a][0] = k;
        md.tecla[a][1] = 0;
        std::string t = entreComillas(a) + ": " + nombreTecla(k) + ".";
        if (otra >= 0 && antes == 0)
            t += std::string(tr("  La tenía ", "  It belonged to ")) + entreComillas(otra) + tr(", que la pierde.", ", which loses it.");
        else if (otra >= 0)
            t += std::string(tr("  Intercambiada con ", "  Swapped with ")) + entreComillas(otra) + tr(", que pasa a ", ", which now uses ") + nombreTeclas(otra) + ".";
        avisar(st, t);
    }

    // Texto que se encoge si no cabe en el ancho dado.
    void txAjustado(const Font &f, const char *t, float x, float y, float tam, float ancho, Color c)
    {
        const float w = anchoTx(f, t, tam);
        if (w > ancho)
        {
            y += tam * (1.0f - ancho / w) * 0.5f;
            tam *= ancho / w;
        }
        tx(f, t, x, y, tam, c);
    }

    // Simbolo de los cuatro botones de la derecha del mando de PS2 (la letra del menu no los trae).
    void simboloBoton(int accion, float cx, float cy)
    {
        const float r = 6.0f;
        switch (accion)
        {
        case 14: // cruz
            DrawLineEx(Vector2{cx - r, cy - r}, Vector2{cx + r, cy + r}, 2.0f, Color{124, 178, 232, 255});
            DrawLineEx(Vector2{cx - r, cy + r}, Vector2{cx + r, cy - r}, 2.0f, Color{124, 178, 232, 255});
            break;
        case 13: // circulo
            DrawRing(Vector2{cx, cy}, r - 1.5f, r + 0.5f, 0.0f, 360.0f, 28, Color{240, 110, 110, 255});
            break;
        case 15: // cuadrado
            DrawRectangleLinesEx(Rectangle{cx - r, cy - r, 2.0f * r, 2.0f * r}, 2.0f, Color{226, 150, 214, 255});
            break;
        case 12: // triangulo
        {
            const Vector2 a{cx, cy - r - 0.5f}, b{cx - r - 0.5f, cy + r - 0.5f}, c{cx + r + 0.5f, cy + r - 0.5f};
            const Color v{90, 214, 164, 255};
            DrawLineEx(a, b, 2.0f, v);
            DrawLineEx(b, c, 2.0f, v);
            DrawLineEx(c, a, 2.0f, v);
            break;
        }
        default: break;
        }
    }

    // Dibuja y procesa el submenu. Devuelve kVolver cuando hay que regresar al menu anterior.
    Boton menuMando(const Entrada &en, float W, float H, bool enPartida, EstadoMenu &st)
    {
        cargarFuentes();
        SfnMando &md = sfnMando();
        constexpr float kW = 1152.0f, kFila = 29.0f, yCab = 124.0f, yFilas = 148.0f;
        constexpr double kEspera = 8.0; // segundos que se espera un boton o una tecla
        const float xPanel = 40.0f, wPanel = kW - 2.0f * xPanel;
        const float yZona = yFilas + kMandoFilas * kFila + 6.0f, yAyuda = yZona + 48.0f, yBot = yAyuda + 64.0f, kH = yBot + 46.0f + 30.0f;
        const float s = std::min(W / kW, H / kH) * (enPartida ? 0.97f : 1.0f);
        const float ox = (W - kW * s) * 0.5f, oy = (H - kH * s) * 0.5f;
        const Vector2 m{(en.raton.x - ox) / s, (en.raton.y - oy) / s};
        auto xCol = [&](int col) { return xPanel + 12.0f + static_cast<float>(col) * 532.0f; };
        auto rCelda = [&](int f, int k)
        {
            const float x0 = xCol(k >> 1), y0 = yFilas + static_cast<float>(f) * kFila + 3.0f;
            return (k & 1) ? Rectangle{x0 + 356.0f, y0, 160.0f, kFila - 6.0f} : Rectangle{x0 + 172.0f, y0, 178.0f, kFila - 6.0f};
        };
        auto accion = [](int f, int k) { return (k >> 1) ? kColDer[f] : kColIzq[f]; };
        const Rectangle rZona{xPanel + 10.0f, yZona, wPanel - 20.0f, 32.0f};
        const float xDesl = xPanel + 330.0f, wDesl = 440.0f;
        const float wBot = 400.0f;
        const Rectangle rBot[2] = {Rectangle{kW * 0.5f - wBot - 12.0f, yBot, wBot, 46.0f}, Rectangle{kW * 0.5f + 12.0f, yBot, wBot, 46.0f}};
        const double ahora = GetTime();
        int nMandos = 0;
        const char *nombreMando = "";
        for (int g = 3; g >= 0; --g)
            if (IsGamepadAvailable(g))
            {
                ++nMandos;
                nombreMando = GetGamepadName(g);
            }

        // ---- entrada
        Boton res = kNinguno;
        bool cambio = false;
        if (st.captura >= 0)
        {
            const int a = st.captura;
            if (IsKeyPressed(KEY_ESCAPE) || ahora - st.capturaT0 > kEspera)
            {
                st.captura = -1;
                avisar(st, tr("Cancelado: no se ha cambiado nada.", "Cancelled: nothing was changed."));
            }
            else if (st.capturaTipo == 0)
            {
                const int cod = sfnMandoCapturar(false);
                if (cod != kSfnMandoNada)
                {
                    asignarBoton(st, a, cod);
                    st.captura = -1;
                    cambio = true;
                }
            }
            else
                for (int k = 32; k <= 348; ++k) // F1 (menu) y F11 (pantalla completa) no se pueden asignar
                    if (IsKeyPressed(k) && k != KEY_F1 && k != KEY_F11)
                    {
                        asignarTecla(st, a, k);
                        st.captura = -1;
                        cambio = true;
                        break;
                    }
        }
        else
        {
            auto empezar = [&](int a, int tipo)
            {
                if (a == kSfnAccionMenu && tipo == 1)
                {
                    avisar(st, tr("Con el teclado el menú se abre siempre con F1. Aquí se elige solo el botón del mando.",
                                  "On the keyboard the menu always opens with F1. Only the controller button can be chosen here."));
                    return;
                }
                st.captura = a;
                st.capturaTipo = tipo;
                st.capturaT0 = ahora;
                if (tipo == 0)
                    sfnMandoCapturar(true);
            };
            auto pulsarBoton = [&](int b)
            {
                if (b == 1)
                {
                    res = kVolver;
                    return;
                }
                sfnMandoPorDefecto(md);
                cambio = true;
                avisar(st, tr("Mando y teclado restablecidos a los valores por defecto.", "Controller and keyboard restored to defaults."));
            };
            int zona = md.zonaMuerta;
            if (en.dv)
                st.mf = (st.mf + en.dv + kMandoFilas + 2) % (kMandoFilas + 2);
            if (st.mf < kMandoFilas)
            {
                if (en.dh)
                    st.mk = (st.mk + en.dh + 4) % 4;
                st.mk = std::clamp(st.mk, 0, 3);
                if (accion(st.mf, st.mk) < 0) // el hueco de la segunda columna
                    st.mk = en.dh > 0 ? 0 : (en.dh < 0 ? 1 : (st.mk & 1));
            }
            else if (st.mf == kMandoFilas && en.dh)
                zona = std::clamp(zona + en.dh * 5, 0, 50);
            else if (en.dh)
                st.mb ^= 1;
            // Raton
            for (int f = 0; f < kMandoFilas && !st.arrastraZona; ++f)
                for (int k = 0; k < 4; ++k)
                {
                    if (accion(f, k) < 0 || !CheckCollisionPointRec(m, rCelda(f, k)))
                        continue;
                    if (en.ratonMovido || en.clic)
                    {
                        st.mf = f;
                        st.mk = k;
                    }
                    if (en.clic)
                        empezar(accion(f, k), k & 1);
                }
            if (CheckCollisionPointRec(m, rZona) && !st.arrastraZona)
            {
                if (en.ratonMovido)
                    st.mf = kMandoFilas;
                if (en.clic && m.x >= xDesl - 12.0f)
                {
                    st.mf = kMandoFilas;
                    st.arrastraZona = true;
                }
            }
            if (st.arrastraZona)
            {
                if (!en.ratonAbajo)
                    st.arrastraZona = false;
                else
                    zona = static_cast<int>(std::lround(std::clamp((m.x - xDesl) / wDesl, 0.0f, 1.0f) * 10.0f)) * 5;
            }
            for (int b = 0; b < 2 && !st.arrastraZona; ++b)
                if (CheckCollisionPointRec(m, rBot[b]))
                {
                    if (en.ratonMovido || en.clic)
                    {
                        st.mf = kMandoFilas + 1;
                        st.mb = b;
                    }
                    if (en.clic)
                        pulsarBoton(b);
                }
            // Teclado y mando
            if (st.mf < kMandoFilas)
            {
                const int a = accion(st.mf, st.mk), tipo = st.mk & 1;
                if (en.aceptar && st.captura < 0)
                    empezar(a, tipo);
                else if ((IsKeyPressed(KEY_DELETE) || IsKeyPressed(KEY_BACKSPACE)) && !(a == kSfnAccionMenu && tipo == 1))
                {
                    if (tipo == 0)
                        md.boton[a] = kSfnMandoNada;
                    else
                        md.tecla[a][0] = md.tecla[a][1] = 0;
                    cambio = true;
                    avisar(st, entreComillas(a) + tr(tipo == 0 ? ": sin botón del mando." : ": sin tecla.", tipo == 0 ? ": no controller button." : ": no key."));
                }
            }
            else if (st.mf == kMandoFilas + 1 && en.aceptar && res == kNinguno)
                pulsarBoton(st.mb);
            if (en.cancelar)
                res = kVolver;
            if (zona != md.zonaMuerta)
            {
                md.zonaMuerta = zona;
                cambio = true;
            }
        }
        if (cambio)
            guardarMando();

        // ---- dibujo
        sinCaras(true);
        rlPushMatrix();
        rlTranslatef(ox, oy, 0.0f);
        rlScalef(s, s, 1.0f);
        if (enPartida)
        {
            DrawRectangleGradientV(0, 0, static_cast<int>(kW), static_cast<int>(kH), Color{16, 24, 58, 244}, Color{5, 6, 18, 244});
            DrawCircleGradient(static_cast<int>(kW * 0.5f), 30, 520.0f, Color{70, 96, 190, 60}, Color{0, 0, 0, 0});
        }
        marco(Rectangle{10.0f, 10.0f, kW - 20.0f, kH - 20.0f});

        // Titulo y mando detectado
        const char *titulo = tr("CONFIGURAR MANDO", "CONTROLLER SETUP");
        const float tamT = 42.0f, espT = 6.0f, wT = anchoTx(g_fTitulo, titulo, tamT, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f + 2.0f, 30.0f, tamT, Color{0, 0, 0, 170}, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 27.0f, tamT, kOro, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 26.0f, tamT, conAlfa(kOroClaro, 150), espT);
        const int yl = 78;
        DrawRectangleGradientH(static_cast<int>(kW * 0.5f) - 300, yl, 282, 2, conAlfa(kOro, 0), kOro);
        DrawRectangleGradientH(static_cast<int>(kW * 0.5f) + 18, yl, 282, 2, kOro, conAlfa(kOro, 0));
        rombo(kW * 0.5f, static_cast<float>(yl) + 1.0f, 7.0f, kOro);
        rombo(kW * 0.5f, static_cast<float>(yl) + 1.0f, 3.0f, Color{40, 30, 14, 255});
        std::string sub;
        if (nMandos == 0)
            sub = tr("No se detecta ningún mando  ·  el teclado se puede configurar igualmente", "No controller detected  ·  the keyboard can still be set up");
        else
        {
            sub = std::string(tr("Mando detectado: ", "Controller detected: ")) + std::string(nombreMando).substr(0, 60);
            if (nMandos > 1)
                sub += std::string(tr("  ·  y ", "  ·  and ")) + std::to_string(nMandos - 1) + tr(" más (vale cualquiera)", " more (any of them works)");
        }
        txAjustado(g_fTexto, sub.c_str(), std::max(xPanel, (kW - anchoTx(g_fTexto, sub.c_str(), 17.0f)) * 0.5f), 92.0f, 17.0f, wPanel, nMandos ? kTextoClaro : kTextoGris);

        // Panel con las dos columnas de acciones
        const Rectangle panel{xPanel, yCab - 8.0f, wPanel, yZona + 32.0f + 8.0f - (yCab - 8.0f)};
        DrawRectangleRec(panel, Color{6, 9, 28, 175});
        DrawRectangleLinesEx(panel, 1.0f, conAlfa(kOroOscuro, 190));
        DrawRectangleRec(Rectangle{xCol(1) - 9.0f, yCab, 1.0f, yZona - yCab - 6.0f}, conAlfa(kOroOscuro, 150));
        for (int col = 0; col < 2; ++col)
        {
            const float x0 = xCol(col);
            tx(g_fTitulo, tr("ACCIÓN", "ACTION"), x0 + 10.0f, yCab, 14.0f, kOro, 2.0f);
            tx(g_fTitulo, tr("MANDO", "CONTROLLER"), x0 + 174.0f, yCab, 14.0f, kOro, 2.0f);
            tx(g_fTitulo, tr("TECLADO", "KEYBOARD"), x0 + 358.0f, yCab, 14.0f, kOro, 2.0f);
            DrawRectangleGradientH(static_cast<int>(x0 + 6.0f), static_cast<int>(yCab + 19.0f), 512, 1, conAlfa(kOro, 150), conAlfa(kOro, 20));
        }
        for (int f = 0; f < kMandoFilas; ++f)
            for (int col = 0; col < 2; ++col)
            {
                const int a = accion(f, col * 2);
                if (a < 0)
                    continue;
                const float x0 = xCol(col), y0 = yFilas + static_cast<float>(f) * kFila;
                const bool focoFila = st.mf == f && (st.mk >> 1) == col;
                if (focoFila)
                    DrawRectangleGradientH(static_cast<int>(x0), static_cast<int>(y0 + 1.0f), 520, static_cast<int>(kFila - 2.0f), conAlfa(kOro, 52), conAlfa(kOro, 8));
                const bool conSimbolo = a >= 12 && a <= 15;
                if (conSimbolo)
                    simboloBoton(a, x0 + 17.0f, y0 + kFila * 0.5f);
                txAjustado(g_fTexto, tr(kNombreAccion[a]), x0 + (conSimbolo ? 32.0f : 10.0f), y0 + 5.0f, 18.0f, conSimbolo ? 134.0f : 156.0f, focoFila ? WHITE : kTextoClaro);
                for (int tipo = 0; tipo < 2; ++tipo)
                {
                    const Rectangle rc = rCelda(f, col * 2 + tipo);
                    const bool foco = focoFila && (st.mk & 1) == tipo, esperando = st.captura == a && st.capturaTipo == tipo;
                    const bool encima = st.captura < 0 && CheckCollisionPointRec(m, rc);
                    const bool fija = a == kSfnAccionMenu && tipo == 1;
                    const bool vacia = tipo == 0 ? md.boton[a] == kSfnMandoNada : (!fija && md.tecla[a][0] == 0);
                    DrawRectangleGradientV(static_cast<int>(rc.x), static_cast<int>(rc.y), static_cast<int>(rc.width), static_cast<int>(rc.height),
                                           esperando ? Color{96, 76, 30, 255} : (encima ? Color{44, 54, 104, 255} : Color{30, 38, 80, 255}), Color{16, 20, 48, 255});
                    DrawRectangleLinesEx(rc, 1.0f, (foco || esperando) ? kOro : Color{84, 94, 146, 255});
                    const std::string v = esperando ? std::string("...") : (tipo == 0 ? nombreCodigo(md.boton[a]) : nombreTeclas(a));
                    txAjustado(g_fTexto, v.c_str(), rc.x + 9.0f, rc.y + 3.0f, 17.5f, rc.width - 16.0f, (vacia || fija) ? kTextoGris : WHITE);
                }
            }

        // Zona muerta de los sticks
        {
            const bool foco = st.mf == kMandoFilas;
            if (foco)
                DrawRectangleGradientH(static_cast<int>(rZona.x), static_cast<int>(rZona.y + 1.0f), static_cast<int>(rZona.width), static_cast<int>(rZona.height - 2.0f), conAlfa(kOro, 52), conAlfa(kOro, 8));
            DrawRectangleRec(Rectangle{xPanel + 10.0f, yZona - 3.0f, wPanel - 20.0f, 1.0f}, conAlfa(kOroOscuro, 150));
            tx(g_fTexto, tr("Zona muerta de los sticks", "Stick dead zone"), xPanel + 22.0f, yZona + 6.0f, 19.0f, foco ? WHITE : kTextoClaro);
            const float yc = yZona + 16.0f, p = static_cast<float>(std::clamp(md.zonaMuerta, 0, 50)) / 50.0f;
            DrawRectangleRec(Rectangle{xDesl, yc - 3.0f, wDesl, 6.0f}, Color{24, 30, 64, 255});
            DrawRectangleLinesEx(Rectangle{xDesl, yc - 3.0f, wDesl, 6.0f}, 1.0f, Color{84, 94, 146, 255});
            DrawRectangleRec(Rectangle{xDesl + 1.0f, yc - 2.0f, (wDesl - 2.0f) * p, 4.0f}, foco ? kOro : kOroOscuro);
            rombo(xDesl + wDesl * p, yc, 9.0f, Color{10, 12, 30, 255});
            rombo(xDesl + wDesl * p, yc, 7.0f, foco || st.arrastraZona ? kOroClaro : kOro);
            char v[16];
            std::snprintf(v, sizeof v, "%d %%", md.zonaMuerta);
            tx(g_fTexto, v, xDesl + wDesl + 26.0f, yZona + 6.0f, 19.0f, WHITE);
        }

        // Aviso de la ultima asignacion o ayuda de lo que tiene el foco
        const bool hayAviso = ahora - st.avisoT < 7.0 && !st.aviso.empty();
        std::string ayuda;
        if (hayAviso)
            ayuda = st.aviso;
        else if (st.mf < kMandoFilas && (st.mk & 1) == 0)
            ayuda = tr("Intro, clic o botón A/Cruz: elegir el botón o el eje del mando para esta acción. Si ya lo tenía otra acción, se intercambian. Supr: dejarla sin botón.",
                       "Enter, click or A/Cross button: choose the controller button or axis for this action. If another action had it, they are swapped. Delete: leave it unassigned.");
        else if (st.mf < kMandoFilas)
            ayuda = tr("Intro, clic o botón A/Cruz: elegir la tecla para esta acción. Si ya la tenía otra acción, se intercambian. Supr: dejarla sin tecla.",
                       "Enter, click or A/Cross button: choose the key for this action. If another action had it, they are swapped. Delete: leave it without a key.");
        else if (st.mf == kMandoFilas)
            ayuda = tr("Cuánto hay que mover un stick para que cuente. Súbela si el personaje o la cámara se mueven solos; bájala si el stick tarda en responder.",
                       "How far a stick must move before it counts. Raise it if the character or camera drift on their own; lower it if the stick feels slow to respond.");
        else if (st.mb == 0)
            ayuda = tr("Vuelve a la asignación original del mando y del teclado, y a la zona muerta del 15 %.", "Restores the original controller and keyboard layout, and the 15 % dead zone.");
        else
            ayuda = tr("Vale cualquier mando conectado, a la vez que el teclado. Los cambios se aplican al momento y se guardan en el fichero controller.ini.",
                       "Any connected controller works, together with the keyboard. Changes apply at once and are saved to the file controller.ini.");
        const std::vector<std::string> lineas = partirLineas(g_fTexto, ayuda.c_str(), 16.5f, wPanel - 60.0f);
        for (size_t i = 0; i < lineas.size() && i < 3; ++i)
            tx(g_fTexto, lineas[i].c_str(), (kW - anchoTx(g_fTexto, lineas[i].c_str(), 16.5f)) * 0.5f, yAyuda + static_cast<float>(i) * 19.0f, 16.5f, hayAviso ? kOroClaro : kTextoGris);

        // Botones
        const char *nombresBot[2] = {tr("RESTABLECER VALORES POR DEFECTO", "RESTORE DEFAULTS"), tr("VOLVER", "BACK")};
        for (int b = 0; b < 2; ++b)
        {
            const Rectangle r = rBot[b];
            const bool foco = st.mf == kMandoFilas + 1 && st.mb == b;
            const int x = static_cast<int>(r.x), yb = static_cast<int>(r.y), w = static_cast<int>(r.width), h = static_cast<int>(r.height);
            Color ct;
            if (b == 1)
            {
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{255, 238, 180, 255} : Color{206, 172, 98, 255}, foco ? Color{214, 170, 84, 255} : Color{140, 106, 50, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? WHITE : kOroClaro);
                ct = Color{34, 24, 8, 255};
            }
            else
            {
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{52, 62, 116, 255} : Color{28, 34, 72, 255}, Color{14, 18, 42, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? kOroClaro : kOroOscuro);
                ct = foco ? kOroClaro : kTextoClaro;
            }
            if (foco)
                DrawRectangleLinesEx(Rectangle{r.x - 4.0f, r.y - 4.0f, r.width + 8.0f, r.height + 8.0f}, 1.0f, conAlfa(kOro, 150));
            botonTexto(nombresBot[b], r, ct);
        }

        // Espera de un boton o una tecla, por encima de todo
        if (st.captura >= 0)
        {
            DrawRectangleRec(Rectangle{12.0f, 12.0f, kW - 24.0f, kH - 24.0f}, Color{0, 0, 8, 170});
            const Rectangle c{kW * 0.5f - 350.0f, kH * 0.5f - 96.0f, 700.0f, 192.0f};
            DrawRectangleRec(Rectangle{c.x + 5.0f, c.y + 6.0f, c.width, c.height}, Color{0, 0, 0, 130});
            DrawRectangleGradientV(static_cast<int>(c.x), static_cast<int>(c.y), static_cast<int>(c.width), static_cast<int>(c.height), Color{22, 30, 70, 255}, Color{8, 10, 28, 255});
            marco(c);
            auto centrado = [&](const Font &f, const char *t, float y, float tam, Color col, float esp = 0.0f)
            {
                float k = 1.0f;
                const float w = anchoTx(f, t, tam, esp);
                if (w > c.width - 40.0f)
                    k = (c.width - 40.0f) / w;
                tx(f, t, kW * 0.5f - w * k * 0.5f, y, tam * k, col, esp * k);
            };
            centrado(g_fTexto, st.capturaTipo == 0 ? tr("Pulsa el botón o mueve el stick del mando que quieras para", "Press the controller button or move the stick you want for")
                                                   : tr("Pulsa la tecla que quieras para", "Press the key you want for"),
                     c.y + 28.0f, 21.0f, kTextoClaro);
            centrado(g_fTitulo, tr(kNombreAccion[st.captura]), c.y + 68.0f, 34.0f, kOroClaro, 3.0f);
            char pie[160];
            std::snprintf(pie, sizeof pie, tr("Esc: cancelar  ·  se cancela solo en %d s", "Esc: cancel  ·  cancels by itself in %d s"),
                          std::max(0, static_cast<int>(std::ceil(kEspera - (ahora - st.capturaT0)))));
            centrado(g_fTexto, pie, c.y + 126.0f, 17.0f, kTextoGris);
            if (st.capturaTipo == 0 && nMandos == 0)
                centrado(g_fTexto, tr("No se detecta ningún mando: conéctalo y vuelve a intentarlo.", "No controller detected: plug it in and try again."), c.y + 152.0f, 17.0f, Color{240, 150, 120, 255});
        }
        rlPopMatrix();
        sinCaras(false);
        return res;
    }


    // ------------------------------------------------------------------------------------------ mejorar version
    // SFN (23-11): pantalla del lanzador para crear, paso a paso y a partir del disco del jugador, las texturas HD y los
    // videos a 1080p, e instalar los subtitulos. Cada paso es tools\upgrade.ps1 sin ventana (sfn_gamedata.cpp):
    // todo se ve aqui, con su barra, tiempo y las ultimas lineas de su registro; tambien lo instalado, lo que falta para poder hacer cada paso y el avance del que esta en
    // marcha. Nada del juego se descarga: todo sale de game\.
    SfnMejoraInstalado g_inst;
    bool g_instDatos = false;
    int g_mejUltimoPaso = -1, g_mejUltimoFin = 0;
    bool g_mejEnCursoAntes = false;
    std::string g_mejError;

    struct BotonMejora
    {
        int paso;     // kSfnPaso*, o -1: volver
        int modo;     // texturas: kSfnTex*; voces: 1 = carpeta
        Rectangle r;
    };

    Boton menuMejorar(const Entrada &en, float W, float H, bool enPartida, EstadoMenu &st)
    {
        cargarFuentes();
        const SfnMejoraEstado est = sfnMejoraEstado();
        const double ahora = GetTime();
        if (st.instaladoT < 0.0 || (est.enCurso && ahora - st.instaladoT > 3.0) || (g_mejEnCursoAntes && !est.enCurso))
        {
            g_inst = sfnMejoraInstalado();
            g_instDatos = sfnDatosListos(0);
            st.instaladoT = ahora;
        }
        if (g_mejEnCursoAntes && !est.enCurso)
        {
            g_mejUltimoPaso = est.paso;
            g_mejUltimoFin = est.fin;
            // Paso terminado bien: se activa la opcion que usa lo creado.
            if (est.fin == 1 && est.paso != kSfnPasoHerramientas)
            {
                (est.paso == kSfnPasoTexturas ? g_op.texturas : est.paso == kSfnPasoVideos ? g_op.videosHd : est.paso == kSfnPasoVoces ? g_op.doblaje : g_op.subtitulos) = 1;
                sfnOpcionesGuardar();
            }
        }
        g_mejEnCursoAntes = est.enCurso;

        constexpr float kW = 1360.0f, yPasos = 138.0f, hPaso = 114.0f, sepPaso = 9.0f, hBot = 50.0f, hReg = 112.0f;
        const float yNota = yPasos + static_cast<float>(kSfnPasos) * (hPaso + sepPaso), yVolver = yNota + hReg + 14.0f, kH = yVolver + 58.0f + 34.0f;
        const float s = std::min(W / kW, H / kH);
        const float ox = (W - kW * s) * 0.5f, oy = (H - kH * s) * 0.5f;
        const Vector2 m{(en.raton.x - ox) / s, (en.raton.y - oy) / s};

        // Botones de cada paso (a la derecha de su tarjeta) y el de volver.
        std::vector<BotonMejora> bs;
        auto yP = [&](int p) { return yPasos + static_cast<float>(p) * (hPaso + sepPaso); };
        const float xBot = kW - 64.0f - 330.0f;
        for (int p = 0; p < kSfnPasos; ++p)
        {
            const float yb = yP(p) + (hPaso - hBot) * 0.5f;
            // Texturas: rapida o completa y, si ya hay un paquete, debajo reparar caras y fondos (27-12). Voces: copia
            // japonesa en ISO o en carpeta (modo 1).
            if (p == kSfnPasoTexturas && g_inst.texturas > 0 && !(est.enCurso && est.paso == p))
            {
                constexpr float hb = 44.0f, sep = 8.0f;
                const float y1 = yP(p) + (hPaso - 2.0f * hb - sep) * 0.5f;
                bs.push_back({p, kSfnTexRapida, Rectangle{xBot, y1, 160.0f, hb}});
                bs.push_back({p, kSfnTexCompleta, Rectangle{xBot + 170.0f, y1, 160.0f, hb}});
                bs.push_back({p, kSfnTexReparar, Rectangle{xBot, y1 + hb + sep, 330.0f, hb}});
            }
            else if ((p == kSfnPasoTexturas || p == kSfnPasoVoces) && !(est.enCurso && est.paso == p))
            {
                bs.push_back({p, 0, Rectangle{xBot, yb, 160.0f, hBot}});
                bs.push_back({p, 1, Rectangle{xBot + 170.0f, yb, 160.0f, hBot}});
            }
            else
                bs.push_back({p, 0, Rectangle{xBot, yb, 330.0f, hBot}});
        }
        bs.push_back({-1, 0, Rectangle{(kW - 340.0f) * 0.5f, yVolver, 340.0f, 58.0f}});
        const int nb = static_cast<int>(bs.size());
        st.ms = std::clamp(st.ms, 0, nb - 1);

        // Lo que impide hacer un paso ("" si se puede).
        auto falta = [&](int p) -> std::string
        {
            if (!g_inst.scripts)
                return tr("Falta la carpeta tools: vuelve a descomprimir toda la descarga.", "The tools folder is missing: unzip the whole download again.");
            if (est.enCurso && est.paso != p)
                return tr("Espera a que termine el paso en marcha.", "Wait for the running step to finish.");
            if ((p == kSfnPasoTexturas || p == kSfnPasoVideos || p == kSfnPasoVoces) && !g_instDatos)
                return tr("Antes elige la ISO y pulsa JUGAR una vez: así se preparan los datos del juego.",
                          "First choose the ISO and press PLAY once: that prepares the game data.");
            if ((p == kSfnPasoTexturas || p == kSfnPasoVideos) && !g_inst.herramientas)
                return tr("Antes instala las herramientas (paso 1).", "Install the tools first (step 1).");
            return {};
        };

        // ---- entrada
        Boton res = kNinguno;
        if (en.dv)
            st.ms = (st.ms + en.dv + nb) % nb;
        if (en.dh)
            st.ms = (st.ms + en.dh + nb) % nb;
        int pulsado = -1;
        for (int b = 0; b < nb; ++b)
        {
            const bool encima = CheckCollisionPointRec(m, bs[static_cast<size_t>(b)].r);
            if (encima && en.ratonMovido)
                st.ms = b;
            if ((encima && en.clic) || (st.ms == b && en.aceptar))
                pulsado = b;
        }
        if (en.cancelar)
            res = kVolver;
        if (pulsado >= 0)
        {
            const BotonMejora &b = bs[static_cast<size_t>(pulsado)];
            if (b.paso < 0)
                res = kVolver;
            else if (est.enCurso && est.paso == b.paso)
                sfnMejoraCancelar();
            else if (falta(b.paso).empty())
            {
                std::string origen;
                if (b.paso == kSfnPasoVoces)
                    origen = sfnElegirCopiaJaponesa(b.modo == 1, ingles()); // "" si se cancela: no se hace nada
                if (b.paso != kSfnPasoVoces || !origen.empty())
                {
                    g_mejError.clear();
                    g_mejUltimoPaso = -1;
                    if (!sfnMejoraIniciar(b.paso, b.modo, ingles(), g_mejError, origen))
                        g_mejUltimoPaso = b.paso;
                    else // mientras corre, el paso tiene un solo boton (cancelar): el foco se queda en el
                        st.ms = static_cast<int>(std::find_if(bs.begin(), bs.end(), [&](const BotonMejora &x) { return x.paso == b.paso; }) - bs.begin());
                }
            }
        }

        // ---- dibujo
        sinCaras(true);
        rlPushMatrix();
        rlTranslatef(ox, oy, 0.0f);
        rlScalef(s, s, 1.0f);
        if (enPartida)
            DrawRectangleGradientV(0, 0, static_cast<int>(kW), static_cast<int>(kH), Color{16, 24, 58, 244}, Color{5, 6, 18, 244});
        marco(Rectangle{10.0f, 10.0f, kW - 20.0f, kH - 20.0f});
        const char *titulo = tr("MEJORAR VERSIÓN", "UPGRADE VERSION");
        const float tamT = 52.0f, espT = 7.0f, wT = anchoTx(g_fTitulo, titulo, tamT, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f + 2.0f, 30.0f, tamT, Color{0, 0, 0, 170}, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 27.0f, tamT, kOro, espT);
        tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 26.0f, tamT, conAlfa(kOroClaro, 150), espT);
        const int yl = 90;
        DrawRectangleGradientH(static_cast<int>(kW * 0.5f) - 340, yl, 322, 2, conAlfa(kOro, 0), kOro);
        DrawRectangleGradientH(static_cast<int>(kW * 0.5f) + 18, yl, 322, 2, kOro, conAlfa(kOro, 0));
        rombo(kW * 0.5f, static_cast<float>(yl) + 1.0f, 8.0f, kOro);
        rombo(kW * 0.5f, static_cast<float>(yl) + 1.0f, 3.5f, Color{40, 30, 14, 255});
        const char *sub = tr("Versiones en alta definición hechas en este PC a partir de tu propio disco. No se descarga nada del juego.",
                             "High-definition versions made on this PC from your own disc. Nothing from the game is downloaded.");
        txAjustado(g_fTexto, sub, std::max(40.0f, (kW - anchoTx(g_fTexto, sub, 20.0f)) * 0.5f), 104.0f, 20.0f, kW - 80.0f, kTextoGris);

        static const Texto2 kTitulos[kSfnPasos] = {{"Herramientas de reescalado", "Upscaling tools"}, {"Texturas HD", "HD textures"},
                                           {"Vídeos HD (1080p)", "HD videos (1080p)"}, {"Subtítulos de los vídeos", "Video subtitles"},
                                           {"Voces japonesas", "Japanese voices"}};
        static const Texto2 kDescr[kSfnPasos] = {
            {"Descarga el reescalador con IA (Real-ESRGAN, licencia BSD) y sus modelos, unos 300 MB desde GitHub. Hace falta para los pasos 2 y 3.",
             "Downloads the AI upscaler (Real-ESRGAN, BSD licence) and its models, about 300 MB from GitHub. Needed for steps 2 and 3."},
            {"Rápida: menús, letras y retratos (minutos). Completa: las 8.494 texturas, 4 veces más detalladas (de 15 minutos a horas según la tarjeta, unos 2 GB). Necesita una tarjeta gráfica con Vulkan.",
             "Quick: menus, lettering and portraits (minutes). Full: all 8,494 textures, 4 times more detailed (15 minutes to hours depending on the card, about 2 GB). Needs a Vulkan graphics card."},
            {"Los 26 vídeos del juego ampliados a 1080p con IA (una o varias horas, unos 1,5 GB). Los que ya estén hechos se ven aunque falten otros.",
             "The game's 26 videos upscaled to 1080p with AI (one or more hours, about 1.5 GB). Finished ones are used even if others are missing."},
            {"Subtítulos en inglés y español para los vídeos con voces. Se copian en un momento.",
             "English and Spanish subtitles for the videos with voices. Copied in a moment."},
            {"Elige tu propia copia de la versión japonesa (imagen ISO o carpeta con sus ficheros) y se extraen de ella las voces: diálogos, vídeos y gritos de combate (menos de un minuto, unos 420 MB).",
             "Choose your own copy of the Japanese version (ISO image or folder with its files) and the voices are extracted from it: dialogue, videos and battle shouts (under a minute, about 420 MB)."}};
        // Con texturas ya hechas: para que sirve cada boton.
        static const Texto2 kDescrReparar = {"Reparar: rehace solo las caras y los fondos de los diálogos (si se ven cortes; hechas con la v1.01 o anterior). Rápida: menús, letras y caras. Completa: las 8.494 texturas, de 15 minutos a horas.",
                                             "Repair: redoes only dialogue faces and backgrounds (if you see seams; made with v1.01 or earlier). Quick: menus, lettering and faces. Full: all 8,494 textures, 15 minutes to hours."};
        for (int p = 0; p < kSfnPasos; ++p)
        {
            const float y0 = yP(p);
            const Rectangle tarjeta{40.0f, y0, kW - 80.0f, hPaso};
            const bool enMarcha = est.enCurso && est.paso == p;
            DrawRectangleRec(tarjeta, enMarcha ? Color{14, 24, 62, 210} : Color{6, 9, 28, 175});
            DrawRectangleLinesEx(tarjeta, 1.0f, enMarcha ? kOro : conAlfa(kOroOscuro, 190));
            // Numero del paso
            rombo(84.0f, y0 + hPaso * 0.5f, 26.0f, Color{10, 12, 30, 255});
            rombo(84.0f, y0 + hPaso * 0.5f, 23.0f, kOroOscuro);
            rombo(84.0f, y0 + hPaso * 0.5f, 20.0f, Color{24, 30, 64, 255});
            char num[4];
            std::snprintf(num, sizeof num, "%d", p + 1);
            tx(g_fTitulo, num, 84.0f - anchoTx(g_fTitulo, num, 26.0f) * 0.5f, y0 + hPaso * 0.5f - 14.0f, 26.0f, kOroClaro);
            const float xt = 130.0f, wt = xBot - xt - 24.0f;
            tx(g_fTitulo, tr(kTitulos[p]), xt, y0 + 9.0f, 25.0f, kOroClaro, 2.0f);
            const std::vector<std::string> ld = partirLineas(g_fTexto, p == kSfnPasoTexturas && g_inst.texturas > 0 ? tr(kDescrReparar) : tr(kDescr[p]), 18.5f, wt);
            for (size_t i = 0; i < ld.size() && i < 2; ++i)
                tx(g_fTexto, ld[i].c_str(), xt, y0 + 39.0f + static_cast<float>(i) * 21.0f, 18.5f, kTextoClaro);
            // Estado
            std::string estado;
            Color ce = kTextoGris;
            const std::string nofalta = falta(p);
            if (enMarcha)
            {
                // "37 %  ·  4:12  ·  quedan unos 9 min  ·  <lo que hace>"
                const double t = est.segundos;
                char pc[96];
                int n = std::snprintf(pc, sizeof pc, "%d %%   %d:%02d", static_cast<int>(est.progreso * 100.0f), static_cast<int>(t) / 60, static_cast<int>(t) % 60);
                if (est.progreso >= 0.05f && est.progreso < 0.995f && t > 20.0)
                {
                    const int quedan = static_cast<int>(t * (1.0 - est.progreso) / est.progreso / 60.0 + 0.5);
                    if (quedan < 1)
                        std::snprintf(pc + n, sizeof pc - static_cast<size_t>(n), "%s", tr("   (menos de 1 min)", "   (under 1 min left)"));
                    else if (quedan < 120)
                        std::snprintf(pc + n, sizeof pc - static_cast<size_t>(n), tr("   (quedan unos %d min)", "   (about %d min left)"), quedan);
                    else
                        std::snprintf(pc + n, sizeof pc - static_cast<size_t>(n), tr("   (quedan unas %d h)", "   (about %d h left)"), (quedan + 30) / 60);
                }
                estado = std::string(pc) + "   " + (est.texto.empty() ? tr("Empezando...", "Starting...") : est.texto);
                ce = Color{170, 200, 255, 255};
            }
            else if (g_mejUltimoPaso == p && !g_mejError.empty())
            {
                estado = g_mejError;
                ce = Color{255, 150, 130, 255};
            }
            else if (g_mejUltimoPaso == p && g_mejUltimoFin == 2)
            {
                estado = std::string("Error: ") + (est.resultado == "error" && !est.texto.empty() ? est.texto : tr("el paso se ha cortado (detalles abajo).", "the step stopped (details below)."));
                ce = Color{255, 150, 130, 255};
            }
            else if (g_mejUltimoPaso == p && g_mejUltimoFin == 3)
            {
                estado = p == kSfnPasoTexturas ? tr("Cancelado. Al repetirlo empieza de nuevo.", "Cancelled. Running it again starts over.") : tr("Cancelado. Al repetirlo sigue donde lo dejó.", "Cancelled. Running it again resumes where it stopped.");
                ce = kOroClaro;
            }
            else
            {
                char t[160];
                bool hecho = false;
                switch (p)
                {
                case kSfnPasoHerramientas:
                    hecho = g_inst.herramientas;
                    std::snprintf(t, sizeof t, "%s", hecho ? tr("Instaladas.", "Installed.") : tr("Sin instalar.", "Not installed."));
                    break;
                case kSfnPasoTexturas:
                    hecho = g_inst.texturas > 0;
                    if (hecho)
                        std::snprintf(t, sizeof t, tr("Instaladas: paquete %s, %d texturas. Actívalas en Imagen > Texturas.", "Installed: %s pack, %d textures. Turn them on in Display > Textures."),
                                      g_inst.texturasCompletas ? tr("completo", "full") : tr("rápido", "quick"), g_inst.texturas);
                    else
                        std::snprintf(t, sizeof t, "%s", tr("Sin crear.", "Not made yet."));
                    break;
                case kSfnPasoVideos:
                    hecho = g_inst.videos > 0;
                    if (hecho)
                        std::snprintf(t, sizeof t, tr("Hechos: %d de 26 vídeos.", "Done: %d of 26 videos."), g_inst.videos);
                    else
                        std::snprintf(t, sizeof t, "%s", tr("Sin crear.", "Not made yet."));
                    break;
                case kSfnPasoVoces:
                    hecho = g_inst.voces > 0;
                    if (hecho)
                        std::snprintf(t, sizeof t, tr("Instaladas: %d voces y %d vídeos. Se eligen en Juego > Doblaje.", "Installed: %d voices and %d videos. Choose them in Game > Voices."),
                                      g_inst.voces, g_inst.vocesVideos);
                    else
                        std::snprintf(t, sizeof t, "%s", tr("Sin crear.", "Not made yet."));
                    break;
                default:
                    hecho = g_inst.subtitulos > 0;
                    if (hecho)
                        std::snprintf(t, sizeof t, tr("Instalados: %d ficheros.", "Installed: %d files."), g_inst.subtitulos);
                    else
                        std::snprintf(t, sizeof t, "%s", tr("Sin instalar.", "Not installed."));
                    break;
                }
                estado = t;
                ce = hecho ? Color{150, 230, 150, 255} : kOroClaro;
                if (!hecho && !nofalta.empty())
                {
                    estado = nofalta;
                    ce = Color{240, 170, 140, 255};
                }
            }
            if (g_mejUltimoPaso == p && g_mejUltimoFin == 1 && !enMarcha)
                estado = std::string(tr("Terminado.  ", "Finished.  ")) + estado;
            txAjustado(g_fTexto, estado.c_str(), xt, y0 + hPaso - 31.0f, 19.5f, wt, ce);
            if (enMarcha)
            {
                const Rectangle barra{xt, y0 + hPaso - 8.0f, wt, 5.0f};
                DrawRectangleRec(barra, Color{24, 30, 64, 255});
                DrawRectangleRec(Rectangle{barra.x, barra.y, barra.width * est.progreso, barra.height}, kOro);
            }
        }

        // Botones
        for (int b = 0; b < nb; ++b)
        {
            const BotonMejora &bm = bs[static_cast<size_t>(b)];
            const Rectangle r = bm.r;
            const bool foco = st.ms == b;
            const bool cancelar = bm.paso >= 0 && est.enCurso && est.paso == bm.paso;
            const bool activo = bm.paso < 0 || cancelar || falta(bm.paso).empty();
            const char *nombre;
            if (bm.paso < 0)
                nombre = tr("VOLVER", "BACK");
            else if (cancelar)
                nombre = tr("CANCELAR", "CANCEL");
            else if (bm.paso == kSfnPasoTexturas)
                nombre = bm.modo == kSfnTexReparar ? tr("REPARAR CARAS Y FONDOS", "REPAIR FACES & BACKGROUNDS") : bm.modo == kSfnTexCompleta ? tr("COMPLETA", "FULL") : tr("RÁPIDA", "QUICK");
            else if (bm.paso == kSfnPasoVoces)
                nombre = bm.modo == 1 ? tr("CARPETA...", "FOLDER...") : "ISO...";
            else if (bm.paso == kSfnPasoVideos)
                nombre = g_inst.videos > 0 ? tr("CONTINUAR", "CONTINUE") : tr("CREAR", "CREATE");
            else
                nombre = (bm.paso == kSfnPasoHerramientas ? g_inst.herramientas : g_inst.subtitulos > 0) ? tr("REINSTALAR", "REINSTALL") : tr("INSTALAR", "INSTALL");
            const int x = static_cast<int>(r.x), yb = static_cast<int>(r.y), w = static_cast<int>(r.width), h = static_cast<int>(r.height);
            Color ct;
            if (!activo)
            {
                DrawRectangleGradientV(x, yb, w, h, Color{24, 26, 40, 255}, Color{14, 15, 26, 255});
                DrawRectangleLinesEx(r, 1.0f, Color{60, 62, 84, 255});
                ct = Color{100, 104, 124, 255};
            }
            else if (bm.paso < 0)
            {
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{255, 238, 180, 255} : Color{206, 172, 98, 255}, foco ? Color{214, 170, 84, 255} : Color{140, 106, 50, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? WHITE : kOroClaro);
                ct = Color{34, 24, 8, 255};
            }
            else if (cancelar)
            {
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{150, 60, 50, 255} : Color{110, 40, 34, 255}, Color{50, 16, 14, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? kOroClaro : kOro);
                ct = WHITE;
            }
            else
            {
                DrawRectangleGradientV(x, yb, w, h, foco ? Color{70, 104, 190, 255} : Color{44, 70, 150, 255}, foco ? Color{30, 48, 110, 255} : Color{20, 32, 80, 255});
                DrawRectangleLinesEx(r, 1.0f, foco ? kOroClaro : kOro);
                ct = foco ? WHITE : kOroClaro;
            }
            if (foco)
                DrawRectangleLinesEx(Rectangle{r.x - 4.0f, r.y - 4.0f, r.width + 8.0f, r.height + 8.0f}, 1.0f, conAlfa(kOro, 150));
            botonTexto(nombre, r, ct, 23.0f);
        }

        // Registro: lo que escribe el paso en marcha (o el ultimo), aqui mismo; sin nada, la nota de ayuda.
        const Rectangle reg{40.0f, yNota, kW - 80.0f, hReg};
        DrawRectangleRec(reg, Color{3, 5, 16, 200});
        DrawRectangleLinesEx(reg, 1.0f, conAlfa(kOroOscuro, 150));
        if (!est.registro.empty() && est.paso >= 0)
        {
            const std::string cab = std::string(tr("Paso ", "Step ")) + std::to_string(est.paso + 1) + "  ·  " + tr(kTitulos[std::clamp(est.paso, 0, kSfnPasos - 1)]) +
                                    (est.enCurso ? "" : tr("  ·  terminado", "  ·  finished")) + "      tools\\work\\upgrade.log";
            tx(g_fTexto, cab.c_str(), reg.x + 16.0f, reg.y + 8.0f, 16.0f, conAlfa(kOro, 200));
            const size_t nl = std::min<size_t>(est.registro.size(), 4);
            for (size_t i = 0; i < nl; ++i)
            {
                const std::string &l0 = est.registro[est.registro.size() - nl + i];
                std::string l = l0;
                const float anchoMax = reg.width - 32.0f;
                if (anchoTx(g_fTexto, l.c_str(), 17.0f) > anchoMax)
                {
                    // Corta por caracteres enteros (UTF-8) y pone puntos suspensivos.
                    while (!l.empty() && anchoTx(g_fTexto, (l + "...").c_str(), 17.0f) > anchoMax)
                    {
                        l.pop_back();
                        while (!l.empty() && (static_cast<unsigned char>(l.back()) & 0xC0) == 0x80)
                            l.pop_back();
                        if (!l.empty() && static_cast<unsigned char>(l.back()) >= 0xC0)
                            l.pop_back();
                    }
                    l += "...";
                }
                const bool ultima = i + 1 == nl;
                tx(g_fTexto, l.c_str(), reg.x + 16.0f, reg.y + 30.0f + static_cast<float>(i) * 20.0f, 17.0f, ultima ? kTextoClaro : kTextoGris);
            }
        }
        else
        {
            const char *nota = tr("Todo se hace desde esta ventana: pulsa el botón de cada paso y aquí verás lo que va haciendo. Puedes volver y jugar mientras tanto (el PC irá más lento). Si cierras el juego o cancelas, al repetir el paso sigue donde lo dejó (el de texturas empieza de nuevo).",
                                  "Everything happens in this window: press each step's button and its progress shows up here. You can go back and play meanwhile (the PC will be slower). If you close the game or cancel, running the step again resumes where it left off (the textures step starts over).");
            const std::vector<std::string> ln = partirLineas(g_fTexto, nota, 19.0f, reg.width - 60.0f);
            const float y0 = reg.y + (hReg - static_cast<float>(std::min<size_t>(ln.size(), 3)) * 25.0f) * 0.5f;
            for (size_t i = 0; i < ln.size() && i < 3; ++i)
                tx(g_fTexto, ln[i].c_str(), (kW - anchoTx(g_fTexto, ln[i].c_str(), 19.0f)) * 0.5f, y0 + static_cast<float>(i) * 25.0f, 19.0f, kTextoGris);
        }
        rlPopMatrix();
        sinCaras(false);
        return res;
    }

    // Menu principal o submenu del mando, segun donde este el jugador.
    Boton menuTodo(const Entrada &en, float W, float H, bool enPartida, EstadoMenu &st, bool &cambio)
    {
        if (st.enMando)
        {
            if (menuMando(en, W, H, enPartida, st) == kVolver)
            {
                st.enMando = false;
                st.captura = -1;
                st.arrastraZona = false;
            }
            return kNinguno;
        }
        if (st.enMejorar)
        {
            if (menuMejorar(en, W, H, enPartida, st) == kVolver)
                st.enMejorar = false;
            return kNinguno;
        }
        const Boton b = menu(en, W, H, enPartida, st, cambio);
        if (b == kMejorar)
        {
            st.enMejorar = true;
            st.ms = 0;
            st.instaladoT = -100.0;
            return kNinguno;
        }
        if (b != kMando)
            return b;
        st.enMando = true;
        st.mf = st.mk = 0;
        st.mb = 1;
        st.captura = -1;
        st.arrastraZona = false;
        st.aviso.clear();
        return kNinguno;
    }

    // ------------------------------------------------------------------------------------------ ventana
    // Proporcion de la ventana al ajustarla (las que dependen de la ventana o de la imagen se quedan en 4:3).
    float aspectoVentana(int p)
    {
        return (p == 1 || p == 3) ? 16.0f / 9.0f : (p == 2 ? 64.0f / 27.0f : 4.0f / 3.0f);
    }

    float aspectoProporcion(int p, float anchoV, float altoV, float srcW, float srcH)
    {
        switch (p)
        {
        case 1:
        case 3: return 16.0f / 9.0f;
        // 21:9 (2-12): la de 2560x1080 y 5120x2160 (3440x1440 deja franjas finas). Con un menu a pantalla completa, 16:9
        // con franjas negras (como se ve en 16:9).
        case 2: return sfnMenu2DReciente() ? 16.0f / 9.0f : 64.0f / 27.0f;
        case 4: return anchoV / std::max(1.0f, altoV);
        case 5: return srcW / std::max(1.0f, srcH);
        default: return 4.0f / 3.0f;
        }
    }

    // Al arrancar, la ventana toma un tamano comodo (x2, o lo mayor que quepa). Despues solo se ajusta su ancho a la
    // proporcion elegida, manteniendo el alto que haya dado el jugador (y nada si esta maximizada).
    void ajustarVentana(bool inicial = false)
    {
        if (g_op.pantalla == 1)
        {
            if (!IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
                ToggleBorderlessWindowed();
            // SFN (28-11): tearing en pantalla completa (PC limpio del usuario). Sin vsync (ver sfnOpcionesAplicar), una
            // ventana que cubre el monitor exactamente pasa a "volteo independiente" (sin el compositor de Windows) y se
            // ve el corte de imagen. Una fila mas alta que el monitor la deja en el compositor: sin tearing y sin esperar
            // a la sincronia vertical. sfn_completa_exacta.txt = como antes.
            if (!existe("sfn_completa_exacta.txt"))
            {
                const int mon = GetCurrentMonitor();
                if (GetScreenHeight() != GetMonitorHeight(mon) + 1)
                    SetWindowSize(GetMonitorWidth(mon), GetMonitorHeight(mon) + 1);
            }
            return;
        }
        if (IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
            ToggleBorderlessWindowed();
        const int mon = GetCurrentMonitor();
        const float asp = aspectoVentana(g_op.proporcion);
        if (!inicial)
        {
            if (IsWindowMaximized())
                return;
            const int h = GetScreenHeight(), w = std::min(GetMonitorWidth(mon), static_cast<int>(std::lround(h * asp)));
            const Vector2 pos = GetWindowPosition();
            const int x = std::clamp(static_cast<int>(pos.x) + (GetScreenWidth() - w) / 2, 0, std::max(0, GetMonitorWidth(mon) - w));
            SetWindowSize(w, h);
            SetWindowPosition(x, static_cast<int>(pos.y));
            return;
        }
        // SFN (2-12, pruebas): sfn_ventana_tamano.txt "ancho alto" = ventana de ese tamano (p. ej. 2560 1080 para 21:9
        // en un monitor que no lo es; con la ventana oculta no hace falta que quepa).
        {
            int tw = 0, th = 0;
            if (FILE *f = std::fopen("sfn_ventana_tamano.txt", "r"))
            {
                if (std::fscanf(f, "%d %d", &tw, &th) != 2)
                    tw = th = 0;
                std::fclose(f);
            }
            if (tw > 0 && th > 0)
            {
                SetWindowSize(tw, th);
                SetWindowPosition(0, 30);
                return;
            }
        }
        int esc = g_op.escala;
        int h = 480 * esc, w = static_cast<int>(std::lround(h * asp));
        // Si no cabe en el monitor (con margen para la barra de tareas), la escala mayor que quepa.
        while (esc > 1 && (w > GetMonitorWidth(mon) || h > GetMonitorHeight(mon) - 80))
        {
            --esc;
            h = 480 * esc;
            w = static_cast<int>(std::lround(h * asp));
        }
        SetWindowSize(w, h);
        SetWindowPosition(std::max(0, (GetMonitorWidth(mon) - w) / 2), std::max(30, (GetMonitorHeight(mon) - h) / 2));
    }

    // ------------------------------------------------------------------------------------------ filtros
    const char *kFxaa = R"GLSL(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 resolucion;
out vec4 finalColor;
void main()
{
    vec2 inv = 1.0 / resolucion;
    vec2 uv = fragTexCoord;
    vec3 luma = vec3(0.299, 0.587, 0.114);
    vec3 cNO = texture(texture0, uv + vec2(-1.0, -1.0) * inv).rgb;
    vec3 cNE = texture(texture0, uv + vec2(1.0, -1.0) * inv).rgb;
    vec3 cSO = texture(texture0, uv + vec2(-1.0, 1.0) * inv).rgb;
    vec3 cSE = texture(texture0, uv + vec2(1.0, 1.0) * inv).rgb;
    vec3 cM = texture(texture0, uv).rgb;
    float lNO = dot(cNO, luma), lNE = dot(cNE, luma), lSO = dot(cSO, luma), lSE = dot(cSE, luma), lM = dot(cM, luma);
    float lMin = min(lM, min(min(lNO, lNE), min(lSO, lSE)));
    float lMax = max(lM, max(max(lNO, lNE), max(lSO, lSE)));
    vec2 dir = vec2(-((lNO + lNE) - (lSO + lSE)), (lNO + lSO) - (lNE + lSE));
    float reduce = max((lNO + lNE + lSO + lSE) * (0.25 / 8.0), 1.0 / 128.0);
    float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
    dir = clamp(dir * rcpMin, vec2(-8.0), vec2(8.0)) * inv;
    vec3 a = 0.5 * (texture(texture0, uv + dir * (1.0 / 3.0 - 0.5)).rgb + texture(texture0, uv + dir * (2.0 / 3.0 - 0.5)).rgb);
    vec3 b = a * 0.5 + 0.25 * (texture(texture0, uv - dir * 0.5).rgb + texture(texture0, uv + dir * 0.5).rgb);
    float lB = dot(b, luma);
    finalColor = vec4((lB < lMin || lB > lMax) ? a : b, 1.0) * colDiffuse * fragColor;
}
)GLSL";

    const char *kCrt = R"GLSL(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 resolucion;
out vec4 finalColor;
void main()
{
    vec3 c = texture(texture0, fragTexCoord).rgb;
    // Lineas de barrido: una por linea de la imagen original, mas oscuras en el borde de cada linea.
    float f = fract(fragTexCoord.y * resolucion.y);
    float barrido = 0.62 + 0.38 * sin(3.14159265 * f);
    // Rejilla de fosforo: columnas que realzan rojo, verde y azul.
    int col = int(mod(gl_FragCoord.x, 3.0));
    vec3 mascara = col == 0 ? vec3(1.0, 0.82, 0.82) : (col == 1 ? vec3(0.82, 1.0, 0.82) : vec3(0.82, 0.82, 1.0));
    finalColor = vec4(c * barrido * mascara * 1.28, 1.0) * colDiffuse * fragColor;
}
)GLSL";

    // Realce de detalle (CAS, "contrast adaptive sharpening" de AMD, version reducida): realza cada pixel respecto a
    // sus 4 vecinos, con mas fuerza donde hay poco contraste, para no crear halos en los bordes ya marcados.
    const char *kCas = R"GLSL(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 resolucion;
uniform float fuerza; // 0 (suave) a 1 (maximo)
out vec4 finalColor;
void main()
{
    vec2 inv = 1.0 / resolucion;
    vec2 uv = fragTexCoord;
    vec3 a = texture(texture0, uv + vec2(-1.0, -1.0) * inv).rgb, b = texture(texture0, uv + vec2(0.0, -1.0) * inv).rgb;
    vec3 c = texture(texture0, uv + vec2(1.0, -1.0) * inv).rgb, d = texture(texture0, uv + vec2(-1.0, 0.0) * inv).rgb;
    vec3 e = texture(texture0, uv).rgb, f = texture(texture0, uv + vec2(1.0, 0.0) * inv).rgb;
    vec3 g = texture(texture0, uv + vec2(-1.0, 1.0) * inv).rgb, h = texture(texture0, uv + vec2(0.0, 1.0) * inv).rgb;
    vec3 i = texture(texture0, uv + vec2(1.0, 1.0) * inv).rgb;
    vec3 mn = min(min(min(d, e), min(f, b)), h);
    mn += min(mn, min(min(a, c), min(g, i)));
    vec3 mx = max(max(max(d, e), max(f, b)), h);
    mx += max(mx, max(max(a, c), max(g, i)));
    vec3 amp = sqrt(clamp(min(mn, 2.0 - mx) / max(mx, vec3(1.0e-4)), 0.0, 1.0));
    vec3 w = amp * (-1.0 / mix(8.0, 5.0, fuerza));
    vec3 color = clamp((b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w), 0.0, 1.0);
    finalColor = vec4(color, 1.0) * colDiffuse * fragColor;
}
)GLSL";

    // SFN (13-11): cadena del filtro "realce", en tres pasos. Los dos primeros trabajan a la resolucion de la imagen del
    // juego y el tercero la lleva a la ventana:
    //  1. kAaBordes: suavizado de dientes de sierra. Donde hay un borde marcado, mira a que lado esta, recorre el borde
    //     en las dos direcciones hasta donde termina y desplaza la lectura hacia el otro lado segun lo cerca que este el
    //     final (un escalon largo se convierte en una rampa). Lo que no es borde no se toca.
    //  2. kCas: realce de detalle (el de siempre), ahora antes de ampliar.
    //  3. kBicubica: ampliacion con el nucleo de Catmull-Rom (mas definida que la bilineal), limitada al minimo y maximo
    //     de los 4 pixeles vecinos para que no deje halos claros u oscuros junto a los bordes.
    const char *kAaBordes = R"GLSL(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 tamTex;   // tamano de la textura en texeles
uniform vec2 limite;   // ultima coordenada valida de la imagen dentro de la textura
out vec4 finalColor;
float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
vec3 leer(vec2 uv) { return texture(texture0, min(uv, limite)).rgb; }
void main()
{
    vec2 inv = 1.0 / tamTex;
    vec2 uv = fragTexCoord;
    vec3 cM = leer(uv);
    float lM = lum(cM);
    float lN = lum(leer(uv + vec2(0.0, -inv.y))), lS = lum(leer(uv + vec2(0.0, inv.y)));
    float lO = lum(leer(uv + vec2(-inv.x, 0.0))), lE = lum(leer(uv + vec2(inv.x, 0.0)));
    float lMin = min(lM, min(min(lN, lS), min(lO, lE)));
    float lMax = max(lM, max(max(lN, lS), max(lO, lE)));
    float rango = lMax - lMin;
    if (rango < max(0.04, lMax * 0.125))
    {
        finalColor = vec4(cM, 1.0) * colDiffuse * fragColor;
        return;
    }
    float lNO = lum(leer(uv + vec2(-inv.x, -inv.y))), lNE = lum(leer(uv + vec2(inv.x, -inv.y)));
    float lSO = lum(leer(uv + vec2(-inv.x, inv.y))), lSE = lum(leer(uv + vec2(inv.x, inv.y)));
    // Cuanto cambia la imagen de fila a fila (borde horizontal) y de columna a columna (borde vertical).
    float porFilas = abs(lNO - 2.0 * lO + lSO) + 2.0 * abs(lN - 2.0 * lM + lS) + abs(lNE - 2.0 * lE + lSE);
    float porColumnas = abs(lNO - 2.0 * lN + lNE) + 2.0 * abs(lO - 2.0 * lM + lE) + abs(lSO - 2.0 * lS + lSE);
    bool horizontal = porFilas >= porColumnas;
    float l1 = horizontal ? lN : lO, l2 = horizontal ? lS : lE;
    float g1 = abs(l1 - lM), g2 = abs(l2 - lM);
    bool lado1 = g1 >= g2;
    float umbral = 0.25 * max(g1, g2);
    float paso = horizontal ? inv.y : inv.x;
    float lMedia = 0.5 * ((lado1 ? l1 : l2) + lM);
    if (lado1)
        paso = -paso;
    vec2 base = uv + (horizontal ? vec2(0.0, paso * 0.5) : vec2(paso * 0.5, 0.0));
    vec2 dir = horizontal ? vec2(inv.x, 0.0) : vec2(0.0, inv.y);
    vec2 p1 = base - dir, p2 = base + dir;
    float e1 = lum(leer(p1)) - lMedia, e2 = lum(leer(p2)) - lMedia;
    bool f1 = abs(e1) >= umbral, f2 = abs(e2) >= umbral;
    for (int i = 0; i < 10 && !(f1 && f2); ++i)
    {
        float s = i < 4 ? 1.0 : (i < 7 ? 2.0 : 4.0);
        if (!f1)
        {
            p1 -= dir * s;
            e1 = lum(leer(p1)) - lMedia;
            f1 = abs(e1) >= umbral;
        }
        if (!f2)
        {
            p2 += dir * s;
            e2 = lum(leer(p2)) - lMedia;
            f2 = abs(e2) >= umbral;
        }
    }
    float d1 = horizontal ? uv.x - p1.x : uv.y - p1.y;
    float d2 = horizontal ? p2.x - uv.x : p2.y - uv.y;
    float desp = 0.5 - min(d1, d2) / (d1 + d2);
    // Solo vale si el final mas cercano del borde cae del lado contrario al de este pixel.
    bool finBien = ((d1 < d2 ? e1 : e2) < 0.0) != (lM < lMedia);
    if (!finBien)
        desp = 0.0;
    // Detalle de un solo pixel (puntos sueltos): mezcla ligera con los vecinos.
    float lProm = (2.0 * (lN + lS + lO + lE) + lNO + lNE + lSO + lSE) / 12.0;
    float sub = smoothstep(0.0, 1.0, clamp(abs(lProm - lM) / rango, 0.0, 1.0));
    desp = max(desp, sub * sub * 0.25);
    vec2 uvF = uv + (horizontal ? vec2(0.0, desp * paso) : vec2(desp * paso, 0.0));
    finalColor = vec4(leer(uvF), 1.0) * colDiffuse * fragColor;
}
)GLSL";

    const char *kBicubica = R"GLSL(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 tamTex;
out vec4 finalColor;
void main()
{
    vec2 pos = fragTexCoord * tamTex;
    vec2 c = floor(pos - 0.5) + 0.5; // centro del texel de arriba a la izquierda de los 4 vecinos
    vec2 f = pos - c;
    // Pesos de Catmull-Rom de las 4 filas / columnas; las dos centrales se leen juntas con una lectura bilineal.
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 inv = 1.0 / tamTex;
    vec2 t0 = (c - 1.0) * inv, t3 = (c + 2.0) * inv, t12 = (c + w2 / w12) * inv;
    vec3 r = texture(texture0, vec2(t0.x, t0.y)).rgb * (w0.x * w0.y) + texture(texture0, vec2(t12.x, t0.y)).rgb * (w12.x * w0.y) +
             texture(texture0, vec2(t3.x, t0.y)).rgb * (w3.x * w0.y) + texture(texture0, vec2(t0.x, t12.y)).rgb * (w0.x * w12.y) +
             texture(texture0, vec2(t12.x, t12.y)).rgb * (w12.x * w12.y) + texture(texture0, vec2(t3.x, t12.y)).rgb * (w3.x * w12.y) +
             texture(texture0, vec2(t0.x, t3.y)).rgb * (w0.x * w3.y) + texture(texture0, vec2(t12.x, t3.y)).rgb * (w12.x * w3.y) +
             texture(texture0, vec2(t3.x, t3.y)).rgb * (w3.x * w3.y);
    // Sin halos: el resultado no sale del rango de los 4 texeles que rodean al punto.
    vec2 a = c * inv, b = (c + 1.0) * inv;
    vec3 v00 = texture(texture0, a).rgb, v10 = texture(texture0, vec2(b.x, a.y)).rgb;
    vec3 v01 = texture(texture0, vec2(a.x, b.y)).rgb, v11 = texture(texture0, b).rgb;
    r = clamp(r, min(min(v00, v10), min(v01, v11)), max(max(v00, v10), max(v01, v11)));
    finalColor = vec4(r, 1.0) * colDiffuse * fragColor;
}
)GLSL";

    Shader g_shFxaa{}, g_shCrt{}, g_shCas{}, g_shAa{}, g_shBic{};
    RenderTexture2D g_rtA{}, g_rtB{}; // pasos intermedios del filtro "realce", del tamano de la imagen del juego
    bool g_shCargados = false;

    void cargarShaders()
    {
        if (g_shCargados)
            return;
        g_shCargados = true;
        g_shFxaa = LoadShaderFromMemory(nullptr, kFxaa);
        g_shCrt = LoadShaderFromMemory(nullptr, kCrt);
        g_shCas = LoadShaderFromMemory(nullptr, kCas);
        g_shAa = LoadShaderFromMemory(nullptr, kAaBordes);
        g_shBic = LoadShaderFromMemory(nullptr, kBicubica);
    }

    // ------------------------------------------------------------------------------------------ 60 fps interpolados
    // El juego dibuja 30 imagenes por segundo y la ventana muestra 60. Con la opcion activa, entre cada dos imagenes
    // del juego (A y B) se crea una intermedia: se busca hacia donde se mueve cada bloque de A en B (primero en
    // grande, a 1/4 de resolucion, y luego afinado en bloques de 8x8) y cada pixel de la intermedia toma, entre los
    // movimientos de sus bloques vecinos y "quieto", el que mejor casa A con B a mitad de camino. Lo que no se mueve
    // (la interfaz) casa perfecto quieto y sale nitido. Todo trabaja por pixel de la imagen (gl_FragCoord y
    // texelFetch), sin depender de la orientacion de las texturas de raylib.
    const char *kIpCabecera = R"GLSL(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform sampler2D texB;
uniform sampler2D texV;
uniform ivec2 tam;  // tamano de la imagen del juego, en pixeles
uniform ivec2 tam2; // tamano de la rejilla de vectores que se lee (texV)
uniform int esc;    // resolucion interna de la imagen: los vectores van en pixeles del juego (x1)
out vec4 finalColor;
float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
// Vectores guardados en 8 bits por componente: pixeles + 128.
ivec2 vector(ivec2 b) { return ivec2(round(texelFetch(texV, clamp(b, ivec2(0), tam2 - 1), 0).rg * 255.0)) - 128; }
vec4 guardar(ivec2 d) { return vec4(vec2(clamp(d, -128, 127) + 128) / 255.0, 0.0, 1.0); }
)GLSL";

    // Copia la imagen del juego (pixel a pixel).
    const char *kIpCopia = R"GLSL(
void main() { finalColor = texelFetch(texture0, ivec2(gl_FragCoord.xy), 0); }
)GLSL";

    // Luminancia a 1/4 de la resolucion del juego (media de 4x4 muestras).
    const char *kIpLuma = R"GLSL(
void main()
{
    ivec2 q = ivec2(gl_FragCoord.xy) * 4 * esc + esc / 2;
    float s = 0.0;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i)
            s += luma(texelFetch(texture0, min(q + ivec2(i, j) * esc, tam - 1), 0).rgb);
    finalColor = vec4(s / 16.0, 0.0, 0.0, 1.0);
}
)GLSL";

    // Movimiento muy grande: bloques de 32x32 pixeles (8x8 de luminancia, muestreados cada 2), busqueda de +-80
    // pixeles en pasos de 8 (giros rapidos de camara).
    const char *kIpMuyGrueso = R"GLSL(
void main()
{
    ivec2 tl = (tam + 4 * esc - 1) / (4 * esc);
    ivec2 o = ivec2(gl_FragCoord.xy) * 8;
    float a[16];
    for (int k = 0; k < 16; ++k)
        a[k] = texelFetch(texture0, min(o + ivec2(k & 3, k >> 2) * 2, tl - 1), 0).r;
    float mejor = 1e9;
    ivec2 md = ivec2(0);
    for (int dy = -10; dy <= 10; ++dy)
        for (int dx = -10; dx <= 10; ++dx)
        {
            ivec2 d = ivec2(dx, dy) * 2;
            float s = 0.002 * float(abs(dx) + abs(dy));
            for (int k = 0; k < 16; ++k)
                s += abs(a[k] - texelFetch(texB, clamp(o + ivec2(k & 3, k >> 2) * 2 + d, ivec2(0), tl - 1), 0).r);
            if (s < mejor)
            {
                mejor = s;
                md = d;
            }
        }
    finalColor = guardar(md * 4);
}
)GLSL";

    // Movimiento en grande: bloques de 16x16 pixeles (4x4 de luminancia). Parte de "quieto" (busqueda de +-40
    // pixeles) y de los movimientos muy grandes de los bloques de alrededor (+-12 pixeles alrededor de cada uno).
    const char *kIpGrueso = R"GLSL(
void main()
{
    ivec2 tl = (tam + 4 * esc - 1) / (4 * esc);
    ivec2 o = ivec2(gl_FragCoord.xy) * 4;
    float a[16];
    for (int k = 0; k < 16; ++k)
        a[k] = texelFetch(texture0, min(o + ivec2(k & 3, k >> 2), tl - 1), 0).r;
    float mejor = 1e9;
    ivec2 md = ivec2(0);
    ivec2 g = (o + 4) / 8;
    for (int c = 0; c < 10; ++c)
    {
        ivec2 base = c == 9 ? ivec2(0) : vector(g + ivec2(c % 3 - 1, c / 3 - 1)) / 4;
        int r = c == 9 ? 10 : 3;
        for (int dy = -r; dy <= r; ++dy)
            for (int dx = -r; dx <= r; ++dx)
            {
                ivec2 d = base + ivec2(dx, dy);
                float s = 0.002 * float(abs(d.x) + abs(d.y));
                for (int k = 0; k < 16; ++k)
                    s += abs(a[k] - texelFetch(texB, clamp(o + ivec2(k & 3, k >> 2) + d, ivec2(0), tl - 1), 0).r);
                if (s < mejor)
                {
                    mejor = s;
                    md = d;
                }
            }
    }
    finalColor = guardar(md * 4);
}
)GLSL";

    // Mediana de 3x3 de los vectores afinados (por componente): quita los vectores sueltos que no cuadran con sus
    // vecinos, que son los que dejaban manchas en movimientos rapidos.
    const char *kIpMediana = R"GLSL(
ivec2 leerV(ivec2 b) { return ivec2(round(texelFetch(texture0, clamp(b, ivec2(0), tam2 - 1), 0).rg * 255.0)) - 128; }
int mediana9(int v[9])
{
    for (int i = 0; i < 5; ++i)
        for (int j = i + 1; j < 9; ++j)
            if (v[j] < v[i])
            {
                int t = v[i];
                v[i] = v[j];
                v[j] = t;
            }
    return v[4];
}
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    int xs[9], ys[9];
    for (int k = 0; k < 9; ++k)
    {
        ivec2 v = leerV(p + ivec2(k % 3 - 1, k / 3 - 1));
        xs[k] = v.x;
        ys[k] = v.y;
    }
    finalColor = guardar(ivec2(mediana9(xs), mediana9(ys)));
}
)GLSL";

    // Movimiento afinado: bloques de 8x8, partiendo de los vectores grandes vecinos y de "quieto", +-2 pixeles.
    const char *kIpFino = R"GLSL(
void main()
{
    ivec2 o = ivec2(gl_FragCoord.xy) * 8 * esc;
    ivec2 p[16];
    float a[16];
    for (int k = 0; k < 16; ++k)
    {
        p[k] = min(o + ivec2((k & 3) * 2 + 1, (k >> 2) * 2 + 1) * esc, tam - 1);
        a[k] = luma(texelFetch(texture0, p[k], 0).rgb);
    }
    ivec2 g = (o + 4 * esc) / (16 * esc);
    float mejor = 1e9;
    ivec2 md = ivec2(0);
    for (int c = 0; c < 10; ++c)
    {
        ivec2 base = c == 9 ? ivec2(0) : vector(g + ivec2(c % 3 - 1, c / 3 - 1));
        for (int ry = -2; ry <= 2; ++ry)
            for (int rx = -2; rx <= 2; ++rx)
            {
                ivec2 d = base + ivec2(rx, ry);
                float s = 0.0005 * float(abs(d.x) + abs(d.y));
                for (int k = 0; k < 16; ++k)
                    s += abs(a[k] - luma(texelFetch(texB, clamp(p[k] + d * esc, ivec2(0), tam - 1), 0).rgb));
                if (s < mejor)
                {
                    mejor = s;
                    md = d;
                }
            }
    }
    finalColor = guardar(md);
}
)GLSL";

    // Imagen intermedia en el instante alfa (0 = A, 1 = B): cada pixel prueba "quieto" y los vectores de los 9
    // bloques de 8x8 de alrededor, y mezcla A y B desplazados con el que mejor casan. Si ninguno casa (algo que
    // aparece o queda tapado), se funden A y B en ese pixel (como un desenfoque de movimiento) en vez de deformar.
    const char *kIpElegir = R"GLSL(
uniform float alfa;
vec4 muestra(sampler2D t, vec2 pos)
{
    return texture(t, clamp(pos, vec2(0.5), vec2(tam) - 0.5) / vec2(textureSize(t, 0)));
}
float error(vec2 pc, vec2 ha, vec2 hb)
{
    // 3x3 muestras cada 2 pixeles del juego: menos ruido de un pixel a otro al elegir el movimiento.
    float e = 0.0;
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i)
        {
            vec2 o = vec2(float(i), float(j)) * 2.0 * float(esc);
            e += dot(abs(muestra(texture0, pc + o - ha).rgb - muestra(texB, pc + o + hb).rgb), vec3(1.0));
        }
    return e;
}
void main()
{
    // Un hilo por pixel del juego (a resolucion interna, ESC x ESC pixeles de la imagen comparten la eleccion).
    ivec2 p = ivec2(gl_FragCoord.xy);
    if (p.x * esc >= tam.x || p.y * esc >= tam.y)
    {
        finalColor = guardar(ivec2(0));
        return;
    }
    vec2 pc = (vec2(p) + 0.5) * float(esc);
    ivec2 f = p / 8;
    float mejor = 1e9;
    ivec2 mv = ivec2(0);
    for (int c = 0; c < 10; ++c)
    {
        ivec2 v = c == 0 ? ivec2(0) : vector(f + ivec2((c - 1) % 3 - 1, (c - 1) / 3 - 1));
        vec2 d = vec2(v) * float(esc);
        float e = (c == 0 ? 0.0 : 0.05) + error(pc, d * alfa, d * (1.0 - alfa));
        if (e < mejor)
        {
            mejor = e;
            mv = v;
        }
    }
    // Azul: ningun movimiento casa (algo aparece o queda tapado): se funden A y B sin desplazar.
    finalColor = vec4(guardar(mv).rg, mejor > 2.9 ? 1.0 : 0.0, 1.0);
}
)GLSL";

    const char *kIpMezcla = R"GLSL(
uniform float alfa;
vec4 muestra(sampler2D t, vec2 pos)
{
    return texture(t, clamp(pos, vec2(0.5), vec2(tam) - 0.5) / vec2(textureSize(t, 0)));
}
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    if (p.x >= tam.x || p.y >= tam.y)
    {
        finalColor = texelFetch(texB, p, 0);
        return;
    }
    vec2 pc = vec2(p) + 0.5;
    // Proporcion de la imagen donde ningun movimiento casa (media de la ultima mipmap de la eleccion): si es mucha
    // (giro brusco, cambio de plano), no se inventa nada: la imagen real mas cercana en el tiempo.
    if (textureLod(texV, vec2(0.5), 20.0).b > 0.2)
    {
        finalColor = alfa < 0.5 ? texelFetch(texture0, p, 0) : texelFetch(texB, p, 0);
        return;
    }
    vec4 el = texelFetch(texV, min(p / esc, tam2 - 1), 0);
    vec2 md = vec2(ivec2(round(el.rg * 255.0)) - 128) * float(esc);
    if (el.b > 0.5) // ahi algo aparece o queda tapado: la imagen real mas cercana (fundirlas dejaba doble imagen)
        finalColor = alfa < 0.5 ? muestra(texture0, pc) : muestra(texB, pc);
    else
    {
        // 8-11: desplazamiento redondeado a pixel entero (antes muestreo bilineal en posiciones fraccionarias, que
        // segun el instante del refresco promediaba vecinos: la intermedia salia borrosa). A y B siguen alineados:
        // lo que en A esta en x, en B esta en x + md.
        ivec2 s = ivec2(round(md * alfa));
        ivec2 mi = ivec2(md);
        vec4 ca = texelFetch(texture0, clamp(p - s, ivec2(0), tam - 1), 0);
        vec4 cb = texelFetch(texB, clamp(p + mi - s, ivec2(0), tam - 1), 0);
        finalColor = mix(ca, cb, alfa);
    }
}
)GLSL";

    // Las imagenes del juego se guardan con la hora en que el juego las termino y se muestran con un pequeno retraso
    // fijo: en cada refresco de la ventana se busca entre que dos imagenes cae ese instante y se crea la intermedia.
    // Asi el movimiento es regular aunque las imagenes lleguen a la ventana a destiempo.
    constexpr int kIpImagenes = 3;
    struct SfnInterpolacion
    {
        bool cargada = false;
        Shader copia{}, luma{}, muyGrueso{}, grueso{}, fino{}, mediana{}, elegir{}, mezcla{};
        RenderTexture2D img[kIpImagenes]{}, lum[kIpImagenes]{}, vecMuyGrueso{}, vecGrueso{}, vecFino{}, vecFinoM{}, elegido{}, salida{};
        double t[kIpImagenes]{};       // hora de cada imagen (s)
        uint64_t serie[kIpImagenes]{}; // numero de imagen (0: vacia)
        uint64_t series = 0;
        int ultima = 0;
        uint64_t vecA = 0, vecB = 0;   // imagenes de las que son los vectores calculados
        double retrasoMax = 0.0;       // mayor retraso reciente entre el juego y la ventana
        int texW = 0, texH = 0;
        int esc = 1;             // resolucion interna de la imagen (los vectores van en pixeles del juego)
        uint64_t claveMostrada = 0;
        uint32_t mostradas = 0;        // imagenes distintas mostradas (contador de fps de pantalla)
        // SFN 23-11: ritmo medio entre imagenes nuevas del juego; si da ~60 (menus, dialogos), no se interpola.
        double ritmo = 1.0 / 30.0;
        bool a60 = false;
        // Estadistica (registro cada 10 s).
        uint32_t estRefrescos = 0, estNuevas = 0, estIntermedias = 0, estA60 = 0;
        double estRetraso = 0.0;
        double estT0 = 0.0;
    };
    SfnInterpolacion g_ip;

    Shader ipShader(const char *cuerpo)
    {
        const std::string fs = std::string(kIpCabecera) + cuerpo;
        return LoadShaderFromMemory(nullptr, fs.c_str());
    }

    RenderTexture2D ipTextura(int w, int h, bool suave)
    {
        RenderTexture2D rt = LoadRenderTexture(w, h);
        SetTextureFilter(rt.texture, suave ? TEXTURE_FILTER_BILINEAR : TEXTURE_FILTER_POINT);
        SetTextureWrap(rt.texture, TEXTURE_WRAP_CLAMP);
        return rt;
    }

    void ipLiberar()
    {
        for (int i = 0; i < kIpImagenes; ++i)
        {
            for (RenderTexture2D *rt : {&g_ip.img[i], &g_ip.lum[i]})
                if (rt->id)
                {
                    UnloadRenderTexture(*rt);
                    *rt = RenderTexture2D{};
                }
            g_ip.serie[i] = 0;
        }
        for (RenderTexture2D *rt : {&g_ip.vecMuyGrueso, &g_ip.vecGrueso, &g_ip.vecFino, &g_ip.vecFinoM, &g_ip.elegido, &g_ip.salida})
            if (rt->id)
            {
                UnloadRenderTexture(*rt);
                *rt = RenderTexture2D{};
            }
        g_ip.texW = g_ip.texH = 0;
        g_ip.vecA = g_ip.vecB = 0;
    }

    // Un pase: dibuja en dst con el shader, leyendo t0 (texture0), tB (texB) y tV (texV).
    void ipPase(const RenderTexture2D &dst, const Shader &sh, Texture2D t0, Texture2D tB, Texture2D tV, int w, int h, int w2, int h2, float alfa = 0.0f)
    {
        BeginTextureMode(dst);
        rlDisableColorBlend();
        BeginShaderMode(sh);
        const int a[2] = {w, h}, b[2] = {w2, h2};
        SetShaderValue(sh, GetShaderLocation(sh, "tam"), a, SHADER_UNIFORM_IVEC2);
        SetShaderValue(sh, GetShaderLocation(sh, "tam2"), b, SHADER_UNIFORM_IVEC2);
        SetShaderValue(sh, GetShaderLocation(sh, "alfa"), &alfa, SHADER_UNIFORM_FLOAT);
        SetShaderValue(sh, GetShaderLocation(sh, "esc"), &g_ip.esc, SHADER_UNIFORM_INT);
        if (tB.id)
            SetShaderValueTexture(sh, GetShaderLocation(sh, "texB"), tB);
        if (tV.id)
            SetShaderValueTexture(sh, GetShaderLocation(sh, "texV"), tV);
        DrawTextureRec(t0, Rectangle{0.0f, 0.0f, static_cast<float>(dst.texture.width), static_cast<float>(dst.texture.height)}, Vector2{0.0f, 0.0f}, WHITE);
        EndShaderMode();
        rlEnableColorBlend();
        EndTextureMode();
    }

    EstadoMenu g_estMenu;
    double g_fpsT0 = 0.0;
    uint32_t g_fpsN0 = 0;
    float g_fpsPantalla = 0.0f;
    uint32_t g_fpsM0 = 0;
    float g_fps = 0.0f;
}

#if !defined(PLATFORM_VITA)
// SFN (27-12): pantalla "Actualizaciones" del lanzador (solo en la version publicada). Dibuja el estado y devuelve 1 si
// se pulsa el boton principal (actualizar o volver a probar) y 2 si se vuelve o se cancela.
static int sfnCuadroActualizar(const Entrada &en, float W, float H, const SfnActualizacion &a, int &foco)
{
    cargarFuentes();
    fondo(W, H, GetTime());
    constexpr float kW = 1152.0f, kH = 520.0f;
    const float s = std::min(W / kW, H / kH), ox = (W - kW * s) * 0.5f, oy = (H - kH * s) * 0.5f;
    const Vector2 m{(en.raton.x - ox) / s, (en.raton.y - oy) / s};
    sinCaras(true);
    rlPushMatrix();
    rlTranslatef(ox, oy, 0.0f);
    rlScalef(s, s, 1.0f);
    marco(Rectangle{10.0f, 10.0f, kW - 20.0f, kH - 20.0f});
    const char *titulo = tr("ACTUALIZACIONES", "UPDATES");
    const float tamT = 46.0f, espT = 7.0f, wT = anchoTx(g_fTitulo, titulo, tamT, espT);
    tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 34.0f, tamT, kOro, espT);
    auto centrado = [&](const char *t, float y, float tam, Color c)
    {
        const std::vector<std::string> ls = partirLineas(g_fTexto, t, tam, kW - 200.0f);
        for (size_t i = 0; i < ls.size() && i < 4; ++i)
            tx(g_fTexto, ls[i].c_str(), (kW - anchoTx(g_fTexto, ls[i].c_str(), tam)) * 0.5f, y + static_cast<float>(i) * (tam + 5.0f), tam, c);
    };
    char t[320];
    const char *principal = nullptr, *volver = tr("VOLVER", "BACK");
    bool barra = false;
    switch (a.fase)
    {
    case kSfnActBuscando:
        centrado(tr("Buscando en GitHub si hay una versión nueva...", "Checking GitHub for a new version..."), 170.0f, 26.0f, kOroClaro);
        volver = tr("CANCELAR", "CANCEL");
        break;
    case kSfnActAlDia:
        centrado(tr("Tienes la última versión", "You have the latest version"), 160.0f, 28.0f, Color{150, 230, 150, 255});
        std::snprintf(t, sizeof t, tr("Esta es la v%s y no hay ninguna más nueva en GitHub.", "This is v%s and there is nothing newer on GitHub."), sfnVersionActual().c_str());
        centrado(t, 214.0f, 22.0f, kTextoClaro);
        break;
    case kSfnActHayNueva:
        std::snprintf(t, sizeof t, tr("Hay una versión nueva: v%s", "New version available: v%s"), a.version.c_str());
        centrado(t, 130.0f, 28.0f, kOroClaro);
        std::snprintf(t, sizeof t, tr("Tienes la v%s. Se descargarán %.0f MB de GitHub y el programa se volverá a abrir solo.",
                                      "You have v%s. %.0f MB will be downloaded from GitHub and the program will reopen by itself."), sfnVersionActual().c_str(), a.megas);
        centrado(t, 184.0f, 22.0f, kTextoClaro);
        centrado(tr("Tus partidas, tus opciones y las texturas, vídeos y voces que hayas creado no se tocan. Si juegas en español, conserva la ISO: puede hacer falta para preparar otra vez los textos.",
                    "Your saves, your settings and the textures, videos and voices you have made are not touched. If you play in Spanish, keep the ISO: it may be needed to prepare the text again."),
                 262.0f, 20.0f, kTextoGris);
        principal = tr("ACTUALIZAR", "UPDATE");
        break;
    case kSfnActDescargando:
        std::snprintf(t, sizeof t, tr("Descargando la v%s", "Downloading v%s"), a.version.c_str());
        centrado(t, 150.0f, 26.0f, kOroClaro);
        std::snprintf(t, sizeof t, "%.1f / %.1f MB", a.megas * a.progreso, a.megas);
        centrado(t, 200.0f, 21.0f, kTextoClaro);
        barra = true;
        volver = tr("CANCELAR", "CANCEL");
        break;
    case kSfnActExtrayendo:
        centrado(tr("Descarga comprobada. Descomprimiendo...", "Download verified. Unzipping..."), 150.0f, 26.0f, kOroClaro);
        barra = true;
        volver = tr("CANCELAR", "CANCEL");
        break;
    case kSfnActInstalando:
        centrado(tr("Cambiando los ficheros del programa. No lo cierres.", "Replacing the program files. Do not close it."), 150.0f, 26.0f, kOroClaro);
        barra = true;
        volver = nullptr;
        break;
    case kSfnActInstalada:
        std::snprintf(t, sizeof t, tr("Actualizado a la v%s", "Updated to v%s"), a.version.c_str());
        centrado(t, 170.0f, 28.0f, Color{150, 230, 150, 255});
        centrado(tr("Abriendo la versión nueva...", "Opening the new version..."), 224.0f, 22.0f, kTextoClaro);
        volver = nullptr;
        break;
    case kSfnActError:
        centrado(tr("No se ha podido actualizar", "The update could not be done"), 140.0f, 28.0f, Color{255, 150, 130, 255});
        centrado(a.error.c_str(), 196.0f, 22.0f, kTextoClaro);
        principal = tr("PROBAR OTRA VEZ", "TRY AGAIN");
        break;
    default: break;
    }
    if (barra)
    {
        const Rectangle r{176.0f, 262.0f, kW - 352.0f, 26.0f};
        DrawRectangleRec(r, Color{24, 30, 64, 255});
        DrawRectangleRec(Rectangle{r.x + 2.0f, r.y + 2.0f, (r.width - 4.0f) * std::clamp(a.progreso, 0.0f, 1.0f), r.height - 4.0f}, kOro);
        DrawRectangleLinesEx(r, 1.0f, kOroOscuro);
        std::snprintf(t, sizeof t, "%d %%", static_cast<int>(std::clamp(a.progreso, 0.0f, 1.0f) * 100.0f));
        centrado(t, 300.0f, 21.0f, WHITE);
    }
    // Botones: el principal (si lo hay) y volver o cancelar.
    int res = 0;
    const char *nombres[2] = {principal, volver};
    const int cuantos = (principal ? 1 : 0) + (volver ? 1 : 0);
    if (cuantos == 2 && en.dh)
        foco ^= 1;
    if (!principal)
        foco = 1;
    float x = (kW - (static_cast<float>(cuantos) * 330.0f - 30.0f)) * 0.5f;
    for (int b = 0; b < 2; ++b)
    {
        if (!nombres[b])
            continue;
        const Rectangle r{x, 400.0f, 300.0f, 58.0f};
        x += 330.0f;
        const bool encima = CheckCollisionPointRec(m, r);
        if (encima && en.ratonMovido)
            foco = b;
        const bool con = foco == b;
        DrawRectangleGradientV(static_cast<int>(r.x), static_cast<int>(r.y), static_cast<int>(r.width), static_cast<int>(r.height),
                               b == 0 ? (con ? Color{255, 238, 180, 255} : Color{206, 172, 98, 255}) : (con ? Color{52, 62, 116, 255} : Color{28, 34, 72, 255}),
                               b == 0 ? (con ? Color{214, 170, 84, 255} : Color{140, 106, 50, 255}) : Color{14, 18, 42, 255});
        DrawRectangleLinesEx(r, 1.0f, con ? kOroClaro : kOroOscuro);
        if (con)
            DrawRectangleLinesEx(Rectangle{r.x - 4.0f, r.y - 4.0f, r.width + 8.0f, r.height + 8.0f}, 1.0f, conAlfa(kOro, 150));
        botonTexto(nombres[b], r, b == 0 ? Color{34, 24, 8, 255} : con ? kOroClaro : kTextoClaro, 25.0f);
        if ((encima && en.clic) || (con && en.aceptar))
            res = b + 1;
    }
    if (volver && en.cancelar)
        res = 2;
    rlPopMatrix();
    sinCaras(false);
    return res;
}

// Devuelve 0 para volver al lanzador y -1 si hay que cerrar el programa (ventana cerrada o version nueva abierta).
static int sfnPantallaActualizar()
{
    const bool ingles = g_op.idioma == 0;
    int foco = 0;
    double tInstalada = -1.0;
    sfnActualizarBuscar(ingles);
    while (true)
    {
        const SfnActualizacion a = sfnActualizarEstado();
        if (WindowShouldClose())
        {
            sfnActualizarCancelar(); // si esta cambiando ficheros, espera a que acabe
            return -1;
        }
        BeginDrawing();
        const int r = sfnCuadroActualizar(leerEntrada(), static_cast<float>(GetScreenWidth()), static_cast<float>(GetScreenHeight()), a, foco);
        EndDrawing();
        if (a.fase == kSfnActInstalada)
        {
            if (tInstalada < 0.0)
                tInstalada = GetTime();
            if (GetTime() - tInstalada > 1.5)
            {
                sfnOpcionesGuardar();
                sfnActualizarReiniciar();
                return -1;
            }
            continue;
        }
        if (r == 2)
        {
            sfnActualizarCancelar();
            if (sfnActualizarEstado().fase == kSfnActInstalada)
                continue; // se pulso cancelar justo cuando ya se estaba instalando
            return 0;
        }
        if (r == 1 && a.fase == kSfnActHayNueva)
        {
            foco = 1;
            sfnActualizarInstalar(ingles);
        }
        else if (r == 1 && a.fase == kSfnActError)
            sfnActualizarBuscar(ingles);
    }
}
#endif

bool sfnLanzadorCaptura()
{
    static const bool s = existe("sfn_lanzador_captura.txt");
    return s;
}

// Prueba sin ventana visible: imagenes del lanzador (en los dos idiomas y con un desplegable abierto) y del menu de la
// partida. No guarda nada en options.ini.
static void sfnLanzadorCapturar()
{
    g_opcionesPrueba = true;
    const int w = 1440, h = 900; // 23-11: tamano del lanzador en un monitor de 1080 (antes 1184x740)
    RenderTexture2D rt = LoadRenderTexture(w, h);
    auto foto = [&](const char *nombre, bool enPartida, EstadoMenu st)
    {
        bool cambio = false;
        BeginTextureMode(rt);
        if (enPartida)
        {
            // Algo parecido a una imagen del juego debajo, oscurecida como en la partida.
            DrawRectangleGradientV(0, 0, w, h, Color{90, 140, 90, 255}, Color{60, 80, 120, 255});
            DrawRectangle(0, 0, w, h, Color{0, 0, 10, 170});
        }
        else
            fondo(static_cast<float>(w), static_cast<float>(h), 1.0);
        menuTodo(Entrada{}, static_cast<float>(w), static_cast<float>(h), enPartida, st, cambio);
        EndTextureMode();
        Image im = LoadImageFromTexture(rt.texture);
        ImageFlipVertical(&im);
        ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8);
        ExportImage(im, nombre);
        UnloadImage(im);
    };
    EstadoMenu st;
    const int nFilas = static_cast<int>(filas(false).size());
    g_op.idioma = 1;
    st.sel = nFilas;
    foto("lanzador_es.png", false, st);
    st.sel = 7;
    st.abierto = 7;
    st.resaltado = 2;
    foto("lanzador_es_desplegable.png", false, st);
    // 2-12: desplegable de la proporcion (con 21:9), en los dos idiomas.
    {
        const std::vector<Fila> fs = filas(false);
        for (int i = 0; i < static_cast<int>(fs.size()); ++i)
            if (fs[static_cast<size_t>(i)].valor == &g_op.proporcion)
            {
                EstadoMenu sp;
                sp.sel = i;
                sp.abierto = i;
                sp.resaltado = 2;
                foto("lanzador_es_proporcion.png", false, sp);
                g_op.idioma = 0;
                foto("lanzador_en_proporcion.png", false, sp);
                g_op.idioma = 1;
            }
    }
    g_op.idioma = 0;
    st = EstadoMenu{};
    st.sel = 4;
    foto("lanzador_en.png", false, st);
    g_op.idioma = 1;
    st = EstadoMenu{};
    st.sel = 2;
    foto("lanzador_partida_es.png", true, st);
    // Submenu "Configurar mando": en los dos idiomas, esperando un boton y dentro de la partida.
    st = EstadoMenu{};
    st.enMando = true;
    st.mf = 4;
    st.mk = 0;
    foto("lanzador_mando_es.png", false, st);
    g_op.idioma = 0;
    st.mf = 5;
    st.mk = 1;
    foto("lanzador_mando_en.png", false, st);
    g_op.idioma = 1;
    st.mf = 4;
    st.mk = 0;
    st.captura = 14;
    st.capturaTipo = 0;
    st.capturaT0 = GetTime();
    foto("lanzador_mando_es_espera.png", false, st);
    st.captura = -1;
    st.mf = kMandoFilas;
    foto("lanzador_partida_mando_es.png", true, st);
    // Pantalla "Mejorar version" (23-11), en los dos idiomas.
    st = EstadoMenu{};
    st.enMejorar = true;
    st.instaladoT = -100.0;
    st.ms = 1;
    foto("lanzador_mejorar_es.png", false, st);
    g_op.idioma = 0;
    st.instaladoT = -100.0;
    st.ms = 6;
    foto("lanzador_mejorar_en.png", false, st);
    g_op.idioma = 1;
    // 19-12: la misma en la partida y el desplegable del doblaje.
    st.instaladoT = -100.0;
    st.ms = 5;
    foto("lanzador_partida_mejorar_es.png", true, st);
    for (int l = 0; l < 2; ++l)
    {
        g_op.idioma = l;
        const std::vector<Fila> fs = filas(true);
        for (int i = 0; i < static_cast<int>(fs.size()); ++i)
            if (fs[static_cast<size_t>(i)].valor == &g_op.doblaje)
            {
                EstadoMenu sd;
                sd.sel = sd.abierto = i;
                foto(l ? "lanzador_partida_doblaje_es.png" : "lanzador_partida_doblaje_en.png", true, sd);
            }
    }
    // Con "mejora N [origen]" en sfn_lanzador_captura.txt: hace de verdad el paso N (0 herramientas ... 4 voces) sin
    // ventana y captura la pantalla a los 6 s y al terminar (como mucho 15 min).
    int pasoPrueba = -1;
    std::string origenPrueba;
    if (FILE *f = std::fopen("sfn_lanzador_captura.txt", "r"))
    {
        char pal[32] = {}, ori[260] = {};
        const int n = std::fscanf(f, "%31s %d %259[^\r\n]", pal, &pasoPrueba, ori);
        origenPrueba = ori;
        if (n < 2 || std::strcmp(pal, "mejora") != 0)
            pasoPrueba = -1;
        std::fclose(f);
    }
    if (pasoPrueba >= 0)
    {
        std::string err;
        if (!sfnMejoraIniciar(pasoPrueba, origenPrueba == "reparar" ? kSfnTexReparar : kSfnTexRapida, false, err, origenPrueba))
            std::fprintf(stderr, "[sfn:opciones] prueba de mejora: %s\n", err.c_str());
        st = EstadoMenu{};
        st.enMejorar = true;
        st.instaladoT = -100.0;
        st.ms = pasoPrueba;
        foto("lanzador_mejorar_es.png", false, st); // arma g_mejEnCursoAntes
        const double t0 = GetTime();
        bool marcha = false;
        while (GetTime() - t0 < 900.0)
        {
            WaitTime(0.5);
            const SfnMejoraEstado e = sfnMejoraEstado();
            if (!marcha && GetTime() - t0 > 6.0)
            {
                foto("lanzador_mejorar_marcha_es.png", false, st);
                marcha = true;
            }
            if (!e.enCurso)
                break;
        }
        sfnMejoraCancelar();
        foto("lanzador_mejorar_fin_es.png", false, st);
        std::fprintf(stderr, "[sfn:opciones] prueba de mejora: %.0f s\n", GetTime() - t0);
    }
#if !defined(PLATFORM_VITA)
    // SFN (27-12): pantalla de actualizaciones en todos sus estados. Con "actualiza [cancela]" en
    // sfn_lanzador_captura.txt hace ademas una actualizacion de verdad (ver sfn_actualizar_prueba.txt en sfn_update.cpp).
    {
        auto cuadro = [&](const std::string &nombre, const SfnActualizacion &a, int foco)
        {
            BeginTextureMode(rt);
            sfnCuadroActualizar(Entrada{}, static_cast<float>(w), static_cast<float>(h), a, foco);
            EndTextureMode();
            Image im = LoadImageFromTexture(rt.texture);
            ImageFlipVertical(&im);
            ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8);
            ExportImage(im, nombre.c_str());
            UnloadImage(im);
        };
        char pal[32] = {}, op[32] = {};
        if (FILE *f = std::fopen("sfn_lanzador_captura.txt", "r"))
        {
            if (std::fscanf(f, "%31s %31s", pal, op) < 1)
                pal[0] = 0;
            std::fclose(f);
        }
        if (std::strcmp(pal, "actualiza") != 0)
        {
            SfnActualizacion a;
            a.version = "1.03";
            a.megas = 48.8;
            a.progreso = 0.37f;
            for (int l = 0; l < 2; ++l)
            {
                g_op.idioma = l;
                for (int fase = kSfnActBuscando; fase <= kSfnActError; ++fase)
                {
                    a.fase = fase;
                    a.error = tr("No se ha podido conectar con GitHub. Mira que haya conexión a Internet y prueba otra vez. (12007)",
                                 "Could not connect to GitHub. Check the Internet connection and try again. (12007)");
                    cuadro(std::string("lanzador_actualizar_") + (l ? "es_" : "en_") + std::to_string(fase) + ".png", a, 0);
                }
            }
        }
        else
        {
            const bool cancela = std::strcmp(op, "cancela") == 0;
            auto esperar = [](int f1, int f2)
            {
                const double t0 = GetTime();
                while (GetTime() - t0 < 120.0)
                {
                    const int f = sfnActualizarEstado().fase;
                    if (f != f1 && f != f2 && f != kSfnActExtrayendo && f != kSfnActInstalando)
                        break;
                    WaitTime(0.02);
                }
            };
            sfnActualizarBuscar(g_op.idioma == 0);
            esperar(kSfnActBuscando, kSfnActBuscando);
            SfnActualizacion a = sfnActualizarEstado();
            std::fprintf(stderr, "[sfn:actualizar] prueba: buscar -> fase %d version '%s' %.1f MB '%s'\n", a.fase, a.version.c_str(), a.megas, a.error.c_str());
            if (a.fase == kSfnActHayNueva)
            {
                sfnActualizarInstalar(g_op.idioma == 0);
                if (cancela)
                {
                    WaitTime(0.5);
                    sfnActualizarCancelar();
                }
                esperar(kSfnActDescargando, kSfnActDescargando);
                a = sfnActualizarEstado();
                std::fprintf(stderr, "[sfn:actualizar] prueba: instalar -> fase %d '%s'\n", a.fase, a.error.c_str());
                if (a.fase == kSfnActInstalada)
                    std::fprintf(stderr, "[sfn:actualizar] prueba: reiniciar -> %d\n", sfnActualizarReiniciar() ? 1 : 0);
            }
        }
        g_op.idioma = 1;
    }
#endif
    UnloadRenderTexture(rt);
    std::fprintf(stderr, "[sfn:opciones] capturas del lanzador guardadas\n");
}

// SFN (17-11): pantalla de "preparando los datos del juego" (copia de la ISO y parche), con su barra, o el error.
static void sfnDibujarPreparacion(float W, float H, const SfnPreparacion &p)
{
    cargarFuentes();
    fondo(W, H, GetTime());
    constexpr float kW = 1152.0f, kH = 520.0f;
    const float s = std::min(W / kW, H / kH);
    sinCaras(true);
    rlPushMatrix();
    rlTranslatef((W - kW * s) * 0.5f, (H - kH * s) * 0.5f, 0.0f);
    rlScalef(s, s, 1.0f);
    marco(Rectangle{10.0f, 10.0f, kW - 20.0f, kH - 20.0f});
    const char *titulo = "SHINING FORCE NEO";
    const float tamT = 46.0f, espT = 7.0f, wT = anchoTx(g_fTitulo, titulo, tamT, espT);
    tx(g_fTitulo, titulo, (kW - wT) * 0.5f, 34.0f, tamT, kOro, espT);
    auto centrado = [&](const char *t, float y, float tam, Color c)
    {
        const std::vector<std::string> ls = partirLineas(g_fTexto, t, tam, kW - 200.0f);
        for (size_t i = 0; i < ls.size() && i < 4; ++i)
            tx(g_fTexto, ls[i].c_str(), (kW - anchoTx(g_fTexto, ls[i].c_str(), tam)) * 0.5f, y + static_cast<float>(i) * (tam + 4.0f), tam, c);
    };
    if (p.estado == 3)
    {
        centrado(tr("No se han podido preparar los datos del juego", "The game data could not be prepared"), 140.0f, 26.0f, Color{255, 150, 130, 255});
        centrado(p.error.c_str(), 200.0f, 21.0f, kTextoClaro);
        centrado(tr("Pulsa Intro o haz clic para volver.", "Press Enter or click to go back."), 400.0f, 18.0f, kTextoGris);
    }
    else
    {
        centrado(tr("Preparando los datos del juego", "Preparing the game data"), 140.0f, 26.0f, kOroClaro);
        centrado(p.fase.c_str(), 200.0f, 20.0f, kTextoClaro);
        const Rectangle barra{176.0f, 262.0f, kW - 352.0f, 26.0f};
        DrawRectangleRec(barra, Color{24, 30, 64, 255});
        DrawRectangleRec(Rectangle{barra.x + 2.0f, barra.y + 2.0f, (barra.width - 4.0f) * std::clamp(p.progreso, 0.0f, 1.0f), barra.height - 4.0f}, kOro);
        DrawRectangleLinesEx(barra, 1.0f, kOroOscuro);
        char pc[16];
        std::snprintf(pc, sizeof pc, "%d %%", static_cast<int>(std::clamp(p.progreso, 0.0f, 1.0f) * 100.0f));
        centrado(pc, 300.0f, 21.0f, WHITE);
        centrado(tr("Solo se hace la primera vez (y al elegir español por primera vez). La ISO no se modifica.",
                    "This is only done the first time (and the first time Spanish is chosen). The ISO is not modified."),
                 380.0f, 18.0f, kTextoGris);
    }
    rlPopMatrix();
    sinCaras(false);
}

// SFN (17-11): version publicada: antes de jugar, los datos del juego (juego\, y juego_es\ en espanol) tienen que estar
// preparados a partir de la ISO del jugador. Devuelve 1 si se puede jugar, 0 si hay que volver al lanzador y -1 si se
// cerro la ventana.
static int sfnPrepararDatos(EstadoMenu &est)
{
    if (sfnDatosListos(g_op.idioma))
        return 1;
    const bool ingles = g_op.idioma == 0;
    // Sin ISO valida: se pide (dialogo de Windows).
    if (sfnRutaIso().empty() || !sfnComprobarIso(sfnRutaIso(), ingles).empty())
    {
        const std::string r = sfnElegirIsoDialogo(ingles);
        if (!r.empty())
        {
            sfnRutaIso() = r;
            sfnOpcionesGuardar();
        }
        actualizarIso();
        if (!g_iso.valida)
        {
            est.sel = 0; // en la fila de la ISO, con su ayuda (el motivo) a la vista
            est.abierto = -1;
            return 0;
        }
    }
    sfnPrepararIniciar(sfnRutaIso(), g_op.idioma, ingles);
    while (true)
    {
        if (WindowShouldClose())
        {
            sfnPrepararCancelar();
            return -1;
        }
        const SfnPreparacion p = sfnPrepararEstado();
        BeginDrawing();
        sfnDibujarPreparacion(static_cast<float>(GetScreenWidth()), static_cast<float>(GetScreenHeight()), p);
        EndDrawing();
        if (p.estado == 2)
        {
            actualizarIso();
            return 1;
        }
        if (p.estado == 3)
        {
            const Entrada en = leerEntrada();
            if (en.aceptar || en.cancelar || en.clic)
            {
                actualizarIso();
                return 0;
            }
        }
    }
}

bool sfnLanzador()
{
    g_dibujoAlArrancar = g_op.dibujo == 0;
    if (sfnLanzadorCaptura())
    {
        if (sfnModoRelease())
            actualizarIso();
        sfnLanzadorCapturar();
        return false;
    }
    // Version publicada: sin los datos del juego preparados, el lanzador sale siempre (hay que elegir la ISO).
    if (sfnModoRelease())
        actualizarIso();
    if (!g_op.lanzador && !(sfnModoRelease() && !sfnDatosListos(g_op.idioma)))
        return true;
    // Ventana del lanzador: 16:10 en el centro del monitor.
    const int mon = GetCurrentMonitor();
    // 23-11: mas grande (antes 740 de alto como mucho): 16:10, hasta 1000 de alto y sin salirse del monitor.
    int h = std::min(1000, GetMonitorHeight(mon) - 90), w = h * 16 / 10;
    if (w > GetMonitorWidth(mon) - 60)
    {
        w = GetMonitorWidth(mon) - 60;
        h = w * 10 / 16;
    }
    SetWindowSize(w, h);
    SetWindowPosition((GetMonitorWidth(mon) - w) / 2, (GetMonitorHeight(mon) - h) / 2);
    SetWindowTitle(tr("Shining Force Neo - Configuración", "Shining Force Neo - Settings"));
    EstadoMenu est;
    est.sel = static_cast<int>(filas(false).size()); // en JUGAR
    bool jugar = false;
    // Pruebas automaticas (autopad.txt): captura del lanzador y "Jugar" a los 2 s. No en la version publicada.
    const bool prueba = !sfnModoRelease() && (existe("autopad.txt") || existe("autopad_exacto.txt")); // 7-11: tambien la grabacion exacta
    const double t0 = GetTime();
    int cuadro = 0;
    int idiomaAntes = g_op.idioma;
    while (!WindowShouldClose())
    {
        bool cambio = false;
        BeginDrawing();
        const float W = static_cast<float>(GetScreenWidth()), H = static_cast<float>(GetScreenHeight());
        fondo(W, H, GetTime());
        Boton b = menuTodo(leerEntrada(), W, H, false, est, cambio);
        EndDrawing();
        if (prueba && ++cuadro == 30 && existe("sfn_capturas.txt"))
            TakeScreenshot("lanzador.png");
        if (prueba && GetTime() - t0 > 2.0)
            b = kJugar;
        if (cambio)
            sfnOpcionesGuardar();
        if (sfnModoRelease() && g_op.idioma != idiomaAntes)
        {
            idiomaAntes = g_op.idioma;
            actualizarIso(); // los textos de la fila de la ISO van en el idioma elegido
        }
        if (b == kElegirIso)
        {
            const std::string r = sfnElegirIsoDialogo(g_op.idioma == 0);
            if (!r.empty())
            {
                sfnRutaIso() = r;
                sfnOpcionesGuardar();
            }
            actualizarIso();
            continue;
        }
#if !defined(PLATFORM_VITA)
        if (b == kActualizar)
        {
            if (sfnPantallaActualizar() < 0)
                break;
            continue;
        }
#endif
        if (b == kJugar && sfnModoRelease())
        {
            const int r = sfnPrepararDatos(est);
            if (r < 0)
                break;
            if (r == 0)
                continue;
        }
        if (b == kJugar)
        {
            jugar = true;
            break;
        }
        if (b == kSalir)
            break;
    }
    SetWindowTitle("Shining Force Neo");
    sfnOpcionesGuardar();
    g_dibujoAlArrancar = g_op.dibujo == 0;
    return jugar;
}

// SFN (27-12): "Cargando" mientras la grafica prepara los programas de dibujo (sfnGsGpuPreparar). Casi siempre dura una
// decima; tras actualizar el juego o el driver, de 10 s a 1 min. El aviso largo solo sale si tarda mas de medio segundo.
// Hay drivers que hacen esperar a las ordenes de dibujo de un contexto mientras otro compila: si un cuadro tarda mas de
// 1 s, se deja de dibujar y solo se atiende a la ventana, para que Windows no la de por colgada.
void sfnPantallaCargando(void (*trabajo)())
{
    auto dibujar = [](double t)
    {
        cargarFuentes();
        BeginDrawing();
        const float W = static_cast<float>(GetScreenWidth()), H = static_cast<float>(GetScreenHeight());
        const float s = std::min(W / 1152.0f, H / 720.0f);
        fondo(W, H, GetTime());
        auto centrado = [&](const char *txt, float y, float tam, Color c)
        { tx(g_fTexto, txt, (W - anchoTx(g_fTexto, txt, tam * s)) * 0.5f, H * 0.5f + y * s, tam * s, c); };
        centrado(tr("Cargando...", "Loading..."), -40.0f, 34.0f, kOroClaro);
        if (t > 0.5)
        {
            centrado(tr("La tarjeta gráfica está preparando el juego. Puede tardar un minuto.",
                        "The graphics card is getting the game ready. This can take a minute."), 20.0f, 22.0f, kTextoClaro);
            centrado(tr("Solo pasa la primera vez y después de actualizar.", "This only happens the first time and after an update."), 52.0f, 19.0f, kTextoGris);
            const float an = 320.0f * s, x = (W - an) * 0.5f, y = H * 0.5f + 104.0f * s, tr3 = an * 0.25f;
            const float f = 0.5f - 0.5f * std::cos(static_cast<float>(t) * 2.0f);
            DrawRectangleRec(Rectangle{x, y, an, 6.0f * s}, Color{24, 30, 64, 255});
            DrawRectangleRec(Rectangle{x + (an - tr3) * f, y, tr3, 6.0f * s}, kOro);
        }
        EndDrawing();
    };
    dibujar(0.0);
    dibujar(0.0);
    std::atomic<bool> listo{false};
    std::thread h([&] { trabajo(); listo.store(true, std::memory_order_release); });
    const auto t0 = std::chrono::steady_clock::now();
    auto seg = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    double peor = 0.0;
    int cuadros = 0;
    bool dibujo = true, capturada = false;
    while (!listo.load(std::memory_order_acquire))
    {
        const double a = seg();
        if (dibujo && a > 0.5)
        {
            dibujar(a);
            ++cuadros;
            if (!capturada && a > 3.0 && !sfnModoRelease() && existe("sfn_capturas.txt"))
            {
                capturada = true;
                TakeScreenshot("cargando.png");
            }
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            PollInputEvents();
        }
        const double dur = seg() - a;
        peor = std::max(peor, dur);
        if (dur > 1.0 && !capturada)
            dibujo = false;
        if (WindowShouldClose()) // la preparacion no se puede cortar a medias; las opciones ya estan guardadas
        {
            std::fflush(stderr);
            std::_Exit(0);
        }
    }
    h.join();
    std::fprintf(stderr, "[sfn:cargando] %.1f s, %d cuadros, la mayor espera %.2f s\n", seg(), cuadros, peor);
}

// 16:9 durante la partida: el parche de PCSX2 cambia el aspecto que el juego guarda en cada camara al crearla
// (FUN_001a8f90, campo +0xAC). Las camaras ya creadas se apuntan aqui para cambiarles el aspecto al momento al
// cambiar la opcion (si no, el cambio no se veria hasta la siguiente zona y la imagen saldria deformada mientras).
namespace
{
    std::mutex g_camMtx;
    std::vector<uint32_t> g_camaras;
    uint8_t *g_camRdram = nullptr;
    // Aspecto por modo (0 4:3, 1 16:9, 2 21:9): camaras normales (FUN_001a8f90) y las que FUN_0029dce0 pone a 1,6.
    constexpr uint32_t kAspecto[3] = {0x3FB6DB6Eu, 0x3FF3CF35u, 0x40228A29u};
    constexpr uint32_t kAspecto16[3] = {0x3FCCCCCDu, 0x401FCCCDu, 0x40555555u};

    void actualizarCamaras(int de, int a)
    {
        std::lock_guard<std::mutex> l(g_camMtx);
        if (!g_camRdram)
            return;
        de = std::clamp(de, 0, 2);
        a = std::clamp(a, 0, 2);
        uint32_t cambiadas = 0;
        for (uint32_t dir : g_camaras)
        {
            uint32_t v = 0;
            const uint32_t fis = (dir + 0xACu) & 0x01FFFFFCu;
            std::memcpy(&v, g_camRdram + fis, 4);
            // solo si sigue siendo una camara (la memoria pudo reutilizarse)
            const uint32_t nuevo = v == kAspecto[de] ? kAspecto[a] : (v == kAspecto16[de] ? kAspecto16[a] : 0u);
            if (nuevo)
            {
                std::memcpy(g_camRdram + fis, &nuevo, 4);
                ++cambiadas;
            }
        }
        std::fprintf(stderr, "[sfn:camaras] aspecto %s en %u de %zu camaras\n", a == 2 ? "21:9" : (a == 1 ? "16:9" : "4:3"), cambiadas, g_camaras.size());
    }
}

void sfnRegistrarCamara(uint8_t *rdram, uint32_t direccion)
{
    std::lock_guard<std::mutex> l(g_camMtx);
    g_camRdram = rdram;
    if (std::find(g_camaras.begin(), g_camaras.end(), direccion) != g_camaras.end())
        return;
    if (g_camaras.size() >= 64u)
        g_camaras.erase(g_camaras.begin());
    g_camaras.push_back(direccion);
}

void sfnOpcionesAplicar(bool primeraVez)
{
    const int ancha = g_op.proporcion == 1 ? 1 : (g_op.proporcion == 2 ? 2 : 0); // 2-12: 2 = 21:9
    if (ancha != g_sfnPantallaAncha)
        actualizarCamaras(g_sfnPantallaAncha, ancha);
    g_sfnPantallaAncha = ancha;
    g_sfnInterfazCorregida = g_op.interfaz == 0 ? 1 : 0;
    if (IsWindowReady())
    {
        if (primeraVez)
            ajustarVentana(true);
        // Con el dibujo en GPU la espera de la sincronia vertical de la ventana bloquea tambien la cola de la tarjeta
        // que usa el hilo del GS (medido: 4 fps). Ya no es una opcion: solo se aplicaria con el dibujo por CPU.
        // SFN (28-11): sfn_vsync_prueba.txt = vsync tambien con el dibujo en GPU (para medir si sigue frenando).
        if ((g_op.vsync && !g_dibujoAlArrancar) || existe("sfn_vsync_prueba.txt"))
            SetWindowState(FLAG_VSYNC_HINT);
        else
            ClearWindowState(FLAG_VSYNC_HINT);
    }
    if (IsAudioDeviceReady())
        SetMasterVolume(static_cast<float>(g_op.volumen) / 100.0f);
    // Los videos se omiten si existe saltar_videos.txt (lo consulta el reproductor antes de cada video).
    if (g_op.saltarVideos)
    {
        if (!existe("saltar_videos.txt"))
            if (FILE *f = std::fopen("saltar_videos.txt", "w"))
                std::fclose(f);
    }
    else if (existe("saltar_videos.txt"))
        std::remove("saltar_videos.txt");
}

void sfnTeclasPartida()
{
    // Pruebas automaticas (sfn_prueba_menu.txt, "abrir [cerrar]" en segundos; vacio: 100): abre el menu de opciones y,
    // si se indica, lo cierra.
    static double s_menuAbrir = -1.0, s_menuCerrar = -1.0;
    static const bool s_pruebaMenu = [] {
        FILE *f = std::fopen("sfn_prueba_menu.txt", "r");
        if (!f)
            return false;
        s_menuAbrir = 100.0;
        double a = 0.0, c = 0.0;
        const int n = std::fscanf(f, "%lf %lf", &a, &c);
        if (n >= 1)
            s_menuAbrir = a;
        if (n == 2)
            s_menuCerrar = c;
        std::fclose(f);
        return true;
    }();
    if (s_pruebaMenu && s_menuAbrir >= 0.0 && GetTime() > s_menuAbrir)
    {
        s_menuAbrir = -1.0;
        g_sfnMenuAbierto.store(true);
    }
    if (s_pruebaMenu && s_menuAbrir < 0.0 && s_menuCerrar >= 0.0 && GetTime() > s_menuCerrar)
    {
        s_menuCerrar = -1.0;
        g_sfnMenuAbierto.store(false);
    }
    // Pruebas automaticas (sfn_prueba_ancho.txt con "segundos"): a esa hora cambia entre 4:3 y 16:9 panoramica, como
    // desde el menu (sin guardar).
    static int s_pruebaAncho = [] { int s = -1; if (FILE *f = std::fopen("sfn_prueba_ancho.txt", "r")) { if (std::fscanf(f, "%d", &s) != 1) s = -1; std::fclose(f); } return s; }();
    if (s_pruebaAncho >= 0 && GetTime() > s_pruebaAncho)
    {
        s_pruebaAncho = -1;
        g_op.proporcion = g_op.proporcion == 1 ? 0 : 1;
        sfnOpcionesAplicar(false);
        ajustarVentana();
    }
    // F1, o el boton del mando elegido en "Configurar mando" (por defecto Start + Select), abre y cierra el menu. Esc lo
    // trata el propio menu (cierra primero el desplegable abierto, si lo hay). Mientras el submenu espera un boton
    // para una accion, el del menu no cuenta.
    const bool botonMenu = sfnMandoMenuPulsado() && g_estMenu.captura < 0;
    if (IsKeyPressed(KEY_F1) || botonMenu)
    {
        g_estMenu.abierto = g_estMenu.arrastra = g_estMenu.captura = -1;
        g_estMenu.enMando = g_estMenu.enMejorar = g_estMenu.arrastraZona = false;
        g_sfnMenuAbierto.store(!g_sfnMenuAbierto.load());
    }
    if (IsKeyPressed(KEY_F11)) // (Alt+Intro no: Intro es START del mando)
    {
        g_op.pantalla ^= 1;
        ajustarVentana();
        sfnOpcionesGuardar();
    }
}

unsigned int sfnInterpolar(unsigned int texId, int texW, int texH, int w, int h, bool nueva, int esc)
{
    esc = std::clamp(esc, 1, 4);
    SfnInterpolacion &ip = g_ip;
    const double ahora = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    ++ip.estRefrescos;
    if (ahora - ip.estT0 >= 10.0)
    {
        if (ip.estT0 > 0.0)
            std::fprintf(stderr, "[sfn:interp] refrescos=%u nuevas=%u intermedias=%u sin_intermedia_por_ir_a_60=%u retraso_medio=%.1fms espera=%.1fms\n", ip.estRefrescos,
                         ip.estNuevas, ip.estIntermedias, ip.estA60, ip.estNuevas ? ip.estRetraso / ip.estNuevas * 1000.0 : 0.0,
                         std::clamp(ip.retrasoMax + 0.006, 0.010, 0.060) * 1000.0);
        ip.estRefrescos = ip.estNuevas = ip.estIntermedias = ip.estA60 = 0;
        ip.estRetraso = 0.0;
        ip.estT0 = ahora;
    }

    if (g_op.fotogramas != 1 || w < 16 || h < 16 || w > texW || h > texH)
    {
        if (ip.texW)
            ipLiberar();
        if (nueva)
        {
            ++ip.mostradas;
            ++ip.estNuevas;
        }
        return texId;
    }
    if (!ip.cargada)
    {
        ip.cargada = true;
        ip.copia = ipShader(kIpCopia);
        ip.luma = ipShader(kIpLuma);
        ip.muyGrueso = ipShader(kIpMuyGrueso);
        ip.grueso = ipShader(kIpGrueso);
        ip.mediana = ipShader(kIpMediana);
        ip.fino = ipShader(kIpFino);
        ip.elegir = ipShader(kIpElegir);
        ip.mezcla = ipShader(kIpMezcla);
    }
    // SFN (13-11): si llega una imagen de otro tamano (p. ej. la nativa porque la ampliada se ha retrasado un momento),
    // no se tiran las 12 texturas de trabajo a la primera: se muestra esa imagen tal cual y solo se rehacen si el tamano
    // nuevo dura ~0,75 s. Antes cada parpadeo de este tipo las destruia y las volvia a crear dos veces seguidas.
    // sfn_interp_sin_histeresis.txt vuelve a lo de antes.
    {
        static const bool s_histeresis = [] { FILE *f = std::fopen("sfn_interp_sin_histeresis.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
        static int s_seguidas = 0, s_w = 0, s_h = 0, s_e = 0;
        if (ip.texW == texW && ip.texH == texH && ip.esc == esc)
            s_seguidas = 0;
        else if (s_histeresis && ip.texW != 0)
        {
            if (texW != s_w || texH != s_h || esc != s_e)
            {
                s_w = texW; s_h = texH; s_e = esc;
                s_seguidas = 0;
            }
            if (++s_seguidas < 45)
            {
                if (nueva)
                {
                    ++ip.mostradas;
                    ++ip.estNuevas;
                }
                return texId;
            }
            s_seguidas = 0;
        }
    }
    if (ip.texW != texW || ip.texH != texH || ip.esc != esc)
    {
        ipLiberar();
        ip.texW = texW;
        ip.texH = texH;
        ip.esc = esc;
        for (int i = 0; i < kIpImagenes; ++i)
        {
            ip.img[i] = ipTextura(texW, texH, true);
            ip.lum[i] = ipTextura((texW + 4 * esc - 1) / (4 * esc), (texH + 4 * esc - 1) / (4 * esc), false);
        }
        ip.vecMuyGrueso = ipTextura((texW + 32 * esc - 1) / (32 * esc), (texH + 32 * esc - 1) / (32 * esc), false);
        ip.vecGrueso = ipTextura((texW + 16 * esc - 1) / (16 * esc), (texH + 16 * esc - 1) / (16 * esc), false);
        ip.vecFino = ipTextura((texW + 8 * esc - 1) / (8 * esc), (texH + 8 * esc - 1) / (8 * esc), false);
        ip.vecFinoM = ipTextura((texW + 8 * esc - 1) / (8 * esc), (texH + 8 * esc - 1) / (8 * esc), false);
        ip.elegido = ipTextura((texW + esc - 1) / esc, (texH + esc - 1) / esc, false);
        SetTextureFilter(ip.elegido.texture, TEXTURE_FILTER_TRILINEAR); // su ultima mipmap: proporcion de la imagen que no casa
        ip.salida = ipTextura(texW, texH, false);
    }

    if (nueva)
    {
        // Hora de la imagen: la que marco el GS al terminarla (si no es valida, la de llegada).
        double t = static_cast<double>(g_sfnImagenT.load(std::memory_order_acquire)) * 1e-9;
        const double previa = ip.serie[ip.ultima] ? ip.t[ip.ultima] : 0.0;
        if (t <= previa + 0.002 || t > ahora || ahora - t > 0.2)
            t = ahora;
        ip.retrasoMax = std::max(ahora - t, ip.retrasoMax - 0.0005);
        // SFN 23-11 (peticion del usuario): los menus y dialogos el juego los dibuja a 60; ahi la intermedia sobra y solo
        // puede meter defectos en los cambios bruscos. Media movil del tiempo entre imagenes con histeresis (24-28 ms).
        if (previa > 0.0 && t - previa < 0.2)
        {
            ip.ritmo += (t - previa - ip.ritmo) * 0.25;
            if (ip.ritmo < 0.024)
                ip.a60 = true;
            else if (ip.ritmo > 0.028)
                ip.a60 = false;
        }
        ++ip.estNuevas;
        ip.estRetraso += ahora - t;
        ip.ultima = (ip.ultima + 1) % kIpImagenes;
        const int n = ip.ultima;
        const Texture2D fuente{texId, texW, texH, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        ipPase(ip.img[n], ip.copia, fuente, Texture2D{}, Texture2D{}, w, h, 0, 0);
        ipPase(ip.lum[n], ip.luma, ip.img[n].texture, Texture2D{}, Texture2D{}, w, h, 0, 0);
        ip.t[n] = t;
        ip.serie[n] = ++ip.series;
    }
    if (!ip.serie[ip.ultima])
        return texId;

    // Instante que se muestra: un poco en el pasado, para tener siempre la imagen de despues.
    const double td = ahora - std::clamp(ip.retrasoMax + 0.006, 0.010, 0.060);
    int a = -1, b = ip.ultima, mostrar = ip.ultima;
    float alfa = 0.0f;
    for (int k = 0; k + 1 < kIpImagenes && td < ip.t[b]; ++k)
    {
        const int ant = (b + kIpImagenes - 1) % kIpImagenes;
        if (!ip.serie[ant] || ip.serie[ant] + 1 != ip.serie[b])
        {
            mostrar = b; // no hay imagen anterior: la mas antigua que hay
            a = -1;
            break;
        }
        if (td >= ip.t[ant])
        {
            a = ant;
            break;
        }
        b = ant;
        mostrar = ant;
    }
    static const bool s_a60 = [] { FILE *f = std::fopen("sfn_interp_siempre.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
    if (a >= 0)
    {
        const double dt = ip.t[b] - ip.t[a];
        alfa = static_cast<float>((td - ip.t[a]) / std::max(dt, 1e-6));
        if (dt > 0.1) // el juego se paro o cambio de escena: sin intermedia
            mostrar = alfa < 0.5f ? a : b, a = -1;
        else if (ip.a60 && s_a60) // el juego ya va a 60: la imagen real mas cercana (sfn_interp_siempre.txt: como antes)
            mostrar = alfa < 0.5f ? a : b, a = -1, ++ip.estA60;
        else if (alfa < 0.05f)
            mostrar = a, a = -1;
        else if (alfa > 0.95f)
            mostrar = b, a = -1;
    }
    if (a < 0)
    {
        if (ip.claveMostrada != ip.serie[mostrar] * 64u)
            ++ip.mostradas;
        ip.claveMostrada = ip.serie[mostrar] * 64u;
        return ip.img[mostrar].texture.id;
    }

    if (ip.vecA != ip.serie[a] || ip.vecB != ip.serie[b])
    {
        ip.vecA = ip.serie[a];
        ip.vecB = ip.serie[b];
        ipPase(ip.vecMuyGrueso, ip.muyGrueso, ip.lum[a].texture, ip.lum[b].texture, Texture2D{}, w, h, 0, 0);
        ipPase(ip.vecGrueso, ip.grueso, ip.lum[a].texture, ip.lum[b].texture, ip.vecMuyGrueso.texture, w, h, (w + 32 * esc - 1) / (32 * esc), (h + 32 * esc - 1) / (32 * esc));
        ipPase(ip.vecFino, ip.fino, ip.img[a].texture, ip.img[b].texture, ip.vecGrueso.texture, w, h, (w + 16 * esc - 1) / (16 * esc), (h + 16 * esc - 1) / (16 * esc));
        ipPase(ip.vecFinoM, ip.mediana, ip.vecFino.texture, Texture2D{}, Texture2D{}, w, h, (w + 8 * esc - 1) / (8 * esc), (h + 8 * esc - 1) / (8 * esc));
    }
    // sfnPresentar cambia el filtro de la textura que muestra; la mezcla necesita el bilineal.
    SetTextureFilter(ip.img[a].texture, TEXTURE_FILTER_BILINEAR);
    SetTextureFilter(ip.img[b].texture, TEXTURE_FILTER_BILINEAR);
    // El movimiento de cada pixel se elige a la resolucion del juego y luego se aplica a la imagen ampliada.
    ipPase(ip.elegido, ip.elegir, ip.img[a].texture, ip.img[b].texture, ip.vecFinoM.texture, w, h, (w + 8 * esc - 1) / (8 * esc), (h + 8 * esc - 1) / (8 * esc), alfa);
    // SFN (16-11): raylib escribia «INFO: TEXTURE: Mipmaps generated» en cada imagen intermedia (~35 lineas por segundo
    // en el registro, 35 000 en una partida de media hora). Se calla solo esta llamada.
    SetTraceLogLevel(LOG_WARNING);
    GenTextureMipmaps(&ip.elegido.texture);
    SetTraceLogLevel(LOG_INFO);
    ipPase(ip.salida, ip.mezcla, ip.img[a].texture, ip.img[b].texture, ip.elegido.texture, w, h, (w + esc - 1) / esc, (h + esc - 1) / esc, alfa);
    ++ip.estIntermedias;
    const uint64_t clave = ip.serie[a] * 64u + 1u + static_cast<uint64_t>(alfa * 60.0f);
    if (clave != ip.claveMostrada)
        ++ip.mostradas;
    ip.claveMostrada = clave;
    {
        // SFN diagnostico (sfn_interp_captura.txt con "segundos"): guarda una vez A, la intermedia y B.
        static int s_seg = [] { int s = -1; if (FILE *f = std::fopen("sfn_interp_captura.txt", "r")) { if (std::fscanf(f, "%d", &s) != 1) s = -1; std::fclose(f); } return s; }();
        if (s_seg >= 0 && GetTime() > s_seg && alfa > 0.35f && alfa < 0.65f)
        {
            s_seg = -1;
            const RenderTexture2D *rts[3] = {&ip.img[a], &ip.salida, &ip.img[b]};
            const char *nombres[3] = {"interp_a.png", "interp_medio.png", "interp_b.png"};
            for (int i = 0; i < 3; ++i)
            {
                Image im = LoadImageFromTexture(rts[i]->texture);
                ImageCrop(&im, Rectangle{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)});
                ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8);
                ExportImage(im, nombres[i]);
                UnloadImage(im);
            }
        }
    }
    return ip.salida.texture.id;
}

// SFN (22-11): lo pone el reproductor de videos (runner, sfn_movie.cpp).
bool (*g_sfnMovieInfoHook)(SfnVideoInfo *info) = nullptr;

namespace
{
    // Subtitulos de los videos: videos_hd\subtitles\<en|es>\video_NN.srt (UTF-8), segun el idioma del juego.
    struct Subtitulo
    {
        double desde, hasta;
        std::vector<std::string> lineas;
    };
    std::vector<Subtitulo> g_subs;
    int g_subsVideo = -2, g_subsIdioma = -1;
    bool g_subsJapones = false;

    // Con el sonido japones (27-12) se usa video_NN.ja.srt: las mismas frases con los tiempos de las voces japonesas. Si no
    // esta en videos_hd se toma de tools\subtitles, que va con el juego: asi no hay que reinstalar los subtitulos.
    void cargarSubtitulos(int id, bool japones)
    {
        if (id == g_subsVideo && g_op.idioma == g_subsIdioma && japones == g_subsJapones)
            return;
        g_subsJapones = japones;
        g_subsVideo = id;
        g_subsIdioma = g_op.idioma;
        g_subs.clear();
        char ruta[96];
        std::snprintf(ruta, sizeof ruta, "videos_hd\\subtitles\\%s\\video_%02d.srt", g_op.idioma == 1 ? "es" : "en", id);
        FILE *f = std::fopen(ruta, "rb");
        if (!f)
            return;
        if (japones)
            for (const char *dir : {"videos_hd", "tools"})
            {
                char rutaJa[96];
                std::snprintf(rutaJa, sizeof rutaJa, "%s\\subtitles\\%s\\video_%02d.ja.srt", dir, g_op.idioma == 1 ? "es" : "en", id);
                if (FILE *fj = std::fopen(rutaJa, "rb"))
                {
                    std::fclose(f);
                    f = fj;
                    std::memcpy(ruta, rutaJa, sizeof ruta);
                    break;
                }
            }
        char linea[512];
        Subtitulo *actual = nullptr;
        while (std::fgets(linea, sizeof linea, f))
        {
            std::string s(linea);
            if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF)
                s.erase(0, 3);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
                s.pop_back();
            int h1, m1, s1, ms1, h2, m2, s2, ms2;
            if (s.find("-->") != std::string::npos &&
                std::sscanf(s.c_str(), "%d:%d:%d,%d --> %d:%d:%d,%d", &h1, &m1, &s1, &ms1, &h2, &m2, &s2, &ms2) == 8)
            {
                g_subs.push_back({h1 * 3600.0 + m1 * 60.0 + s1 + ms1 / 1000.0, h2 * 3600.0 + m2 * 60.0 + s2 + ms2 / 1000.0, {}});
                actual = &g_subs.back();
            }
            else if (s.empty())
                actual = nullptr;
            else if (actual)
                actual->lineas.push_back(s);
        }
        std::fclose(f);
        std::fprintf(stderr, "[sfn:mov] subtitulos %s: %zu frases\n", ruta, g_subs.size());
    }

    // Texto blanco con borde negro, centrado en la parte baja de la imagen del video.
    void dibujarSubtitulo(const SfnVideoInfo &vi, const Rectangle &dst)
    {
        cargarSubtitulos(vi.id, vi.japones);
        const Subtitulo *sub = nullptr;
        for (const Subtitulo &s : g_subs)
            if (vi.t >= s.desde && vi.t < s.hasta)
                sub = &s;
        if (!sub || sub->lineas.empty())
            return;
        cargarFuentes();
        const float tam = std::max(18.0f, dst.height / 18.0f), esp = tam / 40.0f;
        const float borde = std::max(1.0f, tam / 16.0f);
        const float alto = tam * 1.15f;
        float y = dst.y + dst.height - tam * 0.7f - alto * static_cast<float>(sub->lineas.size());
        for (const std::string &l : sub->lineas)
        {
            const float x = dst.x + (dst.width - anchoTx(g_fTexto, l.c_str(), tam, esp)) * 0.5f;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    if (dx || dy)
                        tx(g_fTexto, l.c_str(), x + dx * borde, y + dy * borde, tam, Color{0, 0, 0, 230}, esp);
            tx(g_fTexto, l.c_str(), x, y, tam, Color{255, 255, 255, 255}, esp);
            y += alto;
        }
    }
}

// SFN (24-11): hasta esta hora (steady_clock, ns) la ventana muestra negro en vez de la imagen del juego (escena de la
// tarjeta de memoria del arranque, ver sfnEscenaTarjeta en sfn_overrides.cpp). 0 = imagen normal.
std::atomic<int64_t> g_sfnOcultarImagenHasta{0};

void sfnPresentar(unsigned int texId, int texW, int texH, float srcW, float srcH, bool esVideo)
{
    {
        const int64_t hasta = g_sfnOcultarImagenHasta.load(std::memory_order_relaxed);
        if (hasta != 0 && std::chrono::steady_clock::now().time_since_epoch().count() < hasta)
        {
            ClearBackground(BLACK);
            return;
        }
    }
    cargarShaders();
    Texture2D tex{texId, texW, texH, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    const float W = static_cast<float>(GetScreenWidth()), H = static_cast<float>(GetScreenHeight());
    // SFN (22-11): videos. Del original solo se muestra la parte con imagen (00-16: filas 52-363, 16:9), asi que en
    // 16:9 llena la pantalla aunque no este el paquete HD. En 4:3 (y pixeles exactos) el video va dentro de la caja 4:3
    // del juego; en las demas proporciones ocupa la ventana. Lo que no es 16:9 (demos 17-25) lleva barras a los lados.
    SfnVideoInfo vi;
    const bool hayInfo = esVideo && g_sfnMovieInfoHook && g_sfnMovieInfoHook(&vi);
    float srcY0 = 0.0f;
    if (hayInfo && vi.alto > 0u && static_cast<float>(vi.y0 + vi.alto) <= srcH)
    {
        srcY0 = static_cast<float>(vi.y0);
        srcH = static_cast<float>(vi.alto);
    }
    const bool videoHd = hayInfo && vi.hd;
    SetTextureFilter(tex, (g_op.filtro == 0 && !videoHd) ? TEXTURE_FILTER_POINT : TEXTURE_FILTER_BILINEAR);
    Rectangle dst{};
    if (esVideo)
    {
        const float zona = (g_op.proporcion == 0 || g_op.proporcion == 5) ? 4.0f / 3.0f : W / std::max(1.0f, H);
        const float zh = std::min(W / zona, H), zw = zh * zona;
        const float cont = (hayInfo && vi.aspecto > 0.1f) ? vi.aspecto : 4.0f / 3.0f;
        const float ch = std::min(zw / cont, zh), cw = ch * cont;
        dst = Rectangle{(W - cw) * 0.5f, (H - ch) * 0.5f, cw, ch};
    }
    else
    {
        const float asp = aspectoProporcion(g_op.proporcion, W, H, srcW, srcH);
        const float esc = std::min(W / asp, H);
        dst = Rectangle{(W - esc * asp) * 0.5f, (H - esc) * 0.5f, esc * asp, esc};
    }
    // SFN (13-11): "realce" en tres pasos (ver kAaBordes). sfn_realce_antiguo.txt deja el de un solo paso (pruebas);
    // sfn_realce_pasos.txt con un numero de 3 bits quita pasos: 1 suavizado de bordes, 2 realce, 4 ampliacion bicubica.
    static const bool s_realceAntiguo = existe("sfn_realce_antiguo.txt");
    // sfn_realce_fuerza.txt: fuerza del realce en tanto por ciento (pruebas).
    static const float s_fuerza = [] { int n = 100; if (FILE *f = std::fopen("sfn_realce_fuerza.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 100; std::fclose(f); } return std::clamp(n, 0, 100) / 100.0f; }();
    static const int s_pasos = [] { int n = 7; if (FILE *f = std::fopen("sfn_realce_pasos.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 7; std::fclose(f); } return n; }();
    // El video HD ya viene ampliado: se dibuja tal cual, con filtro suave.
    if (videoHd)
        DrawTexturePro(tex, Rectangle{0.0f, srcY0, srcW, srcH}, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    else if (g_op.filtro == 4 && !s_realceAntiguo && g_shAa.id && g_shCas.id && g_shBic.id && srcW >= 1.0f && srcH >= 1.0f)
    {
        const int w = static_cast<int>(srcW), h = static_cast<int>(srcH);
        if (g_rtA.id == 0 || g_rtA.texture.width != w || g_rtA.texture.height != h)
        {
            if (g_rtA.id)
            {
                UnloadRenderTexture(g_rtA);
                UnloadRenderTexture(g_rtB);
            }
            g_rtA = LoadRenderTexture(w, h);
            g_rtB = LoadRenderTexture(w, h);
            for (RenderTexture2D *rt : {&g_rtA, &g_rtB})
            {
                SetTextureFilter(rt->texture, TEXTURE_FILTER_BILINEAR);
                SetTextureWrap(rt->texture, TEXTURE_WRAP_CLAMP);
            }
        }
        const Rectangle todo{0.0f, 0.0f, srcW, srcH};
        // Las texturas de destino de raylib guardan la imagen boca abajo: al leerlas, el alto del origen va en negativo.
        const Rectangle alReves{0.0f, 0.0f, srcW, -srcH};
        SetTextureFilter(tex, TEXTURE_FILTER_BILINEAR);
        // 1. Suavizado de bordes: imagen del juego -> A
        BeginTextureMode(g_rtA);
        if (s_pasos & 1)
        {
            const float tam[2] = {static_cast<float>(texW), static_cast<float>(texH)};
            const float lim[2] = {(srcW - 0.5f) / static_cast<float>(texW), (srcY0 + srcH - 0.5f) / static_cast<float>(texH)};
            SetShaderValue(g_shAa, GetShaderLocation(g_shAa, "tamTex"), tam, SHADER_UNIFORM_VEC2);
            SetShaderValue(g_shAa, GetShaderLocation(g_shAa, "limite"), lim, SHADER_UNIFORM_VEC2);
            BeginShaderMode(g_shAa);
        }
        DrawTexturePro(tex, Rectangle{0.0f, srcY0, srcW, srcH}, todo, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        if (s_pasos & 1)
            EndShaderMode();
        EndTextureMode();
        // 2. Realce de detalle: A -> B
        BeginTextureMode(g_rtB);
        if (s_pasos & 2)
        {
            const float res[2] = {srcW, srcH};
            SetShaderValue(g_shCas, GetShaderLocation(g_shCas, "resolucion"), res, SHADER_UNIFORM_VEC2);
            SetShaderValue(g_shCas, GetShaderLocation(g_shCas, "fuerza"), &s_fuerza, SHADER_UNIFORM_FLOAT);
            BeginShaderMode(g_shCas);
        }
        DrawTexturePro(g_rtA.texture, alReves, todo, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        if (s_pasos & 2)
            EndShaderMode();
        EndTextureMode();
        // 3. Ampliacion a la ventana: B -> pantalla
        if (s_pasos & 4)
        {
            const float tam[2] = {srcW, srcH};
            SetShaderValue(g_shBic, GetShaderLocation(g_shBic, "tamTex"), tam, SHADER_UNIFORM_VEC2);
            BeginShaderMode(g_shBic);
        }
        DrawTexturePro(g_rtB.texture, alReves, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        if (s_pasos & 4)
            EndShaderMode();
    }
    else
    {
        Shader *sh = g_op.filtro == 2 ? &g_shFxaa : (g_op.filtro == 3 ? &g_shCrt : (g_op.filtro == 4 ? &g_shCas : nullptr));
        if (sh && sh->id)
        {
            const float res[2] = {srcW, srcH};
            SetShaderValue(*sh, GetShaderLocation(*sh, "resolucion"), res, SHADER_UNIFORM_VEC2);
            if (sh == &g_shCas)
            {
                const float f = 0.6f;
                SetShaderValue(*sh, GetShaderLocation(*sh, "fuerza"), &f, SHADER_UNIFORM_FLOAT);
            }
            BeginShaderMode(*sh);
        }
        DrawTexturePro(tex, Rectangle{0.0f, srcY0, srcW, srcH}, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        if (sh && sh->id)
            EndShaderMode();
    }
    if (hayInfo && g_op.subtitulos)
        dibujarSubtitulo(vi, dst);

    // Contador de fps del juego
    const double ahora = GetTime();
    if (ahora - g_fpsT0 >= 1.0)
    {
        const uint32_t n = g_sfnFotogramasJuego.load();
        g_fps = static_cast<float>((n - g_fpsN0) / (ahora - g_fpsT0));
        g_fpsN0 = n;
        g_fpsPantalla = static_cast<float>((g_ip.mostradas - g_fpsM0) / (ahora - g_fpsT0));
        g_fpsM0 = g_ip.mostradas;
        g_fpsT0 = ahora;
    }
    if (g_op.mostrarFps && !g_sfnMenuAbierto.load())
    {
        char t[48];
        if (g_op.fotogramas == 1 && !esVideo)
            std::snprintf(t, sizeof t, "%.0f FPS (juego: %.0f)", g_fpsPantalla, g_fps);
        else
            std::snprintf(t, sizeof t, "%.0f FPS", g_fps);
        const float tam = std::max(16.0f, H / 32.0f);
        DrawRectangle(8, 8, static_cast<int>(anchoTexto(t, tam) + 16.0f), static_cast<int>(tam + 10.0f), Color{0, 0, 0, 150});
        texto(t, 16.0f, 13.0f, tam, Color{120, 255, 120, 255});
    }

    // Menu de opciones (F1)
    if (g_sfnMenuAbierto.load())
    {
        DrawRectangle(0, 0, static_cast<int>(W), static_cast<int>(H), Color{0, 0, 10, 170});
        const SfnOpciones antes = g_op;
        bool cambio = false;
        const Boton b = menuTodo(leerEntrada(), W, H, true, g_estMenu, cambio);
        if (cambio)
        {
            const bool ventana = antes.pantalla != g_op.pantalla || antes.escala != g_op.escala ||
                                 aspectoVentana(antes.proporcion) != aspectoVentana(g_op.proporcion);
            sfnOpcionesAplicar(false);
            if (ventana)
                ajustarVentana();
            sfnOpcionesGuardar();
        }
        if (b == kVolver)
            g_sfnMenuAbierto.store(false);
        else if (b == kSalirJuego)
        {
            g_sfnMenuAbierto.store(false);
            g_sfnSalirPedido.store(true); // el bucle principal cierra el juego como al cerrar la ventana
        }
    }
}
