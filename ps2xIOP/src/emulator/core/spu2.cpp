// SFN: emulacion del SPU2. Ver spu2.h.
#include "spu2.h"
#ifndef SFN_DIAG // SFN (20-11): 0 en la release (opcion de CMake SFN_DIAGNOSTICO=OFF): sin trazas de depuracion
#define SFN_DIAG 1
#endif
#include "spu2_audio_internal.h"
#include "ps2x/iop/spu2_audio.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kBase = 0x1F900000u;
        constexpr uint32_t kRamWords = 1u << 20;
        constexpr uint32_t kCyclesPerSample = 768u; // 36,864 MHz / 48 kHz

        // Registros del nucleo (desplazamiento en bytes dentro de los 0x400 del nucleo).
        constexpr uint32_t PMON = 0x180, NON = 0x184, VMIXL = 0x188, VMIXEL = 0x18C, VMIXR = 0x190, VMIXER = 0x194;
        constexpr uint32_t MMIX = 0x198, ATTR = 0x19A, KON = 0x1A0, KOFF = 0x1A4, TSAH = 0x1A8, TSAL = 0x1AA;
        constexpr uint32_t DATA = 0x1AC, ADMAS = 0x1B0, VADDR = 0x1C0, ENDX = 0x340, STATX = 0x344;

        inline int16_t sat16(int32_t v) { return static_cast<int16_t>(std::clamp(v, -32768, 32767)); }
        // Tabla de la interpolacion gaussiana de 4 puntos del SPU (psx-spx, "4-Point Gaussian Interpolation"); la del
        // SPU2 es la misma. Cada grupo de 4 suma 0x7F7F-0x7F81 (como en el chip).
        constexpr int16_t kGauss[512] = {
        -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, -0x1, 0x0000, 
        0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0001, 0x0001, 0x0001, 0x0001, 0x0002, 0x0002, 0x0002, 
        0x0003, 0x0003, 0x0003, 0x0004, 0x0004, 0x0005, 0x0005, 0x0006, 0x0007, 0x0007, 0x0008, 0x0009, 0x0009, 
        0x000A, 0x000B, 0x000C, 0x000D, 0x000E, 0x000F, 0x0010, 0x0011, 0x0012, 0x0013, 0x0015, 0x0016, 0x0018, 
        0x0019, 0x001B, 0x001C, 0x001E, 0x0020, 0x0021, 0x0023, 0x0025, 0x0027, 0x0029, 0x002C, 0x002E, 0x0030, 
        0x0033, 0x0035, 0x0038, 0x003A, 0x003D, 0x0040, 0x0043, 0x0046, 0x0049, 0x004D, 0x0050, 0x0054, 0x0057, 
        0x005B, 0x005F, 0x0063, 0x0067, 0x006B, 0x006F, 0x0074, 0x0078, 0x007D, 0x0082, 0x0087, 0x008C, 0x0091, 
        0x0096, 0x009C, 0x00A1, 0x00A7, 0x00AD, 0x00B3, 0x00BA, 0x00C0, 0x00C7, 0x00CD, 0x00D4, 0x00DB, 0x00E3, 
        0x00EA, 0x00F2, 0x00FA, 0x0101, 0x010A, 0x0112, 0x011B, 0x0123, 0x012C, 0x0135, 0x013F, 0x0148, 0x0152, 
        0x015C, 0x0166, 0x0171, 0x017B, 0x0186, 0x0191, 0x019C, 0x01A8, 0x01B4, 0x01C0, 0x01CC, 0x01D9, 0x01E5, 
        0x01F2, 0x0200, 0x020D, 0x021B, 0x0229, 0x0237, 0x0246, 0x0255, 0x0264, 0x0273, 0x0283, 0x0293, 0x02A3, 
        0x02B4, 0x02C4, 0x02D6, 0x02E7, 0x02F9, 0x030B, 0x031D, 0x0330, 0x0343, 0x0356, 0x036A, 0x037E, 0x0392, 
        0x03A7, 0x03BC, 0x03D1, 0x03E7, 0x03FC, 0x0413, 0x042A, 0x0441, 0x0458, 0x0470, 0x0488, 0x04A0, 0x04B9, 
        0x04D2, 0x04EC, 0x0506, 0x0520, 0x053B, 0x0556, 0x0572, 0x058E, 0x05AA, 0x05C7, 0x05E4, 0x0601, 0x061F, 
        0x063E, 0x065C, 0x067C, 0x069B, 0x06BB, 0x06DC, 0x06FD, 0x071E, 0x0740, 0x0762, 0x0784, 0x07A7, 0x07CB, 
        0x07EF, 0x0813, 0x0838, 0x085D, 0x0883, 0x08A9, 0x08D0, 0x08F7, 0x091E, 0x0946, 0x096F, 0x0998, 0x09C1, 
        0x09EB, 0x0A16, 0x0A40, 0x0A6C, 0x0A98, 0x0AC4, 0x0AF1, 0x0B1E, 0x0B4C, 0x0B7A, 0x0BA9, 0x0BD8, 0x0C07, 
        0x0C38, 0x0C68, 0x0C99, 0x0CCB, 0x0CFD, 0x0D30, 0x0D63, 0x0D97, 0x0DCB, 0x0E00, 0x0E35, 0x0E6B, 0x0EA1, 
        0x0ED7, 0x0F0F, 0x0F46, 0x0F7F, 0x0FB7, 0x0FF1, 0x102A, 0x1065, 0x109F, 0x10DB, 0x1116, 0x1153, 0x118F, 
        0x11CD, 0x120B, 0x1249, 0x1288, 0x12C7, 0x1307, 0x1347, 0x1388, 0x13C9, 0x140B, 0x144D, 0x1490, 0x14D4, 
        0x1517, 0x155C, 0x15A0, 0x15E6, 0x162C, 0x1672, 0x16B9, 0x1700, 0x1747, 0x1790, 0x17D8, 0x1821, 0x186B, 
        0x18B5, 0x1900, 0x194B, 0x1996, 0x19E2, 0x1A2E, 0x1A7B, 0x1AC8, 0x1B16, 0x1B64, 0x1BB3, 0x1C02, 0x1C51, 
        0x1CA1, 0x1CF1, 0x1D42, 0x1D93, 0x1DE5, 0x1E37, 0x1E89, 0x1EDC, 0x1F2F, 0x1F82, 0x1FD6, 0x202A, 0x207F, 
        0x20D4, 0x2129, 0x217F, 0x21D5, 0x222C, 0x2282, 0x22DA, 0x2331, 0x2389, 0x23E1, 0x2439, 0x2492, 0x24EB, 
        0x2545, 0x259E, 0x25F8, 0x2653, 0x26AD, 0x2708, 0x2763, 0x27BE, 0x281A, 0x2876, 0x28D2, 0x292E, 0x298B, 
        0x29E7, 0x2A44, 0x2AA1, 0x2AFF, 0x2B5C, 0x2BBA, 0x2C18, 0x2C76, 0x2CD4, 0x2D33, 0x2D91, 0x2DF0, 0x2E4F, 
        0x2EAE, 0x2F0D, 0x2F6C, 0x2FCC, 0x302B, 0x308B, 0x30EA, 0x314A, 0x31AA, 0x3209, 0x3269, 0x32C9, 0x3329, 
        0x3389, 0x33E9, 0x3449, 0x34A9, 0x3509, 0x3569, 0x35C9, 0x3629, 0x3689, 0x36E8, 0x3748, 0x37A8, 0x3807, 
        0x3867, 0x38C6, 0x3926, 0x3985, 0x39E4, 0x3A43, 0x3AA2, 0x3B00, 0x3B5F, 0x3BBD, 0x3C1B, 0x3C79, 0x3CD7, 
        0x3D35, 0x3D92, 0x3DEF, 0x3E4C, 0x3EA9, 0x3F05, 0x3F62, 0x3FBD, 0x4019, 0x4074, 0x40D0, 0x412A, 0x4185, 
        0x41DF, 0x4239, 0x4292, 0x42EB, 0x4344, 0x439C, 0x43F4, 0x444C, 0x44A3, 0x44FA, 0x4550, 0x45A6, 0x45FC, 
        0x4651, 0x46A6, 0x46FA, 0x474E, 0x47A1, 0x47F4, 0x4846, 0x4898, 0x48E9, 0x493A, 0x498A, 0x49D9, 0x4A29, 
        0x4A77, 0x4AC5, 0x4B13, 0x4B5F, 0x4BAC, 0x4BF7, 0x4C42, 0x4C8D, 0x4CD7, 0x4D20, 0x4D68, 0x4DB0, 0x4DF7, 
        0x4E3E, 0x4E84, 0x4EC9, 0x4F0E, 0x4F52, 0x4F95, 0x4FD7, 0x5019, 0x505A, 0x509A, 0x50DA, 0x5118, 0x5156, 
        0x5194, 0x51D0, 0x520C, 0x5247, 0x5281, 0x52BA, 0x52F3, 0x532A, 0x5361, 0x5397, 0x53CC, 0x5401, 0x5434, 
        0x5467, 0x5499, 0x54CA, 0x54FA, 0x5529, 0x5558, 0x5585, 0x55B2, 0x55DE, 0x5609, 0x5632, 0x565B, 0x5684, 
        0x56AB, 0x56D1, 0x56F6, 0x571B, 0x573E, 0x5761, 0x5782, 0x57A3, 0x57C3, 0x57E2, 0x57FF, 0x581C, 0x5838, 
        0x5853, 0x586D, 0x5886, 0x589E, 0x58B5, 0x58CB, 0x58E0, 0x58F4, 0x5907, 0x5919, 0x592A, 0x593A, 0x5949, 
        0x5958, 0x5965, 0x5971, 0x597C, 0x5986, 0x598F, 0x5997, 0x599E, 0x59A4, 0x59A9, 0x59AD, 0x59B0, 0x59B2, 0x59B3
        };
    }

    namespace { Spu2 *g_instancia = nullptr; }
    Spu2::Spu2() : m_ram(kRamWords) { reset(); g_instancia = this; }
    void Spu2::ramRw(uint32_t byteAddr, void *data, size_t bytes, bool escribir)
    {
        uint8_t *p = static_cast<uint8_t *>(data);
        uint8_t *ram = reinterpret_cast<uint8_t *>(m_ram.data());
        for (size_t i = 0; i < bytes; ++i)
        {
            const uint32_t a = (byteAddr + static_cast<uint32_t>(i)) & (kRamWords * 2u - 1u);
            if (escribir) ram[a] = p[i]; else p[i] = ram[a];
        }
    }
    Spu2 *Spu2::instancia() { return g_instancia; }

    void Spu2::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        for (Core &c : m_core)
        {
            c = Core{};
            c.regs[MMIX / 2] = 0xFFF;
        }
        m_shared.fill(0);
        m_started = false;
        m_lastCycle = 0;
    }

    int32_t Spu2::volume(uint16_t reg)
    {
        if ((reg & 0x8000u) == 0u)
            return static_cast<int16_t>(static_cast<uint16_t>(reg << 1)); // volumen fijo de 15 bits
        return 0x7FFF; // barrido: aproximado a volumen completo
    }

    uint16_t Spu2::read16(uint32_t address) const
    {
        const uint32_t off = (address - kBase) & 0x7FEu;
        if (off >= 0x760u)
            return m_shared[(off - 0x760u) / 2u];
        const int c = (off >> 10) & 1;
        const uint32_t r = off & 0x3FFu;
        const Core &core = m_core[c];
        if (r < 0x180u)
        {
            const Voice &v = core.v[r >> 4];
            switch (r & 0xFu)
            {
            case 0xA: return static_cast<uint16_t>(v.env);
            case 0xC: return static_cast<uint16_t>(volume(core.regs[(r & ~0xFu) / 2u]) >> 1);
            case 0xE: return static_cast<uint16_t>(volume(core.regs[((r & ~0xFu) + 2u) / 2u]) >> 1);
            default: break;
            }
        }
        else if (r >= VADDR && r < VADDR + 24u * 12u)
        {
            const Voice &v = core.v[(r - VADDR) / 12u];
            switch ((r - VADDR) % 12u)
            {
            case 0: return static_cast<uint16_t>(v.ssa >> 16);
            case 2: return static_cast<uint16_t>(v.ssa);
            case 4: return static_cast<uint16_t>(v.lsa >> 16);
            case 6: return static_cast<uint16_t>(v.lsa);
            case 8: return static_cast<uint16_t>(v.nax >> 16);
            case 10: return static_cast<uint16_t>(v.nax);
            default: break;
            }
        }
        else if (r == TSAH) return static_cast<uint16_t>(core.tsa >> 16);
        else if (r == TSAL) return static_cast<uint16_t>(core.tsa);
        else if (r == ENDX) return static_cast<uint16_t>(core.endx);
        else if (r == ENDX + 2u) return static_cast<uint16_t>(core.endx >> 16);
        return core.regs[r / 2u];
    }

    void Spu2::write16(uint32_t address, uint16_t value)
    {
        const uint32_t off = (address - kBase) & 0x7FEu;
        if (off >= 0x760u)
        {
            // SFN diagnostico (22-12): volumen del eco (EVOL) que pide el juego; sin el, la reverberacion no se oiria.
            if (static uint32_t n = 0; SFN_DIAG && (((off - 0x760u) % 0x28u) == 4u || ((off - 0x760u) % 0x28u) == 6u) && n < 40u)
                ++n, std::fprintf(stderr, "[sfn:eco] EVOL 0x%x = %04x\n", off, value);
            m_shared[(off - 0x760u) / 2u] = value;
            return;
        }
        const int c = (off >> 10) & 1;
        const uint32_t r = off & 0x3FFu;
        Core &core = m_core[c];
        core.regs[r / 2u] = value;
        if (r < 0x180u)
        {
            if ((r & 0xFu) == 0xAu)
                core.v[r >> 4].env = value & 0x7FFF;
            return;
        }
        if (r >= VADDR && r < VADDR + 24u * 12u)
        {
            Voice &v = core.v[(r - VADDR) / 12u];
            switch ((r - VADDR) % 12u)
            {
            case 0: v.ssa = ((value & 0xFu) << 16) | (v.ssa & 0xFFFFu); break;
            case 2: v.ssa = (v.ssa & 0xF0000u) | value; break;
            case 4: v.lsa = ((value & 0xFu) << 16) | (v.lsa & 0xFFFFu); v.lsaManual = true; break;
            case 6: v.lsa = (v.lsa & 0xF0000u) | value; v.lsaManual = true; break;
            case 8: v.nax = ((value & 0xFu) << 16) | (v.nax & 0xFFFFu); break;
            case 10: v.nax = (v.nax & 0xF0000u) | value; break;
            default: break;
            }
            return;
        }
        switch (r)
        {
        case KON: keyOn(c, value); break;
        case KON + 2: keyOn(c, static_cast<uint32_t>(value & 0xFFu) << 16); break;
        case KOFF: keyOff(c, value); break;
        case KOFF + 2: keyOff(c, static_cast<uint32_t>(value & 0xFFu) << 16); break;
        case TSAH: core.tsa = ((value & 0xFu) << 16) | (core.tsa & 0xFFFFu); break;
        case TSAL: core.tsa = (core.tsa & 0xF0000u) | value; { static int n = 0; if (n++ < 30) std::fprintf(stderr, "[sfn:spu2] TSA nucleo=%d = 0x%x\n", c, core.tsa); } break;
        case DATA:
            { static uint64_t n = 0; if ((++n & (n - 1)) == 0) std::fprintf(stderr, "[sfn:spu2] puerto de datos nucleo=%d escrituras=%llu tsa=0x%x\n", c, (unsigned long long)n, core.tsa); }
            m_ram[core.tsa] = value;
            core.tsa = (core.tsa + 1u) & (kRamWords - 1u);
            break;
        case ADMAS:
            if ((value & 3u) == 0u) { core.adma.clear(); core.admaFrames = 0; }
            break;
        default: break;
        }
    }

    void Spu2::keyOn(int c, uint32_t mask)
    {
        Core &core = m_core[c];
        for (int i = 0; i < 24; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            Voice &v = core.v[i];
            v.on = true;
            v.phase = 1;
            v.env = 0;
            v.envWait = 0;
            v.nax = v.ssa;
            v.counter = 0;
            v.bufPos = 28;
            v.s1 = v.s2 = 0;
            v.hist[0] = v.hist[1] = v.hist[2] = v.hist[3] = 0;
            v.lsaManual = false;
            v.blockFlags = 0;
            core.endx &= ~(1u << i);
            {
                // SFN diagnostico (7-11): voces de efectos de verdad (no la muestra muda de 0x2800), con NON/PMON.
                static uint32_t n2 = 0;
                if (SFN_DIAG && v.ssa != 0x2800u && n2++ < 400u)
                {
                    const uint32_t non = core.regs[NON / 2] | (static_cast<uint32_t>(core.regs[NON / 2 + 1]) << 16);
                    const uint32_t pmon = core.regs[PMON / 2] | (static_cast<uint32_t>(core.regs[PMON / 2 + 1]) << 16);
                    {
                        // Integridad de la muestra: bloques hasta la bandera de fin; cabeceras imposibles (filtro > 4)
                        // o desplazamientos raros indican datos mal colocados en la memoria de sonido.
                        uint32_t bloques = 0, malos = 0, raros = 0, fin = 0;
                        for (uint32_t a = v.ssa; bloques < 4000u; a += 8u)
                        {
                            const uint16_t h = m_ram[a & (kRamWords - 1u)];
                            ++bloques;
                            if (((h >> 4) & 0xF) > 4u) ++malos;
                            if ((h & 0xF) > 12u) ++raros;
                            if (h & 0x100u) { fin = h >> 8; break; }
                        }
                        std::fprintf(stderr, "[sfn:spu2muestra] ssa=0x%x bloques=%u filtroMalo=%u shiftRaro=%u finFlags=%x primeros:", v.ssa, bloques, malos, raros, fin);
                        for (uint32_t k = 0; k < 16u; ++k)
                            std::fprintf(stderr, " %04x", m_ram[(v.ssa + k) & (kRamWords - 1u)]);
                        std::fprintf(stderr, "\n");
                    }
                    auto bit24 = [&](uint32_t reg) { return ((core.regs[reg / 2] | (static_cast<uint32_t>(core.regs[reg / 2 + 1]) << 16)) >> i) & 1u; };
                    std::fprintf(stderr, "[sfn:spu2kon] c=%d v=%d ssa=0x%x lsa=0x%x tono=0x%x adsr=%04x/%04x vol=%04x/%04x ruido=%u pmon=%u cab=%04x seco=%u%u efecto=%u%u attr=%04x mmix=%03x\n", c, i,
                                 v.ssa, v.lsa, core.regs[(i * 16 + 4) / 2], core.regs[(i * 16 + 6) / 2], core.regs[(i * 16 + 8) / 2],
                                 core.regs[(i * 16) / 2], core.regs[(i * 16 + 2) / 2], (non >> i) & 1u, (pmon >> i) & 1u, m_ram[v.ssa & (kRamWords - 1u)],
                                 bit24(VMIXL), bit24(VMIXR), bit24(VMIXEL), bit24(VMIXER), core.regs[0x19A / 2], core.regs[MMIX / 2]);
                }
            }
            static uint32_t n = 0;
            if (n++ < 80u)
            {
                uint32_t suma = 0;
                for (uint32_t k = 0; k < 64u; ++k) suma += m_ram[(v.ssa + k) & (kRamWords - 1u)] != 0u;
                std::fprintf(stderr, "[sfn:spu2] KON nucleo=%d voz=%d ssa=0x%x tono=0x%x adsr=%04x/%04x vol=%04x/%04x palabrasNoCero=%u/64 cab=%04x\n", c, i, v.ssa,
                             core.regs[(i * 16 + 4) / 2], core.regs[(i * 16 + 6) / 2], core.regs[(i * 16 + 8) / 2], core.regs[(i * 16) / 2], core.regs[(i * 16 + 2) / 2], suma, m_ram[v.ssa & (kRamWords - 1u)]);
            }
        }
    }

    void Spu2::keyOff(int c, uint32_t mask)
    {
        Core &core = m_core[c];
        for (int i = 0; i < 24; ++i)
            if ((mask & (1u << i)) != 0u && core.v[i].on)
                core.v[i].phase = 4;
    }

    bool Spu2::autoDma(int core) const
    {
        return (m_core[core & 1].regs[ADMAS / 2] & 3u) != 0u;
    }

    void Spu2::dma(int c, bool toSpu, uint8_t *iopRam, uint32_t madr, uint32_t bytes)
    {
        Core &core = m_core[c & 1];
        core.regs[STATX / 2] |= 0x80u;
        if (toSpu && autoDma(c))
        {
            // PCM: trozos de 512 bytes L y 512 bytes R (256 muestras por canal). Se leen al sonar (ver spu2.h).
            m_iopRam = iopRam;
            const uint32_t frames = (bytes / 1024u) * 256u;
            if (frames == 0u)
                return;
            {
                static uint32_t n = 0;
                if (++n <= 40u || (n % 4000u) == 0u)
                    std::fprintf(stderr, "[sfn:spu2] AutoDMA nucleo=%d madr=0x%x pendientes=%zu muestras\n", c, madr, core.admaFrames);
            }
            core.adma.push_back({madr, frames, 0u});
            core.admaFrames += frames;
            while (core.admaFrames > 48000u / 4u && core.adma.size() > 1u) // mas de 250 ms acumulados: fuera lo mas antiguo
            {
                core.admaFrames -= core.adma.front().frames - core.adma.front().pos;
                core.adma.erase(core.adma.begin());
            }
            return;
        }
        const uint32_t words = bytes / 2u;
        for (uint32_t i = 0; i < words; ++i)
        {
            uint16_t w;
            if (toSpu)
            {
                std::memcpy(&w, iopRam + madr + i * 2u, 2);
                m_ram[core.tsa] = w;
            }
            else
            {
                w = m_ram[core.tsa];
                std::memcpy(iopRam + madr + i * 2u, &w, 2);
            }
            core.tsa = (core.tsa + 1u) & (kRamWords - 1u);
        }
        static uint32_t n = 0;
        if (++n <= 20u)
            std::fprintf(stderr, "[sfn:spu2] DMA manual nucleo=%d %s %u bytes madr=0x%x\n", c, toSpu ? "->SPU" : "<-SPU", bytes, madr);
    }

    void Spu2::decodeBlock(Core &core, Voice &v, int c, int idx)
    {
        static const int32_t kF0[5] = {0, 60, 115, 98, 122};
        static const int32_t kF1[5] = {0, 0, -52, -55, -60};
        const uint32_t a = v.nax & (kRamWords - 1u);
        const uint16_t h = m_ram[a];
        int shift = h & 0xF;
        if (shift > 12) shift = 9;
        int filt = (h >> 4) & 0x7;
        if (filt > 4) filt = 4;
        v.blockFlags = static_cast<uint8_t>(h >> 8);
        if ((v.blockFlags & 0x4u) && !v.lsaManual)
            v.lsa = a;
        for (int i = 0; i < 28; ++i)
        {
            const uint16_t w = m_ram[(a + 1u + static_cast<uint32_t>(i / 4)) & (kRamWords - 1u)];
            const int nib = (w >> ((i & 3) * 4)) & 0xF;
            int32_t s = static_cast<int16_t>(static_cast<uint16_t>(nib << 12)) >> shift;
            s += (v.s1 * kF0[filt] + v.s2 * kF1[filt] + 32) >> 6;
            s = std::clamp(s, -32768, 32767);
            v.s2 = v.s1;
            v.s1 = s;
            v.buf[i] = static_cast<int16_t>(s);
        }
        v.bufPos = 0;
        (void)core; (void)c; (void)idx;
    }

    int16_t Spu2::nextSample(Core &core, Voice &v, int c, int idx)
    {
        if (v.bufPos >= 28)
            decodeBlock(core, v, c, idx);
        const int16_t s = v.buf[v.bufPos++];
        if (v.bufPos >= 28)
        {
            // Fin del bloque: avanzar segun las banderas.
            if (v.blockFlags & 0x1u)
            {
                core.endx |= 1u << idx;
                if (v.blockFlags & 0x2u)
                    v.nax = v.lsa;
                else
                {
                    v.on = false;
                    v.phase = 0;
                    v.env = 0;
                }
            }
            else
                v.nax = (v.nax + 8u) & (kRamWords - 1u);
        }
        return s;
    }

    void Spu2::tickEnvelope(Core &core, Voice &v, int idx)
    {
        const uint16_t adsr1 = core.regs[(idx * 16 + 6) / 2];
        const uint16_t adsr2 = core.regs[(idx * 16 + 8) / 2];
        bool exp = false, inc = true;
        int shift = 0, step = 0;
        switch (v.phase)
        {
        case 1: exp = (adsr1 >> 15) & 1; shift = (adsr1 >> 10) & 0x1F; step = 7 - ((adsr1 >> 8) & 3); inc = true; break;
        case 2: exp = true; shift = (adsr1 >> 4) & 0xF; step = -8; inc = false; break;
        case 3:
            exp = (adsr2 >> 15) & 1;
            inc = ((adsr2 >> 14) & 1) == 0;
            shift = (adsr2 >> 8) & 0x1F;
            step = inc ? 7 - ((adsr2 >> 6) & 3) : -8 + ((adsr2 >> 6) & 3);
            break;
        case 4: exp = (adsr2 >> 5) & 1; shift = adsr2 & 0x1F; step = -8; inc = false; break;
        default: return;
        }
        uint32_t cycles = 1u << std::max(0, shift - 11);
        int32_t delta = step << std::max(0, 11 - shift);
        if (exp && inc && v.env > 0x6000) cycles *= 4u;
        if (exp && !inc) delta = delta * v.env >> 15;
        if (++v.envWait < cycles)
            return;
        v.envWait = 0;
        v.env = std::clamp(v.env + delta, 0, 0x7FFF);
        if (v.phase == 1 && v.env >= 0x7FFF)
            v.phase = 2;
        else if (v.phase == 2)
        {
            const int32_t sl = std::min(((adsr1 & 0xF) + 1) * 0x800, 0x7FFF);
            if (v.env <= sl)
                v.phase = 3;
        }
        else if (v.phase == 4 && v.env <= 0)
        {
            v.on = false;
            v.phase = 0;
        }
    }

    void Spu2::mixOne(int32_t &outL, int32_t &outR)
    {
        int32_t coreOutL[2] = {0, 0}, coreOutR[2] = {0, 0};
        int32_t s_stemVL = 0, s_stemVR = 0, s_stemAL = 0, s_stemAR = 0; // diagnostico (ver abajo)
        for (int c = 0; c < 2; ++c)
        {
            Core &core = m_core[c];
            const uint32_t vmixl = core.regs[VMIXL / 2] | (static_cast<uint32_t>(core.regs[VMIXL / 2 + 1] & 0xFF) << 16);
            const uint32_t vmixr = core.regs[VMIXR / 2] | (static_cast<uint32_t>(core.regs[VMIXR / 2 + 1] & 0xFF) << 16);
            const uint32_t vmixel = core.regs[VMIXEL / 2] | (static_cast<uint32_t>(core.regs[VMIXEL / 2 + 1] & 0xFF) << 16);
            const uint32_t vmixer = core.regs[VMIXER / 2] | (static_cast<uint32_t>(core.regs[VMIXER / 2 + 1] & 0xFF) << 16);
            const uint16_t mmix = core.regs[MMIX / 2];
            int32_t vl = 0, vr = 0;
            for (int i = 0; i < 24; ++i)
            {
                Voice &v = core.v[i];
                if (!v.on)
                    continue;
                const uint32_t pitch = std::min<uint32_t>(core.regs[(i * 16 + 4) / 2], 0x3FFFu);
                v.counter += pitch;
                while (v.counter >= 0x1000u && v.on)
                {
                    v.counter -= 0x1000u;
                    v.hist[0] = v.hist[1];
                    v.hist[1] = v.hist[2];
                    v.hist[2] = v.hist[3];
                    v.hist[3] = nextSample(core, v, c, i);
                }
                tickEnvelope(core, v, i);
                if (!v.on)
                    continue;
                // SFN (7-11): interpolacion gaussiana de 4 puntos, como el chip (antes lineal entre 2 muestras). Los
                // efectos estan grabados a ~15 kHz: la lineal dejaba imagenes agudas que sonaban a golpe seco y a
                // ruido (pasos "de madera"). Indice = bits 4-11 del contador de tono.
                const uint32_t gi = (v.counter >> 4) & 0xFFu;
                int32_t s = ((kGauss[0xFFu - gi] * v.hist[0]) >> 15) + ((kGauss[0x1FFu - gi] * v.hist[1]) >> 15) +
                            ((kGauss[0x100u + gi] * v.hist[2]) >> 15) + ((kGauss[gi] * v.hist[3]) >> 15);
                s = (s * v.env) >> 15;
                const int32_t l = (s * volume(core.regs[(i * 16) / 2])) >> 15;
                const int32_t r = (s * volume(core.regs[(i * 16 + 2) / 2])) >> 15;
                const uint32_t bit = 1u << i;
                // Seco por las puertas de MMIX; lo que va al efecto (reverberacion, no emulada) se suma algo atenuado.
                if ((vmixl & bit) && (mmix & 0x800)) vl += l; else if ((vmixel & bit) && (mmix & 0x200)) vl += (l * 3) >> 2;
                if ((vmixr & bit) && (mmix & 0x400)) vr += r; else if ((vmixer & bit) && (mmix & 0x100)) vr += (r * 3) >> 2;
            }
            // Entrada de datos de sonido (AutoDMA).
            int32_t il = 0, ir = 0;
            if (!core.adma.empty() && m_iopRam)
            {
                Core::AdmaBlock &blk = core.adma.front();
                // SFN (7-11, pruebas): cuando se toman los datos del bufer del driver. 0 = cada muestra al sonar;
                // 1 = cada unidad de 256 muestras (512 bytes L + 512 R) al empezar a sonar; 2 = el bloque entero al
                // arrancar la DMA (lo de antes del 6-11). Se elige con sfn_adma_modo.txt.
                static const int s_modo = [] { int m = 0; if (FILE *f = std::fopen("sfn_adma_modo.txt", "r")) { if (std::fscanf(f, "%d", &m) != 1) m = 0; std::fclose(f); } std::fprintf(stderr, "[sfn:spu2] modo de lectura AutoDMA = %d\n", m); return m; }();
                const uint32_t unidad = blk.pos / 256u, j = blk.pos % 256u;
                int16_t l, r;
                const bool copia = (s_modo == 1) || (s_modo == 2 && blk.frames <= 512u);
                if (copia)
                {
                    if ((s_modo == 1 && j == 0u) || (s_modo == 2 && blk.pos == 0u))
                    {
                        const uint32_t u0 = s_modo == 1 ? unidad : 0u, u1 = s_modo == 1 ? unidad + 1u : blk.frames / 256u;
                        for (uint32_t u = u0; u < u1; ++u)
                        {
                            std::memcpy(blk.copiaL + (u - (s_modo == 1 ? unidad : 0u)) * 256u, m_iopRam + blk.madr + u * 1024u, 512u);
                            std::memcpy(blk.copiaR + (u - (s_modo == 1 ? unidad : 0u)) * 256u, m_iopRam + blk.madr + u * 1024u + 512u, 512u);
                        }
                    }
                    const uint32_t k = s_modo == 1 ? j : blk.pos;
                    l = blk.copiaL[k];
                    r = blk.copiaR[k];
                }
                else
                {
                    const uint32_t off = blk.madr + unidad * 1024u + j * 2u;
                    std::memcpy(&l, m_iopRam + off, 2);
                    std::memcpy(&r, m_iopRam + off + 512u, 2);
                }
                il = l;
                ir = r;
                --core.admaFrames;
                if (++blk.pos >= blk.frames)
                    core.adma.erase(core.adma.begin());
                {
                    // SFN (13-11): cuando el juego para una voz o un efecto del flujo, el driver pasa de la onda a cero
                    // exacto de una muestra a la siguiente (medido en el duelo con Gaia: de -12574 a 0), y eso suena a
                    // golpe seco. Si llega cero exacto en los dos canales justo despues de un valor alto, se apaga en
                    // ~1 ms (cada muestra 7/8 de la anterior) en vez de cortar. sfn_adma_sin_relleno.txt lo quita.
                    static const bool s_apagado = [] { FILE *f = std::fopen("sfn_adma_sin_relleno.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
                    if (s_apagado && il == 0 && ir == 0 && (std::abs(core.admaUltL) > 512 || std::abs(core.admaUltR) > 512))
                    {
                        il = core.admaUltL * 7 / 8;
                        ir = core.admaUltR * 7 / 8;
                    }
                }
                core.admaPrevL = core.admaUltL; core.admaPrevR = core.admaUltR;
                core.admaUltL = il; core.admaUltR = ir;
                core.admaFaltan = 0;
            }
            else
            {
                static uint64_t vacios = 0, s_rellenos = 0;
                if (autoDma(c) && (++vacios & (vacios - 1)) == 0)
                    std::fprintf(stderr, "[sfn:spu2] AutoDMA sin datos (nucleo %d): %llu muestras (rellenadas %llu)\n", c, (unsigned long long)vacios, (unsigned long long)s_rellenos);
                // SFN (13-11): el driver CRI entrega cada bloque de 512 muestras justo cuando se acaba el anterior y, mas
                // o menos una vez por segundo, llega una muestra tarde. Antes esa muestra salia a cero: un salto de miles
                // de unidades en mitad de la onda, que se oia como un chasquido continuo en la musica y las voces
                // (medido: 50 en 40 s en Greensleeves, 107 en 100 s en el duelo con Gaia). El chip real tiene los datos
                // ya en su bufer y no hace ese hueco. Ahora la primera muestra que falta continua la onda (la ultima
                // mas la diferencia con la anterior) y, si siguen faltando (el flujo se ha parado de verdad), se apaga
                // en ~1 ms en vez de cortar en seco. sfn_adma_sin_relleno.txt vuelve al cero.
                static const bool s_relleno = [] { FILE *f = std::fopen("sfn_adma_sin_relleno.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
                if (s_relleno && (core.admaUltL != 0 || core.admaUltR != 0))
                {
                    if (core.admaFaltan == 0u)
                    {
                        il = std::clamp(2 * core.admaUltL - core.admaPrevL, -32768, 32767);
                        ir = std::clamp(2 * core.admaUltR - core.admaPrevR, -32768, 32767);
                        ++s_rellenos;
                    }
                    else
                    {
                        il = core.admaUltL * 7 / 8;
                        ir = core.admaUltR * 7 / 8;
                    }
                    core.admaPrevL = core.admaUltL; core.admaPrevR = core.admaUltR;
                    core.admaUltL = il; core.admaUltR = ir;
                    ++core.admaFaltan;
                }
            }
            s_stemVL += vl;
            s_stemVR += vr;
            s_stemAL += il;
            s_stemAR += ir;
            const uint32_t sh = c == 0 ? 0u : 0x28u / 2u;
            const int32_t bvolL = static_cast<int16_t>(m_shared[sh + 6]), bvolR = static_cast<int16_t>(m_shared[sh + 7]);
            int32_t l = vl + (((mmix & 0x80) || (mmix & 0x20)) ? (il * bvolL) >> 15 : 0);
            int32_t r = vr + (((mmix & 0x40) || (mmix & 0x10)) ? (ir * bvolR) >> 15 : 0);
            if (c == 1)
            {
                // Entrada externa: la salida del nucleo 0.
                const int32_t avolL = static_cast<int16_t>(m_shared[sh + 4]), avolR = static_cast<int16_t>(m_shared[sh + 5]);
                if ((mmix & 0x8) || (mmix & 0x2)) l += (coreOutL[0] * avolL) >> 15;
                if ((mmix & 0x4) || (mmix & 0x1)) r += (coreOutR[0] * avolR) >> 15;
            }
            coreOutL[c] = (std::clamp(l, -32768, 32767) * volume(m_shared[sh + 0])) >> 15;
            coreOutR[c] = (std::clamp(r, -32768, 32767) * volume(m_shared[sh + 1])) >> 15;
        }
        {
            // SFN diagnostico (sfn_wav.txt): pistas separadas de la mezcla, 48 kHz estereo 16 bits:
            // sfn_voces.raw = voces del SPU2 (efectos), sfn_flujo.raw = AutoDMA (lo que mezcla el driver CRI).
            static FILE *fv = [] { FILE *t = std::fopen("sfn_wav.txt", "r"); if (!t) return (FILE *)nullptr; std::fclose(t); return std::fopen("sfn_voces.raw", "wb"); }();
            static FILE *fa = fv ? std::fopen("sfn_flujo.raw", "wb") : nullptr;
            if (fv && fa)
            {
                static int16_t bv[8192], ba[8192];
                static size_t n = 0;
                bv[n] = static_cast<int16_t>(std::clamp(s_stemVL, -32768, 32767));
                bv[n + 1] = static_cast<int16_t>(std::clamp(s_stemVR, -32768, 32767));
                ba[n] = static_cast<int16_t>(std::clamp(s_stemAL, -32768, 32767));
                ba[n + 1] = static_cast<int16_t>(std::clamp(s_stemAR, -32768, 32767));
                n += 2;
                if (n == 8192)
                {
                    std::fwrite(bv, 2, n, fv);
                    std::fwrite(ba, 2, n, fa);
                    std::fflush(fv);
                    std::fflush(fa);
                    n = 0;
                }
            }
        }
        outL = coreOutL[1];
        outR = coreOutR[1];
    }

    void Spu2::advance(uint64_t iopCycle)
    {
        if (!m_started)
        {
            m_started = true;
            m_lastCycle = iopCycle;
            return;
        }
        if (iopCycle <= m_lastCycle)
            return;
        uint64_t n = (iopCycle - m_lastCycle) / kCyclesPerSample;
        if (n == 0)
            return;
        m_lastCycle += n * kCyclesPerSample;
        if (n > 48000u)
            n = 48000u;
        m_out.resize(static_cast<size_t>(n) * 2u);
        for (uint64_t i = 0; i < n; ++i)
        {
            int32_t l, r;
            mixOne(l, r);
            m_out[i * 2u] = sat16(l);
            m_out[i * 2u + 1u] = sat16(r);
        }
        ps2x::iop::spu2PushFrames(m_out.data(), static_cast<size_t>(n));
        static uint64_t total = 0;
        total += n;
        if (total >= 48000u * 30u)
        {
            total = 0;
            int activas = 0;
            for (const Core &core : m_core)
                for (const Voice &v : core.v)
                    activas += v.on;
            std::fprintf(stderr, "[sfn:spu2] adma0 pendiente=%zu ms\n", m_core[0].admaFrames / 48u);
            std::fprintf(stderr, "[sfn:spu2] voces=%d mvol0=%04x %04x bvol0=%04x %04x mvol1=%04x %04x avol1=%04x %04x mmix=%03x/%03x\n", activas,
                         m_shared[0], m_shared[1], m_shared[6], m_shared[7], m_shared[0x14], m_shared[0x15], m_shared[0x18], m_shared[0x19],
                         m_core[0].regs[MMIX / 2], m_core[1].regs[MMIX / 2]);
        }
    }
}

namespace ps2x::iop
{
    void spu2WriteRam(uint32_t byteAddr, const void *data, size_t bytes) noexcept
    {
        if (detail::Spu2 *s = detail::Spu2::instancia())
            s->ramRw(byteAddr, const_cast<void *>(data), bytes, true);
    }
    void spu2ReadRam(uint32_t byteAddr, void *data, size_t bytes) noexcept
    {
        if (detail::Spu2 *s = detail::Spu2::instancia())
            s->ramRw(byteAddr, data, bytes, false);
    }
}
