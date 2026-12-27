#pragma once

// SFN (17-11): version para publicar (release). El ejecutable no lleva ningun fichero del juego: la primera vez el
// jugador elige la imagen ISO de su copia de Shining Force Neo (USA, SLUS-21206) en el lanzador; se comprueba, se
// copian sus ficheros a game\ junto al ejecutable y, si se elige espanol, se aplica el parche de la traduccion
// (translation_es.sfnpatch) para crear game_es\. Ver sfn_gamedata.cpp. (23-11: nombres en ingles; antes juego\,
// juego_es\, traduccion_es.sfnparche, partidas\.)

#include <string>
#include <vector>

// Modo release: el ejecutable se ha renombrado (no se llama ps2EntryRunner.exe). En modo release el directorio de
// trabajo es la carpeta del ejecutable, el registro va filtrado a game.log, la partida se guarda en saves\ y no
// se escriben los ficheros de prueba (grabaciones del mando, volcados).
bool sfnModoRelease();
// Al empezar main: en modo release, directorio de trabajo y registro. En los dos modos renombra los ficheros con el
// nombre de antes del 23-11 (opciones.ini -> options.ini, mando.ini -> controller.ini...).
void sfnReleaseIniciar();
// Carpeta de los datos del juego (0 ingles, 1 espanol): game / game_es en la version publicada; juego / juego_es en
// el arbol de desarrollo (salvo que exista game\).
const char *sfnCarpetaJuego(int idioma);
// 1 si Windows esta en espanol (idioma por defecto la primera vez).
int sfnIdiomaSistema();

// SFN (23-11): tarjeta grafica que usara el juego (DXGI: la dedicada con mas memoria, como pide NvOptimusEnablement;
// si no hay, la integrada). Para elegir las opciones de imagen la primera vez. Nivel: 0 integrada, 1 dedicada de
// menos de 4 GB, 2 dedicada media, 3 dedicada alta (8 GB o mas y RTX / RX 6000+ / Arc). Con sfn_perfil_simular.txt
// ("nombre|fabricante en hex|MB", para pruebas) se finge otra tarjeta para probar.
struct SfnTarjeta
{
    std::string nombre;
    unsigned fabricante = 0;
    unsigned long long memoriaMB = 0;
    bool integrada = false;
    bool encontrada = false;
    int nivel = 2;
};
SfnTarjeta sfnTarjetaGrafica();

// Ruta de la ISO elegida (UTF-8; se guarda en options.ini como iso=...).
std::string &sfnRutaIso();
// Datos del juego listos para el idioma (0 ingles: game\; 1 espanol: ademas game_es\).
bool sfnDatosListos(int idioma);
// Dialogo de Windows para elegir la ISO. Devuelve la ruta en UTF-8 o "" si se cancela.
std::string sfnElegirIsoDialogo(bool ingles);
// Comprueba que la ISO es Shining Force Neo (USA, SLUS-21206) y que su ejecutable es el esperado. Devuelve "" si vale
// o el motivo, en el idioma pedido.
std::string sfnComprobarIso(const std::string &iso, bool ingles);

// Preparacion de los datos en segundo plano (copia de la ISO y parche de la traduccion).
struct SfnPreparacion
{
    int estado = 0;        // 0 sin empezar, 1 trabajando, 2 hecho, 3 error
    float progreso = 0.0f; // 0..1
    std::string fase;      // texto de lo que esta haciendo
    std::string error;     // si estado == 3
};
void sfnPrepararIniciar(const std::string &iso, int idioma, bool ingles);
SfnPreparacion sfnPrepararEstado();
// Cancela la preparacion en curso (al cerrar la ventana) y espera a que termine el hilo.
void sfnPrepararCancelar();

// SFN (23-11): pantalla "Mejorar version" del lanzador. Cada paso es tools\upgrade.ps1 -Step <tools|textures|videos|
// subtitles|voices> -Launcher, sin ventana: su avance se lee de tools\work\status.txt y lo que escribe (el suyo y el de los
// programas que lanza) va a tools\work\upgrade.log, cuyas ultimas lineas se ven en la pantalla.
enum
{
    kSfnPasoHerramientas = 0, // descarga del reescalador y sus modelos (tools\bin)
    kSfnPasoTexturas = 1,     // textures_hd\ a partir de game\DIRIMAGE.DAT
    kSfnPasoVideos = 2,       // videos_hd\video_NN.mp4 a partir de game\SFBGM.AFS
    kSfnPasoSubtitulos = 3,   // videos_hd\subtitles\ (ficheros del port)
    kSfnPasoVoces = 4,        // voices_jp\ a partir de la copia japonesa del jugador (19-12)
    kSfnPasos = 5
};
struct SfnMejoraInstalado
{
    bool scripts = false;           // tools\upgrade.ps1
    bool herramientas = false;      // tools\bin\ready.txt
    int texturas = 0;               // PNG en textures_hd
    bool texturasCompletas = false; // paquete completo (no el rapido)
    int videos = 0;                 // videos_hd\video_NN.mp4
    int subtitulos = 0;             // .srt en videos_hd\subtitles\en y \es
    int voces = 0, vocesVideos = 0; // voices_jp: voces japonesas y videos con su sonido (19-12)
};
// Cuenta lo instalado (recorre carpetas: no en cada fotograma).
SfnMejoraInstalado sfnMejoraInstalado();
struct SfnMejoraEstado
{
    bool enCurso = false;
    int paso = -1;
    float progreso = 0.0f;
    std::string texto;     // lo que esta haciendo (UTF-8, en el idioma pedido)
    std::string resultado; // "ok" o "error" al terminar (del script)
    int fin = 0;           // al terminar: 1 bien, 2 error, 3 cancelado
    double inicio = 0.0;   // GetTickCount64()/1000 al empezar el paso
    double segundos = 0.0; // tiempo que lleva (o que tardo, si ya termino)
    std::vector<std::string> registro; // ultimas lineas de tools\work\upgrade.log (UTF-8 valido)
};
// modo (texturas): rapida (menus, letras y retratos), completa (el paquete entero) o reparar (27-12: solo las caras y los
// fondos de los dialogos de un paquete ya hecho). Los demas pasos no lo usan.
enum
{
    kSfnTexRapida = 0,
    kSfnTexCompleta = 1,
    kSfnTexReparar = 2
};
// origen: paso de las voces, la copia japonesa (ISO o carpeta, UTF-8).
bool sfnMejoraIniciar(int paso, int modo, bool ingles, std::string &error, const std::string &origen = {});
// SFN (19-12): dialogo de Windows para elegir la copia japonesa: la imagen ISO o, con 'carpeta', la carpeta con sus
// ficheros. Devuelve la ruta en UTF-8 o "" si se cancela.
std::string sfnElegirCopiaJaponesa(bool carpeta, bool ingles);
SfnMejoraEstado sfnMejoraEstado();
void sfnMejoraCancelar();
