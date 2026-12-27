#pragma once

// SFN (27-12): actualizador del port ("Actualizaciones" en el lanzador de la version publicada). Solo cuando el jugador
// lo pide: mira en GitHub cual es la ultima version, la descarga, comprueba su SHA-256 y cambia los ficheros del
// programa. No toca partidas, opciones, datos del juego ni paquetes de texturas, videos o voces. Los ficheros de la
// version anterior quedan en update\previous\. Ver sfn_update.cpp.

#include <string>

// Version de este programa. Hay que cambiarla en cada version publicada (empaquetar_release.ps1 lo comprueba).
#define SFN_VERSION "1.02"

enum SfnActualizarFase
{
    kSfnActNada = 0,
    kSfnActBuscando,     // preguntando a GitHub
    kSfnActAlDia,        // no hay nada mas nuevo
    kSfnActHayNueva,     // hay una version mas nueva: falta que el jugador diga que si
    kSfnActDescargando,
    kSfnActExtrayendo,   // comprobada; se descomprime en update\new
    kSfnActInstalando,   // cambiando los ficheros (no se puede cancelar)
    kSfnActInstalada,
    kSfnActError
};

struct SfnActualizacion
{
    int fase = kSfnActNada;
    float progreso = 0.0f;  // de la descarga, 0..1
    std::string version;    // la de GitHub, sin la "v"
    double megas = 0.0;     // tamano de la descarga
    std::string error;      // en el idioma pedido
};

// Version que se compara con la de GitHub (SFN_VERSION, salvo en las pruebas).
const std::string &sfnVersionActual();
// Las dos trabajan en segundo plano; el avance, en sfnActualizarEstado(). No hacen nada si ya hay un trabajo en marcha.
void sfnActualizarBuscar(bool ingles);
void sfnActualizarInstalar(bool ingles); // solo despues de kSfnActHayNueva
SfnActualizacion sfnActualizarEstado();
// Pide parar (durante la instalacion no hace caso) y espera a que el trabajo termine.
void sfnActualizarCancelar();
// Despues de kSfnActInstalada: abre la version nueva. El que llama tiene que cerrar el programa enseguida.
bool sfnActualizarReiniciar();
// Al arrancar: espera a que se cierre la version anterior si venimos de una actualizacion y borra los restos.
void sfnActualizarAlArrancar();
