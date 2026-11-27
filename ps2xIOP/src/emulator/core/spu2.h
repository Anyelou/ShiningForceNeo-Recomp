#pragma once

// SFN: emulacion del SPU2 (chip de sonido de la PS2) para el IOP.
//  - 2 nucleos x 24 voces ADPCM con tono, envolvente ADSR, bucles y ENDX.
//  - Memoria de sonido de 2 MB; DMA manual (subida de muestras) y AutoDMA (PCM del driver CRI ADX).
//  - Mezcla a 48 kHz siguiendo el reloj del IOP (768 ciclos por muestra) hacia spu2PushFrames.
// Sin reverberacion (lo que va al efecto se mezcla como sonido directo) ni interrupciones IRQA.

#include <array>
#include <cstdint>
#include <vector>

namespace ps2x::iop::detail
{
    class Spu2
    {
    public:
        Spu2();
        void reset();

        // Direcciones fisicas 0x1F900000-0x1F9007FF, de 16 bits.
        [[nodiscard]] uint16_t read16(uint32_t address) const;
        void write16(uint32_t address, uint16_t value);

        // Inicio de un DMA del IOP al SPU2 (canal 4 = nucleo 0, canal 7 = nucleo 1).
        void dma(int core, bool toSpu, uint8_t *iopRam, uint32_t madr, uint32_t bytes);
        [[nodiscard]] bool autoDma(int core) const;
        void ramRw(uint32_t byteAddr, void *data, size_t bytes, bool escribir); // SFN: acceso directo (sceSdRemote)
        static Spu2 *instancia();

        // Genera las muestras que correspondan hasta el ciclo del IOP indicado.
        void advance(uint64_t iopCycle);

    private:
        struct Voice
        {
            uint32_t ssa = 0, lsa = 0, nax = 0;  // direcciones en palabras de 16 bits
            bool lsaManual = false;
            bool on = false;
            int phase = 0;                        // 0 apagada, 1 ataque, 2 caida, 3 sostenido, 4 relajacion
            int32_t env = 0;
            uint32_t envWait = 0;
            uint32_t counter = 0;                 // fraccion de tono (12 bits)
            int16_t buf[28]{};
            int bufPos = 28;
            int32_t s1 = 0, s2 = 0;               // historial ADPCM
            int16_t hist[4]{};                    // 4 ultimas muestras (mas antigua primero), interpolacion gaussiana
            uint8_t blockFlags = 0;
        };
        struct Core
        {
            std::array<Voice, 24> v{};
            std::array<uint16_t, 0x200> regs{};   // registros del nucleo (desplazamiento/2)
            uint32_t endx = 0;
            uint32_t tsa = 0;
            // AutoDMA pendiente: bloques de la RAM del IOP que se leen al sonar (como el chip real, que los lee
            // poco a poco), no al iniciar la transferencia: el driver CRI sigue escribiendo el bloque en curso.
            // copiaL/copiaR: la unidad de 256 muestras en curso, copiada de la RAM del IOP en el momento en que el chip
            // la leeria (modos de sfn_adma_modo.txt; el modo 0 lee cada muestra al sonar).
            struct AdmaBlock { uint32_t madr; uint32_t frames; uint32_t pos; int16_t copiaL[512]; int16_t copiaR[512]; };
            std::vector<AdmaBlock> adma;
            size_t admaFrames = 0;                // muestras pendientes en total
            // SFN (13-11): dos ultimas muestras del flujo y cuantas llevan faltando, para continuar la onda si el
            // siguiente bloque llega un instante tarde (ver mixOne).
            int32_t admaUltL = 0, admaUltR = 0, admaPrevL = 0, admaPrevR = 0;
            uint32_t admaFaltan = 0;
        };

        void keyOn(int c, uint32_t mask);
        void keyOff(int c, uint32_t mask);
        void decodeBlock(Core &core, Voice &v, int c, int idx);
        int16_t nextSample(Core &core, Voice &v, int c, int idx);
        void tickEnvelope(Core &core, Voice &v, int idx);
        void mixOne(int32_t &outL, int32_t &outR);
        static int32_t volume(uint16_t reg);

        std::vector<uint16_t> m_ram;              // 1 M palabras = 2 MB
        std::array<Core, 2> m_core;
        std::array<uint16_t, 0x50> m_shared{};    // 0x760-0x7FF (volumenes por nucleo y varios)
        uint64_t m_lastCycle = 0;
        bool m_started = false;
        std::vector<int16_t> m_out;
        const uint8_t *m_iopRam = nullptr;        // RAM del IOP (para leer el AutoDMA al sonar)
    };
}
