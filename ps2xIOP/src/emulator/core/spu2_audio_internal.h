#pragma once

#include <cstddef>
#include <cstdint>

namespace ps2x::iop
{
    // SFN: el SPU2 emulado entrega aqui las muestras estereo (L/R intercaladas) que van a los altavoces.
    void spu2PushFrames(const int16_t *lr, size_t frames) noexcept;
}
