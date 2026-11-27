#include <cstdio>
#include "iop_emulator.h"
#include "imports/iop_cdvd.h"
#include "core/iop_cpu.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "services/iop_module_loader.h"
#include "services/iop_rpc.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"

#include <algorithm>
#include <vector>
#include <iostream>
#include <unordered_map>
#include <cctype>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <utility>

unsigned long long g_sfnIopIdleIt = 0, g_sfnIopIdleCyc = 0, g_sfnIopSlices = 0, g_sfnIopSkips = 0;
namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x1400u; // SFN: el monton del IOP llega ahora a 0x1F8000
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }

        bool iequals(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

    }

    class IopEmulator::Impl final : public IopGuestExecutor
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            reset();
        }

        void reset()
        {
            memory.reset();
            kernel.reset();
            modules.clear();
            imports.reset();
            rpc.reset();
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            pendingGuestCallbacks.clear();
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            totalCycles = 0;
            totalInstructions = 0;
            eeCycleCarry = 0;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            callDepth = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            memory.write8(address, value);
            schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            memory.write16(address, value);
            schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            memory.write32(address, value);
            schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (const auto dma = memory.takeDmaStart())
            {
                uint64_t fin = totalCycles + dma->delayCycles;
                if (dma->autoDmaAudio)
                {
                    // SFN (13-11): los bloques de audio del driver CRI van encadenados (cada uno se lanza al acabar el
                    // anterior). El final de cada bloque se contaba desde el momento en que el driver lo lanzaba, asi que
                    // lo que tardaba en reaccionar se iba sumando: el flujo llegaba un pelo mas despacio de lo que el chip
                    // lo consume y, cada ~80 bloques, faltaba una muestra. En la consola el chip pide los datos a ritmo
                    // fijo de muestra, sin depender de esa reaccion. Ahora, si el bloque se lanza justo despues de acabar
                    // el anterior (menos de 64 muestras), su final se cuenta desde el final del anterior: una rejilla
                    // exacta de 512 muestras. sfn_adma_sin_rejilla.txt vuelve a lo de antes.
                    static const bool s_rejilla = [] { FILE *f = std::fopen("sfn_adma_sin_rejilla.txt", "r"); if (f) std::fclose(f); return f == nullptr; }();
                    uint64_t &anterior = ultimoFinAudio[dma->irq];
                    if (s_rejilla && anterior != 0u && totalCycles >= anterior && totalCycles - anterior < 768u * 64u)
                        fin = anterior + dma->delayCycles;
                    anterior = fin;
                }
                pendingDmaInterrupts[dma->irq] = fin;
            }
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            Missing,
        };

        ImportDisposition dispatchImport(const IopImportCall &call, CpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "cdvdman") && cdvd.dispatchImport(call.ordinal, cpu))
            {
                if (const auto callback = cdvd.takeCompletionCallback())
                {
                    pendingGuestCallbacks.emplace(
                        totalCycles + kCdvdCompletionCycles,
                        ScheduledGuestCallback{
                            callback->address,
                            callback->gp,
                            callback->reason,
                        });
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "loadcore") && loadcore.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "thbase") || iequals(call.library, "threadman"))
            {
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thsemap"))
            {
                return kernel.dispatchSemaphoreImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thevent"))
            {
                return kernel.dispatchEventImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "sifcmd"))
            {
                return rpc.dispatchSifCmdImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "intrman") && intrman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "secrman"))
            {
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                default:
                    break;
                }
            }
            if (iequals(call.library, "modload") && call.ordinal == 13u)
            {
                checkKelfPathCallback = {a0, cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "ioman") && ioman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sifman"))
            {
                return rpc.dispatchSifManImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman"))
            {
                { static int n = 0; if (n++ < 60) std::fprintf(stderr, "[sfn:dmacman] ord=%u a0=0x%x a1=0x%x a2=0x%x a3=0x%x ra=0x%x\n", (unsigned)call.ordinal, cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], cpu.gpr[7], cpu.gpr[31]); }
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "stdio") && stdio.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sysclib"))
            {
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "heaplib") && heaplib.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "libsd") && (call.ordinal == 17u || call.ordinal == 18u || call.ordinal == 9u))
            {
                static int n = 0;
                if (n++ < 60)
                    std::fprintf(stderr, "[sfn:libsd] ord=%u a0=0x%x a1=0x%x a2=0x%x a3=0x%x sp16=0x%x ra=0x%x\n", (unsigned)call.ordinal, cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], cpu.gpr[7], memory.read32(cpu.gpr[29] + 16u), cpu.gpr[31]);
            }
            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            std::ostringstream out;
            out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc;
            log(LogLevel::Warning, out.str());
            setV0(0);
            return ImportDisposition::Missing;
        }

        bool step(CpuState &cpu)
        {
            if (cpu.stopped)
                return false;
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            if (physicalAddress(cpu.pc) >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
                return true;

            if (const auto import = imports.decode(cpu.pc))
            {
                const ImportDisposition disposition = dispatchImport(*import, cpu);
                ++totalInstructions;
                ++totalCycles;
                if (disposition == ImportDisposition::JumpToGuest)
                    return true;
                cpu.pc = cpu.gpr[31];
                cpu.branchPending = false;
                return !cpu.stopped;
            }

            const bool running = cpuCore.executeInstruction(cpu);
            schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            return running;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            CpuState *previous = activeCpu;
            activeCpu = &cpu;
            const uint64_t start = totalInstructions;
            static std::unordered_map<const void*, uint32_t> nopMap;
            uint32_t &nopRun = nopMap[&cpu];
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                { static uint32_t n = 0; static std::unordered_map<uint32_t,uint32_t> h; static uint64_t nextDump = 0;
                  if ((++n & 255u) == 0u) { ++h[(cpu.pc & ~3u) | 0u]; if (totalCycles >= nextDump) { nextDump = totalCycles + 185000000ull; std::vector<std::pair<uint32_t,uint32_t>> v(h.begin(), h.end()); std::sort(v.begin(), v.end(), [](auto&x, auto&y){return x.second>y.second;}); std::cerr << "[sfn:iopc]"; for (size_t i = 0; i < v.size() && i < 14; ++i) std::cerr << ' ' << std::hex << v[i].first << std::dec << 'x' << v[i].second; std::cerr << std::endl; h.clear(); static int dumpN = 0; if (++dumpN == 4) { for (uint32_t base : {0x48800u, 0x53300u}) { std::cerr << "[sfn:iopmem] " << std::hex << base << ':'; for (uint32_t o = 0; o < (base == 0x48800u ? 0x600u : 0x80u); o += 4) std::cerr << ' ' << memory.read32(base + o); std::cerr << std::dec << std::endl; } } } } }
                {
                    if (!cpu.branchPending && memory.read32(cpu.pc) == 0u)
                    {
                        ++nopRun;
                        if (nopRun > 64u)
                        {
                            uint32_t n = 0;
                            while (n < 1024u && physicalAddress(cpu.pc + 4u * n) + 4u < kRamSize && memory.read32(cpu.pc + 4u * n) == 0u)
                                ++n;
                            if (n > 1u)
                            {
                                cpu.pc += 4u * n; totalInstructions += n; totalCycles += n;
                                continue;
                            }
                        }
                    }
                    else nopRun = 0u;
                }
                if (!step(cpu))
                    break;
                if (!servicingDmaInterrupts && !pendingDmaInterrupts.empty())
                    servicePendingDmaInterrupts();
                if (!servicingGuestCallbacks && !pendingGuestCallbacks.empty())
                    servicePendingGuestCallbacks();
            }
            activeCpu = previous;
            return static_cast<uint32_t>(totalInstructions - start);
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            if (depth < kCallStackCapacity)
            {
                const uint32_t stackTop = kCallStackLimit - depth * kCallStackSize;
                cpu.gpr[29] = stackTop - 32u;
            }
            else if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
            {
                // Extremely deep re-entrancy borrows unused space below the
                // suspended caller's live frame. Stack growth remains away
                // from the caller, so its saved registers stay intact.
                cpu.gpr[29] = (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            }
            else
            {
                cpu.gpr[29] = kCallStackBase - 32u;
            }
            cpu.gpr[31] = kCallReturnSentinel;
            runCpu(cpu, budget);
            // SFN (9-11): una funcion llamada (manejador de interrupcion, callback) que agota su presupuesto se
            // queda a medias. Se avisa para ver si le pasa al mezclador de audio de CRI.
            if (cpu.pc != kCallReturnSentinel && !cpu.stopped)
            {
                static uint32_t avisos = 0;
                if (++avisos <= 30u || (avisos % 1000u) == 0u)
                    std::fprintf(stderr, "[sfn:iopcorte] #%u funcion 0x%x cortada tras %u instrucciones en pc=0x%x\n", avisos, address, budget, cpu.pc);
            }
            return cpu.gpr[2];
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget);
        }

        // Not that good to use exception handling for control flow but will do for now
        void servicePendingDmaInterrupts()
        {
            if (servicingDmaInterrupts || pendingDmaInterrupts.empty())
                return;

            servicingDmaInterrupts = true;

            std::vector<int> completed;
            for (auto it = pendingDmaInterrupts.begin(); it != pendingDmaInterrupts.end();)
            {
                if (it->second > totalCycles)
                {
                    ++it;
                    continue;
                }
                completed.push_back(it->first);
                it = pendingDmaInterrupts.erase(it);
            }
            if (!completed.empty())
                ++sfnEventos; // SFN: los hilos que esperan este evento vuelven a tener todo su tiempo
            try
            {
                for (const int irq : completed)
                    (void)intrman.dispatchInterrupt(irq, *this);
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }
        uint64_t sfnEventos = 0;
        int sfnUltimoHilo = -1;          // SFN: hilo del ultimo corte (seccion critica con CpuSuspendIntr)
        uint32_t sfnCortesCriticos = 0u; // SFN: cortes seguidos dados a ese hilo sin atender interrupciones

        void servicePendingGuestCallbacks()
        {
            if (servicingGuestCallbacks || pendingGuestCallbacks.empty())
                return;

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                    break;
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            try
            {
                for (const ScheduledGuestCallback &callback : callbacks)
                {
                    if (callback.function != 0u)
                    {
                        (void)callFunction(callback.function,
                                           callback.argument,
                                           0u,
                                           0u,
                                           0u,
                                           callback.gp,
                                           100000u);
                    }
                }
            }
            catch (...)
            {
                servicingGuestCallbacks = false;
                throw;
            }
            servicingGuestCallbacks = false;
        }

        // SFN (14-11): las llamadas RPC del EE se sirven ejecutando la funcion del servidor directamente. En la
        // consola la ejecuta el hilo que registro el servidor, con SU prioridad: el servidor 0x90000200 del driver
        // CRI ADX lo lleva un hilo de prioridad 48, mas baja que el mezclador y el hilo de ordenes (39), asi que la
        // orden nunca corre en mitad de una mezcla. Aqui se colaba: al saltar dialogos con la voz sonando, la orden
        // destruia un anillo que el mezclador estaba usando, el mezclador saltaba a un puntero nulo y el canal del
        // SPU2 se quedaba repitiendo el ultimo bloque (ruido constante hasta reiniciar). Ahora, antes de servir la
        // llamada, el IOP avanza hasta que no queda listo ningun hilo de mas prioridad que el del servidor.
        // Dato: el orden de prioridades lo imprime el propio driver al arrancar y sale de sus CreateThread.
        // sfn_iop_rpc_directo.txt vuelve a lo de antes.
        bool sfnEnCiclos = false;
        void sfnEsperarHilos(uint32_t prio) noexcept
        {
            static const bool directo = [] { FILE *t = std::fopen("sfn_iop_rpc_directo.txt", "r"); if (t) std::fclose(t); return t != nullptr; }();
            if (directo || prio == 0u || sfnEnCiclos)
                return;
            uint32_t vueltas = 0u;
            while (kernel.sfnHayListoPorDelante(prio, totalCycles))
            {
                if (++vueltas > 4000u)
                {
                    static uint32_t avisos = 0;
                    if (++avisos <= 20u)
                        std::fprintf(stderr, "[sfn:ioprpc] llamada RPC (prio %u) servida sin esperar: siguen hilos listos tras %u cortes\n", prio, vueltas);
                    break;
                }
                runCycles(256u);
            }
            static uint64_t esperas = 0, cortes = 0, maximo = 0;
            ++esperas; cortes += vueltas; maximo = std::max<uint64_t>(maximo, vueltas);
            if ((esperas % 20000u) == 0u)
            {
                std::fprintf(stderr, "[sfn:ioprpc] %llu llamadas, %llu cortes de espera, maximo %llu\n", (unsigned long long)esperas, (unsigned long long)cortes, (unsigned long long)maximo);
                maximo = 0;
            }
        }

        void runCycles(uint64_t cycles) noexcept
        {
            struct SfnGuarda { bool &b; bool antes; ~SfnGuarda() { b = antes; } } sfnGuarda{sfnEnCiclos, sfnEnCiclos};
            sfnEnCiclos = true;
            try
            {
                const uint64_t target = totalCycles + cycles;
                while (totalCycles < target)
                {
                    { static uint64_t sfnProx = 0; if (totalCycles >= sfnProx) { if (sfnProx) kernel.sfnDumpThreads(totalCycles);
                        if (FILE *t = std::fopen("sfn_iopram.txt", "r")) { std::fclose(t); static int nv = 0; char nm[40]; std::snprintf(nm, sizeof nm, "iop_ram_%d.bin", ++nv); if (FILE *o = std::fopen(nm, "wb")) { std::fwrite(memory.ram().data(), 1, memory.ram().size(), o); std::fclose(o); } }
                        sfnProx = totalCycles + 36864000ull * 60u; } }
                    memory.advanceSpu2(totalCycles); // SFN: el SPU2 genera el audio que corresponde a este tiempo
                    // SFN (9-11): respetar CpuSuspendIntr. Si el ultimo hilo sigue listo y tiene las interrupciones
                    // suspendidas, sigue el mismo hilo sin atender interrupciones, temporizadores ni despertares, como
                    // en la consola. Antes el hilo de DTX podia colarse en mitad de la seccion critica del mezclador
                    // CRI y liberar distinto espacio para L y R (musica con el canal derecho pisado: ruido).
                    // Limite de 256 cortes seguidos por seguridad. sfn_iop_sin_suspend.txt lo desactiva.
                    static const bool sfnRespetarSuspend = [] { FILE *t = std::fopen("sfn_iop_sin_suspend.txt", "r"); if (t) std::fclose(t); return t == nullptr; }();
                    IopThread *next = nullptr;
                    if (sfnRespetarSuspend && sfnUltimoHilo >= 0 && memory.interruptControl() == 0u)
                    {
                        if (sfnCortesCriticos < 8192u)
                        {
                            next = kernel.beginThreadIfReady(sfnUltimoHilo);
                            if (next)
                                ++sfnCortesCriticos;
                        }
                        else
                        {
                            static uint32_t avisos = 0;
                            if (++avisos <= 20u)
                                std::fprintf(stderr, "[sfn:iopcritico] hilo %d lleva %u cortes con CpuSuspendIntr: se atienden interrupciones\n", sfnUltimoHilo, sfnCortesCriticos);
                        }
                    }
                    if (!next)
                    {
                        sfnCortesCriticos = 0u;
                        servicePendingDmaInterrupts();
                        servicePendingGuestCallbacks();
                        timrman.serviceDue(totalCycles, *this);
                        next = kernel.beginNextReady(totalCycles);
                    }
                    sfnUltimoHilo = next ? next->id : -1;
                    if (!next)
                    {
                        uint64_t nextWake = kernel.nextWakeCycle(target);
                        for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                            nextWake = std::min(nextWake, completionCycle);
                        if (!pendingGuestCallbacks.empty())
                            nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                        nextWake = timrman.nextEventCycle(nextWake);
                        { const uint64_t nt = std::max(totalCycles + 1u, std::min(target, nextWake)); ++g_sfnIopIdleIt; g_sfnIopIdleCyc += nt - totalCycles; totalCycles = nt; }
                        continue;
                    }
                    ++g_sfnIopSlices;
                    const uint64_t before = totalCycles;
                    const uint32_t sliceBudget = static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles));
                    // SFN: un hilo que agota todos sus cortes sin bloquearse es un bucle de espera activa.
                    // Se ejecuta solo 1 de cada 16 cortes (el tiempo virtual avanza igual) para no consumir la CPU del host.
                    static std::unordered_map<int, std::pair<uint32_t, uint32_t>> spin; // id -> (racha, contador)
                    auto &st = spin[next->id];
                    // SFN: tras una interrupcion de DMA (p. ej. el SPU2 pide el siguiente bloque de audio), los hilos
                    // en espera activa vuelven a correr unos cortes completos para reaccionar a tiempo. Sin esto el
                    // driver ADX no rellenaba a tiempo el bufer y se repetia el bloque anterior (audio "rasgado").
                    static std::unordered_map<int, uint64_t> epoca;
                    if (uint64_t &e = epoca[next->id]; e != sfnEventos)
                    {
                        e = sfnEventos;
                        st.first = std::min<uint32_t>(st.first, 48u);
                    }
                    // SFN: desactivado por defecto (sfn_spin.txt lo activa): frenaba a los hilos del driver ADX y el
                    // audio repetia bloques; sin el, la escena de Graham pierde menos de 1 fps.
                    static const bool sfnSinSalto = [] { FILE *t = std::fopen("sfn_spin.txt", "r"); if (t) std::fclose(t); return t == nullptr; }();
                    const bool skipSlice = !sfnSinSalto && st.first >= 64u && ((st.second++ & 63u) != 0u);
                    if (skipSlice)
                    {
                        ++g_sfnIopSkips;
                        uint64_t nw = kernel.nextWakeCycle(target);
                        for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                            nw = std::min(nw, completionCycle);
                        if (!pendingGuestCallbacks.empty())
                            nw = std::min(nw, pendingGuestCallbacks.begin()->first);
                        nw = timrman.nextEventCycle(nw);
                        uint64_t jump = static_cast<uint64_t>(sliceBudget) * 32u;
                        if (nw > totalCycles) jump = std::min<uint64_t>(jump, nw - totalCycles);
                        jump = std::max<uint64_t>(jump, sliceBudget);
                        totalCycles += jump;
                    }
                    else
                        runCpu(next->cpu, sliceBudget);
                    // SFN: un hilo que llama a SleepThread y vuelve en el acto (tenia despertares pendientes del
                    // temporizador) no esta en espera activa: va retrasado. Tratarlo como espera activa lo dejaba
                    // con 1/64 del tiempo, nunca se ponia al dia y, con su prioridad alta, ahogaba al driver ADX
                    // (musica y voces paradas a los ~12 s de juego).
                    const bool sfnAtrasado = next->sfnSleepConsumed;
                    next->sfnSleepConsumed = false;
                    if (!sfnAtrasado && totalCycles - before >= sliceBudget && sliceBudget >= 64u)
                    {
                        if (st.first < 1000000u) ++st.first;
                    }
                    else
                        st.first = 0u;
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (totalCycles == before)
                        ++totalCycles;
                }
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            memory.setModuleArenaEnd(moduleCursor); // SFN: el monton puede usar el hueco libre tras los modulos
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return result;
            }
            if (!loaded.relocationsComplete)
                log(LogLevel::Warning, "[IOP] one or more IRX relocations were unsupported");

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;

            uint32_t args = 0u;
            if (arguments && argumentSize)
            {
                args = allocate(argumentSize + 1u, 16u);
                if (args)
                {
                    writeRam(args, arguments, argumentSize);
                    write8(args + argumentSize, 0u);
                }
            }
            const uint32_t startResult = callFunction(module.entry, argumentSize, args, 0u, 0u, module.gp);
            if (args)
                freeAllocation(args);
            module.resident = startResult == 0u || startResult == 2u;
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readElfFromGuest(host, guestAddress, image))
                return {true, -1, -1};
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            modules.erase(it);
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        IopHost &host;
        IopMemory memory;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        IopRpcBridge rpc;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::map<int, uint64_t> pendingDmaInterrupts;
        std::map<int, uint64_t> ultimoFinAudio; // SFN: ciclo en que acaba el ultimo bloque de AutoDMA de audio, por canal
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        uint64_t totalCycles = 0;
        uint64_t totalInstructions = 0;
        uint64_t eeCycleCarry = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        uint32_t callDepth = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        return m_impl->stopModule(moduleId, result);
    }

    void IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        const uint64_t total = m_impl->eeCycleCarry + eeCycles;
        const uint64_t iopCycles = total / 8u;
        m_impl->eeCycleCarry = total % 8u;
        if (iopCycles)
            m_impl->runCycles(iopCycles);
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        m_impl->sfnEsperarHilos(m_impl->rpc.sfnPrioridadServidor(request.sid));
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->memory.allocate(size, alignment);
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

}
