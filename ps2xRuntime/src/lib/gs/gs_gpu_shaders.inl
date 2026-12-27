// SFN: shaders del GS en GPU (ver gs_gpu_backend.cpp). Cada funcion es la traduccion de la de gs_cpu_backend.cpp /
// ps2_gs_memory.h con el mismo nombre en comentario; las cuentas en coma flotante siguen el mismo orden (y las mismas
// fusiones a FMA que hace clang con /arch:AVX2) para dar el mismo resultado.

// Resolucion interna (ESC, la pone gs_gpu_backend.cpp delante con "#version" y "#define ESC n"): cada palabra de 32
// bits de la VRAM de la PS2 tiene ESC*ESC copias seguidas, una por submuestra (sx, sy) de cada pixel, indice
// sy * ESC + sx. Todo formato ve en la copia s una VRAM completa, asi que leer como otro formato lo que se dibujo
// sigue cuadrando. Las subidas escriben todas las copias; lo dibujado tiene una muestra distinta en cada una.
static const char *kSfnGlslComun = R"GLSL(
#define ESC2 (ESC * ESC)

layout(std430, binding = 0) buffer Vram { uint vram[]; };
layout(std430, binding = 1) readonly buffer Tablas { uint tablas[]; };

// Tablas de pagina con base de bloque 0 (PageTableXX[0] de ps2_gs_memory): familia -> desplazamiento, ancho y alto de
// pagina, pixeles por bloque.
const uint TAB_OFF[8] = uint[8](0u, 2048u, 6144u, 10240u, 12288u, 16384u, 20480u, 28672u);
const uint TAB_PW[8] = uint[8](64u, 64u, 64u, 64u, 64u, 64u, 128u, 128u);
const uint TAB_PH[8] = uint[8](32u, 64u, 64u, 32u, 64u, 64u, 64u, 128u);
const uint TAB_PPB[8] = uint[8](64u, 128u, 128u, 64u, 128u, 128u, 256u, 512u);

uint familia(uint psm)
{
    switch (psm)
    {
    case 0x02u: return 1u;
    case 0x0Au: return 2u;
    case 0x30u: case 0x31u: return 3u;
    case 0x32u: return 4u;
    case 0x3Au: return 5u;
    case 0x13u: return 6u;
    case 0x14u: return 7u;
    default: return 0u; // C32, C24, P8H, P4HL, P4HH
    }
}

uint anchoDesempaquetado(uint psm) // UnpackedBitWidth
{
    switch (psm)
    {
    case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: return 16u;
    case 0x13u: return 8u;
    case 0x14u: return 4u;
    default: return 32u;
    }
}

uint desplazamientoBits(uint psm) // BitOffset
{
    if (psm == 0x1Bu || psm == 0x24u) return 24u;
    if (psm == 0x2Cu) return 28u;
    return 0u;
}

uint bytesEmpaquetado(uint psm) // sizeof(PackedT)
{
    switch (psm)
    {
    case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: return 2u;
    case 0x13u: case 0x14u: case 0x1Bu: case 0x24u: case 0x2Cu: return 1u;
    default: return 4u;
    }
}

bool esCuatroBits(uint psm) { return psm == 0x14u || psm == 0x24u || psm == 0x2Cu; }
bool esOchoBits(uint psm) { return psm == 0x13u || psm == 0x1Bu; }

// Logaritmos en base 2 del ancho y alto de pagina (todos son potencias de 2): desplazamientos en vez de divisiones
// enteras, que en la GPU son lentas y se hacen en cada lectura o escritura de la VRAM.
const uint TAB_LPW[8] = uint[8](6u, 6u, 6u, 6u, 6u, 6u, 7u, 7u);
const uint TAB_LPH[8] = uint[8](5u, 6u, 6u, 5u, 6u, 6u, 6u, 7u);

// PixelStorageTraits<psm>::Address
uint direccionPixel(uint psm, uint bp, uint bw, uint x, uint y)
{
    uint f = familia(psm);
#if !SFN_TABLAS_ARRAY
    // SFN (17-11): los arreglos constantes indexados con f los ponia el driver en memoria local (lenta; 32 valores por
    // hilo, leidos en cada direccion de color, Z y texel). Los mismos valores, de 4 bits cada uno, en una constante.
    // sfn_gs_alterna_b.txt con "#define SFN_TABLAS_ARRAY 1" vuelve a los arreglos (pruebas).
    uint s = f * 4u;
    uint lpw = (0x77666666u >> s) & 15u, lph = (0x76665665u >> s) & 15u;
    uint ppb = 1u << ((0x98776776u >> s) & 15u), off = ((0xEA865310u >> s) & 15u) * 2048u;
    uint pagina = (bp >> 5u) + (y >> lph) * ((bw * 64u) >> lpw) + (x >> lpw);
    return (pagina << (lpw + lph)) + (bp & 31u) * ppb + tablas[off + ((y & ((1u << lph) - 1u)) << lpw) + (x & ((1u << lpw) - 1u))];
#else
    uint lpw = TAB_LPW[f], lph = TAB_LPH[f];
    uint pagina = (bp >> 5u) + (y >> lph) * ((bw * 64u) >> lpw) + (x >> lpw);
    return (pagina << (lpw + lph)) + (bp & 31u) * TAB_PPB[f] + tablas[TAB_OFF[f] + ((y & ((1u << lph) - 1u)) << lpw) + (x & ((1u << lpw) - 1u))];
#endif
}

// Direccion en bits de un pixel (la parte cara: tablas de pagina). Las funciones *Bits leen y escriben con ella ya
// calculada: asi se calcula una vez por pixel y primitiva aunque se lea y escriba color y Z en varias submuestras.
uint bitsVram(uint psm, uint bp, uint bw, uint x, uint y)
{
    return direccionPixel(psm, bp, bw, x, y) * anchoDesempaquetado(psm) + desplazamientoBits(psm);
}

// PixelStorageTraits<psm>::Read (ReadTextureFast / ReadVram), en la submuestra sub
uint leerBits(uint psm, uint bits, uint sub)
{
    uint tam = bytesEmpaquetado(psm);
    uint dir = (bits / 8u) & (4194304u - tam);
    uint w = vram[(dir >> 2) * uint(ESC2) + sub];
    uint v;
    if (tam == 4u)
        v = w;
    else if (tam == 2u)
        v = (w >> ((dir & 2u) * 8u)) & 0xFFFFu;
    else
        v = (w >> ((dir & 3u) * 8u)) & 0xFFu;
    if (psm == 0x01u || psm == 0x31u)
        return v & 0x00FFFFFFu;
    if (esCuatroBits(psm))
        return (v >> (bits % 8u)) & 0x0Fu;
    return v;
}

uint leerVram(uint psm, uint bp, uint bw, uint x, uint y, uint sub)
{
    return leerBits(psm, bitsVram(psm, bp, bw, x, y), sub);
}

// PixelStorageTraits<psm>::Write, en la submuestra sub. Las escrituras de menos de 32 bits van con operaciones
// atomicas: otro hilo puede estar escribiendo el resto de la palabra (otro pixel).
void escribirBits(uint psm, uint bits, uint sub, uint valor)
{
    uint tam = bytesEmpaquetado(psm);
    uint dir = (bits / 8u) & (4194304u - tam);
    uint i = (dir >> 2) * uint(ESC2) + sub;
    if (tam == 4u)
    {
        if (psm == 0x01u || psm == 0x31u)
        {
#if SFN_RAPIDO
            // SFN (16-11), solo en el dibujo: en un lote cada palabra de un buffer de 24 bits la escribe un unico hilo
            // (su pixel y submuestra), y el byte alto no lo escribe nadie mas en el mismo lote: otro buffer que comparta
            // esa memoria (8H, 4HL/4HH, otro formato) corta el lote (anadirPrim, "bufers"). Una lectura y una escritura
            // normales dan lo mismo que las dos operaciones atomicas y cuestan bastante menos.
            vram[i] = (vram[i] & 0xFF000000u) | (valor & 0x00FFFFFFu);
            return;
#endif
            atomicAnd(vram[i], 0xFF000000u);
            atomicOr(vram[i], valor & 0x00FFFFFFu);
        }
        else
            vram[i] = valor;
        return;
    }
    uint desp, mascara;
    if (tam == 2u)
    {
        desp = (dir & 2u) * 8u;
        mascara = 0xFFFFu;
    }
    else if (esCuatroBits(psm))
    {
        desp = (dir & 3u) * 8u + (bits % 8u);
        mascara = 0x0Fu;
    }
    else
    {
        desp = (dir & 3u) * 8u;
        mascara = 0xFFu;
    }
    atomicAnd(vram[i], ~(mascara << desp));
    atomicOr(vram[i], (valor & mascara) << desp);
}

void escribirVram(uint psm, uint bp, uint bw, uint x, uint y, uint sub, uint valor)
{
    escribirBits(psm, bitsVram(psm, bp, bw, x, y), sub, valor);
}

uint rgba5551a8888(uint c)
{
    return (((c >> 0) & 0x1Fu) << 3) | ((((c >> 5) & 0x1Fu) << 3) << 8) | ((((c >> 10) & 0x1Fu) << 3) << 16) |
           ((((c >> 15) & 0x01u) << 7) << 24);
}

uint rgba8888a5551(uint c)
{
    uint r = (c & 0xFFu) >> 3, g = ((c >> 8) & 0xFFu) >> 3, b = ((c >> 16) & 0xFFu) >> 3, a = ((c >> 24) & 0xFFu) >> 7;
    return r | (g << 5) | (b << 10) | (a << 15);
}

uint saturar8(int v) { return uint(clamp(v, 0, 255)); } // clampU8

// Division con el redondeo de IEEE (la de GLSL puede fallar en el ultimo bit): un paso de Newton sobre el cociente.
float divExacta(float a, float b)
{
    precise float q = a / b;
    precise float r = fma(-b, q, a);
    return fma(r, 1.0 / b, q);
}
)GLSL";

// --------------------------------------------------------------------------------------------------------------
// Dibujo: una "baldosa" de 16x16 pixeles por grupo de trabajo; cada hilo es un pixel y recorre, en orden, las
// primitivas que tocan su baldosa. Asi cada pixel de cada buffer lo escribe siempre el mismo hilo y en orden.
// --------------------------------------------------------------------------------------------------------------
static const char *kSfnGlslDibujo = R"GLSL(
layout(local_size_x = 16, local_size_y = 16) in;
layout(std430, binding = 2) readonly buffer Prims { uint prims[]; };
layout(std430, binding = 3) readonly buffer Cluts { uint cluts[]; };
layout(std430, binding = 4) readonly buffer Baldosas { uvec4 baldosas[]; }; // x, y (en baldosas), inicio, cuenta
layout(std430, binding = 5) readonly buffer Lista { uint lista[]; };
uniform uint uBaldosa;     // lado de la baldosa en pixeles
uniform uint uPrimeraBaldosa; // los lotes de mas de 65535 baldosas van en varios despachos
// Submuestras por lado de cada bloque que sombrea un hilo (ver pixelTriangulo).
#define SOMB (ESC == 4 ? 2 : 1) // solo 1 o 2: los indices de bloque usan desplazamientos
// El test de Z ya se hizo con la misma Z (pasaZAntes): escribirPixel no lo repite.
bool gZComprobada = false;
// Direcciones (en bits) del color y la Z del pixel en curso, calculadas una vez por primitiva y pixel (prepararBits);
// gBitsOk = false: se calculan en cada acceso (lineas y puntos).
bool gBitsOk = false;
uint gBitsFb = 0u, gBitsZ = 0u;

const uint PT = 84u; // uints por primitiva (ver SfnPrim en gs_gpu_backend.cpp)
#if SFN_TANDAS
// SFN (17-11): los datos de las primitivas se leen por tandas de TANDA a la memoria compartida del grupo (todos los hilos
// a la vez) y cada hilo los lee de ahi. Antes cada hilo leia cada dato de la memoria global, una primitiva tras otra,
// esperando cada lectura: con ~37 500 primitivas por fotograma a x3, recorrer las listas era ~2/3 del tiempo de dibujo
// (sin texturas ni escrituras seguia en ~16 de ~24 ms). Mismos datos, mismo orden: mismo resultado.
#ifndef TANDA
#define TANDA 32u // (sfn_gs_extra.txt o sfn_gs_alterna_b.txt pueden poner otra: "#define TANDA 64u")
#endif
shared uint sPrims[TANDA * PT];
uint P(uint b, uint k) { return sPrims[b + k]; }
float PF(uint b, uint k) { return uintBitsToFloat(sPrims[b + k]); }
int PI(uint b, uint k) { return int(sPrims[b + k]); }
#else
uint P(uint b, uint k) { return prims[b + k]; }
float PF(uint b, uint k) { return uintBitsToFloat(prims[b + k]); }
int PI(uint b, uint k) { return int(prims[b + k]); }
#endif

// Vertice k: x, y, z (double), rgba, fog, q, s, t, u, v
const uint V0 = 48u;
float vX(uint b, uint k) { return PF(b, V0 + k * 12u + 0u); }
double vZ(uint b, uint k) { return packDouble2x32(uvec2(P(b, V0 + k * 12u + 2u), P(b, V0 + k * 12u + 3u))); }
uint vRGBA(uint b, uint k) { return P(b, V0 + k * 12u + 4u); }
uint vFog(uint b, uint k) { return P(b, V0 + k * 12u + 5u); }
float vQ(uint b, uint k) { return PF(b, V0 + k * 12u + 6u); }
float vS(uint b, uint k) { return PF(b, V0 + k * 12u + 7u); }
float vT(uint b, uint k) { return PF(b, V0 + k * 12u + 8u); }
uint vU(uint b, uint k) { return P(b, V0 + k * 12u + 9u); }
uint vV(uint b, uint k) { return P(b, V0 + k * 12u + 10u); }

// Datos de la textura de la primitiva en curso: muestrear los carga una vez y los usan todas las lecturas de texel (antes
// cada texel del filtro bilineal volvia a leer unos 10 valores de la primitiva).
uint gTexa, gClutInfo, gRanura, gCl, gCh, gPsm, gTbp, gTbw;
int gTw, gTh;
void cargarTextura(uint b)
{
    gTexa = P(b, 25u); gClutInfo = P(b, 24u); gRanura = P(b, 28u) * 512u; gCl = P(b, 26u); gCh = P(b, 27u);
    gTw = PI(b, 21u); gTh = PI(b, 22u); gPsm = P(b, 20u); gTbp = P(b, 18u); gTbw = P(b, 19u);
}

// applyTexa
uint aplicarTexa(uint b, uint psm, uint texel)
{
    if (psm == 0x00u)
        return texel;
    uint texa = gTexa;
    uint ta0 = texa & 0xFFu, aem = (texa >> 8) & 0xFFu, ta1 = (texa >> 16) & 0xFFu;
    bool ceroRgb = (texel & 0x00FFFFFFu) == 0u;
    uint a = (texel >> 24) & 0xFFu;
    if (psm == 0x01u)
        a = (aem != 0u && ceroRgb) ? 0u : ta0;
    else if (psm == 0x02u || psm == 0x0Au)
        a = ((a & 0x80u) != 0u) ? ta1 : ((aem != 0u && ceroRgb) ? 0u : ta0);
    return (texel & 0x00FFFFFFu) | (a << 24);
}

// LookupCLUT (con la paleta copiada para esta primitiva)
uint buscarClut(uint b, uint indice, uint psmFuente)
{
    uint c = gClutInfo;
    uint cpsm = c & 0xFFu, csm = (c >> 8) & 0xFFu, csa = (c >> 16) & 0xFFu;
    uint ranura = gRanura;
    bool diecis = cpsm == 0x02u || cpsm == 0x0Au;
    uint base = (csa & (diecis ? 0x1Fu : 0x0Fu)) << 4u;
    uint fuente = esCuatroBits(psmFuente) ? (indice & 0x0Fu) : indice;
    uint ci = (base + fuente) & (diecis ? 0x1FFu : 0x0FFu);
    if (!diecis && csm == 0u && esOchoBits(psmFuente))
        ci = min((fuente & 0xF0u) + base, 240u) + (fuente & 0x0Fu);
#if SFN_RAPIDO
    // Copia empaquetada de la paleta (kSfnGlslClut): ranura / 2 porque gRanura va en casillas de 512. Con 32 bits, ci < 256.
    if (cpsm == 0x00u)
        return aplicarTexa(b, cpsm, cluts[2048u * 512u + (ranura >> 1) + ci]);
    if (cpsm == 0x01u)
        return aplicarTexa(b, cpsm, cluts[2048u * 512u + (ranura >> 1) + ci] & 0x00FFFFFFu);
#endif
    if (cpsm == 0x00u)
        return aplicarTexa(b, cpsm, cluts[ranura + ci] | (cluts[ranura + ci + 256u] << 16));
    if (cpsm == 0x01u)
        return aplicarTexa(b, cpsm, (cluts[ranura + ci] | (cluts[ranura + ci + 256u] << 16)) & 0x00FFFFFFu);
    if (diecis)
        return aplicarTexa(b, cpsm, rgba5551a8888(cluts[ranura + ci]));
    return 0xFFFF00FFu;
}

// wrapTextureCoordinate
int envolver(int c, int tam, uint modo, uint mn, uint mx)
{
    if (modo == 0u) return int(uint(c) & uint(tam - 1));
    if (modo == 1u) return clamp(c, 0, tam - 1);
    if (modo == 2u) return min(max(c, int(mn)), int(mx));
    return int((uint(c) & mn) | mx);
}

// samplePoint de SampleTextureT (en la submuestra sub)
uint texelEn(uint b, int su, int sv, uint sub)
{
    uint cl = gCl, ch = gCh; // CLAMP (64 bits)
    int tw = gTw, th = gTh;
    uint modoU = cl & 3u, modoV = (cl >> 2) & 3u;
    uint minU = (cl >> 4) & 0x3FFu, maxU = (cl >> 14) & 0x3FFu;
    uint minV = (cl >> 24) | ((ch & 0x3u) << 8);
    uint maxV = (ch >> 2) & 0x3FFu;
    su = envolver(su, tw, modoU, minU, maxU);
    sv = envolver(sv, th, modoV, minV, maxV);
    uint psm = gPsm;
    uint v = leerVram(psm, gTbp, gTbw, uint(su), uint(sv), sub);
    if (psm == 0x00u || psm == 0x30u || psm == 0x01u || psm == 0x31u)
        return aplicarTexa(b, psm, v);
    if (psm == 0x02u || psm == 0x0Au || psm == 0x32u || psm == 0x3Au)
        return aplicarTexa(b, psm, rgba5551a8888(v & 0xFFFFu));
    if (esCuatroBits(psm) || esOchoBits(psm))
        return buscarClut(b, v & 0xFFu, psm);
    return 0xFFFF00FFu;
}

// Texel de la rejilla de submuestras (g, h en unidades de 1/ESC de texel).
// Division hacia abajo; con k potencia de 2 (x2, x4), un desplazamiento (que redondea hacia abajo tambien con negativos).
int divAbajo(int a, int k) { return (k & (k - 1)) == 0 ? a >> findLSB(k) : (a >= 0 ? a / k : -((-a + k - 1) / k)); }
uint texelRejilla(uint b, int g, int h, int k)
{
    int u = g, v = h;
    uint sub = 0u;
    if (k > 1) // en la rejilla normal (k = 1), sin divisiones
    {
        u = divAbajo(g, k);
        v = divAbajo(h, k);
        sub = uint(h - v * k) * uint(ESC) + uint(g - u * k);
    }
    return texelEn(b, u, v, sub);
}

// lerpChannel / sfnLerpTexel
uint mezclaCanal(uint c00, uint c10, uint c01, uint c11, float fx, float fy)
{
    precise float arriba = fma(float(c10) - float(c00), fx, float(c00));
    precise float abajo = fma(float(c11) - float(c01), fx, float(c01));
    precise float v = fma(abajo - arriba, fy, arriba);
    int i = int(v);
    precise float frac = v - float(i);
    if (frac >= 0.5) ++i;
    else if (frac <= -0.5) --i;
    return saturar8(i);
}

// SFN (8-11): letra del texto en alta resolucion (ver cargarTextoHd en gs_gpu_backend.cpp). Cobertura 0-255 de la
// letra g en una rejilla de uHdLado x uHdLado (20 texeles del juego); se pasa a indice de paleta 0-15 (como los glifos
// del juego) y se mezclan los dos colores de paleta vecinos.
layout(std430, binding = 7) readonly buffer TextoHd { uint textoHd[]; };
uniform uint uHdLado;
float coberturaHd(uint g, int x, int y)
{
    int L = int(uHdLado);
    if (x < 0 || y < 0 || x >= L || y >= L)
        return 0.0;
    uint i = g * uHdLado * uHdLado + uint(y) * uHdLado + uint(x);
    return float((textoHd[i >> 2] >> ((i & 3u) * 8u)) & 0xFFu);
}
uint texelHd(uint b, uint g, float lx, float ly)
{
    float k = float(uHdLado) / 20.0;
    float x = lx * k - 0.5, y = ly * k - 0.5;
    int ix = int(floor(x)), iy = int(floor(y));
    float fx = x - float(ix), fy = y - float(iy);
    float c = mix(mix(coberturaHd(g, ix, iy), coberturaHd(g, ix + 1, iy), fx),
                  mix(coberturaHd(g, ix, iy + 1), coberturaHd(g, ix + 1, iy + 1), fx), fy);
    float nivel = c * (15.0 / 255.0);
    uint i0 = uint(floor(nivel));
    uint i1 = min(i0 + 1u, 15u);
    float f = nivel - float(i0);
    uint c0 = buscarClut(b, i0, gPsm), c1 = buscarClut(b, i1, gPsm);
    uint r = 0u;
    for (uint s = 0u; s < 32u; s += 8u)
    {
        float a0 = float((c0 >> s) & 0xFFu), a1 = float((c1 >> s) & 0xFFu);
        r |= uint(clamp(round(mix(a0, a1, f)), 0.0, 255.0)) << s;
    }
    return r;
}

// SFN (20-11): texturas mejoradas (opcion "texturas", ver marcarTexturaHd en gs_gpu_backend.cpp). La CPU reconoce la
// textura de la primitiva (hash de lo subido + hash de la paleta) y, si el paquete textures_hd\ tiene su version 4 veces
// mas grande ya cargada en texHd, pone en P(b, 47) la ranura + 1 y el nivel de detalle (bits 28-31: 0 = x4, 1 = x2,
// 2 = x1). Cada ranura de texHdTabla: inicio en texHd (uints), ancho y alto del nivel 0. Texeles RGBA de 8 bits con el
// alfa ya en la escala del GS (0-0x80). Mismo filtro bilineal y redondeo que el texel normal; REPEAT y CLAMP del juego.
layout(std430, binding = 8) readonly buffer TexHd { uint texHd[]; };
layout(std430, binding = 9) readonly buffer TexHdTabla { uint texHdTabla[]; };
uint texelTexHd(uint b, uint thd, float tu, float tv)
{
    uint ranura = (thd & 0x07FFFFFFu) - 1u, nivel = (thd >> 28) & 3u, modoAlfa = thd >> 30;
    uint w0 = texHdTabla[ranura * 4u + 1u], h0 = texHdTabla[ranura * 4u + 2u];
    uint o = texHdTabla[ranura * 4u];
    for (uint i = 0u; i < nivel; ++i)
        o += (w0 >> i) * (h0 >> i);
    int W = int(w0 >> nivel), H = int(h0 >> nivel);
    precise float x = tu * (float(W) / float(gTw)) - 0.5, y = tv * (float(H) / float(gTh)) - 0.5;
    int x0 = int(floor(x)), y0 = int(floor(y));
    precise float fx = x - float(x0), fy = y - float(y0);
    uint modoU = gCl & 3u, modoV = (gCl >> 2) & 3u;
    // Alfa (bits 30-31 de thd): 1 = 24 bits, sale de TEXA (AEM: negro = transparente); 2 = 16 bits, el PNG lleva 0 (color
    // 0000), 0x40 (bit 15 apagado) o 0x80 (encendido) y se convierte con TEXA por tramos (como en aplicarTexa).
    uint texa = P(b, 25u);
    uint ta0 = texa & 0xFFu, ta1 = (texa >> 16) & 0xFFu;
    bool aem = ((texa >> 8) & 0xFFu) != 0u;
    uint c0 = 0u, c1 = 0u, c2 = 0u, c3 = 0u;
#pragma optionNV(unroll none)
    for (int i = 0; i < 4; ++i)
    {
        int xi = x0 + (i & 1), yi = y0 + (i >> 1);
        xi = modoU == 0u ? (xi & (W - 1)) : clamp(xi, 0, W - 1);
        yi = modoV == 0u ? (yi & (H - 1)) : clamp(yi, 0, H - 1);
        uint t = texHd[o + uint(yi) * uint(W) + uint(xi)];
        // 20-11: el PNG rellena el color bajo el alfa 0 con el de sus vecinos (sin halos cuando AEM lo hace transparente).
        // Sin AEM ese texel es negro opaco en el juego: el color se lleva hacia el negro segun el alfa del PNG (logo de
        // SEGA: el relleno salia por toda la pantalla).
        uint aPng = min(t >> 24, 0x80u), tope = modoAlfa == 1u ? 0x80u : 0x40u;
        if (modoAlfa != 0u && !aem && aPng < tope)
            t = (((t & 0xFFu) * aPng / tope)) | ((((t >> 8) & 0xFFu) * aPng / tope) << 8) |
                ((((t >> 16) & 0xFFu) * aPng / tope) << 16) | (t & 0xFF000000u);
        if (modoAlfa == 1u)
            t = (t & 0x00FFFFFFu) | ((aem && (t >> 24) < 0x40u) ? 0u : ta0 << 24);
        else if (modoAlfa == 2u)
        {
            uint a = min(t >> 24, 0x80u), lo = aem ? 0u : ta0;
            uint na = a <= 0x40u ? (lo * (0x40u - a) + ta0 * a + 0x20u) / 0x40u : (ta0 * (0x80u - a) + ta1 * (a - 0x40u) + 0x20u) / 0x40u;
            t = (t & 0x00FFFFFFu) | (na << 24);
        }
        if (i == 0) c0 = t;
        else if (i == 1) c1 = t;
        else if (i == 2) c2 = t;
        else c3 = t;
    }
    uint r = mezclaCanal(c0 & 0xFFu, c1 & 0xFFu, c2 & 0xFFu, c3 & 0xFFu, fx, fy);
    uint g = mezclaCanal((c0 >> 8) & 0xFFu, (c1 >> 8) & 0xFFu, (c2 >> 8) & 0xFFu, (c3 >> 8) & 0xFFu, fx, fy);
    uint bb = mezclaCanal((c0 >> 16) & 0xFFu, (c1 >> 16) & 0xFFu, (c2 >> 16) & 0xFFu, (c3 >> 16) & 0xFFu, fx, fy);
    uint a = mezclaCanal(c0 >> 24, c1 >> 24, c2 >> 24, c3 >> 24, fx, fy);
    if ((thd & (1u << 27)) != 0u) // diagnostico (sfn_texturas_tinte.txt)
        r = min(255u, r + 96u);
    return r | (g << 8) | (bb << 16) | (a << 24);
}

// SampleTexture / SampleTextureT
uint muestrear(uint b, float s, float t, float q, uint u, uint v)
{
    cargarTextura(b);
#if SFN_EXP == 1
    return 0x80808080u;
#endif
    uint fl = P(b, 0u);
    precise float tu, tv;
    if ((fl & (1u << 8)) != 0u) // fst
    {
        tu = float(u) / 16.0;
        tv = float(v) / 16.0;
    }
    else
    {
        precise float invQ = divExacta(1.0, (abs(q) > 1.0e-8) ? q : 1.0);
        tu = s * invQ * float(gTw);
        tv = t * invQ * float(gTh);
    }
    uint hd = P(b, 44u);
    if (hd != 0u)
        return texelHd(b, hd - 1u, tu - PF(b, 45u), tv - PF(b, 46u));
    uint thd = P(b, 47u);
    if (thd != 0u)
        return texelTexHd(b, thd, tu, tv);
    // Textura que el juego dibujo (bit 11, resolucion interna > 1): se lee en su rejilla de submuestras, k = ESC veces
    // mas fina. Las demas (subidas) tienen todas las copias iguales y se leen como siempre (k = 1).
    // Cada lectura de texel esta en un solo sitio del codigo: el compilador lo copia en cada llamada y, si no, tarda
    // mas de un minuto en compilar.
    int k = (ESC > 1 && (fl & (1u << 11)) != 0u) ? ESC : 1;
    if ((fl & (1u << 10)) == 0u) // sin filtro
    {
        uint sub = 0u;
        if (k > 1)
        {
            uint sx = uint(clamp(int((tu - floor(tu)) * float(k)), 0, k - 1));
            uint sy = uint(clamp(int((tv - floor(tv)) * float(k)), 0, k - 1));
            sub = sy * uint(ESC) + sx;
        }
        return texelEn(b, int(tu), int(tv), sub);
    }
    precise float su = tu * float(k) - 0.5, sv = tv * float(k) - 0.5;
    int g0 = int(floor(su)), h0 = int(floor(sv));
    precise float fx = su - float(g0), fy = sv - float(h0);
    uint c[4];
#if !SFN_TABLAS_ARRAY
    // SFN (17-11): sin arreglo indexado en el bucle (iba a memoria local): cuatro variables y una sola llamada en el bucle.
    uint c0 = 0u, c1 = 0u, c2 = 0u, c3 = 0u;
#pragma optionNV(unroll none)
    for (int i = 0; i < 4; ++i)
    {
        uint t = texelRejilla(b, g0 + (i & 1), h0 + (i >> 1), k);
        if (i == 0) c0 = t;
        else if (i == 1) c1 = t;
        else if (i == 2) c2 = t;
        else c3 = t;
    }
    c = uint[4](c0, c1, c2, c3);
#else
#pragma optionNV(unroll none)
    for (int i = 0; i < 4; ++i)
        c[i] = texelRejilla(b, g0 + (i & 1), h0 + (i >> 1), k);
#endif
    uint r = mezclaCanal(c[0] & 0xFFu, c[1] & 0xFFu, c[2] & 0xFFu, c[3] & 0xFFu, fx, fy);
    uint g = mezclaCanal((c[0] >> 8) & 0xFFu, (c[1] >> 8) & 0xFFu, (c[2] >> 8) & 0xFFu, (c[3] >> 8) & 0xFFu, fx, fy);
    uint bb = mezclaCanal((c[0] >> 16) & 0xFFu, (c[1] >> 16) & 0xFFu, (c[2] >> 16) & 0xFFu, (c[3] >> 16) & 0xFFu, fx, fy);
    uint a = mezclaCanal(c[0] >> 24, c[1] >> 24, c[2] >> 24, c[3] >> 24, fx, fy);
    return r | (g << 8) | (bb << 16) | (a << 24);
}

// combineTexture: color del vertice (vc) con el texel (tc)
uvec4 combinar(uint b, uvec4 vc, uint texel)
{
    uint tcfx = P(b, 23u);
    bool alfaTex = (tcfx & 0xFFu) != 0u;
    uint tfx = (tcfx >> 8) & 0xFFu;
    uvec4 tc = uvec4(texel & 0xFFu, (texel >> 8) & 0xFFu, (texel >> 16) & 0xFFu, texel >> 24);
    uvec4 o = uvec4(tc.rgb, alfaTex ? tc.a : vc.a);
    if (tfx == 0u)
    {
        o.r = saturar8(int((tc.r * vc.r) >> 7)); o.g = saturar8(int((tc.g * vc.g) >> 7)); o.b = saturar8(int((tc.b * vc.b) >> 7));
        o.a = alfaTex ? saturar8(int((tc.a * vc.a) >> 7)) : vc.a;
    }
    else if (tfx == 2u)
    {
        o.r = saturar8(int(((tc.r * vc.r) >> 7) + vc.a)); o.g = saturar8(int(((tc.g * vc.g) >> 7) + vc.a)); o.b = saturar8(int(((tc.b * vc.b) >> 7) + vc.a));
        o.a = alfaTex ? saturar8(int(tc.a + vc.a)) : vc.a;
    }
    else if (tfx == 3u)
    {
        o.r = saturar8(int(((tc.r * vc.r) >> 7) + vc.a)); o.g = saturar8(int(((tc.g * vc.g) >> 7) + vc.a)); o.b = saturar8(int(((tc.b * vc.b) >> 7) + vc.a));
    }
    return o;
}

bool pasaTestAlfa(uint test, uint a) // passesAlphaTest
{
    if ((test & 1u) == 0u) return true;
    uint atst = (test >> 1) & 7u, aref = (test >> 4) & 0xFFu;
    switch (atst)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return a < aref;
    case 3u: return a <= aref;
    case 4u: return a == aref;
    case 5u: return a >= aref;
    case 6u: return a > aref;
    default: return a != aref;
    }
}

uint bitsPorPixel(uint psm) // bitsPerPixel
{
    switch (psm)
    {
    case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: return 16u;
    case 0x13u: case 0x1Bu: return 8u;
    case 0x14u: case 0x24u: case 0x2Cu: return 4u;
    default: return 32u;
    }
}

int elegir(uint sel, int cs, int cd) { return sel == 0u ? cs : (sel == 1u ? cd : 0); }

// WritePixel / WritePixelT (submuestra sub del pixel x, y)
void escribirPixel(uint b, int x, int y, uint sub, uint z, uint r, uint g, uint bl, uint a, uint fog)
{
#if SFN_EXP == 2
    if (x >= 0) return;
#endif
    if (x < PI(b, 8u) || x > PI(b, 9u) || y < PI(b, 10u) || y > PI(b, 11u))
        return;
    uint fl = P(b, 0u);
    if ((fl & (1u << 6)) != 0u) // fge
    {
        uint fc = P(b, 17u), inv = 255u - fog;
        r = (((fog * r) >> 8) + ((inv * (fc & 0xFFu)) >> 8)) & 0xFFu;
        g = (((fog * g) >> 8) + ((inv * ((fc >> 8) & 0xFFu)) >> 8)) & 0xFFu;
        bl = (((fog * bl) >> 8) + ((inv * ((fc >> 16) & 0xFFu)) >> 8)) & 0xFFu;
    }
    uint fbp = P(b, 1u), fbw = P(b, 2u), fpsm = P(b, 3u), fbmsk = P(b, 4u);
    uint zbp = P(b, 5u), zpsm = P(b, 6u);
    uint bitsFb = gBitsOk ? gBitsFb : bitsVram(fpsm, fbp, fbw, uint(x), uint(y));
    uint bitsZ = gBitsOk ? gBitsZ : bitsVram(zpsm, zbp, fbw, uint(x), uint(y));
    uint test = P(b, 12u);

    // classifyAlphaTest
    bool wRgb = true, wAlfa = true, wZ = true;
    if (!pasaTestAlfa(test, a))
    {
        uint afail = (test >> 12) & 3u;
        if (afail == 1u) { wZ = false; }
        else if (afail == 2u) { wRgb = false; wAlfa = false; }
        else if (afail == 3u) { wZ = false; if (fpsm == 0x00u) wAlfa = false; }
        else { wRgb = false; wAlfa = false; wZ = false; }
    }
    bool escribeFb = wRgb || wAlfa;
    if (!escribeFb && !wZ)
        return;

    uint ztest = (test >> 17) & 3u;
    bool abe = (fl & (1u << 7)) != 0u;
    bool conservaAlfa = wRgb && !wAlfa && fpsm == 0x00u;
    bool date = ((test >> 14) & 1u) != 0u;
    bool dateLee = date && (fpsm == 0x00u || fpsm == 0x02u || fpsm == 0x0Au);
    bool leeFb = dateLee || (escribeFb && (fbmsk != 0u || abe || conservaAlfa));

    uint crudo = 0u, fbrgba = 0u;
    if (leeFb)
    {
        crudo = leerBits(fpsm, bitsFb, sub);
        fbrgba = crudo;
        if (bitsPorPixel(fpsm) == 16u) fbrgba = rgba5551a8888(crudo);
        else if (fpsm == 0x01u) fbrgba |= 0x80000000u;
    }
    if (date) // passesDestinationAlphaTest
    {
        bool datm = ((test >> 15) & 1u) != 0u;
        if (fpsm == 0x00u && (((crudo >> 31) & 1u) != 0u) != datm) return;
        if ((fpsm == 0x02u || fpsm == 0x0Au) && (((crudo >> 15) & 1u) != 0u) != datm) return;
    }

    if (ztest == 0u) return;
    if (ztest >= 2u && !gZComprobada)
    {
        uint guardado = leerBits(zpsm, bitsZ, sub);
        if (ztest == 2u ? !(z >= guardado) : !(z > guardado)) return;
    }

    if (escribeFb)
    {
        if (abe)
        {
            int dr = int(fbrgba & 0xFFu), dg = int((fbrgba >> 8) & 0xFFu), db = int((fbrgba >> 16) & 0xFFu), da = int(fbrgba >> 24);
            if (!((fl & (1u << 9)) != 0u && (a & 0x80u) == 0u)) // PABE
            {
                uint al = P(b, 14u);
                uint as_ = al & 3u, bs = (al >> 2) & 3u, cs = (al >> 4) & 3u, ds = (al >> 6) & 3u;
                int fix = int(P(b, 15u) & 0xFFu);
                int ca = cs == 0u ? int(a) : (cs == 1u ? da : fix);
                int ri = int(r), gi = int(g), bi = int(bl);
                r = saturar8(((elegir(as_, ri, dr) - elegir(bs, ri, dr)) * ca >> 7) + elegir(ds, ri, dr));
                g = saturar8(((elegir(as_, gi, dg) - elegir(bs, gi, dg)) * ca >> 7) + elegir(ds, gi, dg));
                bl = saturar8(((elegir(as_, bi, db) - elegir(bs, bi, db)) * ca >> 7) + elegir(ds, bi, db));
            }
        }
        if (wAlfa && (P(b, 16u) & 1u) != 0u && fpsm != 0x01u)
            a |= 0x80u;
        uint pixel = r | (g << 8) | (bl << 16) | (a << 24);
        if (fbmsk != 0u) pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
        if (conservaAlfa) pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        if (bitsPorPixel(fpsm) == 16u) pixel = rgba8888a5551(pixel);
        escribirBits(fpsm, bitsFb, sub, pixel);
    }
    if (wZ && P(b, 7u) == 0u)
        escribirBits(zpsm, bitsZ, sub, z);
}

uvec4 rgbaDe(uint c) { return uvec4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24); }

// Test de profundidad (y recorte) adelantado: si no pasa, escribirPixel no escribiria nada (ni color ni Z) pasara lo
// que pasara con la textura y el alfa, asi que no se lee la textura. escribirPixel lo repite igual.
#if SFN_RAPIDO
// SFN (16-11): cada hilo dibuja siempre el mismo pixel (x, y) y casi todas las primitivas de un lote usan los mismos
// buffers: la direccion (tablas de pagina) se guarda por buffer y solo se recalcula si cambia formato, base o ancho.
uint gCachFp = 0xFFFFFFFFu, gCachFb = 0u, gCachFw = 0u, gCachF = 0u;
uint gCachZp = 0xFFFFFFFFu, gCachZb = 0u, gCachZw = 0u, gCachZ = 0u;
#endif
void prepararBits(uint b, int x, int y)
{
#if SFN_RAPIDO
    uint fp = P(b, 3u), fb = P(b, 1u), zp = P(b, 6u), zb = P(b, 5u), w = P(b, 2u);
    if (fp != gCachFp || fb != gCachFb || w != gCachFw)
    {
        gCachFp = fp; gCachFb = fb; gCachFw = w;
        gCachF = bitsVram(fp, fb, w, uint(x), uint(y));
    }
    if (zp != gCachZp || zb != gCachZb || w != gCachZw)
    {
        gCachZp = zp; gCachZb = zb; gCachZw = w;
        gCachZ = bitsVram(zp, zb, w, uint(x), uint(y));
    }
    gBitsFb = gCachF;
    gBitsZ = gCachZ;
#else
    gBitsFb = bitsVram(P(b, 3u), P(b, 1u), P(b, 2u), uint(x), uint(y));
    gBitsZ = bitsVram(P(b, 6u), P(b, 5u), P(b, 2u), uint(x), uint(y));
#endif
    gBitsOk = true;
}

bool pasaZAntes(uint b, int x, int y, uint sub, uint z)
{
    if (x < PI(b, 8u) || x > PI(b, 9u) || y < PI(b, 10u) || y > PI(b, 11u))
        return false;
    uint ztest = (P(b, 12u) >> 17) & 3u;
    if (ztest == 0u)
        return false;
    if (ztest >= 2u)
    {
        uint guardado = leerBits(P(b, 6u), gBitsOk ? gBitsZ : bitsVram(P(b, 6u), P(b, 5u), P(b, 2u), uint(x), uint(y)), sub);
        if (ztest == 2u ? !(z >= guardado) : !(z > guardado))
            return false;
    }
    return true;
}

// Sombreado por bloques: a x4, cada hilo lleva un bloque de SOMB x SOMB submuestras de un mismo pixel. La cobertura y
// la Z se calculan en cada submuestra (bordes a x4); el color y la textura, una vez por bloque (las texturas de la
// PS2 tienen poco detalle: a x4 no se nota y ahorra tres de cada cuatro lecturas). Con SOMB = 1, como siempre.

// SFN (17-11): componente k de un uvec4 sin indexarlo (con indice variable el driver lo pasaba a memoria local).
#if !SFN_TABLAS_ARRAY
uvec4 ponerZ(uvec4 v, int k, uint z) { return k == 0 ? uvec4(z, v.yzw) : (k == 1 ? uvec4(v.x, z, v.zw) : (k == 2 ? uvec4(v.xy, z, v.w) : uvec4(v.xyz, z))); }
uint tomarZ(uvec4 v, int k) { return k == 0 ? v.x : (k == 1 ? v.y : (k == 2 ? v.z : v.w)); }
#else
uvec4 ponerZ(uvec4 v, int k, uint z) { v[k] = z; return v; }
uint tomarZ(uvec4 v, int k) { return v[k]; }
#endif

// SFN (27-12, haces de luz del bosque): a que triangulo le toca una submuestra que cae justo en la arista que comparte con
// otro. El margen eps la daba a los dos, y en lo translucido se sumaba dos veces: filas de puntos claros. Aqui la arista
// i-j se evalua siempre en el mismo orden de vertices, asi que los dos triangulos ven el mismo numero con signo
// contrario y la submuestra es de uno solo, sin huecos ni dobles (el cero exacto se reparte por el sentido).
bool ladoDentro(float xi, float yi, float xj, float yj, float px, float py, float giro)
{
    bool orden = xi < xj || (xi == xj && yi < yj);
    precise float e = orden ? (yi - yj) * (px - xj) + (xj - xi) * (py - yj) : (yj - yi) * (px - xi) + (xi - xj) * (py - yi);
    float s = orden ? giro : -giro;
    return e * s > 0.0 || (e == 0.0 && s > 0.0);
}

// DrawTriangle (cuerpo del bucle por pixel), en el bloque de submuestras que empieza en sx0, sy0
void pixelTriangulo(uint b, int x, int y, int sx0, int sy0)
{
    float fx0 = PF(b, 33u), fy0 = PF(b, 34u), fx1 = PF(b, 35u), fy1 = PF(b, 36u), fx2 = PF(b, 37u), fy2 = PF(b, 38u);
    float winding = PF(b, 39u), invAbs = PF(b, 40u);
    const float eps = 1.0e-4;
    bool justa = ESC > 1 && (P(b, 0u) & (1u << 14)) != 0u; // translucido: cada submuestra, de un solo triangulo
    uint mascara = 0u;
    uvec4 zs = uvec4(0u);
    float w0 = 0.0, w1 = 0.0, w2 = 0.0;
    for (int k = 0; k < SOMB * SOMB; ++k)
    {
        int sx = sx0 + (k & (SOMB - 1)), sy = sy0 + (k >> (SOMB - 1));
        precise float px = float(x) + (float(sx) + 0.5) / float(ESC), py = float(y) + (float(sy) + 0.5) / float(ESC);
        precise float a0 = (fma(fy1 - fy2, px - fx2, (fx2 - fx1) * (py - fy2)) * winding) * invAbs;
        precise float a1 = (fma(fy2 - fy0, px - fx2, (fx0 - fx2) * (py - fy2)) * winding) * invAbs;
        precise float a2 = 1.0 - a0 - a1;
        float am = min(min(a0, a1), a2);
        if (am < -eps)
            continue;
        // Solo al borde de la arista (dentro del margen) hace falta la cuenta exacta: hacerla en todas costaba un 25 % de fps.
        if (justa && am < eps && !(ladoDentro(fx1, fy1, fx2, fy2, px, py, winding) && ladoDentro(fx2, fy2, fx0, fy0, px, py, winding) &&
                                   ladoDentro(fx0, fy0, fx1, fy1, px, py, winding)))
            continue;
        if (!gBitsOk)
            prepararBits(b, x, y); // primera submuestra cubierta: direcciones de color y Z de este pixel
        uint zi;
        if (ESC == 1)
        {
            precise double zd = fma(vZ(b, 2u), double(a2), fma(vZ(b, 0u), double(a0), vZ(b, 1u) * double(a1)));
            zi = uint(zd + 0.5lf);
        }
        else
        {
            // A resolucion interna no hace falta el resultado exacto de la CPU: la Z en precision simple (la doble va
            // unas 64 veces mas lenta en las GeForce). Cada vertice lleva tambien su Z en float (posicion 11).
            float z0 = PF(b, V0 + 11u), z1 = PF(b, V0 + 23u), z2 = PF(b, V0 + 35u);
            zi = uint(max(fma(z2, a2, fma(z0, a0, z1 * a1)), 0.0) + 0.5);
        }
        if (!pasaZAntes(b, x, y, uint(sy * ESC + sx), zi))
            continue;
        zs = ponerZ(zs, k, zi);
        if (mascara == 0u) // el color se toma en la primera submuestra cubierta (dentro del triangulo)
        {
            w0 = a0;
            w1 = a1;
            w2 = a2;
        }
        mascara |= 1u << uint(k);
    }
    if (mascara == 0u)
        return;
    uint fl = P(b, 0u);
    uvec4 c0 = rgbaDe(vRGBA(b, 0u)), c1 = rgbaDe(vRGBA(b, 1u)), c2 = rgbaDe(vRGBA(b, 2u));
    uvec4 col;
    if ((fl & (1u << 4)) != 0u) // iip
    {
        for (int k = 0; k < 4; ++k)
        {
            if (c0[k] == c1[k] && c1[k] == c2[k])
                col[k] = c0[k];
            else
            {
                precise float v = fma(float(c2[k]), w2, fma(float(c0[k]), w0, float(c1[k]) * w1));
                col[k] = saturar8(int(v));
            }
        }
    }
    else
        col = c2;
    if ((fl & (1u << 5)) != 0u) // tme
    {
        float is_ = 0.0, it = 0.0, iq = 1.0;
        uint iu = 0u, iv = 0u;
        if ((fl & (1u << 8)) != 0u)
        {
            precise float fu = fma(float(vU(b, 2u)), w2, fma(float(vU(b, 0u)), w0, float(vU(b, 1u)) * w1));
            precise float fv = fma(float(vV(b, 2u)), w2, fma(float(vV(b, 0u)), w0, float(vV(b, 1u)) * w1));
            iu = uint(int(fu)) & 0xFFFFu;
            iv = uint(int(fv)) & 0xFFFFu;
        }
        else
        {
            is_ = fma(vS(b, 2u), w2, fma(vS(b, 0u), w0, vS(b, 1u) * w1));
            it = fma(vT(b, 2u), w2, fma(vT(b, 0u), w0, vT(b, 1u) * w1));
            iq = fma(vQ(b, 2u), w2, fma(vQ(b, 0u), w0, vQ(b, 1u) * w1));
        }
        col = combinar(b, col, muestrear(b, is_, it, iq, iu, iv));
    }
    uint f0 = vFog(b, 0u), f1 = vFog(b, 1u), f2 = vFog(b, 2u);
    uint fog = f0;
    if (!(f0 == f1 && f1 == f2))
    {
        precise float fv = fma(float(f2), w2, fma(float(f0), w0, float(f1) * w1));
        fog = saturar8(int(fv));
    }
    gZComprobada = true;
    for (int k = 0; k < SOMB * SOMB; ++k)
        if ((mascara & (1u << uint(k))) != 0u)
            escribirPixel(b, x, y, uint((sy0 + (k >> (SOMB - 1))) * ESC + sx0 + (k & (SOMB - 1))), tomarZ(zs, k), col.r, col.g, col.b, col.a, fog);
    gZComprobada = false;
}

// DrawSprite (cuerpo del bucle por pixel), en el bloque de submuestras que empieza en sx0, sy0 (textura en su centro)
void pixelSprite(uint b, int x, int y, int sx0, int sy0)
{
    uint fl = P(b, 0u);
    uint z1 = P(b, 41u);
    prepararBits(b, x, y);
    uint mascara = 0u;
    for (int k = 0; k < SOMB * SOMB; ++k)
        if (pasaZAntes(b, x, y, uint((sy0 + (k >> (SOMB - 1))) * ESC + sx0 + (k & (SOMB - 1))), z1))
            mascara |= 1u << uint(k);
    if (mascara == 0u)
        return;
    uvec4 col = rgbaDe(P(b, 42u));
    uint fog = P(b, 43u);
    if ((fl & (1u << 5)) != 0u)
    {
        int ux0 = PI(b, 33u), uy0 = PI(b, 34u);
        float sw = PF(b, 35u), sh = PF(b, 36u);
        float u0f = PF(b, 37u), v0f = PF(b, 38u), u1f = PF(b, 39u), v1f = PF(b, 40u);
        precise float ty = divExacta(float(y - uy0) + (float(sy0) + 0.5 * float(SOMB)) / float(ESC), sh);
        precise float tvf = fma(v1f - v0f, ty, v0f);
        precise float tx = divExacta(float(x - ux0) + (float(sx0) + 0.5 * float(SOMB)) / float(ESC), sw);
        precise float tuf = fma(u1f - u0f, tx, u0f);
        // SFN (27-12, sfnSpriteCentros): el filtro no pasa de los texeles del rectangulo (la lamina tiene otros dibujos al lado).
        if (ESC > 1 && (fl & (3u << 12)) != 0u)
        {
            // En las laminas grandes mejoradas el borde de cada dibujo trae un resto del vecino (raya sobre el anillo de las
            // armas): no se leen los tres cuartos de texel de fuera. Los retratos (piezas de 64x64 cortadas exactas) se leen enteros.
            uint thd = P(b, 47u);
            float m = 0.5;
            if (thd != 0u)
                m = (PI(b, 21u) > 64 || PI(b, 22u) > 64) ? 0.75 : 0.125 * float(1u << ((thd >> 28) & 3u));
            if ((fl & (1u << 12)) != 0u)
                tuf = clamp(tuf, min(u0f, u1f) + m, max(u0f, u1f) - m);
            if ((fl & (1u << 13)) != 0u)
                tvf = clamp(tvf, min(v0f, v1f) + m, max(v0f, v1f) - m);
        }
        // Una sola llamada a muestrear (cada llamada es una copia mas del codigo de texturas al compilar).
        float ms = 0.0, mt = 0.0;
        uint mu = 0u, mv = 0u;
        if ((fl & (1u << 8)) != 0u)
        {
            int fu = int(fma(tuf, 16.0, 0.5)), fv = int(fma(tvf, 16.0, 0.5));
            mu = uint(clamp(fu, 0, 0xFFFF));
            mv = uint(clamp(fv, 0, 0xFFFF));
        }
        else
        {
            ms = divExacta(tuf, float(PI(b, 21u)));
            mt = divExacta(tvf, float(PI(b, 22u)));
        }
        col = combinar(b, col, muestrear(b, ms, mt, 1.0, mu, mv));
    }
    gZComprobada = true;
    for (int k = 0; k < SOMB * SOMB; ++k)
        if ((mascara & (1u << uint(k))) != 0u)
            escribirPixel(b, x, y, uint((sy0 + (k >> (SOMB - 1))) * ESC + sx0 + (k & (SOMB - 1))), z1, col.r, col.g, col.b, col.a, fog);
    gZComprobada = false;
}

// DrawLine: cada hilo recorre la linea y dibuja solo si pasa por su pixel (asi el orden por pixel se mantiene). A
// resolucion interna, el pixel entero (todas sus submuestras).
void pixelLinea(uint b, int px, int py, uint sub)
{
    // (ESC es un uniform: sin #if. A x1 el bit 0 de P(b, 41) va siempre a 0.)
    // SFN (23-11): linea fina a resolucion interna (bit 0 de P(b, 41)). Se mira la submuestra contra la recta entre los
    // extremos con decimales (desplazados medio pixel: un extremo entero cae en el centro de su pixel, como en Bresenham):
    // por el eje mayor la cubre de medio pixel antes del primer extremo a medio pixel despues del ultimo, y por el otro
    // eje un pixel de grueso (semiabierto, ni huecos ni dobles). Mismo grosor que la original, sin escalones.
    if ((P(b, 41u) & 1u) != 0u)
    {
        precise float ax = PF(b, 37u) + 0.5, ay = PF(b, 38u) + 0.5, bx = PF(b, 39u) + 0.5, by = PF(b, 40u) + 0.5;
        precise float qx = float(px) + (float(sub % uint(ESC)) + 0.5) / float(ESC);
        precise float qy = float(py) + (float(sub / uint(ESC)) + 0.5) / float(ESC);
        float ddx = bx - ax, ddy = by - ay;
        bool ejeX = abs(ddx) >= abs(ddy);
        float mayor = ejeX ? ddx : ddy;
        float t;
        float fuera;
        if (abs(mayor) < 1.0e-6)
        {
            t = 0.0;
            fuera = max(abs(qx - ax), abs(qy - ay)); // un punto: su pixel
            if (fuera >= 0.5)
                return;
        }
        else
        {
            t = ((ejeX ? qx - ax : qy - ay)) / mayor;
            float margen = 0.5 / abs(mayor);
            if (t < -margen || t >= 1.0 + margen)
                return;
            precise float otro = ejeX ? (ay + t * ddy) : (ax + t * ddx);
            float d = (ejeX ? qy : qx) - otro;
            if (d < -0.5 || d >= 0.5)
                return;
            t = clamp(t, 0.0, 1.0);
        }
        uint fl = P(b, 0u);
        uvec4 c0 = rgbaDe(vRGBA(b, 0u)), c1 = rgbaDe(vRGBA(b, 1u));
        uvec4 col = c1;
        if ((fl & (1u << 4)) != 0u)
            for (int k = 0; k < 4; ++k)
                col[k] = saturar8(int(fma(float(int(c1[k]) - int(c0[k])), t, float(c0[k]))));
        precise double zd = fma(vZ(b, 1u) - vZ(b, 0u), double(t), vZ(b, 0u));
        uint f0 = vFog(b, 0u), f1 = vFog(b, 1u);
        uint fog = saturar8(int(fma(float(int(f1) - int(f0)), t, float(f0))));
        escribirPixel(b, px, py, sub, uint(zd), col.r, col.g, col.b, col.a, fog);
        return;
    }
    int x0 = PI(b, 33u), y0 = PI(b, 34u), x1 = PI(b, 35u), y1 = PI(b, 36u);
    // Los pixeles de la linea se separan de la recta ideal menos de un pixel: los que estan lejos no la recorren
    // (recorrerla entera por cada pixel de la pantalla costaba medio segundo por linea a resolucion x4).
    int cruz = (px - x0) * (y1 - y0) - (py - y0) * (x1 - x0);
    if (abs(cruz) > 2 * max(max(abs(x1 - x0), abs(y1 - y0)), 1))
        return;
    int dx = abs(x1 - x0), dy = -abs(y1 - y0);
    int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    int total = max(abs(x1 - x0), abs(y1 - y0));
    if (total == 0) total = 1;
    uint fl = P(b, 0u);
    uvec4 c0 = rgbaDe(vRGBA(b, 0u)), c1 = rgbaDe(vRGBA(b, 1u));
    for (int paso = 0; paso <= 4096; ++paso)
    {
        if (x0 == px && y0 == py)
        {
            precise float t = divExacta(float(paso), float(total));
            uvec4 col = c1;
            if ((fl & (1u << 4)) != 0u)
                for (int k = 0; k < 4; ++k)
                    col[k] = saturar8(int(fma(float(int(c1[k]) - int(c0[k])), t, float(c0[k]))));
            precise double zd = fma(vZ(b, 1u) - vZ(b, 0u), double(t), vZ(b, 0u));
            uint f0 = vFog(b, 0u), f1 = vFog(b, 1u);
            uint fog = saturar8(int(fma(float(int(f1) - int(f0)), t, float(f0))));
            escribirPixel(b, px, py, sub, uint(zd), col.r, col.g, col.b, col.a, fog);
            return;
        }
        if (x0 == x1 && y0 == y1)
            return;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void main()
{
    // Grupo de trabajo = baldosa de uBaldosa pixeles de lado (16 * SOMB / ESC): cada hilo es un bloque de SOMB x SOMB
    // submuestras del pixel (x, y), que empieza en sx, sy. A x3 se usa la variante de 24x24 hilos (progDibujo24) con baldosas
    // de 8 pixeles; con la de 16x16 eran de 5 pixeles (15x15) y sobraban hilos.
    uvec4 bal = baldosas[uPrimeraBaldosa + gl_WorkGroupID.x];
    int lx = int(gl_LocalInvocationID.x) * SOMB, ly = int(gl_LocalInvocationID.y) * SOMB;
    int lado = int(uBaldosa) * ESC;
    bool activo = lx < lado && ly < lado; // los hilos que sobran no dibujan (pero si ayudan a cargar las tandas)
#if !SFN_TANDAS
    if (!activo)
        return;
#endif
    int sx = lx % ESC, sy = ly % ESC;
    int x = int(bal.x) * int(uBaldosa) + lx / ESC;
    int y = int(bal.y) * int(uBaldosa) + ly / ESC;
#if SFN_TANDAS
    uint nHilos = gl_WorkGroupSize.x * gl_WorkGroupSize.y;
    for (uint ini = 0u; ini < bal.w; ini += TANDA) // bal.w es igual en todo el grupo: las barreras van en flujo uniforme
    {
        uint n = min(TANDA, bal.w - ini);
        barrier(); // nadie sigue leyendo la tanda anterior
        for (uint i = gl_LocalInvocationIndex; i < n * PT; i += nHilos)
        {
            uint p = i / PT;
            sPrims[i] = prims[lista[bal.z + ini + p] * PT + (i - p * PT)];
        }
        memoryBarrierShared();
        barrier();
        if (!activo)
            continue;
        for (uint t = 0u; t < n; ++t)
        {
            uint b = t * PT;
#else
    {
        for (uint k = 0u; k < bal.w; ++k)
        {
            uint b = lista[bal.z + k] * PT;
#endif
            if (x < PI(b, 29u) || y < PI(b, 30u) || x > PI(b, 31u) || y > PI(b, 32u))
                continue;
            gBitsOk = false;
            uint tipo = P(b, 0u) & 7u;
            if (tipo == 6u)
                pixelSprite(b, x, y, sx, sy);
            else if (tipo >= 3u)
                pixelTriangulo(b, x, y, sx, sy);
            else if (tipo >= 1u)
            {
                for (int j = 0; j < SOMB * SOMB; ++j)
                    pixelLinea(b, x, y, uint((sy + (j >> (SOMB - 1))) * ESC + sx + (j & (SOMB - 1))));
            }
            else
            {
                uvec4 c = rgbaDe(vRGBA(b, 0u));
                for (int j = 0; j < SOMB * SOMB; ++j)
                    escribirPixel(b, x, y, uint((sy + (j >> (SOMB - 1))) * ESC + sx + (j & (SOMB - 1))), uint(vZ(b, 0u)), c.r, c.g, c.b, c.a, vFog(b, 0u));
            }
        }
    }
}
)GLSL";

// Subida de una imagen (UploadImage): el hilo i escribe el pixel uPrimero + i del rectangulo de la transferencia.
static const char *kSfnGlslSubida = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer Datos { uint datos[]; };
uniform uint uPsm, uBp, uBw, uDsax, uDsay, uRrw, uPrimero, uCuenta, uBits;

uint byteDato(uint i) { return (datos[i >> 2] >> ((i & 3u) * 8u)) & 0xFFu; }

void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uCuenta)
        return;
    uint pixel = uPrimero + i;
    uint x = uDsax + pixel % uRrw, y = uDsay + pixel / uRrw;
    uint v;
    if (uBits == 32u) v = datos[i];
    else if (uBits == 24u) v = byteDato(i * 3u) | (byteDato(i * 3u + 1u) << 8) | (byteDato(i * 3u + 2u) << 16);
    else if (uBits == 16u) v = byteDato(i * 2u) | (byteDato(i * 2u + 1u) << 8);
    else if (uBits == 8u) v = byteDato(i);
    else v = (byteDato(i >> 1) >> ((i & 1u) * 4u)) & 0x0Fu;
    uint bits = bitsVram(uPsm, uBp, uBw, x, y); // la direccion una vez para todas las submuestras
    for (uint s = 0u; s < uint(ESC2); ++s)
        escribirBits(uPsm, bits, s, v);
}
)GLSL";

// Copia entre zonas de la VRAM (PerformLocalToLocalTransfer). Si origen y destino se solapan, un solo hilo la hace
// en orden (como la CPU).
static const char *kSfnGlslCopia = R"GLSL(
layout(local_size_x = 256) in;
uniform uint uSpsm, uSbp, uSbw, uSsax, uSsay, uDpsm, uDbp, uDbw, uDsax, uDsay, uRrw, uRrh, uDir, uSecuencial;

void copiar(uint p)
{
    uint x = p % uRrw, y = p / uRrw;
    if ((uDir & 2u) != 0u) x = uRrw - x - 1u;
    if ((uDir & 1u) != 0u) y = uRrh - y - 1u;
    uint origen = bitsVram(uSpsm, uSbp, uSbw, x + uSsax, y + uSsay), destino = bitsVram(uDpsm, uDbp, uDbw, x + uDsax, y + uDsay);
    for (uint s = 0u; s < uint(ESC2); ++s)
        escribirBits(uDpsm, destino, s, leerBits(uSpsm, origen, s));
}

void main()
{
    uint total = uRrw * uRrh;
    if (uSecuencial != 0u)
    {
        if (gl_GlobalInvocationID.x == 0u)
            for (uint p = 0u; p < total; ++p)
            {
                copiar(p);
                memoryBarrierBuffer();
            }
        return;
    }
    if (gl_GlobalInvocationID.x < total)
        copiar(gl_GlobalInvocationID.x);
}
)GLSL";

// Cargas de paleta (LoadClutUnlocked), en cola y en paralelo: un grupo de trabajo por carga y un hilo por casilla de
// la ranura (512). Cada casilla toma el valor de la ultima carga de la cola (hasta la suya) que la escribe, o el de
// la ranura de antes de la cola. Da lo mismo que hacerlas una a una en orden (la VRAM no cambia entre ellas: la cola
// se vacia antes de cualquier escritura), pero sin cientos de pasos seguidos con barreras.
static const char *kSfnGlslClut = R"GLSL(
layout(local_size_x = 512) in;
layout(std430, binding = 3) buffer Cluts { uint cluts[]; };
layout(std430, binding = 6) readonly buffer Cola { uint cola[]; };
uniform uint uCuenta;
shared uint sMitades[512];

uint intercambiarCsm1(uint i) { return (i & ~0x18u) | ((i & 0x08u) << 1u) | ((i & 0x10u) >> 1u); }

// Si la carga k escribe la casilla c, su valor (y true).
bool valorCarga(uint k, uint c, out uint valor)
{
    uint q = k * 10u;
    uint uTpsm = cola[q + 2u], uCpsm = cola[q + 3u], uCsm = cola[q + 4u];
    uint uCsa = cola[q + 5u], uCbp = cola[q + 6u], uCbw = cola[q + 7u], uCou = cola[q + 8u], uCov = cola[q + 9u];
    bool cuatro = esCuatroBits(uTpsm);
    bool diecis = uCpsm == 0x02u || uCpsm == 0x0Au;
    uint cuenta = cuatro ? 16u : 256u;
    uint base = (uCsa & (diecis ? 0x1Fu : 0x0Fu)) << 4u;
    bool sufijo = uCsm == 0u && !diecis && !cuatro;
    uint primera = sufijo ? base : 0u;
    uint e; // entrada de la carga que va a la casilla c
    if (diecis)
        e = (c - base) & 0x1FFu;
    else if (sufijo)
        e = c & 0xFFu;
    else
        e = ((c & 0xFFu) - base) & 0xFFu;
    if (e < primera || e >= cuenta)
        return false;
    uint sx, sy, sw = 1u;
    if (uCsm == 0u)
    {
        uint si = intercambiarCsm1(e);
        sx = si & 0x0Fu;
        sy = si >> 4u;
    }
    else
    {
        sw = uCbw != 0u ? uCbw : 1u;
        sx = (uCou << 4u) + e;
        sy = uCov;
    }
    uint crudo = leerVram(uCpsm, uCbp, sw, sx, sy, 0u);
    valor = diecis ? (crudo & 0xFFFFu) : (c < 256u ? (crudo & 0xFFFFu) : (crudo >> 16u));
    return true;
}

void main()
{
    uint n = gl_WorkGroupID.x;
    uint c = gl_LocalInvocationID.x;
    bool activo = n < uCuenta; // igual para todo el grupo (sin return antes de la barrera)
    uint valor = 0u;
    if (activo)
    {
        valor = cluts[cola[0] * 512u + c]; // ranura de antes de la cola (la "anterior" de la primera carga)
        for (int k = int(n); k >= 0; --k)
        {
            uint v;
            if (valorCarga(uint(k), c, v))
            {
                valor = v;
                break;
            }
        }
        cluts[cola[n * 10u + 1u] * 512u + c] = valor;
    }
    // SFN (16-11): la misma paleta en colores de 32 bits ya juntos (casilla c y c + 256), detras de las 2048 ranuras: el
    // dibujo con SFN_RAPIDO la lee con una sola lectura por texel (buscarClut). Se escribe siempre (cuesta casi nada).
    sMitades[c] = valor;
    barrier();
    if (activo && c < 256u)
        cluts[2048u * 512u + cola[n * 10u + 1u] * 256u + c] = sMitades[c] | (sMitades[c + 256u] << 16);
}
)GLSL";

// Resolucion interna: VRAM nativa (la copia de la CPU) a partir de la ampliada: la submuestra mas centrada de cada
// pixel (con ESC impar, el centro exacto: lo mismo que se dibujaria a resolucion nativa).
static const char *kSfnGlslReducir = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) writeonly buffer Nativa { uint nativa[]; };
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i < 1048576u)
        nativa[i] = vram[i * uint(ESC2) + uint((ESC / 2) * ESC + ESC / 2)];
}
)GLSL";

// Resolucion interna: palabras nativas (subidas desde la CPU) copiadas a todas sus submuestras.
static const char *kSfnGlslExpandir = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer Datos { uint datos[]; };
uniform uint uBase, uCuenta;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uCuenta)
        return;
    uint v = datos[i];
    for (uint s = 0u; s < uint(ESC2); ++s)
        vram[(uBase + i) * uint(ESC2) + s] = v;
}
)GLSL";

// Resolucion interna: imagen mostrada (buffer uBp/uBw/uPsm, uAncho x uAlto pixeles) a ESC veces su tamano, en RGBA
// lineal para la ventana.
static const char *kSfnGlslExtraer = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) writeonly buffer Salida { uint salida[]; };
uniform uint uBp, uBw, uPsm, uAncho, uAlto;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    uint ancho = uAncho * uint(ESC);
    if (i >= ancho * uAlto * uint(ESC))
        return;
    uint X = i % ancho, Y = i / ancho;
    uint v = leerVram(uPsm, uBp, uBw, X / uint(ESC), Y / uint(ESC), (Y % uint(ESC)) * uint(ESC) + X % uint(ESC));
    if (uPsm == 0x02u || uPsm == 0x0Au)
        v = rgba5551a8888(v & 0xFFFFu);
    salida[i] = v | 0xFF000000u;
}
)GLSL";

// SFN (9-11, sfn_gpu_check24.txt): compara la VRAM ampliada entera con otra copia (programa de dibujo de 16x16 frente al de
// 24x24 a x3): cuenta las palabras distintas y la primera.
static const char *kSfnGlslComparar = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer VramB { uint vramB[]; };
layout(std430, binding = 3) buffer Cmp { uint cmpCuenta; uint cmpPrimero; };
uniform uint uCuenta;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uCuenta)
        return;
    if (vram[i] != vramB[i])
    {
        atomicAdd(cmpCuenta, 1u);
        atomicMin(cmpPrimero, i);
    }
}
)GLSL";

// --------------------------------------------------------------------------------------------------------------
// SFN (14-11): brillo (resplandor) de la escena rehecho a la resolucion interna (opcion "brillo", ver brilloPrim en
// gs_gpu_backend.cpp). Tres pasos: 1) lo claro de la escena (media de las submuestras de cada pixel menos el umbral
// del juego) a un buffer de trabajo a resolucion nativa, 10 bits por canal (valor x 4); 2) campana de Gauss en
// horizontal y en vertical; 3) suma a cada submuestra de la pantalla, leyendo el buffer con un B-spline cuadratico
// (liso, sin la rejilla del filtro bilineal). Codigo propio.
// --------------------------------------------------------------------------------------------------------------
static const char *kSfnGlslBrilloBajar = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) writeonly buffer Claro { uint claro[]; };
uniform uint uBp, uBw, uPsm, uAncho, uAlto, uUmbral;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uAncho * uAlto)
        return;
    uint bits = bitsVram(uPsm, uBp, uBw, i % uAncho, i / uAncho);
    vec3 s = vec3(0.0);
    for (uint k = 0u; k < uint(ESC2); ++k)
    {
        uint v = leerBits(uPsm, bits, k);
        s += vec3(float(v & 0xFFu), float((v >> 8) & 0xFFu), float((v >> 16) & 0xFFu));
    }
    s = max(s / float(ESC2) - vec3(float(uUmbral & 0xFFu), float((uUmbral >> 8) & 0xFFu), float((uUmbral >> 16) & 0xFFu)), vec3(0.0));
    uvec3 q = uvec3(s * 4.0 + 0.5);
    claro[i] = q.r | (q.g << 10) | (q.b << 20);
}
)GLSL";

static const char *kSfnGlslBrilloDesenfocar = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer Origen { uint origen[]; };
layout(std430, binding = 3) writeonly buffer Destino { uint destino[]; };
uniform uint uAncho, uAlto, uDir, uSigma; // uSigma: float en bits
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uAncho * uAlto)
        return;
    int x = int(i % uAncho), y = int(i / uAncho);
    float sigma = uintBitsToFloat(uSigma);
    float inv = -0.5 / (sigma * sigma);
    vec3 s = vec3(0.0);
    float total = 0.0;
    for (int d = -6; d <= 6; ++d)
    {
        int xx = uDir == 0u ? clamp(x + d, 0, int(uAncho) - 1) : x;
        int yy = uDir == 0u ? y : clamp(y + d, 0, int(uAlto) - 1);
        uint v = origen[uint(yy) * uAncho + uint(xx)];
        float w = exp(float(d * d) * inv);
        s += w * vec3(float(v & 0x3FFu), float((v >> 10) & 0x3FFu), float((v >> 20) & 0x3FFu));
        total += w;
    }
    uvec3 q = uvec3(s / total + 0.5);
    destino[i] = q.r | (q.g << 10) | (q.b << 20);
}
)GLSL";

static const char *kSfnGlslBrilloSumar = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer Origen { uint origen[]; };
uniform uint uBp, uBw, uPsm, uAncho, uAlto, uFuerzaR, uFuerzaG, uFuerzaB; // fuerzas: float en bits
vec3 leer(int x, int y)
{
    uint v = origen[uint(clamp(y, 0, int(uAlto) - 1)) * uAncho + uint(clamp(x, 0, int(uAncho) - 1))];
    return vec3(float(v & 0x3FFu), float((v >> 10) & 0x3FFu), float((v >> 20) & 0x3FFu));
}
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uAncho * uAlto)
        return;
    int x = int(i % uAncho), y = int(i / uAncho);
    vec3 n[9];
    for (int k = 0; k < 9; ++k)
        n[k] = leer(x + k % 3 - 1, y + k / 3 - 1);
    vec3 fuerza = vec3(uintBitsToFloat(uFuerzaR), uintBitsToFloat(uFuerzaG), uintBitsToFloat(uFuerzaB)) * 0.25;
    uint bits = bitsVram(uPsm, uBp, uBw, uint(x), uint(y));
    for (int sy = 0; sy < ESC; ++sy)
    {
        float fy = (float(sy) + 0.5) / float(ESC) - 0.5;
        vec3 wy = vec3(0.5 * (0.5 - fy) * (0.5 - fy), 0.75 - fy * fy, 0.5 * (0.5 + fy) * (0.5 + fy));
        for (int sx = 0; sx < ESC; ++sx)
        {
            float fx = (float(sx) + 0.5) / float(ESC) - 0.5;
            vec3 wx = vec3(0.5 * (0.5 - fx) * (0.5 - fx), 0.75 - fx * fx, 0.5 * (0.5 + fx) * (0.5 + fx));
            vec3 s = vec3(0.0);
            for (int k = 0; k < 9; ++k)
                s += n[k] * (wx[k % 3] * wy[k / 3]);
            uint sub = uint(sy * ESC + sx);
            uint v = leerBits(uPsm, bits, sub);
            uint a = v & 0xFF000000u; // CT32: el alfa se conserva; CT24: escribirBits no toca el byte alto
            vec3 c = vec3(float(v & 0xFFu), float((v >> 8) & 0xFFu), float((v >> 16) & 0xFFu)) + s * fuerza;
            uvec3 q = uvec3(clamp(c + 0.5, vec3(0.0), vec3(255.0)));
            escribirBits(uPsm, bits, sub, q.r | (q.g << 8) | (q.b << 16) | a);
        }
    }
}
)GLSL";

// --------------------------------------------------------------------------------------------------------------
// SFN (14-11): sombreado de contacto (oclusion ambiental en espacio de pantalla) a partir de la Z del GS (opcion
// "sombreado", ver sombreadoPrim en gs_gpu_backend.cpp). La Z del juego crece al acercarse y es proporcional a
// 1/distancia, asi que en la pantalla es lineal a lo largo de cualquier superficie plana. Pasos: 1) Z de cada pixel
// (submuestra central) a un buffer de trabajo; 2) por pixel, plano tangente estimado con las diferencias de Z con
// sus vecinos y 12 muestras en espiral: cuenta las que quedan por delante de ese plano, cerca (diferencia relativa
// de distancia entre un minimo y un alcance); 3) suavizado que respeta los saltos de Z; 4) se oscurece el color de
// cada submuestra, eligiendo entre los pixeles vecinos los de Z parecida a la suya (bordes limpios a resolucion
// interna). Codigo propio; el metodo es el conocido (oclusion por muestreo de la profundidad).
// --------------------------------------------------------------------------------------------------------------
static const char *kSfnGlslAoZ = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) writeonly buffer Zn { uint zn[]; };
uniform uint uBp, uBw, uPsm, uAncho, uAlto;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i < uAncho * uAlto)
        zn[i] = leerVram(uPsm, uBp, uBw, i % uAncho, i / uAncho, uint((ESC / 2) * ESC + ESC / 2));
}
)GLSL";

static const char *kSfnGlslAoCalcular = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer Zn { uint zn[]; };
layout(std430, binding = 3) writeonly buffer Ao { uint ao[]; };
uniform uint uAncho, uAlto, uRadio, uAspX, uAlcance; // floats en bits
float Z(int x, int y) { return float(zn[uint(clamp(y, 0, int(uAlto) - 1)) * uAncho + uint(clamp(x, 0, int(uAncho) - 1))]); }
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uAncho * uAlto)
        return;
    int x = int(i % uAncho), y = int(i / uAncho);
    float zc = Z(x, y);
    if (zc < 1.0) // fondo sin dibujar
    {
        ao[i] = 0u;
        return;
    }
    float a = Z(x + 1, y) - zc, b = zc - Z(x - 1, y);
    float gx = abs(a) < abs(b) ? a : b;
    a = Z(x, y + 1) - zc; b = zc - Z(x, y - 1);
    float gy = abs(a) < abs(b) ? a : b;
    float radio = clamp(uintBitsToFloat(uRadio) * zc, 3.0, 28.0);
    float aspX = uintBitsToFloat(uAspX), alcance = uintBitsToFloat(uAlcance);
    float giro = 6.2831853 * fract(52.9829189 * fract(0.06711056 * float(x) + 0.00583715 * float(y)));
    float occ = 0.0;
    for (int k = 0; k < 12; ++k)
    {
        float r = radio * sqrt((float(k) + 0.5) / 12.0), ang = float(k) * 2.3999632 + giro;
        ivec2 d = ivec2(round(vec2(cos(ang) * r * aspX, sin(ang) * r)));
        ivec2 p = ivec2(x, y) + d;
        if (p.x < 0 || p.y < 0 || p.x >= int(uAncho) || p.y >= int(uAlto) || d == ivec2(0))
            continue;
        float zj = Z(p.x, p.y);
        if (zj < 1.0)
            continue;
        float rel = (zj - (zc + gx * float(d.x) + gy * float(d.y))) / zj; // cuanto mas cerca que el plano, relativo a la distancia
        occ += smoothstep(0.0015, 0.006, rel) * (1.0 - smoothstep(alcance * 0.5, alcance, rel));
    }
    ao[i] = uint(clamp(occ / 12.0, 0.0, 1.0) * 255.0 + 0.5);
}
)GLSL";

static const char *kSfnGlslAoSuavizar = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer Zn { uint zn[]; };
layout(std430, binding = 3) readonly buffer Origen { uint origen[]; };
layout(std430, binding = 4) writeonly buffer Destino { uint destino[]; };
uniform uint uAncho, uAlto, uDir;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uAncho * uAlto)
        return;
    int x = int(i % uAncho), y = int(i / uAncho);
    float zc = float(zn[i]);
    float s = 0.0, total = 0.0;
    for (int d = -3; d <= 3; ++d)
    {
        int xx = uDir == 0u ? x + d : x, yy = uDir == 0u ? y : y + d;
        if (xx < 0 || yy < 0 || xx >= int(uAncho) || yy >= int(uAlto))
            continue;
        uint j = uint(yy) * uAncho + uint(xx);
        float w = exp(-0.22 * float(d * d)) * max(0.0, 1.0 - abs(float(zn[j]) - zc) / (0.04 * max(zc, 1.0)));
        s += w * float(origen[j]);
        total += w;
    }
    destino[i] = total > 0.0 ? uint(s / total + 0.5) : origen[i];
}
)GLSL";

static const char *kSfnGlslAoAplicar = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 2) readonly buffer Zn { uint zn[]; };
layout(std430, binding = 3) readonly buffer Ao { uint ao[]; };
uniform uint uBp, uBw, uPsm, uZbp, uZpsm, uAncho, uAlto, uFuerza, uVer; // uFuerza: float en bits; uVer: 1 = solo la sombra (prueba)
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uAncho * uAlto)
        return;
    int x = int(i % uAncho), y = int(i / uAncho);
    float zv[9], av[9];
    float maxAo = 0.0;
    for (int k = 0; k < 9; ++k)
    {
        uint j = uint(clamp(y + k / 3 - 1, 0, int(uAlto) - 1)) * uAncho + uint(clamp(x + k % 3 - 1, 0, int(uAncho) - 1));
        zv[k] = float(zn[j]);
        av[k] = float(ao[j]) * (1.0 / 255.0);
        maxAo = max(maxAo, av[k]);
    }
    if (maxAo <= 0.0 && uVer == 0u)
        return; // nada que oscurecer en este pixel
    float fuerza = uintBitsToFloat(uFuerza);
    uint bits = bitsVram(uPsm, uBp, uBw, uint(x), uint(y));
    uint bitsZ = bitsVram(uZpsm, uZbp, uBw, uint(x), uint(y));
    for (int sy = 0; sy < ESC; ++sy)
    {
        float fy = (float(sy) + 0.5) / float(ESC) - 0.5;
        vec3 wy = vec3(0.5 * (0.5 - fy) * (0.5 - fy), 0.75 - fy * fy, 0.5 * (0.5 + fy) * (0.5 + fy));
        for (int sx = 0; sx < ESC; ++sx)
        {
            float fx = (float(sx) + 0.5) / float(ESC) - 0.5;
            vec3 wx = vec3(0.5 * (0.5 - fx) * (0.5 - fx), 0.75 - fx * fx, 0.5 * (0.5 + fx) * (0.5 + fx));
            uint sub = uint(sy * ESC + sx);
            float zs = float(leerBits(uZpsm, bitsZ, sub));
            if (zs < 1.0)
                continue;
            float s = 0.0, total = 0.0;
            for (int k = 0; k < 9; ++k)
            {
                float w = wx[k % 3] * wy[k / 3] * max(0.0, 1.0 - abs(zv[k] - zs) / (0.04 * zs));
                s += w * av[k];
                total += w;
            }
            float o = total > 1.0e-4 ? s / total : 0.0;
            float f = max(1.0 - fuerza * o, 0.3);
            uint v = leerBits(uPsm, bits, sub);
            vec3 c = uVer != 0u ? vec3(255.0 * f) : vec3(float(v & 0xFFu), float((v >> 8) & 0xFFu), float((v >> 16) & 0xFFu)) * f;
            uvec3 q = uvec3(clamp(c + 0.5, vec3(0.0), vec3(255.0)));
            escribirBits(uPsm, bits, sub, q.r | (q.g << 8) | (q.b << 16) | (v & 0xFF000000u));
        }
    }
}
)GLSL";
