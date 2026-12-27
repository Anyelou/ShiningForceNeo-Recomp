#pragma once

// SFN (19-12): doblaje japones. El paquete voices_jp\ lo crea el jugador con MEJORAR VERSION (paso 5) a partir de su
// propia copia de la version japonesa (tools\voices\VoicePack.cs describe el formato). Aqui se sirve al juego sin tocar
// sus ficheros:
//   - voces (SFBGM.AFS): al arrancar una voz, el juego pregunta en que sector del AFS esta y cuantos ocupa. Se le da
//     una ventana de sectores que el juego nunca lee (el final del video mas grande: los videos los reproduce el port)
//     y readCdSectors sirve de ahi la voz japonesa. Las frases que la version japonesa no tiene suenan en silencio con
//     la duracion de la inglesa (los guiones que esperan a que acabe la voz siguen a su ritmo).
//   - gritos de combate (bancos "ps2_DTPK" dentro de DIRIMAGE.DAT): al cargar la entrada se cambia el banco.
//   - videos: el reproductor (sfn_movie.cpp) toma el sonido de voices_jp\video_NN.adx.
// Si algo falta o no encaja, se queda lo ingles.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

struct SfnVocesInfo
{
    bool instaladas = false; // indice correcto y voices.bin con el tamano que dice
    int voces = 0;           // con voz japonesa
    int mudas = 0;           // frases que solo existen en ingles
    int videos = 0;          // video_NN.adx
};
// Estado del paquete (se vuelve a mirar como mucho una vez por segundo, salvo con 'ya'). Cualquier hilo.
SfnVocesInfo sfnVocesInfo(bool ya = false);
// La opcion "Doblaje" esta en japones y el paquete esta instalado.
bool sfnVocesJaponesas();

// Voz con indice 'entrada' de SFBGM.AFS: si hay que cambiarla, deja el primer sector (dentro del AFS) y cuantos son.
bool sfnVocesVoz(uint32_t entrada, uint32_t &sector, uint32_t &sectores);
// Entrada de DIRIMAGE.DAT que el juego va a cargar ('despl' y 'tam': su sitio en el fichero). Devuelve el tamano que
// tendra (con el banco japones) o 0 si se carga tal cual.
uint32_t sfnVocesEntrada(uint32_t entrada, uint32_t despl, uint32_t tam);
// Tamano que hay que reservar para una entrada: el mayor de las dos versiones.
uint32_t sfnVocesTamReserva(uint32_t entrada, uint32_t tam);
// Lectura de disco de un fichero del juego (sector relativo al fichero). true si se ha servido de aqui.
bool sfnVocesLeer(const std::filesystem::path &fichero, uint64_t sector, uint8_t *dst, size_t bytes);
// Sonido japones de un video ("" si no hay o el doblaje esta en ingles).
std::string sfnVocesVideo(int id);
