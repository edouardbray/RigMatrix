/**
 * @file MidiBridgeAndMerger.h
 * @brief Complete MIDI control & SysEx synchronization layer for RigMatrix.
 *
 * Components:
 * - MidiEventItem: Serializable MIDI command (PC, CC, Note, Pitch, Pressure, Aftertouch, RT, SysEx).
 * - MidiOutputMerger: Thread-safe dispatcher separating general MIDI outputs from the dedicated
 *   FAMC SysEx port (prevents feedback loops). Audio/background threads never block and never
 *   invoke UI callbacks directly; TX logs go through txLogQueue[64].
 * - MidiMessageProcessor: Audio-graph MIDI block emitting ON/OFF event lists.
 * - MidiSyncBridge: Bidirectional protocol parser/emitter for Standard MIDI (128 CC / 128 scenes),
 *   RigMatrix Native (RGMX), and Axe-Fx II / FAMC Liquid Foot+ / MFC-101 / RJM SysEx.
 *
 * WARNING: Fractal/FAMC packet layouts, hardcoded checksums (e.g. 0x21 0x27), and
 *          Thread::sleep delays in sendFractalPacket() are calibrated on physical hardware.
 *          Do NOT alter them without testing on a real foot controller.
 */

#pragma once
#include <JuceHeader.h>

/// @brief Serializable MIDI message entry used by MidiMessageProcessor ON/OFF lists.
struct MidiEventItem
{
    int channel = 1;
    int type = 0;
    int data1 = 0;
    int data2 = 127;
    juce::String sysexHex;

    /// @brief Encodes this descriptor into a JUCE MidiMessage (strips optional F0/F7 wrappers on SysEx).
    juce::MidiMessage toJuceMessage() const
    {
        int ch = juce::jlimit (1, 16, channel);
        int d1 = juce::jlimit (0, 127, data1), d2 = juce::jlimit (0, 127, data2);
        switch (type) {
            case 0: return juce::MidiMessage::programChange (ch, d1);
            case 1: return juce::MidiMessage::controllerEvent (ch, d1, d2);
            case 2: return juce::MidiMessage::noteOn (ch, d1, (juce::uint8) d2);
            case 3: return juce::MidiMessage::noteOff (ch, d1, (juce::uint8) d2);
            case 4: return juce::MidiMessage::pitchWheel (ch, juce::jlimit (0, 16383, data1));
            case 5: return juce::MidiMessage::channelPressureChange (ch, d1);
            case 6: return juce::MidiMessage::aftertouchChange (ch, d1, d2);
            case 7: return (d1 == 1) ? juce::MidiMessage::midiStop() : ((d1 == 2) ? juce::MidiMessage::midiContinue() : juce::MidiMessage::midiStart());
            case 8: {
                juce::MemoryBlock mb;
                mb.loadFromHexString (sysexHex);
                if (mb.getSize() > 0) {
                    const auto* raw = static_cast<const uint8_t*> (mb.getData());
                    int sz = (int) mb.getSize();
                    if (raw[0] == 0xF0 && raw[sz - 1] == 0xF7 && sz >= 2)
                        return juce::MidiMessage::createSysExMessage (raw + 1, sz - 2);
                    return juce::MidiMessage::createSysExMessage (raw, sz);
                }
                return juce::MidiMessage::midiContinue();
            }
            default: return juce::MidiMessage::controllerEvent (ch, d1, d2);
        }
    }
};

/**
 * @brief Thread-safe MIDI TX/Soft-Thru merger isolating dedicated FAMC ports from general outputs.
 *        Outgoing RX/TX monitor logging is queued through a fixed-size circular txLogQueue
 *        (non-blocking ScopedTryLockType) and drained on the Message Thread via flushPendingTxLogs().
 */
class MidiOutputMerger
{
public:
    std::vector<std::unique_ptr<juce::MidiOutput>> generalOutputs;
    std::unique_ptr<juce::MidiOutput> famcOutput;
    bool softThruEnabled = true;
    std::function<void (const juce::MidiMessage&)> onTxLogged;

    /// @brief Reopens general and dedicated FAMC MIDI outputs atomically under lock.
    ///        The dedicated FAMC port is excluded from generalOutputs to avoid SysEx loops.
    void setOutputs (const juce::StringArray& generalIds, const juce::String& famcOutId, bool famcActive)
    {
        std::vector<std::unique_ptr<juce::MidiOutput>> newGeneral;
        std::unique_ptr<juce::MidiOutput> newFamc;
        if (famcActive && famcOutId.isNotEmpty())
            newFamc = juce::MidiOutput::openDevice (famcOutId);
        for (const auto& id : generalIds) {
            if (id.isEmpty() || (famcActive && id == famcOutId)) continue;
            if (auto out = juce::MidiOutput::openDevice (id))
                newGeneral.push_back (std::move (out));
        }
        {
            const juce::SpinLock::ScopedLockType sl (lock);
            std::swap (generalOutputs, newGeneral);
            std::swap (famcOutput, newFamc);
        }
    }

    /// @brief Stores a short (<=16-byte) MIDI message for deferred transmission when lock is contended.
    void enqueueFromBackgroundThread (const juce::MidiMessage& msg, bool toFamc)
    {
        if (msg.getRawDataSize() > 16) return;
        const juce::SpinLock::ScopedLockType ql (queueLock);
        int nextW = (audioQWrite + 1) & 63;
        if (nextW != audioQRead) {
            audioQueue[(size_t) audioQWrite].size = msg.getRawDataSize();
            audioQueue[(size_t) audioQWrite].toFamc = toFamc;
            std::memcpy (audioQueue[(size_t) audioQWrite].data, msg.getRawData(), (size_t) msg.getRawDataSize());
            audioQWrite = nextW;
        }
    }

    /// @brief Non-blocking TX monitor capture (drops MIDI Clock / Active Sense and yields if locked).
    void enqueueTxLog (const juce::MidiMessage& msg) noexcept
    {
        const int sz = msg.getRawDataSize();
        if (sz <= 0 || sz > 16 || msg.isMidiClock() || msg.isActiveSense()) return;
        const juce::SpinLock::ScopedTryLockType tl (txLogLock);
        if (!tl.isLocked()) return;
        const int nextW = (txLogWrite + 1) & 63;
        if (nextW != txLogRead) {
            txLogQueue[(size_t) txLogWrite].size = sz;
            std::memcpy (txLogQueue[(size_t) txLogWrite].data, msg.getRawData(), (size_t) sz);
            txLogWrite = nextW;
        }
    }

    /// @brief Message-thread drain forwarding queued TX messages to the UI MIDI monitor callback.
    void flushPendingTxLogs()
    {
        if (!onTxLogged) {
            const juce::SpinLock::ScopedLockType tl (txLogLock);
            txLogRead = txLogWrite;
            return;
        }
        std::array<QueuedLog, 64> batch {};
        int count = 0;
        {
            const juce::SpinLock::ScopedLockType tl (txLogLock);
            while (txLogRead != txLogWrite && count < 64) {
                batch[(size_t) count++] = txLogQueue[(size_t) txLogRead];
                txLogRead = (txLogRead + 1) & 63;
            }
        }
        for (int i = 0; i < count; ++i)
            onTxLogged (juce::MidiMessage (batch[(size_t) i].data, batch[(size_t) i].size));
    }

    /// @brief Sends all queued background MIDI messages. Caller MUST already hold `lock`.
    void flushLocked()
    {
        for (;;) {
            QueuedMidi item;
            {
                const juce::SpinLock::ScopedLockType ql (queueLock);
                if (audioQRead == audioQWrite) break;
                item = audioQueue[(size_t) audioQRead];
                audioQRead = (audioQRead + 1) & 63;
            }
            juce::MidiMessage msg (item.data, item.size);
            if (item.toFamc && famcOutput != nullptr)
                famcOutput->sendMessageNow (msg);
            else
                for (auto& out : generalOutputs)
                    if (out != nullptr) out->sendMessageNow (msg);
            enqueueTxLog (msg);
        }
    }

    /// @brief Periodic Message-Thread pump (60 Hz) draining audioQueue and txLogQueue.
    void flushPendingAudioMidi()
    {
        {
            const juce::SpinLock::ScopedTryLockType sl (lock);
            if (sl.isLocked())
                flushLocked();
        }
        auto* mm = juce::MessageManager::getInstanceWithoutCreating();
        if (mm != nullptr && mm->isThisTheMessageThread())
            flushPendingTxLogs();
    }

    /// @brief Sends a message to all general MIDI outputs (non-blocking try-lock off the Message Thread).
    void sendMessage (const juce::MidiMessage& msg)
    {
        auto* mm = juce::MessageManager::getInstanceWithoutCreating();
        if (mm == nullptr || !mm->isThisTheMessageThread()) {
            const juce::SpinLock::ScopedTryLockType trySl (lock);
            if (trySl.isLocked()) {
                flushLocked();
                for (auto& out : generalOutputs) if (out != nullptr) out->sendMessageNow (msg);
                enqueueTxLog (msg);
            } else {
                enqueueFromBackgroundThread (msg, false);
            }
            return;
        }
        {
            const juce::SpinLock::ScopedLockType sl (lock);
            flushLocked();
            for (auto& out : generalOutputs)
                if (out != nullptr) out->sendMessageNow (msg);
        }
        flushPendingTxLogs();
        if (onTxLogged) onTxLogged (msg);
    }

    /// @brief Sends a message to the dedicated FAMC output (falls back to general outputs if unset).
    void sendFamcMessage (const juce::MidiMessage& msg)
    {
        auto* mm = juce::MessageManager::getInstanceWithoutCreating();
        if (mm == nullptr || !mm->isThisTheMessageThread()) {
            const juce::SpinLock::ScopedTryLockType trySl (lock);
            if (trySl.isLocked()) {
                flushLocked();
                if (famcOutput != nullptr) famcOutput->sendMessageNow (msg);
                else for (auto& out : generalOutputs) if (out != nullptr) out->sendMessageNow (msg);
                enqueueTxLog (msg);
            } else {
                enqueueFromBackgroundThread (msg, true);
            }
            return;
        }
        {
            const juce::SpinLock::ScopedLockType sl (lock);
            flushLocked();
            if (famcOutput != nullptr) {
                famcOutput->sendMessageNow (msg);
            } else {
                for (auto& out : generalOutputs)
                    if (out != nullptr) out->sendMessageNow (msg);
            }
        }
        flushPendingTxLogs();
        if (onTxLogged) onTxLogged (msg);
    }

    /// @brief Soft-Thru forwarder; always skips SysEx and traffic arriving from the dedicated FAMC port.
    void forwardIncomingThru (const juce::MidiMessage& msg, bool fromFamc = false)
    {
        if (!softThruEnabled || fromFamc || msg.isSysEx()) return;
        sendMessage (msg);
    }
private:
    struct QueuedMidi { uint8_t data[16] {}; int size = 0; bool toFamc = false; };
    struct QueuedLog  { uint8_t data[16] {}; int size = 0; };
    std::array<QueuedMidi, 64> audioQueue {};
    std::array<QueuedLog, 64>  txLogQueue {};
    int audioQRead = 0, audioQWrite = 0;
    int txLogRead = 0, txLogWrite = 0;
    juce::SpinLock queueLock, txLogLock, lock;
};

/// @brief Emits configurable ON/OFF MIDI event lists (9 types incl. SysEx); supports FAMC block linking.
class MidiMessageProcessor : public juce::AudioProcessor
{
public:
    juce::String userLabel;
    std::vector<MidiEventItem> onMessages, offMessages;
    std::function<void (const std::vector<MidiEventItem>&)> onSendList;

    MidiMessageProcessor() : AudioProcessor (BusesProperties()) {}

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "MIDI"; }
    void prepareToPlay (double, int) override {}
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void triggerOn()  { if (onSendList && !onMessages.empty())  onSendList (onMessages); }
    void triggerOff() { if (onSendList && !offMessages.empty()) onSendList (offMessages); }

    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return true; }
    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return true; }
    bool isMidiEffect() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        juce::MemoryOutputStream o (dest, true);
        o.writeString (userLabel);
        auto writeList = [&](const std::vector<MidiEventItem>& lst) {
            o.writeInt ((int) lst.size());
            for (const auto& it : lst) { o.writeInt (it.channel); o.writeInt (it.type); o.writeInt (it.data1); o.writeInt (it.data2); o.writeString (it.sysexHex); }
        };
        writeList (onMessages); writeList (offMessages);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (size < 4) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        userLabel = in.readString();
        auto readList = [&](std::vector<MidiEventItem>& lst) {
            lst.clear(); int cnt = in.readInt();
            for (int i = 0; i < cnt && !in.isExhausted(); ++i) {
                MidiEventItem it; it.channel = in.readInt(); it.type = in.readInt(); it.data1 = in.readInt(); it.data2 = in.readInt();
                if (!in.isExhausted()) it.sysexHex = in.readString();
                lst.push_back (it);
            }
        };
        readList (onMessages); readList (offMessages);
    }
};

/// @brief Custom MIDI Program Change redirect entry mapping an incoming PC to (preset, scene).
struct PcMapEntry { int targetPreset = 0; int targetScene = 0; };
/// @brief Static Fractal Axe-Fx II block definition with default CC, X/Y CC, and 5-byte SysEx signature.
struct FamcBlockDef { int blockId; const char* code; const char* label; int defaultCC; int defaultXYCC; std::array<uint8_t, 5> sig; };
/// @brief Current bypass and X/Y runtime state reported for an exposed FAMC block.
struct FamcBlockRuntimeState { bool active = false; bool isY = false; };

/**
 * @brief Bidirectional MIDI / SysEx bridge supporting Standard MIDI (128 CC / 128 Scenes),
 *        RigMatrix Native RGMX SysEx, and hardware-calibrated Axe-Fx II / FAMC / MFC-101 / RJM sync.
 *
 * WARNING: Hardcoded checksums (e.g., 0x21 0x27) and sendFractalPacket() pacing are calibrated
 *          against physical FAMC Liquid Foot+ hardware. Do not alter without hardware re-validation.
 */
struct MidiSyncBridge
{
    enum SyncMode { SyncStandard = 0, SyncRigMatrix = 1, SyncFAMC = 2 };
    int syncMode = SyncStandard;
    int systemChannel = 1;
    int sceneSelectCC = 34;
    int tunerToggleCC = 15;
    int tapTempoCC    = 36;
    int saveSceneCC   = 16;
    int savePresetCC  = 17;
    int revertAllCC   = 18;
    uint8_t fractalModelId = 0x03;
    bool useCustomPcMap = false;
    double lastBankSelectMs = 0.0;
    std::array<PcMapEntry, 128> pcMap;
    std::map<int, int> famcBlockToCC;
    std::map<int, int> famcBlockToXYCC;
    mutable juce::SpinLock bridgeLock;

    std::function<void (int)> onIncomingPresetChange, onIncomingSceneChange;
    std::function<void (int presetIdx, int sceneIdx)> onIncomingMappedPc;
    std::function<void (bool active)> onIncomingTunerCC;
    std::function<void()> onIncomingTapTempo, onIncomingMidiClock, onIncomingSaveScene, onIncomingSavePreset, onIncomingRevertAll;
    std::function<void (int ccNum, bool active)> onIncomingBlockBypassCC;
    std::function<void (int ch, int cc, int val)> onIncomingModifierCC;
    std::function<void()> onControllerSyncRequest;
    std::function<void()> onControllerNameRequest;
    std::function<void()> onControllerSceneRequest;
    std::function<void (uint8_t)> onControllerVersionRequest;

    static const std::vector<FamcBlockDef>& getFamcBlocks()
    {
        static const std::vector<FamcBlockDef> list = {
            { 100, "COMP1", "Compressor 1",      43, -1,  { 0x03, 0x56, 0x7C, 0x27, 0x06 } }, { 101, "COMP2", "Compressor 2",      44, -1,  { 0x03, 0x58, 0x7C, 0x2F, 0x06 } },
            { 102, "GEQ1",  "Graphic EQ 1",      62, -1,  { 0x03, 0x7C, 0x7C, 0x37, 0x06 } }, { 103, "GEQ2",  "Graphic EQ 2",      63, -1,  { 0x03, 0x7E, 0x7C, 0x3F, 0x06 } },
            { 158, "GEQ3",  "Graphic EQ 3",      64, -1,  { 0x03, 0x00, 0x7D, 0x07, 0x7A } }, { 159, "GEQ4",  "Graphic EQ 4",      65, -1,  { 0x03, 0x02, 0x7D, 0x0F, 0x7A } },
            { 104, "PEQ1",  "Parametric EQ 1",   71, -1,  { 0x03, 0x0E, 0x7D, 0x47, 0x06 } }, { 105, "PEQ2",  "Parametric EQ 2",   72, -1,  { 0x03, 0x10, 0x7D, 0x4F, 0x06 } },
            { 160, "PEQ3",  "Parametric EQ 3",   73, -1,  { 0x03, 0x12, 0x7D, 0x17, 0x7A } }, { 161, "PEQ4",  "Parametric EQ 4",   74, -1,  { 0x03, 0x14, 0x7D, 0x1F, 0x7A } },
            { 106, "AMP1",  "Amp 1",             37, 100, { 0x01, 0x4A, 0x10, 0x53, 0x06 } }, { 107, "AMP2",  "Amp 2",             38, 101, { 0x03, 0x4C, 0x14, 0x5B, 0x06 } },
            { 108, "CAB1",  "Cab 1",             39, 102, { 0x03, 0x4E, 0x18, 0x63, 0x06 } }, { 109, "CAB2",  "Cab 2",             40, 103, { 0x03, 0x50, 0x1C, 0x6B, 0x06 } },
            { 110, "REV1",  "Reverb 1",          83, 116, { 0x03, 0x26, 0x51, 0x73, 0x06 } }, { 111, "REV2",  "Reverb 2",          84, 117, { 0x03, 0x28, 0x55, 0x7B, 0x06 } },
            { 112, "DLY1",  "Delay 1",           47, 106, { 0x03, 0x5E, 0x28, 0x03, 0x07 } }, { 113, "DLY2",  "Delay 2",           48, 107, { 0x03, 0x60, 0x2C, 0x0B, 0x07 } },
            { 114, "MTD1",  "MultiDelay 1",      69, -1,  { 0x03, 0x0A, 0x7D, 0x17, 0x07 } }, { 115, "MTD2",  "MultiDelay 2",      70, -1,  { 0x03, 0x0C, 0x7D, 0x1F, 0x07 } },
            { 116, "CHO1",  "Chorus 1",          41, 104, { 0x03, 0x52, 0x20, 0x23, 0x07 } }, { 117, "CHO2",  "Chorus 2",          42, 105, { 0x03, 0x54, 0x24, 0x2B, 0x07 } },
            { 118, "FLG1",  "Flanger 1",         56, 110, { 0x03, 0x70, 0x38, 0x33, 0x07 } }, { 119, "FLG2",  "Flanger 2",         57, 111, { 0x03, 0x72, 0x3C, 0x3B, 0x07 } },
            { 120, "ROT1",  "Rotary 1",          86, 118, { 0x03, 0x2C, 0x75, 0x43, 0x07 } }, { 121, "ROT2",  "Rotary 2",          87, 119, { 0x03, 0x2E, 0x79, 0x4B, 0x07 } },
            { 122, "PHS1",  "Phaser 1",          75, 112, { 0x03, 0x16, 0x41, 0x53, 0x07 } }, { 123, "PHS2",  "Phaser 2",          76, 113, { 0x03, 0x18, 0x45, 0x5B, 0x07 } },
            { 124, "WAH1",  "Wah 1",             97, 125, { 0x03, 0x42, 0x59, 0x63, 0x07 } }, { 125, "WAH2",  "Wah 2",             98, 126, { 0x03, 0x44, 0x5D, 0x6B, 0x07 } },
            { 126, "FRM1",  "Formant 1",         58, -1,  { 0x03, 0x74, 0x7C, 0x77, 0x07 } }, { 157, "TMA1",  "Tone Match 1",      99, -1,  { 0x03, 0x38, 0x7D, 0x17, 0x79 } },
            { 127, "VOL1",  "Volume/Pan 1",      93, -1,  { 0x03, 0x3A, 0x7D, 0x7F, 0x07 } }, { 128, "VOL2",  "Volume/Pan 2",      94, -1,  { 0x03, 0x3C, 0x7D, 0x37, 0x7A } },
            { 162, "VOL3",  "Volume/Pan 3",      95, -1,  { 0x03, 0x3E, 0x7D, 0x3F, 0x7A } }, { 163, "VOL4",  "Volume/Pan 4",      96, -1,  { 0x03, 0x40, 0x7D, 0x47, 0x7A } },
            { 129, "TRM1",  "Tremolo/Pan 1",     90, -1,  { 0x03, 0x34, 0x7D, 0x07, 0x78 } }, { 130, "TRM2",  "Tremolo/Pan 2",     91, -1,  { 0x03, 0x36, 0x7D, 0x0F, 0x78 } },
            { 131, "PIT1",  "Pitch 1",           77, 114, { 0x03, 0x1A, 0x49, 0x13, 0x78 } }, { 132, "PIT2",  "Pitch 2",           78, 115, { 0x03, 0x1C, 0x4D, 0x4B, 0x79 } },
            { 133, "FIL1",  "Filter 1",          52, -1,  { 0x03, 0x68, 0x7C, 0x1F, 0x78 } }, { 134, "FIL2",  "Filter 2",          53, -1,  { 0x03, 0x6A, 0x7C, 0x27, 0x78 } },
            { 164, "FIL3",  "Filter 3",          54, -1,  { 0x03, 0x6C, 0x7C, 0x27, 0x7A } }, { 165, "FIL4",  "Filter 4",          55, -1,  { 0x03, 0x6E, 0x7C, 0x2F, 0x7A } },
            { 135, "DRV1",  "Drive 1",           49, 108, { 0x03, 0x62, 0x30, 0x2B, 0x78 } }, { 136, "DRV2",  "Drive 2",           50, 109, { 0x03, 0x64, 0x34, 0x33, 0x78 } },
            { 137, "ENH1",  "Enhancer 1",        51, -1,  { 0x03, 0x66, 0x7C, 0x3F, 0x78 } }, { 138, "FXL1",  "FX Loop 1",         59, -1,  { 0x03, 0x76, 0x7C, 0x47, 0x78 } },
            { 141, "GATE1", "Noise Gate 1",      60, -1,  { 0x03, 0x78, 0x7C, 0x37, 0x79 } }, { 142, "GATE2", "Noise Gate 2",      61, -1,  { 0x03, 0x7A, 0x7C, 0x3F, 0x79 } },
            { 143, "RING1", "Ring Mod 1",        85, -1,  { 0x03, 0x2A, 0x7D, 0x47, 0x79 } }, { 146, "VOC1",  "Vocoder 1",         92, -1,  { 0x03, 0x46, 0x7D, 0x57, 0x7A } },
            { 144, "SYN1",  "Synth 1",           88, -1,  { 0x03, 0x30, 0x7D, 0x07, 0x79 } }, { 145, "SYN2",  "Synth 2",           89, -1,  { 0x03, 0x32, 0x7D, 0x0F, 0x79 } },
            { 147, "MEG1",  "Megatap Delay 1",   66, -1,  { 0x03, 0x04, 0x7D, 0x1F, 0x79 } },
            { 148, "XVR1",  "Crossover 1",       45, -1,  { 0x03, 0x5A, 0x7C, 0x27, 0x79 } }, { 149, "XVR2",  "Crossover 2",       46, -1,  { 0x03, 0x5C, 0x7C, 0x2F, 0x79 } },
            { 150, "MBC1",  "Multiband Comp 1",  67, -1,  { 0x03, 0x06, 0x7D, 0x57, 0x79 } }, { 151, "MBC2",  "Multiband Comp 2",  68, -1,  { 0x03, 0x08, 0x7D, 0x5F, 0x79 } },
            { 152, "QCH1",  "Quad Chorus 1",     79, -1,  { 0x03, 0x1E, 0x7D, 0x67, 0x79 } }, { 153, "QCH2",  "Quad Chorus 2",     80, -1,  { 0x03, 0x20, 0x7D, 0x6F, 0x79 } },
            { 154, "RES1",  "Resonator 1",       81, -1,  { 0x03, 0x22, 0x7D, 0x77, 0x79 } }, { 155, "RES2",  "Resonator 2",       82, -1,  { 0x03, 0x24, 0x7D, 0x7F, 0x79 } }
        };
        return list;
    }

    static bool supportsXY (int blockId)
    {
        for (const auto& b : getFamcBlocks())
            if (b.blockId == blockId) return b.defaultXYCC >= 0;
        return false;
    }

    static juce::String getFamcCodeForId (int id, int xy = 0)
    {
        for (const auto& b : getFamcBlocks())
            if (b.blockId == id) return juce::String (b.code) + (xy == 1 ? "-X/Y" : "");
        return "BLK:--";
    }

    void resetFamcDefaults()
    {
        const juce::SpinLock::ScopedLockType sl (bridgeLock);
        famcBlockToCC.clear();
        famcBlockToXYCC.clear();
        for (const auto& b : getFamcBlocks()) {
            famcBlockToCC[b.blockId] = b.defaultCC;
            if (b.defaultXYCC >= 0)
                famcBlockToXYCC[b.blockId] = b.defaultXYCC;
        }
    }

    int getBlockIdForIncomingCC (int cc) const
    {
        const juce::SpinLock::ScopedLockType sl (bridgeLock);
        for (const auto& kv : famcBlockToCC) if (kv.second == cc) return kv.first;
        return 0;
    }

    int getBlockIdForIncomingXYCC (int cc) const
    {
        const juce::SpinLock::ScopedLockType sl (bridgeLock);
        for (const auto& kv : famcBlockToXYCC) if (kv.second == cc && cc >= 0) return kv.first;
        return 0;
    }

    MidiSyncBridge()
    {
        for (int i = 0; i < 128; ++i) { pcMap.at ((size_t) i).targetPreset = i; pcMap.at ((size_t) i).targetScene = 0; }
        resetFamcDefaults();
    }
    /**
     * @brief Dispatches incoming MIDI Clock, Fractal SysEx queries (0x0E/0x0F/0x29/0x13/0x08),
     *        reserved system channel messages (PC, Scene CC, Tuner, Tap, Save, Revert), block
     *        bypass CCs, and non-system-channel modifier CCs.
     */
    void handleIncomingMidi (const juce::MidiMessage& msg)
    {
        if (msg.isMidiClock()) { if (onIncomingMidiClock) onIncomingMidiClock(); return; }
        if (msg.isSysEx() && msg.getSysExDataSize() >= 5) {
            const auto* d = msg.getSysExData();
            if (*(d + 0) == 0x00 && *(d + 1) == 0x01 && *(d + 2) == 0x74) {
                if (*(d + 3) == 0x03 || *(d + 3) == 0x06 || *(d + 3) == 0x07)
                    fractalModelId = *(d + 3);
                if (*(d + 4) == 0x0E && onControllerSyncRequest)
                    onControllerSyncRequest();
                else if (*(d + 4) == 0x0F && onControllerNameRequest)
                    onControllerNameRequest();
                else if (*(d + 4) == 0x29 && onControllerSceneRequest)
                    onControllerSceneRequest();
                else if ((*(d + 4) == 0x13 || *(d + 4) == 0x08) && onControllerVersionRequest)
                    onControllerVersionRequest (*(d + 4));
            }
            return;
        }
        int ch = msg.getChannel();
        if (ch == systemChannel) {
            if (msg.isProgramChange()) {
                double nowMs = juce::Time::getMillisecondCounterHiRes();
                int pc = juce::jlimit (0, 127, msg.getProgramChangeNumber());
                // In FAMC mode, ignore stray PC messages not preceded by Bank Select (CC 0) within 250 ms.
                if (syncMode == SyncFAMC) {
                    if (lastBankSelectMs <= 0.0 || (nowMs - lastBankSelectMs) > 250.0)
                        return;
                    lastBankSelectMs = 0.0;
                }
                if (useCustomPcMap && onIncomingMappedPc) onIncomingMappedPc (pcMap[(size_t) pc].targetPreset, pcMap[(size_t) pc].targetScene);
                else if (onIncomingPresetChange) onIncomingPresetChange (pc);
            } else if (msg.isPitchWheel()) {
                return;
            } else if (msg.isController()) {
                int cc = msg.getControllerNumber(), val = msg.getControllerValue();
                if (cc == 0 || cc == 32) {
                    if (cc == 0) lastBankSelectMs = juce::Time::getMillisecondCounterHiRes();
                    return;
                }
                if (cc == sceneSelectCC && onIncomingSceneChange) {
                    int maxSc = (syncMode == SyncFAMC) ? 7 : 127;
                    onIncomingSceneChange (juce::jlimit (0, maxSc, val));
                }
                else if (cc == tunerToggleCC && onIncomingTunerCC) onIncomingTunerCC (val >= 64);
                else if (cc == tapTempoCC && val >= 64 && onIncomingTapTempo) onIncomingTapTempo();
                else if (cc == saveSceneCC && val >= 64 && onIncomingSaveScene) onIncomingSaveScene();
                else if (cc == savePresetCC && val >= 64 && onIncomingSavePreset) onIncomingSavePreset();
                else if (cc == revertAllCC && val >= 64 && onIncomingRevertAll) onIncomingRevertAll();
                else if (cc != sceneSelectCC && cc != tunerToggleCC && cc != tapTempoCC
                         && cc != saveSceneCC && cc != savePresetCC && cc != revertAllCC && onIncomingBlockBypassCC) onIncomingBlockBypassCC (cc, val >= 64);
            }
        } else if (msg.isController() && onIncomingModifierCC) {
            onIncomingModifierCC (ch, msg.getControllerNumber(), msg.getControllerValue());
        }
    }

    void sendPresetOnlyToFamc (MidiOutputMerger& merger, int presetIdx)
    {
        if (syncMode != SyncFAMC) return;
        int p = juce::jlimit (0, 383, presetIdx);
        uint8_t msb = (uint8_t) ((p >> 7) & 0x7F);
        uint8_t lsb = (uint8_t) (p & 0x7F);
        merger.sendFamcMessage (juce::MidiMessage::controllerEvent (systemChannel, 0, msb));
        merger.sendFamcMessage (juce::MidiMessage::programChange (systemChannel, lsb));
        uint8_t pCs = (uint8_t) ((0xF0 ^ 0x00 ^ 0x01 ^ 0x74 ^ fractalModelId ^ 0x14 ^ msb ^ lsb) & 0x7F);
        uint8_t pPkt[] = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x14, msb, lsb, pCs, 0xF7 };
        merger.sendFamcMessage (juce::MidiMessage (pPkt, sizeof (pPkt)));
        sendFamcDirtyNotify (merger);
    }

    void sendSceneOnlyToFamc (MidiOutputMerger& merger, int sceneIdx)
    {
        if (syncMode != SyncFAMC) return;
        uint8_t sc = (uint8_t) (sceneIdx & 0x07);
        uint8_t sCs = (uint8_t) ((0xF0 ^ 0x00 ^ 0x01 ^ 0x74 ^ fractalModelId ^ 0x29 ^ sc) & 0x7F);
        uint8_t sPkt[] = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x29, sc, sCs, 0xF7 };
        merger.sendFamcMessage (juce::MidiMessage (sPkt, sizeof (sPkt)));
    }

    void sendFirmwareVersionToFamc (MidiOutputMerger& merger, uint8_t queryCmd)
    {
        if (syncMode != SyncFAMC) return;
        if (queryCmd == 0x13) {
            uint8_t pkt[] = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x13, 0x54, 0x41, 0xF7 };
            merger.sendFamcMessage (juce::MidiMessage (pkt, sizeof (pkt)));
        } else if (queryCmd == 0x08) {
            uint8_t verMaj = 0x0A, verMin = 0x01; // Quantum 10.01
            uint8_t cs = (uint8_t) ((0xF0 ^ 0x00 ^ 0x01 ^ 0x74 ^ fractalModelId ^ 0x08 ^ verMaj ^ verMin) & 0x7F);
            uint8_t pkt[] = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x08, verMaj, verMin, cs, 0xF7 };
            merger.sendFamcMessage (juce::MidiMessage (pkt, sizeof (pkt)));
        }
    }

    void sendStateToController (MidiOutputMerger& merger, int presetIdx, const juce::String& presetName, int sceneIdx, const juce::String& sceneName, bool isPresetLoad = false)
    {
        if (syncMode == SyncStandard) return;
        if (syncMode == SyncRigMatrix) {
            juce::String payload = "RGMX|STATE|" + juce::String (presetIdx) + "|" + presetName + "|" + juce::String (sceneIdx) + "|" + sceneName;
            sendSysExPayload (merger, 0x10, payload);
        } else if (syncMode == SyncFAMC) {
            if (isPresetLoad)
                sendPresetOnlyToFamc (merger, presetIdx);
            else {
                sendSceneOnlyToFamc (merger, sceneIdx);
                if (useCustomPcMap)
                    sendFamcDirtyNotify (merger);
            }
        }
    }

    void sendSlotStatusToController (MidiOutputMerger& merger, int ccNum, bool active, const juce::String& hexColor, const juce::String& title)
    {
        if (syncMode != SyncRigMatrix) return;
        juce::String payload = "RGMX|IA|" + juce::String (ccNum) + "|" + (active ? "1" : "0") + "|" + hexColor + "|" + title;
        sendSysExPayload (merger, 0x11, payload);
    }

    /**
     * @brief Sends Fractal SysEx 0x0E containing the 5-byte signature of every exposed block
     *        in the active preset/scene (bit 0 = active, bit 1 = Y state).
     */
    void sendFamcPresetBlocksSnapshot (MidiOutputMerger& merger, const std::map<int, FamcBlockRuntimeState>& presentBlocksMap, bool turnOffAbsentCCs, int onlyInvertBlockId = 0)
    {
        if (syncMode != SyncFAMC) return;
        if (turnOffAbsentCCs)
            sendFamcDirtyNotify (merger);
        std::vector<uint8_t> pkt = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x0E };
        for (const auto& kv : presentBlocksMap) {
            int id = kv.first; const auto& st = kv.second;
            bool stateBit = (onlyInvertBlockId > 0 && id == onlyInvertBlockId) ? !st.active : st.active;
            for (const auto& b : getFamcBlocks()) {
                if (b.blockId == id) {
                    uint8_t b0 = (uint8_t) (b.sig.at (0) & ~0x03);
                    if (stateBit) b0 |= 0x01;
                    if (st.isY)   b0 |= 0x02;
                    pkt.push_back (b0);
                    pkt.push_back (b.sig.at (1));
                    pkt.push_back (b.sig.at (2));
                    pkt.push_back (b.sig.at (3));
                    pkt.push_back (b.sig.at (4));
                    break;
                }
            }
        }
        pkt.push_back (0xF7);
        merger.sendFamcMessage (juce::MidiMessage (pkt.data(), (int) pkt.size()));
    }

    void sendFamcDirtyNotify (MidiOutputMerger& merger)
    {
        if (syncMode != SyncFAMC) return;
        uint8_t dirtyPkt[] = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x21, 0x27, 0xF7 };
        merger.sendFamcMessage (juce::MidiMessage (dirtyPkt, sizeof (dirtyPkt)));
    }

    void sendFamcHeartbeat (MidiOutputMerger& merger)
    {
        if (syncMode != SyncFAMC) return;
        std::vector<uint8_t> pkt = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x10 };
        sendFractalPacket (merger, pkt);
    }

    void sendTunerStateToController (MidiOutputMerger& merger, bool active)
    {
        if (syncMode == SyncRigMatrix)
            sendSysExPayload (merger, 0x13, juce::String ("RGMX|TUNER|") + (active ? "1" : "0"));
    }

    void sendTunerDataToController (MidiOutputMerger& merger, const juce::String& noteName, float cents, float hz)
    {
        if (syncMode == SyncRigMatrix) {
            juce::String payload = "RGMX|TUNE|" + noteName + "|" + juce::String (cents, 1) + "|" + juce::String (hz, 1);
            sendSysExPayload (merger, 0x14, payload);
        } else if (syncMode == SyncFAMC) {
            static const char* notes[] = { "A", "A#", "B", "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#" };
            int noteIdx = 0;
            juce::String base = noteName.trimCharactersAtEnd ("-0123456789");
            for (int i = 0; i < 12; ++i) if (base == notes[i]) { noteIdx = i; break; }
            int fine = juce::jlimit (0, 127, juce::roundToInt (63.0f + (cents / 50.0f) * 63.0f));
            std::vector<uint8_t> pkt = { 0xF0, 0x00, 0x01, 0x74, fractalModelId, 0x0D, (uint8_t) noteIdx, 0x00, (uint8_t) fine };
            sendFractalPacket (merger, pkt);
        }
    }
private:
    /// @brief Appends 7-bit XOR checksum + F7, transmits to FAMC, and paces inter-packet sleeps
    ///        off the Message Thread so hardware foot controllers never overflow their RX buffer.
    void sendFractalPacket (MidiOutputMerger& merger, std::vector<uint8_t>& pkt)
    {
        uint8_t cs = 0;
        for (size_t i = 0; i < pkt.size(); ++i) cs ^= pkt[i];
        pkt.push_back (cs & 0x7F);
        pkt.push_back (0xF7);
        merger.sendFamcMessage (juce::MidiMessage (pkt.data(), (int) pkt.size()));
        if (auto* mm = juce::MessageManager::getInstanceWithoutCreating())
            if (!mm->isThisTheMessageThread())
                juce::Thread::sleep (pkt.size() > 16 ? 8 : 4);
    }
    void sendSysExPayload (MidiOutputMerger& merger, uint8_t cmd, const juce::String& payload)
    {
        juce::MemoryBlock sysex; uint8_t hdr[] = { 0xF0, 0x00, 0x01, 0x74, cmd }, end = 0xF7;
        sysex.append (hdr, sizeof (hdr)); sysex.append (payload.toRawUTF8(), payload.getNumBytesAsUTF8()); sysex.append (&end, 1);
        merger.sendMessage (juce::MidiMessage (sysex.getData(), (int) sysex.getSize()));
    }
};
