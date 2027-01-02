/**
 * @file StageNetworkSync.h
 * @brief Low-latency UDP Stage Network & FOH Sync engine (port 47788, magic 'RGMX').
 *
 * Protocol & Architecture:
 * - Authentication: SipHash-2-4 keyed from Band Name (SSID) + Passphrase (PSK) isolates bands
 *   on shared LANs. Signatures are verified BEFORE any Master role switch or session-key update.
 * - Clock Sync: NTP-style Master beacon carries BPM, time signature, beat index/serial, and
 *   sample rate; incompatible Slaves drop audio cleanly while remaining clock/MIDI-locked.
 * - Audio Transport:
 *   * Unicast (default, Plug & Play): up to 8 audio Slaves (16 clock Slaves), 2..8 ch.
 *   * Multicast IGMP (Live Stage LAN only): 239.255.x.y, unlimited Slaves, 16/24/32-bit, up to 32 ch.
 * - Adaptive Jitter Buffer: TemplatedAudioRingBuffer corrects clock drift smoothly via tiny
 *   linear fractional resampling (+-400 ppm) only when buffer error exceeds +-384 samples.
 * - Return Audio (Slave -> Master): Fixed 8-channel slices (max 8 Slaves) prevent live graph shifts.
 */

#pragma once
#include <JuceHeader.h>
#include <array>
#include <vector>
#include <atomic>
#include <map>
#include <memory>
#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <winsock2.h>
 #include <ws2tcpip.h>
 #include <iphlpapi.h>
 #pragma comment(lib, "iphlpapi.lib")
#else
 #include <sys/socket.h>
 #include <netinet/in.h>
 #include <netinet/ip.h>
 #include <ifaddrs.h>
 #include <arpa/inet.h>
#endif

/// @brief SipHash-2-4 helpers deriving band hashes, secrets, and 128-bit per-epoch session keys.
struct StageCrypto
{
    static inline uint64_t rotl64 (uint64_t x, int b) noexcept { return (x << b) | (x >> (64 - b)); }

    /// @brief Compact SipHash-2-4 PRF used for band isolation, key derivation, and UDP packet MACs.
    static uint64_t sipHash24 (uint64_t k0, uint64_t k1, const void* data, size_t len) noexcept
    {
        uint64_t v0 = 0x736f6d6570736575ULL ^ k0, v1 = 0x646f72616e646f6dULL ^ k1;
        uint64_t v2 = 0x6c7967656e657261ULL ^ k0, v3 = 0x7465646279746573ULL ^ k1;
        auto sipRound = [&]() noexcept {
            v0 += v1; v1 = rotl64 (v1, 13); v1 ^= v0; v0 = rotl64 (v0, 32);
            v2 += v3; v3 = rotl64 (v3, 16); v3 ^= v2;
            v0 += v3; v3 = rotl64 (v3, 21); v3 ^= v0;
            v2 += v1; v1 = rotl64 (v1, 17); v1 ^= v2; v2 = rotl64 (v2, 32);
        };
        const auto* bytes = static_cast<const uint8_t*> (data);
        size_t blocks = len / 8;
        for (size_t i = 0; i < blocks; ++i) {
            uint64_t m = 0;
            std::memcpy (&m, bytes + i * 8, 8);
            v3 ^= m; sipRound(); sipRound(); v0 ^= m;
        }
        uint64_t b = (uint64_t) len << 56;
        const uint8_t* tail = bytes + blocks * 8;
        switch (len & 7) {
            case 7: b |= (uint64_t) tail[6] << 48; [[fallthrough]];
            case 6: b |= (uint64_t) tail[5] << 40; [[fallthrough]];
            case 5: b |= (uint64_t) tail[4] << 32; [[fallthrough]];
            case 4: b |= (uint64_t) tail[3] << 24; [[fallthrough]];
            case 3: b |= (uint64_t) tail[2] << 16; [[fallthrough]];
            case 2: b |= (uint64_t) tail[1] << 8;  [[fallthrough]];
            case 1: b |= (uint64_t) tail[0];       break;
            default: break;
        }
        v3 ^= b; sipRound(); sipRound(); v0 ^= b;
        v2 ^= 0xff; sipRound(); sipRound(); sipRound(); sipRound();
        return v0 ^ v1 ^ v2 ^ v3;
    }

    static uint64_t computeBandHash (const juce::String& ssid, const juce::String& pass)
    {
        juce::String combo = ssid.trim() + ":" + pass;
        auto utf8 = combo.toRawUTF8();
        return sipHash24 (0x52474d5842414e44ULL, 0x4c49564553594e43ULL, utf8, std::strlen (utf8));
    }

    static uint64_t computeBandSecret (const juce::String& ssid, const juce::String& pass)
    {
        juce::String combo = "SEC:" + ssid.trim() + ":" + pass;
        auto utf8 = combo.toRawUTF8();
        return sipHash24 (0x5345435245544b45ULL, 0x5952474d5850534bULL, utf8, std::strlen (utf8));
    }

    static juce::String getMulticastIpForHash (uint64_t bHash)
    {
        int b2 = 1 + (int) ((bHash >> 8) & 0xFE);
        int b3 = 1 + (int) (bHash & 0xFE);
        return "239.255." + juce::String (b2) + "." + juce::String (b3);
    }

    static void deriveSessionKeys (uint64_t bandSecret, uint64_t token, uint32_t epoch, uint64_t& outK0, uint64_t& outK1) noexcept
    {
        uint64_t msg[2] = { token, (uint64_t) epoch };
        outK0 = sipHash24 (bandSecret, 0x13579bdf2468ace0ULL, msg, sizeof (msg));
        outK1 = sipHash24 (0x0eca8642fdb97531ULL, bandSecret, msg, sizeof (msg));
    }
};
struct BandCredential
{
    juce::String bandName { "Rig-01" };
    juce::String passphrase { "stage" };
    bool enabled = true;
    uint64_t getHash() const   { return StageCrypto::computeBandHash (bandName, passphrase); }
    uint64_t getSecret() const { return StageCrypto::computeBandSecret (bandName, passphrase); }
};

struct BandRuntimeStatus
{
    bool masterOnline = false;
    bool masterMulticast = false;
    int masterBitDepth = 16;
    int masterChannels = 2;
    juce::String masterIp;
    juce::String masterName;
    uint32_t masterEpoch = 0;
    uint16_t masterPriority = 10;
    double masterSampleRate = 48000.0;
    double masterBpm = 120.0;
    int masterNum = 4, masterDen = 2;
    juce::int64 lastSeenMs = 0;
};

struct SlaveDisplayEntry
{
    uint64_t uuid = 0;
    juce::String name;
    juce::String ip;
    double sampleRate = 0.0;
    int state = 0;          // 0=Online Audio, 1=Unreachable, 2=Rejected Max 8/16, 3=SR Mismatch (Clock/MIDI Only), 4=Audio Full (Clock/MIDI Only)
    int returnChannels = 0; // 0, 2, 4, 6, or 8 (Slave -> Master)
};

#pragma pack(push, 1)
struct StagePacketHeader
{
    uint32_t magic;        // 'RGMX' = 0x584D4752
    uint8_t  pktType;      // 2=CLOCK_SYNC, 3=MIDI_EVENT, 4=MASTER_AUDIO, 5=SLAVE_HELLO, 6=SLAVE_RETURN_AUDIO
    uint8_t  flags;        // pktType 2: bit0=clickActive, bit1=multicast | pktType 4/6: numCh
    uint16_t payloadBytes;
    uint64_t bandHash;
    uint64_t sessionToken;
    uint64_t seqNum;
    uint64_t sipTag;
};

struct StageAudioChunkHeader
{
    uint8_t bitDepth;      // 16, 24, or 32 (float)
    uint8_t startCh;       // Starting channel in bus (0, 8, 16, 24)
    uint8_t chunkCh;       // Channel count in this UDP fragment
    uint8_t numFrames;     // Samples per channel (64)
};

struct StageReturnGrantEntry
{
    uint64_t slaveUUID;
    uint8_t  grantedChannels; // 0, 2, 4, 6, or 8
    uint8_t  reserved;
};

struct StageMasterPayload
{
    uint64_t nodeUUID;
    uint32_t masterEpoch;
    uint16_t masterPriority;
    uint16_t timeSigDen;
    uint16_t timeSigNum;
    uint16_t activeChannels; // 2..32
    double   bpm;
    double   sampleRate;
    double   beatPhase;
    uint32_t beatIndex;
    uint32_t resetCounter;
    char     masterName[24];
    uint8_t  bitDepth;       // 16, 24, or 32
    uint8_t  transportMode;  // 0 = Unicast (default), 1 = Multicast
    uint8_t  grantCount;     // 0..8
    uint8_t  reservedPad;
    StageReturnGrantEntry grants[8];
};

struct StageMidiPayload
{
    uint8_t msgLen;
    uint8_t data[16];
};

struct StageHelloPayload
{
    char    nodeName[24];
    double  sampleRate;
    uint8_t activeReturnCh;
    uint8_t reserved[3];
};
#pragma pack(pop)
template <int MaxCh>
/// @brief Lock-free single-producer/single-consumer audio jitter ring buffer for network streams.
class TemplatedAudioRingBuffer
{
public:
    static constexpr int capacitySamples = 131072; // ~1.48s @ 88.2kHz
    static constexpr int maxChannels = MaxCh;

    void reset() noexcept
    {
        writePos.store (0, std::memory_order_relaxed);
        readPos.store  (0, std::memory_order_relaxed);
        fracOffset = 0.0;
        wasUnderrun = true;
        for (auto& ch : chBuf) ch.fill (0.0f);
    }

    int getAvailableSamples() const noexcept
    {
        int w = writePos.load (std::memory_order_acquire);
        int r = readPos.load  (std::memory_order_acquire);
        return (w - r + capacitySamples) & (capacitySamples - 1);
    }

    /// @brief Multi-chunk network producer: advances writePos strictly when isLastChunk == true
    ///        so fragmented UDP audio blocks (8 ch 24-bit or 32 ch Multicast) stay sample-aligned.
    void pushMulti (const float* const* srcPtrs, int numCh, int numSamples, int startChOffset = 0, bool isLastChunk = true) noexcept
    {
        int w = writePos.load (std::memory_order_relaxed);
        int active = juce::jlimit (0, maxChannels - startChOffset, numCh);
        for (int i = 0; i < numSamples; ++i) {
            for (int c = 0; c < active; ++c)
                chBuf[(size_t) (startChOffset + c)][(size_t) w] = (srcPtrs != nullptr && srcPtrs[c] != nullptr) ? srcPtrs[c][i] : 0.0f;
            w = (w + 1) & (capacitySamples - 1);
        }
        if (isLastChunk)
            writePos.store (w, std::memory_order_release);
    }

    void pushAllChannels (const float* const* srcPtrs, int numCh, int numSamples) noexcept
    {
        int w = writePos.load (std::memory_order_relaxed);
        int active = juce::jlimit (0, maxChannels, numCh);
        for (int i = 0; i < numSamples; ++i) {
            for (int c = 0; c < active; ++c)
                chBuf[(size_t) c][(size_t) w] = (srcPtrs != nullptr && srcPtrs[c] != nullptr) ? srcPtrs[c][i] : 0.0f;
            for (int c = active; c < maxChannels; ++c)
                chBuf[(size_t) c][(size_t) w] = 0.0f;
            w = (w + 1) & (capacitySamples - 1);
        }
        writePos.store (w, std::memory_order_release);
    }

    int popRawMulti (float* const* destPtrs, int numCh, int numSamples) noexcept
    {
        if (getAvailableSamples() < numSamples) return 0;
        int r = readPos.load (std::memory_order_relaxed);
        int active = juce::jlimit (0, maxChannels, numCh);
        for (int i = 0; i < numSamples; ++i) {
            for (int c = 0; c < active; ++c)
                if (destPtrs != nullptr && destPtrs[c] != nullptr)
                    destPtrs[c][i] = chBuf[(size_t) c][(size_t) r];
            r = (r + 1) & (capacitySamples - 1);
        }
        readPos.store (r, std::memory_order_release);
        return numSamples;
    }

    /**
     * @brief Audio-thread consumer with adaptive jitter recovery and gentle clock-drift tracking.
     *        Within +-384 samples of targetJitterSamples copies bit-for-bit; outside applies
     *        linear interpolation capped at +-0.04% (+-400 ppm) to avoid audible pitch wobble.
     */
    int popMulti (float* const* destPtrs, int numCh, int numSamples, int targetJitterSamples) noexcept
    {
        int active = juce::jlimit (0, maxChannels, numCh);
        auto clearDest = [&]() noexcept {
            for (int c = 0; c < active; ++c)
                if (destPtrs != nullptr && destPtrs[c] != nullptr)
                    juce::FloatVectorOperations::clear (destPtrs[c], numSamples);
        };

        int effectiveTarget = std::max (targetJitterSamples, numSamples * 3);
        int avail = getAvailableSamples();
        int r = readPos.load (std::memory_order_relaxed);

        if (wasUnderrun) {
            if (avail < effectiveTarget) { clearDest(); return 0; }
            int w = writePos.load (std::memory_order_acquire);
            r = (w - effectiveTarget + capacitySamples) & (capacitySamples - 1);
            fracOffset = 0.0;
            wasUnderrun = false;
        }

        if (avail < numSamples + 4) {
            wasUnderrun = true;
            clearDest();
            return 0;
        }

        if (avail > effectiveTarget + 1024) {
            int w = writePos.load (std::memory_order_acquire);
            r = (w - effectiveTarget + capacitySamples) & (capacitySamples - 1);
            avail = effectiveTarget;
            fracOffset = 0.0;
        }

        double error = (double) (avail - effectiveTarget);
        if (std::abs (error) < 384.0) {
            for (int i = 0; i < numSamples; ++i) {
                for (int c = 0; c < active; ++c)
                    if (destPtrs != nullptr && destPtrs[c] != nullptr)
                        destPtrs[c][i] = chBuf[(size_t) c][(size_t) r];
                r = (r + 1) & (capacitySamples - 1);
            }
        } else {
            double step = 1.0 + juce::jlimit (-0.0004, 0.0004, error * 0.0000004);
            for (int i = 0; i < numSamples; ++i) {
                int rNext = (r + 1) & (capacitySamples - 1);
                float f = (float) fracOffset;
                for (int c = 0; c < active; ++c)
                    if (destPtrs != nullptr && destPtrs[c] != nullptr)
                        destPtrs[c][i] = chBuf[(size_t) c][(size_t) r] + f * (chBuf[(size_t) c][(size_t) rNext] - chBuf[(size_t) c][(size_t) r]);

                fracOffset += step;
                while (fracOffset >= 1.0) {
                    fracOffset -= 1.0;
                    r = (r + 1) & (capacitySamples - 1);
                }
            }
        }
        readPos.store (r, std::memory_order_release);
        return numSamples;
    }

private:
    std::array<std::array<float, capacitySamples>, maxChannels> chBuf {};
    std::atomic<int> writePos { 0 }, readPos { 0 };
    double fracOffset = 0.0;
    bool wasUnderrun = true;
};

using NetworkAudioRingBuffer   = TemplatedAudioRingBuffer<32>;
using SlaveReturnRingBuffer    = TemplatedAudioRingBuffer<8>;

struct SlaveReturnChannelSlot
{
    uint64_t slaveUUID = 0;
    juce::String slaveName;
    int numChannels = 0; // 0, 2, 4, 6, or 8
    bool reservedForSession = false;
    std::unique_ptr<SlaveReturnRingBuffer> ring = std::make_unique<SlaveReturnRingBuffer>();
};

/// @brief Background UDP transport orchestrating Master election, FOH multi-band mode, audio, clock, and MIDI.
class StageNetworkSyncEngine : private juce::Thread
{
public:
    /// @brief Jitter buffer presets: Live Stage (~4-6 ms), TV/Video (~45 ms), Home CPL (350-1000 ms).
    enum LatencyProfile { ProfileLiveStage = 0, ProfileTvVideo = 1, ProfileHomeCpl = 2 };
    enum TransportMode  { TransportUnicast = 0, TransportMulticast = 1 };
    static constexpr int udpPort = 47788;

    bool networkEnabled = false;
    bool allowWifiInterfaces = false;
    bool fohModeForced = false;
    bool allowMidiInFoh = false;
    static constexpr int maxUnicastSlaves    = 8;
    static constexpr int maxTotalClockSlaves = 16;
    static constexpr int maxReturnSlaves     = 8;

    int transportMode = TransportUnicast;   // Unicast by default (100% plug & play)
    int preferredBitDepth = 16;             // 16, 24, or 32 (float)
    int latencyProfile = ProfileLiveStage;
    std::atomic<int> homeBufferMs { 500 };
    int preferredMasterChannels = 2;        // 2, 4, 6, 8 (Unicast) or up to 16, 24, 32 (Multicast)
    uint16_t masterPriority = 10;
    juce::String localNodeName { juce::SystemStats::getComputerName().substring (0, 22) };
    juce::String selectedInterfaceIp;

    void setLocalNodeName (const juce::String& newName)
    {
        const juce::SpinLock::ScopedLockType sl (stateLock);
        localNodeName = newName.trim().substring (0, 22);
    }

    juce::String getLocalNodeName() const
    {
        const juce::SpinLock::ScopedLockType sl (stateLock);
        return localNodeName;
    }

    std::vector<BandCredential> bands;
    int activeBandIndex = 0;

    std::atomic<bool> isMasterRole { false };
    std::atomic<bool> isSyncedToMaster { false };
    std::atomic<bool> netClickActive { false };
    std::atomic<int> activeNetChannels { 2 };
    std::atomic<int> activeBitDepth { 16 };
    std::atomic<int> activeTransportMode { TransportUnicast };
    std::atomic<double> netBpm { 120.0 };
    std::atomic<int> netNum { 4 }, netDen { 2 };
    std::atomic<int> netBeatIndex { 0 };
    std::atomic<uint32_t> netBeatSerial { 0 };
    std::atomic<double> localHardwareSampleRate { 48000.0 };
    std::atomic<double> detectedMasterSampleRate { 0.0 };
    std::atomic<bool> localSlaveSrMismatch { false };
    std::atomic<int> slaveGrantedReturnChannels { 0 };
    std::atomic<int> slaveReservedReturnChannels { 0 };
    std::atomic<uint64_t> txBytesAccum { 0 }, rxBytesAccum { 0 };

    NetworkAudioRingBuffer audioRing;
    NetworkAudioRingBuffer txAudioRing;
    SlaveReturnRingBuffer  slaveReturnTxRing;
    std::array<SlaveReturnChannelSlot, maxReturnSlaves> masterReturnSlots;

    std::function<void (double newMasterSampleRate)> onMasterSampleRateChanged;
    std::function<void (int newMasterChannels)> onMasterChannelsChanged;
    std::function<void (int newReturnChannels)> onSlaveReturnGrantChanged;
    std::function<void()> onMasterReturnTopologyChanged;
    std::function<void (const juce::MidiMessage&)> onIncomingNetworkMidi;

    StageNetworkSyncEngine() : Thread ("RigMatrix_StageNet")
    {
        juce::Random rng;
        localNodeUUID = ((uint64_t) (uint32_t) rng.nextInt() << 32) | (uint64_t) (uint32_t) rng.nextInt();
        BandCredential def;
        def.bandName = "Rig-" + juce::String (rng.nextInt ({ 1000, 9999 }));
        def.passphrase = "stage";
        bands.push_back (def);
    }

    ~StageNetworkSyncEngine() override { stopNetwork(); }

    /// @brief Multicast IGMP is permitted solely on wired Live Stage LANs (disabled on Wi-Fi / TV / Home).
    bool isMulticastAllowedNow() const noexcept
    {
        return !allowWifiInterfaces && (latencyProfile == ProfileLiveStage);
    }

    int sanitizeChannelsForTransport (int ch, int mode) const noexcept
    {
        if (mode == TransportMulticast) {
            if (ch == 2 || ch == 4 || ch == 6 || ch == 8 || ch == 16 || ch == 24 || ch == 32) return ch;
            return juce::jlimit (2, 32, ch);
        }
        if (ch == 2 || ch == 4 || ch == 6 || ch == 8) return ch;
        return 8;
    }

    std::vector<int> getEnabledBandIndices() const
    {
        std::vector<int> res;
        for (int i = 0; i < (int) bands.size(); ++i)
            if (bands[(size_t) i].enabled)
                res.push_back (i);
        return res;
    }

    int getSingleEnabledBandIndex() const
    {
        auto en = getEnabledBandIndices();
        return (en.size() == 1) ? en[0] : -1;
    }

    bool isFohMultiBandMode() const { return fohModeForced || (getEnabledBandIndices().size() > 1); }

    int getTargetJitterSamples (double sr) const noexcept
    {
        double safeSr = (sr > 8000.0) ? sr : 48000.0;
        if (latencyProfile == ProfileTvVideo) return juce::jlimit (1024, 16384, juce::roundToInt (safeSr * 0.050));
        if (latencyProfile == ProfileHomeCpl) {
            double sec = juce::jlimit (350, 1000, homeBufferMs.load (std::memory_order_relaxed)) * 0.001;
            return juce::jlimit (4096, 110000, juce::roundToInt (safeSr * sec));
        }
        return juce::jlimit (128, 2048, juce::roundToInt (safeSr * 0.0055));
    }

    int getRequiredHardwareBufferSize() const noexcept
    {
        if (isMasterRole.load()) return 0;
        if (latencyProfile == ProfileTvVideo) return 512;
        if (latencyProfile == ProfileHomeCpl) return 1024;
        return 0;
    }

    void startNetwork()
    {
        stopNetwork();
        if (!networkEnabled || bands.empty()) return;
        if (isFohMultiBandMode()) isMasterRole.store (false);
        if (!isMulticastAllowedNow() && transportMode == TransportMulticast)
            transportMode = TransportUnicast;

        socket = std::make_unique<juce::DatagramSocket> (true);
        if (!socket->bindToPort (udpPort)) {
            socket.reset();
            return;
        }
        if (auto rawHandle = socket->getRawSocketHandle(); rawHandle >= 0) {
            int dscpEf = (46 << 2) | 0x10;
            setsockopt ((int) rawHandle, IPPROTO_IP, IP_TOS, (const char*) &dscpEf, sizeof (dscpEf));
           #ifdef SO_PRIORITY
            int prio = 6;
            setsockopt ((int) rawHandle, SOL_SOCKET, SO_PRIORITY, (const char*) &prio, sizeof (prio));
           #endif
            int rcvBuf = 524288;
            setsockopt ((int) rawHandle, SOL_SOCKET, SO_RCVBUF, (const char*) &rcvBuf, sizeof (rcvBuf));
            unsigned char ttl = 1;
            setsockopt ((int) rawHandle, IPPROTO_IP, IP_MULTICAST_TTL, (const char*) &ttl, sizeof (ttl));
            unsigned char loop = 0;
            setsockopt ((int) rawHandle, IPPROTO_IP, IP_MULTICAST_LOOP, (const char*) &loop, sizeof (loop));
        }
        joinedMulticastIp.clear();
        audioRing.reset(); txAudioRing.reset(); slaveReturnTxRing.reset();
        for (auto& s : masterReturnSlots) { s.slaveUUID = 0; s.ring->reset(); }
        startThread (Priority::high);
    }

    void stopNetwork()
    {
        isMasterRole.store (false);
        isSyncedToMaster.store (false);
        localSlaveSrMismatch.store (false);
        slaveGrantedReturnChannels.store (0);
        signalThreadShouldExit();
        if (socket != nullptr) socket->shutdown();
        stopThread (500);
        {
            const juce::SpinLock::ScopedLockType txSl (socketLock);
            socket.reset();
            joinedMulticastIp.clear();
        }
        detectedMasterSampleRate.store (0.0);
    }

    void promoteToMaster()
    {
        int singleIdx = getSingleEnabledBandIndex();
        if (isFohMultiBandMode() || singleIdx < 0) return;
        const juce::SpinLock::ScopedLockType sl (stateLock);
        activeBandIndex = singleIdx;
        uint64_t bHash   = bands[(size_t) singleIdx].getHash();
        uint64_t bSecret = bands[(size_t) singleIdx].getSecret();
        if (bandStatuses.count (bHash) && bandStatuses[bHash].masterOnline && bandStatuses[bHash].masterPriority < masterPriority)
            return;
        uint32_t observedEp = bandStatuses.count (bHash) ? bandStatuses[bHash].masterEpoch : 0;
        currentEpoch = std::max (currentEpoch, observedEp) + 1;
        juce::Random rng;
        currentToken = ((uint64_t) (uint32_t) rng.nextInt() << 32) | (uint64_t) (uint32_t) rng.nextInt();
        StageCrypto::deriveSessionKeys (bSecret, currentToken, currentEpoch, sipK0, sipK1);
        txSeqNum.store (1, std::memory_order_relaxed);
        knownSlavesByUuid.clear();
        txAudioRing.reset();
        audioRing.reset();
        slaveReturnTxRing.reset();
        for (auto& s : masterReturnSlots) { s.slaveUUID = 0; s.ring->reset(); }

        int effMode = (transportMode == TransportMulticast && isMulticastAllowedNow()) ? TransportMulticast : TransportUnicast;
        int effCh   = sanitizeChannelsForTransport (preferredMasterChannels, effMode);
        int effBits = (preferredBitDepth == 24 || preferredBitDepth == 32) ? preferredBitDepth : 16;

        activeTransportMode.store (effMode, std::memory_order_relaxed);
        activeNetChannels.store (effCh, std::memory_order_relaxed);
        activeBitDepth.store (effBits, std::memory_order_relaxed);
        slaveGrantedReturnChannels.store (0, std::memory_order_relaxed);
        localSlaveSrMismatch.store (false, std::memory_order_relaxed);
        isMasterRole.store (true);
        isSyncedToMaster.store (false);
    }

    void demoteToSlave()
    {
        const juce::SpinLock::ScopedLockType sl (stateLock);
        isMasterRole.store (false);
        knownSlavesByUuid.clear();
        txAudioRing.reset();
        audioRing.reset();
        slaveReturnTxRing.reset();
        for (auto& s : masterReturnSlots) { s.slaveUUID = 0; s.ring->reset(); }
        activeRxToken = 0;
        activeRxEpoch = 0;
        activeMasterIp.clear();
        lastRxClockSeq = 0;
        maxRxDataSeq = 0;
        rxDataWindowMask = 0;
        slaveGrantedReturnChannels.store (0, std::memory_order_relaxed);
    }

    void resetSessionReturnSlots (bool forceAll = false)
    {
        {
            const juce::SpinLock::ScopedLockType sl (stateLock);
            if (forceAll)
                for (auto& kv : knownSlavesByUuid)
                    kv.second.returnChannels = 0;

            std::array<SlaveReturnChannelSlot, maxReturnSlaves> kept;
            int writeIdx = 0;
            for (int s = 0; s < maxReturnSlaves; ++s) {
                auto& src = masterReturnSlots[(size_t) s];
                bool isStillActiveAndOnline = (!forceAll && src.reservedForSession && src.slaveUUID != 0 && src.numChannels > 0);
                if (isStillActiveAndOnline && writeIdx < maxReturnSlaves) {
                    kept[(size_t) writeIdx].slaveUUID          = src.slaveUUID;
                    kept[(size_t) writeIdx].slaveName          = src.slaveName;
                    kept[(size_t) writeIdx].numChannels        = src.numChannels;
                    kept[(size_t) writeIdx].reservedForSession = true;
                    ++writeIdx;
                }
                src.slaveUUID = 0;
                src.numChannels = 0;
                src.reservedForSession = false;
                src.slaveName.clear();
                src.ring->reset();
            }
            for (int s = 0; s < writeIdx; ++s) {
                masterReturnSlots[(size_t) s].slaveUUID          = kept[(size_t) s].slaveUUID;
                masterReturnSlots[(size_t) s].slaveName          = kept[(size_t) s].slaveName;
                masterReturnSlots[(size_t) s].numChannels        = kept[(size_t) s].numChannels;
                masterReturnSlots[(size_t) s].reservedForSession = true;
                masterReturnSlots[(size_t) s].ring->reset();
            }
        }
        if (onMasterReturnTopologyChanged) {
            auto cb = onMasterReturnTopologyChanged;
            juce::MessageManager::callAsync ([cb]() { cb(); });
        }
    }

    void resetSlaveReturnReservation()
    {
        slaveReservedReturnChannels.store (0, std::memory_order_relaxed);
        if (onSlaveReturnGrantChanged) {
            auto cbRet = onSlaveReturnGrantChanged;
            juce::MessageManager::callAsync ([cbRet]() { cbRet (0); });
        }
    }

    bool hasInactiveSlaveReturnReservation() const noexcept
    {
        int resCh = slaveReservedReturnChannels.load (std::memory_order_relaxed);
        if (resCh <= 0) return false;
        return (!isSyncedToMaster.load (std::memory_order_relaxed) || slaveGrantedReturnChannels.load (std::memory_order_relaxed) <= 0);
    }

    bool hasInactiveReservedReturnSlots() const
    {
        const juce::SpinLock::ScopedLockType sl (stateLock);
        for (const auto& s : masterReturnSlots)
            if (s.reservedForSession && (s.slaveUUID == 0 || s.numChannels <= 0))
                return true;
        return false;
    }

    void configurePersistentReturnSlots (const std::vector<std::pair<juce::String, int>>& savedSlots)
    {
        const juce::SpinLock::ScopedLockType sl (stateLock);
        for (int s = 0; s < maxReturnSlaves; ++s) {
            auto& slot = masterReturnSlots[(size_t) s];
            slot.slaveUUID = 0;
            slot.ring->reset();
            if (s < (int) savedSlots.size() && savedSlots[(size_t) s].first.isNotEmpty()) {
                slot.slaveName          = savedSlots[(size_t) s].first;
                slot.numChannels        = savedSlots[(size_t) s].second;
                slot.reservedForSession = true;
            } else {
                slot.slaveName.clear();
                slot.numChannels        = 0;
                slot.reservedForSession = false;
            }
        }
    }

    void setSlaveReturnGrant (uint64_t slaveUUID, int channels)
    {
        int clamped = (channels == 2 || channels == 4 || channels == 6 || channels == 8) ? channels : 0;
        bool topoChanged = false;
        {
            const juce::SpinLock::ScopedLockType sl (stateLock);
            auto it = knownSlavesByUuid.find (slaveUUID);
            if (it == knownSlavesByUuid.end() || it->second.srMismatch || it->second.rejected)
                return;
            if (clamped > 0) {
                int activeReturnCnt = 0;
                for (const auto& kv : knownSlavesByUuid)
                    if (kv.first != slaveUUID && kv.second.returnChannels > 0)
                        ++activeReturnCnt;
                if (activeReturnCnt >= maxReturnSlaves) return;
            }
            if (it->second.returnChannels != clamped) {
                it->second.returnChannels = clamped;
                rebuildMasterReturnSlotsLocked();
                topoChanged = true;
            }
        }
        if (topoChanged && onMasterReturnTopologyChanged) {
            auto cb = onMasterReturnTopologyChanged;
            juce::MessageManager::callAsync ([cb]() { cb(); });
        }
    }

    void broadcastMasterClock (double bpm, int num, int den, double sr, bool clickActive, double phase, uint32_t beatIdx, uint32_t beatSerial)
    {
        if (!isMasterRole.load() || socket == nullptr || bands.empty()) return;
        int effMode = (transportMode == TransportMulticast && isMulticastAllowedNow()) ? TransportMulticast : TransportUnicast;
        int effCh   = sanitizeChannelsForTransport (activeNetChannels.load (std::memory_order_relaxed), effMode);
        int effBits = activeBitDepth.load (std::memory_order_relaxed);
        activeTransportMode.store (effMode, std::memory_order_relaxed);

        StageMasterPayload mp {};
        mp.nodeUUID = localNodeUUID; mp.masterEpoch = currentEpoch; mp.masterPriority = masterPriority;
        mp.timeSigNum = (uint16_t) num; mp.timeSigDen = (uint16_t) den;
        mp.activeChannels = (uint16_t) effCh;
        mp.bpm = bpm; mp.sampleRate = sr; mp.beatPhase = phase; mp.beatIndex = beatIdx; mp.resetCounter = beatSerial;
        mp.bitDepth = (uint8_t) effBits;
        mp.transportMode = (uint8_t) effMode;

        auto safeMName = getLocalNodeName();
        auto mUtf8 = safeMName.toRawUTF8();
        std::memcpy (mp.masterName, mUtf8, std::min ((size_t) 23, std::strlen (mUtf8)));

        {
            const juce::SpinLock::ScopedLockType sl (stateLock);
            uint8_t gIdx = 0;
            for (const auto& kv : knownSlavesByUuid) {
                if (kv.second.returnChannels > 0 && !kv.second.srMismatch && !kv.second.rejected && gIdx < 8) {
                    mp.grants[gIdx].slaveUUID = kv.first;
                    mp.grants[gIdx].grantedChannels = (uint8_t) kv.second.returnChannels;
                    ++gIdx;
                }
            }
            mp.grantCount = gIdx;
        }
        uint8_t flags = (clickActive ? 1 : 0) | (effMode == TransportMulticast ? 2 : 0);
        sendSignedPacket (2, flags, &mp, sizeof (mp));
    }

    void broadcastNetworkMidi (const juce::MidiMessage& msg)
    {
        if (!isMasterRole.load() || socket == nullptr || msg.getRawDataSize() > 16) return;
        StageMidiPayload mp {};
        mp.msgLen = (uint8_t) msg.getRawDataSize();
        std::memcpy (mp.data, msg.getRawData(), mp.msgLen);
        sendSignedPacket (3, 0, &mp, sizeof (mp));
    }

    void broadcastMultiAudio (const float* const* srcPtrs, int numCh, int numSamples) noexcept
    {
        if (!isMasterRole.load (std::memory_order_relaxed) || numSamples <= 0) return;
        txAudioRing.pushAllChannels (srcPtrs, numCh, numSamples);
    }

    void pushSlaveReturnAudio (const float* const* srcPtrs, int numCh, int numSamples) noexcept
    {
        if (isMasterRole.load (std::memory_order_relaxed) || !isSyncedToMaster.load (std::memory_order_relaxed)) return;
        if (localSlaveSrMismatch.load (std::memory_order_relaxed) || slaveGrantedReturnChannels.load (std::memory_order_relaxed) <= 0) return;
        slaveReturnTxRing.pushAllChannels (srcPtrs, numCh, numSamples);
    }

    BandRuntimeStatus getStatusForBand (int idx) const
    {
        const juce::SpinLock::ScopedLockType sl (stateLock);
        if (!juce::isPositiveAndBelow (idx, (int) bands.size())) return {};
        auto it = bandStatuses.find (bands[(size_t) idx].getHash());
        return (it != bandStatuses.end()) ? it->second : BandRuntimeStatus {};
    }

    std::vector<SlaveDisplayEntry> getSlaveDisplayEntries() const
    {
        const juce::SpinLock::ScopedLockType sl (stateLock);
        std::vector<SlaveDisplayEntry> list;
        juce::int64 now = juce::Time::currentTimeMillis();
        for (const auto& kv : knownSlavesByUuid) {
            juce::int64 age = now - kv.second.lastSeenMs;
            if (age > 60000) continue;
            int st = 0;
            if (kv.second.rejected) st = 2;
            else if (age > 2500)     st = 1;
            else if (kv.second.srMismatch) st = 3;
            else if (!kv.second.hasAudioSlot && activeTransportMode.load() == TransportUnicast) st = 4;
            list.push_back ({ kv.first, kv.second.name.isNotEmpty() ? kv.second.name : kv.second.ip, kv.second.ip, kv.second.sampleRate, st, kv.second.returnChannels });
        }
        std::sort (list.begin(), list.end(), [](const SlaveDisplayEntry& a, const SlaveDisplayEntry& b) {
            if ((a.state != 0) != (b.state != 0)) return a.state == 0;
            return a.name.compareIgnoreCase (b.name) < 0;
        });
        return list;
    }

    void clearOfflineSlaves()
    {
        bool topoChanged = false;
        {
            const juce::SpinLock::ScopedLockType sl (stateLock);
            juce::int64 now = juce::Time::currentTimeMillis();
            for (auto it = knownSlavesByUuid.begin(); it != knownSlavesByUuid.end();) {
                if ((now - it->second.lastSeenMs) > 800 || it->second.rejected) {
                    if (it->second.returnChannels > 0) topoChanged = true;
                    it = knownSlavesByUuid.erase (it);
                } else {
                    ++it;
                }
            }
            if (topoChanged) rebuildMasterReturnSlotsLocked();
        }
        if (topoChanged && onMasterReturnTopologyChanged) {
            auto cb = onMasterReturnTopologyChanged;
            juce::MessageManager::callAsync ([cb]() { cb(); });
        }
    }
    struct NetInterfaceInfo { juce::String name; juce::String ip; bool isWireless = false; };

    static std::vector<NetInterfaceInfo> enumerateNetworkInterfaces (bool includeWifi)
    {
        std::vector<NetInterfaceInfo> list;
       #if JUCE_WINDOWS
        ULONG bufLen = 16384;
        std::vector<uint8_t> buf (bufLen);
        auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*> (buf.data());
        if (GetAdaptersAddresses (AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, addrs, &bufLen) == NO_ERROR) {
            for (auto* cur = addrs; cur != nullptr; cur = cur->Next) {
                if (cur->OperStatus != IfOperStatusUp || cur->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                bool isWifi = (cur->IfType == IF_TYPE_IEEE80211);
                if (isWifi && !includeWifi) continue;
                for (auto* ua = cur->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                    if (ua->Address.lpSockaddr->sa_family == AF_INET) {
                        char ipBuf[INET_ADDRSTRLEN] {};
                        auto* sin = reinterpret_cast<sockaddr_in*> (ua->Address.lpSockaddr);
                        inet_ntop (AF_INET, &sin->sin_addr, ipBuf, sizeof (ipBuf));
                        juce::String ipStr (ipBuf);
                        if (!ipStr.startsWith ("127.")) {
                            juce::String friendly (cur->FriendlyName);
                            list.push_back ({ friendly + (isWifi ? " [Wi-Fi] (" : " [LAN] (") + ipStr + ")", ipStr, isWifi });
                        }
                    }
                }
            }
        }
       #else
        struct ifaddrs* ifa = nullptr;
        if (getifaddrs (&ifa) == 0 && ifa != nullptr) {
            for (auto* cur = ifa; cur != nullptr; cur = cur->ifa_next) {
                if (cur->ifa_addr == nullptr || cur->ifa_addr->sa_family != AF_INET) continue;
                juce::String ifName (cur->ifa_name);
                if (ifName.startsWith ("lo") || ifName.startsWith ("utun") || ifName.startsWith ("awdl")) continue;
                char ipBuf[INET_ADDRSTRLEN] {};
                auto* sin = reinterpret_cast<sockaddr_in*> (cur->ifa_addr);
                inet_ntop (AF_INET, &sin->sin_addr, ipBuf, sizeof (ipBuf));
                juce::String ipStr (ipBuf);
                if (ipStr.startsWith ("127.")) continue;
                bool isWifi = (ifName == "en0" || ifName.startsWith ("wl"));
                if (isWifi && !includeWifi) continue;
                list.push_back ({ ifName + (isWifi ? " [Wi-Fi] (" : " [LAN] (") + ipStr + ")", ipStr, isWifi });
            }
            freeifaddrs (ifa);
        }
       #endif
        return list;
    }

    static bool isIpAllowedByCurrentFilter (const juce::String& targetIp, const juce::String& selectedIp, bool allowWifi)
    {
        static juce::SpinLock cacheLock;
        static std::vector<NetInterfaceInfo> cachedList;
        static juce::int64 lastRefreshMs = 0;
        static bool cachedAllowWifi = false;

        std::vector<NetInterfaceInfo> allowed;
        juce::int64 now = juce::Time::currentTimeMillis();
        {
            const juce::SpinLock::ScopedLockType sl (cacheLock);
            if (cachedList.empty() || cachedAllowWifi != allowWifi || (now - lastRefreshMs) >= 2000) {
                cachedList = enumerateNetworkInterfaces (allowWifi);
                cachedAllowWifi = allowWifi;
                lastRefreshMs = now;
            }
            allowed = cachedList;
        }
        for (const auto& info : allowed) {
            if (selectedIp.isNotEmpty() && info.ip != selectedIp) continue;
            if (info.ip.upToLastOccurrenceOf (".", true, false) == targetIp.upToLastOccurrenceOf (".", true, false))
                return true;
        }
        return false;
    }

private:
    void rebuildMasterReturnSlotsLocked()
    {
        for (int s = 0; s < maxReturnSlaves; ++s) {
            auto& sl = masterReturnSlots[(size_t) s];
            if (sl.slaveUUID == 0) continue;
            auto it = knownSlavesByUuid.find (sl.slaveUUID);
            if (it == knownSlavesByUuid.end()) {
                sl.slaveUUID = 0; // Keep sl.reservedForSession = true and sl.slaveName intact
                sl.ring->reset();
            } else if (it->second.returnChannels <= 0) {
                sl.numChannels = 0; // Keep reserved on Audio Input (8 "Not used" ports) and preserve sl.slaveUUID
                sl.reservedForSession = true;
                sl.ring->reset();
            } else if (it->second.srMismatch || it->second.rejected) {
                sl.slaveUUID = 0;
                sl.numChannels = 0;
                sl.ring->reset();
            } else {
                if (sl.numChannels != it->second.returnChannels) {
                    sl.numChannels = it->second.returnChannels;
                    sl.ring->reset();
                }
                sl.slaveName = it->second.name.isNotEmpty() ? it->second.name : it->second.ip;
                sl.reservedForSession = true;
            }
        }

        // 2. Assign newly granted Slaves without ever overwriting or shifting existing slots
        for (const auto& kv : knownSlavesByUuid) {
            if (kv.second.returnChannels <= 0 || kv.second.srMismatch || kv.second.rejected) continue;
            bool alreadyPlaced = false;
            for (int s = 0; s < maxReturnSlaves; ++s)
                if (masterReturnSlots[(size_t) s].slaveUUID == kv.first) { alreadyPlaced = true; break; }
            if (alreadyPlaced) continue;

            juce::String sName = kv.second.name.isNotEmpty() ? kv.second.name : kv.second.ip;
            int targetSlot = -1;
            for (int s = 0; s < maxReturnSlaves; ++s)
                if (masterReturnSlots[(size_t) s].reservedForSession && masterReturnSlots[(size_t) s].slaveUUID == 0
                    && masterReturnSlots[(size_t) s].slaveName.equalsIgnoreCase (sName)) { targetSlot = s; break; }
            if (targetSlot < 0)
                for (int s = 0; s < maxReturnSlaves; ++s)
                    if (!masterReturnSlots[(size_t) s].reservedForSession && masterReturnSlots[(size_t) s].slaveUUID == 0)
                        { targetSlot = s; break; }

            if (targetSlot >= 0) {
                auto& sl = masterReturnSlots[(size_t) targetSlot];
                sl.slaveUUID = kv.first;
                sl.numChannels = kv.second.returnChannels;
                sl.slaveName = sName;
                sl.reservedForSession = true;
                sl.ring->reset();
            }
        }
    }

    void updateMulticastMembershipIfNeeded (uint64_t bHash, bool wantMulticast)
    {
        if (socket == nullptr) return;
        juce::String targetMcast = wantMulticast ? StageCrypto::getMulticastIpForHash (bHash) : juce::String();
        if (targetMcast == joinedMulticastIp) return;

        auto rawHandle = socket->getRawSocketHandle();
        if (rawHandle < 0) return;

        in_addr localIf {};
        localIf.s_addr = selectedInterfaceIp.isNotEmpty() ? inet_addr (selectedInterfaceIp.toRawUTF8()) : htonl (INADDR_ANY);

        if (joinedMulticastIp.isNotEmpty()) {
            ip_mreq mreq {};
            mreq.imr_multiaddr.s_addr = inet_addr (joinedMulticastIp.toRawUTF8());
            mreq.imr_interface = localIf;
            setsockopt ((int) rawHandle, IPPROTO_IP, IP_DROP_MEMBERSHIP, (const char*) &mreq, sizeof (mreq));
            joinedMulticastIp.clear();
        }
        if (targetMcast.isNotEmpty()) {
            ip_mreq mreq {};
            mreq.imr_multiaddr.s_addr = inet_addr (targetMcast.toRawUTF8());
            mreq.imr_interface = localIf;
            if (setsockopt ((int) rawHandle, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*) &mreq, sizeof (mreq)) == 0) {
                setsockopt ((int) rawHandle, IPPROTO_IP, IP_MULTICAST_IF, (const char*) &localIf, sizeof (localIf));
                joinedMulticastIp = targetMcast;
            }
        }
    }

    static size_t packAudioSamples (uint8_t* dst, const float* const* chPtrs, int startCh, int chunkCh, int numFrames, int bitDepth) noexcept
    {
        if (bitDepth == 32) {
            auto* outF = reinterpret_cast<float*> (dst);
            for (int i = 0; i < numFrames; ++i)
                for (int c = 0; c < chunkCh; ++c)
                    outF[i * chunkCh + c] = chPtrs[startCh + c][i];
            return (size_t) (numFrames * chunkCh * sizeof (float));
        }
        if (bitDepth == 24) {
            size_t pos = 0;
            for (int i = 0; i < numFrames; ++i) {
                for (int c = 0; c < chunkCh; ++c) {
                    int32_t v = juce::jlimit (-8388607, 8388607, juce::roundToInt (chPtrs[startCh + c][i] * 8388607.0f));
                    dst[pos++] = (uint8_t) (v & 0xFF);
                    dst[pos++] = (uint8_t) ((v >> 8) & 0xFF);
                    dst[pos++] = (uint8_t) ((v >> 16) & 0xFF);
                }
            }
            return pos;
        }
        auto* out16 = reinterpret_cast<int16_t*> (dst);
        for (int i = 0; i < numFrames; ++i)
            for (int c = 0; c < chunkCh; ++c)
                out16[i * chunkCh + c] = (int16_t) juce::jlimit (-32767, 32767, juce::roundToInt (chPtrs[startCh + c][i] * 32767.0f));
        return (size_t) (numFrames * chunkCh * sizeof (int16_t));
    }

    static void unpackAudioSamples (const uint8_t* src, size_t byteLen, float chOut[32][128], int startCh, int chunkCh, int numFrames, int bitDepth) noexcept
    {
        if (bitDepth == 32) {
            if (byteLen < (size_t) (numFrames * chunkCh * sizeof (float))) return;
            const auto* inF = reinterpret_cast<const float*> (src);
            for (int i = 0; i < numFrames; ++i)
                for (int c = 0; c < chunkCh; ++c)
                    chOut[startCh + c][i] = inF[i * chunkCh + c];
            return;
        }
        if (bitDepth == 24) {
            if (byteLen < (size_t) (numFrames * chunkCh * 3)) return;
            size_t pos = 0;
            for (int i = 0; i < numFrames; ++i) {
                for (int c = 0; c < chunkCh; ++c) {
                    int32_t v = (int32_t) src[pos] | ((int32_t) src[pos + 1] << 8) | ((int32_t) (int8_t) src[pos + 2] << 16);
                    pos += 3;
                    chOut[startCh + c][i] = (float) v / 8388607.0f;
                }
            }
            return;
        }
        if (byteLen < (size_t) (numFrames * chunkCh * sizeof (int16_t))) return;
        const auto* in16 = reinterpret_cast<const int16_t*> (src);
        for (int i = 0; i < numFrames; ++i)
            for (int c = 0; c < chunkCh; ++c)
                chOut[startCh + c][i] = (float) in16[i * chunkCh + c] / 32767.0f;
    }

    void sendSignedPacket (uint8_t pktType, uint8_t flags, const void* payload, size_t payloadSize, const juce::String& explicitTargetIp = {}, uint64_t overrideSeqNum = 0)
    {
        uint64_t activeHash = 0;
        juce::StringArray targets;
        int effTransport = activeTransportMode.load (std::memory_order_relaxed);
        {
            const juce::SpinLock::ScopedLockType sl (stateLock);
            if (bands.empty()) return;
            int mIdx = juce::jlimit (0, (int) bands.size() - 1, activeBandIndex);
            activeHash = bands[(size_t) mIdx].getHash();

            if (explicitTargetIp.isNotEmpty()) {
                targets.add (explicitTargetIp);
            } else if (pktType != 2 && !(pktType == 4 && effTransport == TransportMulticast)) {
                juce::int64 now = juce::Time::currentTimeMillis();
                for (auto it = knownSlavesByUuid.begin(); it != knownSlavesByUuid.end();) {
                    juce::int64 age = now - it->second.lastSeenMs;
                    if (age > 60000) {
                        it = knownSlavesByUuid.erase (it);
                    } else {
                        bool eligible = !it->second.rejected && age <= 2500;
                        if (pktType == 4 && (!it->second.hasAudioSlot || it->second.srMismatch))
                            eligible = false;
                        if (eligible)
                            targets.add (it->second.ip);
                        ++it;
                    }
                }
                if (targets.isEmpty()) return;
            }
        }

        const juce::SpinLock::ScopedLockType txSl (socketLock);
        if (socket == nullptr) return;
        uint8_t raw[1480];
        if (sizeof (StagePacketHeader) + payloadSize > sizeof (raw)) return;

        StagePacketHeader hdr {};
        hdr.magic = 0x584D4752u;
        hdr.pktType = pktType;
        hdr.flags = flags;
        hdr.payloadBytes = (uint16_t) payloadSize;
        hdr.bandHash = activeHash;
        hdr.sessionToken = isMasterRole.load() ? currentToken : activeRxToken;
        hdr.seqNum = (overrideSeqNum != 0) ? overrideSeqNum : txSeqNum.fetch_add (1, std::memory_order_relaxed);
        hdr.sipTag = 0;

        std::memcpy (raw, &hdr, sizeof (hdr));
        if (payloadSize > 0 && payload != nullptr)
            std::memcpy (raw + sizeof (hdr), payload, payloadSize);

        size_t totalBytes = sizeof (hdr) + payloadSize;
        hdr.sipTag = StageCrypto::sipHash24 (sipK0, sipK1, raw, totalBytes);
        std::memcpy (raw, &hdr, sizeof (hdr));

        if (pktType == 2) {
            int sent = socket->write ("255.255.255.255", udpPort, raw, (int) totalBytes);
            if (sent > 0) txBytesAccum.fetch_add ((uint64_t) sent, std::memory_order_relaxed);
            return;
        }
        if (pktType == 4 && effTransport == TransportMulticast && explicitTargetIp.isEmpty()) {
            juce::String mcastIp = StageCrypto::getMulticastIpForHash (activeHash);
            int sent = socket->write (mcastIp, udpPort, raw, (int) totalBytes);
            if (sent > 0) txBytesAccum.fetch_add ((uint64_t) sent, std::memory_order_relaxed);
            return;
        }

        for (const auto& ip : targets) {
            int sent = socket->write (ip, udpPort, raw, (int) totalBytes);
            if (sent > 0) txBytesAccum.fetch_add ((uint64_t) sent, std::memory_order_relaxed);
        }
    }

    void flushTxAudioQueue()
    {
        if (socket == nullptr) return;

        if (isMasterRole.load()) {
            int effMode = activeTransportMode.load (std::memory_order_relaxed);
            int nCh     = sanitizeChannelsForTransport (activeNetChannels.load (std::memory_order_relaxed), effMode);
            int bits    = activeBitDepth.load (std::memory_order_relaxed);
            int bytesPerSample = (bits == 32) ? 4 : (bits == 24 ? 3 : 2);
            int maxChPerPkt = std::max (2, std::min (nCh, 1344 / (64 * bytesPerSample)));

            float chData[32][64] {};
            float* ptrs[32];
            for (int c = 0; c < 32; ++c) ptrs[c] = chData[c];

            uint8_t pktPayload[1400];
            while (txAudioRing.getAvailableSamples() >= 64) {
                if (txAudioRing.popRawMulti (ptrs, nCh, 64) == 64) {
                    for (int startCh = 0; startCh < nCh; startCh += maxChPerPkt) {
                        int chunkCh = std::min (maxChPerPkt, nCh - startCh);
                        StageAudioChunkHeader chHdr { (uint8_t) bits, (uint8_t) startCh, (uint8_t) chunkCh, 64 };
                        std::memcpy (pktPayload, &chHdr, sizeof (chHdr));
                        size_t audioBytes = packAudioSamples (pktPayload + sizeof (chHdr), ptrs, startCh, chunkCh, 64, bits);
                        sendSignedPacket (4, (uint8_t) nCh, pktPayload, sizeof (chHdr) + audioBytes);
                    }
                }
            }
        } else if (isSyncedToMaster.load() && !localSlaveSrMismatch.load() && slaveGrantedReturnChannels.load() > 0 && activeMasterIp.isNotEmpty()) {
            int retCh = juce::jlimit (2, 8, slaveGrantedReturnChannels.load (std::memory_order_relaxed));
            int bits  = activeBitDepth.load (std::memory_order_relaxed);
            int bytesPerSample = (bits == 32) ? 4 : (bits == 24 ? 3 : 2);
            int maxChPerPkt = std::max (2, std::min (retCh, 1344 / (64 * bytesPerSample)));

            float chData[8][64] {};
            float* ptrs[8] { chData[0], chData[1], chData[2], chData[3], chData[4], chData[5], chData[6], chData[7] };
            uint8_t pktPayload[1400];
            while (slaveReturnTxRing.getAvailableSamples() >= 64) {
                if (slaveReturnTxRing.popRawMulti (ptrs, retCh, 64) == 64) {
                    for (int startCh = 0; startCh < retCh; startCh += maxChPerPkt) {
                        int chunkCh = std::min (maxChPerPkt, retCh - startCh);
                        StageAudioChunkHeader chHdr { (uint8_t) bits, (uint8_t) startCh, (uint8_t) chunkCh, 64 };
                        std::memcpy (pktPayload, &chHdr, sizeof (chHdr));
                        size_t audioBytes = packAudioSamples (pktPayload + sizeof (chHdr), ptrs, startCh, chunkCh, 64, bits);
                        sendSignedPacket (6, (uint8_t) retCh, pktPayload, sizeof (chHdr) + audioBytes, activeMasterIp, localNodeUUID);
                    }
                }
            }
        }
    }

    void run() override
    {
        uint8_t buf[1500];
        float rxScratch[32][128] {};
        float* rxPtrs[32];
        for (int c = 0; c < 32; ++c) rxPtrs[c] = rxScratch[c];

        while (!threadShouldExit() && socket != nullptr) {
            flushTxAudioQueue();
            int waitMs = isMasterRole.load() ? 1 : 2;
            if (!socket->waitUntilReady (true, waitMs)) {
                juce::int64 now = juce::Time::currentTimeMillis();
                bool topoChanged = false;
                {
                    const juce::SpinLock::ScopedLockType sl (stateLock);
                    for (auto& kv : bandStatuses)
                        if (kv.second.masterOnline && (now - kv.second.lastSeenMs) > 2500)
                            kv.second.masterOnline = false;
                    if (isMasterRole.load()) {
                        for (auto& kv : knownSlavesByUuid) {
                            if ((now - kv.second.lastSeenMs) > 2500 && (kv.second.hasAudioSlot || kv.second.returnChannels > 0)) {
                                kv.second.hasAudioSlot = false;
                                if (kv.second.returnChannels > 0) {
                                    for (int s = 0; s < maxReturnSlaves; ++s)
                                        if (masterReturnSlots[(size_t) s].slaveUUID == kv.first) {
                                            masterReturnSlots[(size_t) s].slaveUUID = 0;
                                            masterReturnSlots[(size_t) s].ring->reset();
                                        }
                                    kv.second.returnChannels = 0;
                                    topoChanged = true;
                                }
                            }
                        }
                    } else if (!bands.empty() && juce::isPositiveAndBelow (activeBandIndex, (int) bands.size())) {
                        uint64_t actHash = bands[(size_t) activeBandIndex].getHash();
                        bool online = (bandStatuses.count (actHash) && bandStatuses[actHash].masterOnline);
                        if (!online && isSyncedToMaster.load()) {
                            activeRxToken = 0; activeRxEpoch = 0;
                            lastRxClockSeq = 0; maxRxDataSeq = 0; rxDataWindowMask = 0;
                            slaveGrantedReturnChannels.store (0);
                            localSlaveSrMismatch.store (false);
                            audioRing.reset();
                            updateMulticastMembershipIfNeeded (actHash, false);
                        }
                        isSyncedToMaster.store (online);
                    }
                }
                if (topoChanged && onMasterReturnTopologyChanged) {
                    auto cb = onMasterReturnTopologyChanged;
                    juce::MessageManager::callAsync ([cb]() { cb(); });
                }
                continue;
            }
            juce::String senderIp;
            int senderPort = 0;
            int bytesRead = socket->read (buf, sizeof (buf), false, senderIp, senderPort);
            if (bytesRead < (int) sizeof (StagePacketHeader)) continue;
            if (!isIpAllowedByCurrentFilter (senderIp, selectedInterfaceIp, allowWifiInterfaces)) continue;
            rxBytesAccum.fetch_add ((uint64_t) bytesRead, std::memory_order_relaxed);

            StagePacketHeader hdr {};
            std::memcpy (&hdr, buf, sizeof (hdr));
            if (hdr.magic != 0x584D4752u || (int) (sizeof (StagePacketHeader) + hdr.payloadBytes) != bytesRead) continue;

            std::vector<BandCredential> bandsSnap;
            int curActBand = 0;
            {
                const juce::SpinLock::ScopedLockType sl (stateLock);
                bandsSnap = bands;
                curActBand = activeBandIndex;
            }
            int matchedBandIdx = -1;
            for (int i = 0; i < (int) bandsSnap.size(); ++i)
                if (bandsSnap[(size_t) i].enabled && bandsSnap[(size_t) i].getHash() == hdr.bandHash) { matchedBandIdx = i; break; }
            if (matchedBandIdx < 0) continue;

            uint32_t pktEpoch = isMasterRole.load() ? currentEpoch : activeRxEpoch;
            if (pktEpoch == 0) pktEpoch = 1;
            StageMasterPayload mpClock {};
            bool isClockPkt = (hdr.pktType == 2 && hdr.payloadBytes >= (int) (sizeof (StageMasterPayload) - 48));
            if (isClockPkt) {
                std::memcpy (&mpClock, buf + sizeof (hdr), std::min ((size_t) hdr.payloadBytes, sizeof (mpClock)));
                if (mpClock.nodeUUID == localNodeUUID) continue;
                pktEpoch = mpClock.masterEpoch;
            }

            uint64_t k0 = 0, k1 = 0;
            StageCrypto::deriveSessionKeys (bandsSnap[(size_t) matchedBandIdx].getSecret(), hdr.sessionToken, pktEpoch, k0, k1);
            uint64_t receivedTag = hdr.sipTag;
            StagePacketHeader verifyHdr = hdr;
            verifyHdr.sipTag = 0;
            std::memcpy (buf, &verifyHdr, sizeof (verifyHdr));
            if (StageCrypto::sipHash24 (k0, k1, buf, (size_t) bytesRead) != receivedTag)
                continue;

            if (isClockPkt && isMasterRole.load() && matchedBandIdx == curActBand) {
                bool otherWins = (mpClock.masterEpoch > currentEpoch)
                              || (mpClock.masterEpoch == currentEpoch && mpClock.masterPriority < masterPriority)
                              || (mpClock.masterEpoch == currentEpoch && mpClock.masterPriority == masterPriority && mpClock.nodeUUID > localNodeUUID);
                if (otherWins) {
                    isMasterRole.store (false);
                    lastRxClockSeq = 0; maxRxDataSeq = 0; rxDataWindowMask = 0;
                } else {
                    continue;
                }
            }
            if (!isMasterRole.load() && matchedBandIdx == curActBand) { sipK0 = k0; sipK1 = k1; }

            juce::int64 now = juce::Time::currentTimeMillis();

            // 1. SLAVE_HELLO received by Master (sample-rate-aware admission + 8 audio / 16 total quotas)
            if (hdr.pktType == 5 && isMasterRole.load() && matchedBandIdx == curActBand && hdr.sessionToken == currentToken) {
                juce::String slaveLabel = senderIp;
                double slaveSr = localHardwareSampleRate.load (std::memory_order_relaxed);
                if (hdr.payloadBytes >= sizeof (StageHelloPayload)) {
                    StageHelloPayload hp {};
                    std::memcpy (&hp, buf + sizeof (hdr), sizeof (hp));
                    hp.nodeName[23] = '\0';
                    juce::String parsed = juce::String::fromUTF8 (hp.nodeName).trim();
                    if (parsed.isNotEmpty()) slaveLabel = parsed;
                    if (hp.sampleRate > 8000.0) slaveSr = hp.sampleRate;
                }
                double masterSr = localHardwareSampleRate.load (std::memory_order_relaxed);
                bool srMatches = (std::abs (slaveSr - masterSr) <= 1.0);
                bool isMcast   = (activeTransportMode.load (std::memory_order_relaxed) == TransportMulticast);

                bool topoChanged = false;
                {
                    const juce::SpinLock::ScopedLockType sl (stateLock);
                    int activeAudioSlots = 0, activeTotalSlaves = 0;
                    for (const auto& kv : knownSlavesByUuid) {
                        if (kv.first == hdr.seqNum) continue;
                        if (!kv.second.rejected && (now - kv.second.lastSeenMs) <= 2500) {
                            ++activeTotalSlaves;
                            if (kv.second.hasAudioSlot) ++activeAudioSlots;
                        }
                    }

                    auto existing = knownSlavesByUuid.find (hdr.seqNum);
                    if (existing != knownSlavesByUuid.end() && !existing->second.rejected) {
                        existing->second.ip = senderIp;
                        existing->second.name = slaveLabel;
                        existing->second.sampleRate = slaveSr;
                        existing->second.lastSeenMs = now;
                        existing->second.srMismatch = !srMatches;

                        if (!srMatches) {
                            existing->second.hasAudioSlot = false;
                            if (existing->second.returnChannels > 0) {
                                existing->second.returnChannels = 0;
                                rebuildMasterReturnSlotsLocked();
                                topoChanged = true;
                            }
                        } else {
                            if (!existing->second.hasAudioSlot && (isMcast || activeAudioSlots < maxUnicastSlaves))
                                existing->second.hasAudioSlot = true;
                            if (existing->second.returnChannels <= 0 && !existing->second.rejected) {
                                for (int s = 0; s < maxReturnSlaves; ++s) {
                                    auto& slot = masterReturnSlots[(size_t) s];
                                    if (slot.reservedForSession && slot.slaveUUID == 0 && slot.slaveName.equalsIgnoreCase (slaveLabel)) {
                                        slot.slaveUUID = hdr.seqNum;
                                        if (slot.numChannels <= 0) slot.numChannels = 2;
                                        slot.ring->reset();
                                        existing->second.returnChannels = slot.numChannels;
                                        topoChanged = true;
                                        break;
                                    }
                                }
                            }
                        }
                    } else {
                        bool rejectNew = (!isMcast && (activeAudioSlots >= maxUnicastSlaves || activeTotalSlaves >= maxTotalClockSlaves));
                        bool grantAudio = (!rejectNew && srMatches && (isMcast || activeAudioSlots < maxUnicastSlaves));
                        int restoredRetCh = 0;
                        if (!rejectNew && srMatches) {
                            for (int s = 0; s < maxReturnSlaves; ++s) {
                                auto& slot = masterReturnSlots[(size_t) s];
                                if (slot.reservedForSession && slot.slaveUUID == 0 && slot.slaveName.equalsIgnoreCase (slaveLabel)) {
                                    slot.slaveUUID = hdr.seqNum;
                                    if (slot.numChannels <= 0) slot.numChannels = 2;
                                    slot.ring->reset();
                                    restoredRetCh = slot.numChannels;
                                    topoChanged = true;
                                    break;
                                }
                            }
                        }
                        knownSlavesByUuid[hdr.seqNum] = { senderIp, slaveLabel, slaveSr, now, rejectNew, !srMatches, grantAudio, restoredRetCh };
                    }
                }
                if (topoChanged && onMasterReturnTopologyChanged) {
                    auto cb = onMasterReturnTopologyChanged;
                    juce::MessageManager::callAsync ([cb]() { cb(); });
                }
                continue;
            }

            // 2. SLAVE_RETURN_AUDIO (pktType == 6) received by Master from a granted Slave
            if (hdr.pktType == 6 && isMasterRole.load() && matchedBandIdx == curActBand && hdr.sessionToken == currentToken) {
                if (hdr.payloadBytes <= sizeof (StageAudioChunkHeader)) continue;
                StageAudioChunkHeader chHdr {};
                std::memcpy (&chHdr, buf + sizeof (hdr), sizeof (chHdr));
                int startCh = juce::jlimit (0, 6, (int) chHdr.startCh);
                int chunkCh = juce::jlimit (1, 8 - startCh, (int) chHdr.chunkCh);
                int nFrames = juce::jlimit (1, 128, (int) chHdr.numFrames);
                unpackAudioSamples (buf + sizeof (hdr) + sizeof (chHdr), (size_t) hdr.payloadBytes - sizeof (chHdr),
                                    rxScratch, startCh, chunkCh, nFrames, (int) chHdr.bitDepth);
                for (int s = 0; s < maxReturnSlaves; ++s) {
                    if (masterReturnSlots[(size_t) s].slaveUUID == hdr.seqNum && masterReturnSlots[(size_t) s].numChannels > 0) {
                        bool isLast = (startCh + chunkCh >= (int) hdr.flags);
                        masterReturnSlots[(size_t) s].ring->pushMulti (rxPtrs + startCh, chunkCh, nFrames, startCh, isLast);
                        break;
                    }
                }
                continue;
            }

            // 3. CLOCK_SYNC (pktType == 2) received from Master
            if (hdr.pktType == 2 && hdr.payloadBytes >= (int) (sizeof (StageMasterPayload) - 48)) {
                StageMasterPayload mp {};
                std::memcpy (&mp, buf + sizeof (hdr), std::min ((size_t) hdr.payloadBytes, sizeof (mp)));
                mp.masterName[23] = '\0';
                juce::String parsedMasterName = juce::String::fromUTF8 (mp.masterName).trim();
                bool mcastFlag = ((hdr.flags & 2) != 0);
                int mBits = (mp.bitDepth == 24 || mp.bitDepth == 32) ? (int) mp.bitDepth : 16;
                int mCh   = sanitizeChannelsForTransport ((int) mp.activeChannels, mcastFlag ? TransportMulticast : TransportUnicast);

                {
                    const juce::SpinLock::ScopedLockType sl (stateLock);
                    auto& st = bandStatuses[hdr.bandHash];
                    st.masterOnline = true; st.masterMulticast = mcastFlag; st.masterBitDepth = mBits; st.masterChannels = mCh;
                    st.masterIp = senderIp;
                    st.masterName = parsedMasterName.isNotEmpty() ? parsedMasterName : senderIp;
                    st.masterEpoch = mp.masterEpoch;
                    st.masterPriority = mp.masterPriority; st.masterSampleRate = mp.sampleRate;
                    st.masterBpm = mp.bpm; st.masterNum = mp.timeSigNum; st.masterDen = mp.timeSigDen;
                    st.lastSeenMs = now;
                }

                if (!isMasterRole.load() && matchedBandIdx == curActBand) {
                    if (hdr.sessionToken != activeRxToken || mp.masterEpoch != activeRxEpoch) {
                        activeRxToken = hdr.sessionToken;
                        activeRxEpoch = mp.masterEpoch;
                        activeMasterIp = senderIp;
                        lastRxClockSeq = 0;
                        maxRxDataSeq = 0;
                        rxDataWindowMask = 0;
                    }
                    if (hdr.seqNum <= lastRxClockSeq) continue;
                    lastRxClockSeq = hdr.seqNum;

                    double mySr = localHardwareSampleRate.load (std::memory_order_relaxed);
                    bool srMismatchNow = (mp.sampleRate > 8000.0 && std::abs (mySr - mp.sampleRate) > 1.0);
                    bool wasMismatch = localSlaveSrMismatch.exchange (srMismatchNow, std::memory_order_relaxed);
                    if (srMismatchNow && !wasMismatch)
                        audioRing.reset();

                    int grantedRet = 0;
                    if (!srMismatchNow && !isFohMultiBandMode()) {
                        uint8_t gCnt = std::min ((uint8_t) 8, mp.grantCount);
                        for (uint8_t g = 0; g < gCnt; ++g) {
                            if (mp.grants[g].slaveUUID == localNodeUUID) {
                                int gc = (int) mp.grants[g].grantedChannels;
                                if (gc == 2 || gc == 4 || gc == 6 || gc == 8) grantedRet = gc;
                                break;
                            }
                        }
                    }
                    if (grantedRet > 0)
                        slaveReservedReturnChannels.store (grantedRet, std::memory_order_relaxed);
                    int prevGranted = slaveGrantedReturnChannels.exchange (grantedRet, std::memory_order_relaxed);
                    if (prevGranted != grantedRet) {
                        slaveReturnTxRing.reset();
                        if (onSlaveReturnGrantChanged) {
                            auto cbRet = onSlaveReturnGrantChanged;
                            juce::MessageManager::callAsync ([cbRet, grantedRet]() { cbRet (grantedRet); });
                        }
                    }

                    bool wantMcastJoin = (mcastFlag && !srMismatchNow && isMulticastAllowedNow());
                    updateMulticastMembershipIfNeeded (hdr.bandHash, wantMcastJoin);

                    uint8_t helloRaw[sizeof (StagePacketHeader) + sizeof (StageHelloPayload)] {};
                    StagePacketHeader hello {};
                    hello.magic = 0x584D4752u; hello.pktType = 5;
                    hello.payloadBytes = (uint16_t) sizeof (StageHelloPayload);
                    hello.bandHash = hdr.bandHash;
                    hello.sessionToken = activeRxToken; hello.seqNum = localNodeUUID;

                    StageHelloPayload hp {};
                    auto safeName = getLocalNodeName();
                    auto nameUtf8 = safeName.toRawUTF8();
                    std::memcpy (hp.nodeName, nameUtf8, std::min ((size_t) 23, std::strlen (nameUtf8)));
                    hp.sampleRate = mySr;
                    hp.activeReturnCh = (uint8_t) grantedRet;

                    std::memcpy (helloRaw, &hello, sizeof (hello));
                    std::memcpy (helloRaw + sizeof (hello), &hp, sizeof (hp));
                    hello.sipTag = StageCrypto::sipHash24 (k0, k1, helloRaw, sizeof (helloRaw));
                    std::memcpy (helloRaw, &hello, sizeof (hello));
                    socket->write (senderIp, udpPort, helloRaw, (int) sizeof (helloRaw));

                    netClickActive.store ((hdr.flags & 1) != 0, std::memory_order_relaxed);
                    netBpm.store (mp.bpm, std::memory_order_relaxed);
                    netNum.store (mp.timeSigNum, std::memory_order_relaxed);
                    netDen.store (mp.timeSigDen, std::memory_order_relaxed);
                    netBeatIndex.store ((int) mp.beatIndex, std::memory_order_relaxed);
                    if (mp.resetCounter != lastRxResetCounter) {
                        lastRxResetCounter = mp.resetCounter;
                        netBeatSerial.fetch_add (1, std::memory_order_relaxed);
                    }
                    activeTransportMode.store (mcastFlag ? TransportMulticast : TransportUnicast, std::memory_order_relaxed);
                    activeBitDepth.store (mBits, std::memory_order_relaxed);
                    bool wasSynced = isSyncedToMaster.exchange (true);
                    int prevCh = activeNetChannels.exchange (mCh, std::memory_order_relaxed);
                    if ((!wasSynced || prevCh != mCh) && onMasterChannelsChanged) {
                        auto cbCh = onMasterChannelsChanged;
                        juce::MessageManager::callAsync ([cbCh, mCh]() { cbCh (mCh); });
                    }
                    double prevSr = detectedMasterSampleRate.exchange (mp.sampleRate, std::memory_order_relaxed);
                    if (mp.sampleRate > 8000.0 && std::abs (prevSr - mp.sampleRate) > 1.0 && onMasterSampleRateChanged) {
                        double newSr = mp.sampleRate;
                        auto cb = onMasterSampleRateChanged;
                        juce::MessageManager::callAsync ([cb, newSr]() { cb (newSr); });
                    }
                }
            } else if (!isMasterRole.load() && matchedBandIdx == curActBand && senderIp == activeMasterIp && hdr.sessionToken == activeRxToken) {
                if (hdr.seqNum == 0) continue;
                if (hdr.seqNum > maxRxDataSeq) {
                    uint64_t shift = hdr.seqNum - maxRxDataSeq;
                    rxDataWindowMask = (shift >= 64) ? 1ULL : ((rxDataWindowMask << shift) | 1ULL);
                    maxRxDataSeq = hdr.seqNum;
                } else {
                    uint64_t diff = maxRxDataSeq - hdr.seqNum;
                    if (diff >= 64 || (rxDataWindowMask & (1ULL << diff)) != 0) continue;
                    rxDataWindowMask |= (1ULL << diff);
                }

                if (hdr.pktType == 3 && hdr.payloadBytes >= sizeof (StageMidiPayload)) {
                    if (isFohMultiBandMode() && !allowMidiInFoh) continue;
                    StageMidiPayload mp {};
                    std::memcpy (&mp, buf + sizeof (hdr), sizeof (mp));
                    if (mp.msgLen > 0 && mp.msgLen <= 16 && onIncomingNetworkMidi) {
                        juce::MidiMessage m (mp.data, mp.msgLen);
                        auto cb = onIncomingNetworkMidi;
                        juce::MessageManager::callAsync ([cb, m]() { cb (m); });
                    }
                } else if (hdr.pktType == 4 && hdr.payloadBytes > sizeof (StageAudioChunkHeader)) {
                    if (localSlaveSrMismatch.load (std::memory_order_relaxed)) continue;
                    StageAudioChunkHeader chHdr {};
                    std::memcpy (&chHdr, buf + sizeof (hdr), sizeof (chHdr));
                    int startCh = juce::jlimit (0, 30, (int) chHdr.startCh);
                    int chunkCh = juce::jlimit (1, 32 - startCh, (int) chHdr.chunkCh);
                    int nFrames = juce::jlimit (1, 128, (int) chHdr.numFrames);
                    unpackAudioSamples (buf + sizeof (hdr) + sizeof (chHdr), (size_t) hdr.payloadBytes - sizeof (chHdr),
                                        rxScratch, startCh, chunkCh, nFrames, (int) chHdr.bitDepth);
                    bool isLast = (startCh + chunkCh >= (int) hdr.flags);
                    audioRing.pushMulti (rxPtrs + startCh, chunkCh, nFrames, startCh, isLast);
                }
            }
        }
    }

    std::unique_ptr<juce::DatagramSocket> socket;
    mutable juce::SpinLock stateLock, socketLock;
    std::map<uint64_t, BandRuntimeStatus> bandStatuses;

    uint64_t localNodeUUID = 0;
    uint32_t currentEpoch = 0;
    uint64_t currentToken = 0;
    uint64_t sipK0 = 0, sipK1 = 0;
    struct ConnectedSlaveInfo
    {
        juce::String ip;
        juce::String name;
        double sampleRate = 48000.0;
        juce::int64 lastSeenMs = 0;
        bool rejected = false;
        bool srMismatch = false;
        bool hasAudioSlot = false;
        int returnChannels = 0;
    };
    std::atomic<uint64_t> txSeqNum { 1 };
    std::map<uint64_t, ConnectedSlaveInfo> knownSlavesByUuid;

    juce::String activeMasterIp;
    juce::String joinedMulticastIp;
    uint64_t activeRxToken = 0;
    uint32_t activeRxEpoch = 0;
    uint64_t lastRxClockSeq = 0;
    uint64_t maxRxDataSeq   = 0;
    uint64_t rxDataWindowMask = 0;
    uint32_t lastRxResetCounter = 0;
};
