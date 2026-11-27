#pragma once
// SFN (20-11): interruptor del diagnostico que escribe en el registro.
// - Version de desarrollo (out\build, la de siempre): SFN_DIAG = 1, todo igual que antes.
// - Release (herramientas_release\compilar_release.ps1, carpeta out\build_release, opcion de CMake
//   SFN_DIAGNOSTICS=OFF): SFN_DIAG = 0 y no se escriben las trazas de depuracion (llamadas del juego,
//   DMA, VIF, SPU2, resumenes cada 5 s...). Los errores y avisos importantes se siguen escribiendo, y las
//   banderas sfn_*.txt de prueba siguen funcionando. Para investigar un fallo: reproducirlo con la de desarrollo.
#ifndef SFN_DIAG
#define SFN_DIAG 1
#endif
inline constexpr bool kSfnDiag = SFN_DIAG != 0;
