#pragma once

#include <optional>

#include "ps2x/iop/iop_types.h"

#include <cstddef>
#include <array>
#include <cstdint>
#include <unordered_map>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopMemory;

    class IopGuestExecutor
    {
    public:
        virtual ~IopGuestExecutor() = default;

        [[nodiscard]] virtual uint32_t executeGuestFunction(uint32_t address,
                                                            uint32_t a0,
                                                            uint32_t a1,
                                                            uint32_t a2,
                                                            uint32_t a3,
                                                            uint32_t gp) = 0;
        [[nodiscard]] virtual uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                                      uint32_t a0,
                                                                      uint32_t a1,
                                                                      uint32_t a2,
                                                                      uint32_t a3,
                                                                      uint32_t gp,
                                                                      uint32_t instructionBudget)
        {
            return executeGuestFunction(address, a0, a1, a2, a3, gp);
        }
        // True while an interrupt handler, alarm, SIF command handler or completion callback runs (QueryIntrContext).
        [[nodiscard]] virtual bool inInterruptContext() const { return false; }
    };

    class IopRpcBridge
    {
    public:
        IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept;

        void reset();
        [[nodiscard]] bool dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request, IopGuestExecutor &executor);
        void onSifTransfer(const SifTransfer &transfer);
        void removeServersInRange(uint32_t base, uint32_t size);

        [[nodiscard]] bool hasServer(uint32_t sid) const noexcept;
        // Priority of the thread that registered the server, or -1 if it was registered outside a thread.
        [[nodiscard]] int serverPriority(uint32_t sid) const noexcept;
        [[nodiscard]] size_t serverCount() const noexcept { return m_servers.size(); }
        // EE -> IOP SIF command: SET_SREG updates the IOP software registers; other ids go to the handler an IRX
        // registered with sceSifAddCmdHandler. Returns the handler call to run (packet copied to IOP RAM), if any.
        struct CommandCall { uint32_t function = 0u; uint32_t gp = 0u; uint32_t packet = 0u; uint32_t data = 0u; };
        [[nodiscard]] std::optional<CommandCall> receiveEeCommand(uint32_t commandId, const void *packet, size_t size);

    private:
        struct RpcServer
        {
            uint32_t sid = 0;
            uint32_t serverData = 0;
            uint32_t function = 0;
            uint32_t gp = 0;
            uint32_t buffer = 0;
            uint32_t callback = 0;
            uint32_t callbackBuffer = 0;
            uint32_t queue = 0;
            int thread = 0; // registering thread: the handler runs as this thread
            int priority = -1;
        };

        IopHost &m_host;
        IopMemory &m_memory;
        IopKernel &m_kernel;
        std::unordered_map<uint32_t, RpcServer> m_servers;
        uint32_t m_nextDmaId = 1u;
        struct DmaCallback { uint32_t function = 0u; uint32_t argument = 0u; uint32_t gp = 0u; };
        std::optional<DmaCallback> m_dmaCallback; // sceSifSetDmaIntr completion handler, run as an interrupt
    public:
        [[nodiscard]] std::optional<DmaCallback> takeDmaCallback() noexcept { auto c = m_dmaCallback; m_dmaCallback.reset(); return c; }
    private:
        bool m_sifInitialized = false;
        struct CommandHandler { uint32_t function = 0u; uint32_t data = 0u; uint32_t gp = 0u; };
        std::unordered_map<uint32_t, CommandHandler> m_commandHandlers;
        std::array<uint32_t, 32> m_sregs{};
        uint32_t m_commandBuffers = 0u; // IOP RAM ring for incoming command packets
        uint32_t m_nextCommandBuffer = 0u;
    };
}
