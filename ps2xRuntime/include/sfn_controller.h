#pragma once

// SFN (15-11): asignacion del mando y del teclado a las acciones del mando de PS2 (fichero controller.ini, junto a
// options.ini). Se cambia en el submenu "Configurar mando" del lanzador y del menu de la partida (sfn_options.cpp);
// la aplica la lectura del mando (ps2_pad.cpp). Sin controller.ini vale la asignacion de siempre. Solo afecta a la entrada
// real: las grabaciones (autopad_exacto.txt) sustituyen despues lo leido y no pasan por aqui.

// Acciones. De la 0 a la 15, el numero es el bit del boton en la palabra de botones del mando de PS2:
//   0 Select, 1 L3, 2 R3, 3 Start, 4 arriba, 5 derecha, 6 abajo, 7 izquierda, 8 L2, 9 R2, 10 L1, 11 R1,
//   12 triangulo, 13 circulo, 14 cruz, 15 cuadrado.
// 16..19 stick izquierdo (izquierda, abajo, derecha, arriba); 20..23 stick derecho (igual); 24 abrir el menu.
constexpr int kSfnAcciones = 25;
constexpr int kSfnAccionMenu = 24;

// Codigo de lo asignado en el mando: -1 nada; 1..31 boton de raylib (GamepadButton); kSfnMandoEje + eje * 2 + (1 si es
// el lado positivo) para medio eje de un stick (ejes 0..3); kSfnMandoCombo = Start + Select a la vez (solo el menu).
constexpr int kSfnMandoNada = -1;
constexpr int kSfnMandoEje = 100;
constexpr int kSfnMandoCombo = 200;

struct SfnMando
{
    int boton[kSfnAcciones];    // codigo del mando de cada accion
    int tecla[kSfnAcciones][2]; // hasta dos teclas de raylib por accion (0 = ninguna); la del menu es F1, fija
    int zonaMuerta;             // de los sticks, en % (0..50)
};

SfnMando &sfnMando();
void sfnMandoPorDefecto(SfnMando &m);
void sfnMandoCargar();  // controller.ini; si falta, la asignacion por defecto
void sfnMandoGuardar();
// Para el submenu: primer boton recien pulsado o eje recien movido en cualquier mando (codigo), o -1. Con
// reiniciar = true solo prepara la espera (los ejes tienen que pasar antes por el centro).
int sfnMandoCapturar(bool reiniciar);
// La accion "abrir el menu" acaba de pulsarse en el mando. Hay que llamarla una vez por refresco de la ventana.
bool sfnMandoMenuPulsado();
