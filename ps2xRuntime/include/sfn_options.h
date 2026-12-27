#pragma once

// SFN: opciones de PC del port (options.ini en la carpeta del juego). Se eligen en el lanzador, antes de arrancar
// el juego, o durante la partida con F1.

#include <atomic>
#include <cstdint>

struct SfnOpciones
{
    int dibujo = 0;        // 0 tarjeta grafica (GPU), 1 procesador (CPU): se aplica al arrancar
    int pantalla = 0;      // 0 ventana, 1 pantalla completa (sin bordes)
    int escala = 2;        // tamano de la ventana: 0 libre, 1..4 = 480 * n pixeles de alto
    int proporcion = 0;    // 0 4:3, 1 16:9 panoramica, 2 21:9 panoramica (2-12), 3 16:9 estirada, 4 ocupar la ventana, 5 pixeles exactos
    int interfaz = 0;      // en 16:9 panoramica: 0 interfaz con su proporcion, 1 interfaz estirada
    int filtro = 1;        // 0 nitido, 1 suave, 2 suavizado FXAA, 3 televisor CRT, 4 realce (CAS)
    int vsync = 0;         // sincronia vertical (solo con el dibujo por CPU)
    int fotogramas = 0;    // 0 los 30 del juego, 1 60 con imagenes intermedias interpoladas, 2 60 dibujados (22-11)
    int resolucion = 1;    // resolucion interna del dibujo: 0 nativa, 1 x2, 2 x3, 3 x4
    int mostrarFps = 0;
    int saltarVideos = 0;
    int volumen = 100;     // 0..100
    int lanzador = 1;      // mostrar el lanzador al arrancar
    int contorno = 2;      // borde oscuro que el juego dibuja alrededor de los personajes: 0 original, 1 suave, 2 quitado
    // Mejoras de imagen que el original no tiene (14-11). Apagadas por defecto; solo con el dibujo por GPU.
    int brillo = 0;        // resplandor del juego: 0 original, 1 rehecho a la resolucion interna
    int sombreado = 0;     // sombreado de contacto (oclusion ambiental): 0 apagado, 1 suave, 2 normal
    int texturas = 0;      // 0 originales, 1 mejoradas (paquete textures_hd\, generado con herramientas_texturas\)
    int idioma = -1;      // 0 ingles (juego\), 1 espanol (juego_es\); -1 sin elegir: espanol si existe la traduccion
    // SFN (22-11): videos de las escenas
    int videosHd = 1;      // 1: videos a 1080p de videos_hd/video_NN.mp4 si existen (independiente de "texturas")
    int doblaje = 0;       // SFN (19-12): 0 voces inglesas, 1 japonesas (paquete voices_jp, ver sfn_voices.h)
    int subtitulos = 1;    // 1: subtitulos de videos_hd/subtitulos/<en|es>/video_NN.srt segun el idioma
};

SfnOpciones &sfnOpciones();
// Ejecutable del juego segun el idioma elegido ("juego\SLUS_212.06" o "juego_es\SLUS_212.06"). Lo usa main cuando al
// runner no se le pasa una ruta (Jugar.bat); con ruta en la linea de ordenes (pruebas) manda la ruta.
const char *sfnElfIdioma();
// Prueba sin ventana visible (sfn_lanzador_captura.txt): la ventana se crea oculta, se guardan imagenes del lanzador y
// del menu de la partida (lanzador_*.png) y el programa termina sin arrancar el juego.
bool sfnLanzadorCaptura();
void sfnOpcionesCargar();
void sfnOpcionesGuardar();

// Panoramica activa (0 no, 1 16:9, 2 21:9): parche de camara del juego (runner) y correccion de la interfaz (GS).
extern volatile int g_sfnPantallaAncha;
extern volatile int g_sfnInterfazCorregida;
// Fotogramas dibujados por el juego (para el contador de fps).
extern std::atomic<uint32_t> g_sfnFotogramasJuego;
// Hora (steady_clock, ns) del ultimo fotograma del juego que ya se puede leer en la copia de la VRAM de la CPU (para
// los 60 fps interpolados: cada imagen se coloca en el tiempo en que la hizo el juego, no en el que llego a la ventana).
extern std::atomic<int64_t> g_sfnImagenT;
// SFN (2-12, 21:9): hora (steady_clock, ns) del ultimo panel de menu a pantalla completa (diario, guardar...; el juego los
// dibuja con Z 0 y test GEQUAL, no como el HUD). Mientras haya menu, la imagen se muestra a 16:9 con franjas negras
// (como se ve en 16:9) y el HUD se estrecha al 0,75. Lo pone gs_frontend.cpp (sfnCorregirInterfaz).
extern std::atomic<int64_t> g_sfnMenu2DT;
bool sfnMenu2DReciente();
// Menu de opciones abierto durante la partida: el mando y el teclado no llegan al juego.
extern std::atomic<bool> g_sfnMenuAbierto;
// "Salir del juego" en el menu: el bucle principal lo trata como cerrar la ventana.
extern std::atomic<bool> g_sfnSalirPedido;

// Hilo principal, con la ventana ya creada. Devuelve false si se eligio salir.
bool sfnLanzador();
// SFN (27-12): pantalla "Cargando" mientras `trabajo` corre en otro hilo; la ventana sigue respondiendo.
void sfnPantallaCargando(void (*trabajo)());
// Aplica a la ventana y al sonido las opciones actuales (tamano, pantalla completa, vsync, volumen, videos...).
void sfnOpcionesAplicar(bool primeraVez);
// Bucle de presentacion: teclas (F1 abre/cierra el menu, F11 pantalla completa) y dibujo de la imagen del juego con
// la proporcion y el filtro elegidos, mas el menu y el contador si estan activos. Entre BeginDrawing y EndDrawing.
void sfnPresentar(unsigned int texId, int texW, int texH, float srcW, float srcH, bool esVideo);
void sfnTeclasPartida();
// 60 fps interpolados: recibe la imagen del juego (textura texId, imagen de w x h en su esquina) y si es nueva;
// devuelve la textura que se debe mostrar en este refresco (la intermedia o la del juego). Antes de BeginDrawing.
unsigned int sfnInterpolar(unsigned int texId, int texW, int texH, int w, int h, bool nueva, int esc = 1);

// SFN (22-11): datos del video que se esta mostrando. Los rellena el reproductor (runner, sfn_movie.cpp) para la
// imagen que acaba de entregar g_sfnMovieFrameHook: filas utiles de la imagen (los originales 00-16 llevan franjas
// negras: solo valen las filas 52-363, que son 16:9), proporcion de esa parte, si es el video HD y el tiempo del
// fotograma (para los subtitulos).
struct SfnVideoInfo
{
    int id = -1;
    uint32_t y0 = 0, alto = 0;
    float aspecto = 4.0f / 3.0f;
    bool hd = false;
    double t = 0.0;
    bool japones = false; // sonido japones (27-12): los subtitulos usan sus propios tiempos (video_NN.ja.srt)
};
extern bool (*g_sfnMovieInfoHook)(SfnVideoInfo *info);
