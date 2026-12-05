#include <cstdio>
#include <cstdlib>
#include "iop_emulator.h"
#include "imports/iop_cdvd.h"
#include "imports/iop_dmacman.h"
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
#include "ps2x/iop/iop_aot.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <functional>
#include <cctype>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <utility>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;
        constexpr uint64_t kSifDmaCompletionCycles = 64u;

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

        // Thread-library calls that wait or switch threads (non-"i" forms). Interrupt context must use the "i" forms.
        bool blocksInInterrupt(std::string_view library, uint16_t ordinal)
        {
            if (iequals(library, "thbase") || iequals(library, "threadman"))
                return ordinal == 24u /* SleepThread */ || ordinal == 33u /* DelayThread */;
            if (iequals(library, "thsemap"))
                return ordinal == 8u; // WaitSema
            if (iequals(library, "thevent"))
                return ordinal == 10u; // WaitEventFlag
            if (iequals(library, "thmsgbx"))
                return ordinal == 8u; // ReceiveMbx
            return false;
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
            const AotModuleInfo *aot = nullptr;
            bool reserved = false;
        };

        // Statically recompiled modules currently loaded: [base, base + codeSize) -> native function.
        struct AotRange
        {
            uint32_t base = 0;
            uint32_t end = 0;
            AotModuleFn fn = nullptr;
        };
        std::vector<AotRange> aotRanges;
        AotMemory aotMemory{};
        uint64_t aotInstructions = 0;

        static uint8_t aotRead8(void *self, uint32_t a) { return static_cast<IopMemory *>(self)->read8(a); }
        static uint16_t aotRead16(void *self, uint32_t a) { return static_cast<IopMemory *>(self)->read16(a); }
        static uint32_t aotRead32(void *self, uint32_t a) { return static_cast<IopMemory *>(self)->read32(a); }
        static void aotWrite8(void *self, uint32_t a, uint8_t v) { static_cast<IopMemory *>(self)->write8(a, v); }
        static void aotWrite16(void *self, uint32_t a, uint16_t v) { static_cast<IopMemory *>(self)->write16(a, v); }
        static void aotWrite32(void *self, uint32_t a, uint32_t v) { static_cast<IopMemory *>(self)->write32(a, v); }

        static bool aotEnabled()
        {
            static const bool enabled = [] { const char *e = std::getenv("PS2X_IOP_AOT"); return !(e && e[0] == '0'); }();
            return enabled;
        }

        // Runs native code for cpu.pc when it lies in a recompiled module. Returns executed instructions (0 = not run).
        uint32_t runAot(CpuState &cpu)
        {
            if (aotRanges.empty() || cpu.branchPending)
                return 0u;
            const uint32_t pc = cpu.pc;
            const AotRange *range = nullptr;
            for (const AotRange &r : aotRanges)
                if (pc >= r.base && pc < r.end)
                {
                    range = &r;
                    break;
                }
            if (!range)
                return 0u;
            if (!aotMemory.self)
            {
                aotMemory.self = &memory;
                aotMemory.ram = memory.ram().data();
                aotMemory.read8 = aotRead8;
                aotMemory.read16 = aotRead16;
                aotMemory.read32 = aotRead32;
                aotMemory.write8 = aotWrite8;
                aotMemory.write16 = aotWrite16;
                aotMemory.write32 = aotWrite32;
            }
            AotState state;
            std::memcpy(state.gpr, cpu.gpr.data(), sizeof(state.gpr));
            state.hi = cpu.hi;
            state.lo = cpu.lo;
            state.pc = pc;
            state.pendingLoad = cpu.pendingLoad;
            state.pendingLoadReg = cpu.pendingLoadReg;
            state.pendingLoadValue = cpu.pendingLoadValue;
            state.branchPending = false;
            state.branchTarget = 0u;
            const uint32_t executed = range->fn(state, aotMemory, range->base, 256u);
            if (executed == 0u)
                return 0u;
            std::memcpy(cpu.gpr.data(), state.gpr, sizeof(state.gpr));
            cpu.gpr[0] = 0u;
            cpu.hi = state.hi;
            cpu.lo = state.lo;
            cpu.pc = state.pc;
            cpu.pendingLoad = state.pendingLoad;
            cpu.pendingLoadReg = state.pendingLoadReg;
            cpu.pendingLoadValue = state.pendingLoadValue;
            cpu.branchPending = state.branchPending;
            cpu.branchTarget = state.branchTarget;
            cpu.exception = false;
            aotInstructions += executed;
            return executed;
        }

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
            uint32_t argument2 = 0u; // a1 (SIF command handlers: packet, data)
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              // Preserve the cycle-clocked mixer by default; the upstream mixer uses IopHost::audioOutput.
              memory(std::getenv("PS2X_IOP_UPSTREAM_SPU2") == nullptr),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              dmacman(memory),
              timrman(),
              ioman(host, memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            reset();
        }

        void reset()
        {
            memory.reset();
            attachMemoryCard();
            kernel.reset();
            modules.clear();
            imports.reset();
            rpc.reset();
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            earliestDmaInterrupt = UINT64_MAX;
            pendingGuestCallbacks.clear();
            nextModuleId = 1;
            totalCycles = 0;
            memory.setCycleSource(&totalCycles);
            spu2Cycle = 0;
            spu2Output.clear();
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

        void attachMemoryCard()
        {
            // Slot 1 is a raw card image next to the folder the HLE memory card services use.
            const std::string root = host.hostPath(HostPathKind::MemoryCardRoot);
            if (root.empty())
                return;
            (void)memory.attachMemoryCard(0, root + ".ps2");
        }

        void schedulePendingDma()
        {
            if (!memory.hasDmaStart())
                return;
            while (const auto dma = memory.takeDmaStart())
            {
                pendingDmaInterrupts[dma->irq] = totalCycles + dma->delayCycles;
                earliestDmaInterrupt = std::min(earliestDmaInterrupt, totalCycles + dma->delayCycles);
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
            // PS2X_IOP_IMPORT_TRACE=1 logs every IOP import that reaches the runtime (library, ordinal, a0-a3, ra);
            // PS2X_IOP_IMPORT_TRACE=<lib>[,<lib>...] limits it to those libraries.
            static const char *importTrace = std::getenv("PS2X_IOP_IMPORT_TRACE");
            const auto traceLibrary = [&]
            {
                const std::string_view list(importTrace);
                if (list == "1")
                    return true;
                for (size_t start = 0; start <= list.size();)
                {
                    const size_t end = std::min(list.find(',', start), list.size());
                    if (iequals(list.substr(start, end - start), call.library))
                        return true;
                    start = end + 1u;
                }
                return false;
            };
            if (importTrace && *importTrace && traceLibrary())
            {
                static uint64_t traced = 0u;
                if (++traced <= 2000000u)
                    std::cerr << "[iop-import] " << call.library << ":" << call.ordinal << std::hex << " a0=0x" << cpu.gpr[4]
                              << " a1=0x" << cpu.gpr[5] << " a2=0x" << cpu.gpr[6] << " a3=0x" << cpu.gpr[7] << " ra=0x"
                              << cpu.gpr[31] << std::dec << " cycle=" << totalCycles << std::endl;
            }

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            const bool blockingCdSync = iequals(call.library, "cdvdman") && call.ordinal == 11u && cpu.gpr[4] == 0u;
            if (iequals(call.library, "cdvdman") && cdvd.dispatchImport(call.ordinal, cpu))
            {
                // Reads complete instantly here, but drivers poll a busy channel: CDSTREAM's request loop
                // (GTA LCS 0x18F788) resends until the channel reports busy, so with no drive time it re-reads the
                // same block forever. A blocking sceCdSync after reads holds the thread for DVD-like time
                // (2 ms + 0.15 ms/sector). PS2X_IOP_CD_INSTANT=1 restores instant reads.
                if (blockingCdSync)
                {
                    static const bool instant = [] { const char *e = std::getenv("PS2X_IOP_CD_INSTANT"); return e && *e == '1'; }();
                    const uint32_t sectors = cdvd.takePendingReadSectors();
                    if (sectors != 0u && !instant)
                    {
                        constexpr uint64_t kIopHz = 36'864'000ull;
                        const uint64_t us = 2000ull + 150ull * sectors;
                        kernel.delayCurrentUntil(totalCycles + us * kIopHz / 1'000'000ull, cpu);
                    }
                }
                if (const auto callback = cdvd.takeCompletionCallback())
                {
                    // A read's completion callback also comes after drive time: CDSTREAM (GTA LCS) waits on it and
                    // reads again, so with a 128-cycle completion it kept the IOP at ~100% and starved the threads
                    // that answer the EE (the game sat on the loading screen).
                    uint64_t delay = kCdvdCompletionCycles;
                    static const bool instantCb = [] { const char *e = std::getenv("PS2X_IOP_CD_INSTANT"); return e && *e == '1'; }();
                    if (call.ordinal == 6u && !instantCb)
                        delay = (2000ull + 150ull * cpu.gpr[5]) * 36'864'000ull / 1'000'000ull;
                    pendingGuestCallbacks.emplace(
                        totalCycles + delay,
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

            static const bool noAlarms = std::getenv("PS2X_IOP_NO_ALARMS") != nullptr; // TEMP bisect
            if (!noAlarms && (iequals(call.library, "thbase") || iequals(call.library, "threadman")) && call.ordinal >= 35u &&
                call.ordinal <= 38u)
            {
                const uint32_t clock = cpu.gpr[4];
                // thbase 35 SetAlarm, 36 iSetAlarm (clock*, handler, arg), 37 CancelAlarm, 38 iCancelAlarm (handler, arg)
                const bool set = call.ordinal == 35u || call.ordinal == 36u;
                const uint32_t lo = set ? memory.read32(clock) : 0u;
                const uint32_t hi = set ? memory.read32(clock + 4u) : 0u;
                if (timrman.dispatchAlarmImport(call.ordinal, cpu, totalCycles, lo, hi))
                    return ImportDisposition::Handled;
            }
            if (interruptDepth != 0u && blocksInInterrupt(call.library, call.ordinal))
            {
                static unsigned illegalLogs = 0u;
                if (illegalLogs++ < 16u)
                    std::cerr << "[iop-intr] blocking " << call.library << ":" << call.ordinal << " from interrupt context ra=0x"
                              << std::hex << cpu.gpr[31] << std::dec << " -> KE_ILLEGAL_CONTEXT" << std::endl;
                cpu.gpr[2] = static_cast<uint32_t>(-100); // KE_ILLEGAL_CONTEXT
                return ImportDisposition::Handled;
            }
            if (interruptDepth == 0u && !kernel.inThread() && callDepth > 0u)
                waitOutsideThread(call.library, call.ordinal, cpu);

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
            if (iequals(call.library, "thmsgbx"))
            {
                return kernel.dispatchMailboxImport(call.ordinal, cpu)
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
                case 6: // SecrAuthCard(port, slot, cnum)
                    // Without the ROM's MagicGate keys the handshake cannot be replayed; the emulated
                    // card is genuine by construction, so report it authenticated as the BIOS would.
                    setV0(1);
                    return ImportDisposition::Handled;
                case 7: // SecrResetAuthCard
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
            if (iequals(call.library, "sifman") && call.ordinal == 32u)
            {
                // sceSifSetDmaIntr(transfers, count, callback, argument): the copy is sceSifSetDma's,
                // and completion runs the callback as the SIF0 DMA interrupt would.
                const uint32_t callback = cpu.gpr[6];
                const uint32_t argument = cpu.gpr[7];
                (void)rpc.dispatchSifManImport(7u, cpu);
                if (cpu.gpr[2] != 0u && callback != 0u)
                {
                    pendingGuestCallbacks.emplace(totalCycles + kSifDmaCompletionCycles,
                                                  ScheduledGuestCallback{callback, cpu.gpr[28], argument});
                }
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "sifman"))
            {
                if (!rpc.dispatchSifManImport(call.ordinal, cpu))
                    return ImportDisposition::Missing;
                if (const auto callback = rpc.takeDmaCallback())
                    pendingGuestCallbacks.emplace(totalCycles + kSifDmaCompletionCycles,
                                                  ScheduledGuestCallback{callback->function, callback->gp, callback->argument});
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman") && dmacman.dispatchImport(call.ordinal, cpu))
            {
                // A started channel (SIO2, SPU) queues its completion here, before the caller resumes.
                schedulePendingDma();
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

            // Import stubs are 'jr ra' followed by the ordinal; skip the registry for every other instruction.
            constexpr uint32_t kJrRa = 0x03E00008u;
            if (memory.read32(cpu.pc) == kJrRa)
            {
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
            }

            if (const uint32_t executed = runAot(cpu))
            {
                schedulePendingDma();
                totalInstructions += executed;
                totalCycles += executed;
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
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                if (!step(cpu))
                    break;
                if (!servicingDmaInterrupts && totalCycles >= earliestDmaInterrupt)
                    servicePendingDmaInterrupts();
                if (!servicingDmaInterrupts && intrman.hasDeliverableLatched())
                    serviceLatchedInterrupts();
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
            const InterruptScope interrupt(interruptDepth);
            if (servicingDmaInterrupts || pendingDmaInterrupts.empty())
                return;

            servicingDmaInterrupts = true;

            std::vector<int> completed;
            earliestDmaInterrupt = UINT64_MAX;
            for (auto it = pendingDmaInterrupts.begin(); it != pendingDmaInterrupts.end();)
            {
                if (it->second > totalCycles)
                {
                    earliestDmaInterrupt = std::min(earliestDmaInterrupt, it->second);
                    ++it;
                    continue;
                }
                completed.push_back(it->first);
                it = pendingDmaInterrupts.erase(it);
            }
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

        void serviceLatchedInterrupts()
        {
            const InterruptScope interrupt(interruptDepth);
            if (servicingDmaInterrupts)
                return;
            servicingDmaInterrupts = true;
            try
            {
                intrman.serviceLatched(*this);
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }

        void servicePendingGuestCallbacks()
        {
            const InterruptScope interrupt(interruptDepth);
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
                                           callback.argument2,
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

        void runCycles(uint64_t cycles) noexcept
        {
            try
            {
                const uint64_t target = totalCycles + cycles;
                memory.setSpuCycleSource(&totalCycles);
                while (totalCycles < target)
                {
                    if (!memory.usesCycleSpu2())
                        advanceSpu2();
                    {
                        const InterruptScope interrupt(interruptDepth);
                        if (memory.takeSpu2Irq())
                            (void)intrman.dispatchInterrupt(9, *this); // SPU2 IRQ (IRQA hit)
                        servicePendingDmaInterrupts();
                        if (intrman.hasDeliverableLatched())
                            serviceLatchedInterrupts();
                        servicePendingGuestCallbacks();
                        timrman.serviceDue(totalCycles, *this);
                    }
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                    {
                        uint64_t nextWake = kernel.nextWakeCycle(target);
                        for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                            nextWake = std::min(nextWake, completionCycle);
                        if (!pendingGuestCallbacks.empty())
                            nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                        nextWake = timrman.nextEventCycle(nextWake);
                        // The SPU2 can raise its IRQ at any sample: idle in steps of 256 samples at most.
                        nextWake = std::min<uint64_t>(nextWake, totalCycles + 768u * 256u);
                        if (!memory.usesCycleSpu2())
                        // AutoDMA completions fall on SPU2 block boundaries; sleeping past them starves streams.
                        nextWake = std::min(nextWake, spu2Cycle + static_cast<uint64_t>(memory.spu2FramesUntilBlock()) * IopSpu2::kCyclesPerSample);
                        totalCycles = std::max(totalCycles + 1u, std::min(target, nextWake));
                        continue;
                    }
                    const uint64_t before = totalCycles;
                    runCpu(next->cpu, static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles)));
                    // PS2X_IOP_PCSAMPLE=<n>: every n-th timeslice, log which IOP thread ran and where it stopped
                    // (finds IOP threads that spin instead of waiting).
                    static const uint64_t pcSample = std::getenv("PS2X_IOP_PCSAMPLE") ? std::strtoull(std::getenv("PS2X_IOP_PCSAMPLE"), nullptr, 0) : 0u;
                    static uint64_t slices = 0u;
                    if (pcSample && ++slices % pcSample == 0u)
                        std::cerr << "[iop-pc] thread=" << next->id << std::hex << " entry=0x" << next->entry << " pc=0x" << next->cpu.pc
                                  << " ra=0x" << next->cpu.gpr[31] << " a0=0x" << next->cpu.gpr[4] << " v0=0x" << next->cpu.gpr[2]
                                  << std::dec << " cycle=" << totalCycles << std::endl;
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

        // RPC handlers run synchronously, outside any IOP thread, so a blocking wait cannot park them. The
        // real server thread would sleep while the rest of the IOP keeps running, so do exactly that here:
        // run other threads, timers and interrupts until the wait can be satisfied.
        void waitOutsideThread(std::string_view library, uint16_t ordinal, const CpuState &cpu)
        {
            constexpr uint64_t kSliceCycles = 2048u;
            constexpr uint64_t kGiveUpCycles = kIopClockHz; // a second of IOP time; then fall back to not blocking
            std::function<bool()> ready;
            uint64_t wakeCycle = 0u;
            if (iequals(library, "thevent") && ordinal == 10u) // WaitEventFlag
                ready = [&, id = static_cast<int>(cpu.gpr[4]), bits = cpu.gpr[5], mode = cpu.gpr[6]]()
                { return kernel.eventFlagReady(id, bits, mode); };
            else if (iequals(library, "thsemap") && ordinal == 8u) // WaitSema
                ready = [&, id = static_cast<int>(cpu.gpr[4])]()
                { return kernel.semaphoreReady(id); };
            else if ((iequals(library, "thbase") || iequals(library, "threadman")) && ordinal == 24u) // SleepThread
                ready = [&]()
                { return kernel.identityWakeupPending(); };
            else if ((iequals(library, "thbase") || iequals(library, "threadman")) && ordinal == 33u) // DelayThread
            {
                wakeCycle = totalCycles + (static_cast<uint64_t>(cpu.gpr[4]) * kIopClockHz + 999'999ull) / 1'000'000ull;
                ready = [&]()
                { return totalCycles >= wakeCycle; };
            }
            else
                return;

            // The waiting handler's instruction budget must not be spent by the code that runs meanwhile.
            const uint64_t instructionsBefore = totalInstructions;
            const uint64_t giveUp = totalCycles + kGiveUpCycles;
            while (!ready() && totalCycles < giveUp)
                runCycles(wakeCycle != 0u ? std::min(kSliceCycles, std::max<uint64_t>(wakeCycle - totalCycles, 1u)) : kSliceCycles);
            totalInstructions = instructionsBefore;
        }

        // The handler stands in for the server's own thread, which only gets the CPU once every ready
        // thread that outranks it has blocked. Running it at once lets a stop request tear down objects
        // a more urgent thread is still iterating (CRI's PSM thread then calls through a freed vtable).
        RpcResult handleRpc(const RpcRequest &request)
        {
            const int priority = rpc.serverPriority(request.sid);
            // The request arrives as a SIF interrupt, so a thread stopped inside CpuSuspendIntr also keeps the
            // server out until it re-enables interrupts, whatever its priority.
            const auto mustWait = [&]()
            { return kernel.hasCriticalSectionInProgress() || (priority >= 0 && kernel.hasReadyAtOrAbove(priority)); };
            constexpr uint64_t kSliceCycles = 2048u;
            const uint64_t giveUp = totalCycles + kIopClockHz; // a busy-looping thread must not hang the EE
            while (mustWait() && totalCycles < giveUp)
                runCycles(kSliceCycles);
            return rpc.handleRpc(request, *this);
        }

        void advanceSpu2()
        {
            constexpr size_t kFlushFrames = 512u;
            while (totalCycles - spu2Cycle >= IopSpu2::kCyclesPerSample)
            {
                const uint64_t due = (totalCycles - spu2Cycle) / IopSpu2::kCyclesPerSample;
                // Stop at each AutoDMA block so a completion IRQ can restart the stream before the next pull.
                const uint32_t frames = static_cast<uint32_t>(std::min<uint64_t>(due, memory.spu2FramesUntilBlock()));
                memory.mixSpu2(frames, spu2Output);
                spu2Cycle += static_cast<uint64_t>(frames) * IopSpu2::kCyclesPerSample;
                schedulePendingDma();
                servicePendingDmaInterrupts();
                if (spu2Output.size() >= kFlushFrames * 2u)
                {
                    host.audioOutput(spu2Output.data(), spu2Output.size() / 2u);
                    spu2Output.clear();
                }
            }
        }

        // Disc modules are loaded from anonymous buffers; their export table names what they are.
        std::string exportedLibraryName(const Module &module) const
        {
            constexpr uint32_t kExportMagic = 0x41C00000u;
            for (uint32_t address = module.base; address + 20u <= module.base + module.size; address += 4u)
            {
                if (memory.read32(address) != kExportMagic)
                    continue;
                std::string name;
                for (uint32_t i = 0; i < 8u; ++i)
                {
                    const char c = static_cast<char>(memory.read8(address + 12u + i));
                    if (c == '\0')
                        break;
                    name.push_back(c);
                }
                return name;
            }
            return {};
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory);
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
            imports.forgetDecodedStubs();

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;
            if (aotEnabled())
            {
                const uint64_t hash = aotImageHash(image.data(), static_cast<uint32_t>(image.size()));
                module.aot = findAotModule(hash, static_cast<uint32_t>(image.size()));
                // PS2X_IOP_AOT_ONLY / PS2X_IOP_AOT_SKIP: comma lists of module name parts (bisecting).
                auto listed = [&](const char *var) {
                    const char *e = std::getenv(var);
                    if (!e || !*e) return -1;
                    std::string list(e), upper = module.name;
                    for (char &c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    size_t start = 0;
                    while (start <= list.size()) {
                        size_t comma = list.find(',', start);
                        std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                        for (char &c : item) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                        if (!item.empty() && upper.find(item) != std::string::npos) return 1;
                        if (comma == std::string::npos) break;
                        start = comma + 1;
                    }
                    return 0;
                };
                if (listed("PS2X_IOP_AOT_ONLY") == 0 || listed("PS2X_IOP_AOT_SKIP") == 1)
                    module.aot = nullptr;
                std::ostringstream aotLog;
                aotLog << "[IOP] AOT " << module.name << " hash=0x" << std::hex << hash << " size=0x" << image.size()
                       << (module.aot ? " native" : " interpreted");
                log(LogLevel::Info, aotLog.str());
                // PS2X_IOP_AOT_DUMP=<dir>: save every interpreted IRX image for tools/irx_aot.py
                if (!module.aot)
                    if (const char *dir = std::getenv("PS2X_IOP_AOT_DUMP"); dir && *dir)
                    {
                        std::ostringstream file;
                        std::string base = module.name;
                        for (char &c : base)
                            if (c == ';' || c == ':' || c == '\\' || c == '/') c = '_';
                        file << dir << "/" << base << "-" << std::hex << hash << ".irx";
                        if (FILE *f = std::fopen(file.str().c_str(), "wb"))
                        {
                            std::fwrite(image.data(), 1, image.size(), f);
                            std::fclose(f);
                        }
                    }
                if (module.aot)
                    aotRanges.push_back({module.base, module.base + module.aot->codeSize, module.aot->fn});
            }

            module.reserved = loaded.reserved;

            // Module entries take (argc, argv); drivers such as CRI ADX read their configuration
            // ("spucore=1", thread priorities) from argv and silently fall back to defaults otherwise.
            const std::span<const uint8_t> rawArguments(static_cast<const uint8_t *>(arguments),
                                                        arguments ? argumentSize : 0u);
            uint32_t argc = 0u;
            const size_t argvBytes = IopModuleLoader::buildStartArguments(module.name, rawArguments, 0u, argc).size();
            uint32_t args = allocate(static_cast<uint32_t>(argvBytes), 16u);
            if (args)
            {
                const std::vector<uint8_t> argv = IopModuleLoader::buildStartArguments(module.name, rawArguments, args, argc);
                writeRam(args, argv.data(), argv.size());
            }
            else
            {
                argc = 0u;
            }
            const uint32_t startResult = callFunction(module.entry, argc, args, 0u, 0u, module.gp);
            module.resident = startResult == 0u || startResult == 2u;
            // A resident module may keep its argv pointers (option strings parsed later): free the block only when
            // the module unloaded itself.
            if (args && !module.resident)
                freeAllocation(args);
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " start=" << std::dec << result.startResult;
            if (const std::string library = exportedLibraryName(modules[result.moduleId]); !library.empty())
                out << " exports=" << library;
            if (argc > 1u)
            {
                out << " args=\"";
                for (const uint8_t c : rawArguments)
                    out << (c == 0u ? ' ' : static_cast<char>(c));
                out << '"';
            }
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
            // sceSifLoadModuleBuffer takes an IOP address the EE filled with sceSifSetDma;
            // EE memory remains a fallback for hosts that stage the image there.
            if (!IopModuleLoader::readElfFromIopRam(memory, guestAddress, image) &&
                !IopModuleLoader::readElfFromGuest(host, guestAddress, image))
            {
                std::ostringstream out;
                out << "[IOP] no ELF image at buffer 0x" << std::hex << guestAddress << " in IOP or EE memory";
                log(LogLevel::Warning, out.str());
                return {true, -1, -1};
            }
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
            std::erase_if(aotRanges, [&](const AotRange &r) { return r.base == it->second.base; });
            if (it->second.reserved)
                (void)memory.freeAllocation(it->second.base);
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
        IopDmacman dmacman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::map<int, uint64_t> pendingDmaInterrupts;
        // Never later than the earliest entry above, so the per-instruction check can skip the map walk.
        uint64_t earliestDmaInterrupt = UINT64_MAX;
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        uint32_t nextModuleId = 1;
        uint64_t totalCycles = 0;
        uint64_t spu2Cycle = 0;
        std::vector<int16_t> spu2Output;
        uint64_t totalInstructions = 0;
        uint64_t eeCycleCarry = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        uint32_t callDepth = 0u;
        // Interrupt context (QueryIntrContext): handlers, alarms, SIF command handlers and completion callbacks run
        // outside every IOP thread. Kernel calls that block the current thread are illegal there; letting them through
        // would park whichever thread ran last with the handler's state. LIBSD and others ask QueryIntrContext to pick
        // the interrupt-safe path.
        uint32_t interruptDepth = 0u;
        struct InterruptScope
        {
            uint32_t &depth;
            explicit InterruptScope(uint32_t &d) : depth(d) { ++depth; }
            ~InterruptScope() { --depth; }
        };
        bool inInterruptContext() const override { return interruptDepth != 0u; }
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

    int32_t IopEmulator::findModuleByAddress(uint32_t address) const noexcept
    {
        const uint32_t phys = address & 0x1FFFFFFFu;
        for (const auto &[id, module] : m_impl->modules)
        {
            if (phys >= module.base && phys - module.base < module.size)
                return id;
        }
        return -1;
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
        return m_impl->handleRpc(request);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer);
    }

    bool IopEmulator::receiveSifCommand(uint32_t commandId, const void *packet, size_t size)
    {
        const auto call = m_impl->rpc.receiveEeCommand(commandId, packet, size);
        if (!call)
            return commandId == 0x80000001u;
        // The command interrupt runs the handler(packet, data) shortly after the DMA, outside any IOP thread.
        m_impl->pendingGuestCallbacks.emplace(m_impl->totalCycles + 64u,
                                              Impl::ScheduledGuestCallback{call->function, call->gp, call->packet, call->data});
        return true;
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
