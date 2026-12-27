#pragma once

// SFN: GS emulado en la tarjeta grafica (OpenGL 4.3, compute shaders). Activo por defecto; sfn_gs_cpu.txt lo quita.
//
// La memoria de video de la PS2 (4 MB, con su entrelazado) vive en la GPU y los shaders hacen exactamente lo
// mismo que GSCpuBackend por cada pixel (muestreo de texturas, paleta, mezcla, tests, Z). Asi el juego puede seguir
// leyendo su propia pantalla como textura (minimapa, efectos) sin trucos. La CPU guarda una copia (la VRAM de
// siempre) que se refresca cuando el hilo del GS queda libre; de ella salen la presentacion y las lecturas del juego.
// Hasta que existe el contexto de OpenGL (o si falla), todo va por GSCpuBackend.

#include "runtime/gs/gs_backend.h"

#include <cstdint>
#include <memory>
#include <vector>

class GSGpuBackend final : public GSRasterBackend
{
public:
    GSGpuBackend();
    ~GSGpuBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;

    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // El hilo del GS ha vaciado su cola (forzar: alguien espera a que la VRAM de la CPU este al dia).
    void OnIdle(bool forzar);

    struct Impl;

private:
    std::unique_ptr<Impl> m;
    friend void sfnGsGpuPreparar();
};

// Hilo principal, justo despues de crear la ventana: crea el contexto de OpenGL 4.3 (ventana oculta) que usara el
// hilo del GS. No hace nada con sfn_gs_cpu.txt.
void sfnGsGpuCrearContexto();
bool sfnGsGpuPedido();
// SFN (27-12): prepara los programas de dibujo antes de que arranque el juego. La primera vez (o al cambiar de version o de
// driver) la grafica tarda de 10 s a 1 min; hecho dentro del juego, la ventana se quedaba rosa y sin responder. Se llama
// desde un hilo aparte, antes de que exista el hilo del GS.
void sfnGsGpuPreparar();
// Hilo del GS: avisa al backend en GPU (si lo hay) de que la cola esta vacia.
void sfnGsAvisarLibre(bool forzar);
// Resolucion interna (opcion "resolucion", 2x-4x): ultima imagen del juego (la copia final a pantalla) dibujada a esa
// resolucion, en RGBA. Devuelve false si no hay ninguna mas nueva que serieConocida. ancho y alto ya van ampliados;
// fbp es el buffer de esa copia (para comprobar que es el que se muestra).
bool sfnGsImagenAlta(uint64_t serieConocida, std::vector<uint8_t> &px, uint32_t &ancho, uint32_t &alto, uint32_t &escala,
                     uint32_t &fbp, uint64_t &serie);
