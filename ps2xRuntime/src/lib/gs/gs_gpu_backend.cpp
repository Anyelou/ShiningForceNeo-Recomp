// SFN: GS emulado en la GPU (ver gs_gpu_backend.h).
//
// Reparto del trabajo:
//  - Hilo principal: crea una ventana oculta con un contexto de OpenGL 4.3 (sfnGsGpuCrearContexto).
//  - Hilo del GS: activa ese contexto la primera vez que el backend trabaja y desde entonces es el unico que llama a
//    OpenGL. Las primitivas se acumulan en un lote; el lote se dibuja (un compute shader) cuando llega algo que
//    depende de el: una subida o copia que toca lo que el lote lee o escribe, una paleta que se lee de ahi, una
//    textura que lee lo que el lote ya ha dibujado, etc. Lo que no se cruza puede ejecutarse antes que el lote.
//  - Copia de la VRAM en la CPU (la de siempre, m->vram): se refresca al quedar libre el hilo del GS (o cada 33 ms
//    si no para). De ella leen la presentacion y las lecturas del juego. Lo que otros hilos escriben en ella
//    (limpiar pantalla, WriteVram) se marca por paginas y se sube a la GPU antes de la siguiente operacion.
//  - sfn_gs_gpu_check.txt: ademas ejecuta todo en un GSCpuBackend aparte y compara las dos VRAM en cada descarga.

#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "sfn_options.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gs_gpu_shaders.inl"

// SFN (20-11): lector de PNG de stb_image, el que raylib ya lleva compilado (sin cabecera de raylib aqui: sus tipos
// chocan con los del GS). Solo para las texturas mejoradas.
extern "C" unsigned char *stbi_load_from_memory(const unsigned char *buffer, int len, int *x, int *y, int *channels_in_file, int desired_channels);
extern "C" void stbi_image_free(void *retval_from_stbi_load);

namespace
{
    // ------------------------------------------------------------------------------------------- OpenGL minimo
    using GLenum = unsigned int;
    using GLuint = unsigned int;
    using GLint = int;
    using GLsizei = int;
    using GLbitfield = unsigned int;
    using GLchar = char;
    using GLintptr = std::ptrdiff_t;
    using GLsizeiptr = std::ptrdiff_t;
#if defined(_WIN32)
#define SFN_GLAPI __stdcall
#else
#define SFN_GLAPI
#endif
    constexpr GLenum GL_COMPUTE_SHADER = 0x91B9, GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82;
    constexpr GLenum GL_SHADER_STORAGE_BUFFER = 0x90D2, GL_DYNAMIC_DRAW = 0x88E8, GL_STREAM_DRAW = 0x88E0;
    constexpr GLbitfield GL_SHADER_STORAGE_BARRIER_BIT = 0x2000, GL_BUFFER_UPDATE_BARRIER_BIT = 0x200;
    constexpr GLenum GL_VERSION = 0x1F02, GL_RENDERER = 0x1F01;
    using GLsync = void *;
    using GLuint64 = unsigned long long;
    constexpr GLenum GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117, GL_TIMEOUT_EXPIRED = 0x911B, GL_WAIT_FAILED = 0x911D;
    constexpr GLbitfield GL_SYNC_FLUSH_COMMANDS_BIT = 0x1, GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT = 0x4000;
    constexpr GLenum GL_COPY_READ_BUFFER = 0x8F36, GL_COPY_WRITE_BUFFER = 0x8F37;
    constexpr GLbitfield GL_MAP_READ_BIT = 0x1, GL_MAP_PERSISTENT_BIT = 0x40, GL_MAP_COHERENT_BIT = 0x80, GL_CLIENT_STORAGE_BIT = 0x200;

    struct Gl
    {
        GLuint(SFN_GLAPI *CreateShader)(GLenum);
        void(SFN_GLAPI *ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
        void(SFN_GLAPI *CompileShader)(GLuint);
        void(SFN_GLAPI *GetShaderiv)(GLuint, GLenum, GLint *);
        void(SFN_GLAPI *GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
        GLuint(SFN_GLAPI *CreateProgram)();
        void(SFN_GLAPI *AttachShader)(GLuint, GLuint);
        void(SFN_GLAPI *LinkProgram)(GLuint);
        void(SFN_GLAPI *GetProgramiv)(GLuint, GLenum, GLint *);
        void(SFN_GLAPI *GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
        void(SFN_GLAPI *UseProgram)(GLuint);
        GLint(SFN_GLAPI *GetUniformLocation)(GLuint, const GLchar *);
        void(SFN_GLAPI *Uniform1ui)(GLint, GLuint);
        void(SFN_GLAPI *GenBuffers)(GLsizei, GLuint *);
        void(SFN_GLAPI *BindBuffer)(GLenum, GLuint);
        void(SFN_GLAPI *BufferData)(GLenum, GLsizeiptr, const void *, GLenum);
        void(SFN_GLAPI *BufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
        void(SFN_GLAPI *GetBufferSubData)(GLenum, GLintptr, GLsizeiptr, void *);
        void(SFN_GLAPI *BindBufferBase)(GLenum, GLuint, GLuint);
        void(SFN_GLAPI *DispatchCompute)(GLuint, GLuint, GLuint);
        void(SFN_GLAPI *MemoryBarrier)(GLbitfield);
        void(SFN_GLAPI *Finish)();
        const unsigned char *(SFN_GLAPI *GetString)(GLenum);
        GLsync(SFN_GLAPI *FenceSync)(GLenum, GLbitfield);
        GLenum(SFN_GLAPI *ClientWaitSync)(GLsync, GLbitfield, GLuint64);
        void(SFN_GLAPI *DeleteSync)(GLsync);
        void(SFN_GLAPI *Flush)();
        void(SFN_GLAPI *CopyBufferSubData)(GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr);
        void(SFN_GLAPI *BufferStorage)(GLenum, GLsizeiptr, const void *, GLbitfield); // GL 4.4 / ARB_buffer_storage
        void *(SFN_GLAPI *MapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
        // SFN (16-11): consultas de tiempo de GPU (opcionales; [sfn:gpu-reloj])
        void(SFN_GLAPI *GenQueries)(GLsizei, GLuint *);
        void(SFN_GLAPI *BeginQuery)(GLenum, GLuint);
        void(SFN_GLAPI *EndQuery)(GLenum);
        void(SFN_GLAPI *GetQueryObjectiv)(GLuint, GLenum, GLint *);
        void(SFN_GLAPI *GetQueryObjectui64v)(GLuint, GLenum, GLuint64 *);
        void(SFN_GLAPI *WaitSync)(GLsync, GLbitfield, GLuint64); // SFN 23-11 (opcional): imagen ampliada directa
    };

    template <typename T>
    bool cargar(T &f, const char *nombre)
    {
        f = reinterpret_cast<T>(glfwGetProcAddress(nombre));
        if (!f)
            std::fprintf(stderr, "[sfn:gpu] falta la funcion %s\n", nombre);
        return f != nullptr;
    }

    bool cargarGl(Gl &g)
    {
        bool ok = true;
        ok &= cargar(g.CreateShader, "glCreateShader");
        ok &= cargar(g.ShaderSource, "glShaderSource");
        ok &= cargar(g.CompileShader, "glCompileShader");
        ok &= cargar(g.GetShaderiv, "glGetShaderiv");
        ok &= cargar(g.GetShaderInfoLog, "glGetShaderInfoLog");
        ok &= cargar(g.CreateProgram, "glCreateProgram");
        ok &= cargar(g.AttachShader, "glAttachShader");
        ok &= cargar(g.LinkProgram, "glLinkProgram");
        ok &= cargar(g.GetProgramiv, "glGetProgramiv");
        ok &= cargar(g.GetProgramInfoLog, "glGetProgramInfoLog");
        ok &= cargar(g.UseProgram, "glUseProgram");
        ok &= cargar(g.GetUniformLocation, "glGetUniformLocation");
        ok &= cargar(g.Uniform1ui, "glUniform1ui");
        ok &= cargar(g.GenBuffers, "glGenBuffers");
        ok &= cargar(g.BindBuffer, "glBindBuffer");
        ok &= cargar(g.BufferData, "glBufferData");
        ok &= cargar(g.BufferSubData, "glBufferSubData");
        ok &= cargar(g.GetBufferSubData, "glGetBufferSubData");
        ok &= cargar(g.BindBufferBase, "glBindBufferBase");
        ok &= cargar(g.DispatchCompute, "glDispatchCompute");
        ok &= cargar(g.MemoryBarrier, "glMemoryBarrier");
        ok &= cargar(g.Finish, "glFinish");
        ok &= cargar(g.GetString, "glGetString");
        ok &= cargar(g.FenceSync, "glFenceSync");
        ok &= cargar(g.ClientWaitSync, "glClientWaitSync");
        ok &= cargar(g.DeleteSync, "glDeleteSync");
        ok &= cargar(g.Flush, "glFlush");
        ok &= cargar(g.CopyBufferSubData, "glCopyBufferSubData");
        ok &= cargar(g.MapBufferRange, "glMapBufferRange");
        g.BufferStorage = reinterpret_cast<decltype(g.BufferStorage)>(glfwGetProcAddress("glBufferStorage")); // opcional
        g.GenQueries = reinterpret_cast<decltype(g.GenQueries)>(glfwGetProcAddress("glGenQueries"));
        g.BeginQuery = reinterpret_cast<decltype(g.BeginQuery)>(glfwGetProcAddress("glBeginQuery"));
        g.EndQuery = reinterpret_cast<decltype(g.EndQuery)>(glfwGetProcAddress("glEndQuery"));
        g.GetQueryObjectiv = reinterpret_cast<decltype(g.GetQueryObjectiv)>(glfwGetProcAddress("glGetQueryObjectiv"));
        g.GetQueryObjectui64v = reinterpret_cast<decltype(g.GetQueryObjectui64v)>(glfwGetProcAddress("glGetQueryObjectui64v"));
        g.WaitSync = reinterpret_cast<decltype(g.WaitSync)>(glfwGetProcAddress("glWaitSync"));
        return ok;
    }

    // SFN diagnostico (13-11, sfn_gl_debug.txt): avisos del driver de OpenGL en el contexto del GS.
    void SFN_GLAPI sfnAvisoGl(GLenum, GLenum tipo, GLuint id, GLenum gravedad, GLsizei, const char *texto, const void *)
    {
        static std::atomic<uint32_t> n{0};
        if (gravedad == 0x826Bu) // GL_DEBUG_SEVERITY_NOTIFICATION
            return;
        if (n.fetch_add(1u) < 300u)
            std::fprintf(stderr, "[sfn:gl] tipo=%x id=%u gravedad=%x: %s\n", tipo, id, gravedad, texto ? texto : "");
    }

    bool existe(const char *f)
    {
        FILE *h = std::fopen(f, "r");
        if (h)
            std::fclose(h);
        return h != nullptr;
    }

    std::atomic<GLFWwindow *> g_ventanaGs{nullptr};

    // Ultima imagen a resolucion interna (la escribe el hilo del GS, la lee la ventana con sfnGsImagenAlta).
    std::mutex g_altaMtx;
    std::vector<uint8_t> g_altaPx;
    uint32_t g_altaAncho = 0, g_altaAlto = 0, g_altaEsc = 1, g_altaFbp = 0;
    uint64_t g_altaSerie = 0;
    // SFN 22-11 (ligero): la imagen ampliada se queda en el bufer mapeado donde la escribe la GPU y la copia la ventana
    // (antes la copiaba aqui el hilo del GS: ~10 MB por imagen a x3, ~4 % de su tiempo). Antes de volver a escribir en un
    // bufer, el hilo del GS espera a que la ventana no lo este copiando y, si aun no lo ha recogido, lo pasa a g_altaPx.
    const uint8_t *g_altaMap[2] = {nullptr, nullptr};
    int g_altaPub = -1;     // bufer mapeado con la ultima imagen publicada (-1: esta en g_altaPx)
    int g_altaLeyendo = -1; // bufer que la ventana esta copiando
    size_t g_altaBytes = 0;
    std::condition_variable g_altaCv;

    // SFN 23-11 (rendimiento): imagen ampliada directa. El contexto del GS se crea compartido con el de la ventana; el
    // shader "extraer" escribe en un bufer de la GPU y la ventana lo copia a su textura en la GPU (antes: GPU -> memoria
    // del PC -> copia de ~10 MB por imagen a x3 -> subida otra vez a la GPU). Mismos bytes. Dos buferes: el GS espera en la
    // GPU (glWaitSync, sin parar la CPU) a que la ventana haya copiado uno antes de volver a escribirlo. Todo con
    // g_altaMtx. sfn_alta_cpu.txt: como antes.
    constexpr GLenum GL_PIXEL_UNPACK_BUFFER_ = 0x88EC, GL_TEXTURE_2D_ = 0x0DE1, GL_RGBA_ = 0x1908, GL_UNSIGNED_BYTE_ = 0x1401;
    constexpr GLuint64 GL_TIMEOUT_IGNORED_ = 0xFFFFFFFFFFFFFFFFull;
    constexpr GLbitfield GL_PIXEL_BUFFER_BARRIER_BIT_ = 0x80;
    std::atomic<bool> g_contextoCompartido{false};
    std::atomic<bool> g_altaDirecta{false};
    struct AltaGpu
    {
        GLuint buf = 0;
        GLsync lista = nullptr; // la escribio el GS (contexto del GS)
        GLsync leida = nullptr; // la ventana ya lanzo su copia (contexto de la ventana)
        uint32_t ancho = 0, alto = 0, esc = 1, fbp = 0;
        uint64_t serie = 0;
    };
    AltaGpu g_altaGpu[2];
    int g_altaGpuUlt = -1;

    // ------------------------------------------------------------------------------------------- utilidades
    // SFN diagnostico (13-11): operaciones del GS que tardan 40 ms o mas (parones que se ven y que cortan la musica).
    struct SfnAtasco
    {
        const char *nombre;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        explicit SfnAtasco(const char *n) : nombre(n) {}
        ~SfnAtasco()
        {
            const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (ms >= 40)
                std::fprintf(stderr, "[sfn:atasco] GS %s %lld ms\n", nombre, ms);
        }
    };
    constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
    constexpr uint32_t kPaginaBytes = 8192u;
    constexpr uint32_t kPaginas = kVramBytes / kPaginaBytes;
    constexpr uint32_t kPT = 84u;           // uints por primitiva (como PT en el shader)
    constexpr uint32_t kMaxPrims = 8192u;   // primitivas por lote
    constexpr uint32_t kRanurasClut = 2048u; // versiones de paleta en la GPU
    // Baldosas: 16x16 pixeles a resolucion nativa; con resolucion interna, 16 / ESC pixeles de lado (8, 5, 4; a x3, 8 con el
    // programa de 24x24 hilos), para
    // que cada grupo de trabajo siga cubriendo unas 16x16 muestras y solo recorra las primitivas que le tocan.
    constexpr int kBaldosaMin = 4;
    constexpr int kBaldosasLado = 2048 / kBaldosaMin;

    uint32_t fbits(float f)
    {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        return u;
    }

    // Rango de VRAM (bytes, por exceso, paginas completas) de un buffer (como sfnBufferRange del backend de CPU).
    void rangoBuffer(uint32_t baseBytes, uint32_t psm, uint32_t ancho64, uint32_t alto, uint32_t &lo, uint32_t &hi)
    {
        uint32_t pw = 64u, ph = 32u;
        switch (psm & 0x3Fu)
        {
        case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: pw = 64u; ph = 64u; break;
        case 0x13u: pw = 128u; ph = 64u; break;
        case 0x14u: pw = 128u; ph = 128u; break;
        default: break;
        }
        const uint32_t porFila = std::max<uint32_t>((std::max<uint32_t>(ancho64, 1u) * 64u + pw - 1u) / pw, 1u);
        const uint32_t filas = std::max<uint32_t>((alto + ph - 1u) / ph, 1u);
        lo = baseBytes;
        hi = baseBytes + porFila * filas * kPaginaBytes;
    }

    bool solapa(uint32_t aLo, uint32_t aHi, uint32_t bLo, uint32_t bHi) { return aLo < bHi && bLo < aHi; }

    struct Rango
    {
        uint32_t lo, hi;
        // SFN (12-11): bits de cada palabra de 32 bits de la VRAM que se tocan (escritura) o se leen (textura). El juego
        // guarda texturas de 8 bits en el byte alto del buffer de color (FBMSK = 0xFF000000) y del de Z (Z de 24 bits):
        // comparten memoria con lo que se dibuja, pero no bits. Solo vale para formatos de palabra entera; el resto, todo.
        uint32_t bits = 0xFFFFFFFFu;
    };
}

struct GSGpuBackend::Impl
{
    GSCpuBackend cpu;                    // trabaja sobre la copia de la CPU (y sustituye a la GPU si no la hay)
    std::unique_ptr<GSCpuBackend> sombra; // modo comprobacion
    std::vector<uint8_t> sombraVram;
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0;
    mutable std::mutex mtx; // protege la copia de la CPU

    // Estado de la GPU (solo hilo del GS)
    bool activo = false, fallo = false;
    std::thread::id hiloGl{};
    Gl gl{};
    GLuint progDibujo = 0, progSubida = 0, progCopia = 0, progClut = 0, progReducir = 0, progExpandir = 0, progExtraer = 0;
    // SFN (9-11): a x3 el programa de 16x16 hilos usaba baldosas de 5 pixeles (15x15 submuestras: 31 de 256 hilos sin
    // trabajo) y repartia cada primitiva de pantalla completa en ~11500 listas. progDibujo24 es el mismo shader con
    // grupos de 24x24 hilos y baldosas de 8 pixeles (24x24 submuestras: todos trabajan, 2,6 veces menos baldosas). Cada
    // submuestra se calcula con el mismo codigo, solo cambia que hilo la lleva. sfn_dibujo16.txt vuelve al de 16x16;
    // sfn_gpu_check24.txt dibuja cada lote con los dos y compara la VRAM ampliada entera.
    GLuint progDibujo24 = 0, progComparar = 0, bufVramB = 0, bufCmp = 0;
    // SFN (17-11): con los datos de las primitivas en memoria compartida y sin memoria local, el de 16x16 va ~7 % mas
    // rapido a x3 que el de 24x24 (zona exigente: ~15,9 frente a ~17,1 ms de dibujo por fotograma; el shader usa muchos
    // registros y en grupos pequenos caben mas a la vez). Mismo resultado (sfn_gpu_check24.txt: 20 000 lotes, 0
    // diferencias). Ahora el de 16x16 es el normal; sfn_dibujo24.txt vuelve al de 24x24.
    const bool sin24 = existe("sfn_dibujo16.txt") || !existe("sfn_dibujo24.txt");
    const bool check24 = existe("sfn_gpu_check24.txt");
    uint64_t check24Lotes = 0, check24Mal = 0;
    bool usa24() const { return esc == 3u && progDibujo24 != 0u && !sin24 && !check24; }
    // SFN (16-11, prueba): sfn_gs_rapido_alterna.txt con un numero N: el dibujo con SFN_RAPIDO (ver compilar) se enciende
    // y apaga cada N lecturas del mando, para comparar fps y tiempo de GPU en la misma pasada ([sfn:rapido-ab]).
    // progDibujoA / progDibujo24A son los mismos programas sin SFN_RAPIDO.
    GLuint progDibujoA = 0, progDibujo24A = 0;
    const int rapidoAlterna = [] { int n = 0; if (FILE *f = std::fopen("sfn_gs_rapido_alterna.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 0; std::fclose(f); } return std::max(0, n); }();
    bool rapidoOn = true;
    uint32_t rapidoN = 0;
    std::chrono::steady_clock::time_point rapidoT = std::chrono::steady_clock::now();
    GLuint progDib() const
    {
        const bool viejo = rapidoAlterna > 0 && !rapidoOn;
        if (usa24())
            return viejo && progDibujo24A ? progDibujo24A : progDibujo24;
        return viejo && progDibujoA ? progDibujoA : progDibujo;
    }
    // SFN (16-11): tiempo de GPU del dibujo medido con consultas GL_TIME_ELAPSED (sin glFinish: no cambia el ritmo).
    // Linea [sfn:gpu-reloj] cada 5 s con los ms de GPU por fotograma. sfn_gpu_reloj_off.txt lo quita.
    const bool relojOn = !existe("sfn_gpu_reloj_off.txt");
    static constexpr int kConsultas = 64;
    GLuint consultas[kConsultas]{};
    int cBucket[kConsultas]{};
    std::vector<int> cPendientes; // indices en orden de emision
    int cSig = 0;
    bool cCreadas = false;
    double relojMs[2] = {0.0, 0.0}; // por mitad de la alternancia (1 = rapido); sin alternancia, todo en [1]
    uint32_t relojFot[2] = {0u, 0u};
    double relojMsAb[2] = {0.0, 0.0};
    uint32_t relojFotAb[2] = {0u, 0u};
    int relojBucket() const { return (rapidoAlterna > 0 && !rapidoOn) ? 0 : 1; }
    void relojRecoger(bool todas)
    {
        size_t i = 0;
        for (; i < cPendientes.size(); ++i)
        {
            const int q = cPendientes[i];
            if (!todas)
            {
                GLint listo = 0;
                gl.GetQueryObjectiv(consultas[q], 0x8867u /* GL_QUERY_RESULT_AVAILABLE */, &listo);
                if (!listo)
                    break;
            }
            GLuint64 ns = 0;
            gl.GetQueryObjectui64v(consultas[q], 0x8866u /* GL_QUERY_RESULT */, &ns);
            relojMs[cBucket[q]] += ns * 1e-6;
            relojMsAb[cBucket[q]] += ns * 1e-6;
        }
        cPendientes.erase(cPendientes.begin(), cPendientes.begin() + static_cast<std::ptrdiff_t>(i));
    }
    int relojEmpezar()
    {
        if (!relojOn || !gl.GenQueries || !gl.BeginQuery || !gl.EndQuery || !gl.GetQueryObjectiv || !gl.GetQueryObjectui64v)
            return -1;
        if (!cCreadas)
        {
            gl.GenQueries(kConsultas, consultas);
            cCreadas = true;
        }
        relojRecoger(false);
        if (cPendientes.size() >= static_cast<size_t>(kConsultas))
            relojRecoger(true); // todas ocupadas: se espera a la mas antigua (no deberia pasar: hay 2 lotes en vuelo)
        const int q = cSig;
        cSig = (cSig + 1) % kConsultas;
        cBucket[q] = relojBucket();
        gl.BeginQuery(0x88BFu /* GL_TIME_ELAPSED */, consultas[q]);
        return q;
    }
    void relojTerminar(int q)
    {
        if (q < 0)
            return;
        gl.EndQuery(0x88BFu);
        cPendientes.push_back(q);
    }
    void rapidoFotograma()
    {
        ++relojFot[relojBucket()];
        ++relojFotAb[relojBucket()];
        if (rapidoAlterna <= 0)
            return;
        extern std::atomic<uint32_t> g_sfnLecturaMando;
        const bool on = ((g_sfnLecturaMando.load(std::memory_order_relaxed) / static_cast<uint32_t>(rapidoAlterna)) & 1u) != 0u;
        ++rapidoN;
        if (on == rapidoOn)
            return;
        const auto ahora = std::chrono::steady_clock::now();
        const int k = rapidoOn ? 1 : 0;
        if (rapidoAlterna >= 30)
        {
            // Con la hora del reloj del sistema, para cruzarla con el uso de GPU de nvidia-smi (medir_gpu.ps1).
            const std::time_t ahoraSis = std::time(nullptr);
            char hora[16] = "";
            if (const std::tm *tm = std::localtime(&ahoraSis))
                std::strftime(hora, sizeof hora, "%H:%M:%S", tm);
            std::fprintf(stderr, "[sfn:rapido-ab] fin=%s rapido=%d fps=%.2f gpu_dibujo=%.2f ms/fotograma\n", hora, rapidoOn ? 1 : 0,
                         rapidoN / std::chrono::duration<double>(ahora - rapidoT).count(),
                         relojFotAb[k] ? relojMsAb[k] / relojFotAb[k] : 0.0);
        }
        relojMsAb[k] = 0.0;
        relojFotAb[k] = 0u;
        rapidoT = ahora;
        rapidoN = 0;
        rapidoOn = on;
    }
    GLuint bufVram = 0, bufTablas = 0, bufPrims = 0, bufCluts = 0, bufBaldosas = 0, bufLista = 0, bufDatos = 0;
    // SFN (8-11): texto en alta resolucion (hd_font.bin, generado por traduccion\herramientas\texto_hd.ps1).
    // El juego dibuja cada letra como un sprite que lee un cache de glifos T4 de 128x128 (20 px de alto). Se lleva en
    // la CPU una copia de esas texturas T4 (de las subidas), se reconoce la letra por un hash de su rectangulo y el
    // shader la dibuja desde una version 4 veces mas fina, con la paleta del juego. sfn_sin_texto_hd.txt lo desactiva.
    GLuint bufTextoHd = 0;
    uint32_t hdLado = 0;
    std::unordered_map<uint64_t, uint32_t> hdIndice;
    std::unordered_map<uint32_t, std::vector<uint8_t>> sombraT4; // tbp -> 128x128 indices (0-15)
    uint64_t hdSi = 0, hdNo = 0;

    // ------------------------------------------------------------------------------- texturas mejoradas (20-11)
    // Opcion "texturas" (0 originales, 1 mejoradas). Paquete: textures_hd\<hash datos>_<hash paleta>.png, cada textura 4
    // veces mas grande, generado en el PC del jugador con herramientas_texturas\ (extraer_texturas.ps1 +
    // crear_paquete.ps1) a partir de su disco; no forma parte del ejecutable. Las claves son FNV-1a de 64 bits de los
    // bytes que el juego sube (datos de la textura, preparados para subirse como CT32, y su paleta): ver
    // herramientas_texturas\LEEME.md. El reconocimiento usa la cache de subidas (subidasHechas), que ya deja de valer en
    // cuanto el juego dibuja, copia o sube encima: lo que el juego genera en la VRAM nunca se sustituye.
    // Un hilo lee los PNG; el hilo del GS los sube a bufTexHd (3 niveles: x4, x2, x1) con un presupuesto fijo y, si se
    // llena, lo vacia y vuelve a pedir lo que se use. Mientras una textura no esta cargada se dibuja la original.
    // sfn_texturas_alterna.txt con N: encendidas cuando (lectura del mando / N) es impar (comparar en la misma pasada).
    struct ClaveHd
    {
        uint64_t datos = 0, paleta = 0;
        bool operator==(const ClaveHd &o) const { return datos == o.datos && paleta == o.paleta; }
    };
    struct HashClaveHd
    {
        size_t operator()(const ClaveHd &k) const { return static_cast<size_t>(k.datos ^ (k.paleta * 0x9E3779B97F4A7C15ull)); }
    };
    struct EntradaHd
    {
        int estado = 0;        // 0 sin cargar, 1 pedida al hilo, 2 en la GPU, 3 fallo (no se vuelve a pedir)
        uint32_t ranura = 0;   // en texHdTabla (estado 2)
        uint32_t ancho = 0, alto = 0; // de la textura original (ancho y alto del PNG / 4)
    };
    struct CargaHd
    {
        ClaveHd clave;
        std::vector<uint32_t> texeles; // niveles 0, 1 y 2 seguidos
        uint32_t ancho = 0, alto = 0;  // nivel 0
    };
    static constexpr uint32_t kHdMaxRanuras = 16384u;
    std::unordered_map<ClaveHd, EntradaHd, HashClaveHd> hdPaquete;
    bool hdIndiceHecho = false;
    GLuint bufTexHd = 0, bufTexHdTabla = 0;
    size_t hdCapacidad = 0, hdUsado = 0; // en uints
    uint32_t hdRanuras = 0;
    std::mutex hdMutex;
    std::condition_variable hdCv;
    std::vector<std::pair<ClaveHd, std::string>> hdPedidas; // para el hilo
    std::vector<CargaHd> hdListas;                          // del hilo, para subir
    bool hdSalir = false;
    std::thread hdHilo;
    struct HiloHdFin
    {
        Impl *m;
        ~HiloHdFin()
        {
            {
                std::lock_guard<std::mutex> l(m->hdMutex);
                m->hdSalir = true;
            }
            m->hdCv.notify_all();
            if (m->hdHilo.joinable())
                m->hdHilo.join();
        }
    } hdFin{this};
    // Cache del reconocimiento (se vacia cuando cambian las subidas guardadas o el paquete en la GPU).
    struct UsoHd
    {
        uint32_t tbp, psm, tw, th, cbp, cpsm;
        bool operator==(const UsoHd &o) const { return tbp == o.tbp && psm == o.psm && tw == o.tw && th == o.th && cbp == o.cbp && cpsm == o.cpsm; }
    };
    struct HashUsoHd
    {
        size_t operator()(const UsoHd &u) const { return (static_cast<size_t>(u.tbp) * 131u + u.psm) * 1000003u + (u.cbp * 7u + u.tw * 3u + u.th + u.cpsm * 11u); }
    };
    std::unordered_map<UsoHd, int64_t, HashUsoHd> hdUsos; // -1 no hay reemplazo; si no, indice de la clave (ver hdUsoClave)
    std::vector<ClaveHd> hdUsoClave;
    uint64_t hdUsosGen = 0, hdGenGpu = 1;
    // SFN 22-11 (aligerar el hilo del GS; sfn_gs_ligero_off.txt = como antes). Perfil con ventana a x3 (1,4 millones de
    // primitivas/s): ~7 % del hilo leyendo el reloj para los informes de cada 5 s (3 veces por primitiva), ~4 % en el
    // cerrojo de las texturas HD (una vez por primitiva) y busquedas en tablas repetidas para la misma textura. Mismo
    // resultado de dibujo; ver Submit, marcarTexturaHd, subirListasHd, prepararPrim y anadirPrim.
    const bool ligero = !existe("sfn_gs_ligero_off.txt");
    // sfn_gs_ligero_check.txt (pruebas): ademas hace las cuentas de antes y cuenta las diferencias ([sfn:ligero-check]).
    const bool ligeroCheck = ligero && existe("sfn_gs_ligero_check.txt");
    uint64_t chkBaldosas = 0, chkBaldosasMal = 0, chkHd = 0, chkHdMal = 0, chkMinMax = 0, chkMinMaxMal = 0;
    std::atomic<bool> hdHayListas{false}; // el hilo de carga ha dejado algo en hdListas
    UsoHd ultUsoHd{~0u, ~0u, 0u, 0u, 0u, 0u};
    uint64_t ultUsoHdGen = ~0ull;
    int64_t ultUsoHdR = -1;
    EntradaHd *ultEntradaHd = nullptr; // (los nodos de hdPaquete no se mueven)
    uint32_t contInforme = 0;
    std::vector<float> esqW; // pesos en las esquinas de la rejilla de baldosas (anadirPrim)
    uint64_t hdPrimsSi = 0, hdPrimsCargando = 0, hdPrimsSinPaquete = 0, hdPrimsSinSubida = 0, hdCargadas = 0, hdVaciados = 0;
    std::chrono::steady_clock::time_point hdT = std::chrono::steady_clock::now();
    const int hdAlterna = [] { int n = 0; if (FILE *f = std::fopen("sfn_texturas_alterna.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 0; std::fclose(f); } return std::max(0, n); }();
    const bool hdFaltan = existe("sfn_texturas_faltan.txt"); // registro de las claves reconocidas que no estan en el paquete
    std::unordered_map<ClaveHd, int, HashClaveHd> hdFaltanVistas;
    // Diagnostico: sfn_texturas_nivel.txt con 0, 1 o 2 fija el nivel de detalle; sfn_texturas_tinte.txt tine de rojo lo
    // sustituido (para ver que primitivas usan el paquete).
    const int hdNivelFijo = [] { int n = -1; if (FILE *f = std::fopen("sfn_texturas_nivel.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = -1; std::fclose(f); } return std::clamp(n, -1, 2); }();
    const bool hdTinte = existe("sfn_texturas_tinte.txt");
    uint64_t hdNiveles[3] = {};
    // sfn_texturas_rechazos.txt: registra una vez cada uso de textura que no se sustituye, con el motivo y las subidas que
    // hay en su base y en la de su paleta (para saber por que una textura sale original).
    const bool hdRechazos = existe("sfn_texturas_rechazos.txt");
    std::unordered_map<uint64_t, int> hdRechazosVistos;
    uint64_t hdPrimsFormato = 0;
    void rechazoHd(const char *motivo, const GSPrimitiveBatch &b)
    {
        if (!hdRechazos || hdRechazosVistos.size() >= 600u)
            return;
        const auto &ctx = b.state.context;
        const auto &t = ctx.tex0;
        const uint64_t k = (static_cast<uint64_t>(t.tbp0) << 40) ^ (static_cast<uint64_t>(t.cbp) << 20) ^ (static_cast<uint64_t>(t.psm) << 12) ^
                           (static_cast<uint64_t>(t.cpsm) << 6) ^ (static_cast<uint64_t>(b.state.textureWidth) << 50) ^ (static_cast<uint64_t>(b.state.textureHeight) << 30) ^
                           (static_cast<uint64_t>(t.csa) << 1) ^ fnv1a(reinterpret_cast<const uint8_t *>(motivo), std::strlen(motivo));
        if (!hdRechazosVistos.emplace(k, 1).second)
            return;
        std::string s;
        char l[200];
        for (const uint32_t bp : {static_cast<uint32_t>(t.tbp0), static_cast<uint32_t>(t.cbp)})
        {
            s += bp == t.tbp0 ? " | en tbp:" : " | en cbp:";
            int n = 0;
            for (SubidaHecha &e : subidasHechas)
                if (e.dbp == bp && n++ < 4)
                {
                    if (!e.fnvHecho)
                    {
                        e.fnv = fnv1a(e.datos.data(), e.datos.size());
                        e.fnvHecho = true;
                    }
                    std::snprintf(l, sizeof(l), " [psm=%x %u,%u %ux%u %zuB v=%d m=%d fnv=%016llx]", e.psm, e.x, e.y, e.w, e.h, e.datos.size(), e.valida ? 1 : 0, e.motivo,
                                  (unsigned long long)e.fnv);
                    s += l;
                }
        }
        std::fprintf(stderr, "[sfn:texhd-rechazo] %s tbp=%x psm=%x %ux%u cbp=%x cpsm=%x csm=%u csa=%u clamp=%x%s\n", motivo, t.tbp0, t.psm, (unsigned)b.state.textureWidth,
                     (unsigned)b.state.textureHeight, t.cbp, t.cpsm, (unsigned)t.csm, (unsigned)t.csa, (unsigned)(ctx.clamp & 15u), s.c_str());
    }

    bool texturasHdActivas() const
    {
        if (hdAlterna > 0)
        {
            extern std::atomic<uint32_t> g_sfnLecturaMando;
            return ((g_sfnLecturaMando.load(std::memory_order_relaxed) / static_cast<uint32_t>(hdAlterna)) & 1u) != 0u;
        }
        return sfnOpciones().texturas == 1;
    }

    static uint64_t fnv1a(const uint8_t *d, size_t n)
    {
        uint64_t h = 14695981039346656037ull;
        for (size_t i = 0; i < n; ++i)
        {
            h ^= d[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    // Lista de texturas del paquete (solo los nombres; se cargan al usarse). Se hace la primera vez que hace falta.
    void indiceHd()
    {
        if (hdIndiceHecho)
            return;
        hdIndiceHecho = true;
        std::error_code ec;
        for (const auto &e : std::filesystem::directory_iterator("textures_hd", ec))
        {
            const std::string n = e.path().filename().string();
            if (n.size() != 37u || n.compare(33, 4, ".png") != 0 || n[16] != '_')
                continue;
            ClaveHd k;
            char *fin = nullptr;
            k.datos = std::strtoull(n.substr(0, 16).c_str(), &fin, 16);
            k.paleta = std::strtoull(n.substr(17, 16).c_str(), &fin, 16);
            hdPaquete.emplace(k, EntradaHd{});
        }
        std::fprintf(stderr, "[sfn:texhd] paquete textures_hd: %zu texturas\n", hdPaquete.size());
        if (hdPaquete.empty())
            return;
        // Presupuesto en la GPU: 512 MB de texeles (sfn_texturas_mb.txt lo cambia, para pruebas).
        int mb = 512;
        if (FILE *f = std::fopen("sfn_texturas_mb.txt", "r"))
        {
            if (std::fscanf(f, "%d", &mb) != 1)
                mb = 512;
            std::fclose(f);
        }
        hdCapacidad = static_cast<size_t>(std::clamp(mb, 64, 1536)) << 18; // MB -> uints
        bufTexHd = crearBuffer(static_cast<GLsizeiptr>(hdCapacidad * 4u), nullptr);
        bufTexHdTabla = crearBuffer(kHdMaxRanuras * 16u, nullptr);
        hdHilo = std::thread([this] { hiloHd(); });
    }

    // Hilo que lee los PNG: RGBA de 8 bits, alfa a la escala del GS (0-0x80) y niveles x2 y x1 (media de 2x2).
    void hiloHd()
    {
        for (;;)
        {
            std::pair<ClaveHd, std::string> p;
            {
                std::unique_lock<std::mutex> l(hdMutex);
                hdCv.wait(l, [&] { return hdSalir || !hdPedidas.empty(); });
                if (hdSalir)
                    return;
                p = std::move(hdPedidas.back());
                hdPedidas.pop_back();
            }
            CargaHd c;
            c.clave = p.first;
            std::vector<uint8_t> fichero;
            if (FILE *f = std::fopen(p.second.c_str(), "rb"))
            {
                std::fseek(f, 0, SEEK_END);
                const long n = std::ftell(f);
                std::fseek(f, 0, SEEK_SET);
                if (n > 0 && n < (64l << 20))
                {
                    fichero.resize(static_cast<size_t>(n));
                    if (std::fread(fichero.data(), 1, fichero.size(), f) != fichero.size())
                        fichero.clear();
                }
                std::fclose(f);
            }
            int w = 0, h = 0, comp = 0;
            unsigned char *px = fichero.empty() ? nullptr : stbi_load_from_memory(fichero.data(), static_cast<int>(fichero.size()), &w, &h, &comp, 4);
            // Ancho y alto potencias de 2 (como las texturas del GS) y como mucho 4096.
            const bool vale = px && w >= 4 && h >= 4 && w <= 4096 && h <= 4096 && (w & (w - 1)) == 0 && (h & (h - 1)) == 0;
            if (vale)
            {
                c.ancho = static_cast<uint32_t>(w);
                c.alto = static_cast<uint32_t>(h);
                const size_t n0 = static_cast<size_t>(w) * h;
                c.texeles.resize(n0 + n0 / 4u + n0 / 16u);
                uint32_t *t = c.texeles.data();
                for (size_t i = 0; i < n0; ++i)
                {
                    const unsigned char *q = px + i * 4u;
                    t[i] = q[0] | (q[1] << 8) | (q[2] << 16) | (static_cast<uint32_t>((q[3] + 1u) >> 1) << 24);
                }
                uint32_t *ant = t, aw = c.ancho, ah = c.alto;
                uint32_t *sig = t + n0;
                for (int nivel = 1; nivel <= 2; ++nivel)
                {
                    const uint32_t nw = aw / 2u, nh = ah / 2u;
                    for (uint32_t y = 0; y < nh; ++y)
                        for (uint32_t x = 0; x < nw; ++x)
                        {
                            const uint32_t a = ant[(2u * y) * aw + 2u * x], b2 = ant[(2u * y) * aw + 2u * x + 1u];
                            const uint32_t c2 = ant[(2u * y + 1u) * aw + 2u * x], d = ant[(2u * y + 1u) * aw + 2u * x + 1u];
                            uint32_t r = 0;
                            for (uint32_t s = 0; s < 32u; s += 8u)
                                r |= ((((a >> s) & 255u) + ((b2 >> s) & 255u) + ((c2 >> s) & 255u) + ((d >> s) & 255u) + 2u) / 4u) << s;
                            sig[y * nw + x] = r;
                        }
                    ant = sig;
                    sig += static_cast<size_t>(nw) * nh;
                    aw = nw;
                    ah = nh;
                }
            }
            if (px)
                stbi_image_free(px);
            std::lock_guard<std::mutex> l(hdMutex);
            hdListas.push_back(std::move(c)); // sin texeles = fallo
            hdHayListas.store(true, std::memory_order_release);
        }
    }

    // Hilo del GS: sube a la GPU lo que el hilo ya ha leido (como mucho ~24 MB por llamada, para no dar tirones).
    void subirListasHd()
    {
        if (ligero && !hdHayListas.load(std::memory_order_acquire))
            return; // SFN 22-11: sin coger el cerrojo en cada primitiva
        std::vector<CargaHd> listas;
        {
            std::unique_lock<std::mutex> l(hdMutex, std::try_to_lock);
            if (!l.owns_lock())
                return;
            if (hdListas.empty())
            {
                hdHayListas.store(false, std::memory_order_relaxed);
                return;
            }
            size_t bytes = 0, n = 0;
            while (n < hdListas.size() && bytes < (24u << 20))
                bytes += hdListas[n++].texeles.size() * 4u;
            listas.assign(std::make_move_iterator(hdListas.begin()), std::make_move_iterator(hdListas.begin() + static_cast<std::ptrdiff_t>(n)));
            hdListas.erase(hdListas.begin(), hdListas.begin() + static_cast<std::ptrdiff_t>(n));
        }
        for (CargaHd &c : listas)
        {
            auto it = hdPaquete.find(c.clave);
            if (it == hdPaquete.end())
                continue;
            if (c.texeles.empty() || c.texeles.size() > hdCapacidad)
            {
                it->second.estado = 3;
                std::fprintf(stderr, "[sfn:texhd] no se pudo leer textures_hd\\%016llx_%016llx.png\n", (unsigned long long)c.clave.datos, (unsigned long long)c.clave.paleta);
                continue;
            }
            if (hdUsado + c.texeles.size() > hdCapacidad || hdRanuras >= kHdMaxRanuras)
            {
                // Lleno: lo pendiente del lote usa ranuras que se van a pisar; se dibuja y se vacia todo.
                dibujarLote(0);
                for (auto &e : hdPaquete)
                    if (e.second.estado == 2)
                        e.second.estado = 0;
                hdUsado = 0;
                hdRanuras = 0;
                ++hdGenGpu;
                ++hdVaciados;
            }
            const uint32_t ranura = hdRanuras++;
            const uint32_t fila[4] = {static_cast<uint32_t>(hdUsado), c.ancho, c.alto, 0u};
            gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufTexHd);
            gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, static_cast<GLintptr>(hdUsado * 4u), static_cast<GLsizeiptr>(c.texeles.size() * 4u), c.texeles.data());
            gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufTexHdTabla);
            gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, static_cast<GLintptr>(ranura * 16u), 16, fila);
            hdUsado += c.texeles.size();
            it->second.estado = 2;
            it->second.ranura = ranura;
            it->second.ancho = c.ancho / 4u;
            it->second.alto = c.alto / 4u;
            ++hdCargadas;
            ++hdGenGpu;
        }
    }

    // Subida guardada y vigente que empieza en el bloque bp con exactamente esos bytes (texturas del paquete: siempre en
    // la esquina 0,0 de su base). Devuelve false si no hay.
    bool fnvSubida(uint32_t bp, uint32_t psmSubida, size_t bytes, uint64_t &fnv)
    {
        for (SubidaHecha &e : subidasHechas)
            if (e.valida && e.dbp == bp && e.psm == psmSubida && e.x == 0u && e.y == 0u && e.datos.size() == bytes)
            {
                if (!e.fnvHecho)
                {
                    e.fnv = fnv1a(e.datos.data(), e.datos.size());
                    e.fnvHecho = true;
                }
                e.usada = ++subidasReloj; // 22-11: no quitarla de la cache mientras se use (ver subidaGuardar)
                fnv = e.fnv;
                return true;
            }
        return false;
    }

    // Primitiva con textura: si su textura y su paleta son subidas reconocibles y el paquete tiene su version mejorada
    // cargada, reg[47] = ranura + 1 | nivel << 28. Si aun no esta cargada, se pide al hilo.
    void marcarTexturaHd(const GSPrimitiveBatch &b, uint32_t *reg)
    {
        const auto &st = b.state;
        const auto &ctx = st.context;
        if (!st.prim.tme || reg[44] != 0u || !texturasHdActivas())
            return;
        indiceHd();
        if (hdPaquete.empty())
            return;
        subirListasHd();
        const uint32_t psm = ctx.tex0.psm, cpsm = ctx.tex0.cpsm;
        const bool ocho = psm == GS_PSM_T8 || psm == GS_PSM_T8H, cuatro = psm == GS_PSM_T4 || psm == GS_PSM_T4HL;
        const bool directa = psm == GS_PSM_CT32 || psm == GS_PSM_CT24; // color directo, sin paleta
        const bool paletaVale = (cpsm == GS_PSM_CT32 || cpsm == GS_PSM_CT24 || cpsm == GS_PSM_CT16) && ctx.tex0.csm == 0u && ctx.tex0.csa == 0u;
        if (!directa && (!(ocho || cuatro) || !paletaVale))
        {
            ++hdPrimsFormato;
            rechazoHd("formato", b);
            return;
        }
        const uint32_t wms = static_cast<uint32_t>(ctx.clamp) & 3u, wmt = static_cast<uint32_t>(ctx.clamp >> 2) & 3u;
        if (wms >= 2u || wmt >= 2u) // REGION_CLAMP / REGION_REPEAT: la original
        {
            ++hdPrimsFormato;
            rechazoHd("region", b);
            return;
        }
        const uint32_t tw = static_cast<uint32_t>(st.textureWidth), th = static_cast<uint32_t>(st.textureHeight);
        if (tw == 0u || th == 0u)
            return;
        if (hdUsosGen != genSubidas + (hdGenGpu << 40))
        {
            hdUsos.clear();
            hdUsoClave.clear();
            hdUsosGen = genSubidas + (hdGenGpu << 40);
        }
        const UsoHd uso{ctx.tex0.tbp0, psm, tw, th, ctx.tex0.cbp, cpsm};
        // SFN 22-11 (ligero): la misma textura que la primitiva anterior (lo normal: cientos seguidas) y las tablas sin
        // cambios desde entonces -> mismo resultado sin buscar en hdUsos ni en hdPaquete.
        const bool repetida = ligero && ultUsoHdGen == hdUsosGen && uso == ultUsoHd;
        int64_t usoR = ultUsoHdR;
        if (repetida && ligeroCheck)
        {
            ++chkHd;
            const auto uc = hdUsos.find(uso);
            if (uc == hdUsos.end() || uc->second != usoR ||
                (usoR >= 0 && &hdPaquete[hdUsoClave[static_cast<size_t>(usoR)]] != ultEntradaHd))
                ++chkHdMal;
        }
        if (!repetida)
        {
        auto u = hdUsos.find(uso);
        if (u == hdUsos.end())
        {
            // T8 y T4 del paquete se suben como CT32; T8H, T4HL, CT32 y CT24, con su formato. Paleta: CT32, CT24 o CT16 de
            // 256 o 16 colores. Color directo: sin paleta (clave de paleta 0, como en el indice del extractor).
            const uint32_t bits = directa ? (psm == GS_PSM_CT32 ? 32u : 24u) : (ocho ? 8u : 4u);
            const size_t bytesDatos = static_cast<size_t>(tw) * th * bits / 8u;
            const uint32_t psmSubida = (psm == GS_PSM_T8 || psm == GS_PSM_T4) ? GS_PSM_CT32 : psm;
            const size_t bytesPaleta = (ocho ? 256u : 16u) * (cpsm == GS_PSM_CT32 ? 4u : (cpsm == GS_PSM_CT24 ? 3u : 2u));
            uint64_t fd = 0, fp = 0;
            int64_t r = -1;
            if (fnvSubida(ctx.tex0.tbp0, psmSubida, bytesDatos, fd) && (directa || fnvSubida(ctx.tex0.cbp, cpsm, bytesPaleta, fp)))
            {
                const ClaveHd c{fd, fp};
                if (hdPaquete.count(c))
                {
                    hdUsoClave.push_back(c);
                    r = static_cast<int64_t>(hdUsoClave.size() - 1u);
                }
                else
                {
                    r = -2; // datos y paleta reconocibles, pero no estan en el paquete
                    if (hdFaltan && hdFaltanVistas.size() < 2000u && hdFaltanVistas.emplace(c, 1).second)
                        std::fprintf(stderr, "[sfn:texhd-falta] tbp=%x psm=%x %ux%u cbp=%x cpsm=%x clave=%016llx_%016llx\n", ctx.tex0.tbp0, psm, tw, th,
                                     ctx.tex0.cbp, cpsm, (unsigned long long)fd, (unsigned long long)fp);
                }
            }
            u = hdUsos.emplace(uso, r).first;
        }
        usoR = u->second;
        ultEntradaHd = usoR >= 0 ? &hdPaquete[hdUsoClave[static_cast<size_t>(usoR)]] : nullptr;
        if (ligero)
        {
            ultUsoHd = uso;
            ultUsoHdGen = hdUsosGen;
            ultUsoHdR = usoR;
        }
        }
        if (usoR < 0)
        {
            if (usoR == -2)
                ++hdPrimsSinPaquete;
            else
            {
                ++hdPrimsSinSubida;
                rechazoHd("sin_subida", b);
            }
            return;
        }
        {
            // SFN diagnostico (23-11, sfn_texturas_donde.txt): que textura del paquete se usa y en que zona de la pantalla
            // (rectangulo en pixeles de la PS2 de todas sus primitivas en el buffer de pantalla). Cada ~10 s escribe una
            // linea por textura: [sfn:texhd-donde] clave x0 y0 x1 y1 primitivas. Para buscar la textura de una zona.
            static const bool s_donde = existe("sfn_texturas_donde.txt");
            if (s_donde && ctx.frame.fbw * 64u >= 512u && ctx.frame.fbp == 0u)
            {
                struct Zona { int x0 = 1 << 20, y0 = 1 << 20, x1 = -1, y1 = -1; uint64_t n = 0; };
                static std::unordered_map<ClaveHd, Zona, HashClaveHd> s_zonas;
                static auto s_ultima = std::chrono::steady_clock::now();
                Zona &z = s_zonas[hdUsoClave[static_cast<size_t>(usoR)]];
                z.x0 = std::min(z.x0, static_cast<int>(reg[29])); z.y0 = std::min(z.y0, static_cast<int>(reg[30]));
                z.x1 = std::max(z.x1, static_cast<int>(reg[31])); z.y1 = std::max(z.y1, static_cast<int>(reg[32]));
                ++z.n;
                if (std::chrono::steady_clock::now() - s_ultima > std::chrono::seconds(10))
                {
                    s_ultima = std::chrono::steady_clock::now();
                    for (const auto &e : s_zonas)
                        std::fprintf(stderr, "[sfn:texhd-donde] %016llx_%016llx %d %d %d %d %llu\n", (unsigned long long)e.first.datos,
                                     (unsigned long long)e.first.paleta, e.second.x0, e.second.y0, e.second.x1, e.second.y1,
                                     (unsigned long long)e.second.n);
                    s_zonas.clear();
                }
            }
        }
        const ClaveHd &clave = hdUsoClave[static_cast<size_t>(usoR)];
        EntradaHd &e = *ultEntradaHd;
        if (e.estado == 0)
        {
            char nombre[64];
            std::snprintf(nombre, sizeof(nombre), "textures_hd/%016llx_%016llx.png", (unsigned long long)clave.datos, (unsigned long long)clave.paleta);
            {
                std::lock_guard<std::mutex> l(hdMutex);
                hdPedidas.emplace_back(clave, nombre);
            }
            hdCv.notify_one();
            e.estado = 1;
        }
        if (e.estado != 2)
        {
            ++hdPrimsCargando;
            return;
        }
        if (e.ancho != tw || e.alto != th) // otro tamano con los mismos bytes: la original
        {
            rechazoHd("tamano", b);
            return;
        }
        // Nivel de detalle: texeles de la textura original por pixel de la pantalla original, a partir de los vertices.
        const uint32_t tipo = reg[0] & 7u;
        auto uv = [&](const GSVertex &v, float &uu, float &vv)
        {
            if (st.prim.fst)
            {
                uu = static_cast<float>(v.u) / 16.0f;
                vv = static_cast<float>(v.v) / 16.0f;
            }
            else
            {
                const float q = std::fabs(v.q) > 1.0e-8f ? v.q : 1.0f;
                uu = v.s / q * static_cast<float>(tw);
                vv = v.t / q * static_cast<float>(th);
            }
        };
        float texPorPixel = 1.0f;
        if (tipo == GS_PRIM_SPRITE)
        {
            float u0, v0, u1, v1;
            uv(b.vertices[0], u0, v0);
            uv(b.vertices[1], u1, v1);
            const float dx = std::fabs(b.vertices[1].x - b.vertices[0].x), dy = std::fabs(b.vertices[1].y - b.vertices[0].y);
            texPorPixel = std::max(dx > 0.0f ? std::fabs(u1 - u0) / dx : 1.0f, dy > 0.0f ? std::fabs(v1 - v0) / dy : 1.0f);
        }
        else if (tipo >= 3u && tipo <= 5u)
        {
            float us[3], vs[3];
            for (int k = 0; k < 3; ++k)
                uv(b.vertices[k], us[k], vs[k]);
            const GSVertex &a = b.vertices[0], &bb = b.vertices[1], &c = b.vertices[2];
            const float areaXy = std::fabs((bb.x - a.x) * (c.y - a.y) - (c.x - a.x) * (bb.y - a.y));
            const float areaUv = std::fabs((us[1] - us[0]) * (vs[2] - vs[0]) - (us[2] - us[0]) * (vs[1] - vs[0]));
            if (areaXy > 1.0e-3f)
                texPorPixel = std::sqrt(areaUv / areaXy);
        }
        const float porMuestra = texPorPixel * 4.0f / static_cast<float>(esc); // texeles del nivel 0 por muestra
        uint32_t nivel = porMuestra < 2.0f ? 0u : (porMuestra < 4.0f ? 1u : 2u);
        if (hdNivelFijo >= 0)
            nivel = static_cast<uint32_t>(hdNivelFijo);
        // Alfa (bits 30-31): 0 tal cual (CT32), 1 de TEXA como 24 bits, 2 de TEXA como 16 bits (el PNG lleva 0 = color
        // 0000, 128 = bit 15 apagado, 255 = encendido).
        const uint32_t cpsmUsada = directa ? psm : cpsm;
        const uint32_t modoAlfa = cpsmUsada == GS_PSM_CT24 ? 1u : (cpsmUsada == GS_PSM_CT16 ? 2u : 0u);
        reg[47] = (e.ranura + 1u) | (nivel << 28) | (hdTinte ? 1u << 27 : 0u) | (modoAlfa << 30);
        ++hdPrimsSi;
        ++hdNiveles[nivel];
    }

    void informarTexturasHd()
    {
        if (hdPaquete.empty())
            return;
        const auto ahora = std::chrono::steady_clock::now();
        if (ahora - hdT < std::chrono::seconds(5))
            return;
        hdT = ahora;
        size_t enGpu = 0;
        for (const auto &e : hdPaquete)
            enGpu += e.second.estado == 2 ? 1u : 0u;
        std::fprintf(stderr, "[sfn:texhd] prims: mejoradas=%llu (nivel x4=%llu x2=%llu x1=%llu) cargando=%llu sin_paquete=%llu sin_subida=%llu formato=%llu | en_gpu=%zu (%.0f MB) cargadas=%llu vaciados=%llu\n",
                     (unsigned long long)hdPrimsSi, (unsigned long long)hdNiveles[0], (unsigned long long)hdNiveles[1], (unsigned long long)hdNiveles[2],
                     (unsigned long long)hdPrimsCargando, (unsigned long long)hdPrimsSinPaquete,
                     (unsigned long long)hdPrimsSinSubida, (unsigned long long)hdPrimsFormato, enGpu, hdUsado * 4.0 / 1048576.0, (unsigned long long)hdCargadas,
                     (unsigned long long)hdVaciados);
        hdPrimsSi = hdPrimsCargando = hdPrimsSinPaquete = hdPrimsSinSubida = hdPrimsFormato = hdCargadas = 0;
        hdNiveles[0] = hdNiveles[1] = hdNiveles[2] = 0;
    }
    GLuint bufNativa = 0, bufSalida = 0;
    GLint uSub[9]{}, uCop[14]{}, uClut[10]{}, uExp[2]{}, uExt[5]{};

    // Resolucion interna: cada palabra de la VRAM tiene esc*esc copias en la GPU (ver gs_gpu_shaders.inl). Paginas
    // que el juego ha dibujado (sus texturas se leen en la rejilla fina) frente a las subidas desde la CPU.
    uint32_t esc = 1;
    int baldosa = 16; // lado de la baldosa en pixeles (16 / esc)
    std::vector<uint8_t> paginaAlta = std::vector<uint8_t>(kPaginas, 0);
    size_t bytesSalida = 0;

    // Copias a la CPU sin esperar a la GPU (si hay glBufferStorage): los shaders escriben en buffers de la memoria del
    // PC mapeados para siempre, y una valla dice cuando estan listos. Antes, cada descarga paraba el hilo del GS hasta
    // que la GPU terminaba todo lo pendiente.
    bool asincrono = false;
    GLuint stagNativa = 0;
    const uint8_t *mapNativa = nullptr;
    GLsync vallaNativa = nullptr;
    std::vector<uint8_t> subidaTrasPedir = std::vector<uint8_t>(kPaginas, 0); // subidas desde la CPU despues de lanzar la descarga
    static constexpr size_t kBytesSalidaMax = 2560u * 2048u * 4u;
    GLuint stagSalida[2]{};
    const uint8_t *mapSalida[2]{};
    GLsync vallaSalida[2]{};
    uint32_t metaSalida[2][4]{};
    uint64_t ordenSalida[2]{}, contSalida = 0;
    int sigSalida = 0;

    // Lote pendiente
    std::vector<uint32_t> prims;
    uint32_t nPrims = 0;
    std::vector<std::vector<uint32_t>> porBaldosa = std::vector<std::vector<uint32_t>>(kBaldosasLado * kBaldosasLado);
    std::vector<uint32_t> baldosasUsadas;
    std::vector<Rango> loteEscribe, loteLee; // rangos de VRAM que el lote escribe (color/Z) y lee (texturas)
    struct Buf
    {
        uint32_t lo, hi;
        uint64_t clave; // base, ancho y formato del buffer
    };
    std::vector<Buf> loteBufs;
    void anadirBuf(const Rango &r, uint64_t clave)
    {
        for (const Buf &e : loteBufs)
            if (e.lo == r.lo && e.hi == r.hi && e.clave == clave)
                return;
        loteBufs.push_back({r.lo, r.hi, clave});
    }
    std::vector<uint32_t> balInfo, balLista;

    // Paleta
    uint32_t clutCbp[2] = {0u, 0u};
    uint32_t ranuraClut = 0, ranurasUsadas = 0;
    static constexpr uint32_t kMaxColaClut = 1024u; // cargas de paleta pendientes (10 uints cada una)
    std::vector<uint32_t> colaClut;
    GLuint bufColaClut = 0;

    // Ejecuta las cargas de paleta pendientes, en orden y en un solo despacho.
    void vaciarCluts()
    {
        if (colaClut.empty())
            return;
        Cron cron(*this, tClut);
        gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufColaClut);
        gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(colaClut.size() * 4u), colaClut.data());
        gl.UseProgram(progClut);
        gl.Uniform1ui(uClut[0], static_cast<GLuint>(colaClut.size() / 10u));
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufCluts);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, bufColaClut);
        gl.DispatchCompute(static_cast<GLuint>(colaClut.size() / 10u), 1, 1); // un grupo por carga
        barrera();
        colaClut.clear();
    }

    // Transferencia en curso hacia la VRAM
    GSTransferCommand transfer{};
    GSTransferSnapshot estado{};
    bool transferEnCpu = false; // de la VRAM a la CPU: la hace el backend de CPU con la copia

    // Coherencia
    bool gpuSucia = false;
    std::vector<uint8_t> cpuSucia = std::vector<uint8_t>(kPaginas, 0); // paginas escritas en la CPU por otros hilos
    std::atomic<bool> hayCpuSucia{false};
    std::chrono::steady_clock::time_point ultimaDescarga = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point ultimaCopiaFinal{}; // ultima copia final a pantalla (fotograma completo)
    std::vector<uint8_t> descarga;

    uint32_t contador = 0;

    // SFN diagnostico (sfn_gpu_tiempos.txt): tiempo de GPU por tipo de operacion (con glFinish antes y despues).
    const bool tiempos = existe("sfn_gpu_tiempos.txt");
    double tDibPant = 0; // parte de tDib en lotes de pocas primitivas a pantalla completa (efectos)
    double tDib = 0, tCop = 0, tSub = 0, tClut = 0, tDesc = 0, tExp = 0, tExt = 0;
    struct Cron
    {
        Impl &m;
        double &acc;
        std::chrono::steady_clock::time_point t0;
        uint32_t prims = 0;
        size_t baldosas = 0;
        Cron(Impl &mm, double &a) : m(mm), acc(a), prims(mm.nPrims), baldosas(mm.baldosasUsadas.size())
        {
            if (m.tiempos)
                m.gl.Finish();
            t0 = std::chrono::steady_clock::now();
        }
        ~Cron()
        {
            if (!m.tiempos)
                return;
            m.gl.Finish();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            acc += ms;
            if (&acc == &m.tDib && prims <= 8u && baldosas > 1000u)
                m.tDibPant += ms;
            if (ms > 300.0) // operaciones lentas (parones)
                std::fprintf(stderr, "[sfn:gpu-lento] %.0f ms (dibujo=%d) prims=%u baldosas=%zu\n", ms, &acc == &m.tDib ? 1 : 0, prims, baldosas);
        }
    };

    // Estadisticas
    uint64_t nLotes = 0, nPrimsTot = 0, nSubidas = 0, nCluts = 0, nDescargas = 0;
    std::chrono::steady_clock::time_point ultimoInforme = std::chrono::steady_clock::now();

    bool enHiloGl() const { return activo && std::this_thread::get_id() == hiloGl; }

    // ------------------------------------------------------------------------------- inicio
    GLuint compilar(const char *especifico, const char *nombre, const char *extra = nullptr)
    {
        // La resolucion interna va en un uniforme y no en una constante: con constante el driver desenrolla los bucles
        // de submuestras y tarda mas de un minuto en compilar cada escala (medido). Asi se compila una vez.
        // SFN diagnostico (sfn_gpu_exp.txt con un numero): experimentos de rendimiento (1 sin texturas, 2 sin escribir).
        static const int s_exp = [] { int e = 0; if (FILE *f = std::fopen("sfn_gpu_exp.txt", "r")) { if (std::fscanf(f, "%d", &e) != 1) e = 0; std::fclose(f); } return e; }();
        // SFN (16-11): SFN_RAPIDO = 1 en los programas de dibujo: escrituras de 24 bits sin operaciones atomicas y
        // direcciones de color y Z guardadas por hilo (ver escribirBits y prepararBits en gs_gpu_shaders.inl).
        // sfn_gs_dibujo_antiguo.txt vuelve a lo de antes.
        static const bool s_antiguo = existe("sfn_gs_dibujo_antiguo.txt");
        const bool rapido = !s_antiguo && std::strncmp(nombre, "dibujo", 6) == 0;
        // SFN (17-11): SFN_TANDAS = datos de las primitivas por tandas en memoria compartida (main de kSfnGlslDibujo).
        // sfn_gs_sin_tandas.txt lo quita (y sfn_gs_dibujo_antiguo.txt, todo).
        static const bool s_sinTandas = existe("sfn_gs_sin_tandas.txt");
        const bool tandas = rapido && !s_sinTandas;
        char cabecera[192];
        std::snprintf(cabecera, sizeof cabecera, "#version 430\nuniform uint uEscala;\n#define ESC int(uEscala)\n#define SFN_EXP %d\n#define SFN_RAPIDO %d\n#define SFN_TANDAS %d\n",
                      s_exp, rapido ? 1 : 0, tandas ? 1 : 0);
        // SFN (17-11, pruebas): sfn_gs_extra.txt = lineas que se anaden a la cabecera de los programas de dibujo (p. ej.
        // "#define TANDA 64u"); los programas B de la alternancia llevan las de sfn_gs_alterna_b.txt (compilarProgramas).
        static const std::string s_extra = leerTexto("sfn_gs_extra.txt");
        const std::string extraTxt = (extra ? std::string(extra) : (rapido ? s_extra : std::string())) + "\n";
        const GLchar *fuentes[4] = {cabecera, extraTxt.c_str(), kSfnGlslComun, especifico};
        GLuint sh = gl.CreateShader(GL_COMPUTE_SHADER);
        gl.ShaderSource(sh, 4, fuentes, nullptr);
        gl.CompileShader(sh);
        GLint ok = 0;
        gl.GetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            std::vector<GLchar> log(8192);
            gl.GetShaderInfoLog(sh, static_cast<GLsizei>(log.size()), nullptr, log.data());
            std::fprintf(stderr, "[sfn:gpu] error al compilar %s:\n%s\n", nombre, log.data());
            return 0;
        }
        GLuint p = gl.CreateProgram();
        gl.AttachShader(p, sh);
        gl.LinkProgram(p);
        gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            std::vector<GLchar> log(8192);
            gl.GetProgramInfoLog(p, static_cast<GLsizei>(log.size()), nullptr, log.data());
            std::fprintf(stderr, "[sfn:gpu] error al enlazar %s:\n%s\n", nombre, log.data());
            return 0;
        }
        volcarBinario(p, nombre);
        return p;
    }
    // SFN (17-11, pruebas): con sfn_gs_alterna_b.txt, la mitad "rapido=0" de sfn_gs_rapido_alterna.txt usa el dibujo actual
    // con estas lineas de mas en la cabecera (p. ej. "#define TANDA 64u") en vez del antiguo.
    static const std::string &varianteB()
    {
        static const std::string s = leerTexto("sfn_gs_alterna_b.txt");
        return s;
    }
    static std::string leerTexto(const char *fichero)
    {
        std::string s;
        if (FILE *f = std::fopen(fichero, "rb"))
        {
            char b[1024];
            s.assign(b, std::fread(b, 1, sizeof b, f));
            std::fclose(f);
        }
        return s;
    }
    // SFN diagnostico (17-11, sfn_gpu_binario.txt): guarda el programa compilado por el driver (gpu_binario_<nombre>.bin;
    // en NVIDIA lleva el ensamblador con los registros por hilo, que deciden cuantos hilos caben a la vez en la GPU).
    void volcarBinario(GLuint p, const char *nombre)
    {
        static const bool s_volcar = existe("sfn_gpu_binario.txt");
        if (!s_volcar)
            return;
        using FnBin = void(SFN_GLAPI *)(GLuint, GLsizei, GLsizei *, GLenum *, void *);
        static const auto getBin = reinterpret_cast<FnBin>(glfwGetProcAddress("glGetProgramBinary"));
        if (!getBin)
            return;
        GLint largo = 0;
        gl.GetProgramiv(p, 0x8741u /* GL_PROGRAM_BINARY_LENGTH */, &largo);
        if (largo <= 0)
            return;
        std::vector<uint8_t> datos(static_cast<size_t>(largo));
        GLenum formato = 0;
        getBin(p, largo, nullptr, &formato, datos.data());
        std::string fichero = std::string("gpu_binario_") + nombre + ".bin";
        for (char &c : fichero)
            if (c == ' ' || c == ':')
                c = '_';
        if (FILE *f = std::fopen(fichero.c_str(), "wb"))
        {
            std::fwrite(datos.data(), 1, datos.size(), f);
            std::fclose(f);
        }
    }

    GLuint crearBuffer(GLsizeiptr bytes, const void *datos)
    {
        GLuint b = 0;
        gl.GenBuffers(1, &b);
        gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, b);
        gl.BufferData(GL_SHADER_STORAGE_BUFFER, bytes, datos, GL_DYNAMIC_DRAW);
        return b;
    }

    // Tablas de pagina con base de bloque 0, en el orden de TAB_OFF del shader.
    std::vector<uint32_t> tablas()
    {
        std::vector<uint32_t> t;
        t.reserve(45056u);
        auto anadir = [&](const auto &tabla)
        {
            for (const auto &fila : tabla[0])
                for (const auto v : fila)
                    t.push_back(v);
        };
        anadir(GSMem::PageTableC32);
        anadir(GSMem::PageTableC16);
        anadir(GSMem::PageTableC16S);
        anadir(GSMem::PageTableZ32);
        anadir(GSMem::PageTableZ16);
        anadir(GSMem::PageTableZ16S);
        anadir(GSMem::PageTableP8);
        anadir(GSMem::PageTableP4);
        return t;
    }

    // SFN (27-12): programas compilados antes de arrancar el juego (sfnGsGpuPreparar). Si algo falla no se apunta nada y
    // asegurar() lo intenta como siempre.
    bool preparado = false;
    void preparar(GLFWwindow *w)
    {
        const auto t0 = std::chrono::steady_clock::now();
        glfwMakeContextCurrent(w);
        if (cargarGl(gl))
        {
            esc = escalaPedida();
            preparado = compilarProgramas();
            gl.Finish();
        }
        glfwMakeContextCurrent(nullptr);
        std::fprintf(stderr, "[sfn:gpu] dibujo preparado antes de arrancar: %s, %.1f s\n", preparado ? "si" : "no",
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }

    // Se llama al empezar cada operacion del hilo del GS. Devuelve si la GPU esta activa.
    bool asegurar()
    {
        if (activo)
        {
            if (std::this_thread::get_id() != hiloGl)
                return false;
            subirSuciasCpu();
            if (escalaPedida() != esc)
                cambiarEscala(escalaPedida());
            if (asincrono && (!sondeoEspaciado || (++sondeo & 127u) == 0u))
            {
                recogerDescarga(false);
                recogerSalidas(false);
            }
            return true;
        }
        if (fallo || !vram)
            return false;
        GLFWwindow *w = g_ventanaGs.load(std::memory_order_acquire);
        if (!w)
            return false;
        // No se cambia a mitad de una transferencia del backend de CPU.
        if (cpu.GetTransferSnapshot().direction == 0u)
            return false;
        glfwMakeContextCurrent(w);
        if (!preparado && !cargarGl(gl))
        {
            fallo = true;
            return false;
        }
        std::fprintf(stderr, "[sfn:gpu] OpenGL %s en %s\n", reinterpret_cast<const char *>(gl.GetString(GL_VERSION)),
                     reinterpret_cast<const char *>(gl.GetString(GL_RENDERER)));
        if (existe("sfn_gl_debug.txt"))
        {
            // SFN diagnostico (13-11): el driver avisa de recompilaciones de shaders, copias de buffers y esperas.
            using Cb = void(SFN_GLAPI *)(GLenum, GLenum, GLuint, GLenum, GLsizei, const char *, const void *);
            auto poner = reinterpret_cast<void(SFN_GLAPI *)(Cb, const void *)>(glfwGetProcAddress("glDebugMessageCallback"));
            auto activar = reinterpret_cast<void(SFN_GLAPI *)(GLenum)>(glfwGetProcAddress("glEnable"));
            if (poner && activar)
            {
                poner(sfnAvisoGl, nullptr);
                activar(0x92E0u); // GL_DEBUG_OUTPUT
                std::fprintf(stderr, "[sfn:gl] avisos del driver activados\n");
            }
        }
        esc = escalaPedida();
        const auto tCompilar = std::chrono::steady_clock::now();
        const bool compilados = preparado || compilarProgramas(); // preparado: ya hechos antes de arrancar (preparar)
        if (preparado)
            ponerEscala();
        std::fprintf(stderr, "[sfn:gpu] shaders compilados en %.1f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - tCompilar).count());
        if (!compilados)
        {
            fallo = true;
            std::fprintf(stderr, "[sfn:gpu] sin dibujo en GPU: se sigue con la CPU\n");
            return false;
        }

        const std::vector<uint32_t> t = tablas();
        std::lock_guard<std::mutex> l(mtx);
        bufDatos = crearBuffer(1 << 20, nullptr);
        bufVram = crearBuffer(static_cast<GLsizeiptr>(kVramBytes) * esc * esc, esc == 1u ? vram : nullptr);
        if (esc > 1u)
            expandir(vram, 0u, kVramBytes / 4u);
        bufNativa = crearBuffer(kVramBytes, nullptr);
        bufTablas = crearBuffer(static_cast<GLsizeiptr>(t.size() * 4u), t.data());
        bufPrims = crearBuffer(kMaxPrims * kPT * 4u, nullptr);
        // 512 casillas de 16 bits por ranura y, detras de todas (desde kRanurasClut * 512), 256 colores de 32 bits ya
        // empaquetados por ranura (los escribe el shader de paletas; ver kSfnGlslClut).
        std::vector<uint32_t> cl(kRanurasClut * 768u, 0u);
        bufCluts = crearBuffer(static_cast<GLsizeiptr>(cl.size() * 4u), cl.data());
        bufBaldosas = crearBuffer(kBaldosasLado * kBaldosasLado * 16, nullptr);
        bufLista = crearBuffer(1 << 20, nullptr);
        bufColaClut = crearBuffer(kMaxColaClut * 10u * 4u, nullptr);
        cargarTextoHd();
        prims.resize(kMaxPrims * kPT);
        hiloGl = std::this_thread::get_id();
        activo = true;
        gpuSucia = false;
        std::fill(cpuSucia.begin(), cpuSucia.end(), 0);
        if (existe("sfn_gs_gpu_check.txt") && esc == 1u) // la comprobacion contra la CPU solo vale a resolucion nativa
        {
            sombraVram.assign(vram, vram + vramSize);
            sombra = std::make_unique<GSCpuBackend>();
            sombra->Initialize(sombraVram.data(), vramSize);
            std::fprintf(stderr, "[sfn:gpu] modo comprobacion: se compara con el backend de CPU en cada descarga\n");
        }
        // Copias asincronas a la CPU (no en modo comprobacion: compara en el momento exacto de cada descarga).
        if (gl.BufferStorage && !sombra)
        {
            auto crearMapeado = [&](GLuint &buf, size_t bytes) -> const uint8_t *
            {
                gl.GenBuffers(1, &buf);
                gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
                gl.BufferStorage(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr,
                                 GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT | GL_CLIENT_STORAGE_BIT);
                return static_cast<const uint8_t *>(gl.MapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(bytes),
                                                                      GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT));
            };
            mapNativa = crearMapeado(stagNativa, kVramBytes);
            mapSalida[0] = crearMapeado(stagSalida[0], kBytesSalidaMax);
            mapSalida[1] = crearMapeado(stagSalida[1], kBytesSalidaMax);
            asincrono = mapNativa && mapSalida[0] && mapSalida[1];
        }
        // SFN 23-11: imagen ampliada directa (ver AltaGpu). Solo con copias asincronas, contexto compartido con la ventana
        // y glWaitSync; sfn_alta_volcado.txt (diagnostico) necesita la copia en el PC.
        if (asincrono && g_contextoCompartido.load() && gl.WaitSync && !existe("sfn_alta_cpu.txt") && !existe("sfn_alta_volcado.txt"))
        {
            std::lock_guard<std::mutex> l(g_altaMtx);
            for (AltaGpu &a : g_altaGpu)
            {
                gl.GenBuffers(1, &a.buf);
                gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, a.buf);
                gl.BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kBytesSalidaMax), nullptr, 0x88EA /* GL_DYNAMIC_COPY */);
            }
            gl.Flush();
            g_altaDirecta.store(g_altaGpu[0].buf && g_altaGpu[1].buf);
            std::fprintf(stderr, "[sfn:gpu] imagen ampliada directa (sin pasar por la CPU): %s\n", g_altaDirecta.load() ? "si" : "no");
        }
        std::fprintf(stderr, "[sfn:gpu] dibujo en GPU activo (resolucion interna x%u, copias %s)\n", esc, asincrono ? "asincronas" : "sincronas");
        return true;
    }

    static uint32_t escalaPedida() { return static_cast<uint32_t>(std::clamp(sfnOpciones().resolucion, 0, 3)) + 1u; }

    // Formato de hd_font.bin: "SFHD", u32 n, u32 escala, n x {u32 codigo, u32 ancho, u64 hash}, n x (20*escala)^2 bytes.
    void cargarTextoHd()
    {
        std::vector<uint8_t> cob(4u, 0u);
        if (!existe("sfn_sin_texto_hd.txt"))
            if (FILE *f = std::fopen("hd_font.bin", "rb"))
            {
                char magia[4] = {};
                uint32_t n = 0, escala = 0;
                if (std::fread(magia, 1, 4, f) == 4 && std::memcmp(magia, "SFHD", 4) == 0 && std::fread(&n, 4, 1, f) == 1 &&
                    std::fread(&escala, 4, 1, f) == 1 && n > 0u && n < 4096u && escala >= 1u && escala <= 8u)
                {
                    const uint32_t lado = 20u * escala;
                    std::vector<uint64_t> hashes(n);
                    bool ok = true;
                    for (uint32_t i = 0; i < n && ok; ++i)
                    {
                        uint32_t cod = 0, ancho = 0;
                        ok = std::fread(&cod, 4, 1, f) == 1 && std::fread(&ancho, 4, 1, f) == 1 && std::fread(&hashes[i], 8, 1, f) == 1;
                    }
                    std::vector<uint8_t> datos(static_cast<size_t>(n) * lado * lado);
                    ok = ok && std::fread(datos.data(), 1, datos.size(), f) == datos.size();
                    if (ok)
                    {
                        for (uint32_t i = 0; i < n; ++i)
                            hdIndice.emplace(hashes[i], i);
                        hdLado = lado;
                        cob = std::move(datos);
                        cob.resize((cob.size() + 3u) & ~size_t(3u), 0u);
                    }
                }
                std::fclose(f);
            }
        bufTextoHd = crearBuffer(static_cast<GLsizeiptr>(cob.size()), cob.data());
        for (GLuint p : {progDibujo, progDibujo24})
            if (p)
            {
                gl.UseProgram(p);
                gl.Uniform1ui(gl.GetUniformLocation(p, "uHdLado"), hdLado);
            }
        std::fprintf(stderr, "[sfn:gpu] texto en alta resolucion: %zu letras (lado %u)\n", hdIndice.size(), hdLado);
    }

    // Copia en la CPU de las subidas T4 (cache de glifos del texto): pixeles [primero, primero + cuenta) de la subida.
    void sombraSubidaT4(const uint8_t *data, uint32_t primero, uint32_t cuenta)
    {
        if (hdIndice.empty() || transfer.bitbltbuf.dpsm != GS_PSM_T4 || transfer.bitbltbuf.dbw > 2u)
            return;
        std::vector<uint8_t> &s = sombraT4[transfer.bitbltbuf.dbp];
        if (s.empty())
            s.assign(128u * 128u, 0u);
        const uint32_t rrw = transfer.trxreg.rrw;
        for (uint32_t i = 0; i < cuenta; ++i)
        {
            const uint32_t p = primero + i;
            const uint32_t x = transfer.trxpos.dsax + p % rrw, y = transfer.trxpos.dsay + p / rrw;
            if (x < 128u && y < 128u)
                s[y * 128u + x] = static_cast<uint8_t>((data[i >> 1] >> ((i & 1u) * 4u)) & 15u);
        }
    }

    // Sprite de una letra (T4, 20 px de alto): si se reconoce, se marca para dibujarla en alta resolucion.
    void marcarTextoHd(const GSPrimitiveBatch &b, uint32_t *reg)
    {
        const auto &ctx = b.state.context;
        // SFN diagnostico (21-11, sfn_texto_hd_diag.txt): por que no se reconocen las letras. Cuenta los sprites con
        // textura por formato y tamano y los descartes, y los escribe cada 20000 sprites.
        static const bool s_diag = existe("sfn_texto_hd_diag.txt");
        if (s_diag && (reg[0] & 7u) == GS_PRIM_SPRITE && b.state.prim.tme)
        {
            static std::map<std::string, uint64_t> s_cuenta;
            static uint64_t s_n = 0;
            float a0, b0, a1, b1;
            std::memcpy(&a0, &reg[37], 4); std::memcpy(&b0, &reg[38], 4); std::memcpy(&a1, &reg[39], 4); std::memcpy(&b1, &reg[40], 4);
            char k[160];
            std::snprintf(k, sizeof k, "psm=%02x tbp=%05x tbw=%u %ldx%ld sombra=%d esc=%u", ctx.tex0.psm, ctx.tex0.tbp0, ctx.tex0.tbw,
                          std::lround(std::fabs(a1 - a0)), std::lround(std::fabs(b1 - b0)), sombraT4.count(ctx.tex0.tbp0) ? 1 : 0, esc);
            ++s_cuenta[k];
            if (++s_n % 20000u == 0u)
            {
                std::fprintf(stderr, "[sfn:texto-hd-diag] %llu sprites; letras=%llu sin reconocer=%llu\n", (unsigned long long)s_n,
                             (unsigned long long)hdSi, (unsigned long long)hdNo);
                std::vector<std::pair<uint64_t, std::string>> v;
                for (auto &e : s_cuenta)
                    v.emplace_back(e.second, e.first);
                std::sort(v.rbegin(), v.rend());
                for (size_t i = 0; i < v.size() && i < 25u; ++i)
                    std::fprintf(stderr, "[sfn:texto-hd-diag]   %8llu %s\n", (unsigned long long)v[i].first, v[i].second.c_str());
            }
        }
        if (esc <= 1u || hdIndice.empty() || (reg[0] & 7u) != GS_PRIM_SPRITE || !b.state.prim.tme || ctx.tex0.psm != GS_PSM_T4)
            return;
        auto it = sombraT4.find(ctx.tex0.tbp0);
        if (it == sombraT4.end())
            return;
        float u0, v0, u1, v1;
        std::memcpy(&u0, &reg[37], 4); std::memcpy(&v0, &reg[38], 4); std::memcpy(&u1, &reg[39], 4); std::memcpy(&v1, &reg[40], 4);
        const long x0 = std::lround(std::min(u0, u1)), y0 = std::lround(std::min(v0, v1));
        long w = std::lround(std::fabs(u1 - u0));
        const long h = std::lround(std::fabs(v1 - v0));
        // SFN (21-11): el juego dibuja cada letra con un texel de mas en cada eje (13x21 texeles para 12x20 pixeles,
        // listado del diario en herramientas_gs/salidas: stq 0..0.1016 x 0..0.1641 en 128x128). Con h == 20 a secas no
        // se reconocia ninguna letra. El ancho de la huella es el de avance (el de pantalla).
        if (h == 21)
            --w;
        if ((h != 20 && h != 21) || w < 1 || w > 20 || x0 < 0 || y0 < 0 || x0 + w > 128 || y0 + 20 > 128)
            return;
        const std::vector<uint8_t> &s = it->second;
        uint64_t hash = 14695981039346656037ull; // FNV-1a, como HdTexto.Hash
        for (long y = 0; y < 20; ++y)
            for (long x = 0; x < w; ++x)
            {
                hash ^= s[static_cast<size_t>(y0 + y) * 128u + static_cast<size_t>(x0 + x)];
                hash *= 1099511628211ull;
            }
        auto l = hdIndice.find(hash);
        if (((hdSi + hdNo) % 5000u) == 0u)
            std::fprintf(stderr, "[sfn:texto-hd] letras en alta resolucion=%llu sin reconocer=%llu\n", (unsigned long long)hdSi, (unsigned long long)hdNo);
        if (l == hdIndice.end())
        {
            ++hdNo;
            return;
        }
        ++hdSi;
        reg[44] = l->second + 1u;
        reg[45] = fbits(static_cast<float>(x0));
        reg[46] = fbits(static_cast<float>(y0));
    }

    bool compilarProgramas()
    {
        progDibujo = compilar(kSfnGlslDibujo, "dibujo");
        {
            std::string s24(kSfnGlslDibujo);
            const std::string de = "local_size_x = 16, local_size_y = 16", a = "local_size_x = 24, local_size_y = 24";
            const size_t p = s24.find(de);
            if (p != std::string::npos)
            {
                s24.replace(p, de.size(), a);
                progDibujo24 = compilar(s24.c_str(), "dibujo24"); // si falla, 0: se sigue con el de 16x16
                if (rapidoAlterna > 0)
                    progDibujo24A = varianteB().empty() ? compilar(s24.c_str(), "antiguo: dibujo24") // el nombre no empieza por "dibujo": sin SFN_RAPIDO
                                                        : compilar(s24.c_str(), "dibujo24-b", varianteB().c_str());
            }
        }
        if (rapidoAlterna > 0)
        {
            progDibujoA = varianteB().empty() ? compilar(kSfnGlslDibujo, "antiguo: dibujo") : compilar(kSfnGlslDibujo, "dibujo-b", varianteB().c_str());
            std::fprintf(stderr, "[sfn:rapido-ab] alternando cada %d lecturas el dibujo actual (rapido=1) y %s (rapido=0)\n", rapidoAlterna,
                         varianteB().empty() ? "el antiguo" : varianteB().c_str());
        }
        progComparar = check24 ? compilar(kSfnGlslComparar, "comparar") : 0u;
        progSubida = compilar(kSfnGlslSubida, "subida");
        progCopia = compilar(kSfnGlslCopia, "copia");
        progClut = compilar(kSfnGlslClut, "paleta");
        progReducir = compilar(kSfnGlslReducir, "reducir");
        progExpandir = compilar(kSfnGlslExpandir, "expandir");
        progExtraer = compilar(kSfnGlslExtraer, "extraer");
        if (!progDibujo || !progSubida || !progCopia || !progClut || !progReducir || !progExpandir || !progExtraer)
            return false;
        const char *nSub[9] = {"uPsm", "uBp", "uBw", "uDsax", "uDsay", "uRrw", "uPrimero", "uCuenta", "uBits"};
        for (int i = 0; i < 9; ++i)
            uSub[i] = gl.GetUniformLocation(progSubida, nSub[i]);
        const char *nCop[14] = {"uSpsm", "uSbp", "uSbw", "uSsax", "uSsay", "uDpsm", "uDbp", "uDbw", "uDsax", "uDsay", "uRrw", "uRrh", "uDir", "uSecuencial"};
        for (int i = 0; i < 14; ++i)
            uCop[i] = gl.GetUniformLocation(progCopia, nCop[i]);
        uClut[0] = gl.GetUniformLocation(progClut, "uCuenta");
        uExp[0] = gl.GetUniformLocation(progExpandir, "uBase");
        uExp[1] = gl.GetUniformLocation(progExpandir, "uCuenta");
        const char *nExt[5] = {"uBp", "uBw", "uPsm", "uAncho", "uAlto"};
        for (int i = 0; i < 5; ++i)
            uExt[i] = gl.GetUniformLocation(progExtraer, nExt[i]);
        // Brillo a la resolucion interna (opcion "brillo"): si alguno no compila, se sigue con las pasadas del juego.
        progBrilloBajar = compilar(kSfnGlslBrilloBajar, "brillo: bajar");
        progBrilloDesenfocar = compilar(kSfnGlslBrilloDesenfocar, "brillo: desenfocar");
        progBrilloSumar = (progBrilloBajar && progBrilloDesenfocar) ? compilar(kSfnGlslBrilloSumar, "brillo: sumar") : 0u;
        if (progBrilloSumar)
        {
            const char *nB[6] = {"uBp", "uBw", "uPsm", "uAncho", "uAlto", "uUmbral"};
            for (int i = 0; i < 6; ++i)
                uBrB[i] = gl.GetUniformLocation(progBrilloBajar, nB[i]);
            const char *nD[4] = {"uAncho", "uAlto", "uDir", "uSigma"};
            for (int i = 0; i < 4; ++i)
                uBrD[i] = gl.GetUniformLocation(progBrilloDesenfocar, nD[i]);
            const char *nS[8] = {"uBp", "uBw", "uPsm", "uAncho", "uAlto", "uFuerzaR", "uFuerzaG", "uFuerzaB"};
            for (int i = 0; i < 8; ++i)
                uBrS[i] = gl.GetUniformLocation(progBrilloSumar, nS[i]);
        }
        // Sombreado de contacto (opcion "sombreado"): si alguno no compila, no se aplica.
        progAoZ = compilar(kSfnGlslAoZ, "sombreado: Z");
        progAoCalcular = compilar(kSfnGlslAoCalcular, "sombreado: calcular");
        progAoSuavizar = compilar(kSfnGlslAoSuavizar, "sombreado: suavizar");
        progAoAplicar = (progAoZ && progAoCalcular && progAoSuavizar) ? compilar(kSfnGlslAoAplicar, "sombreado: aplicar") : 0u;
        if (progAoAplicar)
        {
            const char *nZ[5] = {"uBp", "uBw", "uPsm", "uAncho", "uAlto"};
            for (int i = 0; i < 5; ++i)
                uAoZ[i] = gl.GetUniformLocation(progAoZ, nZ[i]);
            const char *nC[5] = {"uAncho", "uAlto", "uRadio", "uAspX", "uAlcance"};
            for (int i = 0; i < 5; ++i)
                uAoC[i] = gl.GetUniformLocation(progAoCalcular, nC[i]);
            const char *nS[3] = {"uAncho", "uAlto", "uDir"};
            for (int i = 0; i < 3; ++i)
                uAoS[i] = gl.GetUniformLocation(progAoSuavizar, nS[i]);
            const char *nA[9] = {"uBp", "uBw", "uPsm", "uZbp", "uZpsm", "uAncho", "uAlto", "uFuerza", "uVer"};
            for (int i = 0; i < 9; ++i)
                uAoA[i] = gl.GetUniformLocation(progAoAplicar, nA[i]);
        }
        ponerEscala();
        return true;
    }

    // Resolucion interna en todos los programas (uniforme uEscala; se conserva en cada programa).
    void ponerEscala()
    {
        // 16 * SOMB / ESC (con el lote vacio: cambiarEscala dibuja antes); a x3 con progDibujo24, 24 / ESC = 8.
        baldosa = usa24() ? 8 : (esc == 4u ? 32 : 16) / static_cast<int>(esc);
        for (GLuint p : {progDibujo, progDibujo24, progDibujoA, progDibujo24A, progComparar, progSubida, progCopia, progClut, progReducir, progExpandir, progExtraer,
                         progBrilloBajar, progBrilloDesenfocar, progBrilloSumar, progAoZ, progAoCalcular, progAoSuavizar, progAoAplicar})
        {
            if (!p)
                continue;
            gl.UseProgram(p);
            gl.Uniform1ui(gl.GetUniformLocation(p, "uEscala"), esc);
        }
        for (GLuint p : {progDibujo, progDibujo24, progDibujoA, progDibujo24A})
        {
            if (!p)
                continue;
            gl.UseProgram(p);
            gl.Uniform1ui(gl.GetUniformLocation(p, "uBaldosa"), static_cast<GLuint>(baldosa));
            gl.Uniform1ui(gl.GetUniformLocation(p, "uHdLado"), hdLado);
        }
    }

    // Copia palabras nativas (de la CPU) a la VRAM ampliada, en todas sus submuestras. bufDatos hace de intermedio.
    void expandir(const uint8_t *datos, uint32_t palabraIni, uint32_t palabras)
    {
        constexpr uint32_t kTrozo = (1u << 20) / 4u;
        vaciarCluts();
        Cron cron(*this, tExp);
        gl.UseProgram(progExpandir);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        for (uint32_t hecho = 0; hecho < palabras; hecho += kTrozo)
        {
            const uint32_t n = std::min(kTrozo, palabras - hecho);
            gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufDatos);
            gl.BufferData(GL_SHADER_STORAGE_BUFFER, 1 << 20, nullptr, GL_STREAM_DRAW);
            gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(n) * 4, datos + static_cast<size_t>(hecho) * 4u);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufDatos);
            gl.Uniform1ui(uExp[0], palabraIni + hecho);
            gl.Uniform1ui(uExp[1], n);
            gl.DispatchCompute((n + 255u) / 256u, 1, 1);
            barrera();
        }
    }

    // Cambio de resolucion interna en plena partida: se baja la VRAM a la CPU y se vuelve a montar a la nueva escala.
    void cambiarEscala(uint32_t nueva)
    {
        dibujarLote();
        descargar();
        esc = nueva;
        ponerEscala();
        std::lock_guard<std::mutex> l(mtx);
        gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufVram);
        gl.BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kVramBytes) * esc * esc, esc == 1u ? vram : nullptr, GL_DYNAMIC_DRAW);
        if (esc > 1u)
            expandir(vram, 0u, kVramBytes / 4u);
        std::fill(paginaAlta.begin(), paginaAlta.end(), 0);
        ultValido = false;
        subidasTodo();
        barrera();
        std::fprintf(stderr, "[sfn:gpu] resolucion interna x%u\n", esc);
    }

    // SFN (13-11): paginaAlta lleva dos planos por pagina: 1 = los 24 bits bajos de cada palabra se dibujaron a
    // resolucion interna, 2 = el byte alto. Antes era un solo indicador, y las texturas PSMT8H que el juego guarda en el
    // byte alto del buffer de pantalla (subidas, con todas las submuestras iguales) se leian en la rejilla fina como si
    // se hubieran dibujado: el filtro bilineal mezclaba solo en una franja de 1/ESC de texel y los efectos (circulos
    // magicos, brillos, particulas) salian a cuadros. sfn_alta_sin_planos.txt vuelve al indicador unico (pruebas).
    const bool planosAlta = !existe("sfn_alta_sin_planos.txt");
    uint8_t planosDe(uint32_t bits) const
    {
        if (!planosAlta)
            return bits != 0u ? 3u : 0u;
        return static_cast<uint8_t>(((bits & 0x00FFFFFFu) != 0u ? 1u : 0u) | ((bits & 0xFF000000u) != 0u ? 2u : 0u));
    }
    static uint32_t bitsDePsm(uint32_t psm)
    {
        if (psm == 0x1Bu) return 0xFF000000u; // PSMT8H
        if (psm == 0x24u) return 0x0F000000u; // PSMT4HL
        if (psm == 0x2Cu) return 0xF0000000u; // PSMT4HH
        if (psm == 0x01u || psm == 0x31u) return 0x00FFFFFFu; // CT24, Z24
        return 0xFFFFFFFFu;
    }
    // Marca (alta = true) o desmarca los planos de r.bits en las paginas de r.
    void marcarPaginas(const Rango &r, bool alta)
    {
        const uint8_t pl = planosDe(r.bits);
        if (pl == 0u)
            return;
        ultValido = false; // cambia paginaAlta: el atajo de anadirPrim ya no vale
        for (uint32_t p = r.lo / kPaginaBytes; p < kPaginas && p * kPaginaBytes < r.hi; ++p)
            paginaAlta[p] = alta ? static_cast<uint8_t>(paginaAlta[p] | pl) : static_cast<uint8_t>(paginaAlta[p] & ~pl);
    }
    bool algunaAlta(const Rango &r) const
    {
        const uint8_t pl = planosDe(r.bits);
        for (uint32_t p = r.lo / kPaginaBytes; p < kPaginas && p * kPaginaBytes < r.hi; ++p)
            if (paginaAlta[p] & pl)
                return true;
        return false;
    }

    // Imagen de la copia final a pantalla a resolucion interna, para la ventana (sfnGsImagenAlta).
    void extraer(const GSContext &ctx);
    void recogerSalidas(bool esperar);

    void barrera() { gl.MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT); }

    void subirSuciasCpu()
    {
        if (!hayCpuSucia.load(std::memory_order_acquire))
            return;
        SfnAtasco atasco("subirSuciasCpu");
        vaciarCluts();
        std::lock_guard<std::mutex> l(mtx);
        for (uint32_t p = 0; p < kPaginas; ++p)
            if (cpuSucia[p])
            {
                uint32_t q = p;
                while (q + 1u < kPaginas && cpuSucia[q + 1u])
                    ++q;
                subidasInvalidar(Rango{p * kPaginaBytes, (q + 1u) * kPaginaBytes, 0xFFFFFFFFu}, nullptr, 5);
                if (esc == 1u)
                {
                    gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufVram);
                    gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, p * kPaginaBytes, (q - p + 1u) * kPaginaBytes, vram + p * kPaginaBytes);
                }
                else
                    expandir(vram + p * kPaginaBytes, p * (kPaginaBytes / 4u), (q - p + 1u) * (kPaginaBytes / 4u));
                for (uint32_t k = p; k <= q; ++k)
                {
                    cpuSucia[k] = 0;
                    if (vallaNativa)
                        subidaTrasPedir[k] = 1;
                    paginaAlta[k] = 0;
                    ultValido = false;
                }
                p = q;
            }
        hayCpuSucia.store(false, std::memory_order_release);
        barrera();
    }

    void marcarCpuSucia(uint32_t lo, uint32_t hi) // con mtx cogido
    {
        if (!activo)
            return;
        for (uint32_t p = lo / kPaginaBytes; p < kPaginas && p * kPaginaBytes < hi; ++p)
            cpuSucia[p] = 1;
        hayCpuSucia.store(true, std::memory_order_release);
    }

    // ------------------------------------------------------------------------------- lote de primitivas
    bool loteCruza(const Rango &r, bool escribe) const
    {
        for (const Rango &e : loteEscribe)
            if (solapa(r.lo, r.hi, e.lo, e.hi))
                return true;
        if (escribe)
            for (const Rango &e : loteLee)
                if (solapa(r.lo, r.hi, e.lo, e.hi))
                    return true;
        return false;
    }

    void anadirRango(std::vector<Rango> &v, Rango r)
    {
        for (Rango &e : v)
            if (e.lo == r.lo && e.hi == r.hi)
            {
                e.bits |= r.bits;
                return;
            }
        v.push_back(r);
    }

    // motivo: por que se corta el lote (diagnostico, [sfn:gpu-lotes]). 0 otro, 1 lleno, 2 la textura lee lo que el lote
    // dibuja, 3 dibuja sobre una textura que el lote lee, 4 buffers distintos solapados, 5 paleta sobre lo dibujado,
    // 6 copia local, 7 subida de textura, 8 descarga pedida, 9 descarga sincrona, 10 extraer, 11 Flush, 12 Sync,
    // 13 ranuras de paleta agotadas.
    uint64_t nMotivo[14] = {};
    std::vector<std::pair<GLuint, GLint>> uPrimeraDe; // posicion de uPrimeraBaldosa por programa de dibujo
    const bool mascarasLote = !existe("sfn_lote_sin_mascaras.txt");
    // Atajo de anadirPrim (ver alli): datos de la ultima primitiva anadida al lote.
    const bool atajoLote = !existe("sfn_lote_sin_atajo.txt");
    const bool atajoCheck = existe("sfn_lote_atajo_check.txt");
    Rango ultF{0u, 0u, 0u}, ultZ{0u, 0u, 0u}, ultT{0u, 0u, 0u};
    uint64_t ultClaveF = 0, ultClaveZ = 0;
    bool ultTex = false, ultAlta = false, ultValido = false;
    uint64_t atajoComprobadas = 0, atajoMal = 0;
    // SFN (12-11): asegurar() se llama en cada primitiva y preguntaba cada vez al driver si la descarga y la imagen
    // pendientes habian llegado (ClientWaitSync con vaciado de ordenes): ~12 % del hilo del GS. Ahora, una de cada 128
    // llamadas (y siempre que el GS se queda libre, OnIdle). sfn_gs_sondeo_siempre.txt vuelve a lo de antes.
    const bool sondeoEspaciado = !existe("sfn_gs_sondeo_siempre.txt");
    uint32_t sondeo = 0;
    // SFN (14-11): brillo de la escena a la resolucion interna (opcion "brillo"). El juego hace su resplandor asi (listado
    // de primitivas del port, herramientas_gs\salidas\esc_plat_fix, primitivas 28832-28841): 1) copia la escena a media
    // resolucion en el buffer de Z (fbp = zbp, CT24, 256x256, filtro bilineal); 2) le resta un umbral (rectangulo sin
    // textura, ALPHA 0x42 = Cd - Cs*As; 0x23 * 0xC0 / 0x80 = 52); 3) suma esa copia a la pantalla 8 veces (ALPHA 0x48 =
    // Cd + Cs*As, alfas 0x0B x4 y 0x05 x4 = la mitad en total), desplazada +-1,2 y +-2,4 pixeles en diagonal. A
    // resolucion nativa el filtro bilineal de la copia (2 pixeles por texel) funde las 8 pasadas en un resplandor; a
    // resolucion interna la copia se hace en la rejilla fina, casi no difumina y quedan 8 copias sueltas. Con la opcion
    // encendida las 8 pasadas no se dibujan: se apunta su fuerza y, antes de lo siguiente que toque la pantalla, tres
    // shaders propios (kSfnGlslBrillo*) hacen el resplandor con una campana de Gauss del mismo tamano que el original a
    // resolucion nativa. Varianza del original por eje, en pixeles nativos al cuadrado: pasadas (44*1,2^2 + 20*2,4^2) / 64
    // = 2,79; ampliacion bilineal 2^2/6 = 0,67 (vertical 1,625^2/6 = 0,44); reduccion 0,25 (vertical 0,2). Total 3,7 y
    // 3,43. De ahi se quita lo que ya difuminan la media del pixel (1/12) y el B-spline (1/4): sigmas 1,84 y 1,76.
    GLuint progBrilloBajar = 0, progBrilloDesenfocar = 0, progBrilloSumar = 0, bufBrilloA = 0, bufBrilloB = 0;
    GLint uBrB[6]{}, uBrD[4]{}, uBrS[8]{};
    size_t brilloBytes = 0;
    bool brilloArmado = false, brilloPend = false;
    uint32_t brilloTbp = 0, brilloOrigen = 0, brilloUmbral = 0;
    float brilloFuerza[3] = {0.0f, 0.0f, 0.0f};
    GSContext brilloCtx{};
    double tBrillo = 0;

    // Prueba (sfn_brillo_alterna.txt con un numero N): el brillo nuevo se enciende y se apaga cada N fotogramas, para
    // comparar las dos imagenes y los fps en la misma pasada (las grabaciones no siguen siempre el mismo camino).
    const int brilloAlterna = [] { int n = 0; if (FILE *f = std::fopen("sfn_brillo_alterna.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 0; std::fclose(f); } return std::max(0, n); }();
    bool brilloAlternaOn = false;
    uint32_t brilloAlternaN = 0;
    std::chrono::steady_clock::time_point brilloAlternaT = std::chrono::steady_clock::now();
    bool brilloActivo() const { return brilloAlterna > 0 ? brilloAlternaOn : sfnOpciones().brillo == 1; }
    void brilloFotograma()
    {
        if (brilloAlterna <= 0)
            return;
        // Por numero de lectura del mando: asi se sabe de antemano que lecturas caen en cada mitad (para las capturas).
        extern std::atomic<uint32_t> g_sfnLecturaMando;
        const bool on = ((g_sfnLecturaMando.load(std::memory_order_relaxed) / static_cast<uint32_t>(brilloAlterna)) & 1u) != 0u;
        ++brilloAlternaN;
        if (on == brilloAlternaOn)
            return;
        const auto ahora = std::chrono::steady_clock::now();
        if (brilloAlterna >= 30)
            std::fprintf(stderr, "[sfn:brillo-ab] nuevo=%d fps=%.2f\n", brilloAlternaOn ? 1 : 0, brilloAlternaN / std::chrono::duration<double>(ahora - brilloAlternaT).count());
        brilloAlternaT = ahora;
        brilloAlternaN = 0;
        brilloAlternaOn = on;
    }

    // Devuelve true si la primitiva es una de las pasadas de brillo del juego y no hay que dibujarla.
    bool brilloPrim(const GSPrimitiveBatch &b, const uint32_t *reg)
    {
        const auto &ctx = b.state.context;
        if ((reg[0] & 7u) == 6u && progBrilloSumar != 0u && !sombra)
        {
            const bool tme = b.state.prim.tme, abe = b.state.prim.abe;
            const uint32_t col = reg[42];
            if (tme && ctx.frame.fbp == ctx.zbuf.zbp && ctx.frame.psm == GS_PSM_CT24 && (ctx.tex0.psm == GS_PSM_CT24 || ctx.tex0.psm == GS_PSM_CT32))
            {
                brilloArmado = true; // media resolucion de la escena
                brilloTbp = reg[1];
                brilloOrigen = ctx.tex0.tbp0;
                brilloUmbral = 0u;
            }
            else if (!tme && abe && brilloArmado && reg[1] == brilloTbp && (ctx.alpha & 0xFFu) == 0x42u)
            {
                const uint32_t a = col >> 24;
                brilloUmbral = (((col & 0xFFu) * a) >> 7) | (((((col >> 8) & 0xFFu) * a) >> 7) << 8) | (((((col >> 16) & 0xFFu) * a) >> 7) << 16);
            }
            else if (tme && abe && brilloArmado && ctx.tex0.tbp0 == brilloTbp && ctx.tex0.psm == GS_PSM_CT24 && (ctx.alpha & 0xFFu) == 0x48u &&
                     reg[1] == brilloOrigen && (ctx.frame.psm == GS_PSM_CT32 || ctx.frame.psm == GS_PSM_CT24) && (ctx.frame.fbmsk & 0x00FFFFFFu) == 0u &&
                     ctx.tex0.tcc == 0u && ctx.tex0.tfx == 0u && reg[31] - reg[29] >= 256u)
            {
                const float a = static_cast<float>(col >> 24) / 128.0f;
                for (int c = 0; c < 3; ++c)
                    brilloFuerza[c] += a * static_cast<float>((col >> (8 * c)) & 0xFFu) / 128.0f;
                if (!brilloPend)
                {
                    brilloPend = true;
                    brilloCtx = ctx;
                }
                return true;
            }
        }
        if (brilloPend)
            aplicarBrillo();
        return false;
    }

    void aplicarBrillo()
    {
        brilloPend = false;
        const float fuerza[3] = {brilloFuerza[0], brilloFuerza[1], brilloFuerza[2]};
        brilloFuerza[0] = brilloFuerza[1] = brilloFuerza[2] = 0.0f;
        dibujarLote(0); // la escena, antes del resplandor
        const GSContext &ctx = brilloCtx;
        const uint32_t ancho = std::min<uint32_t>(ctx.scissor.x1 + 1u, 1024u), alto = std::min<uint32_t>(ctx.scissor.y1 + 1u, 1024u);
        if (ancho < 16u || alto < 16u)
            return;
        Cron cron(*this, tBrillo);
        const size_t bytes = static_cast<size_t>(ancho) * alto * 4u;
        if (bytes > brilloBytes)
        {
            for (GLuint *buf : {&bufBrilloA, &bufBrilloB})
            {
                if (!*buf)
                    gl.GenBuffers(1, buf);
                gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, *buf);
                gl.BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr, GL_DYNAMIC_DRAW);
            }
            brilloBytes = bytes;
        }
        const uint32_t bp = GSInternal::framePageBaseToBlock(ctx.frame.fbp), bw = std::max<uint32_t>(ctx.frame.fbw, 1u), psm = ctx.frame.psm;
        subidasEscrito(bp * 256u, psm, bw, alto, 0x00FFFFFFu); // escribe el color de la pantalla (conserva el byte alto)
        const GLuint grupos = (ancho * alto + 255u) / 256u;
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        gl.UseProgram(progBrilloBajar);
        const uint32_t vb[6] = {bp, bw, psm, ancho, alto, brilloUmbral};
        for (int i = 0; i < 6; ++i)
            gl.Uniform1ui(uBrB[i], vb[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufBrilloA);
        gl.DispatchCompute(grupos, 1, 1);
        barrera();
        gl.UseProgram(progBrilloDesenfocar);
        gl.Uniform1ui(uBrD[0], ancho);
        gl.Uniform1ui(uBrD[1], alto);
        for (uint32_t dir = 0; dir < 2u; ++dir)
        {
            gl.Uniform1ui(uBrD[2], dir);
            gl.Uniform1ui(uBrD[3], fbits(dir == 0u ? 1.84f : 1.76f));
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, dir == 0u ? bufBrilloA : bufBrilloB);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, dir == 0u ? bufBrilloB : bufBrilloA);
            gl.DispatchCompute(grupos, 1, 1);
            barrera();
        }
        gl.UseProgram(progBrilloSumar);
        const uint32_t vs[8] = {bp, bw, psm, ancho, alto, fbits(fuerza[0]), fbits(fuerza[1]), fbits(fuerza[2])};
        for (int i = 0; i < 8; ++i)
            gl.Uniform1ui(uBrS[i], vs[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufBrilloA);
        gl.DispatchCompute(grupos, 1, 1);
        barrera();
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufPrims);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufCluts);
        gpuSucia = true;
    }

    // SFN (14-11): sombreado de contacto (opcion "sombreado": 0 apagado, 1 suave, 2 normal). Se aplica una vez por
    // fotograma al acabar la escena opaca y antes de los efectos transparentes, el brillo y la interfaz. Orden del
    // fotograma (listado del port, herramientas_gs\salidas\esc_plat_fix): escena con Z (primitivas 1-28570), 4 pasadas
    // de contorno (28571-28574), efectos aditivos, copia a media resolucion del brillo sobre el buffer de Z (28832, a
    // partir de ahi la Z ya no vale), 8 pasadas de brillo, borrado de Z e interfaz. El disparador es la primera pasada
    // de contorno (llega aunque la opcion "contorno" la quite) y, si un fotograma no la trae, la copia del brillo.
    // sfn_sombreado_alterna.txt (N): se enciende y se apaga cada N lecturas del mando, con el nivel "normal" si la
    // opcion esta apagada. sfn_sombreado_ver.txt: pinta solo la sombra sobre blanco. sfn_sombreado_param.txt: "radio
    // alcance fuerza" (pruebas).
    GLuint progAoZ = 0, progAoCalcular = 0, progAoSuavizar = 0, progAoAplicar = 0, bufAoZ = 0, bufAoA = 0, bufAoB = 0;
    GLint uAoZ[5]{}, uAoC[5]{}, uAoS[3]{}, uAoA[9]{};
    size_t aoBytes = 0;
    bool aoHecho = false, aoEscena = false;
    uint32_t aoFbp = 0, aoFbw = 0, aoFpsm = 0, aoZbp = 0, aoZpsm = 0, aoAncho = 0, aoAlto = 0;
    double tAo = 0;
    const int aoAlterna = [] { int n = 0; if (FILE *f = std::fopen("sfn_sombreado_alterna.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 0; std::fclose(f); } return std::max(0, n); }();
    const bool aoVer = existe("sfn_sombreado_ver.txt");
    float aoParam[3] = {0.0f, 0.0f, 0.0f};
    const bool aoHayParam = [this] { bool ok = false; if (FILE *f = std::fopen("sfn_sombreado_param.txt", "r")) { ok = std::fscanf(f, "%f %f %f", &aoParam[0], &aoParam[1], &aoParam[2]) == 3; std::fclose(f); } return ok; }();
    bool aoAlternaOn = false;
    uint32_t aoAlternaN = 0;
    std::chrono::steady_clock::time_point aoAlternaT = std::chrono::steady_clock::now();
    int aoNivel() const
    {
        const int n = sfnOpciones().sombreado;
        if (aoAlterna > 0)
            return aoAlternaOn ? (n > 0 ? n : 2) : 0;
        return n;
    }
    void aoFotograma() // al acabar cada fotograma
    {
        aoHecho = false;
        aoEscena = false;
        if (aoAlterna <= 0)
            return;
        extern std::atomic<uint32_t> g_sfnLecturaMando;
        const bool on = ((g_sfnLecturaMando.load(std::memory_order_relaxed) / static_cast<uint32_t>(aoAlterna)) & 1u) != 0u;
        ++aoAlternaN;
        if (on == aoAlternaOn)
            return;
        const auto ahora = std::chrono::steady_clock::now();
        if (aoAlterna >= 30)
            std::fprintf(stderr, "[sfn:sombreado-ab] encendido=%d fps=%.2f\n", aoAlternaOn ? 1 : 0, aoAlternaN / std::chrono::duration<double>(ahora - aoAlternaT).count());
        aoAlternaT = ahora;
        aoAlternaN = 0;
        aoAlternaOn = on;
    }

    // Mira cada primitiva (solo con la opcion encendida): recuerda los buffers de la escena y lanza el sombreado.
    void sombreadoPrim(const GSPrimitiveBatch &b, const uint32_t *reg)
    {
        const auto &ctx = b.state.context;
        const uint32_t tipo = reg[0] & 7u;
        if (tipo >= GS_PRIM_TRIANGLE && tipo != GS_PRIM_SPRITE)
        {
            if (!ctx.zbuf.zmask && ctx.frame.fbp != ctx.zbuf.zbp && (ctx.frame.psm == GS_PSM_CT32 || ctx.frame.psm == GS_PSM_CT24))
            {
                aoEscena = true; // geometria con Z: de aqui salen los buffers de la escena
                aoFbp = reg[1]; aoFbw = reg[2]; aoFpsm = ctx.frame.psm; aoZbp = reg[5]; aoZpsm = ctx.zbuf.psm;
                aoAncho = std::min<uint32_t>(ctx.scissor.x1 + 1u, 1024u);
                aoAlto = std::min<uint32_t>(ctx.scissor.y1 + 1u, 1024u);
            }
            return;
        }
        if (tipo != GS_PRIM_SPRITE || !aoEscena || !b.state.prim.tme)
            return;
        const bool contorno = ctx.tex0.psm == 0x1Bu && ctx.tex0.tbp0 == reg[1] && ((reg[12] >> 14) & 1u) != 0u && b.state.prim.abe && reg[1] == aoFbp;
        const bool copiaBrillo = ctx.frame.fbp == ctx.zbuf.zbp && reg[1] == aoZbp;
        if (contorno || copiaBrillo)
            aplicarSombreado();
    }

    void aplicarSombreado()
    {
        aoHecho = true;
        const int nivel = aoNivel();
        if (nivel <= 0 || aoAncho < 16u || aoAlto < 16u)
            return;
        dibujarLote(0); // la escena opaca completa, con su Z
        subidasEscrito(aoFbp * 256u, aoFpsm, aoFbw, aoAlto, 0x00FFFFFFu); // color (conserva el byte alto)
        Cron cron(*this, tAo);
        const size_t bytes = static_cast<size_t>(aoAncho) * aoAlto * 4u;
        if (bytes > aoBytes)
        {
            for (GLuint *buf : {&bufAoZ, &bufAoA, &bufAoB})
            {
                if (!*buf)
                    gl.GenBuffers(1, buf);
                gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, *buf);
                gl.BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr, GL_DYNAMIC_DRAW);
            }
            aoBytes = bytes;
        }
        // Radio de busqueda en pixeles = radio * Z (la Z crece al acercarse): un personaje de 1,7 m mide ~100 pixeles con
        // Z ~5300, y se buscan ~45-50 cm. Los pixeles nativos son mas anchos que altos (512x448 en 4:3 o en 16:9): el radio
        // horizontal se encoge para que la zona sea redonda en pantalla. Alcance: diferencia relativa de distancia a
        // partir de la cual lo que hay delante ya no cuenta (objetos lejanos entre si).
        float radio = nivel == 1 ? 0.005f : 0.006f, alcance = nivel == 1 ? 0.06f : 0.08f, fuerza = nivel == 1 ? 1.1f : 1.9f;
        if (aoHayParam)
        {
            radio = aoParam[0]; alcance = aoParam[1]; fuerza = aoParam[2];
        }
        const float aspX = g_sfnPantallaAncha == 2 ? (27.0f * 512.0f) / (64.0f * 448.0f) : g_sfnPantallaAncha ? (9.0f * 512.0f) / (16.0f * 448.0f) : (3.0f * 512.0f) / (4.0f * 448.0f);
        const GLuint grupos = (aoAncho * aoAlto + 255u) / 256u;
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        gl.UseProgram(progAoZ);
        const uint32_t vz[5] = {aoZbp, aoFbw, aoZpsm, aoAncho, aoAlto};
        for (int i = 0; i < 5; ++i)
            gl.Uniform1ui(uAoZ[i], vz[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufAoZ);
        gl.DispatchCompute(grupos, 1, 1);
        barrera();
        gl.UseProgram(progAoCalcular);
        const uint32_t vc[5] = {aoAncho, aoAlto, fbits(radio), fbits(aspX), fbits(alcance)};
        for (int i = 0; i < 5; ++i)
            gl.Uniform1ui(uAoC[i], vc[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufAoA);
        gl.DispatchCompute(grupos, 1, 1);
        barrera();
        gl.UseProgram(progAoSuavizar);
        gl.Uniform1ui(uAoS[0], aoAncho);
        gl.Uniform1ui(uAoS[1], aoAlto);
        for (uint32_t dir = 0; dir < 2u; ++dir)
        {
            gl.Uniform1ui(uAoS[2], dir);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, dir == 0u ? bufAoA : bufAoB);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, dir == 0u ? bufAoB : bufAoA);
            gl.DispatchCompute(grupos, 1, 1);
            barrera();
        }
        gl.UseProgram(progAoAplicar);
        const uint32_t va[9] = {aoFbp, aoFbw, aoFpsm, aoZbp, aoZpsm, aoAncho, aoAlto, fbits(fuerza), aoVer ? 1u : 0u};
        for (int i = 0; i < 9; ++i)
            gl.Uniform1ui(uAoA[i], va[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufAoA);
        gl.DispatchCompute(grupos, 1, 1);
        barrera();
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufPrims);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufCluts);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, bufBaldosas);
        gpuSucia = true;
    }

    void dibujarLote(int motivo = 0)
    {
        if (brilloPend)
            aplicarBrillo(); // dibuja el lote pendiente y despues el resplandor
        vaciarCluts(); // las primitivas usan esas ranuras (y lo que haga falta despues ve la VRAM al dia)
        if (nPrims == 0u)
            return;
        Cron cron(*this, tDib);
        SfnAtasco atasco("dibujarLote");
        // Baldosas usadas (en orden) con su lista de primitivas.
        balInfo.clear();
        balLista.clear();
        for (const uint32_t t : baldosasUsadas)
        {
            std::vector<uint32_t> &l = porBaldosa[t];
            balInfo.push_back(t % kBaldosasLado);
            balInfo.push_back(t / kBaldosasLado);
            balInfo.push_back(static_cast<uint32_t>(balLista.size()));
            balInfo.push_back(static_cast<uint32_t>(l.size()));
            balLista.insert(balLista.end(), l.begin(), l.end());
            l.clear();
        }
        const GLuint prog = progDib();
        gl.UseProgram(prog);
        {
        SfnAtasco at1("lote: subir datos");
        gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufPrims);
        gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, nPrims * kPT * 4, prims.data());
        gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufBaldosas);
        gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(balInfo.size() * 4u), balInfo.data());
        gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufLista);
        if (balLista.size() * 4u > (1u << 20))
            gl.BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(balLista.size() * 4u), balLista.data(), GL_STREAM_DRAW);
        else
            gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(balLista.size() * 4u), balLista.data());
        }
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufPrims);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufCluts);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, bufBaldosas);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, bufLista);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, bufTextoHd);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, bufTexHd);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, bufTexHdTabla);
        const bool comprobar = check24 && esc == 3u && progDibujo24 && progComparar;
        const GLsizeiptr bytesVram = static_cast<GLsizeiptr>(kVramBytes) * esc * esc;
        if (comprobar)
        {
            // Copia de la VRAM antes del lote: el de 24x24 dibuja sobre ella con las mismas listas (baldosas de 5).
            if (!bufVramB)
            {
                bufVramB = crearBuffer(bytesVram, nullptr);
                bufCmp = crearBuffer(8, nullptr);
            }
            gl.BindBuffer(GL_COPY_READ_BUFFER, bufVram);
            gl.BindBuffer(GL_COPY_WRITE_BUFFER, bufVramB);
            gl.CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bytesVram);
            barrera();
        }
        auto despachar = [&](GLuint p)
        {
            gl.UseProgram(p);
            // SFN (13-11): la posicion del uniform se pide una sola vez por programa. Pedirla en cada lote era una
            // consulta sincrona al driver (el hilo espera a que el driver se ponga al dia) en mitad del dibujo.
            GLint uPrimera = -1;
            for (const auto &e : uPrimeraDe)
                if (e.first == p)
                    uPrimera = e.second;
            if (uPrimera == -1)
            {
                uPrimera = gl.GetUniformLocation(p, "uPrimeraBaldosa");
                uPrimeraDe.push_back({p, uPrimera});
            }
            for (size_t hecho = 0; hecho < baldosasUsadas.size(); hecho += 65535u)
            {
                gl.Uniform1ui(uPrimera, static_cast<GLuint>(hecho));
                gl.DispatchCompute(static_cast<GLuint>(std::min<size_t>(65535u, baldosasUsadas.size() - hecho)), 1, 1);
            }
        };
        {
        SfnAtasco at2("lote: despachar");
        const int consulta = relojEmpezar();
        despachar(prog);
        barrera();
        relojTerminar(consulta);
        }
        if (comprobar)
        {
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVramB);
            despachar(progDibujo24);
            barrera();
            const uint32_t ini[2] = {0u, 0xFFFFFFFFu};
            gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufCmp);
            gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 8, ini);
            gl.UseProgram(progComparar);
            const uint32_t palabras = static_cast<uint32_t>(bytesVram / 4);
            gl.Uniform1ui(gl.GetUniformLocation(progComparar, "uCuenta"), palabras);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufVramB);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufCmp);
            gl.DispatchCompute((palabras + 255u) / 256u, 1, 1);
            barrera();
            uint32_t r[2] = {0u, 0u};
            gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufCmp);
            gl.GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 8, r);
            ++check24Lotes;
            if (r[0] != 0u)
                ++check24Mal;
            if ((r[0] != 0u && check24Mal <= 20u) || (check24Lotes % 2000u) == 0u)
                std::fprintf(stderr, "[sfn:gpu-check24] lotes=%llu con diferencias=%llu (este: %u palabras distintas, primera %u)\n",
                             static_cast<unsigned long long>(check24Lotes), static_cast<unsigned long long>(check24Mal), r[0], r[0] ? r[1] : 0u);
            // el resto del codigo da por hecho estos enlaces
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufPrims);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufCluts);
        }
        ++nLotes;
        ++nMotivo[motivo];
        nPrimsTot += nPrims;
        nPrims = 0;
        baldosasUsadas.clear();
        loteEscribe.clear();
        loteLee.clear();
        loteBufs.clear();
        ultValido = false;
        gpuSucia = true;
        // Pocos lotes en vuelo: si el GS llena la cola de la tarjeta, la ventana (otro contexto de OpenGL) espera su
        // turno ~0,5 s (medido a x3 y x4). Con como mucho kMaxEnVuelo lotes pendientes, se cuela entre medias.
        if (gl.FenceSync)
        {
            {
            SfnAtasco at3("lote: crear valla y vaciar");
            enVuelo.push_back(gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0));
            gl.Flush();
            }
            SfnAtasco at4("lote: esperar valla");
            while (enVuelo.size() > kMaxEnVuelo)
            {
                gl.ClientWaitSync(enVuelo.front(), GL_SYNC_FLUSH_COMMANDS_BIT, 10000000000ull);
                gl.DeleteSync(enVuelo.front());
                enVuelo.erase(enVuelo.begin());
            }
        }
    }
    // sfn_en_vuelo.txt con un numero lo cambia (pruebas).
    const size_t kMaxEnVuelo = [] { int n = 2; if (FILE *f = std::fopen("sfn_en_vuelo.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 2; std::fclose(f); } return static_cast<size_t>(std::max(1, n)); }();
    std::vector<GLsync> enVuelo;

    // Prepara el registro de una primitiva (las mismas cuentas de preparacion que el backend de CPU).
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
    static bool sfnSpriteCentros(uint32_t psm, float a, float b, float &ua, float &ub, bool enteras = false)
    {
        static const bool viejo = [] { FILE *t = std::fopen("sfn_sprite_medio.txt", "r"); if (t) std::fclose(t); return t != nullptr; }();
        if (viejo || (psm != 0x13u && psm != 0x14u && psm != 0x1Bu && psm != 0x24u && psm != 0x2Cu))
            return false;
        auto medio = [](float u) { return std::fabs(u - std::floor(u) - 0.5f) < 0.02f; };
        if (a != std::floor(a) || b != std::floor(b) || !medio(ua) || !medio(ub) || std::fabs(ub - ua) < 0.5f)
            return false;
        const float d = ub > ua ? 0.5f : -0.5f;
        ua -= d;
        ub += enteras ? d : -d;
        return true;
    }

    bool prepararPrim(const GSPrimitiveBatch &b, uint32_t *r)
    {
        const GSDrawState &st = b.state;
        const auto &ctx = st.context;
        std::memset(r, 0, kPT * 4u);
        const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
        const uint32_t tipo = static_cast<uint32_t>(st.prim.type) & 7u;
        r[0] = tipo | (st.prim.iip ? 1u << 4 : 0u) | (st.prim.tme ? 1u << 5 : 0u) | (st.prim.fge ? 1u << 6 : 0u) |
               (st.prim.abe ? 1u << 7 : 0u) | (st.prim.fst ? 1u << 8 : 0u) | (st.pabe ? 1u << 9 : 0u) |
               (st.linearFilter ? 1u << 10 : 0u);
        r[1] = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        r[2] = std::max<uint32_t>(ctx.frame.fbw, 1u);
        r[3] = ctx.frame.psm;
        r[4] = ctx.frame.fbmsk;
        r[5] = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
        r[6] = ctx.zbuf.psm;
        r[7] = ctx.zbuf.zmask ? 1u : 0u;
        r[8] = ctx.scissor.x0;
        r[9] = ctx.scissor.x1;
        r[10] = ctx.scissor.y0;
        r[11] = ctx.scissor.y1;
        r[12] = static_cast<uint32_t>(ctx.test);
        r[13] = static_cast<uint32_t>(ctx.test >> 32);
        r[14] = static_cast<uint32_t>(ctx.alpha);
        r[15] = static_cast<uint32_t>(ctx.alpha >> 32);
        r[16] = static_cast<uint32_t>(ctx.fba & 1u);
        r[17] = st.fogR | (st.fogG << 8) | (st.fogB << 16);
        r[18] = ctx.tex0.tbp0;
        r[19] = ctx.tex0.tbw;
        r[20] = ctx.tex0.psm;
        r[21] = st.textureWidth;
        r[22] = st.textureHeight;
        r[23] = ctx.tex0.tcc | (ctx.tex0.tfx << 8);
        r[24] = ctx.tex0.cpsm | (ctx.tex0.csm << 8) | (ctx.tex0.csa << 16);
        r[25] = st.texa.ta0 | ((st.texa.aem ? 1u : 0u) << 8) | (st.texa.ta1 << 16);
        r[26] = static_cast<uint32_t>(ctx.clamp);
        r[27] = static_cast<uint32_t>(ctx.clamp >> 32);
        r[28] = ranuraClut;
        for (uint32_t k = 0; k < 3u; ++k)
        {
            const GSVertex &v = b.vertices[k];
            uint32_t *q = r + 48u + k * 12u;
            q[0] = fbits(v.x);
            q[1] = fbits(v.y);
            uint64_t zb;
            std::memcpy(&zb, &v.z, 8);
            q[2] = static_cast<uint32_t>(zb);
            q[3] = static_cast<uint32_t>(zb >> 32);
            q[4] = v.r | (v.g << 8) | (v.b << 16) | (static_cast<uint32_t>(v.a) << 24);
            q[5] = v.fog;
            q[6] = fbits(v.q);
            q[7] = fbits(v.s);
            q[8] = fbits(v.t);
            q[9] = v.u;
            q[10] = v.v;
            q[11] = fbits(static_cast<float>(v.z)); // Z en float (resolucion interna)
        }
        int bx0, by0, bx1, by1;
        if (tipo == GS_PRIM_SPRITE)
        {
            const GSVertex &v0 = b.vertices[0], &v1 = b.vertices[1];
            int x0 = static_cast<int>(v0.x) - ofx, y0 = static_cast<int>(v0.y) - ofy;
            int x1 = static_cast<int>(v1.x) - ofx, y1 = static_cast<int>(v1.y) - ofy;
            if (x0 > x1) std::swap(x0, x1);
            if (y0 > y1) std::swap(y0, y1);
            const int spanX = std::max(1, x1 - x0), spanY = std::max(1, y1 - y0);
            const int ux1 = x0 + spanX - 1, uy1 = y0 + spanY - 1;
            if (ux1 < ctx.scissor.x0 || x0 > ctx.scissor.x1 || uy1 < ctx.scissor.y0 || y0 > ctx.scissor.y1)
                return false;
            bx0 = GSInternal::clampInt(x0, ctx.scissor.x0, ctx.scissor.x1);
            by0 = GSInternal::clampInt(y0, ctx.scissor.y0, ctx.scissor.y1);
            bx1 = GSInternal::clampInt(ux1, ctx.scissor.x0, ctx.scissor.x1);
            by1 = GSInternal::clampInt(uy1, ctx.scissor.y0, ctx.scissor.y1);
            r[33] = static_cast<uint32_t>(x0);
            r[34] = static_cast<uint32_t>(y0);
            r[35] = fbits(std::max(1.0f, static_cast<float>(spanX)));
            r[36] = fbits(std::max(1.0f, static_cast<float>(spanY)));
            if (st.prim.tme)
            {
                float u0f, v0f, u1f, v1f;
                if (st.prim.fst)
                {
                    u0f = static_cast<float>(v0.u >> 4);
                    v0f = static_cast<float>(v0.v >> 4);
                    u1f = static_cast<float>(v1.u >> 4);
                    v1f = static_cast<float>(v1.v >> 4);
                }
                else
                {
                    auto fq = [](float q) { return (std::fabs(q) > 1.0e-8f) ? q : 1.0f; };
                    const float q0 = fq(v0.q), q1 = fq(v1.q);
                    u0f = (v0.s / q0) * static_cast<float>(st.textureWidth);
                    v0f = (v0.t / q0) * static_cast<float>(st.textureHeight);
                    u1f = (v1.s / q1) * static_cast<float>(st.textureWidth);
                    v1f = (v1.t / q1) * static_cast<float>(st.textureHeight);
                }
                if (!st.prim.fst)
                {
                    int p0 = 0, sp = 0;
                    if (sfnSpriteFraccion(v0.x, v1.x, ofx, u0f, u1f, p0, sp, u0f, u1f))
                    {
                        bx0 = GSInternal::clampInt(p0, ctx.scissor.x0, ctx.scissor.x1);
                        bx1 = GSInternal::clampInt(p0 + sp - 1, ctx.scissor.x0, ctx.scissor.x1);
                        if (p0 + sp - 1 < ctx.scissor.x0 || p0 > ctx.scissor.x1) return false;
                        r[33] = static_cast<uint32_t>(p0);
                        r[35] = fbits(static_cast<float>(sp));
                    }
                    if (sfnSpriteFraccion(v0.y, v1.y, ofy, v0f, v1f, p0, sp, v0f, v1f))
                    {
                        by0 = GSInternal::clampInt(p0, ctx.scissor.y0, ctx.scissor.y1);
                        by1 = GSInternal::clampInt(p0 + sp - 1, ctx.scissor.y0, ctx.scissor.y1);
                        if (p0 + sp - 1 < ctx.scissor.y0 || p0 > ctx.scissor.y1) return false;
                        r[34] = static_cast<uint32_t>(p0);
                        r[36] = fbits(static_cast<float>(sp));
                    }
                    // Diagnostico (27-12): sfn_sprite_lista.txt con una lectura del mando apunta los 400 rectangulos siguientes.
                    static const int s_lista = [] { int n = -1; if (FILE *f = std::fopen("sfn_sprite_lista.txt", "r")) { if (std::fscanf(f, "%d", &n) != 1) n = 0; std::fclose(f); } return n; }();
                    static int s_nLista = 0;
                    extern std::atomic<uint32_t> g_sfnLecturaMando;
                    if (s_lista >= 0 && s_nLista < 400 && g_sfnLecturaMando.load(std::memory_order_relaxed) >= static_cast<uint32_t>(s_lista) && ++s_nLista)
                        std::fprintf(stderr, "[sfn:rect] psm=%x tex=%ux%u tbp=%x xy=(%.4f,%.4f)-(%.4f,%.4f) of=%.4f,%.4f uv=(%.4f,%.4f)-(%.4f,%.4f)\n", static_cast<unsigned>(ctx.tex0.psm),
                                     static_cast<unsigned>(st.textureWidth), static_cast<unsigned>(st.textureHeight), static_cast<unsigned>(ctx.tex0.tbp0), v0.x, v0.y, v1.x, v1.y,
                                     ctx.xyoffset.ofx / 16.0, ctx.xyoffset.ofy / 16.0, u0f, v0f, u1f, v1f);
                    // Bits 12 y 13: el shader no lee fuera de los texeles del rectangulo (a resolucion interna, el filtro).
                    // SFN (27-12): retratos y fondos de los dialogos: piezas de 64x64 dibujadas a 64 pixeles con la textura de 0,5 a
                    // 63,5 (medido con sfn_sprite_lista.txt). En cada union se perdia un texel y, a resolucion interna, las lineas del
                    // dibujo daban un salto. Se leen enteras, de 0 a 64. Se reconocen por la altura (un texel menos que los pixeles):
                    // el ancho puede venir estrechado en panoramico. A x1 se queda como en la consola. sfn_cara_vieja.txt: como antes.
                    static const bool s_caraVieja = [] { FILE *f = std::fopen("sfn_cara_vieja.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
                    const bool enteras = esc > 1u && !s_caraVieja && std::fabs(std::fabs(v1f - v0f) + 1.0f - std::fabs(v1.y - v0.y)) < 0.02f;
                    if (sfnSpriteCentros(ctx.tex0.psm, v0.x, v1.x, u0f, u1f, enteras)) r[0] |= 1u << 12;
                    if (sfnSpriteCentros(ctx.tex0.psm, v0.y, v1.y, v0f, v1f, enteras)) r[0] |= 1u << 13;
                }
                r[37] = fbits(u0f);
                r[38] = fbits(v0f);
                r[39] = fbits(u1f);
                r[40] = fbits(v1f);
            }
            r[41] = static_cast<uint32_t>(v1.z);
            r[42] = v1.r | (v1.g << 8) | (v1.b << 16) | (static_cast<uint32_t>(v1.a) << 24);
            r[43] = v1.fog;
        }
        else if (tipo >= GS_PRIM_TRIANGLE)
        {
            const GSVertex &v0 = b.vertices[0], &v1 = b.vertices[1], &v2 = b.vertices[2];
            const float fx0 = v0.x - static_cast<float>(ofx), fy0 = v0.y - static_cast<float>(ofy);
            const float fx1 = v1.x - static_cast<float>(ofx), fy1 = v1.y - static_cast<float>(ofy);
            const float fx2 = v2.x - static_cast<float>(ofx), fy2 = v2.y - static_cast<float>(ofy);
            // SFN 22-11 (ligero): minimo y maximo de 3 a mano; std::min({...}) llamaba a la rutina vectorizada de la
            // biblioteca (~3 % del hilo del GS). Mismo valor.
            auto min3 = [](float a, float b2, float c) { return std::min(std::min(a, b2), c); };
            auto max3 = [](float a, float b2, float c) { return std::max(std::max(a, b2), c); };
            if (ligeroCheck)
            {
                ++chkMinMax;
                if (min3(fx0, fx1, fx2) != std::min({fx0, fx1, fx2}) || max3(fx0, fx1, fx2) != std::max({fx0, fx1, fx2}) ||
                    min3(fy0, fy1, fy2) != std::min({fy0, fy1, fy2}) || max3(fy0, fy1, fy2) != std::max({fy0, fy1, fy2}))
                    ++chkMinMaxMal;
            }
            int minX = static_cast<int>(std::floor(ligero ? min3(fx0, fx1, fx2) : std::min({fx0, fx1, fx2})));
            int maxX = static_cast<int>(std::ceil(ligero ? max3(fx0, fx1, fx2) : std::max({fx0, fx1, fx2})));
            int minY = static_cast<int>(std::floor(ligero ? min3(fy0, fy1, fy2) : std::min({fy0, fy1, fy2})));
            int maxY = static_cast<int>(std::ceil(ligero ? max3(fy0, fy1, fy2) : std::max({fy0, fy1, fy2})));
            bx0 = GSInternal::clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
            bx1 = GSInternal::clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
            by0 = GSInternal::clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
            by1 = GSInternal::clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);
            const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
            if (denom == 0.0f || !std::isfinite(denom))
                return false;
            r[33] = fbits(fx0); r[34] = fbits(fy0); r[35] = fbits(fx1); r[36] = fbits(fy1); r[37] = fbits(fx2); r[38] = fbits(fy2);
            r[39] = fbits(denom < 0.0f ? -1.0f : 1.0f);
            r[40] = fbits(1.0f / std::fabs(denom));
            // SFN (27-12): en lo translucido, a resolucion interna, la arista compartida se pinta una sola vez (ladoDentro en el
            // shader). sfn_arista_doble.txt vuelve a lo de antes.
            static const bool s_aristaDoble = [] { FILE *f = std::fopen("sfn_arista_doble.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            if (st.prim.abe && !s_aristaDoble)
                r[0] |= 1u << 14;
        }
        else if (tipo >= GS_PRIM_LINE)
        {
            const int x0 = static_cast<int>(b.vertices[0].x) - ofx, y0 = static_cast<int>(b.vertices[0].y) - ofy;
            const int x1 = static_cast<int>(b.vertices[1].x) - ofx, y1 = static_cast<int>(b.vertices[1].y) - ofy;
            r[33] = static_cast<uint32_t>(x0); r[34] = static_cast<uint32_t>(y0);
            r[35] = static_cast<uint32_t>(x1); r[36] = static_cast<uint32_t>(y1);
            // SFN (23-11): a resolucion interna la linea se traza fina en la rejilla de submuestras (pixelLinea, bit 0 de
            // r[41]) con los extremos con decimales: antes cada pixel de la linea llenaba un bloque ESCxESC y la lluvia
            // (lineas casi verticales) salia a escalones. A x1 o con sfn_lineas_nativas.txt, Bresenham exacto como antes.
            static const bool s_lineasNativas = [] { FILE *f = std::fopen("sfn_lineas_nativas.txt", "r"); if (f) std::fclose(f); return f != nullptr; }();
            const bool fina = esc > 1u && !s_lineasNativas;
            r[41] = fina ? 1u : 0u;
            const int m = fina ? 1 : 0; // margen: la linea fina puede caer en el pixel de al lado
            if (fina)
            {
                r[37] = fbits(b.vertices[0].x - static_cast<float>(ofx)); r[38] = fbits(b.vertices[0].y - static_cast<float>(ofy));
                r[39] = fbits(b.vertices[1].x - static_cast<float>(ofx)); r[40] = fbits(b.vertices[1].y - static_cast<float>(ofy));
            }
            bx0 = std::max(std::min(x0, x1) - m, static_cast<int>(ctx.scissor.x0));
            bx1 = std::min(std::max(x0, x1) + m, static_cast<int>(ctx.scissor.x1));
            by0 = std::max(std::min(y0, y1) - m, static_cast<int>(ctx.scissor.y0));
            by1 = std::min(std::max(y0, y1) + m, static_cast<int>(ctx.scissor.y1));
        }
        else
        {
            bx0 = bx1 = static_cast<int>(b.vertices[0].x) - ofx;
            by0 = by1 = static_cast<int>(b.vertices[0].y) - ofy;
            if (bx0 < ctx.scissor.x0 || bx0 > ctx.scissor.x1 || by0 < ctx.scissor.y0 || by0 > ctx.scissor.y1)
                return false;
        }
        if (bx1 < bx0 || by1 < by0 || bx0 < 0 || by0 < 0 || bx1 >= 2048 || by1 >= 2048)
            return false;
        r[29] = static_cast<uint32_t>(bx0);
        r[30] = static_cast<uint32_t>(by0);
        r[31] = static_cast<uint32_t>(bx1);
        r[32] = static_cast<uint32_t>(by1);
        return true;
    }

    void anadirPrim(const GSPrimitiveBatch &b)
    {
        uint32_t reg[kPT];
        if (!prepararPrim(b, reg))
            return;
        if (!aoHecho && progAoAplicar != 0u && !sombra && (sfnOpciones().sombreado > 0 || aoAlterna > 0))
            sombreadoPrim(b, reg);
        if ((brilloActivo() || brilloPend) && brilloPrim(b, reg))
            return;
        marcarTextoHd(b, reg);
        marcarTexturaHd(b, reg);
        const auto &ctx = b.state.context;
        // SFN (13-11): contorno oscuro de los personajes. El juego marca en el canal alfa de la imagen la silueta de
        // personajes y objetos sueltos y, al acabar la escena, dibuja 4 rectangulos a pantalla completa con esa silueta
        // en negro (alfa 0x30), desplazados 0 y 2 pixeles, solo donde el destino no es silueta (DATE): un borde oscuro
        // de 2 pixeles arriba y a la izquierda de cada personaje. Dato sacado del listado de primitivas del port
        // (herramientas_gs\salidas\esc_plat_fix, primitivas 28571-28574). A resolucion nativa es un sombreado suave; a
        // resolucion interna es un reborde negro con escalones. Opcion "contorno": 0 original, 1 suave (mitad de
        // intensidad), 2 quitado.
        if ((reg[0] & 7u) == 6u && b.state.prim.tme && ctx.tex0.psm == 0x1Bu && ctx.tex0.tbp0 == reg[1] && ((reg[12] >> 14) & 1u) != 0u &&
            b.state.prim.abe)
        {
            const int modo = sfnOpciones().contorno;
            if (modo == 2)
                return;
            if (modo == 1)
                reg[42] = (reg[42] & 0x00FFFFFFu) | (((reg[42] >> 24) / 2u) << 24);
        }
        // Rangos de memoria que toca: buffer de color y de Z (escribe) y textura (lee).
        const uint32_t alto = static_cast<uint32_t>(ctx.scissor.y1) + 1u;
        Rango f, z, t{0u, 0u};
        rangoBuffer(GSInternal::framePageBaseToBlock(ctx.frame.fbp) * 256u, ctx.frame.psm, ctx.frame.fbw, alto, f.lo, f.hi);
        rangoBuffer(GSInternal::framePageBaseToBlock(ctx.zbuf.zbp) * 256u, ctx.zbuf.psm, ctx.frame.fbw, alto, z.lo, z.hi);
        if (b.state.prim.tme)
        {
            // SFN diagnostico temporal (sfn_hd_diag.txt): texturas que usan las primitivas.
            static const bool s_d = existe("sfn_hd_diag.txt");
            static int s_n = 0;
            static const auto s_t0 = std::chrono::steady_clock::now();
            if (s_d && std::chrono::steady_clock::now() - s_t0 > std::chrono::seconds(70) && s_n < 400 && ++s_n)
                std::fprintf(stderr, "[sfn:hd-usa] tbp=%x tbw=%u psm=%x tam=%dx%d cbp=%x cpsm=%x csm=%u csa=%u cld=%u fbp=%x tipo=%u\n", ctx.tex0.tbp0,
                             ctx.tex0.tbw, ctx.tex0.psm, b.state.textureWidth, b.state.textureHeight, ctx.tex0.cbp, ctx.tex0.cpsm, ctx.tex0.csm,
                             ctx.tex0.csa, ctx.tex0.cld, ctx.frame.fbp, static_cast<uint32_t>(b.state.prim.type));
        }
        const bool tex = b.state.prim.tme;
        if (tex)
        {
            const uint32_t w64 = std::max<uint32_t>(ctx.tex0.tbw, (static_cast<uint32_t>(b.state.textureWidth) + 63u) / 64u);
            rangoBuffer(ctx.tex0.tbp0 * 256u, ctx.tex0.psm, w64, std::max<uint32_t>(b.state.textureHeight, 1u), t.lo, t.hi);
            t.hi += kPaginaBytes; // tbp0 puede no estar alineado a pagina
        }
        // SFN (12-11): bits que escribe esta primitiva en el color y en el Z, y bits que lee su textura (ver Rango::bits).
        // Antes bastaba con que los rangos se solaparan para cortar el lote: en la zona alta de Greensleeves eso eran
        // unos 135 cortes por fotograma (el 87 %), casi todos por texturas PSMT8H metidas en el byte alto del color o
        // del Z, que el dibujo no toca. sfn_lote_sin_mascaras.txt vuelve a lo de antes (pruebas).
        if (mascarasLote)
        {
            if (ctx.frame.psm == GS_PSM_CT32)
                f.bits = ~ctx.frame.fbmsk;
            else if (ctx.frame.psm == GS_PSM_CT24)
                f.bits = 0x00FFFFFFu & ~ctx.frame.fbmsk;
            if (ctx.zbuf.zmask)
                z.bits = 0u;
            else if (ctx.zbuf.psm == 0x31u) // Z de 24 bits
                z.bits = 0x00FFFFFFu;
            if (tex)
            {
                if (ctx.tex0.psm == 0x1Bu) t.bits = 0xFF000000u;      // PSMT8H
                else if (ctx.tex0.psm == 0x24u) t.bits = 0x0F000000u; // PSMT4HL
                else if (ctx.tex0.psm == 0x2Cu) t.bits = 0xF0000000u; // PSMT4HH
                else if (ctx.tex0.psm == GS_PSM_CT24) t.bits = 0x00FFFFFFu;
            }
        }
        // Si la textura lee algo que el lote escribe, o si escribe en algo que el lote lee como textura o en otro
        // buffer que se solapa con los del lote, primero se dibuja el lote.
        const uint64_t claveF = (static_cast<uint64_t>(ctx.frame.fbp) << 32) | (static_cast<uint64_t>(ctx.frame.fbw) << 8) | ctx.frame.psm;
        const uint64_t claveZ = (static_cast<uint64_t>(ctx.zbuf.zbp) << 32) | (static_cast<uint64_t>(ctx.frame.fbw) << 8) | ctx.zbuf.psm | (1ull << 7);
        // SFN (12-11): atajo. Si esta primitiva usa exactamente los mismos buffers y la misma textura que la anterior
        // (lo normal: miles seguidas), y entre medias no ha cambiado nada (ni el lote ni las paginas marcadas), el
        // resultado de todas las comprobaciones de abajo es el mismo que el de la anterior: sin conflicto. Con los lotes
        // grandes, recorrer las listas en cada primitiva era el 20 % del hilo del GS (perfil del 12-11).
        // sfn_lote_sin_atajo.txt lo quita; sfn_lote_atajo_check.txt hace ademas las cuentas largas y compara.
        auto igual = [](const Rango &a, const Rango &c) { return a.lo == c.lo && a.hi == c.hi && a.bits == c.bits; };
        const bool rapido = atajoLote && ultValido && nPrims < kMaxPrims && igual(f, ultF) && igual(z, ultZ) && claveF == ultClaveF &&
                            claveZ == ultClaveZ && tex == ultTex && (!tex || igual(t, ultT));
        if (rapido && !atajoCheck)
        {
            if (ultAlta)
                reg[0] |= 1u << 11;
        }
        else
        {
        int motivo = nPrims >= kMaxPrims ? 1 : 0;
        bool vaciar = motivo != 0;
        if (!vaciar && tex)
            for (const Rango &e : loteEscribe)
                if ((t.bits & e.bits) != 0u && solapa(t.lo, t.hi, e.lo, e.hi)) { vaciar = true; motivo = 2; break; }
        if (!vaciar)
            for (const Rango &e : loteLee)
                if (((f.bits & e.bits) != 0u && solapa(f.lo, f.hi, e.lo, e.hi)) || ((z.bits & e.bits) != 0u && solapa(z.lo, z.hi, e.lo, e.hi))) { vaciar = true; motivo = 3; break; }
        // Buffers de color y Z: dentro del lote cada pixel lo escribe un solo hilo y en orden, pero solo si todas las
        // primitivas usan exactamente el mismo buffer (base, ancho y formato) para esa memoria. Si no, primero el lote.
        auto choca = [&](const Rango &r, uint64_t clave)
        {
            for (const Buf &e : loteBufs)
                if (solapa(r.lo, r.hi, e.lo, e.hi) && e.clave != clave)
                    return true;
            return false;
        };
        if (!vaciar && (choca(f, claveF) || choca(z, claveZ) || (solapa(f.lo, f.hi, z.lo, z.hi) && claveF != claveZ)))
        {
            vaciar = true;
            motivo = 4;
        }
        const bool altaLenta = esc > 1u && tex && algunaAlta(t);
        if (rapido) // solo con sfn_lote_atajo_check.txt: el atajo habria dicho «sin cortar» y ultAlta
        {
            ++atajoComprobadas;
            if (vaciar || altaLenta != ultAlta)
            {
                if (atajoMal++ < 20u)
                    std::fprintf(stderr, "[sfn:lote-atajo] DISTINTO: cortar=%d (motivo %d) alta=%d atajo alta=%d\n", vaciar ? 1 : 0, motivo, altaLenta ? 1 : 0, ultAlta ? 1 : 0);
            }
            if ((atajoComprobadas % 2000000u) == 0u)
                std::fprintf(stderr, "[sfn:lote-atajo] comprobadas=%llu distintas=%llu\n", static_cast<unsigned long long>(atajoComprobadas), static_cast<unsigned long long>(atajoMal));
        }
        if (vaciar)
            dibujarLote(motivo);
        subidasInvalidar(f); // lo que esta primitiva dibuja deja de valer como subida guardada
        subidasInvalidar(z);
        if (esc > 1u)
        {
            // Resolucion interna: textura que el juego dibujo -> se lee en la rejilla fina (bit 11). Lo que dibuja
            // esta primitiva queda marcado como dibujado.
            if (altaLenta)
                reg[0] |= 1u << 11;
            marcarPaginas(f, true);
            marcarPaginas(z, true);
        }
        anadirBuf(f, claveF);
        anadirBuf(z, claveZ);
        anadirRango(loteEscribe, f);
        anadirRango(loteEscribe, z);
        if (tex)
            anadirRango(loteLee, t);
        // Para el atajo de la siguiente primitiva. No vale si esta primitiva choca consigo misma (su textura lee bits
        // que ella escribe, o color y Z comparten memoria con formatos distintos): la siguiente igual si corta el lote.
        const bool propio = (tex && (((t.bits & f.bits) != 0u && solapa(t.lo, t.hi, f.lo, f.hi)) || ((t.bits & z.bits) != 0u && solapa(t.lo, t.hi, z.lo, z.hi)))) ||
                            (solapa(f.lo, f.hi, z.lo, z.hi) && claveF != claveZ);
        ultF = f; ultZ = z; ultT = t; ultTex = tex; ultClaveF = claveF; ultClaveZ = claveZ;
        ultAlta = esc > 1u && tex && algunaAlta(t); // lo que veria la siguiente (con las paginas de esta ya marcadas)
        ultValido = !propio;
        }
        std::memcpy(prims.data() + nPrims * kPT, reg, kPT * 4u);
        const int tx0 = static_cast<int>(reg[29]) / baldosa, ty0 = static_cast<int>(reg[30]) / baldosa;
        const int tx1 = static_cast<int>(reg[31]) / baldosa, ty1 = static_cast<int>(reg[32]) / baldosa;
        // Triangulos: solo las baldosas que de verdad corta (no todas las de su rectangulo; un triangulo fino en
        // diagonal hacia recorrer la lista a muchas baldosas que no toca). Mismas cuentas que el shader (pesos
        // baricentricos): se descarta la baldosa si en sus cuatro esquinas un peso queda claramente por debajo de 0.
        const uint32_t tipoPrim = reg[0] & 7u;
        const bool triangulo = tipoPrim >= GS_PRIM_TRIANGLE && tipoPrim != GS_PRIM_SPRITE;
        float fx0 = 0, fy0 = 0, fx1 = 0, fy1 = 0, fx2 = 0, fy2 = 0, wind = 0, inv = 0;
        if (triangulo)
        {
            std::memcpy(&fx0, &reg[33], 4); std::memcpy(&fy0, &reg[34], 4); std::memcpy(&fx1, &reg[35], 4);
            std::memcpy(&fy1, &reg[36], 4); std::memcpy(&fx2, &reg[37], 4); std::memcpy(&fy2, &reg[38], 4);
            std::memcpy(&wind, &reg[39], 4); std::memcpy(&inv, &reg[40], 4);
        }
        auto cortaBaldosa = [&](int tx, int ty)
        {
            const float x0 = static_cast<float>(tx * baldosa), y0 = static_cast<float>(ty * baldosa);
            const float x1 = x0 + static_cast<float>(baldosa), y1 = y0 + static_cast<float>(baldosa);
            float m0 = -1e30f, m1 = -1e30f, m2 = -1e30f;
            for (int c = 0; c < 4; ++c)
            {
                const float px = (c & 1) ? x1 : x0, py = (c & 2) ? y1 : y0;
                const float w0 = ((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * wind * inv;
                const float w1 = ((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * wind * inv;
                m0 = std::max(m0, w0);
                m1 = std::max(m1, w1);
                m2 = std::max(m2, 1.0f - w0 - w1);
            }
            constexpr float kMargen = -1.0e-3f;
            return m0 >= kMargen && m1 >= kMargen && m2 >= kMargen;
        };
        // SFN 22-11 (ligero): los pesos de cada esquina de la rejilla se calculan una vez (cada esquina la comparten hasta
        // 4 baldosas) con las mismas cuentas y el mismo orden que cortaBaldosa: mismo resultado.
        const bool varias = triangulo && (tx1 > tx0 || ty1 > ty0);
        const int nxE = tx1 - tx0 + 2, nyE = ty1 - ty0 + 2;
        const bool rejilla = ligero && varias && nxE * nyE <= 16384;
        if (rejilla)
        {
            esqW.resize(static_cast<size_t>(nxE) * nyE * 3u);
            float *W0 = esqW.data(), *W1 = W0 + nxE * nyE, *W2 = W1 + nxE * nyE;
            for (int j = 0; j < nyE; ++j)
            {
                const float py = static_cast<float>((ty0 + j) * baldosa);
                for (int i = 0; i < nxE; ++i)
                {
                    const float px = static_cast<float>((tx0 + i) * baldosa);
                    const float w0 = ((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * wind * inv;
                    const float w1 = ((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * wind * inv;
                    const int k = j * nxE + i;
                    W0[k] = w0;
                    W1[k] = w1;
                    W2[k] = 1.0f - w0 - w1;
                }
            }
        }
        auto cortaRejilla = [&](int tx, int ty)
        {
            const float *W0 = esqW.data(), *W1 = W0 + nxE * nyE, *W2 = W1 + nxE * nyE;
            const int k0 = (ty - ty0) * nxE + (tx - tx0);
            const int ks[4] = {k0, k0 + 1, k0 + nxE, k0 + nxE + 1}; // mismo orden de esquinas que cortaBaldosa
            float m0 = -1e30f, m1 = -1e30f, m2 = -1e30f;
            for (const int k : ks)
            {
                m0 = std::max(m0, W0[k]);
                m1 = std::max(m1, W1[k]);
                m2 = std::max(m2, W2[k]);
            }
            constexpr float kMargen = -1.0e-3f;
            return m0 >= kMargen && m1 >= kMargen && m2 >= kMargen;
        };
        for (int ty = ty0; ty <= ty1; ++ty)
            for (int tx = tx0; tx <= tx1; ++tx)
            {
                if (varias && rejilla && ligeroCheck)
                {
                    ++chkBaldosas;
                    if (cortaRejilla(tx, ty) != cortaBaldosa(tx, ty))
                        ++chkBaldosasMal;
                }
                if (varias && !(rejilla ? cortaRejilla(tx, ty) : cortaBaldosa(tx, ty)))
                    continue;
                std::vector<uint32_t> &l = porBaldosa[static_cast<size_t>(ty) * kBaldosasLado + tx];
                if (l.empty())
                    baldosasUsadas.push_back(static_cast<uint32_t>(ty) * kBaldosasLado + static_cast<uint32_t>(tx));
                l.push_back(nPrims);
            }
        ++nPrims;
    }

    // ------------------------------------------------------------------------------- descarga a la CPU
    // Asincrona: lanza la copia de la VRAM nativa a la memoria del PC y vuelve; recogerDescarga la pasa a la copia de
    // la CPU cuando esta lista. Si la anterior aun no ha llegado, no lanza otra (ya se refrescara).
    void pedirDescarga()
    {
        SfnAtasco atasco("pedirDescarga");
        if (!asincrono)
        {
            descargar();
            return;
        }
        dibujarLote(8);
        if (vallaNativa && !recogerDescarga(false))
            return;
        lanzarDescarga();
    }

    void lanzarDescarga()
    {
        Cron cron(*this, tDesc);
        if (esc == 1u)
        {
            gl.BindBuffer(GL_COPY_READ_BUFFER, bufVram);
            gl.BindBuffer(GL_COPY_WRITE_BUFFER, stagNativa);
            gl.CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, kVramBytes);
        }
        else
        {
            gl.UseProgram(progReducir);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, stagNativa);
            gl.DispatchCompute(kVramBytes / 4u / 256u, 1, 1);
        }
        std::fill(subidaTrasPedir.begin(), subidaTrasPedir.end(), 0);
        gl.MemoryBarrier(GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT);
        vallaNativa = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.Flush();
        gpuSucia = false;
        ++nDescargas;
        ultimaDescarga = std::chrono::steady_clock::now();
    }

    // Pasa la descarga lanzada a la copia de la CPU si ya esta (o esperandola). Las paginas que otros hilos han escrito
    // en la CPU desde entonces (pendientes de subir) se conservan: son mas nuevas.
    bool recogerDescarga(bool esperar)
    {
        if (!vallaNativa)
            return true;
        const GLenum r = gl.ClientWaitSync(vallaNativa, GL_SYNC_FLUSH_COMMANDS_BIT, esperar ? 10000000000ull : 0ull);
        if (r == GL_TIMEOUT_EXPIRED)
            return false;
        gl.DeleteSync(vallaNativa);
        vallaNativa = nullptr;
        std::lock_guard<std::mutex> l(mtx);
        // Las paginas aun sin subir (cpuSucia) se conservan: la subida sale de aqui. Las ya subidas despues de pedir esta
        // descarga (p. ej. el borrado de pantalla del fotograma siguiente) se sobrescriben con lo descargado, que es
        // mas viejo pero ya dibujado, y se pide otra descarga. Si se conservaban, la ventana mostraba trozos en negro
        // (el borrado) en la pantalla de titulo.
        bool hayMasNuevo = false;
        for (uint32_t p = 0; p < kPaginas; ++p)
            if (!cpuSucia[p])
            {
                std::memcpy(vram + p * kPaginaBytes, mapNativa + p * kPaginaBytes, kPaginaBytes);
                hayMasNuevo = hayMasNuevo || subidaTrasPedir[p] != 0;
            }
        std::fill(subidaTrasPedir.begin(), subidaTrasPedir.end(), 0);
        if (hayMasNuevo)
            gpuSucia = true;
        return true;
    }

    // Sincrona: al volver, la copia de la CPU tiene todo lo dibujado.
    void descargar()
    {
        SfnAtasco atasco("descargar");
        dibujarLote(9);
        if (asincrono)
        {
            recogerDescarga(true);
            lanzarDescarga();
            recogerDescarga(true);
            return;
        }
        Cron cron(*this, tDesc);
        std::lock_guard<std::mutex> l(mtx);
        if (esc == 1u)
        {
            gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufVram);
            gl.GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, kVramBytes, vram);
        }
        else
        {
            // Resolucion interna: la CPU recibe la VRAM nativa (la submuestra central de cada pixel).
            gl.UseProgram(progReducir);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
            gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufNativa);
            gl.DispatchCompute(kVramBytes / 4u / 256u, 1, 1);
            barrera();
            gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufNativa);
            gl.GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, kVramBytes, vram);
        }
        gpuSucia = false;
        ++nDescargas;
        ultimaDescarga = std::chrono::steady_clock::now();
        if (sombra)
            comparar();
    }

    void comparar()
    {
        uint64_t distintos = 0;
        uint32_t primero = ~0u;
        uint32_t porPagina[kPaginas] = {};
        for (uint32_t i = 0; i < vramSize; ++i)
            if (vram[i] != sombraVram[i])
            {
                ++distintos;
                ++porPagina[i / kPaginaBytes];
                if (primero == ~0u)
                    primero = i;
            }
        static uint64_t s_n = 0, s_conDif = 0;
        ++s_n;
        if (distintos)
            ++s_conDif;
        if (distintos || (s_n % 200u) == 0u)
        {
            std::fprintf(stderr, "[sfn:gpu-check] descarga %llu: %llu bytes distintos (descargas con diferencias: %llu)",
                         static_cast<unsigned long long>(s_n), static_cast<unsigned long long>(distintos),
                         static_cast<unsigned long long>(s_conDif));
            if (distintos)
            {
                std::fprintf(stderr, " primero en 0x%x; paginas:", primero);
                int k = 0;
                for (uint32_t p = 0; p < kPaginas && k < 8; ++p)
                    if (porPagina[p])
                    {
                        std::fprintf(stderr, " %u(%u)", p, porPagina[p]);
                        ++k;
                    }
                // Palabras distintas (GPU / CPU) para ver de que se trata.
                std::fprintf(stderr, "\n[sfn:gpu-check]   palabras (dir gpu cpu):");
                int n = 0;
                for (uint32_t i = 0; i + 4u <= vramSize && n < 6; i += 4u)
                    if (std::memcmp(vram + i, sombraVram.data() + i, 4) != 0)
                    {
                        uint32_t a, b;
                        std::memcpy(&a, vram + i, 4);
                        std::memcpy(&b, sombraVram.data() + i, 4);
                        std::fprintf(stderr, " %06x %08x %08x", i, a, b);
                        ++n;
                    }
            }
            std::fprintf(stderr, "\n");
        }
        // Para que una diferencia no se arrastre a las siguientes comparaciones, la sombra parte de la GPU.
        std::memcpy(sombraVram.data(), vram, vramSize);
    }

    void informar()
    {
        const auto ahora = std::chrono::steady_clock::now();
        if (ahora - ultimoInforme < std::chrono::seconds(5))
            return;
        ultimoInforme = ahora;
        std::fprintf(stderr, "[sfn:gpu] lotes=%llu prims=%llu subidas=%llu paletas=%llu descargas=%llu\n",
                     static_cast<unsigned long long>(nLotes), static_cast<unsigned long long>(nPrimsTot),
                     static_cast<unsigned long long>(nSubidas), static_cast<unsigned long long>(nCluts),
                     static_cast<unsigned long long>(nDescargas));
        std::fprintf(stderr, "[sfn:gpu-lotes] otro=%llu lleno=%llu texLeeDibujado=%llu dibujaSobreTex=%llu bufers=%llu paleta=%llu copia=%llu subida=%llu descPedida=%llu descSinc=%llu extraer=%llu flush=%llu sync=%llu ranuras=%llu\n",
                     (unsigned long long)nMotivo[0], (unsigned long long)nMotivo[1], (unsigned long long)nMotivo[2], (unsigned long long)nMotivo[3],
                     (unsigned long long)nMotivo[4], (unsigned long long)nMotivo[5], (unsigned long long)nMotivo[6], (unsigned long long)nMotivo[7],
                     (unsigned long long)nMotivo[8], (unsigned long long)nMotivo[9], (unsigned long long)nMotivo[10], (unsigned long long)nMotivo[11],
                     (unsigned long long)nMotivo[12], (unsigned long long)nMotivo[13]);
        for (auto &x : nMotivo)
            x = 0;
        nLotes = nPrimsTot = nSubidas = nCluts = nDescargas = 0;
        if (relojFot[0] + relojFot[1] > 0u)
        {
            if (rapidoAlterna > 0)
                std::fprintf(stderr, "[sfn:gpu-reloj] dibujo GPU: rapido=%.2f ms/fotograma (%u) antiguo=%.2f ms/fotograma (%u)\n",
                             relojFot[1] ? relojMs[1] / relojFot[1] : 0.0, relojFot[1], relojFot[0] ? relojMs[0] / relojFot[0] : 0.0, relojFot[0]);
            else
                std::fprintf(stderr, "[sfn:gpu-reloj] dibujo GPU=%.2f ms/fotograma (%u fotogramas, x%u)\n", relojMs[1] / relojFot[1], relojFot[1], esc);
        }
        relojMs[0] = relojMs[1] = 0.0;
        relojFot[0] = relojFot[1] = 0u;
        if (ligeroCheck)
            std::fprintf(stderr, "[sfn:ligero-check] baldosas=%llu distintas=%llu | texturasHd=%llu distintas=%llu | minmax=%llu distintos=%llu\n",
                         (unsigned long long)chkBaldosas, (unsigned long long)chkBaldosasMal, (unsigned long long)chkHd, (unsigned long long)chkHdMal,
                         (unsigned long long)chkMinMax, (unsigned long long)chkMinMaxMal);
        if (tiempos)
            std::fprintf(stderr, "[sfn:gpu-ms] efectos=%.0f dibujo=%.0f copia=%.0f subida=%.0f paleta=%.0f descarga=%.0f expandir=%.0f extraer=%.0f brillo=%.0f sombreado=%.0f\n", tDibPant,
                         tDib, tCop, tSub, tClut, tDesc, tExp, tExt, tBrillo, tAo);
        tAo = 0;
        tDib = tCop = tSub = tClut = tDesc = tExp = tExt = tDibPant = tBrillo = 0;
    }

    // ------------------------------------------------------------------------------- operaciones en la GPU
    void cargarClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        const bool cuatro = tex0.psm == GS_PSM_T4 || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH;
        const bool ocho = tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T8H;
        if (!cuatro && !ocho)
            return;
        switch (tex0.cld) // LoadClut
        {
        case 1u: break;
        case 2u: clutCbp[0] = tex0.cbp; break;
        case 3u: clutCbp[1] = tex0.cbp; break;
        case 4u: if (clutCbp[0] == tex0.cbp) return; clutCbp[0] = tex0.cbp; break;
        case 5u: if (clutCbp[1] == tex0.cbp) return; clutCbp[1] = tex0.cbp; break;
        default: return;
        }
        const bool diecis = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const bool treintaYDos = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
        if (!diecis && !treintaYDos)
            return;
        // La paleta se lee de la VRAM: si el lote escribe ahi, primero el lote. Si se acaban las ranuras, tambien
        // (las primitivas del lote apuntan a ranuras que se van a reutilizar).
        const Rango c{tex0.cbp * 256u, tex0.cbp * 256u + 2048u + 8192u};
        if (loteCruza(c, false) || ranurasUsadas + 1u >= kRanurasClut)
        {
            dibujarLote(loteCruza(c, false) ? 5 : 13);
            ranurasUsadas = 0;
        }
        const uint32_t nueva = (ranuraClut + 1u) % kRanurasClut;
        // A la cola: se hace con las demas antes de lo siguiente que dependa de ellas o cambie la VRAM (vaciarCluts).
        const uint32_t v[10] = {ranuraClut, nueva, tex0.psm, tex0.cpsm, tex0.csm, tex0.csa, tex0.cbp, texclut.cbw, texclut.cou, texclut.cov};
        colaClut.insert(colaClut.end(), v, v + 10);
        if (colaClut.size() >= kMaxColaClut * 10u)
            vaciarCluts();
        ranuraClut = nueva;
        ++ranurasUsadas;
        ++nCluts;
    }

    Rango rangoTransfer(uint32_t bp, uint32_t psm, uint32_t bw, uint32_t y0, uint32_t alto) const
    {
        Rango r;
        rangoBuffer(bp * 256u, psm, bw, y0 + alto, r.lo, r.hi);
        r.hi += kPaginaBytes;
        return r;
    }

    void copiaLocal()
    {
        const GSTransferCommand &c = transfer;
        const uint32_t rrw = c.trxreg.rrw, rrh = c.trxreg.rrh;
        if (rrw == 0u || rrh == 0u)
            return;
        const uint32_t sbw = std::max<uint32_t>(c.bitbltbuf.sbw, 1u), dbw = std::max<uint32_t>(c.bitbltbuf.dbw, 1u);
        const Rango src = rangoTransfer(c.bitbltbuf.sbp, c.bitbltbuf.spsm, sbw, c.trxpos.ssay, rrh);
        const Rango dst = rangoTransfer(c.bitbltbuf.dbp, c.bitbltbuf.dpsm, dbw, c.trxpos.dsay, rrh);
        if (loteCruza(src, false) || loteCruza(dst, true))
            dibujarLote(6);
        vaciarCluts(); // leen la VRAM tal como estaba antes de esta copia
        subidasInvalidar(Rango{dst.lo, dst.hi, bitsDePsm(c.bitbltbuf.dpsm)}, nullptr, 2);
        const bool secuencial = solapa(src.lo, src.hi, dst.lo, dst.hi);
        Cron cron(*this, tCop);
        gl.UseProgram(progCopia);
        const uint32_t v[14] = {c.bitbltbuf.spsm, c.bitbltbuf.sbp, sbw, c.trxpos.ssax, c.trxpos.ssay,
                                c.bitbltbuf.dpsm, c.bitbltbuf.dbp, dbw, c.trxpos.dsax, c.trxpos.dsay,
                                rrw, rrh, c.trxpos.dir, secuencial ? 1u : 0u};
        for (int i = 0; i < 14; ++i)
            gl.Uniform1ui(uCop[i], v[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        const uint32_t total = rrw * rrh;
        gl.DispatchCompute(secuencial ? 1u : (total + 255u) / 256u, 1, 1);
        barrera();
        gpuSucia = true;
        if (esc > 1u)
        {
            // Los planos que lee el formato de origen y los que escribe el de destino (ver planosDe).
            Rango o = src;
            o.bits = bitsDePsm(c.bitbltbuf.spsm);
            marcarPaginas(Rango{dst.lo, dst.hi - kPaginaBytes, bitsDePsm(c.bitbltbuf.dpsm)}, algunaAlta(o)); // sin el margen de rangoTransfer
        }
    }

    // ------------------------------------------------------------------------------- subidas repetidas
    // SFN (16-11): el juego vuelve a subir en cada fotograma las mismas texturas (~23 subidas). Cada subida es un despacho
    // y corta el lote si el lote lee esa textura. Si la VRAM de destino ya tiene exactamente esos datos, la subida no
    // cambia nada y se puede saltar. Se guarda una copia de cada subida completa (destino, formato, rectangulo y bytes) y
    // vale mientras nadie escriba en esa memoria: dibujo (color y Z, con sus bits), copia local, otra subida que se solape
    // (salvo rectangulos separados del mismo buffer), brillo y sombreado, paginas escritas desde la CPU y cambio de
    // escala. Se compara byte a byte (la huella solo descarta rapido). sfn_subidas_siempre.txt vuelve a subir siempre.
    // Prueba de exactitud sin ventana (GS de CPU): sfn_subidas_diag.txt hace las mismas cuentas y, en cada subida que se
    // habria saltado, compara la VRAM antes y despues de hacerla ([sfn:subidas] ... iguales / DISTINTA).
    struct SubidaHecha
    {
        uint32_t dbp, dbw, psm, x, y, w, h;
        uint64_t hash;
        std::vector<uint8_t> datos;
        Rango r;
        bool valida;
        int motivo = 0; // por que dejo de valer: 1 dibujo, 2 copia local, 3 otra subida, 4 brillo/sombreado/borrado, 5 CPU
        uint64_t fnv = 0; // texturas mejoradas: FNV-1a de 64 bits de datos (como herramientas_texturas), si fnvHecho
        bool fnvHecho = false;
        uint64_t usada = 0; // 22-11: ultima vez que se guardo o que marcarTexturaHd la reconocio (reloj subidasReloj)
    };
    uint64_t subidasReloj = 0;
    uint64_t genSubidas = 1; // cambia cada vez que cambian las subidas guardadas (cache de marcarTexturaHd)
    std::vector<SubidaHecha> subidasHechas;
    uint64_t nSinGuardar = 0, nDatosDistintos = 0, nInval[6] = {};
    void contarMotivo(const SubidaHecha *e, const SubidaHecha &k)
    {
        if (!e)
            ++nSinGuardar;
        else if (!e->valida)
            ++nInval[std::clamp(e->motivo, 0, 5)];
        else if (!mismosDatos(e, k))
            ++nDatosDistintos;
    }
    size_t subidasBytes = 0;
    std::vector<uint8_t> pagSubida = std::vector<uint8_t>(kPaginas, 0); // paginas con alguna subida guardada
    const bool saltoSubidas = !existe("sfn_subidas_siempre.txt");
    const bool subidasDiag = existe("sfn_subidas_diag.txt");
    uint64_t nSubCompletas = 0, nSubPartidas = 0, nSaltadas = 0, nDiagPredichas = 0, nDiagIguales = 0, nDiagMal = 0;
    std::chrono::steady_clock::time_point subidasT = std::chrono::steady_clock::now();
    bool saltoActivo() const { return saltoSubidas && (rapidoAlterna <= 0 || rapidoOn || !varianteB().empty()); }

    static uint32_t bitsSubida(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT32: case GS_PSM_Z32: return 32u;
        case GS_PSM_CT24: case GS_PSM_Z24: return 24u;
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: return 16u;
        case GS_PSM_T8: case GS_PSM_T8H: return 8u;
        case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: return 4u;
        default: return 0u;
        }
    }
    static uint64_t huella(const uint8_t *d, size_t n)
    {
        uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
        size_t i = 0;
        for (; i + 8u <= n; i += 8u)
        {
            uint64_t v;
            std::memcpy(&v, d + i, 8u);
            h = (h ^ v) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; i < n; ++i)
            h = (h ^ d[i]) * 0x100000001B3ull;
        return h;
    }
    bool rangoTieneSubida(const Rango &r) const
    {
        for (uint32_t p = r.lo / kPaginaBytes; p < kPaginas && p * kPaginaBytes < r.hi; ++p)
            if (pagSubida[p])
                return true;
        return false;
    }
    // Alguien escribe en r (bits de r.bits): las subidas guardadas que toca dejan de valer. misma: una subida, para no
    // invalidar las de rectangulos separados del mismo buffer.
    void subidasInvalidar(const Rango &r, const SubidaHecha *misma = nullptr, int motivo = 1)
    {
        if (subidasHechas.empty() || r.bits == 0u || !rangoTieneSubida(r))
            return;
        for (SubidaHecha &e : subidasHechas)
        {
            if (!e.valida || (e.r.bits & r.bits) == 0u || !solapa(e.r.lo, e.r.hi, r.lo, r.hi))
                continue;
            if (misma && misma->dbp == e.dbp && misma->dbw == e.dbw && misma->psm == e.psm &&
                (misma->x + misma->w <= e.x || e.x + e.w <= misma->x || misma->y + misma->h <= e.y || e.y + e.h <= misma->y))
                continue;
            // SFN diagnostico (22-11, sfn_subidas_quien.txt): textura ya reconocida por las texturas mejoradas que deja de
            // valer, y lo que la pisa (motivo 1 dibujo, 2 copia, 3 subida, 4 brillo, 5 CPU).
            static const bool s_quien = existe("sfn_subidas_quien.txt");
            static int s_nQuien = 0;
            const bool mismoSitio = misma && misma->dbp == e.dbp && misma->psm == e.psm && misma->x == e.x && misma->y == e.y &&
                                    misma->w == e.w && misma->h == e.h; // el juego vuelve a llenar el mismo hueco: normal
            if (s_quien && e.fnvHecho && !mismoSitio && s_nQuien < 400)
            {
                ++s_nQuien;
                std::fprintf(stderr, "[sfn:subidas-quien] motivo=%d dbp=%x psm=%x %ux%u bytes %x-%x | pisa %x-%x bits=%x", motivo, e.dbp, e.psm, e.w, e.h,
                             e.r.lo, e.r.hi, r.lo, r.hi, r.bits);
                if (misma)
                    std::fprintf(stderr, " (subida dbp=%x psm=%x %u,%u %ux%u)", misma->dbp, misma->psm, misma->x, misma->y, misma->w, misma->h);
                std::fprintf(stderr, "\n");
            }
            e.valida = false;
            e.motivo = motivo;
            // SFN (22-11): sus bytes ya no sirven (solo se comparan los de las validas). Antes se quedaban hasta el recorte de
            // subidaGuardar: en una partida larga se juntaban 64 MB de subidas pisadas y el recorte quitaba tambien las
            // validas mas antiguas, como las del HUD, que se suben una vez por zona (retrato del compañero sin mejorar).
            subidasBytes -= std::min(subidasBytes, e.datos.size());
            std::vector<uint8_t>().swap(e.datos);
            ++genSubidas;
        }
    }
    void subidasEscrito(uint32_t baseBytes, uint32_t psm, uint32_t bw, uint32_t alto, uint32_t bits)
    {
        Rango r;
        rangoBuffer(baseBytes, psm, bw, alto, r.lo, r.hi);
        r.bits = bits;
        subidasInvalidar(r, nullptr, 4);
    }
    void subidasTodo()
    {
        subidasHechas.clear();
        subidasBytes = 0;
        ++genSubidas;
        std::fill(pagSubida.begin(), pagSubida.end(), 0);
    }
    SubidaHecha *subidaBuscar(const SubidaHecha &k)
    {
        for (SubidaHecha &e : subidasHechas)
            if (e.dbp == k.dbp && e.dbw == k.dbw && e.psm == k.psm && e.x == k.x && e.y == k.y && e.w == k.w && e.h == k.h)
                return &e;
        return nullptr;
    }
    // Despues de hacer la subida k (completa): deja de valer lo que pisa y queda guardada como valida.
    void subidaGuardar(SubidaHecha &&k)
    {
        subidasInvalidar(k.r, &k, 3);
        k.valida = true;
        k.usada = ++subidasReloj;
        ++genSubidas;
        for (uint32_t p = k.r.lo / kPaginaBytes; p < kPaginas && p * kPaginaBytes < k.r.hi; ++p)
            pagSubida[p] = 1;
        if (SubidaHecha *e = subidaBuscar(k))
        {
            subidasBytes = subidasBytes - e->datos.size() + k.datos.size();
            *e = std::move(k);
        }
        else
        {
            subidasBytes += k.datos.size();
            subidasHechas.push_back(std::move(k));
        }
        // Con texturas mejoradas, mas memoria: una textura que sigue en la VRAM pero ya no esta aqui sale con la original.
        const size_t kMaxBytes = hdPaquete.empty() ? (24u << 20) : (64u << 20), kMax = hdPaquete.empty() ? 1024u : 2048u;
        if (subidasBytes > kMaxBytes || subidasHechas.size() > kMax)
        {
            // primero las que ya no valen; si no basta, las que hace mas tiempo que no se usan.
            // SFN (22-11): antes, las mas antiguas por orden de subida. Las texturas del HUD (caras del compañero en
            // face_image01, brillos) se suben una vez al entrar en la zona y se dibujan en cada fotograma: en una partida
            // larga (lectura 77 000 del registro del usuario) acababan siendo las mas antiguas, se quitaban y, desde ese
            // momento, salian con la textura original (retrato de GAIA). marcarTexturaHd las marca como usadas.
            subidasHechas.erase(std::remove_if(subidasHechas.begin(), subidasHechas.end(), [](const SubidaHecha &e) { return !e.valida; }), subidasHechas.end());
            subidasBytes = 0;
            for (const SubidaHecha &e : subidasHechas)
                subidasBytes += e.datos.size();
            if (subidasHechas.size() > kMax / 2u || subidasBytes > kMaxBytes / 2u)
            {
                std::vector<size_t> orden(subidasHechas.size());
                for (size_t i = 0; i < orden.size(); ++i)
                    orden[i] = i;
                std::sort(orden.begin(), orden.end(), [&](size_t a, size_t b) { return subidasHechas[a].usada < subidasHechas[b].usada; });
                std::vector<uint8_t> fuera(subidasHechas.size(), 0u);
                size_t quedan = subidasHechas.size();
                for (size_t i = 0; i + 1u < orden.size() && (quedan > kMax / 2u || subidasBytes > kMaxBytes / 2u); ++i)
                {
                    fuera[orden[i]] = 1u;
                    subidasBytes -= subidasHechas[orden[i]].datos.size();
                    --quedan;
                }
                size_t j = 0;
                for (size_t i = 0; i < subidasHechas.size(); ++i)
                    if (!fuera[i])
                    {
                        if (j != i)
                            subidasHechas[j] = std::move(subidasHechas[i]);
                        ++j;
                    }
                subidasHechas.resize(j);
            }
        }
        ultValido = false; // la siguiente primitiva repasa sus rangos (y con ellos las subidas que pisa)
    }
    // SFN (16-11): rango exacto en bytes (minimo y maximo) de un rectangulo de la VRAM, con las tablas de direcciones de
    // la CPU. Las paletas y texturas pequenas comparten paginas de 8 KB: con el rango por paginas, cada subida invalidaba
    // las de al lado (el 87 % de las que no se repetian en la zona exigente). Rectangulos grandes: por paginas.
    Rango rangoExacto(uint32_t dbp, uint32_t psm, uint32_t dbw, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) const
    {
        Rango porPaginas = rangoTransfer(dbp, psm, dbw, y0, h);
        if (static_cast<uint64_t>(w) * h > 65536u || x0 + w > 2048u || y0 + h > 2048u)
            return porPaginas;
        uint64_t lo = ~0ull, hi = 0;
        auto recorrer = [&](auto direccion, uint32_t bitsPixel)
        {
            for (uint32_t y = y0; y < y0 + h; ++y)
                for (uint32_t x = x0; x < x0 + w; ++x)
                {
                    const uint64_t bit = static_cast<uint64_t>(direccion(x, y)) * bitsPixel;
                    lo = std::min(lo, bit / 8u);
                    hi = std::max(hi, (bit + bitsPixel + 7u) / 8u);
                }
        };
        using namespace GSMem;
        switch (psm)
        {
        case 0x00u: case 0x01u: case 0x1Bu: case 0x24u: case 0x2Cu:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<C32>::Address(PageTableC32, dbp, dbw, x, y); }, 32u); break;
        case 0x30u: case 0x31u:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<Z32>::Address(PageTableZ32, dbp, dbw, x, y); }, 32u); break;
        case 0x02u:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<C16>::Address(PageTableC16, dbp, dbw, x, y); }, 16u); break;
        case 0x0Au:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<C16S>::Address(PageTableC16S, dbp, dbw, x, y); }, 16u); break;
        case 0x32u:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<Z16>::Address(PageTableZ16, dbp, dbw, x, y); }, 16u); break;
        case 0x3Au:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<Z16S>::Address(PageTableZ16S, dbp, dbw, x, y); }, 16u); break;
        case 0x13u:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<P8>::Address(PageTableP8, dbp, dbw, x, y); }, 8u); break;
        case 0x14u:
            recorrer([&](uint32_t x, uint32_t y) { return PixelStorageTraits<P4>::Address(PageTableP4, dbp, dbw, x, y); }, 4u); break;
        default:
            return porPaginas;
        }
        if (lo >= hi || hi > kVramBytes)
            return porPaginas; // se sale de la VRAM (daria la vuelta): por paginas
        Rango r;
        r.lo = static_cast<uint32_t>(lo);
        r.hi = static_cast<uint32_t>(hi);
        return r;
    }

    // Datos de la subida que empieza (null si no es una subida completa de un formato conocido): rellena k.
    bool subidaClave(const GSTransferCommand &t, const GSTransferSnapshot &s, const uint8_t *data, uint32_t sizeBytes, SubidaHecha &k, bool &entera) const
    {
        entera = false;
        const uint32_t psm = t.bitbltbuf.dpsm, bits = bitsSubida(psm);
        if (bits == 0u || s.direction != 0u || s.totalPixels == 0u || t.trxreg.rrw == 0u || s.copiedPixels != 0u)
            return false;
        k.dbp = t.bitbltbuf.dbp;
        k.dbw = std::max<uint32_t>(t.bitbltbuf.dbw, 1u);
        k.psm = psm;
        k.x = t.trxpos.dsax;
        k.y = t.trxpos.dsay;
        k.w = t.trxreg.rrw;
        k.h = t.trxreg.rrh;
        static const bool s_porPaginas = existe("sfn_subidas_paginas.txt"); // prueba: rango por paginas (lo de antes)
        k.r = s_porPaginas ? rangoTransfer(k.dbp, psm, k.dbw, k.y, k.h) : rangoExacto(k.dbp, psm, k.dbw, k.x, k.y, k.w, k.h);
        k.r.bits = bitsDePsm(psm);
        k.valida = false;
        const uint64_t necesarios = (static_cast<uint64_t>(s.totalPixels) * bits + 7u) / 8u;
        entera = static_cast<uint64_t>(sizeBytes) >= necesarios;
        if (entera)
        {
            k.datos.assign(data, data + necesarios);
            k.hash = huella(k.datos.data(), k.datos.size());
        }
        return true;
    }
    static bool mismosDatos(const SubidaHecha *e, const SubidaHecha &k)
    {
        return e && e->valida && e->hash == k.hash && e->datos.size() == k.datos.size() &&
               std::memcmp(e->datos.data(), k.datos.data(), k.datos.size()) == 0;
    }
    void informarSubidas()
    {
        const auto ahora = std::chrono::steady_clock::now();
        if (ahora - subidasT < std::chrono::seconds(5))
            return;
        subidasT = ahora;
        std::fprintf(stderr, "[sfn:subidas-no] sin_guardar=%llu datos_distintos=%llu invalidada: dibujo=%llu copia=%llu subida=%llu brillo=%llu cpu=%llu\n",
                     (unsigned long long)nSinGuardar, (unsigned long long)nDatosDistintos, (unsigned long long)nInval[1], (unsigned long long)nInval[2],
                     (unsigned long long)nInval[3], (unsigned long long)nInval[4], (unsigned long long)nInval[5]);
        nSinGuardar = nDatosDistintos = 0;
        for (auto &x : nInval)
            x = 0;
        if (subidasDiag)
            std::fprintf(stderr, "[sfn:subidas] completas=%llu partidas=%llu repetidas=%llu (comprobadas: iguales=%llu DISTINTAS=%llu) guardadas=%zu\n",
                         (unsigned long long)nSubCompletas, (unsigned long long)nSubPartidas, (unsigned long long)nDiagPredichas,
                         (unsigned long long)nDiagIguales, (unsigned long long)nDiagMal, subidasHechas.size());
        else
            std::fprintf(stderr, "[sfn:subidas] completas=%llu partidas=%llu saltadas=%llu guardadas=%zu\n", (unsigned long long)nSubCompletas,
                         (unsigned long long)nSubPartidas, (unsigned long long)nSaltadas, subidasHechas.size());
        nSubCompletas = nSubPartidas = nSaltadas = 0;
    }
    // GS en GPU: subida con la cache de arriba.
    void subirConCache(const uint8_t *data, uint32_t sizeBytes)
    {
        SubidaHecha k;
        bool entera = false;
        if (!subidaClave(transfer, estado, data, sizeBytes, k, entera))
        {
            subir(data, sizeBytes);
            return;
        }
        if (!entera)
        {
            // En varios trozos: se sube como siempre y deja de valer lo que pisa (tambien la suya).
            ++nSubPartidas;
            subidasInvalidar(k.r, nullptr, 3);
            subir(data, sizeBytes);
            return;
        }
        ++nSubCompletas;
        const uint32_t total = estado.totalPixels;
        const bool repetida = mismosDatos(subidaBuscar(k), k);
        if (!repetida)
            contarMotivo(subidaBuscar(k), k);
        if (saltoActivo() && repetida)
        {
            // La VRAM ya tiene estos datos: nada que hacer (ni cortar el lote). Mismo estado final que subir().
            ++nSaltadas;
            if (k.psm == GS_PSM_T4)
                sombraSubidaT4(data, 0u, total);
            estado.copiedPixels = total;
            estado.direction = 3u;
            estado.totalPixels = 0u;
            return;
        }
        subir(data, sizeBytes);
        if (estado.direction == 3u) // hecha entera
            subidaGuardar(std::move(k));
        else
            subidasInvalidar(k.r, nullptr, 3);
    }

    void subir(const uint8_t *data, uint32_t sizeBytes)
    {
        SfnAtasco atasco("subir");
        if (estado.direction != 0u || estado.totalPixels == 0u || transfer.trxreg.rrw == 0u)
            return;
        const uint32_t psm = transfer.bitbltbuf.dpsm;
        uint32_t bits;
        switch (psm)
        {
        case GS_PSM_CT32: case GS_PSM_Z32: bits = 32u; break;
        case GS_PSM_CT24: case GS_PSM_Z24: bits = 24u; break;
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: bits = 16u; break;
        case GS_PSM_T8: case GS_PSM_T8H: bits = 8u; break;
        case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: bits = 4u; break;
        default: return;
        }
        {
            // SFN diagnostico temporal (sfn_hd_diag.txt): subidas de imagen a la VRAM.
            static const bool s_d = existe("sfn_hd_diag.txt");
            static int s_n = 0;
            static const auto s_t0 = std::chrono::steady_clock::now();
            if (s_d && std::chrono::steady_clock::now() - s_t0 > std::chrono::seconds(70) && s_n < 400 && estado.copiedPixels == 0u && ++s_n)
                std::fprintf(stderr, "[sfn:hd-sube] dbp=%x dbw=%u psm=%x pos=%u,%u tam=%ux%u bytes=%u\n", transfer.bitbltbuf.dbp, transfer.bitbltbuf.dbw,
                             transfer.bitbltbuf.dpsm, transfer.trxpos.dsax, transfer.trxpos.dsay, transfer.trxreg.rrw, transfer.trxreg.rrh, sizeBytes);
        }
        const uint32_t restantes = estado.totalPixels - estado.copiedPixels;
        uint32_t cuenta = static_cast<uint32_t>((static_cast<uint64_t>(sizeBytes) * 8u) / bits);
        cuenta = std::min(cuenta, restantes);
        if (cuenta == 0u)
            return;
        const uint32_t rrw = transfer.trxreg.rrw;
        const uint32_t dbw = std::max<uint32_t>(transfer.bitbltbuf.dbw, 1u);
        const uint32_t yIni = transfer.trxpos.dsay + estado.copiedPixels / rrw;
        const Rango dst = rangoTransfer(transfer.bitbltbuf.dbp, psm, dbw, yIni, (cuenta + rrw - 1u) / rrw + 1u);
        if (loteCruza(dst, true))
            dibujarLote(7);
        vaciarCluts(); // leen la VRAM tal como estaba antes de esta subida
        const uint32_t bytes = (cuenta * bits + 7u) / 8u;
        Cron cron(*this, tSub);
        gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufDatos);
        gl.BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>((bytes + 3u) & ~3u), nullptr, GL_STREAM_DRAW);
        gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, data);
        gl.UseProgram(progSubida);
        const uint32_t v[9] = {psm, transfer.bitbltbuf.dbp, dbw, transfer.trxpos.dsax, transfer.trxpos.dsay, rrw,
                               estado.copiedPixels, cuenta, bits};
        for (int i = 0; i < 9; ++i)
            gl.Uniform1ui(uSub[i], v[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufDatos);
        gl.DispatchCompute((cuenta + 255u) / 256u, 1, 1);
        barrera();
        gpuSucia = true;
        ++nSubidas;
        if (esc > 1u)
            marcarPaginas(Rango{dst.lo, dst.hi - kPaginaBytes, bitsDePsm(psm)}, false); // sin el margen de rangoTransfer
        if (psm == GS_PSM_T4)
            sombraSubidaT4(data, estado.copiedPixels, cuenta);
        estado.copiedPixels += cuenta;
        if (estado.copiedPixels >= estado.totalPixels)
        {
            estado.direction = 3u;
            estado.totalPixels = 0u;
        }
        else
        {
            estado.x = transfer.trxpos.dsax + estado.copiedPixels % rrw;
            estado.y = transfer.trxpos.dsay + estado.copiedPixels / rrw;
        }
    }
};

void GSGpuBackend::Impl::extraer(const GSContext &ctx)
{
    SfnAtasco atasco("extraer");
    const uint32_t ancho = std::min<uint32_t>(ctx.scissor.x1 + 1u, 1024u), alto = std::min<uint32_t>(ctx.scissor.y1 + 1u, 1024u);
    if (esc <= 1u || ancho < 16u || alto < 16u)
        return;
    dibujarLote(10);
    const uint32_t total = ancho * alto * esc * esc;
    const uint32_t v[5] = {GSInternal::framePageBaseToBlock(ctx.frame.fbp), std::max<uint32_t>(ctx.frame.fbw, 1u), ctx.frame.psm, ancho, alto};
    if (g_altaDirecta.load(std::memory_order_relaxed))
    {
        // SFN 23-11: al bufer k de la GPU; la ventana lo copia a su textura (sfnGsAltaGpuCopiar).
        if (static_cast<size_t>(total) * 4u > kBytesSalidaMax)
            return;
        const int k = sigSalida;
        {
            std::lock_guard<std::mutex> l(g_altaMtx);
            if (g_altaGpu[k].leida) // la copia de la ventana de lo anterior en k va antes de reescribirlo
            {
                gl.WaitSync(g_altaGpu[k].leida, 0, GL_TIMEOUT_IGNORED_);
                gl.DeleteSync(g_altaGpu[k].leida);
                g_altaGpu[k].leida = nullptr;
            }
        }
        Cron cron(*this, tExt);
        gl.UseProgram(progExtraer);
        for (int i = 0; i < 5; ++i)
            gl.Uniform1ui(uExt[i], v[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, g_altaGpu[k].buf);
        gl.DispatchCompute((total + 255u) / 256u, 1, 1);
        gl.MemoryBarrier(GL_PIXEL_BUFFER_BARRIER_BIT_ | GL_BUFFER_UPDATE_BARRIER_BIT);
        GLsync f = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.Flush();
        {
            std::lock_guard<std::mutex> l(g_altaMtx);
            AltaGpu &a = g_altaGpu[k];
            if (a.lista)
                gl.DeleteSync(a.lista);
            a.lista = f;
            a.ancho = ancho * esc;
            a.alto = alto * esc;
            a.esc = esc;
            a.fbp = ctx.frame.fbp;
            a.serie = ++g_altaSerie;
            g_altaGpuUlt = k;
        }
        sigSalida ^= 1;
        return;
    }
    if (asincrono)
    {
        // Sin esperar a la GPU: el shader escribe en un buffer de la memoria del PC; recogerSalidas lo publica cuando
        // su valla indica que esta listo. Dos buffers, para que uno se rellene mientras el otro se lee.
        if (static_cast<size_t>(total) * 4u > kBytesSalidaMax)
            return;
        const int k = sigSalida;
        if (vallaSalida[k])
            recogerSalidas(true);
        if (ligero) // SFN 22-11: no pisar el bufer k mientras la ventana lo copia, ni la imagen publicada sin recoger
        {
            std::unique_lock<std::mutex> l(g_altaMtx);
            g_altaCv.wait(l, [&] { return g_altaLeyendo != k; });
            if (g_altaPub == k)
            {
                g_altaPx.assign(mapSalida[k], mapSalida[k] + g_altaBytes);
                g_altaPub = -1;
            }
        }
        Cron cron(*this, tExt);
        gl.UseProgram(progExtraer);
        for (int i = 0; i < 5; ++i)
            gl.Uniform1ui(uExt[i], v[i]);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, stagSalida[k]);
        gl.DispatchCompute((total + 255u) / 256u, 1, 1);
        gl.MemoryBarrier(GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT);
        vallaSalida[k] = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.Flush();
        metaSalida[k][0] = ancho * esc;
        metaSalida[k][1] = alto * esc;
        metaSalida[k][2] = esc;
        metaSalida[k][3] = ctx.frame.fbp;
        ordenSalida[k] = ++contSalida;
        sigSalida ^= 1;
        return;
    }
    Cron cron(*this, tExt);
    gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufSalida ? bufSalida : (bufSalida = crearBuffer(4, nullptr)));
    if (bytesSalida < static_cast<size_t>(total) * 4u)
    {
        bytesSalida = static_cast<size_t>(total) * 4u;
        gl.BufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(bytesSalida), nullptr, GL_STREAM_DRAW);
    }
    gl.UseProgram(progExtraer);
    for (int i = 0; i < 5; ++i)
        gl.Uniform1ui(uExt[i], v[i]);
    gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufVram);
    gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufTablas);
    gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufSalida);
    gl.DispatchCompute((total + 255u) / 256u, 1, 1);
    barrera();
    std::lock_guard<std::mutex> l(g_altaMtx);
    g_altaPub = -1; // (copias sincronas: la imagen va en g_altaPx)
    g_altaPx.resize(static_cast<size_t>(total) * 4u);
    gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, bufSalida);
    gl.GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(total) * 4, g_altaPx.data());
    g_altaAncho = ancho * esc;
    g_altaAlto = alto * esc;
    g_altaEsc = esc;
    g_altaFbp = ctx.frame.fbp;
    ++g_altaSerie;
}

void GSGpuBackend::Impl::recogerSalidas(bool esperar)
{
    SfnAtasco atasco("recogerSalidas");
    const int orden[2] = {ordenSalida[0] <= ordenSalida[1] ? 0 : 1, ordenSalida[0] <= ordenSalida[1] ? 1 : 0};
    for (const int k : orden)
    {
        if (!vallaSalida[k])
            continue;
        const GLenum r = gl.ClientWaitSync(vallaSalida[k], GL_SYNC_FLUSH_COMMANDS_BIT, esperar ? 10000000000ull : 0ull);
        if (r == GL_TIMEOUT_EXPIRED)
            return; // aun no (y la siguiente es mas nueva: se mantiene el orden)
        gl.DeleteSync(vallaSalida[k]);
        vallaSalida[k] = nullptr;
        const size_t bytes = static_cast<size_t>(metaSalida[k][0]) * metaSalida[k][1] * 4u;
        {
            // SFN diagnostico 22-11 (sfn_alta_volcado.txt "lectura cuantas"): cada imagen ampliada que sale de la GPU
            // (tambien las intermedias de 60r), reducida a la resolucion nativa, en alta_LLLLL_NNN.bmp.
            static int s_ini = -1, s_cuantas = 0, s_n = 0;
            static const bool s_on = [] { FILE *f = std::fopen("sfn_alta_volcado.txt", "r"); if (!f) return false; if (std::fscanf(f, "%d %d", &s_ini, &s_cuantas) != 2) s_cuantas = 0; std::fclose(f); return s_cuantas > 0; }();
            extern std::atomic<uint32_t> g_sfnLecturaMando;
            const uint32_t lect = g_sfnLecturaMando.load(std::memory_order_relaxed);
            if (s_on && s_n < s_cuantas && static_cast<int>(lect) >= s_ini)
            {
                const uint32_t E = std::max<uint32_t>(metaSalida[k][2], 1u), W = metaSalida[k][0] / E, H = metaSalida[k][1] / E;
                char nombre[48];
                std::snprintf(nombre, sizeof nombre, "alta_%05u_%03d.bmp", lect, s_n++);
                if (FILE *f = std::fopen(nombre, "wb"))
                {
                    const uint32_t fila = W * 3u, pad = (4u - fila % 4u) % 4u, tam = 54u + (fila + pad) * H;
                    uint8_t cab[54] = {'B', 'M'};
                    auto p32 = [&](int o, uint32_t v) { std::memcpy(cab + o, &v, 4); };
                    p32(2, tam); p32(10, 54); p32(14, 40); p32(18, W); p32(22, H); cab[26] = 1; cab[28] = 24;
                    std::fwrite(cab, 1, 54, f);
                    std::vector<uint8_t> lin(fila + pad, 0);
                    for (uint32_t y = 0; y < H; ++y)
                    {
                        const uint8_t *src = mapSalida[k] + (static_cast<size_t>(H - 1u - y) * E * metaSalida[k][0]) * 4u;
                        for (uint32_t x = 0; x < W; ++x)
                        {
                            const uint8_t *p = src + static_cast<size_t>(x) * E * 4u;
                            lin[x * 3u] = p[2]; lin[x * 3u + 1u] = p[1]; lin[x * 3u + 2u] = p[0];
                        }
                        std::fwrite(lin.data(), 1, lin.size(), f);
                    }
                    std::fclose(f);
                }
            }
        }
        std::lock_guard<std::mutex> l(g_altaMtx);
        if (ligero) // SFN 22-11: se publica el bufer; la copia la hace la ventana (sfnGsImagenAlta)
        {
            g_altaMap[k] = mapSalida[k];
            g_altaPub = k;
            g_altaBytes = bytes;
        }
        else
            g_altaPx.assign(mapSalida[k], mapSalida[k] + bytes);
        g_altaAncho = metaSalida[k][0];
        g_altaAlto = metaSalida[k][1];
        g_altaEsc = metaSalida[k][2];
        g_altaFbp = metaSalida[k][3];
        ++g_altaSerie;
    }
}


// SFN 23-11: imagen ampliada directa (ver AltaGpu). Las llama la ventana, con su contexto de OpenGL activo.
bool sfnGsAltaDirecta() { return g_altaDirecta.load(std::memory_order_relaxed); }

bool sfnGsAltaGpuInfo(uint64_t serieConocida, uint32_t &ancho, uint32_t &alto, uint32_t &escala, uint32_t &fbp, uint64_t &serie)
{
    std::lock_guard<std::mutex> l(g_altaMtx);
    if (g_altaGpuUlt < 0 || g_altaGpu[g_altaGpuUlt].serie == serieConocida)
        return false;
    const AltaGpu &a = g_altaGpu[g_altaGpuUlt];
    ancho = a.ancho;
    alto = a.alto;
    escala = a.esc;
    fbp = a.fbp;
    serie = a.serie;
    return true;
}

// Copia la ultima imagen a la textura texId (RGBA8 de texW x texH) en la GPU. Devuelve su serie (0 si no pudo).
uint64_t sfnGsAltaGpuCopiar(unsigned int texId, uint32_t texW, uint32_t texH)
{
    struct GlVentana
    {
        bool cargada = false, ok = false;
        void(SFN_GLAPI *WaitSync)(GLsync, GLbitfield, GLuint64);
        GLsync(SFN_GLAPI *FenceSync)(GLenum, GLbitfield);
        void(SFN_GLAPI *DeleteSync)(GLsync);
        void(SFN_GLAPI *BindBuffer)(GLenum, GLuint);
        void(SFN_GLAPI *BindTexture)(GLenum, GLuint);
        void(SFN_GLAPI *TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
        void(SFN_GLAPI *Flush)();
    };
    static GlVentana g; // solo el hilo de la ventana
    if (!g.cargada)
    {
        g.cargada = true;
        g.ok = cargar(g.WaitSync, "glWaitSync") & cargar(g.FenceSync, "glFenceSync") & cargar(g.DeleteSync, "glDeleteSync") &
               cargar(g.BindBuffer, "glBindBuffer") & cargar(g.BindTexture, "glBindTexture") & cargar(g.TexSubImage2D, "glTexSubImage2D") &
               cargar(g.Flush, "glFlush");
        if (!g.ok)
            g_altaDirecta.store(false); // (el GS vuelve a la copia por la CPU en la siguiente imagen)
    }
    if (!g.ok || !texId)
        return 0;
    std::lock_guard<std::mutex> l(g_altaMtx);
    if (g_altaGpuUlt < 0)
        return 0;
    AltaGpu &a = g_altaGpu[g_altaGpuUlt];
    if (!a.buf || !a.lista || a.ancho == 0u || a.alto == 0u || a.ancho > texW || a.alto > texH)
        return 0;
    g.WaitSync(a.lista, 0, GL_TIMEOUT_IGNORED_); // en la GPU: la copia espera a que el GS haya terminado la imagen
    g.BindBuffer(GL_PIXEL_UNPACK_BUFFER_, a.buf);
    g.BindTexture(GL_TEXTURE_2D_, texId);
    g.TexSubImage2D(GL_TEXTURE_2D_, 0, 0, 0, static_cast<GLsizei>(a.ancho), static_cast<GLsizei>(a.alto), GL_RGBA_, GL_UNSIGNED_BYTE_, nullptr);
    g.BindTexture(GL_TEXTURE_2D_, 0);
    g.BindBuffer(GL_PIXEL_UNPACK_BUFFER_, 0);
    if (a.leida)
        g.DeleteSync(a.leida);
    a.leida = g.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    g.Flush();
    return a.serie;
}

bool sfnGsImagenAlta(uint64_t serieConocida, std::vector<uint8_t> &px, uint32_t &ancho, uint32_t &alto, uint32_t &escala,
                     uint32_t &fbp, uint64_t &serie)
{
    std::unique_lock<std::mutex> l(g_altaMtx);
    if (g_altaSerie == serieConocida)
        return false;
    if (g_altaPub >= 0) // SFN 22-11 (ligero): copia desde el bufer mapeado, sin el cerrojo cogido
    {
        const int k = g_altaPub;
        const uint8_t *src = g_altaMap[k];
        const size_t n = g_altaBytes;
        ancho = g_altaAncho;
        alto = g_altaAlto;
        escala = g_altaEsc;
        fbp = g_altaFbp;
        serie = g_altaSerie;
        g_altaLeyendo = k;
        l.unlock();
        px.assign(src, src + n);
        l.lock();
        g_altaLeyendo = -1;
        l.unlock();
        g_altaCv.notify_all();
        return true;
    }
    if (g_altaPx.empty())
        return false;
    // SFN (16-11): intercambio en vez de copia (a x3 son ~8 MB por fotograma, copiados con el cerrojo cogido mientras el
    // hilo del GS esperaba para publicar la siguiente). La siguiente imagen se escribe en el vector que deja la ventana
    // (assign reutiliza su memoria) y g_altaSerie impide devolver dos veces la misma. sfn_alta_copia.txt: copia (antes).
    static const bool s_copia = existe("sfn_alta_copia.txt");
    if (s_copia)
        px = g_altaPx;
    else
        px.swap(g_altaPx);
    ancho = g_altaAncho;
    alto = g_altaAlto;
    escala = g_altaEsc;
    fbp = g_altaFbp;
    serie = g_altaSerie;
    return true;
}

// ===================================================================================================== interfaz
namespace
{
    std::atomic<GSGpuBackend *> g_backendGpu{nullptr};
}

void sfnGsAvisarLibre(bool forzar)
{
    if (GSGpuBackend *b = g_backendGpu.load(std::memory_order_acquire))
        b->OnIdle(forzar);
}

void sfnGsGpuPreparar()
{
    GSGpuBackend *b = g_backendGpu.load(std::memory_order_acquire);
    GLFWwindow *w = g_ventanaGs.load(std::memory_order_acquire);
    if (b && w)
        b->m->preparar(w);
}

GSGpuBackend::GSGpuBackend() : m(std::make_unique<Impl>()) { g_backendGpu.store(this, std::memory_order_release); }
GSGpuBackend::~GSGpuBackend()
{
    GSGpuBackend *yo = this;
    g_backendGpu.compare_exchange_strong(yo, nullptr);
}

void GSGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    m->vram = vram;
    m->vramSize = vramSize;
    m->cpu.Initialize(vram, vramSize);
}

void GSGpuBackend::Reset()
{
    if (m->asegurar())
    {
        m->dibujarLote();
        m->descargar();
    }
    std::lock_guard<std::mutex> l(m->mtx);
    if (!m->activo)
        m->subidasTodo(); // (con la GPU activa lo hace subirSuciasCpu)
    m->cpu.Reset();
    if (m->sombra)
        m->sombra->Reset();
    m->marcarCpuSucia(0u, kVramBytes);
}

void GSGpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (!m->asegurar())
    {
        std::lock_guard<std::mutex> l(m->mtx);
        if (m->subidasDiag && !m->activo)
        {
            // SFN (16-11, prueba sin ventana): lo que dibuja deja de valer como subida guardada (como en anadirPrim).
            const auto &ctx = batch.state.context;
            const uint32_t alto = static_cast<uint32_t>(ctx.scissor.y1) + 1u;
            Rango f, z;
            rangoBuffer(GSInternal::framePageBaseToBlock(ctx.frame.fbp) * 256u, ctx.frame.psm, ctx.frame.fbw, alto, f.lo, f.hi);
            rangoBuffer(GSInternal::framePageBaseToBlock(ctx.zbuf.zbp) * 256u, ctx.zbuf.psm, ctx.frame.fbw, alto, z.lo, z.hi);
            if (ctx.frame.psm == GS_PSM_CT32)
                f.bits = ~ctx.frame.fbmsk;
            else if (ctx.frame.psm == GS_PSM_CT24)
                f.bits = 0x00FFFFFFu & ~ctx.frame.fbmsk;
            if (ctx.zbuf.zmask)
                z.bits = 0u;
            else if (ctx.zbuf.psm == 0x31u)
                z.bits = 0x00FFFFFFu;
            m->subidasInvalidar(f);
            m->subidasInvalidar(z);
        }
        m->cpu.Submit(batch);
        return;
    }
    if (m->sombra)
        m->sombra->Submit(batch);
    const bool copiaFinal = batch.state.context.frame.fbp == 0x68u && batch.state.prim.type == GS_PRIM_SPRITE;
    {
        // [sfn:fps] como en el backend de CPU: la copia final a 0x68 se hace una vez por fotograma.
        if (copiaFinal)
        {
            g_sfnFotogramasJuego.fetch_add(1u, std::memory_order_relaxed); // contador de fps de las opciones
            static uint32_t s_frames = 0;
            static auto s_t0 = std::chrono::steady_clock::now();
            ++s_frames;
            const auto ahora = std::chrono::steady_clock::now();
            const double dt = std::chrono::duration<double>(ahora - s_t0).count();
            if (dt >= 5.0)
            {
                std::fprintf(stderr, "[sfn:fps] %.1f\n", s_frames / dt);
                s_frames = 0;
                s_t0 = ahora;
            }
        }
    }
    m->anadirPrim(batch);
    if (!m->ligero || (++m->contInforme & 255u) == 0u) // SFN 22-11 (ligero): el reloj, cada 256 primitivas
    {
        m->informar();
        m->informarSubidas();
        m->informarTexturasHd();
    }
    if (copiaFinal)
    {
        // El fotograma esta completo: a la CPU enseguida, con la hora en que el juego lo termino (ritmo de los 60 fps
        // interpolados; antes la imagen podia tardar hasta 33 ms en llegar a la ventana).
        const auto t = std::chrono::steady_clock::now();
        g_sfnImagenT.store(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count(), std::memory_order_release);
        m->extraer(batch.state.context); // resolucion interna: la imagen ampliada para la ventana
        m->pedirDescarga();
        m->ultimaCopiaFinal = t;
        m->brilloFotograma();
        m->aoFotograma();
        m->rapidoFotograma();
        return;
    }
    // Si el GS no llega a quedarse libre, la copia de la CPU (de donde sale la imagen) se refresca cada 33 ms.
    if ((++m->contador & 63u) == 0u && std::chrono::steady_clock::now() - m->ultimaDescarga >= std::chrono::milliseconds(33))
        m->pedirDescarga();
}

void GSGpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!m->asegurar())
    {
        std::lock_guard<std::mutex> l(m->mtx);
        m->cpu.LoadClut(tex0, texclut);
        return;
    }
    if (m->sombra)
        m->sombra->LoadClut(tex0, texclut);
    m->cargarClut(tex0, texclut);
}

void GSGpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    if (!m->asegurar())
    {
        std::lock_guard<std::mutex> l(m->mtx);
        if (m->subidasDiag && !m->activo)
        {
            m->transfer = command; // para subidaClave (prueba sin ventana)
            if (command.direction == 2u && command.trxreg.rrw && command.trxreg.rrh)
            {
                Rango d = m->rangoTransfer(command.bitbltbuf.dbp, command.bitbltbuf.dpsm, std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                                           command.trxpos.dsay, command.trxreg.rrh);
                d.bits = Impl::bitsDePsm(command.bitbltbuf.dpsm);
                m->subidasInvalidar(d, nullptr, 2);
            }
        }
        m->cpu.BeginTransfer(command);
        return;
    }
    if (m->sombra)
        m->sombra->BeginTransfer(command);
    m->transfer = command;
    m->estado = {};
    m->estado.x = command.trxpos.dsax;
    m->estado.y = command.trxpos.dsay;
    m->estado.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m->estado.direction = command.direction;
    m->transferEnCpu = false;
    if (command.direction == 2u)
    {
        m->copiaLocal();
        m->estado.copiedPixels = m->estado.totalPixels;
        m->estado.direction = 3u;
    }
    else if (command.direction == 1u)
    {
        // De la VRAM a la CPU: la copia de la CPU tiene que estar al dia y la lee el backend de CPU.
        m->descargar();
        std::lock_guard<std::mutex> l(m->mtx);
        m->cpu.BeginTransfer(command);
        m->transferEnCpu = true;
    }
}

void GSGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!m->asegurar())
    {
        std::lock_guard<std::mutex> l(m->mtx);
        if (m->subidasDiag && !m->activo && data && sizeBytes)
        {
            // SFN (16-11, prueba sin ventana): las cuentas de la cache de subidas sobre el backend de CPU. Si la subida se
            // habria saltado, se comprueba que hacerla no cambia ni un byte de la VRAM.
            Impl::SubidaHecha k;
            bool entera = false;
            const GSTransferSnapshot s = m->cpu.GetTransferSnapshot();
            if (m->subidaClave(m->transfer, s, data, sizeBytes, k, entera))
            {
                if (!entera)
                {
                    ++m->nSubPartidas;
                    m->subidasInvalidar(k.r, nullptr, 3);
                    m->cpu.UploadImage(data, sizeBytes);
                }
                else
                {
                    ++m->nSubCompletas;
                    const bool repetida = Impl::mismosDatos(m->subidaBuscar(k), k);
                    if (!repetida)
                        m->contarMotivo(m->subidaBuscar(k), k);
                    // Se compara todo lo que puede tocar la subida (por paginas), no solo su rango exacto: asi tambien se
                    // comprueba rangoExacto.
                    const Rango pg = m->rangoTransfer(k.dbp, k.psm, k.dbw, k.y, k.h);
                    const uint32_t lo = std::min<uint32_t>(pg.lo, m->vramSize), hi = std::min<uint32_t>(pg.hi, m->vramSize);
                    std::vector<uint8_t> antes;
                    if (repetida)
                        antes.assign(m->vram + lo, m->vram + hi);
                    m->cpu.UploadImage(data, sizeBytes);
                    if (repetida)
                    {
                        ++m->nDiagPredichas;
                        if (std::memcmp(antes.data(), m->vram + lo, hi - lo) == 0)
                            ++m->nDiagIguales;
                        else if (m->nDiagMal++ < 20u)
                            std::fprintf(stderr, "[sfn:subidas] DISTINTA: dbp=%x dbw=%u psm=%x pos=%u,%u tam=%ux%u\n", k.dbp, k.dbw, k.psm, k.x, k.y, k.w, k.h);
                    }
                    m->subidaGuardar(std::move(k));
                }
            }
            else
                m->cpu.UploadImage(data, sizeBytes);
            m->informarSubidas();
            return;
        }
        m->cpu.UploadImage(data, sizeBytes);
        return;
    }
    if (m->sombra)
        m->sombra->UploadImage(data, sizeBytes);
    if (data && sizeBytes)
        m->subirConCache(data, sizeBytes);
}

void GSGpuBackend::Flush()
{
    if (m->enHiloGl())
        m->dibujarLote(11);
    else if (!m->activo)
        m->cpu.Flush();
}

void GSGpuBackend::TextureFlush()
{
    if (!m->activo)
        m->cpu.TextureFlush();
}

void GSGpuBackend::Sync(GSSyncReason reason)
{
    if (m->enHiloGl())
        m->dibujarLote(12);
    else if (!m->activo)
        m->cpu.Sync(reason);
}

PresentationFrame GSGpuBackend::Present(const GSPresentationRequest &request)
{
    // SFN 23-11 (rendimiento): con el cerrojo del GS solo se copia la VRAM del espejo (4 MB); la conversion de la imagen
    // nativa (CT24 -> RGBA, unos ms) se hace fuera, en una copia, y el hilo del GS no espera por ella. Mismas funciones
    // y mismos datos que antes. sfn_present_bloqueo.txt: todo con el cerrojo cogido (como antes).
    static const bool s_bloqueo = existe("sfn_present_bloqueo.txt");
    if (s_bloqueo)
    {
        std::lock_guard<std::mutex> l(m->mtx);
        return m->cpu.Present(request);
    }
    thread_local std::vector<uint8_t> copia;
    {
        std::lock_guard<std::mutex> l(m->mtx);
        m->cpu.SnapshotVram(copia);
    }
    if (copia.empty())
        return {};
    thread_local GSCpuBackend espejo;
    espejo.Initialize(copia.data(), static_cast<uint32_t>(copia.size()));
    return espejo.Present(request);
}

bool GSGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> l(m->mtx);
    const bool ok = m->cpu.ClearFramebuffer(context, rgba);
    if (m->sombra)
        m->sombra->ClearFramebuffer(context, rgba);
    if (ok && !m->activo && m->subidasDiag) // (con la GPU activa lo hace subirSuciasCpu)
        m->subidasEscrito(GSInternal::framePageBaseToBlock(context.frame.fbp) * 256u, context.frame.psm, context.frame.fbw, 2048u, 0xFFFFFFFFu);
    if (ok && m->activo)
    {
        uint32_t lo, hi;
        rangoBuffer(GSInternal::framePageBaseToBlock(context.frame.fbp) * 256u, context.frame.psm, context.frame.fbw,
                    2048u, lo, hi);
        m->marcarCpuSucia(lo, hi);
    }
    return ok;
}

uint32_t GSGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> l(m->mtx);
    return m->cpu.ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> l(m->mtx);
    return m->cpu.ReadVram(psm, base, bw, x, y);
}

void GSGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> l(m->mtx);
    m->cpu.WriteVram(psm, base, bw, x, y, value);
    if (m->sombra)
        m->sombra->WriteVram(psm, base, bw, x, y, value);
    if (!m->activo && m->subidasDiag)
        m->subidasTodo();
    m->marcarCpuSucia(0u, kVramBytes); // poco frecuente: se sube todo
}

void GSGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> l(m->mtx);
    m->cpu.SnapshotVram(out);
}

GSTransferSnapshot GSGpuBackend::GetTransferSnapshot() const
{
    if (m->activo && !m->transferEnCpu)
        return m->estado;
    std::lock_guard<std::mutex> l(m->mtx);
    return m->cpu.GetTransferSnapshot();
}

void GSGpuBackend::OnIdle(bool forzar)
{
    if (!m->enHiloGl())
        return;
    m->subirSuciasCpu();
    // El lote no se dibuja solo por quedar libre (pasa tras casi cada paquete): se dibuja al refrescar la copia.
    const auto ahora = std::chrono::steady_clock::now();
    if (m->asincrono)
    {
        m->recogerDescarga(false);
        m->recogerSalidas(false);
    }
    if (forzar)
    {
        if (m->gpuSucia || m->nPrims || m->vallaNativa)
            m->descargar(); // alguien espera la VRAM al dia
    }
    else if ((m->gpuSucia || m->nPrims) && ahora - m->ultimaDescarga >= std::chrono::milliseconds(8))
    {
        // SFN (16-11): a resolucion interna, mientras llegan fotogramas completos (copia final a 0x68, que ya pide su
        // descarga) la ventana muestra la imagen ampliada y la copia nativa de la CPU solo es el respaldo: estas descargas
        // de mas (unas 40 por segundo, 4 MB cada una por el bus) no cambian nada de lo que se ve. Las lecturas del juego
        // (transferencias de la VRAM a la CPU) siguen esperando a una descarga completa. sfn_descarga_ocioso.txt: como antes.
        static const bool s_siempre = existe("sfn_descarga_ocioso.txt");
        const bool nuevo = m->rapidoAlterna <= 0 || m->rapidoOn || !Impl::varianteB().empty(); // con sfn_gs_rapido_alterna.txt, solo en la mitad "rapido"
        if (s_siempre || !nuevo || m->esc <= 1u || ahora - m->ultimaCopiaFinal > std::chrono::milliseconds(100))
            m->pedirDescarga();
    }
}

// ===================================================================================================== contexto
// Activado por defecto; sfn_gs_cpu.txt vuelve al dibujo en la CPU. Sin ventana o sin OpenGL 4.3 tambien se usa la CPU.
bool sfnGsGpuPedido()
{
    static const bool pedido = !existe("sfn_gs_cpu.txt");
    return pedido;
}

void sfnGsGpuCrearContexto()
{
    if (!sfnGsGpuPedido() || g_ventanaGs.load())
        return;
    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    if (existe("sfn_gl_debug.txt")) // SFN diagnostico (13-11): avisos de rendimiento del driver ([sfn:gl])
        glfwWindowHint(GLFW_OPENGL_DEBUG_CONTEXT, GLFW_TRUE);
    // SFN 23-11: compartido con el contexto de la ventana (el actual en este hilo) para la imagen ampliada directa; si el
    // driver no lo acepta, sin compartir (como antes). sfn_alta_cpu.txt: sin compartir.
    GLFWwindow *w = nullptr;
    GLFWwindow *ventana = glfwGetCurrentContext();
    if (ventana && !existe("sfn_alta_cpu.txt"))
    {
        w = glfwCreateWindow(16, 16, "sfn_gs", nullptr, ventana);
        g_contextoCompartido.store(w != nullptr);
        if (!w)
            std::fprintf(stderr, "[sfn:gpu] no se pudo compartir el contexto con la ventana: imagen ampliada por la CPU\n");
    }
    if (!w)
        w = glfwCreateWindow(16, 16, "sfn_gs", nullptr, nullptr);
    glfwDefaultWindowHints();
    if (!w)
    {
        std::fprintf(stderr, "[sfn:gpu] no se pudo crear el contexto de OpenGL 4.3: se dibuja con la CPU\n");
        return;
    }
    // La ventana principal sigue siendo la actual en este hilo.
    g_ventanaGs.store(w, std::memory_order_release);
    std::fprintf(stderr, "[sfn:gpu] contexto de OpenGL 4.3 creado para el hilo del GS\n");
}
