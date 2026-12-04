#include <vector>
#include <algorithm>
#include "iop_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kDmaSpu0Chcr = 0x1F8010C8u;
        constexpr uint32_t kDmaSpu1Chcr = 0x1F801508u;
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr int kDmaSpu0Irq = 0x24;
        constexpr int kDmaSpu1Irq = 0x28;
        constexpr uint32_t kDmaSio2InChcr = 0x1F801548u;
        constexpr uint32_t kDmaSio2OutChcr = 0x1F801558u;
        constexpr int kDmaSio2InIrq = 0x2C;
        constexpr int kDmaSio2OutIrq = 0x2D;
        constexpr uint64_t kSio2TransferCycles = 64u;

        // OHCI USB host controller (IOP 0x1F801600): enough for USBD to initialize a controller with no device
        // attached, as on a PS2 with nothing in its USB ports. Without it the reset handshake times out and USBD,
        // with every USB class driver after it, unloads (Gran Turismo 4 then waits forever on USB storage).
        constexpr uint32_t kOhciRevision = 0x1F801600u;
        constexpr uint32_t kOhciCommandStatus = 0x1F801608u;
        constexpr uint32_t kOhciInterruptStatus = 0x1F80160Cu;
        constexpr uint32_t kOhciRhDescriptorA = 0x1F801648u;
        constexpr uint32_t kOhciRhStatus = 0x1F801650u;
        constexpr uint32_t kOhciRhPort1 = 0x1F801654u;
        constexpr uint32_t kOhciRhPort2 = 0x1F801658u;
        // Off unless PS2X_IOP_USB=1 (Gran Turismo 4 sets it): with a working USBD, The Sopranos loads its own USB
        // driver from memory and waits for a device that never comes.
        bool ohciEnabled()
        {
            static const bool enabled = [] { const char *v = std::getenv("PS2X_IOP_USB"); return v && *v == '1'; }();
            return enabled;
        }
        constexpr uint32_t kSpuRamSize = 2u * 1024u * 1024u;
        constexpr uint32_t kSpu2Core1 = 0x400u;
        bool spuModelEnabled()
        {
            static const bool enabled = std::getenv("PS2X_IOP_SPU_NAX_OFF") == nullptr && !CycleSpu2::enabled();
            return enabled;
        }
        int64_t nowNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory(bool useCycleSpu2)
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize), m_spu2(m_ram), m_useCycleSpu2(useCycleSpu2)
    {
        reset();
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        m_allocations.clear();
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_adma[0] = AdmaProgress{};
        m_adma[1] = AdmaProgress{};
        m_dmaStarts.clear();
        m_sio2.reset();
        m_spu2.reset();
        m_cycleSpu2 = CycleSpu2{};
        m_spuIrqLatch = 0u;
    }

    uint32_t IopMemory::physicalAddress(uint32_t address) noexcept
    {
        // The 2 MB of IOP RAM repeat up to 8 MB (games pass mirrored SIF DMA destinations such as 0x9C5D90).
        const uint32_t phys = address & 0x1FFFFFFFu;
        return phys < 0x800000u ? (phys & (RamSize - 1u)) : phys;
    }

    uint8_t IopMemory::read8Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
            return m_ram[phys];
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        if (phys == IopSio2::kDataOut)
            return m_sio2.readData();
        if (!m_useCycleSpu2 && IopSpu2::contains(phys))
            return static_cast<uint8_t>(m_spu2.read16(phys & ~1u) >> ((phys & 1u) * 8u));
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    void IopMemory::spu2Service() const
    {
        if (!m_useCycleSpu2)
            return;
        if (m_spuCycles)
            m_cycleSpu2.advanceTo(*m_spuCycles);
        if (m_cycleSpu2.takeIrq())
            m_spuIrqLatch = 1u; // the emulator dispatches INTC 9 (SPU2) through intrman
    }

    bool IopMemory::takeSpu2Irq()
    {
        spu2Service();
        const bool irq = m_spuIrqLatch != 0u;
        m_spuIrqLatch = 0u;
        return irq;
    }

    uint16_t IopMemory::read16Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((m_useCycleSpu2 && CycleSpu2::enabled()) && phys >= Spu2Base && phys < Spu2Base + 0x800u && !(phys & 1u))
        {
            spu2Service();
            uint16_t value;
            if (m_cycleSpu2.read16(phys - Spu2Base, value))
                return value;
        }
        if (!m_useCycleSpu2 && (phys & 1u) == 0u && IopSpu2::contains(phys))
            return m_spu2.read16(phys);
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if (!m_useCycleSpu2 && (phys & 3u) == 0u && IopSpu2::contains(phys))
            return m_spu2.read16(phys) | (static_cast<uint32_t>(m_spu2.read16(phys + 2u)) << 16u);
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8Slow(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
        {
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        if (phys == IopSio2::kDataIn)
        {
            m_sio2.writeData(value);
            return;
        }
        if (!m_useCycleSpu2 && IopSpu2::contains(phys))
        {
            const uint32_t shift = (phys & 1u) * 8u;
            const uint16_t current = m_spu2.read16(phys & ~1u);
            m_spu2.write16(phys & ~1u, static_cast<uint16_t>((current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift)));
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16Slow(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((m_useCycleSpu2 && CycleSpu2::enabled()) && phys >= Spu2Base && phys < Spu2Base + 0x800u && !(phys & 1u))
        {
            spu2Service();
            m_cycleSpu2.write16(phys - Spu2Base, value);
            spu2Service();
        }
        if (!m_useCycleSpu2 && (phys & 1u) == 0u && IopSpu2::contains(phys))
        {
            m_spu2.write16(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::write32Slow(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if (!m_useCycleSpu2 && (phys & 3u) == 0u && IopSpu2::contains(phys))
        {
            m_spu2.write16(phys, static_cast<uint16_t>(value));
            m_spu2.write16(phys + 2u, static_cast<uint16_t>(value >> 16u));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        // SPU2 DMA MADR (core 0 0x1F8010C0, core 1 0x1F801500) during an AutoDMA block: the real register walks
        // through the buffer as the SPU2 pulls 4-byte stereo samples at 48 kHz (192 IOP cycles per byte). LIBSD's
        // sceSdBlockTransStatus returns it, and movie players (GTA VCS) use it as their audio clock.
        static const bool admaInstantRead = std::getenv("PS2X_IOP_ADMA_INSTANT") != nullptr;
        if ((address == 0x1F8010C0u || address == 0x1F801500u) && m_cycles && !admaInstantRead)
        {
            const AdmaProgress &p = m_adma[address == 0x1F801500u ? 1 : 0];
            if (p.active)
            {
                const uint64_t elapsed = (*m_cycles > p.start ? *m_cycles - p.start : 0u) / 192u;
                return p.madr + (static_cast<uint32_t>(std::min<uint64_t>(elapsed, p.bytes)) & ~3u);
            }
        }
        if ((m_useCycleSpu2 && CycleSpu2::enabled()) && address >= Spu2Base && address < Spu2Base + 0x800u)
        {
            spu2Service();
            uint16_t lo = 0, hi = 0;
            const bool haveLo = m_cycleSpu2.read16(address - Spu2Base, lo);
            const bool haveHi = m_cycleSpu2.read16(address - Spu2Base + 2u, hi);
            if (haveLo || haveHi)
            {
                uint32_t raw = 0u;
                if (const auto it = m_hardware.find(address); it != m_hardware.end())
                    raw = it->second;
                return (haveLo ? lo : (raw & 0xFFFFu)) | (static_cast<uint32_t>(haveHi ? hi : (raw >> 16)) << 16);
            }
        }
        if ((m_useCycleSpu2 && spuModelEnabled()) && address >= Spu2Base && address < Spu2Base + 0x800u)
        {
            const uint32_t offset = (address - Spu2Base) & 0x3FFu;
            const int core = (address - Spu2Base) >= kSpu2Core1 ? 1 : 0;
            if (offset >= 0x1C0u && offset < 0x1C0u + 24u * 0xCu && (offset - 0x1C0u) % 0xCu == 8u)
            {
                const int voice = static_cast<int>((offset - 0x1C0u) / 0xCu);
                if (m_spuVoices[core][voice].on)
                {
                    spuAdvance(core, voice);
                    const uint32_t nax = m_spuVoices[core][voice].nax;
                    return ((nax >> 17u) & 0xFu) | (((nax >> 1u) & 0xFFFFu) << 16u);
                }
            }
        }
        if (IopSio2::contains(address))
            return m_sio2.read32(address);
        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
            return value->second;
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        case kOhciRevision:
            return ohciEnabled() ? 0x10u : 0u; // OHCI 1.0
        case kOhciRhDescriptorA:
            return ohciEnabled() ? 2u : 0u; // two downstream ports
        default:
            return 0u;
        }
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        switch (ohciEnabled() || address < kOhciRevision || address > kOhciRhPort2 ? address : 0u)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        case kOhciRevision:
            return; // read-only
        case kOhciCommandStatus:
            // HostControllerReset completes at once; the other command bits are cleared by the controller too.
            m_hardware[address] = value & ~0x0Fu;
            return;
        case kOhciInterruptStatus:
        {
            const auto current = m_hardware.find(address);
            m_hardware[address] = (current != m_hardware.end() ? current->second : 0u) & ~value; // write 1 to clear
            return;
        }
        case kOhciRhDescriptorA:
            m_hardware[address] = (value & ~0xFFu) | 2u;
            return;
        case kOhciRhStatus:
        case kOhciRhPort1:
        case kOhciRhPort2:
            return; // no device connected: status stays 0
        default:
            break;
        }

        m_hardware[address] = value;
        if (address == 0x1F8010C0u || address == 0x1F801500u)
            m_adma[address == 0x1F801500u ? 1 : 0].active = false;
        if ((m_useCycleSpu2 && spuModelEnabled()) && (address == Spu2Base + 0x1A0u || address == Spu2Base + kSpu2Core1 + 0x1A0u))
        {
            // KON0 (voices 0-15) / KON1 (16-23) are write triggers: act on them and clear the stored word, so the
            // read-modify-write of the neighbouring halfword does not key the same voices on again.
            if (value != 0u)
                spuKeyOn(address == Spu2Base + 0x1A0u ? 0 : 1, (value & 0xFFFFu) | (((value >> 16u) & 0xFFu) << 16u));
            m_hardware[address] = 0u;
            return;
        }
        if ((m_useCycleSpu2 && spuModelEnabled()) && (address == Spu2Base + 0x1A4u || address == Spu2Base + kSpu2Core1 + 0x1A4u))
        {
            const int core = address == Spu2Base + 0x1A4u ? 0 : 1;
            const uint32_t mask = (value & 0xFFFFu) | (((value >> 16u) & 0xFFu) << 16u);
            for (int v = 0; v < 24; ++v)
                if (mask & (1u << v))
                    m_spuVoices[core][v].on = false;
            m_hardware[address] = 0u;
            return;
        }
        if (IopSio2::contains(address))
        {
            writeSio2(address, value);
            return;
        }

        m_hardware[address] = value;
        if (address == kDmaSio2InChcr || address == kDmaSio2OutChcr)
        {
            runSio2Dma(address, value);
            return;
        }
        if (address != kDmaSpu0Chcr && address != kDmaSpu1Chcr)
            return;
        if ((value & kDmaStart) == 0u)
        {
            // Clearing STR aborts the channel, which is how a driver stops a looping block transfer.
            m_spu2.stopAutoDma(address == kDmaSpu1Chcr ? 1u : 0u);
            return;
        }

        const bool secondCore = address == kDmaSpu1Chcr;
        const uint32_t core = secondCore ? 1u : 0u;
        const uint32_t blockControlAddress = address - sizeof(uint32_t);
        const uint32_t madrAddress = address - 2u * sizeof(uint32_t);
        uint32_t blockControl = 0u;
        if (const auto current = m_hardware.find(blockControlAddress); current != m_hardware.end())
            blockControl = current->second;
        uint32_t madr = 0u;
        if (const auto current = m_hardware.find(madrAddress); current != m_hardware.end())
            madr = current->second;
        const uint32_t wordsPerBlock = std::max<uint32_t>(blockControl & 0xFFFFu, 1u);
        const uint32_t blockCount = std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t transferWords = static_cast<uint64_t>(wordsPerBlock) * blockCount;
        if (m_useCycleSpu2)
        {
            // AutoDMA (core ADMAS at +0x19A, high half of the word at +0x198): the SPU2 pulls the stream at 48 kHz,
            // 4 bytes per stereo sample, so a block takes real time: IOP clock 36.864 MHz / 192000 B/s = 192 cycles per
            // byte (768 per word). Completing it at once made the BlockTrans status (the movie players' audio clock,
            // GTA VCS sceSdRemote 0x8100) flip between the two halves without advancing; the audio ring never drained
            // and the PSS demux stalled on the legal-screen movie. PS2X_IOP_ADMA_INSTANT=1 restores the old timing.
            uint32_t admaWord = 0u;
            if (const auto current = m_hardware.find(0x1F900198u + (secondCore ? 0x400u : 0u)); current != m_hardware.end())
                admaWord = current->second;
            static const bool admaInstant = std::getenv("PS2X_IOP_ADMA_INSTANT") != nullptr;
            const bool autoDma = !admaInstant && ((admaWord >> 16u) & 0x3u) != 0u;
            {
                AdmaProgress &p = m_adma[secondCore ? 1 : 0];
                p.active = autoDma && m_cycles;
                p.start = m_cycles ? *m_cycles : 0u;
                const auto madr = m_hardware.find(secondCore ? 0x1F801500u : 0x1F8010C0u);
                p.madr = madr != m_hardware.end() ? madr->second : 0u;
                p.bytes = static_cast<uint32_t>(transferWords * 4u);
            }
            // RAM -> SPU2. The native SPU2 model (IopSpu2) replaces the older register model, so either takes the data.
            const bool toSpu = (value & 1u) != 0u && ((m_useCycleSpu2 && spuModelEnabled()) || (m_useCycleSpu2 && CycleSpu2::enabled()));
            if (toSpu)
                spuDmaToSoundRam(secondCore, static_cast<uint32_t>(std::min<uint64_t>(transferWords * 4u, kSpuRamSize)));
            // AutoDMA completes at the SPU2's pace: 768 IOP cycles per word (one stereo sample), i.e. 256 samples per 1 KB.
            const bool paced = autoDma || (toSpu && (m_useCycleSpu2 && CycleSpu2::enabled()) && m_cycleSpu2.admaActive(secondCore ? 1 : 0));
            m_dmaStarts.push_back(DmaStart{
                secondCore ? kDmaSpu1Irq : kDmaSpu0Irq,
                paced ? transferWords * 768u : std::max<uint64_t>(transferWords * 2u, 64u),
            });
            return;
        }
        const bool toSpu = (value & 1u) != 0u;
        if (!m_spu2.startDma(core, madr, static_cast<uint32_t>(transferWords * 4u), toSpu))
            return; // AutoDMA keeps CHCR busy until playback has drained it

        m_hardware[address] = value & ~kDmaStart;
        queueInterrupt(secondCore ? kDmaSpu1Irq : kDmaSpu0Irq, std::max<uint64_t>(transferWords * 2u, 64u));
    }

    void IopMemory::mixSpu2(uint32_t frames, std::vector<int16_t> &out)
    {
        m_spu2.generate(frames, out);
        for (uint32_t core = 0; core < 2u; ++core)
        {
            const uint32_t chcr = core == 0u ? kDmaSpu0Chcr : kDmaSpu1Chcr;
            const auto control = m_hardware.find(chcr);
            if (control == m_hardware.end() || (control->second & kDmaStart) == 0u)
                continue;
            // libsd reports AutoDMA progress from MADR.
            m_hardware[chcr - 2u * sizeof(uint32_t)] = m_spu2.autoDmaAddress(core);
        }
        const uint32_t events = m_spu2.takeEvents();
        if ((events & IopSpu2::EventIrq) != 0u)
            queueInterrupt(IopSpu2::kIrq, 0u);
        if ((events & IopSpu2::EventDmaDone0) != 0u)
        {
            m_hardware[kDmaSpu0Chcr] &= ~kDmaStart;
            queueInterrupt(kDmaSpu0Irq, 0u);
        }
        if ((events & IopSpu2::EventDmaDone1) != 0u)
        {
            m_hardware[kDmaSpu1Chcr] &= ~kDmaStart;
            queueInterrupt(kDmaSpu1Irq, 0u);
        }
    }

    void IopMemory::queueInterrupt(int irq, uint64_t delayCycles)
    {
        m_dmaStarts.push_back(DmaStart{irq, delayCycles});
    }

    void IopMemory::spuDmaToSoundRam(bool secondCore, uint32_t bytes)
    {
        if ((m_useCycleSpu2 && CycleSpu2::enabled()))
        {
            uint32_t madr = 0u;
            const uint32_t chcr = secondCore ? kDmaSpu1Chcr : kDmaSpu0Chcr;
            if (const auto it = m_hardware.find(chcr - 8u); it != m_hardware.end())
                madr = it->second & 0x1FFFFFu;
            spu2Service();
            const uint32_t n = madr < RamSize ? std::min<uint32_t>(bytes, RamSize - madr) : 0u;
            m_cycleSpu2.dmaWrite(secondCore ? 1 : 0, m_ram.data() + madr, n);
            spu2Service();
            return;
        }
        if (m_spuRam.empty())
            m_spuRam.assign(kSpuRamSize, 0u);
        const uint32_t coreBase = Spu2Base + (secondCore ? kSpu2Core1 : 0u);
        uint32_t tsaWord = 0u, madr = 0u;
        if (const auto it = m_hardware.find(coreBase + 0x1A8u); it != m_hardware.end())
            tsaWord = it->second;
        const uint32_t chcr = secondCore ? kDmaSpu1Chcr : kDmaSpu0Chcr;
        if (const auto it = m_hardware.find(chcr - 8u); it != m_hardware.end())
            madr = it->second & 0x1FFFFFu;
        const uint32_t tsa = (((tsaWord & 0xFu) << 17u) | (((tsaWord >> 16u) & 0xFFFFu) << 1u)) % kSpuRamSize;
        for (uint32_t i = 0; i < bytes && madr + i < RamSize; ++i)
            m_spuRam[(tsa + i) % kSpuRamSize] = m_ram[madr + i];
    }

    void IopMemory::spuKeyOn(int core, uint32_t mask) const
    {
        const uint32_t coreBase = Spu2Base + (core ? kSpu2Core1 : 0u);
        for (int v = 0; v < 24; ++v)
        {
            if ((mask & (1u << v)) == 0u)
                continue;
            uint32_t ssaWord = 0u, lsaWord = 0u;
            const uint32_t addrBase = coreBase + 0x1C0u + static_cast<uint32_t>(v) * 0xCu;
            if (const auto it = m_hardware.find(addrBase); it != m_hardware.end())
                ssaWord = it->second;
            if (const auto it = m_hardware.find(addrBase + 4u); it != m_hardware.end())
                lsaWord = it->second;
            SpuVoice &voice = m_spuVoices[core][v];
            voice.on = true;
            voice.nax = (((ssaWord & 0xFu) << 17u) | (((ssaWord >> 16u) & 0xFFFFu) << 1u)) & ~0xFu;
            voice.lsax = (((lsaWord & 0xFu) << 17u) | (((lsaWord >> 16u) & 0xFFFFu) << 1u)) & ~0xFu;
            voice.samples = 0.0;
            voice.lastNs = nowNs();
            m_hardware[coreBase + 0x340u] &= ~((v < 16) ? (1u << v) : (1u << (v - 16 + 16)));  // KON clears ENDX
        }
    }

    void IopMemory::spuAdvance(int core, int v) const
    {
        SpuVoice &voice = m_spuVoices[core][v];
        const int64_t now = nowNs();
        const uint32_t coreBase = Spu2Base + (core ? kSpu2Core1 : 0u);
        uint32_t pitchWord = 0u;
        const uint32_t pitchAddr = coreBase + static_cast<uint32_t>(v) * 0x10u + 4u;
        if (const auto it = m_hardware.find(pitchAddr); it != m_hardware.end())
            pitchWord = it->second;
        const double pitch = static_cast<double>(std::min<uint32_t>(pitchWord & 0xFFFFu, 0x3FFFu)) / 4096.0;
        voice.samples += static_cast<double>(now - voice.lastNs) * 48000.0e-9 * pitch;
        voice.lastNs = now;
        if (m_spuRam.empty())
            m_spuRam.assign(kSpuRamSize, 0u);
        for (int guard = 0; voice.samples >= 28.0 && guard < 8192; ++guard)
        {
            voice.samples -= 28.0;
            const uint8_t flags = m_spuRam[(voice.nax + 1u) % kSpuRamSize];
            if (flags & 4u)
                voice.lsax = voice.nax;
            if (flags & 1u)
            {
                // ENDX0 (voices 0-15) low half, ENDX1 (16-23) high half of the word at +0x340.
                m_hardware[coreBase + 0x340u] |= (v < 16) ? (1u << v) : (1u << (v - 16 + 16));
                if (flags & 2u)
                    voice.nax = voice.lsax;
                else
                {
                    voice.on = false;  // one-shot sample ended
                    return;
                }
            }
            else
                voice.nax = (voice.nax + 16u) % kSpuRamSize;
        }
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        if (m_dmaStarts.empty())
            return std::nullopt;
        const DmaStart result = m_dmaStarts.front();
        m_dmaStarts.pop_front();
        return result;
    }

    bool IopMemory::attachMemoryCard(size_t port, const std::string &path)
    {
        m_sio2.card(port).attach(path);
        return true;
    }

    void IopMemory::writeSio2(uint32_t address, uint32_t value)
    {
        m_sio2.write32(address, value);
        if (m_sio2.takeInterrupt())
            queueInterrupt(IopSio2::kIrq, kSio2TransferCycles);
    }

    void IopMemory::runSio2Dma(uint32_t chcrAddress, uint32_t chcr)
    {
        if ((chcr & kDmaStart) == 0u)
            return;
        const uint32_t madrAddress = chcrAddress - 8u;
        const uint32_t bcr = readHardware32(chcrAddress - 4u);
        uint32_t madr = readHardware32(madrAddress) & 0x1FFFFFu;
        const size_t blockSize = static_cast<size_t>(bcr & 0xFFFFu) * 4u;
        const size_t size = blockSize * std::max<uint32_t>(bcr >> 16u, 1u);
        if (madr + size <= RamSize)
        {
            if (chcrAddress == kDmaSio2InChcr)
            {
                m_sio2.dmaIn(m_ram.data() + madr, size, blockSize);
            }
            else
            {
                m_sio2.dmaOut(m_ram.data() + madr, size);
                markOwned(madr, size);
            }
            madr += static_cast<uint32_t>(size);
        }
        m_hardware[madrAddress] = madr;
        m_hardware[chcrAddress] = chcr & ~kDmaStart;
        queueInterrupt(chcrAddress == kDmaSio2InChcr ? kDmaSio2InIrq : kDmaSio2OutIrq, std::max<uint64_t>(size / 4u, 64u));
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        uint32_t address = 0u;
        if (fixed)
        {
            address = *fixed;
            if (address < HeapBase || address > HeapLimit || size > HeapLimit - address)
                return 0u;
            for (const auto &block : m_allocations)
                if (address < block.address + block.size && block.address < address + size)
                    return 0u;
        }
        else
        {
            // First fit over address-ordered blocks, so freed IRX staging buffers are reused like sysmem does.
            address = alignUp(HeapBase, alignment);
            for (const auto &block : m_allocations)
            {
                if (address < block.address && size <= block.address - address)
                    break;
                address = std::max(address, alignUp(block.address + block.size, alignment));
            }
            if (address > HeapLimit || size > HeapLimit - address)
                return 0u;
        }
        const auto position = std::lower_bound(m_allocations.begin(), m_allocations.end(), address,
                                               [](const Allocation &block, uint32_t value)
                                               { return block.address < value; });
        m_allocations.insert(position, {address, size});
        markOwned(address, size);
        return address;
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory(bool total) const
    {
        std::vector<Allocation> sorted(m_allocations.begin(), m_allocations.end());
        std::sort(sorted.begin(), sorted.end(), [](const Allocation &a, const Allocation &b)
                  { return a.address < b.address; });
        uint32_t cursor = ArenaBase, best = 0u, sum = 0u;
        for (const auto &block : sorted)
        {
            if (block.address + block.size <= cursor || block.address >= HeapLimit)
            {
                cursor = std::max(cursor, std::min(block.address + block.size, HeapLimit));
                continue;
            }
            if (block.address > cursor)
            {
                best = std::max(best, block.address - cursor);
                sum += block.address - cursor;
            }
            cursor = std::max(cursor, block.address + block.size);
        }
        if (cursor < HeapLimit)
        {
            best = std::max(best, HeapLimit - cursor);
            sum += HeapLimit - cursor;
        }
        return total ? sum : best;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }
}
