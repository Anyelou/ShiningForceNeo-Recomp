#pragma once

#include <cstddef>
#include <cstdint>

// SFN: salida de audio del SPU2 emulado (48 kHz, estereo, 16 bits intercalado L/R).
namespace ps2x::iop
{
    // Copia hasta `frames` muestras estereo al bufer del host; rellena con silencio lo que falte.
    void spu2PullAudio(int16_t *out, size_t frames) noexcept;
    // Muestras estereo pendientes en el bufer (diagnostico).
    size_t spu2QueuedFrames() noexcept;
    // Acceso directo a la memoria de sonido (2 MB) para sceSdRemote (libsdr) del EE: direccion en bytes.
    void spu2WriteRam(uint32_t byteAddr, const void *data, size_t bytes) noexcept;
    void spu2ReadRam(uint32_t byteAddr, void *data, size_t bytes) noexcept;
}
