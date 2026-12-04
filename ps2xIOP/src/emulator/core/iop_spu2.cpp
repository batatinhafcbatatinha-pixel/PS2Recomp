#include "iop_spu2.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cstdio>

namespace ps2x::iop::detail
{
    namespace
    {
        // Core register offsets (core 1 = +0x400)
        constexpr uint32_t kAttr = 0x19A, kIrqaHi = 0x19C, kIrqaLo = 0x19E, kKonLo = 0x1A0, kKonHi = 0x1A2,
                           kKoffLo = 0x1A4, kKoffHi = 0x1A6, kTsaHi = 0x1A8, kTsaLo = 0x1AA, kData = 0x1AC,
                           kAdmas = 0x1B0, kEndxLo = 0x340, kEndxHi = 0x342;
        constexpr uint32_t kIrqInfo = 0x7C2;
        // Mixer routing and volumes (SPU2 register map as documented publicly and implemented in PCSX2, GPL-3.0):
        // per core VMIXL/VMIXR (+2: voices 16-23) send voices to the dry output, MMIX gates the core's inputs, and in
        // the common area each core has MVOL (master), EVOL (effect return), AVOL (external input: core 0's output
        // into core 1) and BVOL (sound data input: ADMA). Core 1's output is the console's output.
        constexpr uint32_t kVmixl = 0x188, kVmixr = 0x190, kMmix = 0x198;
        constexpr uint32_t kCommonCoreStride = 0x28; // core 1's volume block: 0x788 (core 0's: 0x760)
        constexpr uint32_t kMvol = 0x0, kAvol = 0x8, kBvol = 0xC; // byte offsets inside a core's volume block (L, R+2)
        // MMIX bits: dry gates of the external input (core 0 -> core 1), the sound data input (ADMA) and the voices.
        constexpr uint16_t kMmixDryExtR = 0x004, kMmixDryExtL = 0x008, kMmixDryInpR = 0x040, kMmixDryInpL = 0x080,
                           kMmixDrySndR = 0x400, kMmixDrySndL = 0x800;
        // The routed mix below (VMIX/MMIX gates, MVOL/AVOL/BVOL) is the default; tried on The Sopranos (2026-11-10) it
        // plays sound but its gameplay clipping remains (likely specific to that game). PS2X_SPU2_OLD_MIX=1: the previous
        // mix (every voice and ADMA at full level, no master volume).
        const bool g_oldMix = [] { const char *e = std::getenv("PS2X_SPU2_OLD_MIX"); return e && e[0] == '1'; }();
        bool g_mixSeen = false; // the game wrote the mixer registers: until then the old mix (nothing goes silent)
        int g_mixLogLeft = 48;  // the first mixer register writes go to the log
        // A 15-bit volume register (bit 14 = sign) as a factor of 0x4000; sweep mode (bit 15) is taken at full level.
        int32_t volumeFactor(uint16_t vol) { return (vol & 0x8000u) ? 0x3FFF : static_cast<int32_t>(static_cast<int16_t>(vol << 1)) / 2; }
        // AVOL/BVOL are plain signed 16-bit levels (0x7FFF = full; Sopranos writes core 1 AVOL = 0x7FFF), no sweep bit.
        int32_t levelFactor(uint16_t vol) { return static_cast<int32_t>(static_cast<int16_t>(vol)) / 2; }
        constexpr int32_t kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

        // SPSC ring of interleaved stereo frames for the host audio thread.
        constexpr uint32_t kRingFrames = 1u << 15;
        int16_t g_ring[kRingFrames * 2];
        std::atomic<uint32_t> g_write{0}, g_read{0};

        uint32_t wordAddress(uint16_t hi, uint16_t lo) { return ((((uint32_t)hi & 0xFu) << 16) | lo) * 2u; }

        // PS2X_SPU2_LOG=1: one line per emulated second with key-on/IRQ/register traffic (diagnostics only).
        const bool g_log = [] { const char *e = std::getenv("PS2X_SPU2_LOG"); return e && e[0] == '1'; }();
        struct Stats { uint32_t konCalls = 0, konVoices = 0, koff = 0, irqs = 0, reads = 0, writes = 0, dma = 0, admaBytes = 0, ticks = 0; uint32_t readAt[0x400] = {}, writeAt[0x400] = {}; } g_stats;
        // the three busiest register offsets (byte offset into the 0x800 window) of a histogram
        void printTop(const char *label, const uint32_t (&h)[0x400])
        {
            uint32_t best[3] = {0, 0, 0}, at[3] = {0, 0, 0};
            for (uint32_t i = 0; i < 0x400u; ++i)
                for (int k = 0; k < 3; ++k)
                    if (h[i] > best[k])
                    {
                        for (int j = 2; j > k; --j) { best[j] = best[j - 1]; at[j] = at[j - 1]; }
                        best[k] = h[i];
                        at[k] = i * 2u;
                        break;
                    }
            std::fprintf(stderr, " %s", label);
            for (int k = 0; k < 3 && best[k]; ++k)
                std::fprintf(stderr, " %03x:%u", at[k], best[k]);
        }
    }

    bool CycleSpu2::enabled()
    {
        static const bool on = [] { const char *e = std::getenv("PS2X_SPU2"); return !(e && e[0] == '0'); }();
        return on;
    }

    uint32_t CycleSpu2::readOutput(int16_t *dst, uint32_t frames)
    {
        uint32_t r = g_read.load(std::memory_order_acquire);
        const uint32_t w = g_write.load(std::memory_order_acquire);
        uint32_t n = 0;
        for (; n < frames && r != w; ++n, ++r)
        {
            dst[n * 2] = g_ring[(r % kRingFrames) * 2];
            dst[n * 2 + 1] = g_ring[(r % kRingFrames) * 2 + 1];
        }
        g_read.store(r, std::memory_order_release);
        if (n < frames)
            std::memset(dst + n * 2, 0, (frames - n) * 4u);
        return n;
    }

    CycleSpu2::CycleSpu2() : m_ram(kRamBytes, 0u) {}
}

namespace ps2x::iop
{
    uint32_t spu2ReadOutput(int16_t *interleavedStereo, uint32_t frames)
    {
        return detail::CycleSpu2::readOutput(interleavedStereo, frames);
    }
    bool spu2Enabled() { return detail::CycleSpu2::enabled(); }
}

namespace ps2x::iop::detail
{

    uint32_t CycleSpu2::irqAddress(int core) const
    {
        const auto &r = m_core[core].reg;
        return wordAddress(r[kIrqaHi >> 1], r[kIrqaLo >> 1]);
    }

    bool CycleSpu2::irqEnabled(int core) const { return (m_core[core].reg[kAttr >> 1] & 0x40u) != 0u; }

    void CycleSpu2::checkIrq(int core, uint32_t addr, uint32_t len)
    {
        for (int c = 0; c < 2; ++c) // either core's IRQ address watches every access to sound RAM
        {
            (void)core;
            if (!irqEnabled(c))
                continue;
            const uint32_t irqa = irqAddress(c);
            if (irqa >= addr && irqa < addr + len)
            {
                m_common[(kIrqInfo - 0x760u) >> 1] |= static_cast<uint16_t>(4u << c);
                m_irqPending = true;
                ++g_stats.irqs;
            }
        }
    }

    bool CycleSpu2::takeIrq()
    {
        const bool p = m_irqPending;
        m_irqPending = false;
        return p;
    }

    bool CycleSpu2::admaActive(int core) const { return (m_core[core].reg[kAdmas >> 1] & (1u << core)) != 0u; }

    void CycleSpu2::dmaWrite(int core, const uint8_t *data, uint32_t bytes)
    {
        Core &c = m_core[core];
        ++g_stats.dma;
        if (admaActive(core))
        {
            g_stats.admaBytes += bytes;
            // ADMA: blocks of 512 bytes left, 512 bytes right (256 samples each), into the core's PCM input
            for (uint32_t off = 0; off + 1024u <= bytes; off += 1024u)
            {
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    int16_t l, r;
                    std::memcpy(&l, data + off + i * 2u, 2);
                    std::memcpy(&r, data + off + 512u + i * 2u, 2);
                    c.admaL.push_back(l);
                    c.admaR.push_back(r);
                }
            }
            const size_t maxFifo = 48000u; // one second; drop the oldest beyond that
            if (c.admaL.size() - c.admaRead > maxFifo)
                c.admaRead = static_cast<uint32_t>(c.admaL.size() - maxFifo);
            if (c.admaRead > 65536u)
            {
                c.admaL.erase(c.admaL.begin(), c.admaL.begin() + c.admaRead);
                c.admaR.erase(c.admaR.begin(), c.admaR.begin() + c.admaRead);
                c.admaRead = 0;
            }
            return;
        }
        const uint32_t start = c.tsa % kRamBytes;
        for (uint32_t i = 0; i < bytes; ++i)
            m_ram[(start + i) % kRamBytes] = data[i];
        checkIrq(core, start, bytes);
        c.tsa = (start + bytes) % kRamBytes;
    }

    bool CycleSpu2::read16(uint32_t offset, uint16_t &value)
    {
        ++g_stats.reads;
        ++g_stats.readAt[(offset >> 1) & 0x3FFu];
        if (offset >= 0x760u)
        {
            if (offset == kIrqInfo)
            {
                value = m_common[(kIrqInfo - 0x760u) >> 1];
                return true;
            }
            return false;
        }
        const int core = offset >= 0x400u ? 1 : 0;
        const uint32_t off = offset & 0x3FFu;
        Core &c = m_core[core];
        if (off < 0x180u && (off & 0xFu) == 0xAu)
        {
            value = static_cast<uint16_t>(c.voices[off >> 4].envelope);
            return true;
        }
        if (off >= 0x1C0u && off < 0x1C0u + 24u * 0xCu)
        {
            const uint32_t v = (off - 0x1C0u) / 0xCu, field = (off - 0x1C0u) % 0xCu;
            const uint32_t word = c.voices[v].nax / 2u;
            if (field == 8u) { value = static_cast<uint16_t>((word >> 16) & 0xFu); return true; }
            if (field == 0xAu) { value = static_cast<uint16_t>(word & 0xFFFFu); return true; }
            return false;
        }
        if (off == kEndxLo) { value = static_cast<uint16_t>(c.endx & 0xFFFFu); return true; }
        if (off == kEndxHi) { value = static_cast<uint16_t>(c.endx >> 16); return true; }
        if (off == kTsaHi) { value = static_cast<uint16_t>((c.tsa / 2u) >> 16); return true; }
        if (off == kTsaLo) { value = static_cast<uint16_t>((c.tsa / 2u) & 0xFFFFu); return true; }
        return false;
    }

    void CycleSpu2::write16(uint32_t offset, uint16_t value)
    {
        ++g_stats.writes;
        ++g_stats.writeAt[(offset >> 1) & 0x3FFu];
        if (offset >= 0x760u)
        {
            m_common[((offset - 0x760u) >> 1) & 0x3Fu] = value;
            const uint32_t rel = (offset - 0x760u) % kCommonCoreStride;
            if (offset < 0x760u + 2u * kCommonCoreStride && (rel < 0x4u || (rel >= kAvol && rel < kBvol + 0x4u)))
            {
                g_mixSeen = true;
                if (g_mixLogLeft > 0 && g_mixLogLeft--)
                    std::fprintf(stderr, "[spu2-mix] %03x = %04x\n", offset, value);
            }
            return;
        }
        const int core = offset >= 0x400u ? 1 : 0;
        const uint32_t off = offset & 0x3FFu;
        Core &c = m_core[core];
        c.reg[off >> 1] = value;
        if (off >= kVmixl && off < kMmix + 2u)
        {
            g_mixSeen = true;
            if (g_mixLogLeft > 0 && g_mixLogLeft--)
                std::fprintf(stderr, "[spu2-mix] core%d %03x = %04x\n", core, off, value);
        }
        if (off >= 0x1C0u && off < 0x1C0u + 24u * 0xCu)
        {
            const uint32_t v = (off - 0x1C0u) / 0xCu, field = (off - 0x1C0u) % 0xCu;
            Voice &voice = c.voices[v];
            const uint16_t *r = &c.reg[(0x1C0u + v * 0xCu) >> 1];
            if (field <= 2u)
                voice.ssa = wordAddress(r[0], r[1]);
            else if (field <= 6u)
            {
                voice.lsa = wordAddress(r[2], r[3]);
                voice.lsaSetBySoftware = true;
            }
            return;
        }
        switch (off)
        {
        case kKonLo: keyOn(core, value); break;
        case kKonHi: keyOn(core, static_cast<uint32_t>(value & 0xFFu) << 16); break;
        case kKoffLo: keyOff(core, value); break;
        case kKoffHi: keyOff(core, static_cast<uint32_t>(value & 0xFFu) << 16); break;
        // A write clears its own half only (voices 0-15 / 16-23), whatever the value: MultiStream polls and clears
        // the two halves separately, and clearing all 24 bits on the first write lost end flags set in between.
        case kEndxLo: c.endx &= 0xFF0000u; break;
        case kEndxHi: c.endx &= 0x00FFFFu; break;
        case kTsaHi: case kTsaLo: c.tsa = wordAddress(c.reg[kTsaHi >> 1], c.reg[kTsaLo >> 1]); break;
        case kData:
            m_ram[c.tsa % kRamBytes] = static_cast<uint8_t>(value);
            m_ram[(c.tsa + 1u) % kRamBytes] = static_cast<uint8_t>(value >> 8);
            checkIrq(core, c.tsa, 2);
            c.tsa = (c.tsa + 2u) % kRamBytes;
            break;
        case kAttr:
            if ((value & 0x40u) == 0u)
                m_common[(kIrqInfo - 0x760u) >> 1] &= static_cast<uint16_t>(~(4u << core));
            break;
        default: break;
        }
    }

    void CycleSpu2::keyOn(int core, uint32_t mask)
    {
        Core &c = m_core[core];
        if (mask)
            ++g_stats.konCalls;
        for (int v = 0; v < 24; ++v)
        {
            if (!(mask & (1u << v)))
                continue;
            ++g_stats.konVoices;
            Voice &voice = c.voices[v];
            voice.nax = voice.ssa;
            if (!voice.lsaSetBySoftware)
                voice.lsa = voice.ssa;
            voice.lsaSetBySoftware = false;
            voice.counter = 0;
            voice.sampleIndex = 28;
            voice.prev1 = voice.prev2 = 0;
            voice.last = voice.older = 0;
            voice.envelope = 0;
            voice.envPhase = 1;
            voice.envCounter = 0;
            c.endx &= ~(1u << v);
        }
    }

    void CycleSpu2::keyOff(int core, uint32_t mask)
    {
        if (mask)
            ++g_stats.koff;
        for (int v = 0; v < 24; ++v)
            if (mask & (1u << v))
            {
                Voice &voice = m_core[core].voices[v];
                if (voice.envPhase != 0)
                {
                    voice.envPhase = 4;
                    voice.envCounter = 0;
                }
            }
    }

    void CycleSpu2::decodeBlock(int core, Voice &v)
    {
        const uint32_t a = v.nax % kRamBytes;
        const uint8_t header = m_ram[a], flags = m_ram[(a + 1u) % kRamBytes];
        int shift = header & 0xF;
        if (shift > 12)
            shift = 9;
        int filter = (header >> 4) & 7;
        if (filter > 4)
            filter = 0;
        if ((flags & 4u) && !v.lsaSetBySoftware)
            v.lsa = a;
        v.blockFlags = flags;
        for (int i = 0; i < 28; ++i)
        {
            const uint8_t byte = m_ram[(a + 2u + static_cast<uint32_t>(i / 2)) % kRamBytes];
            const int nibble = (i & 1) ? (byte >> 4) : (byte & 0xF);
            int32_t s = (static_cast<int32_t>(static_cast<int16_t>(nibble << 12)) >> shift);
            s += (v.prev1 * kFilter[filter][0] + v.prev2 * kFilter[filter][1] + 32) >> 6;
            s = std::clamp(s, -32768, 32767);
            v.decoded[i] = static_cast<int16_t>(s);
            v.prev2 = v.prev1;
            v.prev1 = s;
        }
        checkIrq(core, a, 16);
        v.sampleIndex = 0;
    }

    void CycleSpu2::stepEnvelope(int core, int vi, Voice &v)
    {
        const uint16_t adsr1 = m_core[core].reg[(vi * 0x10 + 6) >> 1];
        const uint16_t adsr2 = m_core[core].reg[(vi * 0x10 + 8) >> 1];
        int shift = 0, step = 0;
        bool exponential = false, decrease = false;
        switch (v.envPhase)
        {
        case 1: // attack
            exponential = (adsr1 & 0x8000u) != 0;
            shift = (adsr1 >> 10) & 0x1F;
            step = 7 - ((adsr1 >> 8) & 3);
            break;
        case 2: // decay
            exponential = true;
            decrease = true;
            shift = ((adsr1 >> 4) & 0xF) << 2;
            step = -8;
            break;
        case 3: // sustain
            exponential = (adsr2 & 0x8000u) != 0;
            decrease = (adsr2 & 0x4000u) != 0;
            shift = (adsr2 >> 8) & 0x1F;
            step = decrease ? -8 + ((adsr2 >> 6) & 3) : 7 - ((adsr2 >> 6) & 3);
            break;
        case 4: // release
            exponential = (adsr2 & 0x20u) != 0;
            decrease = true;
            shift = (adsr2 & 0x1F) << 2;
            step = -8;
            break;
        default:
            return;
        }
        if (v.envCounter > 0)
        {
            --v.envCounter;
            return;
        }
        int cycles = 1 << std::max(0, shift - 11);
        int32_t delta = step << std::max(0, 11 - shift);
        if (exponential && !decrease && v.envelope > 0x6000)
            cycles *= 4;
        if (exponential && decrease)
            delta = (delta * v.envelope) >> 15;
        v.envCounter = cycles - 1;
        v.envelope = std::clamp(v.envelope + delta, 0, 0x7FFF);
        if (v.envPhase == 1 && v.envelope >= 0x7FFF)
        {
            v.envPhase = 2;
            v.envCounter = 0;
        }
        else if (v.envPhase == 2)
        {
            const int32_t sustain = ((adsr1 & 0xF) + 1) * 0x800;
            if (v.envelope <= sustain)
            {
                v.envPhase = 3;
                v.envCounter = 0;
            }
        }
        else if (v.envPhase == 4 && v.envelope == 0)
            v.envPhase = 0;
    }

    void CycleSpu2::tick()
    {
        if (g_log && ++g_stats.ticks >= 48000u)
        {
            std::fprintf(stderr, "[spu2] kon=%u/%u koff=%u irq=%u rd=%u wr=%u dma=%u adma=%u",
                         g_stats.konCalls, g_stats.konVoices, g_stats.koff, g_stats.irqs, g_stats.reads, g_stats.writes, g_stats.dma, g_stats.admaBytes);
            for (int core = 0; core < 2; ++core)
            {
                const Core &c = m_core[core];
                uint32_t active = 0;
                int first = -1;
                for (int vi = 0; vi < 24; ++vi)
                    if (c.voices[vi].envPhase != 0) { active |= 1u << vi; if (first < 0) first = vi; }
                std::fprintf(stderr, " | c%d act=%06x endx=%06x attr=%04x admas=%x irqa=%05x fifo=%u", core, active, c.endx,
                             c.reg[kAttr >> 1], c.reg[kAdmas >> 1], irqAddress(core), static_cast<unsigned>(c.admaL.size() - c.admaRead));
                if (first >= 0)
                    std::fprintf(stderr, " v%d nax=%05x lsa=%05x pitch=%04x env=%04x", first, c.voices[first].nax, c.voices[first].lsa,
                                 c.reg[(first * 0x10 + 4) >> 1], c.voices[first].envelope);
            }
            printTop("R", g_stats.readAt);
            printTop("W", g_stats.writeAt);
            std::fprintf(stderr, "\n");
            g_stats = Stats{};
        }
        int32_t outL = 0, outR = 0;
        const bool routed = g_mixSeen && !g_oldMix;
        int32_t extL = 0, extR = 0; // core 0's output, the external input of core 1
        for (int core = 0; core < 2; ++core)
        {
            Core &c = m_core[core];
            const uint32_t vmixl = c.reg[kVmixl >> 1] | (static_cast<uint32_t>(c.reg[(kVmixl + 2u) >> 1]) << 16);
            const uint32_t vmixr = c.reg[kVmixr >> 1] | (static_cast<uint32_t>(c.reg[(kVmixr + 2u) >> 1]) << 16);
            int32_t sndL = 0, sndR = 0, inpL = 0, inpR = 0;
            for (int vi = 0; vi < 24; ++vi)
            {
                Voice &v = c.voices[vi];
                if (v.envPhase == 0)
                    continue;
                if (v.sampleIndex >= 28)
                    decodeBlock(core, v);
                const int16_t sample = v.decoded[v.sampleIndex];
                stepEnvelope(core, vi, v);
                const int32_t enveloped = (static_cast<int32_t>(sample) * v.envelope) >> 15;
                auto volume = [&](uint32_t off) {
                    const uint16_t vol = c.reg[(vi * 0x10 + off) >> 1];
                    return (vol & 0x8000u) ? 0x3FFF : static_cast<int32_t>(static_cast<int16_t>(vol << 1)) / 2;
                };
                const int32_t voiceL = (enveloped * volume(0)) >> 14, voiceR = (enveloped * volume(2)) >> 14;
                if (!routed)
                {
                    outL += voiceL;
                    outR += voiceR;
                }
                else
                {
                    if (vmixl & (1u << vi))
                        sndL += voiceL;
                    if (vmixr & (1u << vi))
                        sndR += voiceR;
                }

                uint32_t pitch = c.reg[(vi * 0x10 + 4) >> 1];
                if (pitch > 0x3FFFu)
                    pitch = 0x3FFFu;
                v.counter += pitch;
                while (v.counter >= 0x1000u)
                {
                    v.counter -= 0x1000u;
                    if (++v.sampleIndex >= 28)
                    {
                        // end of a block: loop flags decide the next address
                        if (v.blockFlags & 1u)
                        {
                            c.endx |= 1u << vi;
                            v.nax = v.lsa;
                            if (!(v.blockFlags & 2u))
                            {
                                v.envelope = 0;
                                v.envPhase = 0;
                            }
                        }
                        else
                            v.nax = (v.nax + 16u) % kRamBytes;
                        if (v.envPhase == 0)
                            break;
                        decodeBlock(core, v);
                    }
                }
            }
            if (c.admaRead < c.admaL.size())
            {
                inpL = c.admaL[c.admaRead];
                inpR = c.admaR[c.admaRead];
                ++c.admaRead;
                if (!routed)
                {
                    outL += inpL;
                    outR += inpR;
                }
            }
            if (routed)
            {
                const uint16_t mmix = c.reg[kMmix >> 1];
                const uint32_t vb = static_cast<uint32_t>(core) * kCommonCoreStride; // this core's volume block
                const auto common = [&](uint32_t off) { return m_common[((vb + off) >> 1) & 0x3Fu]; };
                int32_t dryL = 0, dryR = 0;
                if (mmix & kMmixDrySndL)
                    dryL += sndL;
                if (mmix & kMmixDrySndR)
                    dryR += sndR;
                if (mmix & kMmixDryInpL)
                    dryL += (inpL * levelFactor(common(kBvol))) >> 14;
                if (mmix & kMmixDryInpR)
                    dryR += (inpR * levelFactor(common(kBvol + 2u))) >> 14;
                if (core == 1)
                {
                    if (mmix & kMmixDryExtL)
                        dryL += (extL * levelFactor(common(kAvol))) >> 14;
                    if (mmix & kMmixDryExtR)
                        dryR += (extR * levelFactor(common(kAvol + 2u))) >> 14;
                }
                dryL = std::clamp(dryL, -32768, 32767);
                dryR = std::clamp(dryR, -32768, 32767);
                const int32_t coreL = (dryL * volumeFactor(common(kMvol))) >> 14;
                const int32_t coreR = (dryR * volumeFactor(common(kMvol + 2u))) >> 14;
                if (core == 0)
                {
                    extL = coreL;
                    extR = coreR;
                }
                else
                {
                    outL = coreL;
                    outR = coreR;
                }
            }
        }
        const uint32_t w = g_write.load(std::memory_order_relaxed);
        g_ring[(w % kRingFrames) * 2] = static_cast<int16_t>(std::clamp(outL, -32768, 32767));
        g_ring[(w % kRingFrames) * 2 + 1] = static_cast<int16_t>(std::clamp(outR, -32768, 32767));
        g_write.store(w + 1u, std::memory_order_release);
        uint32_t r = g_read.load(std::memory_order_acquire);
        if (w + 1u - r > kRingFrames - 1024u) // nobody draining fast enough: keep the newest audio
            g_read.compare_exchange_strong(r, w + 1u - (kRingFrames / 2u));
    }

    void CycleSpu2::advanceTo(uint64_t cycle)
    {
        if (!m_started)
        {
            m_started = true;
            m_cycle = cycle;
            return;
        }
        if (cycle <= m_cycle)
            return;
        uint64_t samples = (cycle - m_cycle) / kCyclesPerSample;
        if (samples > 48000u) // a long jump (idle skip): run at most one second of audio
        {
            m_cycle = cycle - 48000u * kCyclesPerSample;
            samples = 48000u;
        }
        for (uint64_t i = 0; i < samples; ++i)
            tick();
        m_cycle += samples * kCyclesPerSample;
    }
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamMask = IopSpu2::kRamWords - 1u;

        // Core-relative register offsets (bytes).
        constexpr uint32_t kRegPmon = 0x180u;
        constexpr uint32_t kRegVmixL = 0x188u;
        constexpr uint32_t kRegVmixR = 0x190u;
        constexpr uint32_t kRegMmix = 0x198u;
        constexpr uint32_t kRegAttr = 0x19Au;
        constexpr uint32_t kRegIrqaHi = 0x19Cu;
        constexpr uint32_t kRegIrqaLo = 0x19Eu;
        constexpr uint32_t kRegKonLo = 0x1A0u;
        constexpr uint32_t kRegKonHi = 0x1A2u;
        constexpr uint32_t kRegKoffLo = 0x1A4u;
        constexpr uint32_t kRegKoffHi = 0x1A6u;
        constexpr uint32_t kRegTsaHi = 0x1A8u;
        constexpr uint32_t kRegTsaLo = 0x1AAu;
        constexpr uint32_t kRegStd = 0x1ACu;
        constexpr uint32_t kRegAdmas = 0x1B0u;
        constexpr uint32_t kRegVoiceAddr = 0x1C0u;
        constexpr uint32_t kRegVoiceAddrEnd = kRegVoiceAddr + IopSpu2::kVoicesPerCore * 12u;
        constexpr uint32_t kRegEndxLo = 0x340u;
        constexpr uint32_t kRegEndxHi = 0x342u;
        constexpr uint32_t kRegStatx = 0x344u;

        // Global block at 0x760: per-core volumes 0x28 bytes apart, then SPDIF/IRQ info.
        constexpr uint32_t kGlobalBase = 0x760u;
        constexpr uint32_t kCoreVolumeStride = 0x28u;
        constexpr uint32_t kRegMvolL = 0x00u;
        constexpr uint32_t kRegMvolR = 0x02u;
        constexpr uint32_t kRegAvolL = 0x08u;
        constexpr uint32_t kRegAvolR = 0x0Au;
        constexpr uint32_t kRegBvolL = 0x0Cu;
        constexpr uint32_t kRegBvolR = 0x0Eu;
        constexpr uint32_t kRegIrqInfo = 0x7C2u;

        constexpr uint16_t kAttrIrqEnable = 0x0040u;
        constexpr uint16_t kAttrCoreEnable = 0x8000u;
        constexpr uint16_t kStatxDmaReady = 0x0080u;

        constexpr uint8_t kFlagLoopEnd = 0x01u;
        constexpr uint8_t kFlagLoopRepeat = 0x02u;
        constexpr uint8_t kFlagLoopStart = 0x04u;

        constexpr int32_t kFilterPositive[5] = {0, 60, 115, 98, 122};
        constexpr int32_t kFilterNegative[5] = {0, 0, -52, -55, -60};

        int32_t clamp16(int32_t value)
        {
            return std::clamp(value, -0x8000, 0x7FFF);
        }

        // Fixed volumes are 15-bit signed halves; sweeps are approximated by where they settle.
        int32_t decodeVolume(uint16_t value)
        {
            if ((value & 0x8000u) == 0u)
                return static_cast<int16_t>(static_cast<uint16_t>(value << 1u));
            if ((value & 0x2000u) != 0u)
                return 0;
            return (value & 0x1000u) != 0u ? -0x7FFF : 0x7FFF;
        }

        uint32_t combineAddress(uint16_t hi, uint16_t lo)
        {
            return ((static_cast<uint32_t>(hi) << 16u) | lo) & kRamMask;
        }
    }

    void decodeAdpcmBlock(const uint16_t *block, int16_t *out, AdpcmHistory &history)
    {
        const uint8_t header = static_cast<uint8_t>(block[0] & 0xFFu);
        uint32_t shift = header & 0x0Fu;
        if (shift > 12u)
            shift = 9u; // reserved shifts behave like 9 on hardware
        const uint32_t filter = std::min<uint32_t>((header >> 4u) & 0x07u, 4u);
        const int32_t positive = kFilterPositive[filter];
        const int32_t negative = kFilterNegative[filter];

        for (uint32_t i = 0; i < 28u; ++i)
        {
            const uint16_t word = block[1u + i / 4u];
            const uint16_t nibble = static_cast<uint16_t>((word >> ((i & 3u) * 4u)) & 0x0Fu);
            int32_t sample = static_cast<int16_t>(static_cast<uint16_t>(nibble << 12u)) >> shift;
            sample += (history.prev1 * positive + history.prev2 * negative + 32) >> 6;
            sample = clamp16(sample);
            history.prev2 = history.prev1;
            history.prev1 = sample;
            out[i] = static_cast<int16_t>(sample);
        }
    }

    IopSpu2::IopSpu2(std::span<uint8_t> iopRam)
        : m_iopRam(iopRam), m_ram(kRamWords)
    {
        reset();
    }

    void IopSpu2::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        m_cores = {};
        m_globals = {};
        m_irqInfo = 0u;
        m_admaFrame = 0u;
        m_events = 0u;
    }

    uint32_t IopSpu2::takeEvents() noexcept
    {
        const uint32_t events = m_events;
        m_events = 0u;
        return events;
    }

    int32_t IopSpu2::globalVolume(uint32_t reg) const
    {
        return decodeVolume(m_globals[reg / 2u]);
    }

    int32_t IopSpu2::plainVolume(uint32_t reg) const
    {
        return static_cast<int16_t>(m_globals[reg / 2u]);
    }

    uint16_t IopSpu2::read16(uint32_t phys)
    {
        const uint32_t offset = (phys - kBase) & ~1u;
        if (offset < kGlobalBase)
            return readCore(offset >> 10u, offset & 0x3FFu);
        if (offset == kRegIrqInfo)
        {
            // libsd's handler reads which core fired; the bits clear once read.
            const uint16_t info = m_irqInfo;
            m_irqInfo = 0u;
            return info;
        }
        return m_globals[(offset - kGlobalBase) / 2u];
    }

    void IopSpu2::write16(uint32_t phys, uint16_t value)
    {
        const uint32_t offset = (phys - kBase) & ~1u;
        if (offset < kGlobalBase)
        {
            writeCore(offset >> 10u, offset & 0x3FFu, value);
            return;
        }
        m_globals[(offset - kGlobalBase) / 2u] = value;
    }

    uint16_t IopSpu2::readCore(uint32_t coreIndex, uint32_t reg)
    {
        Core &core = m_cores[coreIndex];
        if (reg < kRegPmon)
        {
            const Voice &voice = core.voices[reg >> 4u];
            switch (reg & 0x0Fu)
            {
            case 0x0A:
                return static_cast<uint16_t>(voice.envelope);
            case 0x0C:
                return static_cast<uint16_t>(voice.volumeLeft >> 1);
            case 0x0E:
                return static_cast<uint16_t>(voice.volumeRight >> 1);
            default:
                return core.regs[reg / 2u];
            }
        }
        if (reg >= kRegVoiceAddr && reg < kRegVoiceAddrEnd)
        {
            const Voice &voice = core.voices[(reg - kRegVoiceAddr) / 12u];
            uint32_t address = 0u;
            switch ((reg - kRegVoiceAddr) % 12u)
            {
            case 0:
            case 2:
                address = voice.startAddress;
                break;
            case 4:
            case 6:
                address = voice.loopAddress;
                break;
            default:
                address = voice.blockAddress;
                break;
            }
            return ((reg - kRegVoiceAddr) % 4u) == 0u ? static_cast<uint16_t>(address >> 16u)
                                                     : static_cast<uint16_t>(address);
        }
        switch (reg)
        {
        case kRegAttr:
            return core.attr;
        case kRegIrqaHi:
            return static_cast<uint16_t>(core.irqAddress >> 16u);
        case kRegIrqaLo:
            return static_cast<uint16_t>(core.irqAddress);
        case kRegTsaHi:
            return static_cast<uint16_t>(core.transferAddress >> 16u);
        case kRegTsaLo:
            return static_cast<uint16_t>(core.transferAddress);
        case kRegStd:
        {
            const uint16_t value = m_ram[core.transferAddress];
            core.transferAddress = (core.transferAddress + 1u) & kRamMask;
            return value;
        }
        case kRegAdmas:
            return core.admas;
        case kRegEndxLo:
            return static_cast<uint16_t>(core.endFlags);
        case kRegEndxHi:
            return static_cast<uint16_t>(core.endFlags >> 16u);
        case kRegStatx:
            return core.statx;
        default:
            return core.regs[reg / 2u];
        }
    }

    void IopSpu2::writeCore(uint32_t coreIndex, uint32_t reg, uint16_t value)
    {
        Core &core = m_cores[coreIndex];
        core.regs[reg / 2u] = value;
        if (reg < kRegPmon)
        {
            Voice &voice = core.voices[reg >> 4u];
            switch (reg & 0x0Fu)
            {
            case 0x00:
                voice.volumeLeftReg = value;
                voice.volumeLeft = decodeVolume(value);
                break;
            case 0x02:
                voice.volumeRightReg = value;
                voice.volumeRight = decodeVolume(value);
                break;
            case 0x04:
                voice.pitch = std::min<uint16_t>(value, 0x3FFFu);
                break;
            case 0x06:
                voice.adsr1 = value;
                break;
            case 0x08:
                voice.adsr2 = value;
                break;
            case 0x0A:
                voice.envelope = value & 0x7FFF;
                break;
            default:
                break;
            }
            return;
        }
        if (reg >= kRegVoiceAddr && reg < kRegVoiceAddrEnd)
        {
            Voice &voice = core.voices[(reg - kRegVoiceAddr) / 12u];
            const uint32_t field = (reg - kRegVoiceAddr) % 12u;
            const bool high = (field % 4u) == 0u;
            const auto merge = [&](uint32_t current)
            {
                return high ? combineAddress(value, static_cast<uint16_t>(current))
                            : combineAddress(static_cast<uint16_t>(current >> 16u), value);
            };
            if (field < 4u)
            {
                voice.startAddress = merge(voice.startAddress);
            }
            else if (field < 8u)
            {
                // A loop address set by the driver wins over loop-start flags in the sample data.
                voice.loopAddress = merge(voice.loopAddress);
                voice.customLoop = true;
            }
            else
            {
                voice.nextAddress = merge(voice.nextAddress);
                voice.blockAddress = voice.nextAddress;
                voice.fresh = true;
            }
            return;
        }

        switch (reg)
        {
        case kRegAttr:
            core.attr = value;
            // libsd resets a core by clearing ATTR and then waits for STATX to read idle.
            if ((value & kAttrCoreEnable) == 0u)
                core.statx = 0u;
            if ((value & kAttrIrqEnable) == 0u)
                m_irqInfo = static_cast<uint16_t>(m_irqInfo & ~(4u << coreIndex));
            break;
        case kRegIrqaHi:
            core.irqAddress = combineAddress(value, static_cast<uint16_t>(core.irqAddress));
            break;
        case kRegIrqaLo:
            core.irqAddress = combineAddress(static_cast<uint16_t>(core.irqAddress >> 16u), value);
            break;
        case kRegKonLo:
            keyOn(core, value);
            break;
        case kRegKonHi:
            keyOn(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            break;
        case kRegKoffLo:
            keyOff(core, value);
            break;
        case kRegKoffHi:
            keyOff(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            break;
        case kRegTsaHi:
            core.transferAddress = combineAddress(value, static_cast<uint16_t>(core.transferAddress));
            break;
        case kRegTsaLo:
            core.transferAddress = combineAddress(static_cast<uint16_t>(core.transferAddress >> 16u), value);
            break;
        case kRegStd:
            m_ram[core.transferAddress] = value;
            checkIrqAll(core.transferAddress, 1u);
            core.transferAddress = (core.transferAddress + 1u) & kRamMask;
            break;
        case kRegAdmas:
            core.admas = value;
            if ((value & (1u << coreIndex)) == 0u)
                core.adma.active = false;
            break;
        case kRegEndxLo:
        case kRegEndxHi:
            core.endFlags = 0u;
            break;
        default:
            break;
        }
    }

    void IopSpu2::keyOn(Core &core, uint32_t mask)
    {
        for (uint32_t i = 0; i < kVoicesPerCore; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            Voice &voice = core.voices[i];
            voice.phase = Phase::Attack;
            voice.envelope = 0;
            voice.envelopeCounter = 0u;
            voice.nextAddress = voice.startAddress;
            voice.blockAddress = voice.startAddress;
            voice.customLoop = false;
            voice.fresh = true;
            voice.blockFlags = 0u;
            voice.pitchCounter = 0u;
            voice.sampleIndex = 28u;
            voice.history = {};
            voice.previous = 0;
            voice.current = 0;
            core.endFlags &= ~(1u << i);
        }
    }

    void IopSpu2::keyOff(Core &core, uint32_t mask)
    {
        for (uint32_t i = 0; i < kVoicesPerCore; ++i)
        {
            if ((mask & (1u << i)) != 0u && core.voices[i].phase != Phase::Off)
            {
                core.voices[i].phase = Phase::Release;
                core.voices[i].envelopeCounter = 0u;
            }
        }
    }

    void IopSpu2::checkIrq(uint32_t coreIndex, uint32_t start, uint32_t count)
    {
        Core &core = m_cores[coreIndex];
        if ((core.attr & kAttrIrqEnable) == 0u || (m_irqInfo & (4u << coreIndex)) != 0u)
            return;
        const uint32_t distance = (core.irqAddress - start) & kRamMask;
        if (distance >= count)
            return;
        m_irqInfo = static_cast<uint16_t>(m_irqInfo | (4u << coreIndex));
        m_events |= EventIrq;
    }

    void IopSpu2::checkIrqAll(uint32_t start, uint32_t count)
    {
        // Either core's IRQ address matches accesses made on behalf of both cores.
        checkIrq(0u, start, count);
        checkIrq(1u, start, count);
    }

    void IopSpu2::loadBlock(uint32_t coreIndex, Voice &voice, uint32_t voiceIndex)
    {
        Core &core = m_cores[coreIndex];
        if (!voice.fresh)
        {
            if ((voice.blockFlags & kFlagLoopEnd) != 0u)
            {
                core.endFlags |= 1u << voiceIndex;
                voice.nextAddress = voice.loopAddress;
                if ((voice.blockFlags & kFlagLoopRepeat) == 0u)
                {
                    // End without repeat: the voice is silenced at once, not released.
                    voice.phase = Phase::Off;
                    voice.envelope = 0;
                }
            }
            else
            {
                voice.nextAddress = (voice.blockAddress + 8u) & kRamMask;
            }
        }
        voice.fresh = false;
        voice.blockAddress = voice.nextAddress & kRamMask & ~7u;

        uint16_t block[8];
        for (uint32_t i = 0; i < 8u; ++i)
            block[i] = m_ram[(voice.blockAddress + i) & kRamMask];
        voice.blockFlags = static_cast<uint8_t>(block[0] >> 8u);
        if ((voice.blockFlags & kFlagLoopStart) != 0u && !voice.customLoop)
            voice.loopAddress = voice.blockAddress;
        checkIrqAll(voice.blockAddress, 8u);
        decodeAdpcmBlock(block, voice.samples.data(), voice.history);
        voice.sampleIndex = 0u;
    }

    int32_t IopSpu2::nextSample(uint32_t coreIndex, Voice &voice, uint32_t voiceIndex)
    {
        if (voice.sampleIndex >= 28u)
            loadBlock(coreIndex, voice, voiceIndex);
        return voice.samples[voice.sampleIndex++];
    }

    void IopSpu2::tickEnvelope(Voice &voice)
    {
        const int32_t sustainLevel = static_cast<int32_t>(((voice.adsr1 & 0x0Fu) + 1u) * 0x800u);
        if (voice.phase == Phase::Decay && voice.envelope <= sustainLevel)
        {
            voice.phase = Phase::Sustain;
            voice.envelopeCounter = 0u;
        }

        uint32_t rate = 0u;
        bool decrease = false;
        bool exponential = false;
        switch (voice.phase)
        {
        case Phase::Attack:
            rate = (voice.adsr1 >> 8u) & 0x7Fu;
            exponential = (voice.adsr1 & 0x8000u) != 0u;
            break;
        case Phase::Decay:
            rate = ((voice.adsr1 >> 4u) & 0x0Fu) << 2u;
            decrease = true;
            exponential = true;
            break;
        case Phase::Sustain:
            rate = (voice.adsr2 >> 6u) & 0x7Fu;
            decrease = (voice.adsr2 & 0x4000u) != 0u;
            exponential = (voice.adsr2 & 0x8000u) != 0u;
            break;
        case Phase::Release:
            rate = (voice.adsr2 & 0x1Fu) << 2u;
            decrease = true;
            exponential = (voice.adsr2 & 0x0020u) != 0u;
            break;
        case Phase::Off:
            return;
        }

        // Envelope timing as documented for the PS1 SPU, which the SPU2 voices keep.
        const int32_t shift = static_cast<int32_t>(rate >> 2u);
        const int32_t stepBits = static_cast<int32_t>(rate & 3u);
        int32_t step = decrease ? (-8 + stepBits) : (7 - stepBits);
        uint32_t cycles = 1u << std::min(std::max(0, shift - 11), 30);
        step = static_cast<int32_t>(static_cast<uint32_t>(step) << std::max(0, 11 - shift));
        if (exponential && !decrease && voice.envelope > 0x6000)
            cycles *= 4u;
        if (exponential && decrease)
            step = (step * voice.envelope) >> 15;

        if (++voice.envelopeCounter < cycles)
            return;
        voice.envelopeCounter = 0u;
        voice.envelope = std::clamp(voice.envelope + step, 0, 0x7FFF);

        switch (voice.phase)
        {
        case Phase::Attack:
            if (voice.envelope >= 0x7FFF)
            {
                voice.phase = Phase::Decay;
                voice.envelopeCounter = 0u;
            }
            break;
        case Phase::Decay:
            if (voice.envelope <= sustainLevel)
            {
                voice.phase = Phase::Sustain;
                voice.envelopeCounter = 0u;
            }
            break;
        case Phase::Release:
            if (voice.envelope == 0)
                voice.phase = Phase::Off;
            break;
        default:
            break;
        }
    }

    bool IopSpu2::startDma(uint32_t coreIndex, uint32_t madr, uint32_t bytes, bool toSpu)
    {
        Core &core = m_cores[coreIndex & 1u];
        madr &= 0x1FFFFFu;
        if (toSpu && (core.admas & (1u << coreIndex)) != 0u)
        {
            core.adma = {true, madr, bytes};
            return false;
        }

        const uint32_t available = madr < m_iopRam.size() ? static_cast<uint32_t>(m_iopRam.size()) - madr : 0u;
        const uint32_t words = std::min(bytes, available) / 2u;
        uint8_t *iop = m_iopRam.data() + madr;
        for (uint32_t i = 0; i < words; ++i)
        {
            const uint32_t address = (core.transferAddress + i) & kRamMask;
            if (toSpu)
                std::memcpy(&m_ram[address], iop + i * 2u, 2u);
            else
                std::memcpy(iop + i * 2u, &m_ram[address], 2u);
        }
        checkIrqAll(core.transferAddress, words);
        core.transferAddress = (core.transferAddress + words) & kRamMask;
        // libsd's DMA handler spins until the core reports the transfer drained.
        core.statx |= kStatxDmaReady;
        return true;
    }

    void IopSpu2::pullAdmaBlock(uint32_t coreIndex)
    {
        Core &core = m_cores[coreIndex];
        core.inputLeft.fill(0);
        core.inputRight.fill(0);
        if ((core.admas & (1u << coreIndex)) == 0u || !core.adma.active)
            return;

        // Each block is 256 left samples followed by 256 right samples.
        constexpr uint32_t kBlockBytes = kAdmaBlockFrames * 4u;
        const uint32_t bytes = std::min(core.adma.remaining, kBlockBytes);
        const uint32_t address = core.adma.address;
        const auto copy = [&](uint32_t offset, std::array<int16_t, kAdmaBlockFrames> &target)
        {
            const uint32_t length = std::min<uint32_t>(bytes > offset ? bytes - offset : 0u, kBlockBytes / 2u);
            if (address + offset + length <= m_iopRam.size())
                std::memcpy(target.data(), m_iopRam.data() + address + offset, length);
        };
        copy(0u, core.inputLeft);
        copy(kBlockBytes / 2u, core.inputRight);

        // Mirror the block into the core's input area so IRQ addresses there fire like on hardware.
        const uint32_t base = 0x2000u + coreIndex * 0x400u + core.admaHalf * 0x100u;
        std::memcpy(&m_ram[base], core.inputLeft.data(), kBlockBytes / 2u);
        std::memcpy(&m_ram[base + 0x200u], core.inputRight.data(), kBlockBytes / 2u);
        checkIrqAll(base, 0x100u);
        checkIrqAll(base + 0x200u, 0x100u);
        core.admaHalf ^= 1u;

        core.adma.address += bytes;
        core.adma.remaining -= bytes;
        if (core.adma.remaining == 0u)
        {
            core.adma.active = false;
            core.statx |= kStatxDmaReady;
            m_events |= coreIndex == 0u ? EventDmaDone0 : EventDmaDone1;
        }
    }

    void IopSpu2::generate(uint32_t frames, std::vector<int16_t> &out)
    {
        out.reserve(out.size() + frames * 2u);
        for (uint32_t frame = 0; frame < frames; ++frame)
        {
            if (m_admaFrame == 0u)
            {
                pullAdmaBlock(0u);
                pullAdmaBlock(1u);
            }

            int32_t external[2] = {0, 0};
            int32_t result[2] = {0, 0};
            for (uint32_t coreIndex = 0; coreIndex < 2u; ++coreIndex)
            {
                Core &core = m_cores[coreIndex];
                const uint32_t vmixL = core.regs[kRegVmixL / 2u] | (static_cast<uint32_t>(core.regs[kRegVmixL / 2u + 1u]) << 16u);
                const uint32_t vmixR = core.regs[kRegVmixR / 2u] | (static_cast<uint32_t>(core.regs[kRegVmixR / 2u + 1u]) << 16u);
                int32_t dryL = 0;
                int32_t dryR = 0;
                for (uint32_t i = 0; i < kVoicesPerCore; ++i)
                {
                    Voice &voice = core.voices[i];
                    if (voice.phase == Phase::Off)
                        continue;

                    voice.pitchCounter += voice.pitch;
                    while (voice.pitchCounter >= 0x1000u && voice.phase != Phase::Off)
                    {
                        voice.pitchCounter -= 0x1000u;
                        voice.previous = voice.current;
                        voice.current = nextSample(coreIndex, voice, i);
                    }
                    if (voice.phase == Phase::Off)
                        continue;

                    const int32_t fraction = static_cast<int32_t>(voice.pitchCounter);
                    const int32_t sample = voice.previous + (((voice.current - voice.previous) * fraction) >> 12);
                    const int32_t value = (sample * voice.envelope) >> 15;
                    tickEnvelope(voice);
                    if ((vmixL & (1u << i)) != 0u)
                        dryL += (value * voice.volumeLeft) >> 15;
                    if ((vmixR & (1u << i)) != 0u)
                        dryR += (value * voice.volumeRight) >> 15;
                }

                const uint32_t volumes = kCoreVolumeStride * coreIndex;
                const uint16_t mmix = core.regs[kRegMmix / 2u];
                const int32_t inputL = (core.inputLeft[m_admaFrame] * plainVolume(volumes + kRegBvolL)) >> 15;
                const int32_t inputR = (core.inputRight[m_admaFrame] * plainVolume(volumes + kRegBvolR)) >> 15;
                const int32_t extL = (external[0] * plainVolume(volumes + kRegAvolL)) >> 15;
                const int32_t extR = (external[1] * plainVolume(volumes + kRegAvolR)) >> 15;

                int32_t left = 0;
                int32_t right = 0;
                if (mmix & 0x0800u)
                    left += clamp16(dryL);
                if (mmix & 0x0400u)
                    right += clamp16(dryR);
                if (mmix & 0x0080u)
                    left += inputL;
                if (mmix & 0x0040u)
                    right += inputR;
                if (mmix & 0x0008u)
                    left += extL;
                if (mmix & 0x0004u)
                    right += extR;

                // Core 0's output feeds core 1's external input; core 1's output is the DAC.
                const int32_t masteredL = clamp16((clamp16(left) * globalVolume(volumes + kRegMvolL)) >> 15);
                const int32_t masteredR = clamp16((clamp16(right) * globalVolume(volumes + kRegMvolR)) >> 15);
                external[0] = masteredL;
                external[1] = masteredR;
                result[0] = masteredL;
                result[1] = masteredR;
            }

            out.push_back(static_cast<int16_t>(result[0]));
            out.push_back(static_cast<int16_t>(result[1]));
            m_admaFrame = (m_admaFrame + 1u) % kAdmaBlockFrames;
        }
    }
}
