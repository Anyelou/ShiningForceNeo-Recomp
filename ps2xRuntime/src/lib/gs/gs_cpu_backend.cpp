#include "sfn_options.h" // SFN: contador de fotogramas del juego (g_sfnFotogramasJuego)
#include <array>
#include <chrono>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <iostream>
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace GSInternal;
void sfnFijarHilo(const char *papel); // sfn_profiler.cpp: afinidad de hilos (sfn_afinidad.txt)
// SFN diagnostico (7-11, sfn_pixel.txt "x y"): durante los fotogramas listados (sfn_listado_prims.txt en modo L) se
// apunta en traza_pixel.txt cada intento de escribir ese pixel: primitiva, Z, color de entrada y lo que habia.
std::atomic<bool> g_sfnPixOn{false};
int g_sfnPixX = -1, g_sfnPixY = -1;
uint32_t g_sfnPixPrim = 0;
std::mutex g_sfnPixMutex;

namespace
{
    void sfnBandsBarrier(); // SFN: definida mas abajo (dibujo por franjas)
}
namespace
{
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        // SFN: redondeo como std::lround (mitades lejos de cero) sin llamar a la biblioteca: se hacia 4 veces por
        // pixel con filtro bilineal y era ~5% del hilo del GS. Exacto para |v| < 2^23 (aqui 0..255).
        const float v = top + (bottom - top) * fy;
        int i = static_cast<int>(v);
        const float frac = v - static_cast<float>(i);
        if (frac >= 0.5f)
            ++i;
        else if (frac <= -0.5f)
            --i;
        return clampU8(i);
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    {
        // SFN prueba (sfn_gstest.txt): las escrituras reales T8 y CT32 deben caer en la direccion que da la formula
        // del GS (GSPSMT8::addrPSMT8 / GSPSMCT32::addrPSMCT32). Se comprueba en las zonas de texturas de Max.
        FILE *flag = std::fopen("sfn_gstest.txt", "r");
        if (flag)
        {
            std::fclose(flag);
            std::vector<uint8_t> mem(GSMem::MEMORY_SIZE, 0u);
            uint32_t bad8 = 0, bad32 = 0;
            for (uint32_t bp : {0x3cf8u, 0x36e0u, 0x36f0u})
            {
                for (uint32_t y = 0; y < 128u; ++y)
                    for (uint32_t x = 0; x < 128u; ++x)
                    {
                        const uint32_t a = GSPSMT8::addrPSMT8(bp, 2u, x, y) % GSMem::MEMORY_SIZE;
                        GSMem::WriteP8(mem.data(), bp, 2u, x, y, 0xABu);
                        if (mem[a] != 0xABu && bad8++ < 10u)
                            std::fprintf(stderr, "[sfn:gstest] T8 bp=%x (%u,%u): formula %x no escrita\n", bp, x, y, a);
                        std::fill(mem.begin(), mem.end(), 0u);
                    }
                for (uint32_t y = 0; y < 64u; ++y)
                    for (uint32_t x = 0; x < 64u; ++x)
                    {
                        const uint32_t a = GSPSMCT32::addrPSMCT32(bp, 1u, x, y) % GSMem::MEMORY_SIZE;
                        GSMem::WriteCT32(mem.data(), bp, 1u, x, y, 0x04030201u);
                        if ((mem[a] != 1u || mem[a + 3] != 4u) && bad32++ < 10u)
                            std::fprintf(stderr, "[sfn:gstest] CT32 bp=%x (%u,%u): formula %x no escrita\n", bp, x, y, a);
                        std::fill(mem.begin(), mem.end(), 0u);
                    }
            }
            std::fprintf(stderr, "[sfn:gstest] fallos T8=%u CT32=%u\n", bad8, bad32);
        }
    }
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}

void GSCpuBackend::Reset()
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_texturePageCache.Invalidate();
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

#include <thread>
#include <condition_variable>
#include <functional>
#include <immintrin.h>
// SFN: pool de hilos para repartir por filas las primitivas grandes (cada pixel de una primitiva es independiente).
namespace
{
    thread_local bool t_sfnAux = false; // true en los hilos auxiliares del pool
    // SFN: filas que le tocan a este hilo de una primitiva en segundo plano (ver GSCpuBackend::Submit y sfnRunRows).
    thread_local bool t_sfnFiltroFilas = false;
    thread_local int t_sfnFilaLo = 0, t_sfnFilaHi = -1;
}
namespace
{
    class SfnRowPool
    {
    public:
        SfnRowPool()
        {
            // SFN: se dejan libres los hilos del juego, del VU1 y del GS y uno mas (audio/IOP). sfn_gs_hilos.txt
            // fija el numero (para medir).
            unsigned n = std::thread::hardware_concurrency();
            n = n > 5u ? n - 5u : 1u;
            if (n > 12u)
                n = 12u;
            if (FILE *f = std::fopen("sfn_gs_hilos.txt", "r"))
            {
                unsigned v = 0;
                if (std::fscanf(f, "%u", &v) == 1 && v >= 1u && v <= 32u)
                    n = v;
                std::fclose(f);
            }
            std::fprintf(stderr, "[sfn:gs] hilos auxiliares de dibujo: %u\n", n);
            m_workers = static_cast<int>(n);
            for (unsigned i = 0; i < n; ++i)
                std::thread([this] { t_sfnAux = true; sfnFijarHilo("GSaux"); loop(); }).detach();
        }
        // SFN: los ayudantes esperan activamente unos microsegundos antes de dormirse, y solo se despierta (llamada
        // al sistema) a los que de verdad duermen. Antes cada primitiva grande despertaba a los 12 hilos y luego
        // esperaba a que terminasen: ~23% del hilo del GS en sincronizacion. El reparto de filas no cambia.
        // Espera activa de los auxiliares antes de dormir (sfn_spin.txt la cambia, para medir).
        const int kSpinTrabajador = [] { int s = 4000; if (FILE *f = std::fopen("sfn_spin.txt", "r")) { if (std::fscanf(f, "%d", &s) != 1 || s < 0) s = 4000; std::fclose(f); } return s; }();
        static constexpr int kSpinGs = 20000;
        void run(int y0, int y1, const std::function<void(int, int)> &fn)
        {
            terminar();
            preparar(y0, y1, &fn);
            work();
            esperar();
        }

        // SFN: primitiva en segundo plano (ver GSCpuBackend::Submit): los ayudantes la dibujan mientras el hilo del GS
        // sigue con otras que no se cruzan con ella. terminar() la completa (ayudando) antes de cualquier cosa que
        // pueda depender de ella. Solo los llama el hilo del GS.
        void lanzar(int y0, int y1, std::function<void(int, int)> fn)
        {
            terminar();
            m_asyncFn = std::move(fn);
            m_dueno.store(std::this_thread::get_id(), std::memory_order_relaxed);
            preparar(y0, y1, &m_asyncFn);
            m_enVuelo = true;
            m_enVueloA.store(true, std::memory_order_release);
        }
        void terminar()
        {
            if (t_sfnAux || !m_enVuelo) // un auxiliar nunca espera (seria esperarse a si mismo)
                return;
            work();
            esperar();
            m_enVuelo = false;
            m_enVueloA.store(false, std::memory_order_release);
        }
        bool enVuelo() const { return m_enVuelo; }
        // Desde cualquier hilo: si es el que la lanzo, la completa ayudando; si es otro (la presentacion, por ejemplo),
        // espera a que esten hechos todos los trozos. Los demas hilos deben llamarlo con el cerrojo del GS cogido, para
        // que el hilo del GS no pueda lanzar otra entretanto.
        void esperarCualquiera()
        {
            if (t_sfnAux || !m_enVueloA.load(std::memory_order_acquire))
                return;
            if (m_dueno.load(std::memory_order_relaxed) == std::this_thread::get_id())
            {
                terminar();
                return;
            }
            while (m_enVueloA.load(std::memory_order_acquire) &&
                   m_hechos.load(std::memory_order_acquire) < m_trozos.load(std::memory_order_acquire))
                std::this_thread::yield();
        }

    private:
        void preparar(int y0, int y1, const std::function<void(int, int)> *job)
        {
            int sleepers = 0;
            {
                std::unique_lock<std::mutex> l(m_m);
                // Ningun ayudante puede seguir dentro de la primitiva anterior al cambiar los datos.
                while (m_active.load(std::memory_order_acquire) != 0)
                {
                    l.unlock();
                    _mm_pause();
                    l.lock();
                }
                m_job = job;
                m_y0 = y0;
                m_y1 = y1;
                const int rows = y1 - y0 + 1;
                // SFN: reparto en trozos de rows/36 filas (minimo 2). Medido: trozos de 8 filas alineados a los bloques de
                // VRAM (para no compartir lineas de cache) van peor, las primitivas medianas se reparten entre pocos hilos.
                // sfn_trozo.txt fija las filas por trozo (alineados a 8), para medir.
                static const int s_trozo = [] { int v = 0; if (FILE *f = std::fopen("sfn_trozo.txt", "r")) { if (std::fscanf(f, "%d", &v) != 1) v = 0; std::fclose(f); } return v; }();
                (void)rows;
                m_base = s_trozo > 0 ? (y0 & ~7) : y0;
                m_chunk = s_trozo > 0 ? s_trozo : std::max(2, rows / (3 * (m_workers + 1)));
                m_trozos.store(y1 >= m_base ? (y1 - m_base) / m_chunk + 1 : 0, std::memory_order_relaxed);
                m_hechos.store(0, std::memory_order_relaxed);
                m_next.store(0);
                m_gen.fetch_add(1, std::memory_order_release);
                sleepers = m_sleepers;
            }
            if (sleepers > 0)
                m_cv.notify_all();
        }
        // Tras work() del hilo del GS: todos los trozos estan cogidos; falta que acaben los ayudantes que los tienen.
        void esperar()
        {
            for (int spin = 0; m_active.load(std::memory_order_acquire) != 0; ++spin)
            {
                if (spin < kSpinGs)
                {
                    _mm_pause();
                    continue;
                }
                std::unique_lock<std::mutex> l(m_m);
                m_gsWaiting = true;
                m_done.wait(l, [this] { return m_active.load(std::memory_order_acquire) == 0; });
                m_gsWaiting = false;
                break;
            }
        }
        void work()
        {
            for (;;)
            {
                const int c = m_next.fetch_add(1);
                const int a = m_base + c * m_chunk;
                if (a > m_y1)
                    break;
                (*m_job)(std::max(a, m_y0), std::min(m_y1, a + m_chunk - 1));
                m_hechos.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        void loop()
        {
            uint64_t seen = 0;
            for (;;)
            {
                // Espera activa breve; si no llega trabajo, a dormir.
                for (int spin = 0; spin < kSpinTrabajador && m_gen.load(std::memory_order_acquire) == seen; ++spin)
                    _mm_pause();
                std::unique_lock<std::mutex> l(m_m);
                if (m_gen.load(std::memory_order_acquire) == seen)
                {
                    ++m_sleepers;
                    m_cv.wait(l, [&] { return m_gen.load(std::memory_order_acquire) != seen; });
                    --m_sleepers;
                }
                seen = m_gen.load(std::memory_order_acquire);
                m_active.fetch_add(1, std::memory_order_acq_rel); // se une bajo el cerrojo, como antes
                l.unlock();
                work();
                if (m_active.fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    std::lock_guard<std::mutex> g(m_m);
                    if (m_gsWaiting)
                        m_done.notify_all();
                }
            }
        }
        std::mutex m_m;
        std::condition_variable m_cv, m_done;
        const std::function<void(int, int)> *m_job = nullptr;
        std::function<void(int, int)> m_asyncFn;
        bool m_enVuelo = false;                      // solo lo usa el hilo que lanza
        std::atomic<bool> m_enVueloA{false};         // copia para los demas hilos
        std::atomic<std::thread::id> m_dueno{};      // hilo que lanzo la primitiva en segundo plano
        std::atomic<int> m_trozos{0}, m_hechos{0};   // trozos del trabajo actual y trozos terminados
        int m_y0 = 0, m_y1 = -1, m_base = 0, m_chunk = 1, m_workers = 1, m_sleepers = 0;
        bool m_gsWaiting = false;
        std::atomic<int> m_active{0};
        std::atomic<int> m_next{0};
        std::atomic<uint64_t> m_gen{0};
    };
    SfnRowPool &sfnRowPool()
    {
        static SfnRowPool pool;
        return pool;
    }
    // Area minima para repartir una primitiva entre hilos (sfn_par_min.txt puede cambiarla para medir).
    // Medido en partida: 4096 -> 10,0 fps (el juego esperaba al GS un 22% del tiempo), 1024 -> 11,0, 256 -> 10,9.
    const int64_t kSfnParallelMinPixels = []
    {
        int64_t v = 1024;
        if (FILE *f = std::fopen("sfn_par_min.txt", "r"))
        {
            long long x = 0;
            if (std::fscanf(f, "%lld", &x) == 1 && x > 0)
                v = x;
            std::fclose(f);
        }
        return v;
    }();

    // SFN: dibujo por franjas. La pantalla se reparte en franjas horizontales de 16 filas; cada hilo de dibujo
    // se queda con las franjas k, k+N, k+2N... y procesa TODAS las primitivas en el orden en que llegan, pero
    // solo escribe los pixeles de sus franjas. Asi cada pixel lo escribe siempre el mismo hilo, en orden.
    // Antes de cualquier cosa que lea o escriba VRAM fuera del dibujo (transferencias, CLUT, lecturas...), al
    // cambiar de buffer de destino o si la textura puede salir del buffer que se esta dibujando, se espera a
    // que todos los hilos terminen (barrera). Solo se activa con sfn_gs_bandas.txt.
    thread_local int t_sfnBand = -1; // franja del hilo actual (-1: no es un hilo de franjas)
    thread_local const uint16_t *t_sfnClut = nullptr; // paleta copiada con la primitiva que dibuja este hilo
    uint32_t g_sfnLastFrameLo = 0, g_sfnLastFrameHi = 0, g_sfnLastZLo = 0, g_sfnLastZHi = 0;
    int g_sfnBands = 1;
    // SFN: filas por franja = 1 << kSfnStripeShift (sfn_franja.txt lo cambia, para medir).
    const int kSfnStripeShift = [] { int s = 4; if (FILE *f = std::fopen("sfn_franja.txt", "r")) { if (std::fscanf(f, "%d", &s) != 1 || s < 0 || s > 6) s = 4; std::fclose(f); } return s; }();

    bool sfnBandsEnabled()
    {
        static const bool enabled = []
        {
            // Desactivado por defecto: medido, no mejora al hilo unico (112 frente a 106 fotogramas cada 5 s).
            FILE *f = std::fopen("sfn_gs_bandas.txt", "r");
            if (f)
                std::fclose(f);
            return f != nullptr && std::thread::hardware_concurrency() >= 6u;
        }();
        return enabled;
    }

    class SfnBandEngine
    {
    public:
        using DrawFn = std::function<void(const GSPrimitiveBatch &)>;

        SfnBandEngine(int bands, DrawFn draw)
            : m_bands(bands), m_draw(std::move(draw)), m_ring(kRing), m_cluts(kRing)
        {
            g_sfnBands = bands;
            for (int k = 0; k < bands; ++k)
                std::thread([this, k] { loop(k); }).detach();
        }

        void submit(const GSPrimitiveBatch &batch, const uint16_t *clut)
        {
            const uint64_t p = m_produced.load(std::memory_order_relaxed);
            while (p - minDone() >= kRing)
                std::this_thread::yield();
            m_ring[p % kRing] = batch;
            std::memcpy(m_cluts[p % kRing].data(), clut, sizeof(uint16_t) * 512u);
            m_produced.store(p + 1u, std::memory_order_release);
            if (m_sleepers.load(std::memory_order_acquire) > 0)
            {
                {
                    std::lock_guard<std::mutex> l(m_m);
                }
                m_cv.notify_all();
            }
        }

        void barrier()
        {
            const uint64_t p = m_produced.load(std::memory_order_relaxed);
            uint32_t spins = 0;
            while (minDone() < p)
            {
                if (++spins < 256u)
                    _mm_pause();
                else
                    std::this_thread::yield();
            }
        }

    private:
        static constexpr uint64_t kRing = 16384u;
        struct alignas(64) Done
        {
            std::atomic<uint64_t> value{0};
        };

        uint64_t minDone() const
        {
            uint64_t m = ~0ull;
            for (int k = 0; k < m_bands; ++k)
                m = std::min<uint64_t>(m, m_done[k].value.load(std::memory_order_acquire));
            return m;
        }

        void loop(int k)
        {
            t_sfnBand = k;
            uint64_t next = 0;
            for (;;)
            {
                if (next < m_produced.load(std::memory_order_acquire))
                {
                    t_sfnClut = m_cluts[next % kRing].data();
                    m_draw(m_ring[next % kRing]);
                    m_done[k].value.store(++next, std::memory_order_release);
                    continue;
                }
                bool got = false;
                for (int s = 0; s < 64 && !got; ++s)
                {
                    _mm_pause();
                    got = next < m_produced.load(std::memory_order_acquire);
                }
                if (got)
                    continue;
                std::unique_lock<std::mutex> l(m_m);
                m_sleepers.fetch_add(1, std::memory_order_acq_rel);
                m_cv.wait_for(l, std::chrono::milliseconds(2), [&] { return next < m_produced.load(std::memory_order_acquire); });
                m_sleepers.fetch_sub(1, std::memory_order_acq_rel);
            }
        }

        int m_bands;
        DrawFn m_draw;
        std::vector<GSPrimitiveBatch> m_ring;
        std::vector<std::array<uint16_t, 512>> m_cluts; // paleta vigente al encolar cada primitiva
        alignas(64) std::atomic<uint64_t> m_produced{0};
        Done m_done[16];
        std::atomic<int> m_sleepers{0};
        std::mutex m_m;
        std::condition_variable m_cv;
    };

    SfnBandEngine *g_sfnBandEngine = nullptr;

    uint64_t g_sfnBarrierN = 0, g_sfnBandSubmitN = 0, g_sfnBarFrame = 0, g_sfnBarTex = 0;
    void sfnBandsBarrier()
    {
        if (g_sfnBandEngine)
            ++g_sfnBarrierN,
            g_sfnBandEngine->barrier();
        sfnRowPool().esperarCualquiera(); // SFN: y la primitiva en segundo plano, si la hay
    }

    // Rango aproximado (por exceso, en bytes de VRAM) que ocupa un buffer de 'width' (unidades de 64 px) por
    // 'height' filas a partir de 'baseBytes'. Se usa solo para decidir barreras.
    // Tamano en pixeles de una pagina de VRAM (8 KB) segun el formato.
    void sfnPageDims(uint32_t psm, uint32_t &pw, uint32_t &ph)
    {
        switch (psm & 0x3Fu)
        {
        case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: // CT16, CT16S, Z16, Z16S
            pw = 64u; ph = 64u; break;
        case 0x13u: // T8
            pw = 128u; ph = 64u; break;
        case 0x14u: // T4
            pw = 128u; ph = 128u; break;
        default: // CT32, CT24, Z32, Z24, T8H, T4HL, T4HH
            pw = 64u; ph = 32u; break;
        }
    }

    // Rango de VRAM (bytes) de un buffer de 'width' x 'height' pixeles con 'bufWidth64' (unidades de 64 px)
    // de ancho de linea que empieza en 'baseBytes'. Por exceso (paginas completas).
    void sfnBufferRange(uint32_t baseBytes, uint32_t psm, uint32_t bufWidth64, uint32_t height, uint32_t &lo, uint32_t &hi)
    {
        uint32_t pw, ph;
        sfnPageDims(psm, pw, ph);
        const uint32_t pagesPerRow = std::max<uint32_t>((std::max<uint32_t>(bufWidth64, 1u) * 64u + pw - 1u) / pw, 1u);
        const uint32_t pageRows = std::max<uint32_t>((height + ph - 1u) / ph, 1u);
        lo = baseBytes;
        hi = baseBytes + pagesPerRow * pageRows * 8192u;
    }

    // SFN: primitivas en segundo plano (ver GSCpuBackend::Submit). Huella de una primitiva: rectangulo de pantalla
    // (por exceso) y rangos de VRAM (por exceso, en bytes) de su buffer de color, de Z y de su textura.
    struct SfnHuella
    {
        int x0 = 0, y0 = 0, x1 = -1, y1 = -1;
        uint64_t fKey = 0, zKey = 0;
        uint32_t fLo = 0, fHi = 0, zLo = 0, zHi = 0, tLo = 0, tHi = 0;
        bool tex = false;
        bool asincrona = false; // grande y de un tipo que se dibuja por filas (triangulo o sprite)
    };
    SfnHuella g_sfnEnVuelo;

    bool sfnAsyncOn()
    {
        static const bool on = [] { FILE *f = std::fopen("sfn_gs_async.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        return on;
    }

    void sfnHuella(const GSPrimitiveBatch &b, SfnHuella &h)
    {
        const auto &ctx = b.state.context;
        const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4), ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
        float mnx = 1e30f, mny = 1e30f, mxx = -1e30f, mxy = -1e30f;
        for (uint32_t i = 0; i < b.vertexCount && i < 3u; ++i)
        {
            mnx = std::min(mnx, b.vertices[i].x - ofx);
            mxx = std::max(mxx, b.vertices[i].x - ofx);
            mny = std::min(mny, b.vertices[i].y - ofy);
            mxy = std::max(mxy, b.vertices[i].y - ofy);
        }
        auto aInt = [](float v) { return static_cast<int>(std::clamp(v, -100000.0f, 100000.0f)); };
        h.x0 = std::max(aInt(std::floor(mnx)) - 2, static_cast<int>(ctx.scissor.x0));
        h.x1 = std::min(aInt(std::ceil(mxx)) + 2, static_cast<int>(ctx.scissor.x1));
        h.y0 = std::max(aInt(std::floor(mny)) - 2, static_cast<int>(ctx.scissor.y0));
        h.y1 = std::min(aInt(std::ceil(mxy)) + 2, static_cast<int>(ctx.scissor.y1));
        h.fKey = (static_cast<uint64_t>(ctx.frame.fbp) << 32) | (static_cast<uint64_t>(ctx.frame.fbw) << 8) | ctx.frame.psm;
        h.zKey = (static_cast<uint64_t>(ctx.zbuf.zbp) << 8) | ctx.zbuf.psm;
        const uint32_t height = static_cast<uint32_t>(std::max<int64_t>(static_cast<int64_t>(ctx.scissor.y1), 0)) + 1u;
        sfnBufferRange(ctx.frame.fbp * 8192u, ctx.frame.psm, ctx.frame.fbw, height, h.fLo, h.fHi);
        sfnBufferRange(ctx.zbuf.zbp * 8192u, ctx.zbuf.psm, ctx.frame.fbw, height, h.zLo, h.zHi);
        h.tex = b.state.prim.tme;
        if (h.tex)
        {
            const uint32_t w64 = std::max<uint32_t>(ctx.tex0.tbw, (static_cast<uint32_t>(std::max<int64_t>(static_cast<int64_t>(b.state.textureWidth), 1)) + 63u) / 64u);
            // tbp0 va en bloques de 256 bytes y puede no estar alineado a pagina: una pagina de margen.
            sfnBufferRange(ctx.tex0.tbp0 * 256u, ctx.tex0.psm, w64,
                           static_cast<uint32_t>(std::max<int64_t>(static_cast<int64_t>(b.state.textureHeight), 1)), h.tLo, h.tHi);
            h.tHi += 8192u;
        }
        const uint32_t type = b.state.prim.type & 7u;
        const int64_t area = static_cast<int64_t>(h.x1 - h.x0 + 1) * static_cast<int64_t>(h.y1 - h.y0 + 1);
        h.asincrona = (type >= 3u && type <= 6u) && h.x1 >= h.x0 && h.y1 >= h.y0 && area >= kSfnParallelMinPixels &&
                      (h.y1 - h.y0) >= 8;
    }

    // ¿Puede la primitiva n depender de la que esta en vuelo (o al reves)?
    bool sfnCruza(const SfnHuella &n, const SfnHuella &o)
    {
        auto solapa = [](uint32_t aLo, uint32_t aHi, uint32_t bLo, uint32_t bHi) { return aLo < bHi && bLo < aHi; };
        if (o.tex && (solapa(n.fLo, n.fHi, o.tLo, o.tHi) || solapa(n.zLo, n.zHi, o.tLo, o.tHi)))
            return true; // escribiria en la textura que la otra esta leyendo
        if (n.tex && (solapa(n.tLo, n.tHi, o.fLo, o.fHi) || solapa(n.tLo, n.tHi, o.zLo, o.zHi)))
            return true; // leeria de lo que la otra esta dibujando
        if (solapa(n.fLo, n.fHi, o.zLo, o.zHi) || solapa(n.zLo, n.zHi, o.fLo, o.fHi))
            return true;
        if (!solapa(n.fLo, n.fHi, o.fLo, o.fHi) && !solapa(n.zLo, n.zHi, o.zLo, o.zHi))
            return false; // memoria distinta
        if (n.fKey != o.fKey || n.zKey != o.zKey)
            return true;
        // Mismos buffers: solo si se cruzan en pantalla.
        return !(n.x1 < o.x0 || o.x1 < n.x0 || n.y1 < o.y0 || o.y1 < n.y0);
    }

    // SFN: la copia final a 0x68 se hace una vez por fotograma: fotogramas reales por segundo en el log ([sfn:fps]).
    void sfnContarFotograma(const GSPrimitiveBatch &batch)
    {
        if (batch.state.context.frame.fbp != 0x68u || batch.state.prim.type != 6u)
            return;
        g_sfnFotogramasJuego.fetch_add(1u, std::memory_order_relaxed); // contador de fps de las opciones
        static uint32_t s_frames = 0;
        static auto s_t0 = std::chrono::steady_clock::now();
        ++s_frames;
        const auto now = std::chrono::steady_clock::now();
        g_sfnImagenT.store(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count(), std::memory_order_release);
        const double dt = std::chrono::duration<double>(now - s_t0).count();
        if (dt >= 5.0)
        {
            std::fprintf(stderr, "[sfn:fps] %.1f\n", s_frames / dt);
            s_frames = 0;
            s_t0 = now;
        }
    }

    // Copia de la primitiva en vuelo y de su paleta (solo hay una en vuelo; se reescriben despues de terminarla).
    GSPrimitiveBatch g_sfnAsyncBatch;
    std::array<uint16_t, 512> g_sfnAsyncClut{};
}
uint64_t g_sfnParN = 0, g_sfnParPx = 0;
uint64_t g_sfnPix = 0, g_sfnTexS = 0, g_sfnTLock = 0, g_sfnPrimT[8] = {}, g_sfnPrimN[8] = {}, g_sfnPrimPix[8] = {};
static void sfnGsReport()
{
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5))
        return;
    last = now;
    static uint64_t p0 = 0, p1 = 0, p2 = 0, pt[8] = {}, pn[8] = {}, pp[8] = {};
    static uint64_t q0 = 0, q1 = 0; std::cerr << "[sfn:gsr] parN=" << (g_sfnParN - q0) << " parPx=" << (g_sfnParPx - q1); q0 = g_sfnParN; q1 = g_sfnParPx; std::cerr << " lockMs=" << (g_sfnTLock - p2) / 1000000; { static uint64_t b0 = 0, s0 = 0; std::cerr << " barreras=" << (g_sfnBarrierN - b0) << " prims=" << (g_sfnBandSubmitN - s0); b0 = g_sfnBarrierN; s0 = g_sfnBandSubmitN; static uint64_t f0 = 0, t0b = 0; std::cerr << " porBuffer=" << (g_sfnBarFrame - f0) << " porTextura=" << (g_sfnBarTex - t0b); f0 = g_sfnBarFrame; t0b = g_sfnBarTex; }
    for (int i = 0; i < 8; ++i)
    {
        if (g_sfnPrimN[i] != pn[i])
            std::cerr << " t" << i << "(n=" << (g_sfnPrimN[i] - pn[i]) << ",ms=" << (g_sfnPrimT[i] - pt[i]) / 1000000 << ",px=" << (g_sfnPrimPix[i] - pp[i]) << ")";
        pt[i] = g_sfnPrimT[i]; pn[i] = g_sfnPrimN[i]; pp[i] = g_sfnPrimPix[i];
    }
    std::cerr << std::endl;
    p0 = g_sfnPix; p1 = g_sfnTexS; p2 = g_sfnTLock;
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    const auto sfnL0 = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto sfnL1 = std::chrono::steady_clock::now();
    g_sfnTLock += std::chrono::duration_cast<std::chrono::nanoseconds>(sfnL1 - sfnL0).count();
    sfnGsReport();
    if (!m_vram || batch.vertexCount == 0u)
        return;
    {
        // SFN diagnostico (sfn_listado_prims.txt): lista todas las primitivas de 3 fotogramas seguidos (a partir de
        // los 100 s, de copia final a copia final), para ver que es interfaz y que es escena.
        static const bool s_on = [] { FILE *f = std::fopen("sfn_listado_prims.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        static int s_fot = -1;
        static uint32_t s_n = 0;
        static const auto s_t0 = std::chrono::steady_clock::now();
        // 7-11: el fichero lleva el segundo de inicio, o "L lectura fotogramas" para empezar en una lectura del mando
        // concreta (determinista con autopad_exacto.txt). En modo L tambien guarda en BMP el origen de cada copia final
        // (listado_fN_origen.bmp) y la imagen visible justo antes (listado_fN_visible.bmp).
        // "L lectura fotogramas cada" con cada > 1: sin listado, solo la imagen visible cada 'cada' fotogramas
        // (listado_lNNNNN.bmp, con la lectura del mando en el nombre).
        static int s_ini = 100, s_lectIni = -1, s_nFot = 3, s_cada = 1;
        static const bool s_cfg = [] {
            if (FILE *f = std::fopen("sfn_listado_prims.txt", "r"))
            {
                char m = 0;
                if (std::fscanf(f, " %c", &m) == 1 && m == 'L')
                {
                    if (std::fscanf(f, "%d %d %d", &s_lectIni, &s_nFot, &s_cada) < 1) s_lectIni = 0;
                    if (s_nFot <= 0 || s_nFot > 20000) s_nFot = 3;
                    if (s_cada < 1) s_cada = 1;
                }
                else
                {
                    std::rewind(f);
                    if (std::fscanf(f, "%d", &s_ini) != 1) s_ini = 100;
                }
                std::fclose(f);
            }
            return true;
        }();
        (void)s_cfg;
        extern std::atomic<uint32_t> g_sfnLecturaMando;
        const auto &c = batch.state.context;
        const bool copiaFinal = c.frame.fbp == 0x68u && batch.state.prim.type == 6u;
        if (copiaFinal)
        {
            // SFN diagnostico (7-11): modo de la copia final (mezcla y si borra la Z). El juego la usa para borrar la Z
            // de cada fotograma; con ZMSK=1 la escena siguiente no se redibuja (estela) y con ALPHA 0x48 se suma.
            static uint64_t s_modo = ~0ull;
            static uint32_t s_desde = 0, s_cambios = 0;
            const uint64_t modo = (c.alpha & 0xFFu) | (static_cast<uint64_t>(c.zbuf.zmask) << 8);
            const uint32_t lect = g_sfnLecturaMando.load(std::memory_order_relaxed);
            if (modo != s_modo && s_cambios++ < 400u)
            {
                std::fprintf(stderr, "[sfn:copia] lectura=%u alpha=%02llx zmsk=%u (anterior duro %u lecturas)\n", lect,
                             (unsigned long long)(c.alpha & 0xFFu), static_cast<uint32_t>(c.zbuf.zmask), lect - s_desde);
                s_modo = modo;
                s_desde = lect;
            }
        }
        const bool empezar = s_lectIni >= 0 ? g_sfnLecturaMando.load(std::memory_order_relaxed) >= static_cast<uint32_t>(s_lectIni)
                                            : std::chrono::steady_clock::now() - s_t0 > std::chrono::seconds(s_ini);
        if (s_on && s_fot < s_nFot && empezar)
        {
            if (copiaFinal)
            {
                ++s_fot;
                if (s_lectIni >= 0 && s_fot < s_nFot && s_cada == 1)
                {
                    // 8-11: RAM del EE en cada copia final (listado_fN_ram.bin) para comparar fotogramas con y sin HUD.
                    extern const uint8_t *g_sfnRdramBase;
                    extern void sfnVigiaVolcar(uint32_t n);
                    sfnVigiaVolcar(900u + static_cast<uint32_t>(s_fot)); // si sfn_vigia.txt esta armada: quien escribio la zona
                    std::fprintf(stderr, "[sfn:listado] f%d lectura=%u\n", s_fot, g_sfnLecturaMando.load(std::memory_order_relaxed));
                    char nr[64];
                    std::snprintf(nr, sizeof nr, "listado_f%d_ram.bin", s_fot);
                    if (g_sfnRdramBase)
                        if (FILE *r = std::fopen(nr, "wb")) { std::fwrite(g_sfnRdramBase, 1, 32u * 1024u * 1024u, r); std::fclose(r); }
                }
                if (s_lectIni >= 0 && s_fot < s_nFot)
                {
                    auto bmp = [&](const char *nombre, uint32_t psm, uint32_t tbp, uint32_t tbw, uint32_t w, uint32_t h) {
                        FILE *b = std::fopen(nombre, "wb");
                        if (!b) return;
                        uint8_t cab[54] = {'B', 'M'};
                        auto p32 = [&](int o, uint32_t v) { std::memcpy(cab + o, &v, 4); };
                        p32(2, 54u + w * h * 4u); p32(10, 54); p32(14, 40); p32(18, w); p32(22, h);
                        cab[26] = 1; cab[28] = 32; p32(34, w * h * 4u);
                        std::fwrite(cab, 1, 54, b);
                        std::vector<uint8_t> fila(w * 4u);
                        for (uint32_t y = h; y-- > 0;)
                        {
                            for (uint32_t x = 0; x < w; ++x)
                            {
                                const uint32_t v = ReadTextureVramUnlocked(psm, tbp, tbw, x, y);
                                fila[x * 4 + 0] = static_cast<uint8_t>(v >> 16); fila[x * 4 + 1] = static_cast<uint8_t>(v >> 8);
                                fila[x * 4 + 2] = static_cast<uint8_t>(v); fila[x * 4 + 3] = static_cast<uint8_t>(v >> 24);
                            }
                            std::fwrite(fila.data(), 1, fila.size(), b);
                        }
                        std::fclose(b);
                    };
                    char nombre[64];
                    if (s_cada > 1)
                    {
                        if (s_fot % s_cada == 0)
                        {
                            std::snprintf(nombre, sizeof nombre, "listado_l%05u.bmp", g_sfnLecturaMando.load(std::memory_order_relaxed));
                            bmp(nombre, c.frame.psm, c.frame.fbp * 32u, c.frame.fbw ? c.frame.fbw : 8u, 512u, 448u);
                        }
                    }
                    else
                    {
                        std::snprintf(nombre, sizeof nombre, "listado_f%d_origen.bmp", s_fot);
                        bmp(nombre, c.tex0.psm, c.tex0.tbp0, c.tex0.tbw ? c.tex0.tbw : 8u, 512u, 448u);
                        std::snprintf(nombre, sizeof nombre, "listado_f%d_visible.bmp", s_fot);
                        bmp(nombre, c.frame.psm, c.frame.fbp * 32u, c.frame.fbw ? c.frame.fbw : 8u, 512u, 448u);
                    }
                }
            }
            static const bool s_pix = [] {
                FILE *f = std::fopen("sfn_pixel.txt", "r");
                if (!f) return false;
                const bool ok = std::fscanf(f, "%d %d", &g_sfnPixX, &g_sfnPixY) == 2;
                std::fclose(f);
                return ok;
            }();
            g_sfnPixPrim = s_n;
            g_sfnPixOn.store(s_pix && s_cada == 1 && s_fot >= 0 && s_fot < s_nFot, std::memory_order_relaxed);
            if (s_fot >= 0 && s_fot < s_nFot && s_cada == 1)
                if (FILE *f = std::fopen("listado_prims.txt", "a"))
                {
                    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                    for (uint32_t i = 0; i < batch.vertexCount && i < 3u; ++i)
                    {
                        x0 = std::min(x0, batch.vertices[i].x - (c.xyoffset.ofx >> 4));
                        x1 = std::max(x1, batch.vertices[i].x - (c.xyoffset.ofx >> 4));
                        y0 = std::min(y0, batch.vertices[i].y - (c.xyoffset.ofy >> 4));
                        y1 = std::max(y1, batch.vertices[i].y - (c.xyoffset.ofy >> 4));
                    }
                    std::fprintf(f, "f%d #%u%s tipo=%u ctxt=%u fst=%u tme=%u abe=%u fbp=%x fpsm=%x zbp=%x ztst=%u zmsk=%u tbp=%x tpsm=%x tw=%u th=%u q=%.3f z=%.0f (%.0f,%.0f)-(%.0f,%.0f) alpha=%llx test=%llx tfx=%u tcc=%u fba=%llx fbmsk=%x rgba=%02x%02x%02x%02x n=%u\n",
                                 s_fot, s_n++, copiaFinal ? " COPIA" : "", static_cast<uint32_t>(batch.state.prim.type), static_cast<uint32_t>(batch.state.prim.ctxt),
                                 static_cast<uint32_t>(batch.state.prim.fst), static_cast<uint32_t>(batch.state.prim.tme),
                                 static_cast<uint32_t>(batch.state.prim.abe), c.frame.fbp, static_cast<uint32_t>(c.frame.psm), c.zbuf.zbp,
                                 static_cast<uint32_t>((c.test >> 17) & 3u), static_cast<uint32_t>(c.zbuf.zmask), c.tex0.tbp0,
                                 static_cast<uint32_t>(c.tex0.psm), 1u << c.tex0.tw, 1u << c.tex0.th, batch.vertices[0].q, batch.vertices[0].z, x0, y0, x1, y1,
                                 (unsigned long long)c.alpha, (unsigned long long)c.test, (unsigned)c.tex0.tfx, (unsigned)c.tex0.tcc, (unsigned long long)c.fba, c.frame.fbmsk,
                                 batch.vertices[0].r, batch.vertices[0].g, batch.vertices[0].b, batch.vertices[0].a, batch.vertexCount);
                    if (batch.state.prim.tme)
                    {
                        // 11-11 (inventario GS): coordenadas de textura y color de cada vertice, CLAMP y TEX1.
                        std::fprintf(f, "   vtx clamp=%llx tex1=%llx tbw=%u cbp=%x", (unsigned long long)c.clamp, (unsigned long long)c.tex1,
                                     static_cast<uint32_t>(c.tex0.tbw), c.tex0.cbp);
                        for (uint32_t i = 0; i < batch.vertexCount && i < 3u; ++i)
                        {
                            const GSVertex &v = batch.vertices[i];
                            std::fprintf(f, " v%u(xy=%.1f,%.1f stq=%g,%g,%g uv=%.1f,%.1f rgba=%02x%02x%02x%02x)", i, v.x, v.y, v.s, v.t, v.q,
                                         v.u / 16.0f, v.v / 16.0f, v.r, v.g, v.b, v.a);
                        }
                        std::fprintf(f, "\n");
                    }
                    {
                        // 8-11 (traduccion): cada textura distinta del fotograma, en BMP (indices de paleta en gris), para
                        // localizar la fuente. listado_tex_TBP_PSM.bmp
                        static std::vector<uint64_t> s_texVistas;
                        const uint64_t clave = (static_cast<uint64_t>(c.tex0.tbp0) << 8) | c.tex0.psm;
                        if (batch.state.prim.tme && s_texVistas.size() < 64u &&
                            std::find(s_texVistas.begin(), s_texVistas.end(), clave) == s_texVistas.end())
                        {
                            s_texVistas.push_back(clave);
                            const uint32_t w = std::min(1024u, 1u << c.tex0.tw), h = std::min(1024u, 1u << c.tex0.th);
                            char nt[64];
                            std::snprintf(nt, sizeof nt, "listado_tex_%04x_%02x.bmp", c.tex0.tbp0, static_cast<uint32_t>(c.tex0.psm));
                            if (FILE *b = std::fopen(nt, "wb"))
                            {
                                uint8_t cab[54] = {'B', 'M'};
                                auto p32 = [&](int o, uint32_t v) { std::memcpy(cab + o, &v, 4); };
                                p32(2, 54u + w * h * 4u); p32(10, 54); p32(14, 40); p32(18, w); p32(22, h);
                                cab[26] = 1; cab[28] = 32; p32(34, w * h * 4u);
                                std::fwrite(cab, 1, 54, b);
                                std::vector<uint8_t> fila(w * 4u);
                                const uint32_t psm = c.tex0.psm;
                                const bool idx4 = psm == 0x14u || psm == 0x24u || psm == 0x2Cu;
                                const bool idx8 = psm == 0x13u || psm == 0x1Bu;
                                for (uint32_t y = h; y-- > 0;)
                                {
                                    for (uint32_t x = 0; x < w; ++x)
                                    {
                                        uint32_t v = ReadTextureVramUnlocked(psm, c.tex0.tbp0, c.tex0.tbw ? c.tex0.tbw : 1u, x, y);
                                        if (idx4) { const uint32_t g = (v & 15u) * 17u; v = g | (g << 8) | (g << 16); }
                                        else if (idx8) { const uint32_t g = v & 255u; v = g | (g << 8) | (g << 16); }
                                        fila[x * 4 + 0] = static_cast<uint8_t>(v >> 16); fila[x * 4 + 1] = static_cast<uint8_t>(v >> 8);
                                        fila[x * 4 + 2] = static_cast<uint8_t>(v); fila[x * 4 + 3] = 255;
                                    }
                                    std::fwrite(fila.data(), 1, fila.size(), b);
                                }
                                std::fclose(b);
                            }
                        }
                    }
                    if (c.tex0.psm == 0x1Bu && batch.state.prim.tme)
                    {
                        // 7-11: pasada que lee el alfa de la pantalla (PSMT8H): paleta y alfas de la pantalla en ese momento.
                        std::fprintf(f, "   paleta cbp=%x cpsm=%x csm=%u csa=%u cld=%u entradas:", c.tex0.cbp, c.tex0.cpsm, c.tex0.csm, c.tex0.csa, c.tex0.cld);
                        for (uint32_t e : {0u, 1u, 0x10u, 0x20u, 0x40u, 0x60u, 0x7Fu, 0x80u, 0xC0u, 0xFFu})
                            std::fprintf(f, " [%02x]=%08x", e, static_cast<uint32_t>(m_clut[e]) | (static_cast<uint32_t>(m_clut[e + 256u]) << 16u));
                        uint32_t hist[5] = {0, 0, 0, 0, 0};
                        for (uint32_t y = 0; y < 416u; y += 2u)
                            for (uint32_t x = 0; x < 512u; x += 2u)
                            {
                                const uint32_t a = ReadTextureVramUnlocked(0x00u, c.tex0.tbp0, 8u, x, y) >> 24u;
                                hist[a == 0u ? 0 : a < 0x40u ? 1 : a < 0x80u ? 2 : a == 0x80u ? 3 : 4]++;
                            }
                        std::fprintf(f, "\n   alfa de la pantalla: 0=%u 1-3f=%u 40-7f=%u 80=%u >80=%u\n", hist[0], hist[1], hist[2], hist[3], hist[4]);
                    }
                    std::fclose(f);
                }
        }
    }
    if (sfnBandsEnabled())
    {
        if (!g_sfnBandEngine)
        {
            const unsigned hw = std::thread::hardware_concurrency();
            const int bands = static_cast<int>(std::clamp<unsigned>(hw > 4u ? hw - 4u : 2u, 2u, 8u));
            g_sfnBandEngine = new SfnBandEngine(bands, [this](const GSPrimitiveBatch &b) { DrawPrimitive(b); });
            std::cerr << "[sfn:gs] dibujo por franjas: " << bands << " hilos" << std::endl;
        }
        // Barrera si cambia el buffer de destino o si la textura puede leer del buffer que se esta dibujando.
        static uint64_t s_lastFrame = ~0ull, s_lastZ = ~0ull;
        const auto &ctx = batch.state.context;
        const uint64_t frameKey = (static_cast<uint64_t>(ctx.frame.fbp) << 32) | (static_cast<uint64_t>(ctx.frame.fbw) << 8) | ctx.frame.psm;
        const uint64_t zKey = (static_cast<uint64_t>(ctx.zbuf.zbp) << 8) | ctx.zbuf.psm;
        bool needBarrier = frameKey != s_lastFrame || zKey != s_lastZ;
        if (needBarrier) ++g_sfnBarFrame;
        const uint32_t height = static_cast<uint32_t>(std::max<int64_t>(static_cast<int64_t>(ctx.scissor.y1), 0)) + 1u;
        uint32_t fLo, fHi, zLo, zHi;
        sfnBufferRange(ctx.frame.fbp * 8192u, ctx.frame.psm, ctx.frame.fbw, height, fLo, fHi);
        sfnBufferRange(ctx.zbuf.zbp * 8192u, ctx.zbuf.psm, ctx.frame.fbw, height, zLo, zHi);
        // LoadClut consulta estos rangos para decidir si debe esperar (ver mas abajo).
        g_sfnLastFrameLo = fLo;
        g_sfnLastFrameHi = fHi;
        g_sfnLastZLo = zLo;
        g_sfnLastZHi = zHi;
        if (!needBarrier && batch.state.prim.tme)
        {
            uint32_t tLo, tHi;
            // tbp0 va en bloques de 256 bytes y puede no estar alineado a pagina: se suma una pagina de margen.
            sfnBufferRange(ctx.tex0.tbp0 * 256u, ctx.tex0.psm, ctx.tex0.tbw,
                           static_cast<uint32_t>(std::max<int64_t>(static_cast<int64_t>(batch.state.textureHeight), 1)), tLo, tHi);
            tHi += 8192u;
            needBarrier = (tLo < fHi && fLo < tHi) || (tLo < zHi && zLo < tHi);
            if (needBarrier) ++g_sfnBarTex;
        }
        if (needBarrier)
        {
            ++g_sfnBarrierN;
            g_sfnBandEngine->barrier();
        }
        ++g_sfnBandSubmitN;
        s_lastFrame = frameKey;
        s_lastZ = zKey;
        g_sfnBandEngine->submit(batch, m_clut.data());
        return;
    }
    struct SfnPT { uint32_t t; uint64_t px0; std::chrono::steady_clock::time_point a; ~SfnPT() { g_sfnPrimT[t] += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count(); ++g_sfnPrimN[t]; g_sfnPrimPix[t] += g_sfnPix - px0; } } sfnPT{static_cast<uint32_t>(batch.state.prim.type & 7u) | (batch.state.prim.tme ? 0u : 0u), g_sfnPix, sfnL1};
    // SFN: la cache de una sola pagina de texturas solo se invalidaba con TEXFLUSH; las subidas a VRAM
    // y los dibujos entre primitivas dejaban datos obsoletos (texto de la fuente corrupto).
    m_texturePageCache.Invalidate();
    {
        // SFN prueba (sfn_gs_nodibujar.txt): no dibuja nada, solo cuenta fotogramas. Sirve para medir el EE y el VU1
        // sin que el dibujo limite.
        static const bool s_noDibujar = [] { FILE *f = std::fopen("sfn_gs_nodibujar.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_noDibujar)
        {
            sfnContarFotograma(batch);
            return;
        }
    }
    if (sfnAsyncOn())
    {
        // SFN: las primitivas grandes (triangulos y sprites de al menos kSfnParallelMinPixels) las dibujan los hilos
        // auxiliares en segundo plano, con una copia de la primitiva y de la paleta, mientras este hilo sigue con las
        // siguientes. Antes de cada primitiva se comprueba si se cruza con la que esta en vuelo (mismos pixeles, o
        // textura que lee lo que la otra dibuja o al reves); si se cruza, se espera a que termine. Todo lo demas que
        // toca la VRAM (subidas, transferencias, paleta, presentacion...) espera siempre (sfnBandsBarrier).
        // Asi el resultado es el mismo que dibujandolas en orden. Solo con sfn_gs_async.txt: medido, no gana nada (en el
        // 93% de los casos la siguiente primitiva tambien es grande, y casi siempre se cruzan).
        SfnRowPool &pool = sfnRowPool();
        SfnHuella h;
        sfnHuella(batch, h);
        static uint64_t s_lanz = 0, s_porOtra = 0, s_porCruce = 0, s_solapadas = 0;
        if (pool.enVuelo())
        {
            if (h.asincrona)
            {
                static uint64_t s_grandesSinCruce = 0, s_n = 0;
                if (!sfnCruza(h, g_sfnEnVuelo))
                    ++s_grandesSinCruce;
                if ((++s_n % 50000u) == 0u)
                    std::fprintf(stderr, "[sfn:async] grandes seguidas: %llu de %llu no se cruzan\n",
                                 static_cast<unsigned long long>(s_grandesSinCruce), static_cast<unsigned long long>(s_n));
                ++s_porOtra, pool.terminar();
            }
            else if (sfnCruza(h, g_sfnEnVuelo))
                ++s_porCruce, pool.terminar();
            else
                ++s_solapadas;
        }
        {
            static auto s_t = std::chrono::steady_clock::now();
            if (std::chrono::steady_clock::now() - s_t > std::chrono::seconds(5))
            {
                s_t = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[sfn:async] lanzadas=%llu esperas: por otra grande=%llu por cruce=%llu; dibujadas a la vez=%llu\n",
                             static_cast<unsigned long long>(s_lanz), static_cast<unsigned long long>(s_porOtra),
                             static_cast<unsigned long long>(s_porCruce), static_cast<unsigned long long>(s_solapadas));
                s_lanz = s_porOtra = s_porCruce = s_solapadas = 0;
            }
        }
        if (h.asincrona)
            ++s_lanz;
        if (h.asincrona)
        {
            sfnContarFotograma(batch);
            g_sfnAsyncBatch = batch;
            std::memcpy(g_sfnAsyncClut.data(), m_clut.data(), sizeof(uint16_t) * 512u);
            g_sfnEnVuelo = h;
            // LoadClut mira estos rangos para decidir si debe esperar (lee la paleta de la VRAM).
            g_sfnLastFrameLo = h.fLo;
            g_sfnLastFrameHi = h.fHi;
            g_sfnLastZLo = h.zLo;
            g_sfnLastZHi = h.zHi;
            pool.lanzar(h.y0, h.y1, [this](int ya, int yb)
                        {
                            t_sfnFiltroFilas = true;
                            t_sfnFilaLo = ya;
                            t_sfnFilaHi = yb;
                            const uint16_t *prev = t_sfnClut;
                            t_sfnClut = g_sfnAsyncClut.data();
                            DrawPrimitive(g_sfnAsyncBatch);
                            t_sfnClut = prev;
                            t_sfnFiltroFilas = false;
                        });
            return;
        }
    }
    DrawPrimitive(batch);
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    // SFN: cada primitiva encolada lleva su propia copia de la paleta, asi que cargar otra no obliga a esperar
    // a los hilos de franjas; solo si la paleta se lee de la zona que se esta dibujando (frame o z).
    {
        const uint32_t cLo = tex0.cbp * 256u, cHi = cLo + 2048u + 256u;
        if ((cLo < g_sfnLastFrameHi && g_sfnLastFrameLo < cHi) || (cLo < g_sfnLastZHi && g_sfnLastZLo < cHi))
            sfnBandsBarrier();
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY); 
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            m_clut[destination] = static_cast<uint16_t>(raw);
        }
        else
        {
            m_clut[destination] = static_cast<uint16_t>(raw & 0xFFFFu);
            m_clut[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
    }
}

void GSCpuBackend::Flush()
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    // CPU backend is immediate. GPU backends may submit command buffers here.
}

void GSCpuBackend::TextureFlush()
{
    // Sin barrera: la cache de texturas ya no se usa (ReadTexture lee la VRAM directamente).
    std::lock_guard<std::mutex> lock(m_mutex);
    m_texturePageCache.Invalidate();
}

void GSCpuBackend::Sync(GSSyncReason)
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    // CPU backend is immediate. GPU backends may wait on fences/readbacks here.
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    sfnRowPool().esperarCualquiera(); // SFN: con el cerrojo cogido el hilo del GS no puede lanzar otra primitiva
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

__forceinline uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return GSMem::ReadTextureFast(m_vram, psm, base, bw, x, y); // SFN: en linea (antes llamada a otro fichero)
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    sfnRowPool().esperarCualquiera(); // SFN: con el cerrojo cogido el hilo del GS no puede lanzar otra primitiva
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    sfnRowPool().esperarCualquiera(); // SFN: con el cerrojo cogido el hilo del GS no puede lanzar otra primitiva
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

std::atomic<uint32_t> g_sfnGsSeq{0}; // SFN diagnostico: orden de eventos del GS
static bool sfnTexLogOn()
{
    // SFN diagnostico: con sfn_texlog.txt registra cada configuracion de textura distinta.
    static const bool on = [] { FILE *f = std::fopen("sfn_texlog.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    return on;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    static std::atomic<int> s_sfnDumped{0};
    if (false)
    {
        std::ostringstream o;
        o << "[sfn:gsp] type=" << static_cast<uint32_t>(state.prim.type) << " tme=" << static_cast<uint32_t>(state.prim.tme)
          << " abe=" << static_cast<uint32_t>(state.prim.abe) << " fst=" << static_cast<uint32_t>(state.prim.fst)
          << " fbp=" << ctx.frame.fbp << " tbp0=0x" << std::hex << ctx.tex0.tbp0 << " psm=0x" << static_cast<uint32_t>(ctx.tex0.psm)
          << " cbp=0x" << ctx.tex0.cbp << std::dec << " tw=" << static_cast<uint32_t>(ctx.tex0.tw) << " th=" << static_cast<uint32_t>(ctx.tex0.th)
          << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx) << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc) << " test=0x" << std::hex << ctx.test << " zbp=0x" << ctx.zbuf.zbp << " fbmsk=0x" << ctx.frame.fbmsk << " fpsm=0x" << static_cast<uint32_t>(ctx.frame.psm) << " fbw=" << std::dec << ctx.frame.fbw << " n=" << batch.vertexCount << " v:";
        for (uint32_t i = 0; i < batch.vertexCount && i < 6u; ++i) o << " (" << batch.vertices[i].x << "," << batch.vertices[i].y << ")";
        std::cerr << o.str() << std::endl;
    }
    {
        // SFN diagnostico (sfn_gigante.txt): detecta los fotogramas en que Max se dibuja gigante. Se mide el
        // rectangulo que ocupan en pantalla su espada y su escudo (texturas 0x36E0 y 0x36F0, solo suyas) en cada
        // tanda de dibujo; si es mucho mayor que lo habitual, se avisa y se vuelcan la RAM y la memoria del VU1.
        static const bool s_on = [] { FILE *f = std::fopen("sfn_gigante.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_on)
        {
            static bool s_inBatch = false;
            static float s_minX, s_minY, s_maxX, s_maxY, s_avg = 0.0f;
            static uint32_t s_batches = 0, s_events = 0;
            const bool isMax = state.prim.tme && (ctx.tex0.tbp0 == 0x36e0u || ctx.tex0.tbp0 == 0x36f0u);
            if (isMax)
            {
                if (!s_inBatch)
                {
                    s_inBatch = true;
                    s_minX = s_minY = 1e9f;
                    s_maxX = s_maxY = -1e9f;
                }
                for (uint32_t i = 0; i < batch.vertexCount && i < 3u; ++i)
                {
                    s_minX = std::min(s_minX, batch.vertices[i].x);
                    s_maxX = std::max(s_maxX, batch.vertices[i].x);
                    s_minY = std::min(s_minY, batch.vertices[i].y);
                    s_maxY = std::max(s_maxY, batch.vertices[i].y);
                }
            }
            else if (s_inBatch)
            {
                s_inBatch = false;
                const float size = std::max(s_maxX - s_minX, s_maxY - s_minY);
                ++s_batches;
                {
                    static float s_maxRatio = 0.0f;
                    if (s_avg > 1.0f)
                        s_maxRatio = std::max(s_maxRatio, size / s_avg);
                    if ((s_batches % 500u) == 0u)
                    {
                        std::fprintf(stderr, "[sfn:gigante] tandas=%u tamano habitual=%.1f px, mayor proporcion vista=%.2f\n", s_batches, s_avg, s_maxRatio);
                        s_maxRatio = 0.0f;
                    }
                }
                extern void sfnGiantDump(const char *tag);
                if (s_batches > 50u && s_avg > 1.0f && size > 2.5f * s_avg)
                {
                    ++s_events;
                    std::fprintf(stderr, "[sfn:gigante] tanda %u: tamano %.1f px (habitual %.1f) evento #%u\n", s_batches, size, s_avg, s_events);
                    if (s_events <= 3u)
                    {
                        char tag[32];
                        std::snprintf(tag, sizeof tag, "gigante%u", s_events);
                        sfnGiantDump(tag);
                    }
                }
                else
                {
                    s_avg = (s_avg == 0.0f) ? size : (s_avg * 0.95f + size * 0.05f);
                    if (s_batches == 200u)
                        sfnGiantDump("normal");
                }
            }
        }
    }
    if (t_sfnBand <= 0 && !t_sfnFiltroFilas) // con franjas, solo la franja 0; en segundo plano se cuenta al lanzarla
        sfnContarFotograma(batch);
    {
        // SFN diagnostico (tecla F10): durante los siguientes dibujos (unos 2 fotogramas) vuelca cada textura distinta
        // en f10_<n>_<tbp0>_psm<psm>.bmp (color | alfa) y anota sus registros y la zona de pantalla que cubre en f10.txt.
        extern std::atomic<uint32_t> g_sfnTexSnap;
        static uint32_t s_snapLeft = 0, s_snapN = 0, s_snapRound = 0;
        static std::map<uint64_t, std::array<float, 5>> s_snapTex; // clave -> x0,y0,x1,y1,dibujos
        static std::map<uint64_t, std::string> s_snapInfo;
        if (const uint32_t req = g_sfnTexSnap.load(std::memory_order_relaxed); req != s_snapRound)
        {
            s_snapRound = req;
            s_snapLeft = 60000u;
            s_snapTex.clear();
            s_snapInfo.clear();
        }
        if (s_snapLeft > 0u && batch.vertexCount >= 1u)
        {
            --s_snapLeft;
            const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
            const uint32_t nv = std::min<uint32_t>(batch.vertexCount, 3u);
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (uint32_t i = 0; i < nv; ++i)
            {
                const float sx = batch.vertices[i].x - ofx, sy = batch.vertices[i].y - ofy;
                x0 = std::min(x0, sx); x1 = std::max(x1, sx); y0 = std::min(y0, sy); y1 = std::max(y1, sy);
            }
            if (state.prim.tme && (ctx.frame.fbp == 0u || ctx.frame.fbp == 0x46u || ctx.frame.fbp == 0x8cu))
            {
                // Clave: textura y configuracion de escritura (asi se separan los dibujos de una misma textura con
                // otro FBMSK/TEST/ALPHA/contexto).
                const uint64_t cfg = (static_cast<uint64_t>(ctx.frame.fbmsk) * 0x9E3779B97F4A7C15ull) ^ (ctx.test * 0xC2B2AE3D27D4EB4Full) ^
                                     (ctx.alpha * 0x165667B19E3779F9ull) ^ (static_cast<uint64_t>(state.prim.ctxt) << 7) ^
                                     (static_cast<uint64_t>(ctx.frame.fbp) << 17);
                const uint64_t tk = ((static_cast<uint64_t>(ctx.tex0.tbp0) << 40) | (static_cast<uint64_t>(ctx.tex0.psm) << 32) |
                                     (static_cast<uint64_t>(ctx.tex0.cbp) << 8) | ctx.tex0.csa) ^ (cfg & 0xFFull) ^ ((cfg >> 8) << 52);
                auto it = s_snapTex.find(tk);
                if (it == s_snapTex.end() && s_snapTex.size() < 150u)
                {
                    it = s_snapTex.emplace(tk, std::array<float, 5>{x0, y0, x1, y1, 0.0f}).first;
                    char info[400];
                    std::snprintf(info, sizeof info,
                                  "tbp0=%04x tbw=%u psm=%02x tw=%u th=%u tcc=%u tfx=%u cbp=%04x cpsm=%02x csm=%u csa=%u | prim=%u iip=%u fge=%u abe=%u fst=%u | fbp=%x fpsm=%02x fbmsk=%08x | alpha=%010llx test=%05llx clamp=%llx tex1=%llx zmsk=%u | rgba0=%d,%d,%d,%d",
                                  ctx.tex0.tbp0, static_cast<uint32_t>(ctx.tex0.tbw), static_cast<uint32_t>(ctx.tex0.psm), static_cast<uint32_t>(ctx.tex0.tw), static_cast<uint32_t>(ctx.tex0.th),
                                  static_cast<uint32_t>(ctx.tex0.tcc), static_cast<uint32_t>(ctx.tex0.tfx), ctx.tex0.cbp, static_cast<uint32_t>(ctx.tex0.cpsm),
                                  static_cast<uint32_t>(ctx.tex0.csm), static_cast<uint32_t>(ctx.tex0.csa),
                                  static_cast<uint32_t>(state.prim.type), static_cast<uint32_t>(state.prim.iip), static_cast<uint32_t>(state.prim.fge),
                                  static_cast<uint32_t>(state.prim.abe), static_cast<uint32_t>(state.prim.fst),
                                  ctx.frame.fbp, static_cast<uint32_t>(ctx.frame.psm), ctx.frame.fbmsk,
                                  static_cast<unsigned long long>(ctx.alpha), static_cast<unsigned long long>(ctx.test),
                                  static_cast<unsigned long long>(ctx.clamp), static_cast<unsigned long long>(ctx.tex1),
                                  static_cast<uint32_t>(ctx.zbuf.zmask),
                                  batch.vertices[0].r, batch.vertices[0].g, batch.vertices[0].b, batch.vertices[0].a);
                    {
                        // Profundidad: z del primer vertice y lo que hay en el bufer Z en el centro de la primitiva.
                        const int cx = std::clamp(static_cast<int>((x0 + x1) * 0.5f), 0, 639);
                        const int cy = std::clamp(static_cast<int>((y0 + y1) * 0.5f), 0, 511);
                        const uint32_t zb = ReadVramUnlocked(ctx.zbuf.psm, GSInternal::framePageBaseToBlock(ctx.zbuf.zbp),
                                                             std::max<uint32_t>(ctx.frame.fbw, 1u), static_cast<uint32_t>(cx), static_cast<uint32_t>(cy));
                        char zinfo[160];
                        std::snprintf(zinfo, sizeof zinfo, " | z0=%u zbp=%x zpsm=%02x zbuf(%d,%d)=%u", static_cast<uint32_t>(batch.vertices[0].z),
                                      ctx.zbuf.zbp, static_cast<uint32_t>(ctx.zbuf.psm), cx, cy, zb);
                        std::strncat(info, zinfo, sizeof info - std::strlen(info) - 1);
                    }
                    s_snapInfo[tk] = info;
                    const uint32_t w = std::min(1u << ctx.tex0.tw, 1024u), h = std::min(1u << ctx.tex0.th, 1024u);
                    const uint32_t psm = ctx.tex0.psm;
                    const bool indexed = psm == 0x13u || psm == 0x14u || psm == 0x1bu || psm == 0x24u || psm == 0x2cu;
                    char name[64];
                    std::snprintf(name, sizeof name, "f10_%03u_%04x_psm%02x.bmp", s_snapN, ctx.tex0.tbp0, psm);
                    if (FILE *f = std::fopen(name, "wb"))
                    {
                        const uint32_t W = w * 2u, row = (W * 3u + 3u) & ~3u, size = 54u + row * h;
                        uint8_t hd[54] = {'B', 'M'};
                        auto put32 = [&](int o, uint32_t v) { hd[o] = v & 0xFF; hd[o + 1] = (v >> 8) & 0xFF; hd[o + 2] = (v >> 16) & 0xFF; hd[o + 3] = (v >> 24) & 0xFF; };
                        put32(2, size); put32(10, 54); put32(14, 40); put32(18, W); put32(22, h); hd[26] = 1; hd[28] = 24; put32(34, row * h);
                        std::fwrite(hd, 1, 54, f);
                        std::vector<uint8_t> line(row, 0u);
                        for (uint32_t y = h; y-- > 0u;)
                        {
                            for (uint32_t x = 0; x < w; ++x)
                            {
                                uint32_t c = ReadTextureVramUnlocked(psm, ctx.tex0.tbp0, ctx.tex0.tbw, x, y);
                                if (indexed)
                                    c = LookupCLUT(state, static_cast<uint8_t>(c), ctx.tex0.cpsm, ctx.tex0.csm, ctx.tex0.csa, psm);
                                else if (psm == 0x02u || psm == 0x0au)
                                    c = (c & 0x1Fu) << 3 | ((c >> 5) & 0x1Fu) << 11 | ((c >> 10) & 0x1Fu) << 19 | ((c & 0x8000u) ? 0x80000000u : 0u);
                                const uint8_t a = static_cast<uint8_t>(std::min<uint32_t>((c >> 24) * 2u, 255u));
                                line[x * 3] = (c >> 16) & 0xFFu; line[x * 3 + 1] = (c >> 8) & 0xFFu; line[x * 3 + 2] = c & 0xFFu;
                                line[(w + x) * 3] = line[(w + x) * 3 + 1] = line[(w + x) * 3 + 2] = a;
                            }
                            std::fwrite(line.data(), 1, row, f);
                        }
                        std::fclose(f);
                    }
                    s_snapInfo[tk] = std::string(name) + " " + s_snapInfo[tk];
                    ++s_snapN;
                }
                if (it != s_snapTex.end())
                {
                    auto &b = it->second;
                    b[0] = std::min(b[0], x0); b[1] = std::min(b[1], y0); b[2] = std::max(b[2], x1); b[3] = std::max(b[3], y1); b[4] += 1.0f;
                }
            }
            {
                // Orden de dibujo dentro del primer fotograma de la captura: lo que se pinta encima de la zona de las
                // ventanas de texto (abajo a la izquierda y el bocadillo) despues de ellas.
                static uint32_t s_orden = 0, s_ronda = 0;
                if (s_ronda != s_snapRound)
                {
                    s_ronda = s_snapRound;
                    s_orden = 0;
                }
                ++s_orden;
                if (s_orden <= 6000u && ((state.prim.tme && (ctx.tex0.tbp0 == 0x3bd0u || ctx.tex0.tbp0 == 0x3cd4u)) || (x1 - x0) >= 300.0f))
                {
                    if (FILE *f = std::fopen("f10_orden.txt", "a"))
                    {
                        std::fprintf(f, "#%u ronda=%u orden=%u tbp0=%04x psm=%02x prim=%u ctxt=%u fbp=%x fbmsk=%08x test=%05llx alpha=%010llx zmsk=%u pantalla=(%.0f,%.0f)-(%.0f,%.0f) z0=%u rgba0=%d,%d,%d,%d\n",
                                     s_snapN, s_snapRound, s_orden, ctx.tex0.tbp0, static_cast<uint32_t>(ctx.tex0.psm), static_cast<uint32_t>(state.prim.type),
                                     static_cast<uint32_t>(state.prim.ctxt), ctx.frame.fbp, ctx.frame.fbmsk, static_cast<unsigned long long>(ctx.test),
                                     static_cast<unsigned long long>(ctx.alpha), static_cast<uint32_t>(ctx.zbuf.zmask), x0, y0, x1, y1,
                                     static_cast<uint32_t>(batch.vertices[0].z), batch.vertices[0].r, batch.vertices[0].g, batch.vertices[0].b, batch.vertices[0].a);
                        std::fclose(f);
                    }
                }
            }
            if (s_snapLeft == 0u)
            {
                if (FILE *f = std::fopen("f10.txt", "a"))
                {
                    std::fprintf(f, "== captura F10 #%u\n", s_snapRound);
                    for (const auto &kv : s_snapTex)
                        std::fprintf(f, "%s | pantalla=(%.0f,%.0f)-(%.0f,%.0f) dibujos=%.0f\n", s_snapInfo[kv.first].c_str(),
                                     kv.second[0], kv.second[1], kv.second[2], kv.second[3], kv.second[4]);
                    std::fclose(f);
                }
                std::fprintf(stderr, "[sfn:f10] %zu texturas guardadas\n", s_snapTex.size());
            }
        }
    }
    {
        // SFN diagnostico (sfn_minimapa.txt): primitivas dibujadas en la esquina del minimapa. Registra cada
        // configuracion distinta y vuelca una vez cada textura usada alli (minimapa_<tbp0>_<psm>.bmp, con alfa en gris).
        static const bool s_on = [] { FILE *f = std::fopen("sfn_minimapa.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        if (s_on && batch.vertexCount >= 1u)
        {
            const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
            const uint32_t nv = std::min<uint32_t>(batch.vertexCount, 3u);
            bool inside = true;
            for (uint32_t i = 0; i < nv; ++i)
            {
                const float sx = batch.vertices[i].x - static_cast<float>(ofx), sy = batch.vertices[i].y - static_cast<float>(ofy);
                inside = inside && sx >= 360.0f && sy >= 270.0f;
            }
            {
                // Traza completa de un fotograma: todo lo que toca el centro del minimapa entre dos copias finales.
                static uint32_t s_copiesT = 0;
                static int s_state = 0; // 0 esperando, 1 trazando, 2 hecho
                if (ctx.frame.fbp == 0x68u && state.prim.type == 6u)
                {
                    ++s_copiesT;
                    if (s_state == 1)
                        s_state = 2;
                    else if (s_state == 0 && s_copiesT > 2400u)
                        s_state = 1;
                }
                else if (s_state == 1)
                {
                    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                    const uint32_t nvt = (state.prim.type == 6u) ? 2u : nv;
                    for (uint32_t i = 0; i < nvt; ++i)
                    {
                        const float sx = batch.vertices[i].x - ofx, sy = batch.vertices[i].y - ofy;
                        x0 = std::min(x0, sx); x1 = std::max(x1, sx); y0 = std::min(y0, sy); y1 = std::max(y1, sy);
                    }
                    static uint32_t s_lines = 0;
                    if (ctx.frame.fbp == 0u && x1 >= 420.0f && x0 <= 470.0f && y1 >= 320.0f && y0 <= 370.0f && s_lines++ < 600u)
                        std::fprintf(stderr, "[sfn:mmtraza] type=%u tme=%u abe=%u fbmsk=%08x test=%05llx alpha=%02llx fix=%02llx tbp0=%04x psm=%02x cbp=%04x tw=%u th=%u tcc=%u tfx=%u rgba=%d,%d,%d,%d bbox=(%.1f,%.1f)-(%.1f,%.1f) area=%.4f\n",
                                     static_cast<uint32_t>(state.prim.type), static_cast<uint32_t>(state.prim.tme), static_cast<uint32_t>(state.prim.abe), ctx.frame.fbmsk,
                                     static_cast<unsigned long long>(ctx.test), static_cast<unsigned long long>(ctx.alpha & 0xFFu), static_cast<unsigned long long>((ctx.alpha >> 32) & 0xFFu),
                                     ctx.tex0.tbp0, static_cast<uint32_t>(ctx.tex0.psm), ctx.tex0.cbp, static_cast<uint32_t>(ctx.tex0.tw), static_cast<uint32_t>(ctx.tex0.th),
                                     static_cast<uint32_t>(ctx.tex0.tcc), static_cast<uint32_t>(ctx.tex0.tfx),
                                     batch.vertices[0].r, batch.vertices[0].g, batch.vertices[0].b, batch.vertices[0].a, x0, y0, x1, y1,
                                     nvt == 3u ? 0.5f * std::fabs((batch.vertices[1].x - batch.vertices[0].x) * (batch.vertices[2].y - batch.vertices[0].y) - (batch.vertices[2].x - batch.vertices[0].x) * (batch.vertices[1].y - batch.vertices[0].y)) : 0.0f);
                }
            }
            const bool offscreen = ctx.frame.fbp != 0u && ctx.frame.fbp != 0x46u && ctx.frame.fbp != 0x8cu;
            if (inside || offscreen)
            {
                static std::set<std::string> s_seen;
                static std::mutex s_mtx;
                std::ostringstream key;
                key << (inside ? "esquina" : "fuera") << " type=" << static_cast<uint32_t>(state.prim.type) << " tme=" << static_cast<uint32_t>(state.prim.tme)
                    << " abe=" << static_cast<uint32_t>(state.prim.abe) << " fst=" << static_cast<uint32_t>(state.prim.fst)
                    << " fbp=0x" << std::hex << ctx.frame.fbp << " fbw=" << std::dec << ctx.frame.fbw << " fpsm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm)
                    << " fbmsk=0x" << ctx.frame.fbmsk << " tbp0=0x" << ctx.tex0.tbp0 << " tbw=" << std::dec << static_cast<uint32_t>(ctx.tex0.tbw)
                    << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << " cbp=0x" << ctx.tex0.cbp << " cpsm=0x" << static_cast<uint32_t>(ctx.tex0.cpsm)
                    << std::dec << " csa=" << static_cast<uint32_t>(ctx.tex0.csa) << " tw=" << static_cast<uint32_t>(ctx.tex0.tw) << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                    << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc) << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                    << " alpha=0x" << std::hex << ctx.alpha << " test=0x" << ctx.test << " zmsk=" << std::dec << static_cast<uint32_t>(ctx.zbuf.zmask)
                    << " clamp=0x" << std::hex << ctx.clamp << std::dec;
                std::lock_guard<std::mutex> lk(s_mtx);
                if (s_seen.size() < 400u && s_seen.insert(key.str()).second)
                {
                    std::ostringstream o;
                    o << "[sfn:minimapa] " << key.str() << " n=" << batch.vertexCount << " v:";
                    for (uint32_t i = 0; i < nv; ++i)
                        o << " (" << (batch.vertices[i].x - ofx) << "," << (batch.vertices[i].y - ofy) << " uv=" << (batch.vertices[i].u / 16.0f) << "," << (batch.vertices[i].v / 16.0f)
                          << " st=" << batch.vertices[i].s << "," << batch.vertices[i].t << " rgba=" << static_cast<int>(batch.vertices[i].r) << "," << static_cast<int>(batch.vertices[i].g)
                          << "," << static_cast<int>(batch.vertices[i].b) << "," << static_cast<int>(batch.vertices[i].a) << ")";
                    std::cerr << o.str() << std::endl;
                }
                {
                    // Volcado del bufer de pantalla (color y alfa) justo antes de la copia final a 0x68, ya con el
                    // minimapa pintado: minimapa_fb_<n>.bmp.
                    static uint32_t s_fbDumps = 0, s_copies = 0;
                    if (!inside && ctx.frame.fbp == 0x68u && state.prim.type == 6u && state.prim.tme && ++s_copies > 2000u &&
                        (s_copies % 300u) == 0u && s_fbDumps < 3u)
                    {
                        ++s_fbDumps;
                        const uint32_t w = 512u, h = 416u, W = w * 2u, row = (W * 3u + 3u) & ~3u, size = 54u + row * h;
                        char name[48];
                        std::snprintf(name, sizeof name, "minimapa_fb_%u.bmp", s_fbDumps);
                        if (FILE *f = std::fopen(name, "wb"))
                        {
                            uint8_t hd[54] = {'B', 'M'};
                            auto put32 = [&](int o, uint32_t v) { hd[o] = v & 0xFF; hd[o + 1] = (v >> 8) & 0xFF; hd[o + 2] = (v >> 16) & 0xFF; hd[o + 3] = (v >> 24) & 0xFF; };
                            put32(2, size); put32(10, 54); put32(14, 40); put32(18, W); put32(22, h); hd[26] = 1; hd[28] = 24; put32(34, row * h);
                            std::fwrite(hd, 1, 54, f);
                            std::vector<uint8_t> line(row, 0u);
                            for (uint32_t y = h; y-- > 0u;)
                            {
                                for (uint32_t x = 0; x < w; ++x)
                                {
                                    const uint32_t c = ReadTextureVramUnlocked(0u, ctx.tex0.tbp0, 8u, x, y);
                                    line[x * 3] = (c >> 16) & 0xFFu; line[x * 3 + 1] = (c >> 8) & 0xFFu; line[x * 3 + 2] = c & 0xFFu;
                                    const uint8_t a = static_cast<uint8_t>(c >> 24);
                                    // Alfa: gris = bits bajos, rojo si el bit 7 esta puesto (el que mira DATE).
                                    line[(w + x) * 3] = static_cast<uint8_t>((a & 0x7Fu) * 2u);
                                    line[(w + x) * 3 + 1] = static_cast<uint8_t>((a & 0x7Fu) * 2u);
                                    line[(w + x) * 3 + 2] = (a & 0x80u) ? 255u : static_cast<uint8_t>((a & 0x7Fu) * 2u);
                                }
                                std::fwrite(line.data(), 1, row, f);
                            }
                            std::fclose(f);
                            std::cerr << "[sfn:minimapa] volcado " << name << " tbp0=0x" << std::hex << ctx.tex0.tbp0 << std::dec << std::endl;
                        }
                    }
                }
                static std::set<uint64_t> s_dumped;
                const uint64_t tk =(static_cast<uint64_t>(ctx.tex0.tbp0) << 16) | (static_cast<uint64_t>(ctx.tex0.psm) << 8) | ctx.tex0.cbp % 251u;
                static uint32_t s_seenDraws = 0;
                // Se espera a que el minimapa lleve un rato pintandose antes de volcar.
                if (inside && state.prim.tme && ++s_seenDraws > 3000u && s_dumped.size() < 12u && s_dumped.insert(tk).second)
                {
                    const uint32_t w = std::min(1u << ctx.tex0.tw, 1024u), h = std::min(1u << ctx.tex0.th, 1024u);
                    const uint32_t psm = ctx.tex0.psm;
                    const bool indexed = psm == 0x13u || psm == 0x14u || psm == 0x1bu || psm == 0x24u || psm == 0x2cu || psm == 0x2bu;
                    char name[64];
                    std::snprintf(name, sizeof name, "minimapa_%04x_psm%02x.bmp", ctx.tex0.tbp0, psm);
                    if (FILE *f = std::fopen(name, "wb"))
                    {
                        // Imagen doble: color a la izquierda, alfa a la derecha.
                        const uint32_t W = w * 2u, row = (W * 3u + 3u) & ~3u, size = 54u + row * h;
                        uint8_t hd[54] = {'B', 'M'};
                        auto put32 = [&](int o, uint32_t v) { hd[o] = v & 0xFF; hd[o + 1] = (v >> 8) & 0xFF; hd[o + 2] = (v >> 16) & 0xFF; hd[o + 3] = (v >> 24) & 0xFF; };
                        put32(2, size); put32(10, 54); put32(14, 40); put32(18, W); put32(22, h); hd[26] = 1; hd[28] = 24; put32(34, row * h);
                        std::fwrite(hd, 1, 54, f);
                        std::vector<uint8_t> line(row, 0u);
                        for (uint32_t y = h; y-- > 0u;)
                        {
                            for (uint32_t x = 0; x < w; ++x)
                            {
                                uint32_t c = ReadTextureVramUnlocked(psm, ctx.tex0.tbp0, ctx.tex0.tbw, x, y);
                                if (indexed)
                                    c = LookupCLUT(state, static_cast<uint8_t>(c), ctx.tex0.cpsm, ctx.tex0.csm, ctx.tex0.csa, psm);
                                else if (psm == 0x02u || psm == 0x0au)
                                    c = (c & 0x1Fu) << 3 | ((c >> 5) & 0x1Fu) << 11 | ((c >> 10) & 0x1Fu) << 19 | ((c & 0x8000u) ? 0x80000000u : 0u);
                                const uint8_t a = static_cast<uint8_t>(std::min<uint32_t>((c >> 24) * 2u, 255u));
                                line[x * 3] = (c >> 16) & 0xFFu; line[x * 3 + 1] = (c >> 8) & 0xFFu; line[x * 3 + 2] = c & 0xFFu;
                                line[(w + x) * 3] = line[(w + x) * 3 + 1] = line[(w + x) * 3 + 2] = a;
                            }
                            std::fwrite(line.data(), 1, row, f);
                        }
                        std::fclose(f);
                        std::cerr << "[sfn:minimapa] volcada " << name << " " << w << "x" << h << std::endl;
                    }
                }
            }
        }
    }
    if (sfnTexLogOn() && batch.vertexCount >= 3u)
    {
        // SFN diagnostico: primitivas dibujadas en la zona de Max en la pantalla inicial (pasadas de su dibujo).
        const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
        bool inside = true;
        for (uint32_t i = 0; i < 3u; ++i)
        {
            const float sx = batch.vertices[i].x - static_cast<float>(ofx), sy = batch.vertices[i].y - static_cast<float>(ofy);
            inside = inside && sx >= 225.0f && sx <= 290.0f && sy >= 150.0f && sy <= 280.0f;
        }
        if (inside)
        {
            static std::set<std::string> s_maxSeen;
            static std::mutex s_maxMutex;
            std::ostringstream key;
            key << "tme=" << static_cast<uint32_t>(state.prim.tme) << " iip=" << static_cast<uint32_t>(state.prim.iip)
                << " fge=" << static_cast<uint32_t>(state.prim.fge) << " abe=" << static_cast<uint32_t>(state.prim.abe)
                << " fbp=" << ctx.frame.fbp << " fbmsk=0x" << std::hex << ctx.frame.fbmsk << " tbp0=0x" << ctx.tex0.tbp0
                << " psm=0x" << static_cast<uint32_t>(ctx.tex0.psm) << " cbp=0x" << ctx.tex0.cbp << " tfx=" << std::dec
                << static_cast<uint32_t>(ctx.tex0.tfx) << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc) << " alpha=0x" << std::hex
                << ctx.alpha << " test=0x" << ctx.test << " zmsk=" << std::dec << static_cast<uint32_t>(ctx.zbuf.zmask)
                << " tw=" << static_cast<uint32_t>(ctx.tex0.tw) << " th=" << static_cast<uint32_t>(ctx.tex0.th);
            std::lock_guard<std::mutex> lk(s_maxMutex);
            {
                // Orden de dibujos de Max respecto a las subidas de sus texturas (primeras veces).
                extern std::atomic<uint32_t> g_sfnGsSeq;
                static uint32_t s_lastTbp = 0, s_n = 0;
                if (ctx.tex0.tbp0 != s_lastTbp && s_n++ < 60)
                    std::cerr << "[sfn:orden] #" << g_sfnGsSeq.fetch_add(1) << " DIBUJO tbp0=0x" << std::hex << ctx.tex0.tbp0 << " cbp=0x" << ctx.tex0.cbp << std::dec << std::endl;
                s_lastTbp = ctx.tex0.tbp0;
                {
                    // Paleta efectiva (m_clut) en el primer dibujo del cuerpo de Max: rejilla 16x16 en paleta_max_gs.bmp.
                    static bool s_palDumped = false;
                    if (ctx.tex0.tbp0 == 0x3cf8u && !s_palDumped)
                    {
                        s_palDumped = true;
                        std::vector<uint8_t> px(16u * 16u * 3u);
                        for (uint32_t i = 0; i < 256u; ++i)
                        {
                            const uint32_t c = LookupCLUT(state, static_cast<uint8_t>(i), ctx.tex0.cpsm, ctx.tex0.csm, ctx.tex0.csa, ctx.tex0.psm);
                            px[i * 3u] = c & 0xFFu; px[i * 3u + 1] = (c >> 8) & 0xFFu; px[i * 3u + 2] = (c >> 16) & 0xFFu;
                        }
                        if (FILE *f = std::fopen("paleta_max_gs.txt", "w"))
                        {
                            for (uint32_t i = 0; i < 256u; ++i)
                                std::fprintf(f, "%3u: %3u %3u %3u\n", i, px[i * 3u], px[i * 3u + 1], px[i * 3u + 2]);
                            std::fclose(f);
                        }
                    }
                    // Coordenadas de textura de las primeras primitivas del cuerpo de Max (textura 0x3CF8).
                    static uint32_t s_uvN = 0;
                    if (ctx.tex0.tbp0 == 0x3cf8u && s_uvN++ < 40u)
                    {
                        std::ostringstream o;
                        o << "[sfn:maxuv] fst=" << static_cast<uint32_t>(state.prim.fst) << " clamp=0x" << std::hex << ctx.clamp << std::dec
                          << " tex1=0x" << std::hex << ctx.tex1 << std::dec << " tw=" << static_cast<uint32_t>(ctx.tex0.tw) << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                          << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw);
                        for (uint32_t i = 0; i < 3u; ++i)
                        {
                            const GSVertex &v = batch.vertices[i];
                            o << " v" << i << "(s=" << v.s << " t=" << v.t << " q=" << v.q << " u=" << (v.u / 16.0f) << " v=" << (v.v / 16.0f);
                            if (!state.prim.fst && v.q != 0.0f)
                                o << " -> " << (v.s / v.q * (1u << ctx.tex0.tw)) << "," << (v.t / v.q * (1u << ctx.tex0.th));
                            o << ")";
                        }
                        std::cerr << o.str() << std::endl;
                    }
                }
                // Vuelca una vez cada textura de Max tal como la decodifica el port (indices T8 + paleta).
                static std::set<uint32_t> s_dumped;
                if (ctx.tex0.psm == 0x13u && s_dumped.insert(ctx.tex0.tbp0).second && s_dumped.size() <= 4u)
                {
                    const uint32_t w = 1u << ctx.tex0.tw, h = 1u << ctx.tex0.th;
                    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u);
                    for (uint32_t y = 0; y < h; ++y)
                        for (uint32_t x = 0; x < w; ++x)
                        {
                            const uint32_t idx = ReadTextureVramUnlocked(ctx.tex0.psm, ctx.tex0.tbp0, ctx.tex0.tbw, x, y);
                            const uint32_t c = LookupCLUT(state, static_cast<uint8_t>(idx), ctx.tex0.cpsm, ctx.tex0.csm, ctx.tex0.csa, ctx.tex0.psm);
                            uint8_t *p = &rgba[(static_cast<size_t>(y) * w + x) * 4u];
                            p[0] = c & 0xFFu; p[1] = (c >> 8) & 0xFFu; p[2] = (c >> 16) & 0xFFu; p[3] = 255u;
                        }
                    char name[48];
                    std::snprintf(name, sizeof name, "textura_%04x_tbw%u.bmp", ctx.tex0.tbp0, static_cast<uint32_t>(ctx.tex0.tbw));
                    if (FILE *f = std::fopen(name, "wb"))
                    {
                        const uint32_t row = (w * 3u + 3u) & ~3u, size = 54u + row * h;
                        uint8_t hd[54] = {'B', 'M'};
                        auto put32 = [&](int o, uint32_t v) { hd[o] = v & 0xFF; hd[o + 1] = (v >> 8) & 0xFF; hd[o + 2] = (v >> 16) & 0xFF; hd[o + 3] = (v >> 24) & 0xFF; };
                        put32(2, size); put32(10, 54); put32(14, 40); put32(18, w); put32(22, h); hd[26] = 1; hd[28] = 24; put32(34, row * h);
                        std::fwrite(hd, 1, 54, f);
                        std::vector<uint8_t> line(row, 0u);
                        for (uint32_t y = h; y-- > 0u;)
                        {
                            for (uint32_t x = 0; x < w; ++x)
                            {
                                const uint8_t *p = &rgba[(static_cast<size_t>(y) * w + x) * 4u];
                                line[x * 3] = p[2]; line[x * 3 + 1] = p[1]; line[x * 3 + 2] = p[0];
                            }
                            std::fwrite(line.data(), 1, row, f);
                        }
                        std::fclose(f);
                    }
                }
            }
            if (s_maxSeen.size() < 300u && s_maxSeen.insert(key.str()).second)
                std::cerr << "[sfn:maxprim] " << key.str() << " rgba0=(" << static_cast<int>(batch.vertices[0].r) << ","
                          << static_cast<int>(batch.vertices[0].g) << "," << static_cast<int>(batch.vertices[0].b) << ","
                          << static_cast<int>(batch.vertices[0].a) << ")" << std::endl;
        }
    }
    if (sfnTexLogOn())
    {
        // SFN: registra cada configuracion de textura distinta (una vez) para diagnosticar la fuente.
        static std::set<std::string> s_seen;
        static std::mutex s_seenMutex;
        std::ostringstream key;
        key << "tme=" << static_cast<uint32_t>(state.prim.tme) << " type=" << static_cast<uint32_t>(state.prim.type)
            << " fst=" << static_cast<uint32_t>(state.prim.fst) << " abe=" << static_cast<uint32_t>(state.prim.abe)
            << " frame(fbp=" << ctx.frame.fbp << " fbw=" << ctx.frame.fbw << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm)
            << ") tex0(tbp0=0x" << ctx.tex0.tbp0 << " tbw=" << std::dec << static_cast<uint32_t>(ctx.tex0.tbw)
            << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
            << " tw=" << static_cast<uint32_t>(ctx.tex0.tw) << " th=" << static_cast<uint32_t>(ctx.tex0.th)
            << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc) << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
            << " cbp=0x" << std::hex << ctx.tex0.cbp << " cpsm=0x" << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
            << " csm=" << static_cast<uint32_t>(ctx.tex0.csm) << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
            << " cld=" << static_cast<uint32_t>(ctx.tex0.cld) << ") texW=" << state.textureWidth << " texH=" << state.textureHeight
            << " lin=" << state.linearFilter;
        std::lock_guard<std::mutex> lk(s_seenMutex);
        if (s_seen.size() < 200u && s_seen.insert(key.str()).second)
        {
            std::cerr << "[sfn:gs] prim " << key.str();
            if (batch.vertexCount > 0u)
            {
                std::cerr << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")";
                if (batch.vertexCount > 1u)
                    std::cerr << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")";
            }
            std::cerr << std::endl;
        }
    }
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });


    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(batch);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLine(batch);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

// SFN: WritePixel elige una plantilla por formato de color y de Z; dentro, las lecturas y escrituras de VRAM ya no
// pasan por el switch de formato en cada acceso. Formatos raros: plantilla general (kSfnPsmAny, igual que antes).
void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    switch (state.context.frame.psm)
    {
    case GS_PSM_CT32: return WritePixelZ<GS_PSM_CT32>(state, x, y, z, r, g, b, a, fog);
    case GS_PSM_CT24: return WritePixelZ<GS_PSM_CT24>(state, x, y, z, r, g, b, a, fog);
    case GS_PSM_CT16: return WritePixelZ<GS_PSM_CT16>(state, x, y, z, r, g, b, a, fog);
    case GS_PSM_CT16S: return WritePixelZ<GS_PSM_CT16S>(state, x, y, z, r, g, b, a, fog);
    default: return WritePixelT<kSfnPsmAny, kSfnPsmAny>(state, x, y, z, r, g, b, a, fog);
    }
}

template <uint8_t Fpsm>
void GSCpuBackend::WritePixelZ(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    switch (state.context.zbuf.psm)
    {
    case GS_PSM_Z32: return WritePixelT<Fpsm, GS_PSM_Z32>(state, x, y, z, r, g, b, a, fog);
    case GS_PSM_Z24: return WritePixelT<Fpsm, GS_PSM_Z24>(state, x, y, z, r, g, b, a, fog);
    case GS_PSM_Z16: return WritePixelT<Fpsm, GS_PSM_Z16>(state, x, y, z, r, g, b, a, fog);
    case GS_PSM_Z16S: return WritePixelT<Fpsm, GS_PSM_Z16S>(state, x, y, z, r, g, b, a, fog);
    default:
    {
        static std::atomic<uint32_t> s_vistos{0};
        const uint32_t bit = 1u << (state.context.zbuf.psm & 31u);
        if ((s_vistos.fetch_or(bit) & bit) == 0u)
            std::fprintf(stderr, "[sfn:gs] WritePixel general: fpsm=0x%x zpsm=0x%x ztst=%u zmsk=%u\n", static_cast<uint32_t>(Fpsm),
                         static_cast<uint32_t>(state.context.zbuf.psm), static_cast<uint32_t>((state.context.test >> 17) & 3u),
                         static_cast<uint32_t>(state.context.zbuf.zmask));
        return WritePixelT<Fpsm, kSfnPsmAny>(state, x, y, z, r, g, b, a, fog);
    }
    }
}

namespace
{
    // SFN: acceso a un pixel de un buffer de color o Z con el formato fijo: la direccion (entrelazada) se calcula una
    // vez y sirve para leer y escribir. Mismas cuentas que PixelStorageTraits<>::Read/Write (ps2_gs_memory.h).
    template <uint8_t P>
    struct SfnFb
    {
        static constexpr GSMem::PixelStorageMode M = static_cast<GSMem::PixelStorageMode>(P);
        using T = GSMem::PixelStorageTraits<M>;
        using Packed = typename T::PackedT;
        static constexpr bool k24 = P == GS_PSM_CT24 || P == GS_PSM_Z24;

        static __forceinline decltype(auto) table()
        {
            if constexpr (P == GS_PSM_CT32 || P == GS_PSM_CT24) return (GSMem::PageTableC32);
            else if constexpr (P == GS_PSM_CT16) return (GSMem::PageTableC16);
            else if constexpr (P == GS_PSM_CT16S) return (GSMem::PageTableC16S);
            else if constexpr (P == GS_PSM_Z32 || P == GS_PSM_Z24) return (GSMem::PageTableZ32);
            else if constexpr (P == GS_PSM_Z16) return (GSMem::PageTableZ16);
            else return (GSMem::PageTableZ16S);
        }
        static __forceinline uint8_t *ptr(uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
        {
            const uint32_t pixel = T::Address(table(), bp, bw, x, y);
            const uint32_t bits = pixel * static_cast<uint32_t>(GSMem::UnpackedBitWidth(M)) + static_cast<uint32_t>(T::BitOffset());
            return vram + ((bits / 8u) & static_cast<uint32_t>(GSMem::MEMORY_SIZE - sizeof(Packed)));
        }
        static __forceinline uint32_t read(const uint8_t *p)
        {
            Packed v;
            std::memcpy(&v, p, sizeof(Packed));
            if constexpr (k24)
                return static_cast<uint32_t>(v) & 0x00FFFFFFu;
            else
                return static_cast<uint32_t>(v);
        }
        static __forceinline void write(uint8_t *p, uint32_t value)
        {
            Packed v = static_cast<Packed>(value);
            if constexpr (k24)
            {
                Packed old;
                std::memcpy(&old, p, sizeof(Packed));
                v = (old & 0xFF000000u) | (v & 0x00FFFFFFu);
            }
            std::memcpy(p, &v, sizeof(Packed));
        }
    };
}

template <uint8_t Fpsm, uint8_t Zpsm>
void GSCpuBackend::WritePixelT(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    const auto &ctx = state.context;
    if (g_sfnPixOn.load(std::memory_order_relaxed)) [[unlikely]]
        if (x == g_sfnPixX && y == g_sfnPixY)
        {
            const u32 tfbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp), tzbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
            const u32 tfbw = std::max<u32>(ctx.frame.fbw, 1u);
            const uint32_t fbAntes = ReadVramUnlocked(ctx.frame.psm, tfbp, tfbw, x, y);
            const uint32_t zAntes = ReadVramUnlocked(ctx.zbuf.psm, tzbp, tfbw, x, y);
            std::lock_guard<std::mutex> lk(g_sfnPixMutex);
            if (FILE *f = std::fopen("traza_pixel.txt", "a"))
            {
                std::fprintf(f, "#%u tipo=%u fbp=%x zbp=%x zpsm=%x test=%llx zmsk=%u abe=%u alpha=%llx fba=%u fbmsk=%x tme=%u tbp=%x tpsm=%x z=%08x zAntes=%08x rgbaEnt=%02x%02x%02x%02x fog=%u fbAntes=%08x\n",
                             g_sfnPixPrim, static_cast<uint32_t>(state.prim.type), ctx.frame.fbp, ctx.zbuf.zbp, static_cast<uint32_t>(ctx.zbuf.psm),
                             (unsigned long long)ctx.test, static_cast<uint32_t>(ctx.zbuf.zmask), static_cast<uint32_t>(state.prim.abe),
                             (unsigned long long)ctx.alpha, static_cast<uint32_t>(ctx.fba & 1u), ctx.frame.fbmsk, static_cast<uint32_t>(state.prim.tme),
                             ctx.tex0.tbp0, static_cast<uint32_t>(ctx.tex0.psm), static_cast<uint32_t>(z), zAntes, r, g, b, a, state.prim.fge ? fog : 255u, fbAntes);
                std::fclose(f);
            }
        }
    // SFN: con el formato fijo, la direccion del pixel en cada buffer se calcula una vez (al primer uso).
    uint8_t *fbPtr = nullptr, *zPtr = nullptr;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
        return;
    if (t_sfnBand >= 0 && ((y >> kSfnStripeShift) % g_sfnBands) != t_sfnBand)
        return; // la fila es de otro hilo de franjas

    if (state.prim.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = Fpsm != kSfnPsmAny ? Fpsm : ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = Zpsm != kSfnPsmAny ? Zpsm : ctx.zbuf.psm;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        if constexpr (Fpsm != kSfnPsmAny)
        {
            fbPtr = SfnFb<Fpsm>::ptr(m_vram, fbp, fbw, x, y);
            rawFramebufferPixel = SfnFb<Fpsm>::read(fbPtr);
        }
        else
            rawFramebufferPixel = GSMem::IsFramebufferFormat(fpsm) ? GSMem::ReadTextureFast(m_vram, fpsm, fbp, fbw, x, y) : ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (bitsPerPixel(fpsm) == 16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
    case 3:
        if constexpr (Zpsm != kSfnPsmAny)
        {
            zPtr = SfnFb<Zpsm>::ptr(m_vram, zbp, fbw, x, y);
            storedZ = SfnFb<Zpsm>::read(zPtr);
        }
        else
            storedZ = GSMem::IsFramebufferFormat(zpsm) ? GSMem::ReadTextureFast(m_vram, zpsm, zbp, fbw, x, y) : ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = ztestMethod == 2u ? static_cast<uint32_t>(z) >= storedZ : static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                uint64_t alphaReg = ctx.alpha;
                uint8_t asel = alphaReg & 3;
                uint8_t bsel = (alphaReg >> 2) & 3;
                uint8_t csel = (alphaReg >> 4) & 3;
                uint8_t dsel = (alphaReg >> 6) & 3;
                uint8_t fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                if ((alphaReg & 0xFFu) == 0x44u)
                {
                    // SFN: la mezcla mas comun, (Cs - Cd) * C + Cd, sin elegir operandos en cada canal (misma cuenta).
                    r = clampU8(((static_cast<int>(r) - dr) * cAlpha >> 7) + dr);
                    g = clampU8(((static_cast<int>(g) - dg) * cAlpha >> 7) + dg);
                    b = clampU8(((static_cast<int>(b) - db) * cAlpha >> 7) + db);
                }
                else
                {
                    r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                    g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                    b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
                }
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (bitsPerPixel(fpsm) == 16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        // SFN: escritura directa (sin la comprobacion de m_vram de WriteVramUnlocked, que aqui ya existe)
        if constexpr (Fpsm != kSfnPsmAny)
            SfnFb<Fpsm>::write(fbPtr ? fbPtr : SfnFb<Fpsm>::ptr(m_vram, fbp, fbw, x, y), pixel);
        else if (!GSMem::WriteFramebufferFast(m_vram, fpsm, fbp, fbw, x, y, pixel)) m_writeVramFuncs[fpsm & 0x3Fu](m_vram, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        if constexpr (Zpsm != kSfnPsmAny)
            SfnFb<Zpsm>::write(zPtr ? zPtr : SfnFb<Zpsm>::ptr(m_vram, zbp, fbw, x, y), static_cast<uint32_t>(z));
        else if (!GSMem::WriteFramebufferFast(m_vram, zpsm, zbp, fbw, x, y, z)) m_writeVramFuncs[zpsm & 0x3Fu](m_vram, zbp, fbw, x, y, z);
    }
}

// SFN: en linea (se llama por cada texel con paleta)
__forceinline uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const uint16_t *clut = t_sfnClut ? t_sfnClut : m_clut.data(); // SFN: copia de la primitiva en los hilos de franjas
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    const auto &tex = state.context.tex0;

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(state.textureWidth);
        texVf = t * invQ * static_cast<float>(state.textureHeight);
    }

    // SFN: el formato se decide una vez por pixel; dentro de cada plantilla los switch por texel desaparecen
    // (con filtro bilineal eran 4 lecturas, cada una con 2-3 switch sobre el formato).
    switch (tex.psm)
    {
    case GS_PSM_CT32: return SampleTextureT<GS_PSM_CT32>(state, texUf, texVf);
    case GS_PSM_CT24: return SampleTextureT<GS_PSM_CT24>(state, texUf, texVf);
    case GS_PSM_CT16: return SampleTextureT<GS_PSM_CT16>(state, texUf, texVf);
    case GS_PSM_CT16S: return SampleTextureT<GS_PSM_CT16S>(state, texUf, texVf);
    case GS_PSM_Z32: return SampleTextureT<GS_PSM_Z32>(state, texUf, texVf);
    case GS_PSM_Z24: return SampleTextureT<GS_PSM_Z24>(state, texUf, texVf);
    case GS_PSM_Z16: return SampleTextureT<GS_PSM_Z16>(state, texUf, texVf);
    case GS_PSM_Z16S: return SampleTextureT<GS_PSM_Z16S>(state, texUf, texVf);
    case GS_PSM_T8: return SampleTextureT<GS_PSM_T8>(state, texUf, texVf);
    case GS_PSM_T8H: return SampleTextureT<GS_PSM_T8H>(state, texUf, texVf);
    case GS_PSM_T4: return SampleTextureT<GS_PSM_T4>(state, texUf, texVf);
    case GS_PSM_T4HL: return SampleTextureT<GS_PSM_T4HL>(state, texUf, texVf);
    case GS_PSM_T4HH: return SampleTextureT<GS_PSM_T4HH>(state, texUf, texVf);
    default: return 0xFFFF00FFu; // lo mismo que daba el camino general (y su bilineal) con un formato desconocido
    }
}

// SFN: SampleTexture con el formato fijo, para elegirla una vez por primitiva (SelectSampleTexture).
template <uint8_t Psm>
uint32_t GSCpuBackend::SampleTextureFull(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(state.textureWidth);
        texVf = t * invQ * static_cast<float>(state.textureHeight);
    }
    return SampleTextureT<Psm>(state, texUf, texVf);
}

GSCpuBackend::SampleTextureFn GSCpuBackend::SelectSampleTexture(const GSDrawState &state)
{
    switch (state.context.tex0.psm)
    {
    case GS_PSM_CT32: return &GSCpuBackend::SampleTextureFull<GS_PSM_CT32>;
    case GS_PSM_CT24: return &GSCpuBackend::SampleTextureFull<GS_PSM_CT24>;
    case GS_PSM_CT16: return &GSCpuBackend::SampleTextureFull<GS_PSM_CT16>;
    case GS_PSM_CT16S: return &GSCpuBackend::SampleTextureFull<GS_PSM_CT16S>;
    case GS_PSM_T8: return &GSCpuBackend::SampleTextureFull<GS_PSM_T8>;
    case GS_PSM_T8H: return &GSCpuBackend::SampleTextureFull<GS_PSM_T8H>;
    case GS_PSM_T4: return &GSCpuBackend::SampleTextureFull<GS_PSM_T4>;
    case GS_PSM_T4HL: return &GSCpuBackend::SampleTextureFull<GS_PSM_T4HL>;
    case GS_PSM_T4HH: return &GSCpuBackend::SampleTextureFull<GS_PSM_T4HH>;
    default: return &GSCpuBackend::SampleTexture;
    }
}

GSCpuBackend::WritePixelFn GSCpuBackend::SelectWritePixel(const GSDrawState &state)
{
    auto conZ = [&](auto fpsmTag) -> WritePixelFn
    {
        constexpr uint8_t F = decltype(fpsmTag)::value;
        switch (state.context.zbuf.psm)
        {
        case GS_PSM_Z32: return &GSCpuBackend::WritePixelT<F, GS_PSM_Z32>;
        case GS_PSM_Z24: return &GSCpuBackend::WritePixelT<F, GS_PSM_Z24>;
        case GS_PSM_Z16: return &GSCpuBackend::WritePixelT<F, GS_PSM_Z16>;
        case GS_PSM_Z16S: return &GSCpuBackend::WritePixelT<F, GS_PSM_Z16S>;
        default: return &GSCpuBackend::WritePixelT<F, kSfnPsmAny>;
        }
    };
    switch (state.context.frame.psm)
    {
    case GS_PSM_CT32: return conZ(std::integral_constant<uint8_t, GS_PSM_CT32>{});
    case GS_PSM_CT24: return conZ(std::integral_constant<uint8_t, GS_PSM_CT24>{});
    case GS_PSM_CT16: return conZ(std::integral_constant<uint8_t, GS_PSM_CT16>{});
    case GS_PSM_CT16S: return conZ(std::integral_constant<uint8_t, GS_PSM_CT16S>{});
    default: return &GSCpuBackend::WritePixelT<kSfnPsmAny, kSfnPsmAny>;
    }
}

namespace
{
    // SFN: las 4 lerpChannel de un texel bilineal a la vez. Mismas operaciones en el mismo orden; el codigo escalar
    // sale contraido a FMA con /arch:AVX2, asi que aqui tambien se usa FMA. sfn_lerpcheck.txt compara ambos caminos.
    __forceinline uint32_t sfnLerpTexel(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, float fx, float fy)
    {
        auto aFloat = [](uint32_t c) { return _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128(static_cast<int>(c)))); };
        const __m128 a00 = aFloat(c00), a10 = aFloat(c10), a01 = aFloat(c01), a11 = aFloat(c11);
        const __m128 vfx = _mm_set1_ps(fx), vfy = _mm_set1_ps(fy);
        const __m128 top = _mm_fmadd_ps(_mm_sub_ps(a10, a00), vfx, a00);
        const __m128 bottom = _mm_fmadd_ps(_mm_sub_ps(a11, a01), vfx, a01);
        const __m128 v = _mm_fmadd_ps(_mm_sub_ps(bottom, top), vfy, top);
        __m128i i = _mm_cvttps_epi32(v);
        const __m128 frac = _mm_sub_ps(v, _mm_cvtepi32_ps(i));
        // Las mascaras valen -1 donde se cumple: restar sube uno, sumar baja uno (redondeo de mitades lejos de cero).
        i = _mm_sub_epi32(i, _mm_castps_si128(_mm_cmpge_ps(frac, _mm_set1_ps(0.5f))));
        i = _mm_add_epi32(i, _mm_castps_si128(_mm_cmple_ps(frac, _mm_set1_ps(-0.5f))));
        const __m128i p16 = _mm_packs_epi32(i, i);   // satura igual que clampU8
        return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(p16, p16)));
    }

    bool sfnLerpCheckOn()
    {
        static const bool on = [] { FILE *f = std::fopen("sfn_lerpcheck.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
        return on;
    }
}

template <uint8_t Psm>
uint32_t GSCpuBackend::SampleTextureT(const GSDrawState &state, float texUf, float texVf)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;

    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
    const uint8_t *const vram = m_vram;

    // SFN: always_inline: sin el, clang dejaba la lambda como llamada aparte (4 por pixel con bilineal).
    auto samplePoint = [&](int sampleU, int sampleV) __attribute__((always_inline)) -> uint32_t
    {
        sampleU = wrapTextureCoordinate(sampleU, texW, wrapU, minU, maxU);
        sampleV = wrapTextureCoordinate(sampleV, texH, wrapV, minV, maxV);

        const u32 out = vram ? GSMem::ReadTextureFast(vram, Psm, tex.tbp0, tex.tbw, sampleU, sampleV) : 0u;

        if constexpr (Psm == GS_PSM_CT32 || Psm == GS_PSM_Z32 || Psm == GS_PSM_CT24 || Psm == GS_PSM_Z24)
            return applyTexa(state.texa, Psm, out);
        else if constexpr (Psm == GS_PSM_CT16 || Psm == GS_PSM_CT16S || Psm == GS_PSM_Z16 || Psm == GS_PSM_Z16S)
            return applyTexa(state.texa, Psm, Rgba5551ToRgba8888(static_cast<u16>(out)));
        else
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, Psm);
    };

    if (!state.linearFilter)
    {
        return samplePoint(static_cast<int>(texUf), static_cast<int>(texVf));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const uint32_t c00 = samplePoint(u0, v0);
    const uint32_t c10 = samplePoint(u1, v0);
    const uint32_t c01 = samplePoint(u0, v1);
    const uint32_t c11 = samplePoint(u1, v1);

    const uint32_t rapido = sfnLerpTexel(c00, c10, c01, c11, fx, fy);
    if (!sfnLerpCheckOn())
        return rapido;

    const uint8_t r = lerpChannel(static_cast<uint8_t>(c00 & 0xFFu),
                                  static_cast<uint8_t>(c10 & 0xFFu),
                                  static_cast<uint8_t>(c01 & 0xFFu),
                                  static_cast<uint8_t>(c11 & 0xFFu),
                                  fx, fy);
    const uint8_t g = lerpChannel(static_cast<uint8_t>((c00 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 8) & 0xFFu),
                                  fx, fy);
    const uint8_t b = lerpChannel(static_cast<uint8_t>((c00 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 16) & 0xFFu),
                                  fx, fy);
    const uint8_t a = lerpChannel(static_cast<uint8_t>((c00 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 24) & 0xFFu),
                                  fx, fy);

    const uint32_t lento = static_cast<uint32_t>(r) |
                           (static_cast<uint32_t>(g) << 8) |
                           (static_cast<uint32_t>(b) << 16) |
                           (static_cast<uint32_t>(a) << 24);
    static std::atomic<uint64_t> s_n{0}, s_dif{0};
    if (lento != rapido && s_dif.fetch_add(1) < 10u)
        std::fprintf(stderr, "[sfn:lerpcheck] distinto: %08x vs %08x (fx=%.9g fy=%.9g)\n", lento, rapido, fx, fy);
    if ((s_n.fetch_add(1) & 0xFFFFFFu) == 0u)
        std::fprintf(stderr, "[sfn:lerpcheck] %llu texels, %llu distintos\n", static_cast<unsigned long long>(s_n.load()),
                     static_cast<unsigned long long>(s_dif.load()));
    return lento;
}

// SFN: plantilla para que, en las primitivas pequenas (casi todas), la lambda de filas se llame directamente;
// con std::function cada triangulo creaba un objeto (y reservaba memoria, la lambda captura mucho).
template <typename RowsFn>
static void sfnRunRows(int x0, int y0, int x1, int y1, const RowsFn &rows)
{
    if (x1 < x0 || y1 < y0)
        return;
    if (t_sfnFiltroFilas)
    {
        const int a = std::max(y0, t_sfnFilaLo), b = std::min(y1, t_sfnFilaHi);
        if (a <= b)
            rows(a, b);
        return;
    }
    if (t_sfnBand >= 0)
    {
        // Hilo de franjas: solo sus franjas de 16 filas.
        for (int s = y0 >> kSfnStripeShift; s <= (y1 >> kSfnStripeShift); ++s)
        {
            if ((s % g_sfnBands) != t_sfnBand)
                continue;
            const int a = std::max(y0, s << kSfnStripeShift);
            const int b = std::min(y1, ((s + 1) << kSfnStripeShift) - 1);
            if (a <= b)
                rows(a, b);
        }
        return;
    }
    const int64_t area = static_cast<int64_t>(x1 - x0 + 1) * static_cast<int64_t>(y1 - y0 + 1);
    if (area >= kSfnParallelMinPixels && (y1 - y0) >= 8)
    {
        ++g_sfnParN;
        g_sfnParPx += static_cast<uint64_t>(area);
        const std::function<void(int, int)> fn = std::cref(rows);
        sfnRowPool().run(y0, y1, fn);
    }
    else
    {
        rows(y0, y1);
    }
}

// SFN (14-11): rectangulos con textura (STQ) y coordenadas con decimales. El juego dibuja sus pasadas a pantalla
// completa (copia del fotograma, contorno, brillo) en -0,5, -1,2, +1,2... Antes se truncaban a enteros y la textura se
// repartia sobre el rectangulo truncado: cada pasada salia hasta 1 pixel corrida, y la capa de brillo (media
// resolucion, 8 pasadas) acababa 4 pixeles arriba a la izquierda en vez de 1: un halo del color del personaje pegado
// a su borde, muy visible a x3. Ahora, como en el GS: se dibujan los pixeles X con x0 <= X < x1 (regla de arriba a la
// izquierda) y la textura se evalua en X. Devuelve los valores equivalentes para el bucle de siempre, que evalua en
// (X - x0 + 0,5) / ancho. Dato: regla de rasterizado del GS (documentacion publica del GS); cuentas en notas_gs.md,
// apartado 11. sfn_sprite_entero.txt vuelve a lo de antes.
static bool sfnSpriteFraccion(float a, float b, int of, float ua, float ub, int &p0, int &span, float &u0, float &u1)
{
    static const bool viejo = [] { FILE *t = std::fopen("sfn_sprite_entero.txt", "r"); if (t) std::fclose(t); return t != nullptr; }();
    if (viejo || (a == std::floor(a) && b == std::floor(b)) || a == b)
        return false;
    float fa = a - static_cast<float>(of), fb = b - static_cast<float>(of);
    if (fa > fb) { std::swap(fa, fb); std::swap(ua, ub); }
    const int i0 = static_cast<int>(std::ceil(fa)), i1 = static_cast<int>(std::ceil(fb));
    const float g = (ub - ua) / (fb - fa);
    p0 = i0;
    span = std::max(1, i1 - i0);
    u0 = ua + (static_cast<float>(i0) - 0.5f - fa) * g;
    u1 = u0 + static_cast<float>(span) * g;
    return true;
}

// SFN (27-12): iconos del menu en anillo, retratos y fondos de los dialogos. El juego los dibuja en pixeles enteros con la
// textura de centro a centro de texel (u 0,5..54,5 para 54 pixeles): en el GS el pixel X lee la textura en X, justo el
// centro del texel. El bucle de siempre evalua en X + 0,5, medio texel de mas: al final del rectangulo asomaba el dibujo
// vecino de la lamina (raya fina bajo el cofre y a su derecha) y en las uniones de las piezas se perdia medio texel. Se
// quita ese medio texel solo si los dos extremos caen en ,5: las letras y las cifras (extremos enteros) no cambian. Solo
// con texturas de paleta: las pasadas a pantalla completa siguen igual. sfn_sprite_medio.txt vuelve a lo de antes.
static bool sfnSpriteCentros(uint32_t psm, float a, float b, float &ua, float &ub)
{
    static const bool viejo = [] { FILE *t = std::fopen("sfn_sprite_medio.txt", "r"); if (t) std::fclose(t); return t != nullptr; }();
    if (viejo || (psm != 0x13u && psm != 0x14u && psm != 0x1Bu && psm != 0x24u && psm != 0x2Cu))
        return false;
    auto medio = [](float u) { return std::fabs(u - std::floor(u) - 0.5f) < 0.02f; };
    if (a != std::floor(a) || b != std::floor(b) || !medio(ua) || !medio(ub) || std::fabs(ub - ua) < 0.5f)
        return false;
    const float d = ub > ua ? 0.5f : -0.5f;
    ua -= d;
    ub -= d;
    return true;
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    int unclippedX0 = x0;
    int unclippedY0 = y0;
    int spanX = std::max(1, x1 - x0);
    int spanY = std::max(1, y1 - y0);
    // SFN (14-11): ver sfnSpriteFraccion
    float sfnU0 = 0.0f, sfnU1 = 0.0f, sfnV0 = 0.0f, sfnV1 = 0.0f;
    bool sfnFx = false, sfnFy = false;
    if (state.prim.tme && !state.prim.fst)
    {
        const float q0 = fabsQ(v0.q), q1 = fabsQ(v1.q);
        sfnFx = sfnSpriteFraccion(v0.x, v1.x, ofx, (v0.s / q0) * static_cast<float>(state.textureWidth), (v1.s / q1) * static_cast<float>(state.textureWidth), unclippedX0, spanX, sfnU0, sfnU1);
        sfnFy = sfnSpriteFraccion(v0.y, v1.y, ofy, (v0.t / q0) * static_cast<float>(state.textureHeight), (v1.t / q1) * static_cast<float>(state.textureHeight), unclippedY0, spanY, sfnV0, sfnV1);
    }
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float u0f, v0f, u1f, v1f;
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
            if (sfnFx) { u0f = sfnU0; u1f = sfnU1; }
            if (sfnFy) { v0f = sfnV0; v1f = sfnV1; }
            sfnSpriteCentros(tex.psm, v0.x, v1.x, u0f, u1f);
            sfnSpriteCentros(tex.psm, v0.y, v1.y, v0f, v1f);
        }

        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        const SampleTextureFn sfnSample = SelectSampleTexture(state); // SFN: elegidas una vez por primitiva
        const WritePixelFn sfnWrite = SelectWritePixel(state);
        const auto sfnRows = [&](int sfnYa, int sfnYb) {
        for (int y = sfnYa; y <= sfnYb; ++y)
        {
            float ty = (static_cast<float>(y - unclippedY0) + 0.5f) / spriteH;
            float texVf = v0f + (v1f - v0f) * ty;

            for (int x = drawX0; x <= drawX1; ++x)
            {
                float tx = (static_cast<float>(x - unclippedX0) + 0.5f) / spriteW;
                float texUf = u0f + (u1f - u0f) * tx;
                uint32_t texel = 0xFFFF00FFu;
                if (state.prim.fst)
                {
                    const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                    const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                    const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                    const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                    texel = (this->*sfnSample)(state, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                }
                else
                {
                    texel = (this->*sfnSample)(state, texUf / static_cast<float>(texW), texVf / static_cast<float>(texH), 1.0f, 0u, 0u);
                }

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                (this->*sfnWrite)(state, x, y, z1, color.r, color.g, color.b, color.a, v1.fog);
            }
        }
        };
        sfnRunRows(drawX0, drawY0, drawX1, drawY1, sfnRows);
    }
    else
    {
        const WritePixelFn sfnWrite = SelectWritePixel(state);
        const auto sfnRows = [&](int sfnYa, int sfnYb) {
        for (int y = sfnYa; y <= sfnYb; ++y)
            for (int x = drawX0; x <= drawX1; ++x)
                (this->*sfnWrite)(state, x, y, z1, r, g, b, a, v1.fog);
        };
        sfnRunRows(drawX0, drawY0, drawX1, drawY1, sfnRows);
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    // SFN: antes se descartaban los triangulos de area < 0.0005 px2; el minimapa se dibuja con mallas de
    // triangulos diminutos y quedaban agujeros. El GS solo descarta los de area nula.
    if (denom == 0.0f || !std::isfinite(denom))
        return;

    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    // SFN: en cada fila solo se recorre el tramo de x donde puede haber pixeles del triangulo (calculado con
    // margen de sobra), en vez de toda la caja. El test de cada pixel es el mismo, asi que el resultado no cambia.
    // Solo en triangulos con area de al menos 1 px2 (en los muy finos el redondeo del calculo podria engañar).
    // sfn_tramocheck.txt: comprueba que fuera del tramo no habia ningun pixel que dibujar (y avisa si lo hay).
    static const bool s_spanCheck = [] { FILE *f = std::fopen("sfn_tramocheck.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    static const bool s_spanOff = [] { FILE *f = std::fopen("sfn_tramo_off.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
    const bool useSpan = !s_spanOff && std::fabs(denom) >= 2.0f && (maxX - minX) > 4;
    const float spanS = winding * invAbsDenom;
    const float a0 = spanS * (fy1 - fy2), a1 = spanS * (fy2 - fy0), a2 = -(a0 + a1);

    const SampleTextureFn sfnSample = SelectSampleTexture(state); // SFN: elegidas una vez por primitiva
    const WritePixelFn sfnWrite = SelectWritePixel(state);
    // SFN: el cuerpo del bucle de filas es una lambda generica: muestreo y escritura se pasan como objetos. Para lo mas
    // comun (color CT32 + Z24 y las texturas que usa el juego) son llamadas directas a las plantillas, que el compilador
    // puede poner en linea; el resto usa las funciones elegidas arriba. El resultado es el mismo.
    const auto sfnFilas = [&](auto &&sample, auto &&write, int sfnYa, int sfnYb) {
    for (int y = sfnYa; y <= sfnYb; ++y)
    {
        float py = static_cast<float>(y) + 0.5f;
        int xa = minX, xb = maxX;
        if (useSpan)
        {
            const float b0 = spanS * ((fx2 - fx1) * (py - fy2) - (fy1 - fy2) * fx2);
            const float b1 = spanS * ((fx0 - fx2) * (py - fy2) - (fy2 - fy0) * fx2);
            const float b2 = 1.0f - b0 - b1;
            constexpr float kTol = kEdgeEpsilon + 1.0e-2f;
            float lo = -1.0e30f, hi = 1.0e30f;
            bool empty = false;
            const auto edge = [&](float a, float b)
            {
                if (a > 0.0f)
                    lo = std::max(lo, (-kTol - b) / a);
                else if (a < 0.0f)
                    hi = std::min(hi, (-kTol - b) / a);
                else if (b < -kTol)
                    empty = true;
            };
            edge(a0, b0);
            edge(a1, b1);
            edge(a2, b2);
            if (empty || lo > hi + 2.0f)
            {
                xa = maxX + 1; // fila vacia
            }
            else
            {
                if (lo > static_cast<float>(minX) - 4.0f)
                    xa = std::max(minX, static_cast<int>(std::floor(lo - 0.5f)) - 2);
                if (hi < static_cast<float>(maxX) + 4.0f)
                    xb = std::min(maxX, static_cast<int>(std::ceil(hi - 0.5f)) + 2);
            }
            if (s_spanCheck)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    if (x >= xa && x <= xb)
                        continue;
                    const float px = static_cast<float>(x) + 0.5f;
                    const float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
                    const float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
                    const float w2 = 1.0f - w0 - w1;
                    if (!(w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon))
                    {
                        static std::atomic<uint32_t> s_fallos{0};
                        if (s_fallos.fetch_add(1) < 20u)
                            std::fprintf(stderr, "[sfn:tramo] FALLO pixel %d,%d fuera de [%d,%d] (caja %d-%d) denom=%g\n", x, y, xa, xb, minX, maxX, denom);
                    }
                }
                static std::atomic<uint64_t> s_filas{0};
                if ((s_filas.fetch_add(1) & 0xFFFFFu) == 0u)
                    std::fprintf(stderr, "[sfn:tramo] filas comprobadas: %llu\n", static_cast<unsigned long long>(s_filas.load()));
            }
        }
        for (int x = xa; x <= xb; ++x)
        {
            float px = static_cast<float>(x) + 0.5f;

            float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
            float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
            float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;

            double z = v0.z * w0 + v1.z * w1 + v2.z * w2;

            uint8_t r, g, b, a;
            if (state.prim.iip)
            {
                // SFN: si los tres vertices tienen el mismo valor, el DDA del GS da ese valor exacto; con floats y
                // truncado salia a veces uno menos (112 -> 111). El minimapa usa el alfa como indice de paleta y
                // esos valores salian como puntos y agujeros.
                const auto lerp8 = [&](uint8_t c0, uint8_t c1, uint8_t c2) -> uint8_t
                {
                    if (c0 == c1 && c1 == c2)
                        return c0;
                    return clampU8(static_cast<int>(c0 * w0 + c1 * w1 + c2 * w2));
                };
                r = lerp8(v0.r, v1.r, v2.r);
                g = lerp8(v0.g, v1.g, v2.g);
                b = lerp8(v0.b, v1.b, v2.b);
                a = lerp8(v0.a, v1.a, v2.a);
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            if (state.prim.tme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (state.prim.fst)
                {
                    iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                    iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                    it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                    iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                    iu = 0;
                    iv = 0;
                }

                uint32_t texel = sample(state, is, it, iq, iu, iv);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const auto &tex = ctx.tex0;
                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            const uint8_t fog = (v0.fog == v1.fog && v1.fog == v2.fog) ? static_cast<uint8_t>(v0.fog)
                                                                         : clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2));
            write(state, x, y, static_cast<u32>(z + 0.5), r, g, b, a, fog);
        }
    }
    };
    // (Medido: instanciar el bucle con llamadas directas a WritePixelT/SampleTextureFull para las combinaciones comunes
    // no gana nada; el compilador no las pone en linea.)
    const auto escritura = [&](const GSDrawState &s, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
    { (this->*sfnWrite)(s, x, y, z, r, g, b, a, fog); };
    const auto muestreo = [&](const GSDrawState &s, float ss, float tt, float qq, uint16_t u, uint16_t v)
    { return (this->*sfnSample)(s, ss, tt, qq, u, v); };
    const auto sfnRows = [&](int sfnYa, int sfnYb) { sfnFilas(muestreo, escritura, sfnYa, sfnYb); };
    sfnRunRows(minX, minY, maxX, maxY, sfnRows);
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

extern volatile uint32_t g_sfnCurPc;
void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;
    {
        const uint32_t db = command.bitbltbuf.dbp, sb = command.bitbltbuf.sbp;
        static int s_sfnTr = 0;
        auto sfnTrT = []() { static const auto t0 = std::chrono::steady_clock::now(); return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
        static int s_sfnTrMax = 0; // SFN diagnostico: subidas a la zona de texturas de Max (0x36C0-0x3700)
        const bool sfnMaxZone = ((db >= 0x36c0u && db < 0x3700u) || db == 0x3cf8u || db == 0x3df8u) && s_sfnTrMax++ < 120;
        if (sfnMaxZone && command.direction == 0u)
        {
            extern std::atomic<uint32_t> g_sfnGsSeq;
            std::cerr << "[sfn:orden] #" << g_sfnGsSeq.fetch_add(1) << " SUBIDA dbp=0x" << std::hex << db << std::dec << std::endl;
        }
        if (command.direction == 0u && db != 0x3cd4u && db != 0x3cf8u && db != 0x3df8u && (s_sfnTr++ < 300 || sfnMaxZone))
            std::cerr << "[sfn:gstr] dir=" << static_cast<uint32_t>(command.direction) << std::hex << " dbp=0x" << db << " dbw=" << static_cast<uint32_t>(command.bitbltbuf.dbw)
                      << " dpsm=0x" << static_cast<uint32_t>(command.bitbltbuf.dpsm) << " sbp=0x" << sb << " spsm=0x" << static_cast<uint32_t>(command.bitbltbuf.spsm) << std::dec
                      << " pos=" << command.trxpos.dsax << "," << command.trxpos.dsay << " ss=" << command.trxpos.ssax << "," << command.trxpos.ssay
                      << " size=" << command.trxreg.rrw << "x" << command.trxreg.rrh << std::hex << " pc=0x" << g_sfnCurPc << std::dec << std::endl;
    }

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

const uint8_t *g_sfnRdramBase = nullptr;
void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    if (dbp == 0x3df8u && sfnTexLogOn())
    {
        // SFN diagnostico: datos crudos de las primeras subidas de paleta a 0x3DF8 (orden de llegada).
        static int s_n = 0;
        if (s_n < 12)
        {
            char name[48];
            std::snprintf(name, sizeof name, "paleta_subida_%02d.txt", s_n++);
            if (FILE *f = std::fopen(name, "w"))
            {
                for (uint32_t i = 0; i + 4u <= sizeBytes && i < 1024u; i += 4u)
                    std::fprintf(f, "%3u: %3u %3u %3u %3u\n", i / 4u, data[i], data[i + 1], data[i + 2], data[i + 3]);
                std::fclose(f);
            }
        }
    }
    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;

    auto advancePixel = [&](uint32_t count)
    {
        const uint32_t totalPixels = m_transferState.totalPixels;
        m_transferState.copiedPixels =
            std::min<uint32_t>(totalPixels, m_transferState.copiedPixels + count);

        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            return;
        }

        m_transferState.x = dsax + (m_transferState.copiedPixels % rrw);
        m_transferState.y = m_transfer.trxpos.dsay + (m_transferState.copiedPixels / rrw);
    };

    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            if (sizeBytes - offset < 4u)
                return;
            uint32_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 4u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            if (sizeBytes - offset < 3u)
                return;
            const uint32_t value = static_cast<uint32_t>(data[offset]) |
                                   (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                                   (static_cast<uint32_t>(data[offset + 2u]) << 16u);
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 3u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            if (sizeBytes - offset < 2u)
                return;
            uint16_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 2u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, data[offset++]);
            advancePixel(1u);
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            const uint8_t packed = data[offset++];
            const uint32_t firstPixel = m_transferState.copiedPixels;
            WriteVramUnlocked(dpsm, dbp, dbw,
                              dsax + (firstPixel % rrw),
                              m_transfer.trxpos.dsay + (firstPixel / rrw),
                              packed & 0x0Fu);
            if (firstPixel + 1u < m_transferState.totalPixels)
            {
                const uint32_t secondPixel = firstPixel + 1u;
                WriteVramUnlocked(dpsm, dbp, dbw,
                                  dsax + (secondPixel % rrw),
                                  m_transfer.trxpos.dsay + (secondPixel / rrw),
                                  (packed >> 4u) & 0x0Fu);
            }
            advancePixel(std::min<uint32_t>(2u, m_transferState.totalPixels - firstPixel));
            break;
        }
        default:
            return;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    sfnRowPool().esperarCualquiera(); // SFN: con el cerrojo cogido el hilo del GS no puede lanzar otra primitiva
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    sfnBandsBarrier(); // SFN: los hilos de franjas terminan antes de tocar VRAM o el estado del GS
    std::lock_guard<std::mutex> lock(m_mutex);
    sfnRowPool().esperarCualquiera(); // SFN: con el cerrojo cogido el hilo del GS no puede lanzar otra primitiva
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;
    SnapshotVram(snapshot);
    if (snapshot.empty())
        return {};

    thread_local GSCpuBackend snapshotBackend;
    snapshotBackend.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
    return snapshotBackend.PresentFromLocalMemory(request);
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}
