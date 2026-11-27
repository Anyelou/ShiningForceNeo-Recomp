#include "iop_kernel.h"
#ifndef SFN_DIAG // SFN (20-11): 0 en la release (opcion de CMake SFN_DIAGNOSTICO=OFF): sin trazas de depuracion
#define SFN_DIAG 1
#endif

#include "iop_memory.h"
#include "../iop_emulator_const.h"

#include <algorithm>

#include <cstdio>
uint32_t g_sfnNCortes = 0; // SFN (14-11) diagnostico: numero de cortes de hilo
uint32_t g_sfnPrioHiloActual = 0; // SFN (14-11): prioridad del hilo en ejecucion (0 = ninguno); la lee sceSifRegisterRpc
void sfnVolcarRpc();       // iop_rpc.cpp

namespace ps2x::iop::detail
{
    namespace
    {
        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            if (alignment <= 1u)
                return value;
            const uint32_t mask = alignment - 1u;
            return (value + mask) & ~mask;
        }
    }

    IopKernel::IopKernel(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    void IopKernel::reset()
    {
        m_threads.clear();
        m_semaphores.clear();
        m_eventFlags.clear();
        m_nextThreadId = 1;
        m_nextSemaphoreId = 1;
        m_nextEventFlagId = 1;
        m_currentThread = nullptr;
    }

    bool IopKernel::dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4: // CreateThread
        {
            const uint32_t descriptor = cpu.gpr[4];
            IopThread thread;
            thread.id = static_cast<int>(m_nextThreadId++);
            thread.attr = m_memory.read32(descriptor + 0u);
            thread.option = m_memory.read32(descriptor + 4u);
            thread.entry = m_memory.read32(descriptor + 8u);
            thread.stackSize = std::max<uint32_t>(m_memory.read32(descriptor + 12u), 0x100u);
            thread.priority = std::clamp<uint32_t>(m_memory.read32(descriptor + 16u), 1u, 126u);
            thread.initialPriority = thread.priority;
            thread.stackBase = m_memory.allocate(thread.stackSize + kStackGuardBytes, 16u);
            if (thread.stackBase == 0u)
            {
                setV0(-400);
                return true;
            }
            const int id = thread.id;
            m_threads.emplace(id, std::move(thread));
            setV0(id);
            return true;
        }
        case 5: // DeleteThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.stackBase != 0u)
                (void)m_memory.freeAllocation(it->second.stackBase);
            m_threads.erase(it);
            setV0(0);
            return true;
        }
        case 6: // StartThread
        case 7: // StartThreadArgs
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            IopThread &thread = it->second;
            thread.cpu = {};
            thread.cpu.pc = thread.entry;
            thread.cpu.gpr[4] = cpu.gpr[5];
            thread.cpu.gpr[5] = ordinal == 7 ? cpu.gpr[6] : 0u;
            thread.cpu.gpr[28] = cpu.gpr[28];
            thread.cpu.gpr[29] = alignUp(thread.stackBase + thread.stackSize, 16u) - 16u;
            thread.cpu.gpr[31] = kThreadReturnSentinel;
            thread.state = IopThreadState::Ready;
            setV0(0);
            return true;
        }
        case 8: // ExitThread
        case 9: // ExitDeleteThread
            if (m_currentThread != nullptr)
            {
                m_currentThread->state = ordinal == 9 ? IopThreadState::Dead : IopThreadState::Dormant;
                cpu.stopped = true;
                cpu.yielded = true;
            }
            setV0(0);
            return true;
        case 10:
        case 11: // TerminateThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            it->second.state = IopThreadState::Dormant;
            setV0(0);
            return true;
        }
        case 12:
        case 13:
            setV0(0);
            return true;
        case 14:
        case 15:
        {
            int id = static_cast<int>(cpu.gpr[4]);
            if (id == 0 && m_currentThread != nullptr)
                id = m_currentThread->id;
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            it->second.priority = std::clamp<uint32_t>(cpu.gpr[5], 1u, 126u);
            setV0(0);
            return true;
        }
        case 16:
        case 17:
            setV0(0);
            cpu.yielded = true;
            return true;
        case 18:
        case 19:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.state == IopThreadState::Sleep ||
                it->second.state == IopThreadState::Delay ||
                it->second.state == IopThreadState::Semaphore ||
                it->second.state == IopThreadState::EventFlag)
            {
                it->second.state = IopThreadState::Ready;
            }
            setV0(0);
            return true;
        }
        case 20:
            setV0(m_currentThread != nullptr ? m_currentThread->id : 0);
            return true;
        case 21:
            setV0(0x1000);
            return true;
        case 22:
        case 23:
            setV0(referThreadStatus(static_cast<int>(cpu.gpr[4]), cpu.gpr[5]) ? 0 : -1);
            return true;
        case 24: // SleepThread
            if (m_currentThread != nullptr)
            {
                if (m_currentThread->wakeupCount > 0 && (m_currentThread->sfnSleepConsumed = true))
                    --m_currentThread->wakeupCount;
                else
                    sleepCurrent(cpu);
            }
            setV0(0);
            return true;
        case 25:
        case 26:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.state == IopThreadState::Sleep)
                it->second.state = IopThreadState::Ready;
            else
                ++it->second.wakeupCount;
            setV0(0);
            return true;
        }
        case 27:
        case 28:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            const int old = it->second.wakeupCount;
            it->second.wakeupCount = 0;
            setV0(old);
            return true;
        }
        case 29:
        case 30: // SuspendThread / iSuspendThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            it->second.state = IopThreadState::Suspended;
            if (m_currentThread == &it->second)
                cpu.yielded = true;
            setV0(0);
            return true;
        }
        case 31:
        case 32: // ResumeThread / iResumeThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_threads.find(id);
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.state == IopThreadState::Suspended)
                it->second.state = IopThreadState::Ready;
            setV0(0);
            return true;
        }
        case 33: // DelayThread
            if (m_currentThread != nullptr)
            {
                const uint64_t delayCycles = (static_cast<uint64_t>(cpu.gpr[4]) * kIopClockHz + 999'999ull) / 1'000'000ull;
                delayCurrentUntil(currentCycle + std::max<uint64_t>(delayCycles, 1u), cpu);
            }
            setV0(0);
            return true;
        case 34: // GetSystemTime
            m_memory.write32(cpu.gpr[4], static_cast<uint32_t>(currentCycle));
            m_memory.write32(cpu.gpr[4] + 4u, static_cast<uint32_t>(currentCycle >> 32u));
            setV0(0);
            return true;
        case 35:
        case 36:
        case 37:
        case 38:
            setV0(0);
            return true;
        case 39: // USec2SysClock
        {
            const uint64_t cycles = (static_cast<uint64_t>(cpu.gpr[4]) * kIopClockHz) / 1'000'000ull;
            m_memory.write32(cpu.gpr[5], static_cast<uint32_t>(cycles));
            m_memory.write32(cpu.gpr[5] + 4u, static_cast<uint32_t>(cycles >> 32u));
            setV0(0);
            return true;
        }
        case 40:
        {
            const uint64_t cycles = static_cast<uint64_t>(m_memory.read32(cpu.gpr[4])) | (static_cast<uint64_t>(m_memory.read32(cpu.gpr[4] + 4u)) << 32u);
            const uint64_t usec = (cycles * 1'000'000ull) / kIopClockHz;
            if (cpu.gpr[5] != 0u)
                m_memory.write32(cpu.gpr[5], static_cast<uint32_t>(usec / 1'000'000ull));
            if (cpu.gpr[6] != 0u)
                m_memory.write32(cpu.gpr[6], static_cast<uint32_t>(usec % 1'000'000ull));
            setV0(0);
            return true;
        }
        case 41:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    bool IopKernel::referThreadStatus(int id, uint32_t outputAddress)
    {
        if (id == 0 && m_currentThread != nullptr)
            id = m_currentThread->id;
        const auto it = m_threads.find(id);
        if (it == m_threads.end() || outputAddress == 0u)
            return false;

        const IopThread &thread = it->second;
        uint32_t status = 0x10u;
        switch (thread.state)
        {
        case IopThreadState::Running:
            status = 0x01u;
            break;
        case IopThreadState::Ready:
            status = 0x02u;
            break;
        case IopThreadState::Sleep:
        case IopThreadState::Delay:
        case IopThreadState::Semaphore:
        case IopThreadState::EventFlag:
            status = 0x04u;
            break;
        case IopThreadState::Suspended:
            status = 0x08u;
            break;
        default:
            status = 0x10u;
            break;
        }

        m_memory.write32(outputAddress + 0u, thread.attr);
        m_memory.write32(outputAddress + 4u, thread.option);
        m_memory.write32(outputAddress + 8u, status);
        m_memory.write32(outputAddress + 12u, thread.entry);
        m_memory.write32(outputAddress + 16u, thread.stackBase);
        m_memory.write32(outputAddress + 20u, thread.stackSize);
        m_memory.write32(outputAddress + 24u, thread.cpu.gpr[28]);
        m_memory.write32(outputAddress + 28u, thread.initialPriority);
        m_memory.write32(outputAddress + 32u, thread.priority);
        m_memory.write32(outputAddress + 36u, thread.state == IopThreadState::Sleep ? 1u : thread.state == IopThreadState::Delay   ? 2u
                                                                                       : thread.state == IopThreadState::Semaphore ? 3u
                                                                                       : thread.state == IopThreadState::EventFlag ? 4u
                                                                                                                                   : 0u);
        m_memory.write32(outputAddress + 40u, static_cast<uint32_t>(thread.waitId));
        m_memory.write32(outputAddress + 44u, static_cast<uint32_t>(thread.wakeupCount));
        return true;
    }

    bool IopKernel::dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4:
        {
            const uint32_t descriptor = cpu.gpr[4];
            Semaphore semaphore;
            semaphore.id = static_cast<int>(m_nextSemaphoreId++);
            semaphore.attr = m_memory.read32(descriptor + 0u);
            semaphore.option = m_memory.read32(descriptor + 4u);
            semaphore.current = static_cast<int>(m_memory.read32(descriptor + 8u));
            semaphore.maximum = std::max(1, static_cast<int>(m_memory.read32(descriptor + 12u)));
            m_semaphores.emplace(semaphore.id, semaphore);
            setV0(semaphore.id);
            return true;
        }
        case 5:
            setV0(m_semaphores.erase(static_cast<int>(cpu.gpr[4])) != 0u ? 0 : -1);
            return true;
        case 6:
        case 7:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.current < it->second.maximum)
                ++it->second.current;
            wakeOneSemaphore(id);
            setV0(0);
            return true;
        }
        case 8:
        case 9:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.current > 0)
            {
                --it->second.current;
                setV0(0);
            }
            else if (ordinal == 9)
                setV0(-419);
            else if (m_currentThread != nullptr)
            {
                m_currentThread->state = IopThreadState::Semaphore;
                m_currentThread->waitId = id;
                cpu.yielded = true;
                setV0(0);
            }
            return true;
        }
        case 11:
        case 12:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-1);
                return true;
            }
            const uint32_t outputAddress = cpu.gpr[5];
            if (outputAddress != 0u)
            {
                m_memory.write32(outputAddress + 0u, it->second.attr);
                m_memory.write32(outputAddress + 4u, it->second.option);
                m_memory.write32(outputAddress + 8u, 0u);
                m_memory.write32(outputAddress + 12u, static_cast<uint32_t>(it->second.maximum));
                m_memory.write32(outputAddress + 16u, static_cast<uint32_t>(it->second.current));
                uint32_t waiters = 0u;
                for (const auto &[threadId, thread] : m_threads)
                {
                    if (thread.state == IopThreadState::Semaphore && thread.waitId == id)
                        ++waiters;
                }
                m_memory.write32(outputAddress + 20u, waiters);
            }
            setV0(0);
            return true;
        }
        default:
            return false;
        }
    }

    void IopKernel::wakeOneSemaphore(int id)
    {
        IopThread *best = nullptr;
        for (auto &[threadId, thread] : m_threads)
        {
            if (thread.state != IopThreadState::Semaphore || thread.waitId != id)
                continue;
            if (best == nullptr || thread.priority < best->priority)
                best = &thread;
        }

        const auto semaphore = m_semaphores.find(id);
        if (best != nullptr && semaphore != m_semaphores.end() && semaphore->second.current > 0)
        {
            --semaphore->second.current;
            best->state = IopThreadState::Ready;
            best->waitId = 0;
        }
    }

    bool IopKernel::eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode)
    {
        if (bits == 0u)
            return false;
        return (mode & 1u) != 0u ? (event.bits & bits) != 0u : (event.bits & bits) == bits;
    }

    void IopKernel::wakeEventWaiters(EventFlag &event)
    {
        for (auto &[threadId, thread] : m_threads)
        {
            if (thread.state != IopThreadState::EventFlag || thread.waitId != event.id)
                continue;
            if (!eventSatisfied(event, thread.waitBits, thread.waitMode))
                continue;

            if (thread.waitResultAddress != 0u)
                m_memory.write32(thread.waitResultAddress, event.bits);
            thread.cpu.gpr[2] = 0u;
            if ((thread.waitMode & 0x10u) != 0u)
                event.bits = 0u;
            thread.state = IopThreadState::Ready;
            thread.waitId = 0;
            thread.waitBits = 0;
            thread.waitMode = 0;
            thread.waitResultAddress = 0;
            if (event.bits == 0u)
                break;
        }
    }

    int IopKernel::createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits)
    {
        EventFlag event;
        event.id = static_cast<int>(m_nextEventFlagId++);
        event.attr = attr;
        event.option = option;
        event.bits = bits;
        const int id = event.id;
        m_eventFlags.emplace(id, event);
        return id;
    }

    bool IopKernel::setInternalEventFlag(int id, uint32_t bits)
    {
        const auto event = m_eventFlags.find(id);
        if (event == m_eventFlags.end())
            return false;
        event->second.bits |= bits;
        wakeEventWaiters(event->second);
        return true;
    }

    bool IopKernel::dispatchEventImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4:
        {
            const uint32_t descriptor = cpu.gpr[4];
            setV0(createInternalEventFlag(m_memory.read32(descriptor + 0u),
                                          m_memory.read32(descriptor + 4u),
                                          m_memory.read32(descriptor + 8u)));
            return true;
        }
        case 5:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            if (m_eventFlags.erase(id) == 0u)
            {
                setV0(-1);
                return true;
            }
            for (auto &[threadId, thread] : m_threads)
            {
                if (thread.state == IopThreadState::EventFlag && thread.waitId == id)
                {
                    thread.state = IopThreadState::Ready;
                    thread.waitId = 0;
                    thread.cpu.gpr[2] = static_cast<uint32_t>(-1);
                }
            }
            setV0(0);
            return true;
        }
        case 6:
        case 7:
        {
            if (!setInternalEventFlag(static_cast<int>(cpu.gpr[4]), cpu.gpr[5]))
            {
                setV0(-1);
                return true;
            }
            setV0(0);
            return true;
        }
        case 8:
        case 9:
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            // IOP ClearEventFlag applies a mask: callers pass ~bitsToClear.
            event->second.bits &= cpu.gpr[5];
            setV0(0);
            return true;
        }
        case 10: // WaitEventFlag
        case 11: // PollEventFlag
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            const uint32_t bits = cpu.gpr[5];
            const uint32_t mode = cpu.gpr[6];
            if (eventSatisfied(event->second, bits, mode))
            {
                if (cpu.gpr[7] != 0u)
                    m_memory.write32(cpu.gpr[7], event->second.bits);
                if ((mode & 0x10u) != 0u)
                    event->second.bits = 0u;
                setV0(0);
            }
            else if (ordinal == 11)
                setV0(-418);
            else if (m_currentThread != nullptr)
            {
                m_currentThread->state = IopThreadState::EventFlag;
                m_currentThread->waitId = event->second.id;
                m_currentThread->waitBits = bits;
                m_currentThread->waitMode = mode;
                m_currentThread->waitResultAddress = cpu.gpr[7];
                setV0(0);
                cpu.yielded = true;
            }
            else
                setV0(-418);
            return true;
        }
        case 13:
        case 14:
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            if (cpu.gpr[5] != 0u)
            {
                uint32_t waiters = 0u;
                for (const auto &[threadId, thread] : m_threads)
                {
                    if (thread.state == IopThreadState::EventFlag && thread.waitId == event->second.id)
                        ++waiters;
                }
                m_memory.write32(cpu.gpr[5] + 0u, event->second.attr);
                m_memory.write32(cpu.gpr[5] + 4u, event->second.option);
                m_memory.write32(cpu.gpr[5] + 8u, event->second.bits);
                m_memory.write32(cpu.gpr[5] + 12u, event->second.bits);
                m_memory.write32(cpu.gpr[5] + 16u, waiters);
            }
            setV0(0);
            return true;
        }
        default:
            return false;
        }
    }

    void IopKernel::sleepCurrent(IopCpuState &cpu)
    {
        if (m_currentThread == nullptr)
            return;
        m_currentThread->state = IopThreadState::Sleep;
        cpu.yielded = true;
    }

    void IopKernel::delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu)
    {
        if (m_currentThread == nullptr)
            return;
        m_currentThread->wakeCycle = wakeCycle;
        m_currentThread->state = IopThreadState::Delay;
        cpu.yielded = true;
    }

    IopThread *IopKernel::beginNextReady(uint64_t currentCycle)
    {
        for (auto &[id, thread] : m_threads)
        {
            if (thread.state == IopThreadState::Delay && thread.wakeCycle <= currentCycle)
                thread.state = IopThreadState::Ready;
        }

        // SFN (14-11): cola de listos como la del kernel del IOP. Dentro de una prioridad los hilos van por orden
        // de llegada (el que se despierta entra al final) y el hilo al que expulsa uno de mas prioridad vuelve a
        // la CABEZA de su cola: cuando el de mas prioridad termina, sigue el expulsado, no otro de su prioridad.
        // Antes se elegia el de menor id: si el hilo 16 (prio 26) interrumpia al mezclador de CRI (hilo 15, prio
        // 39), al dormirse el 16 pasaba el hilo de ordenes de CRI (11, prio 39) y podia destruir o reiniciar un
        // canal a mitad de la mezcla. Sintomas: "E2004090212 : Specified handle is invalid" y el hilo 15 en el
        // bucle de error fatal, o los canales de musica sin consumir (la musica moria hasta reiniciar el juego).
        // Dato del comportamiento: documentacion publica del gestor de hilos del IOP (el hilo expulsado se
        // reinserta al principio de la cola de su prioridad). sfn_iop_cola_antigua.txt vuelve a lo de antes.
        static const bool sfnColaAntigua = [] { FILE *t = std::fopen("sfn_iop_cola_antigua.txt", "r"); if (t) std::fclose(t); return t != nullptr; }();
        IopThread *next = nullptr;
        IopThread *nextAntiguo = nullptr;
        for (auto &[id, thread] : m_threads)
        {
            if (thread.state != IopThreadState::Ready)
            {
                thread.sfnEnCola = false;
                continue;
            }
            if (!thread.sfnEnCola)
            {
                thread.sfnEnCola = true;
                thread.sfnOrden = ++m_sfnFinal; // recien llegado: al final de su cola
            }
            if (nextAntiguo == nullptr || thread.priority < nextAntiguo->priority ||
                (thread.priority == nextAntiguo->priority && thread.id < nextAntiguo->id))
                nextAntiguo = &thread;
            if (next == nullptr || thread.priority < next->priority ||
                (thread.priority == next->priority && thread.sfnOrden < next->sfnOrden))
                next = &thread;
        }
        if (next == nullptr)
            return nullptr;
        if (sfnColaAntigua)
            next = nextAntiguo;
        else
        {
            m_sfnUltimoHilo = next->id;
            m_currentThread = next;
            next->state = IopThreadState::Running;
            next->cpu.stopped = false;
            next->cpu.yielded = false;
            g_sfnPrioHiloActual = next->priority;
            return next;
        }

        // SFN (9-11): como el kernel del IOP, un hilo de igual prioridad no expulsa al que se estaba ejecutando
        // (no hay reparto de tiempo): si el ultimo hilo sigue listo y nadie tiene prioridad estrictamente mayor,
        // continua el. Antes, al despertar el hilo 11 de CRI (prio 39) interrumpia al 15 (prio 39) a mitad del
        // mezclado de L y R, y el IOP liberaba distinto espacio para cada canal. sfn_iop_igual_expulsa.txt
        // vuelve al comportamiento anterior.
        static const bool sfnIgualExpulsa = [] { FILE *t = std::fopen("sfn_iop_igual_expulsa.txt", "r"); if (t) std::fclose(t); return t != nullptr; }();
        if (!sfnIgualExpulsa && m_sfnUltimoHilo >= 0 && m_sfnUltimoHilo != next->id)
        {
            const auto it = m_threads.find(m_sfnUltimoHilo);
            if (it != m_threads.end() && it->second.state == IopThreadState::Ready && it->second.priority <= next->priority)
                next = &it->second;
        }
        m_sfnUltimoHilo = next->id;
        // Diagnostico (solo con sfn_iop_cola_antigua.txt): avisa cuando el orden antiguo da el turno a un hilo
        // por delante de otro de su misma prioridad al que habian expulsado a medias.
        for (auto &[id, thread] : m_threads)
        {
            if (&thread == next || thread.state != IopThreadState::Ready || thread.priority != next->priority ||
                thread.sfnOrden >= 0 || thread.sfnOrden >= next->sfnOrden)
                continue;
            static uint32_t sfnColados = 0;
            if (++sfnColados <= 40u || (sfnColados % 1000u) == 0u)
                std::fprintf(stderr, "[sfn:iopcola] #%u el hilo %d (prio %u) pasa delante del hilo %d, expulsado a medias (pc=0x%x)\n",
                             sfnColados, next->id, next->priority, thread.id, thread.cpu.pc);
            break;
        }

        m_currentThread = next;
        next->state = IopThreadState::Running;
        next->cpu.stopped = false;
        next->cpu.yielded = false;
        g_sfnPrioHiloActual = next->priority;
        return next;
    }

    // SFN (14-11): hay algun hilo listo (o con la espera cumplida) de prioridad estrictamente mayor que prio?
    bool IopKernel::sfnHayListoPorDelante(uint32_t prio, uint64_t currentCycle) const
    {
        for (const auto &[id, thread] : m_threads)
        {
            if (thread.priority >= prio)
                continue;
            if (thread.state == IopThreadState::Ready || (thread.state == IopThreadState::Delay && thread.wakeCycle <= currentCycle))
                return true;
        }
        return false;
    }

    IopThread *IopKernel::beginThreadIfReady(int id)
    {
        const auto it = m_threads.find(id);
        if (it == m_threads.end() || it->second.state != IopThreadState::Ready)
            return nullptr;
        IopThread *next = &it->second;
        m_currentThread = next;
        next->state = IopThreadState::Running;
        next->cpu.stopped = false;
        next->cpu.yielded = false;
        g_sfnPrioHiloActual = next->priority;
        return next;
    }

    uint64_t IopKernel::nextWakeCycle(uint64_t fallback) const
    {
        uint64_t nextWake = fallback;
        for (const auto &[id, thread] : m_threads)
        {
            if (thread.state == IopThreadState::Delay)
                nextWake = std::min(nextWake, thread.wakeCycle);
        }
        return nextWake;
    }

    void IopKernel::endTimeslice(IopThread &thread, uint32_t returnSentinel)
    {
        // SFN (14-11) diagnostico: ultimos cortes de hilo, para ver quien corrio entre medias.
        struct SfnCorte { int id; uint32_t pc; uint32_t ra; uint8_t st; bool y; };
        static SfnCorte sfnCortes[512];
        uint32_t &sfnNCortes = g_sfnNCortes;
        sfnCortes[sfnNCortes++ & 511u] = SfnCorte{thread.id, thread.cpu.pc, thread.cpu.gpr[31], static_cast<uint8_t>(thread.state), thread.cpu.yielded};
        // SFN (14-11) diagnostico: un hilo que acaba en memoria baja (sin codigo) ha saltado a un puntero nulo.
        if (thread.cpu.pc < 0x10000u && thread.cpu.pc != returnSentinel && !thread.cpu.stopped)
        {
            static uint32_t sfnBasura = 0;
            if (++sfnBasura <= 3u)
            {
                std::fprintf(stderr, "[sfn:iopbasura] hilo %d (prio %u, entry=0x%x) en pc=0x%x:", thread.id, thread.priority, thread.entry, thread.cpu.pc);
                for (int r = 1; r < 32; ++r)
                    std::fprintf(stderr, " r%d=%x", r, thread.cpu.gpr[r]);
                std::fprintf(stderr, "\n[sfn:iopbasura] pila:");
                for (uint32_t o = 0; o < 0x100u; o += 4u)
                    std::fprintf(stderr, " %x", m_memory.read32(thread.cpu.gpr[29] + o));
                for (int r : {16, 17, 18, 19, 4})
                {
                    const uint32_t p = thread.cpu.gpr[r];
                    if (p < 0x10000u || p >= 0x200000u)
                        continue;
                    std::fprintf(stderr, "\n[sfn:iopbasura] r%d=%x:", r, p);
                    for (uint32_t o = 0; o < 0xB0u; o += 4u)
                        std::fprintf(stderr, " %x", m_memory.read32(p + o));
                }
                if (sfnBasura == 1u)
                {
                    std::fprintf(stderr, "\n[sfn:iopbasura] cortes (hilo:pc:ra:estado:cedio):");
                    for (uint32_t k = sfnNCortes > 512u ? sfnNCortes - 512u : 0u; k < sfnNCortes; ++k)
                    {
                        const SfnCorte &c = sfnCortes[k & 511u];
                        std::fprintf(stderr, " %d:%x:%x:%u:%d", c.id, c.pc, c.ra, c.st, c.y ? 1 : 0);
                    }
                    sfnVolcarRpc();
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (thread.cpu.pc == returnSentinel || thread.cpu.stopped)
            thread.state = IopThreadState::Dormant;
        else if (thread.state == IopThreadState::Running)
            thread.state = IopThreadState::Ready;
        // SFN: si cedio (RotateThreadReadyQueue, bloqueo...), ya no tiene preferencia frente a los de su prioridad.
        if (thread.cpu.yielded)
        {
            m_sfnUltimoHilo = -1;
            thread.sfnEnCola = false; // cedio el turno: si sigue listo, entra al final de su cola
        }
        else if (thread.state == IopThreadState::Ready)
        {
            thread.sfnEnCola = true;
            thread.sfnOrden = --m_sfnCabeza; // se le acabo el corte o lo expulsan: a la cabeza de su cola
        }
        m_currentThread = nullptr;
        g_sfnPrioHiloActual = 0u;
        cleanupDeadThreads();
    }

    void IopKernel::cleanupDeadThreads()
    {
        for (auto thread = m_threads.begin(); thread != m_threads.end();)
        {
            if (thread->second.state != IopThreadState::Dead)
            {
                ++thread;
                continue;
            }
            if (thread->second.stackBase != 0u)
                (void)m_memory.freeAllocation(thread->second.stackBase);
            thread = m_threads.erase(thread);
        }
    }

    void IopKernel::terminateThreadsInRange(uint32_t base, uint32_t size)
    {
        for (auto &[id, thread] : m_threads)
        {
            const uint32_t pc = IopMemory::physicalAddress(thread.cpu.pc);
            if (pc >= base && pc < base + size)
                thread.state = IopThreadState::Dead;
        }
    }
}

#include <cstdio>
namespace ps2x::iop::detail
{
    void IopKernel::sfnDumpThreads(uint64_t now) const
    {
        if (!SFN_DIAG)
            return;
        for (const auto &[id, t] : m_threads)
            std::fprintf(stderr, "[sfn:iopthr] id=%d st=%d pc=0x%x ra=0x%x entry=0x%x prio=%u waitId=%d wakeups=%d wake=%lld\n", id, (int)t.state, t.cpu.pc, t.cpu.gpr[31], t.entry, t.priority, t.waitId, t.wakeupCount,
                         t.wakeCycle > now ? (long long)(t.wakeCycle - now) : -1ll);
        for (const auto &[id, s] : m_semaphores)
            std::fprintf(stderr, "[sfn:iopsem] id=%d cur=%d max=%d\n", id, s.current, s.maximum);
        for (const auto &[id, e] : m_eventFlags)
            std::fprintf(stderr, "[sfn:iopev] id=%d bits=0x%x\n", id, e.bits);
    }
}
