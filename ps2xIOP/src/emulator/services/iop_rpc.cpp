#include <cstdlib>
#include "iop_rpc.h"

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <vector>
#include <iostream>

namespace ps2x::iop::detail
{
    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept
        : m_host(host), m_memory(memory), m_kernel(kernel)
    {
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_nextDmaId = 1u;
        m_sifInitialized = false;
        m_commandHandlers.clear();
        m_sregs = {};
        m_commandBuffers = 0u;
        m_nextCommandBuffer = 0u;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 7:  // sceSifSetDma
        case 32: // sceSifSetDmaIntr(transfers, count, handler, argument): handler runs when the DMA completes
        {
            constexpr uint32_t kDescriptorSize = 16u;
            constexpr uint32_t kMaxDescriptors = 32u;
            const uint32_t descriptorAddress = cpu.gpr[4];
            const uint32_t descriptorCount = cpu.gpr[5];
            if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            {
                setV0(0u);
                return true;
            }

            struct PendingTransfer
            {
                uint32_t source = 0u;
                uint32_t destination = 0u;
                uint32_t size = 0u;
            };

            std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
            const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
            if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            {
                setV0(0u);
                return true;
            }

            std::array<PendingTransfer, kMaxDescriptors> pending{};
            uint32_t pendingCount = 0u;
            uint32_t largestTransfer = 0u;
            for (uint32_t i = 0u; i < descriptorCount; ++i)
            {
                const uint32_t source = descriptorWords[i * 4u + 0u];
                const uint32_t destination = descriptorWords[i * 4u + 1u];
                const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
                if (signedSize <= 0)
                    continue;

                const uint32_t size = static_cast<uint32_t>(signedSize);
                static unsigned dmaProbe = 0;
                if (++dmaProbe <= 32u)
                    std::cerr << "[ff-iop-dma] src=0x" << std::hex << source
                              << " dst=0x" << destination << std::dec << " size=" << size << std::endl;
                if (!m_memory.ownsRamRange(source, size))
                {
                    setV0(0u);
                    return true;
                }
                pending[pendingCount++] = {source, destination, size};
                largestTransfer = std::max(largestTransfer, size);
            }

            // IOP-side sceSifSetDma sends IOP RAM to the EE. Validate all EE
            // destinations before committing any write so a bad chain cannot
            // partially update guest memory, but maybe we could skip this check if we trust the EE-side SIF driver to validate the chain ?!
            // TODO check later
            std::vector<uint8_t> scratch(largestTransfer);
            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_host.readGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if ((transfer.destination & 0x1FFFFFFFu) >= 0x1F00000u)
                {
                    static unsigned stackDma = 0;
                    if (++stackDma <= 64u)
                        std::cerr << "[iop-dma:high] dst=0x" << std::hex << transfer.destination << " size=0x" << transfer.size
                                  << " src=0x" << transfer.source << std::dec << std::endl;
                }
                if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) || !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            if (ordinal == 32u && cpu.gpr[6] != 0u)
                m_dmaCallback = DmaCallback{cpu.gpr[6], cpu.gpr[7], cpu.gpr[28]};
            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            {
                m_nextDmaId = 1u;
            }
            setV0(dmaId);
            return true;
        }
        case 8: // sceSifDmaStat
            setV0(0xFFFFFFFFu);
            return true;
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        default:
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu)
    {
        if (ordinal == 15 || ordinal == 16)
        {
            static unsigned reverseProbe = 0;
            if (++reverseProbe <= (([] { static const bool on = std::getenv("PS2X_IOP_TRACE") != nullptr; return on; }() ? 1000000u : 16u)))
                std::cerr << "[ff-iop-rpc-out] ordinal=" << ordinal << " a0=0x" << std::hex
                          << cpu.gpr[4] << " a1=0x" << cpu.gpr[5] << " a2=0x" << cpu.gpr[6]
                          << std::dec << std::endl;
        }
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 6: // sceSifGetSreg
            setV0(m_sregs[cpu.gpr[4] & 31u]);
            return true;
        case 7: // sceSifSetSreg: returns the previous value
            setV0(m_sregs[cpu.gpr[4] & 31u]);
            m_sregs[cpu.gpr[4] & 31u] = cpu.gpr[5];
            return true;
        case 10: // sceSifAddCmdHandler(cid, handler, data)
            m_commandHandlers[cpu.gpr[4]] = {cpu.gpr[5], cpu.gpr[6], cpu.gpr[28]};
            setV0(0u);
            return true;
        case 11: // sceSifRemoveCmdHandler
            m_commandHandlers.erase(cpu.gpr[4]);
            setV0(0u);
            return true;
        case 4: // InitCmd
        case 5:
        case 8:
        case 9:
        case 14: // InitRpc
            setV0(0);
            return true;
        case 15: // Bind an IOP client to a registered EE server.
            m_memory.write32(cpu.gpr[4] + 36u, m_host.canBindEeRpc(cpu.gpr[5]) ? cpu.gpr[5] : 0u);
            setV0(0u);
            return true;
        case 16: // IOP -> EE RPC; completion resumes the blocked IOP thread.
        {
            const uint32_t size = m_memory.read32(cpu.gpr[29] + 16u);
            const uint32_t receiveSize = m_memory.read32(cpu.gpr[29] + 24u);
            const uint32_t sid = m_memory.read32(cpu.gpr[4] + 36u);
            static uint32_t reverseCallLogs = 0;
            if (reverseCallLogs++ < (([] { static const bool on = std::getenv("PS2X_IOP_TRACE") != nullptr; return on; }() ? 1000000u : 32u)))
                std::cerr << "[ff-iop-rpc-call] sid=0x" << std::hex << sid
                      << " src=0x" << cpu.gpr[7] << " recv=0x" << m_memory.read32(cpu.gpr[29] + 20u)
                      << std::dec << " size=" << size << " rsize=" << receiveSize << std::endl;
            const uint32_t receive = m_memory.read32(cpu.gpr[29] + 20u);
            if (size > 0x10000u || receiveSize > 0x10000u || !m_memory.ownsRamRange(cpu.gpr[7], size) ||
                (receiveSize && !m_memory.ownsRamRange(receive, receiveSize)))
            { setV0(0xFFFFFFFFu); return true; }
            const int waiter = m_kernel.beginExternalWait(cpu);
            if (!waiter) { setV0(0xFFFFFFFFu); return true; }
            const bool queued = m_host.callEeRpc(sid, cpu.gpr[5], m_memory.ram().data() + IopMemory::physicalAddress(cpu.gpr[7]), size,
                receiveSize, [this, receive, receiveSize, waiter](const void *reply, uint32_t bytes)
                {
                    const bool valid = bytes == receiveSize && (!bytes || (reply && m_memory.writeRam(receive, reply, bytes)));
                    m_kernel.completeExternalWait(waiter, valid ? 0u : 0xFFFFFFFFu);
                });
            if (!queued) m_kernel.completeExternalWait(waiter, 0xFFFFFFFFu);
            setV0(queued ? 0u : 0xFFFFFFFFu);
            return true;
        }
        case 12: // sceSifSendCmd
        case 13: // isceSifSendCmd
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !m_memory.ownsRamRange(packetAddress, packetSize))
            {
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                if (extraSource == 0u || extraDestination == 0u ||
                    !m_memory.ownsRamRange(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            server.thread = m_kernel.currentThreadId();
            server.priority = m_kernel.currentPriority();
            m_servers[server.sid] = server;
            if (server.serverData != 0u)
            {
                m_memory.write32(server.serverData + 0x20u, server.sid);
                m_memory.write32(server.serverData + 0x28u, server.function);
                m_memory.write32(server.serverData + 0x2Cu, server.buffer);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            setV0(cpu.gpr[4]);
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
            m_kernel.sleepCurrent(cpu);
            setV0(0);
            return true;
        case 23: // sceSifGetOtherData(receiveData, eeSource, iopDestination, size, mode)
        {
            // Servers pull large payloads (e.g. memory card writes) straight from EE memory.
            const uint32_t source = cpu.gpr[5];
            const uint32_t destination = cpu.gpr[6];
            const int32_t size = static_cast<int32_t>(cpu.gpr[7]);
            if (size > 0)
            {
                std::vector<uint8_t> payload(static_cast<size_t>(size));
                if (!m_host.readGuest(source, payload.data(), payload.size()) ||
                    !m_memory.writeRam(destination, payload.data(), payload.size()))
                {
                    setV0(static_cast<uint32_t>(-1));
                    return true;
                }
            }
            setV0(0);
            return true;
        }
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
        case 28:
        case 29:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        RpcResult result{};
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        RpcServer &server = serverIt->second;
        if (request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        struct IdentityGuard
        {
            IopKernel &kernel;
            int previous;
            ~IdentityGuard() { (void)kernel.setIdentityThread(previous); }
        } identity{m_kernel, m_kernel.setIdentityThread(server.thread)};
        uint32_t returnPointer = executor.executeGuestFunction(server.function,
                                                               request.function,
                                                               server.buffer,
                                                               request.send.size,
                                                               0u,
                                                               server.gp);
        if (returnPointer == 0u)
            returnPointer = server.buffer;
        if ((request.receive.address & 0x1FFFFFFFu) >= 0x1F00000u && request.receive.size != 0u)
        {
            static unsigned stackReceive = 0;
            if (++stackReceive <= 64u)
                std::cerr << "[iop-rpc:high-recv] sid=0x" << std::hex << request.sid << " recv=0x" << request.receive.address
                          << " size=0x" << request.receive.size << std::dec << std::endl;
        }
        if (request.receive.address != 0u && request.receive.size != 0u && returnPointer != 0u)
        {
            const uint32_t physical = IopMemory::physicalAddress(returnPointer);
            if (physical < IopMemory::RamSize)
            {
                const uint32_t copySize = std::min<uint32_t>(request.receive.size, IopMemory::RamSize - physical);
                (void)m_host.writeGuest(request.receive.address, m_memory.ram().data() + physical, copySize);
                if (copySize < request.receive.size)
                    (void)m_host.zeroGuest(request.receive.address + copySize, request.receive.size - copySize);
            }
        }

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    std::optional<IopRpcBridge::CommandCall> IopRpcBridge::receiveEeCommand(uint32_t commandId, const void *packet, size_t size)
    {
        constexpr size_t kMaxPacket = 128u;
        constexpr uint32_t kRing = 32u;
        if (!packet || size < 16u || size > kMaxPacket)
            return std::nullopt;
        const auto *words = static_cast<const uint32_t *>(packet);
        if (commandId == 0x80000001u) // SIF_CMD_SET_SREG {header, index, value}
        {
            if (size >= 24u)
                m_sregs[words[4] & 31u] = words[5];
            return std::nullopt;
        }
        const auto handler = m_commandHandlers.find(commandId);
        if (handler == m_commandHandlers.end() || handler->second.function == 0u)
            return std::nullopt;
        if (m_commandBuffers == 0u)
        {
            m_commandBuffers = m_memory.allocate(kMaxPacket * kRing, 16u);
            if (m_commandBuffers == 0u)
                return std::nullopt;
        }
        const uint32_t address = m_commandBuffers + kMaxPacket * (m_nextCommandBuffer++ % kRing);
        if (!m_memory.writeRam(address, packet, size))
            return std::nullopt;
        return CommandCall{handler->second.function, handler->second.gp, address, handler->second.data};
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer)
    {
        // The EE SIF transport owns the actual directional memory movement.
        // Services still receive both phases through IopSubsystem, but mirroring
        // IOP bytes through an equal-numbered EE address would alias two distinct
        // PS2 address spaces and can overwrite live game data.
        (void)transfer;
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            const uint32_t function = IopMemory::physicalAddress(server->second.function);
            if (function >= base && function < base + size)
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    int IopRpcBridge::serverPriority(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() ? server->second.priority : -1;
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.function != 0u;
    }
}
