/**
 * @file LooperModule.h
 * @brief LOOPER6: Lock-free 6-track x 4-section (A/B/C/D = 24 stereo loops) live stage looper.
 *
 * Threading Model:
 * - Audio Thread (processBlock): Runs the per-track state machine, 4.0 s circular pre-capture,
 *   Auto-Rec detector, direct/WSOLA playback, silent phantom playhead advance, and soft-takeover
 *   Volume/Pan smoothing. Commands arrive via a lock-free SPSC ring (cmdRing[128]).
 * - Background Thread (run): Executes Auto Pocket transient quantization (>1.8 kHz spectral flux,
 *   median pocket offset, +-18 ms deadzone) off the audio thread; publishes ready results atomically.
 * - Message Thread (Editor): Reads relaxed atomics at 30 Hz and submits commands via enqueueCommand().
 *
 * Real-Time Invariants:
 * - All 24 loop slots, undo buffers, quantize buffers, 4.0 s preCapL/R ring, and 2.0 s recPreCapL/R
 *   snapshot buffers are pre-allocated in prepareToPlay(). Zero heap allocations in processBlock().
 * - Implements SyncedBypassProcessor so bypass applies a 5 ms output mute without entering CPU sleep.
 * - Binary state chain is strictly append-only: "LPR6" -> "LPR7" -> "LPR8" -> "LPR9".
 */

#pragma once
#include <JuceHeader.h>
#include "RigMatrixEngine.h"

/**
 * @brief Core DSP processor for the 6-track x 4-section LOOPER6 module.
 *
 * Key features:
 * - Quantization (Off / Bar Only / 1/8 / 1/16) with background Auto Pocket (> 1.8 kHz, +-18 ms deadzone).
 * - Optional Auto-Rec (default OFF): 120 Hz-2.5 kHz bandpass + 45 ms hold + Beat 1 / + Pickup modes.
 * - Soft-takeover MIDI-assignable Selected Track Volume (selTrkVol) and Selected Track Pan (selTrkPan).
 * - Dedicated MIDI channel (default 16, System Channel excluded, CCs 100..127).
 */
class Looper6Processor : public juce::AudioProcessor, public SyncedBypassProcessor, private juce::Thread
{
public:
    static constexpr int numTracks   = 6;
    static constexpr int numPatterns = 4; // A, B, C, D

    /// @brief Per-track transport state machine driving UI LEDs, audio capture, and bar-sync transitions.
    ///        StateStopped/StateArmedPlay still advance playPos silently as a phantom grid reference.
    enum TrackState
    {
        StateEmpty = 0,
        StateArmedRecord = 1,
        StateRecording = 2,
        StatePlaying = 3,
        StateArmedOverdub = 4,
        StateOverdubbing = 5,
        StateArmedStop = 6,
        StateStopped = 7,
        StateArmedDelete = 8,
        StateArmedPlay = 9
    };

    /// @brief Recording/boundary quantization mode (QuantOff disables both bar snap and Auto Pocket).
    enum QuantizeMode
    {
        QuantOff = 0,
        QuantBarOnly = 1,
        QuantEighth = 2,
        QuantSixteenth = 3
    };

    /// @brief Lock-free command opcodes queued from MIDI callbacks or the Editor UI to the audio thread.
    enum CommandType
    {
        CmdNone = 0,
        CmdArmSection = 1,   // arg = 0..3
        CmdSelectTrack = 2,  // arg = 0..5
        CmdRecordTrack = 3,  // arg = 0..5
        CmdDeleteTrack = 4,  // arg = 0..5
        CmdPlayStopTrack = 5,// arg = 0..5
        CmdExprCC = 6        // arg = 0..127
    };

    struct LooperCommand
    {
        int type = CmdNone;
        int arg  = 0;
    };

    // External pointers wired by MainComponent
    MasterTempoEngine* tempoPtr = nullptr;
    SectionSyncBus*    sectionSyncPtr = nullptr;
    std::atomic<int>   reservedSystemChannel { 1 }; // RigMatrix system MIDI channel (excluded from selector)
    std::function<void()> onOutputModeChanged;

    // User-configurable parameters (all atomic / thread-safe)
    juce::String userLabel;
    std::atomic<bool>  multiOutMode      { false }; // false = Stereo Mix (1-2), true = Multi-Out (12 ch)
    std::atomic<bool>  monoInputMode     { true };  // true = duplicate In 1 -> L/R
    std::atomic<bool>  barSyncPlayStart  { false }; // false = Instant phase-locked resume, true = Wait for next bar
    std::atomic<bool>  autoRecEnabled    { false }; // Explicitly OFF by default (unchanged behavior until checked)
    std::atomic<bool>  autoRecPickupMode { false }; // false = Beat 1, true = + Pickup (anacrouse)
    std::atomic<float> autoRecThreshDb   { -32.0f }; // -55.0 .. -10.0 dB
    std::atomic<bool>  autoRecSignalValid { false }; // UI telemetry green LED
    std::atomic<int>   midiChannel       { 16 };    // 1..16 (Omni and RigMatrix system channel excluded)
    std::atomic<int>   quantizeMode      { QuantBarOnly };
    std::atomic<float> quantizeStrength  { 0.75f }; // 0.0 .. 1.0
    std::atomic<bool>  autoPocketFeel    { true };  // true = Auto Pocket, false = On Grid
    std::atomic<int>   selectedTrack     { 0 };     // 0..5
    std::atomic<int>   activeSection     { 0 };     // 0..3 (A..D)

    // 28 reconfigurable MIDI CCs (defaults: 100..103 A-D, 104..127 Tracks 1..6 [Sel, Rec, Del, Play/Stop])
    std::array<std::atomic<int>, numPatterns> sectionCCs {};
    std::array<std::array<std::atomic<int>, 4>, numTracks> trackCCs {}; // [t][0=Sel, 1=Rec, 2=Del, 3=PlayStop]

    // Per-track volume, pan, output pair & telemetry
    juce::AudioParameterFloat* selectedTrackVolParam = nullptr;
    juce::AudioParameterFloat* selectedTrackPanParam = nullptr;
    std::array<std::atomic<float>, numTracks> trackVolume {};
    std::array<std::atomic<float>, numTracks> trackPan {};
    std::array<std::atomic<int>,   numTracks> trackOutputPair {}; // 0..5 => pairs 1-2 .. 11-12
    std::array<std::atomic<bool>,  numTracks> exprWaitingPickup {};
    std::array<std::atomic<bool>,  numTracks> panWaitingPickup {};
    std::array<std::atomic<int>,   numTracks> trackState {};
    std::array<std::atomic<int>,   numTracks> trackLoopLength {};
    std::array<std::atomic<int>,   numTracks> trackPlayPos {};
    std::array<std::atomic<bool>,  numTracks> trackHasUndo {};
    std::array<std::atomic<float>, numTracks> trackDetectedPocketMs {};
    std::array<std::atomic<double>, numTracks> trackRecordedBpm {};
    std::array<std::atomic<int>,   numTracks> trackRecordedBars {};
    std::atomic<float> currentSampleRateAtomic { 48000.0f };
    std::atomic<int>   currentSigNum { 4 };
    std::atomic<int>   currentSigDen { 2 };
    std::atomic<double> currentBpm { 120.0 };

    Looper6Processor()
        : AudioProcessor (BusesProperties()
            .withInput  ("Input",     juce::AudioChannelSet::stereo(), true)
            .withOutput ("Out 1-2",   juce::AudioChannelSet::stereo(), true)
            .withOutput ("Out 3-4",   juce::AudioChannelSet::stereo(), true)
            .withOutput ("Out 5-6",   juce::AudioChannelSet::stereo(), true)
            .withOutput ("Out 7-8",   juce::AudioChannelSet::stereo(), true)
            .withOutput ("Out 9-10",  juce::AudioChannelSet::stereo(), true)
            .withOutput ("Out 11-12", juce::AudioChannelSet::stereo(), true)),
          Thread ("RigMatrix_LooperQuant")
    {
        resetDefaultMidiMap();
        addParameter (selectedTrackVolParam = new juce::AudioParameterFloat (
            juce::ParameterID ("selTrkVol", 1), "Selected Track Volume",
            juce::NormalisableRange<float> (0.0f, 1.0f, 0.005f), 0.85f));
        addParameter (selectedTrackPanParam = new juce::AudioParameterFloat (
            juce::ParameterID ("selTrkPan", 1), "Selected Track Pan",
            juce::NormalisableRange<float> (-1.0f, 1.0f, 0.01f), 0.0f));
        for (int t = 0; t < numTracks; ++t) {
            trackOutputPair[(size_t) t].store (t, std::memory_order_relaxed);
            trackPan[(size_t) t].store (0.0f, std::memory_order_relaxed);
            trackPanSmoothed[(size_t) t] = 0.0f;
            panWaitingPickup[(size_t) t].store (false, std::memory_order_relaxed);
            panPickedUp[(size_t) t] = true;
            armedRecordForNextSection[(size_t) t] = false;
            trackVolume[(size_t) t].store (0.85f, std::memory_order_relaxed);
            trackVolSmoothed[(size_t) t] = 0.85f;
            exprWaitingPickup[(size_t) t].store (false, std::memory_order_relaxed);
            exprPickedUp[(size_t) t] = true;
            trackState[(size_t) t].store (StateEmpty, std::memory_order_relaxed);
            trackLoopLength[(size_t) t].store (0, std::memory_order_relaxed);
            trackPlayPos[(size_t) t].store (0, std::memory_order_relaxed);
            trackHasUndo[(size_t) t].store (false, std::memory_order_relaxed);
            trackDetectedPocketMs[(size_t) t].store (0.0f, std::memory_order_relaxed);
            trackRecordedBpm[(size_t) t].store (120.0, std::memory_order_relaxed);
            trackRecordedBars[(size_t) t].store (0, std::memory_order_relaxed);
            wsolaPrimed[(size_t) t] = false;
            wsolaPlayPosFrac[(size_t) t] = 0.0;
            quantJobPending[(size_t) t].store (false, std::memory_order_relaxed);
            quantResultReady[(size_t) t].store (false, std::memory_order_relaxed);
            lastPlayStopSample[(size_t) t] = -1000000;
            lastDeleteSample[(size_t) t] = -1000000;
            envGain[(size_t) t] = 1.0f;
            envTarget[(size_t) t] = 1.0f;
            stopAfterFade[(size_t) t] = false;
            deleteAfterFade[(size_t) t] = false;
            pendingOverdubCommit[(size_t) t] = false;
        }
        startThread (juce::Thread::Priority::low);
    }

    ~Looper6Processor() override
    {
        shuttingDown.store (true, std::memory_order_release);
        signalThreadShouldExit();
        stopThread (1500);
    }

    void resetDefaultMidiMap() noexcept
    {
        for (int s = 0; s < numPatterns; ++s)
            sectionCCs[(size_t) s].store (100 + s, std::memory_order_relaxed);
        for (int t = 0; t < numTracks; ++t)
            for (int b = 0; b < 4; ++b)
                trackCCs[(size_t) t][(size_t) b].store (104 + t * 4 + b, std::memory_order_relaxed);
    }

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "LOOPER6"; }

    // Lock-free command push (callable from MIDI thread or UI thread)
    void pushCommand (CommandType type, int arg) noexcept
    {
        const int w = cmdWrite.load (std::memory_order_relaxed);
        const int next = (w + 1) & 127;
        if (next != cmdRead.load (std::memory_order_acquire)) {
            cmdRing[(size_t) w].type = (int) type;
            cmdRing[(size_t) w].arg  = arg;
            cmdWrite.store (next, std::memory_order_release);
        }
    }

    void setReservedSystemChannel (int sysCh) noexcept
    {
        sysCh = juce::jlimit (1, 16, sysCh);
        reservedSystemChannel.store (sysCh, std::memory_order_relaxed);
        const int cur = midiChannel.load (std::memory_order_relaxed);
        if (cur < 1 || cur > 16 || cur == sysCh) {
            const int fallback = (sysCh != 16) ? 16 : 15;
            midiChannel.store (fallback, std::memory_order_relaxed);
        }
    }

    void handleIncomingMidi (const juce::MidiMessage& msg) noexcept
    {
        if (!msg.isController()) return;
        const int targetCh = midiChannel.load (std::memory_order_relaxed); // 1..16 (no Omni)
        const int sysCh = reservedSystemChannel.load (std::memory_order_relaxed);
        if (targetCh < 1 || targetCh > 16 || targetCh == sysCh || msg.getChannel() != targetCh) return;

        const int cc = msg.getControllerNumber();
        const int val = msg.getControllerValue();
        if (val < 64) return; // Button actions trigger on press (>= 64)

        for (int s = 0; s < numPatterns; ++s) {
            if (sectionCCs[(size_t) s].load (std::memory_order_relaxed) == cc) {
                pushCommand (CmdArmSection, s);
                return;
            }
        }
        for (int t = 0; t < numTracks; ++t) {
            if (trackCCs[(size_t) t][0].load (std::memory_order_relaxed) == cc) { pushCommand (CmdSelectTrack, t); return; }
            if (trackCCs[(size_t) t][1].load (std::memory_order_relaxed) == cc) { pushCommand (CmdRecordTrack, t); return; }
            if (trackCCs[(size_t) t][2].load (std::memory_order_relaxed) == cc) { pushCommand (CmdDeleteTrack, t); return; }
            if (trackCCs[(size_t) t][3].load (std::memory_order_relaxed) == cc) { pushCommand (CmdPlayStopTrack, t); return; }
        }
    }

    void setTrackVolumeFromUI (int trackIdx, float norm01) noexcept
    {
        if (trackIdx < 0 || trackIdx >= numTracks) return;
        trackVolume[(size_t) trackIdx].store (juce::jlimit (0.0f, 1.0f, norm01), std::memory_order_relaxed);
        exprPickedUp[(size_t) trackIdx] = false;
        exprWaitingPickup[(size_t) trackIdx].store (true, std::memory_order_relaxed);
    }

    void setTrackPanFromUI (int trackIdx, float panNeg1ToPos1) noexcept
    {
        if (trackIdx < 0 || trackIdx >= numTracks) return;
        trackPan[(size_t) trackIdx].store (juce::jlimit (-1.0f, 1.0f, panNeg1ToPos1), std::memory_order_relaxed);
        panPickedUp[(size_t) trackIdx] = false;
        panWaitingPickup[(size_t) trackIdx].store (true, std::memory_order_relaxed);
    }

    /**
     * @brief Pre-allocates all 24 stereo loop buffers (32 bars @ 120 BPM on >=16 GB RAM, safely scaled
     *        down on smaller machines), undo/quantize buffers, 4.0 s pre-capture ring, 2.0 s pickup
     *        snapshot buffers, Auto-Rec detector coefficients, and the 64 ms WSOLA Hann LUT.
     */
    void prepareToPlay (double sr, int bs) override
    {
        juce::ignoreUnused (bs);
        sampleRate = (sr > 8000.0) ? sr : 48000.0;
        currentSampleRateAtomic.store ((float) sampleRate, std::memory_order_relaxed);

        // Allocate up to 32 bars @ 120 BPM (64s/slot @ 48kHz on >=16GB RAM; 32s/slot on smaller systems)
        const uint64_t totalRamMb = (uint64_t) juce::SystemStats::getMemorySizeInMegabytes();
        const double maxBudgetSec = (totalRamMb >= 16384) ? 64.0 : 32.0;
        const int maxPerSlotCap = (int) ((totalRamMb >= 16384 ? 160000000ULL : 80000000ULL) / (uint64_t) (numTracks * numPatterns * 2));
        const int nextMaxFrames = std::max (4096, std::min ((int) std::llround (maxBudgetSec * sampleRate), maxPerSlotCap));

        // Continuous 4.0 s pre-capture ring buffer (covers 180 ms grace + Auto-Rec Beat 1 / + Pickup up to half a bar)
        preCapFrames = std::max (256, juce::roundToInt (4.0 * sampleRate));
        preCapL.assign ((size_t) preCapFrames, 0.0f);
        preCapR.assign ((size_t) preCapFrames, 0.0f);
        preCapWritePos = 0;
        const int maxPickupCapFrames = std::min (preCapFrames, std::max (256, juce::roundToInt (2.0 * sampleRate)));
        for (int t = 0; t < numTracks; ++t) {
            recPreCapL[(size_t) t].assign ((size_t) maxPickupCapFrames, 0.0f);
            recPreCapR[(size_t) t].assign ((size_t) maxPickupCapFrames, 0.0f);
            recPreCapLen[(size_t) t] = 0;
            autoRecWaitingPickupBar[(size_t) t] = false;
            autoRecPickupStartSamples[(size_t) t] = 0;
        }

        // Auto-Rec anti-friction detector (120 Hz - 2.5 kHz 1st-order bandpass + 5 ms env + 45 ms hold)
        autoRecHpCoeff = (float) (1.0 / (1.0 + (juce::MathConstants<double>::twoPi * 120.0 / sampleRate)));
        autoRecLpCoeff = (float) (1.0 - std::exp (-juce::MathConstants<double>::twoPi * 2500.0 / sampleRate));
        autoRecEnvCoeff = (float) (1.0 - std::exp (-1.0 / (0.005 * sampleRate)));
        autoRecHoldTargetSamples = std::max (16, juce::roundToInt (0.045 * sampleRate));
        autoRecHpPrevX = 0.0f;
        autoRecHpPrevY = 0.0f;
        autoRecLpY = 0.0f;
        autoRecDetEnv = 0.0f;
        autoRecHoldSamples = 0;

        fadeSamples = std::max (16, juce::roundToInt (0.005 * sampleRate)); // 5 ms crossfade / fade-out
        fadeStep = 1.0f / (float) fadeSamples;
        bypassMuteGain = 1.0f;
        doubleTapWindowSamples = (int64_t) std::llround (0.300 * sampleRate); // 300 ms emergency double-tap

        // Precompute WSOLA complementary Hann window LUT (64 ms grain, 32 ms hop, ±13 ms search for low guitar strings)
        wsolaHop = std::max (128, juce::roundToInt (0.032 * sampleRate));
        wsolaGrainLen = wsolaHop * 2;
        wsolaSearchRadius = std::max (16, juce::roundToInt (0.013 * sampleRate));
        wsolaCorrLen = std::min (wsolaHop, std::max (64, juce::roundToInt (0.016 * sampleRate)));
        wsolaHannLut.resize ((size_t) wsolaGrainLen);
        for (int i = 0; i < wsolaGrainLen; ++i)
            wsolaHannLut[(size_t) i] = 0.5f * (1.0f - std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) wsolaGrainLen));
        wsolaPrimed.fill (false);
        wsolaPlayPosFrac.fill (0.0);

        if (nextMaxFrames != maxSlotFrames) {
            maxSlotFrames = nextMaxFrames;
            for (int t = 0; t < numTracks; ++t) {
                for (int p = 0; p < numPatterns; ++p) {
                    auto& sl = slots[(size_t) t][(size_t) p];
                    sl.audioL.assign ((size_t) maxSlotFrames, 0.0f);
                    sl.audioR.assign ((size_t) maxSlotFrames, 0.0f);
                    sl.lengthSamples = 0;
                    sl.playPos = 0;
                }
                undoL[(size_t) t].assign ((size_t) maxSlotFrames, 0.0f);
                undoR[(size_t) t].assign ((size_t) maxSlotFrames, 0.0f);
                undoLen[(size_t) t] = 0;
                undoPattern[(size_t) t] = -1;
                quantOutL[(size_t) t].assign ((size_t) maxSlotFrames, 0.0f);
                quantOutR[(size_t) t].assign ((size_t) maxSlotFrames, 0.0f);
                quantOutLen[(size_t) t] = 0;
                quantOutPattern[(size_t) t] = -1;
            }
            workerSrcL.assign ((size_t) maxSlotFrames, 0.0f);
            workerSrcR.assign ((size_t) maxSlotFrames, 0.0f);
            workerOutL.assign ((size_t) maxSlotFrames, 0.0f);
            workerOutR.assign ((size_t) maxSlotFrames, 0.0f);
        }
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        juce::ignoreUnused (layouts);
        return true;
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        const int numSamples = buffer.getNumSamples();
        const int numCh = buffer.getNumChannels();
        if (numSamples <= 0 || maxSlotFrames <= 0) return;

        // Grab live stereo input pointers BEFORE clearing output channels (since buffers alias in-place!)
        const float* inL = (numCh > 0) ? buffer.getReadPointer (0) : nullptr;
        const float* inR = (numCh > 1) ? buffer.getReadPointer (1) : inL;

        // Copy input block into a tiny pre-allocated scratch? Actually handle in-place safely by copying input sample-by-sample first!
        double bpm = 120.0;
        double ppq = 0.0;
        int sigNum = 4;
        int sigDen = 2;
        if (tempoPtr != nullptr) {
            bpm = juce::jlimit (40.0, 300.0, tempoPtr->bpm.load (std::memory_order_relaxed));
            ppq = tempoPtr->ppqPosition.load (std::memory_order_relaxed);
            sigNum = juce::jlimit (1, 32, tempoPtr->timeSigNum.load (std::memory_order_relaxed));
            sigDen = juce::jlimit (0, 4, tempoPtr->timeSigDen.load (std::memory_order_relaxed));
        }
        currentBpm.store (bpm, std::memory_order_relaxed);
        currentSigNum.store (sigNum, std::memory_order_relaxed);
        currentSigDen.store (sigDen, std::memory_order_relaxed);
        const double beatScale = (sigDen == 3) ? 0.5 : ((sigDen == 4) ? 0.25 : ((sigDen == 1) ? 2.0 : ((sigDen == 0) ? 4.0 : 1.0)));
        const double barQuarters = (double) sigNum * beatScale;
        const double beatsPerSample = (bpm / 60.0) / std::max (8000.0, sampleRate);
        // IMPORTANT: Without a BackingTrack driver, MasterTempoEngine::advanceBlock() already ran
        //            before the graph. Subtract n * beatsPerSample to lock beat 1 sample-exactly with Click.
        if (tempoPtr != nullptr && !tempoPtr->isDrivenByTrack.load (std::memory_order_relaxed))
            ppq = std::max (0.0, ppq - (double) numSamples * beatsPerSample);
        const double barSamplesD = barQuarters / std::max (1e-9, beatsPerSample);
        const int barSamples = std::max (64, (int) std::llround (barSamplesD));
        const bool quantOn = (quantizeMode.load (std::memory_order_relaxed) != QuantOff);

        // Snapshot current Click clock context for lock-free command / transition alignment
        curClockPpq = ppq;
        curClockBarQuarters = barQuarters;
        curClockBarSamplesD = barSamplesD;
        curClockBeatsPerSample = beatsPerSample;
        curClockQuantOn = quantOn;

        // Drain lock-free command queue
        drainCommands();

        // Apply exposed "Selected Track Volume" parameter (MIDI Learn / Modifier) with soft-takeover
        if (selectedTrackVolParam != nullptr) {
            const float pVal = juce::jlimit (0.0f, 1.0f, selectedTrackVolParam->get());
            if (std::abs (pVal - lastSelVolParamVal) > 1e-4f) {
                const int selT = juce::jlimit (0, numTracks - 1, selectedTrack.load (std::memory_order_relaxed));
                const float curVol = trackVolume[(size_t) selT].load (std::memory_order_relaxed);
                if (!exprPickedUp[(size_t) selT]) {
                    const bool closeEnough = std::abs (pVal - curVol) <= 0.04f;
                    const bool crossed = ((lastSelVolParamVal <= curVol && pVal >= curVol)
                                       || (lastSelVolParamVal >= curVol && pVal <= curVol));
                    if (closeEnough || crossed) {
                        exprPickedUp[(size_t) selT] = true;
                        exprWaitingPickup[(size_t) selT].store (false, std::memory_order_relaxed);
                        trackVolume[(size_t) selT].store (pVal, std::memory_order_relaxed);
                    }
                } else {
                    trackVolume[(size_t) selT].store (pVal, std::memory_order_relaxed);
                }
                lastSelVolParamVal = pVal;
            }
        }

        // Apply exposed "Selected Track Pan" parameter (MIDI Learn / Modifier) with soft-takeover
        if (selectedTrackPanParam != nullptr) {
            const float pVal = juce::jlimit (-1.0f, 1.0f, selectedTrackPanParam->get());
            if (std::abs (pVal - lastSelPanParamVal) > 1e-4f) {
                const int selT = juce::jlimit (0, numTracks - 1, selectedTrack.load (std::memory_order_relaxed));
                const float curPan = trackPan[(size_t) selT].load (std::memory_order_relaxed);
                if (!panPickedUp[(size_t) selT]) {
                    const bool closeEnough = std::abs (pVal - curPan) <= 0.04f;
                    const bool crossed = ((lastSelPanParamVal <= curPan && pVal >= curPan)
                                       || (lastSelPanParamVal >= curPan && pVal <= curPan));
                    if (closeEnough || crossed) {
                        panPickedUp[(size_t) selT] = true;
                        panWaitingPickup[(size_t) selT].store (false, std::memory_order_relaxed);
                        trackPan[(size_t) selT].store (pVal, std::memory_order_relaxed);
                    }
                } else {
                    trackPan[(size_t) selT].store (pVal, std::memory_order_relaxed);
                }
                lastSelPanParamVal = pVal;
            }
        }

        // Check if BackingTrack committed a section switch this block
        bool externalCommitThisBlock = false;
        int externalCommitSec = -1;
        int externalCommitOffset = 0;
        if (sectionSyncPtr != nullptr) {
            const uint32_t ser = sectionSyncPtr->sectionCommitSerial.load (std::memory_order_acquire);
            if (ser != lastSeenCommitSerial) {
                lastSeenCommitSerial = ser;
                externalCommitSec = sectionSyncPtr->activeSection.load (std::memory_order_acquire);
                externalCommitOffset = juce::jlimit (0, numSamples - 1, sectionSyncPtr->commitSampleOffset.load (std::memory_order_relaxed));
                externalCommitThisBlock = (externalCommitSec >= 0 && externalCommitSec < numPatterns);
            }
        }

        // Apply any finished background Auto Pocket quantization results (only when track isn't recording/overdubbing)
        for (int t = 0; t < numTracks; ++t) {
            if (quantResultReady[(size_t) t].load (std::memory_order_acquire)) {
                const int st = localState[(size_t) t];
                const int pat = activeSection.load (std::memory_order_relaxed);
                if (st != StateRecording && st != StateOverdubbing && quantOutPattern[(size_t) t] == pat) {
                    const int copyN = std::min (maxSlotFrames, quantOutLen[(size_t) t]);
                    auto& sl = slots[(size_t) t][(size_t) pat];
                    if (copyN > 0) {
                        // Save raw unquantized take in undo buffer
                        if (sl.lengthSamples > 0) {
                            std::memcpy (undoL[(size_t) t].data(), sl.audioL.data(), (size_t) sl.lengthSamples * sizeof (float));
                            std::memcpy (undoR[(size_t) t].data(), sl.audioR.data(), (size_t) sl.lengthSamples * sizeof (float));
                        }
                        undoLen[(size_t) t] = sl.lengthSamples;
                        undoPattern[(size_t) t] = pat;
                        trackHasUndo[(size_t) t].store (true, std::memory_order_relaxed);

                        std::memcpy (sl.audioL.data(), quantOutL[(size_t) t].data(), (size_t) copyN * sizeof (float));
                        std::memcpy (sl.audioR.data(), quantOutR[(size_t) t].data(), (size_t) copyN * sizeof (float));
                        sl.lengthSamples = copyN;
                    }
                }
                quantResultReady[(size_t) t].store (false, std::memory_order_release);
            }
        }

        const bool isMultiOut = multiOutMode.load (std::memory_order_relaxed);
        const bool isMonoIn = monoInputMode.load (std::memory_order_relaxed);
        const float bypassTarget = isGlobalBypassed.load (std::memory_order_relaxed) ? 0.0f : 1.0f;
        const bool autoRecOn = autoRecEnabled.load (std::memory_order_relaxed);
        const bool autoRecPickup = autoRecPickupMode.load (std::memory_order_relaxed);
        const float autoRecThreshLin = juce::Decibels::decibelsToGain (juce::jlimit (-55.0f, -10.0f, autoRecThreshDb.load (std::memory_order_relaxed)));
        bool lastSignalTriggered = false;

        int actSec = activeSection.load (std::memory_order_relaxed);
        double curPpq = ppq;

        // Per-sample processing (100% lock-free, zero allocations)
        for (int s = 0; s < numSamples; ++s) {
            const float dryL = (inL != nullptr && std::isfinite (inL[s])) ? inL[s] : 0.0f;
            const float dryR = isMonoIn ? dryL : ((inR != nullptr && std::isfinite (inR[s])) ? inR[s] : 0.0f);

            // Update continuous 4.0 s pre-capture ring buffer
            if (preCapFrames > 0) {
                preCapL[(size_t) preCapWritePos] = dryL;
                preCapR[(size_t) preCapWritePos] = dryR;
                if (++preCapWritePos >= preCapFrames) preCapWritePos = 0;
            }

            // Anti-friction guitar-body detector (120 Hz HPF -> 2.5 kHz LPF -> 5 ms env -> 45 ms hold)
            const float monoIn = 0.5f * (dryL + dryR);
            const float hpOut = autoRecHpCoeff * (autoRecHpPrevY + monoIn - autoRecHpPrevX);
            autoRecHpPrevX = monoIn;
            autoRecHpPrevY = hpOut;
            autoRecLpY += autoRecLpCoeff * (hpOut - autoRecLpY);
            autoRecDetEnv += autoRecEnvCoeff * (std::abs (autoRecLpY) - autoRecDetEnv);
            if (autoRecDetEnv >= autoRecThreshLin)
                autoRecHoldSamples = std::min (autoRecHoldTargetSamples + 1024, autoRecHoldSamples + 1);
            else if (autoRecDetEnv < autoRecThreshLin * 0.7f)
                autoRecHoldSamples = 0;
            const bool signalTriggered = (autoRecHoldSamples >= autoRecHoldTargetSamples);
            lastSignalTriggered = signalTriggered;

            // Detect bar boundary and exact position within current bar
            const double nextPpq = curPpq + beatsPerSample;
            const bool barBoundary = (std::floor (curPpq / barQuarters) != std::floor (nextPpq / barQuarters));
            curPpq = nextPpq;
            curClockPpq = curPpq;
            const double barPhase01 = std::fmod (std::max (0.0, curPpq), barQuarters) / barQuarters;
            const int posInBarSamples = juce::roundToInt (barPhase01 * barSamplesD);
            const int graceSamples = std::min (preCapFrames, juce::roundToInt (0.180 * sampleRate)); // 180 ms human grace window

            // Check if BackingTrack committed a section switch at this exact sample
            if (externalCommitThisBlock && s == externalCommitOffset) {
                commitSectionSwitch (externalCommitSec, s, false);
                actSec = externalCommitSec;
                externalCommitThisBlock = false;
            }

            // Determine longest slot with audio on current section (including muted/stopped guides for section switch & phase)
            int masterTrack = -1;
            int maxPlayingLen = 0;
            for (int t = 0; t < numTracks; ++t) {
                const int st = localState[(size_t) t];
                if (st == StatePlaying || st == StateOverdubbing || st == StateArmedStop || st == StateArmedDelete
                    || st == StateArmedOverdub || st == StateStopped || st == StateArmedPlay) {
                    const int len = slots[(size_t) t][(size_t) actSec].lengthSamples;
                    if (len > maxPlayingLen) { maxPlayingLen = len; masterTrack = t; }
                }
            }
            const bool hasActiveLoop = (masterTrack >= 0 && maxPlayingLen > 0);
            if (s == 0 && sectionSyncPtr != nullptr) {
                sectionSyncPtr->looperHasActiveLoop.store (hasActiveLoop, std::memory_order_relaxed);
                sectionSyncPtr->masterLoopLengthSamples.store (maxPlayingLen, std::memory_order_relaxed);
            }

            // Check armed section switch driven by Looper6 (when BackingTrack isn't driving in loopMode)
            if (sectionSyncPtr != nullptr) {
                const int pendSec = sectionSyncPtr->pendingSection.load (std::memory_order_acquire);
                const bool btDrivingLoop = sectionSyncPtr->backingLoopActive.load (std::memory_order_relaxed);
                if (pendSec >= 0 && !btDrivingLoop) {
                    const bool loopWrapped = hasActiveLoop
                        ? (slots[(size_t) masterTrack][(size_t) actSec].playPos >= maxPlayingLen - 1)
                        : barBoundary;
                    if (loopWrapped) {
                        commitSectionSwitch (pendSec, s, true);
                        actSec = pendSec;
                    }
                }
            }

            float mixL = 0.0f, mixR = 0.0f;
            float pairL[numTracks] {}, pairR[numTracks] {};

            for (int t = 0; t < numTracks; ++t) {
                auto& sl = slots[(size_t) t][(size_t) actSec];
                int st = localState[(size_t) t];

                // Handle bar-quantized state transitions (with optional Auto-Rec or 180 ms late-tap grace window)
                const bool inStartGrace = (quantOn && !barBoundary && posInBarSamples > 0 && posInBarSamples <= graceSamples);
                bool triggerRecNow = false;
                bool startPickupOnBar = false;
                if (st == StateArmedRecord) {
                    if (!autoRecOn) {
                        triggerRecNow = (!quantOn || barBoundary || inStartGrace);
                    } else if (autoRecWaitingPickupBar[(size_t) t]) {
                        if (barBoundary) {
                            autoRecWaitingPickupBar[(size_t) t] = false;
                            triggerRecNow = true;
                            startPickupOnBar = true;
                        }
                    } else if (signalTriggered) {
                        const int onsetPosInBar = std::max (0, posInBarSamples - autoRecHoldTargetSamples);
                        if (barBoundary || onsetPosInBar <= barSamples / 2) {
                            // Case A: attack in first half (or right on beat 1) -> align to current beat 1 (zero empty bar)
                            triggerRecNow = true;
                        } else if (autoRecPickup) {
                            // Case B (+ Pickup): save pickup audio at next barBoundary and start recording on beat 1
                            autoRecWaitingPickupBar[(size_t) t] = true;
                            autoRecPickupStartSamples[(size_t) t] = onsetPosInBar;
                        }
                        // Case B (Beat 1 strict, !autoRecPickup): ignore trigger until upcoming barBoundary
                    }
                }
                if (st == StateArmedRecord && triggerRecNow) {
                    sl.lengthSamples = 0;
                    sl.playPos = 0;
                    sl.recordedBpm = bpm;
                    sl.recordedBars = 0;
                    sl.recordedBarQuarters = barQuarters;
                    wsolaPrimed[(size_t) t] = false;
                    wsolaPlayPosFrac[(size_t) t] = 0.0;
                    if (startPickupOnBar && preCapFrames > 0) {
                        // Copy only the pickup segment played between attack and beat 1 into recPreCapL/R
                        const int capSz = (int) std::min (recPreCapL[(size_t) t].size(), recPreCapR[(size_t) t].size());
                        const int pickupLen = juce::jlimit (0, std::min (capSz, preCapFrames),
                                                            barSamples - autoRecPickupStartSamples[(size_t) t]);
                        for (int i = 0; i < pickupLen; ++i) {
                            const int src = (preCapWritePos - pickupLen + i + preCapFrames) % preCapFrames;
                            recPreCapL[(size_t) t][(size_t) i] = preCapL[(size_t) src];
                            recPreCapR[(size_t) t][(size_t) i] = preCapR[(size_t) src];
                        }
                        recPreCapLen[(size_t) t] = pickupLen;
                        autoRecPickupStartSamples[(size_t) t] = 0;
                        recordWritePos[(size_t) t] = 0; // Main loop starts cleanly right on beat 1
                    } else if (autoRecOn && preCapFrames > 0) {
                        // Case A: backtrack strictly to beat 1 of the current bar (zero empty bar)
                        const int targetBack = barBoundary ? 0 : juce::jlimit (0, std::min (preCapFrames - 1, barSamples), posInBarSamples);
                        const int preFill = juce::jlimit (0, std::min (preCapFrames, maxSlotFrames), targetBack);
                        for (int i = 0; i < preFill - 1; ++i) {
                            const int src = (preCapWritePos - preFill + i + preCapFrames) % preCapFrames;
                            sl.audioL[(size_t) i] = preCapL[(size_t) src];
                            sl.audioR[(size_t) i] = preCapR[(size_t) src];
                        }
                        recordWritePos[(size_t) t] = std::max (0, preFill - 1);
                        recPreCapLen[(size_t) t] = 0; // Already aligned to beat 1; do not overwrite loop tail
                    } else if (inStartGrace && preCapFrames > 0) {
                        const int preFill = std::min (posInBarSamples, std::min (preCapFrames, maxSlotFrames));
                        for (int i = 0; i < preFill - 1; ++i) {
                            const int src = (preCapWritePos - preFill + i + preCapFrames) % preCapFrames;
                            sl.audioL[(size_t) i] = preCapL[(size_t) src];
                            sl.audioR[(size_t) i] = preCapR[(size_t) src];
                        }
                        recordWritePos[(size_t) t] = std::max (0, preFill - 1);
                        recPreCapLen[(size_t) t] = 0; // Already aligned to beat 1; do not overwrite loop tail
                    } else {
                        recordWritePos[(size_t) t] = 0;
                        // Snapshot pre-capture ring at exact record start (applied to tail on close)
                        capturePreCapSnapshot (t);
                    }
                    envGain[(size_t) t] = 0.0f;
                    envTarget[(size_t) t] = 1.0f;
                    stopAfterFade[(size_t) t] = false;
                    deleteAfterFade[(size_t) t] = false;
                    localState[(size_t) t] = st = StateRecording;
                    trackHasUndo[(size_t) t].store (false, std::memory_order_relaxed);
                } else if (st == StateArmedOverdub && (!quantOn || barBoundary)) {
                    if (sl.lengthSamples > 0) {
                        if (std::abs (bpm - sl.recordedBpm) >= 0.05) {
                            // Keep-pitch WSOLA active: block live overdub while BPM != recordedBpm to preserve alignment
                            localState[(size_t) t] = st = StatePlaying;
                        } else {
                            sl.playPos = computeClickAlignedPlayPos (sl, curClockPpq, curClockBarQuarters,
                                                                     curClockBarSamplesD, curClockBeatsPerSample, curClockQuantOn);
                            wsolaPrimed[(size_t) t] = false;
                            wsolaPlayPosFrac[(size_t) t] = (double) sl.playPos;
                            // Save pre-overdub undo snapshot
                            std::memcpy (undoL[(size_t) t].data(), sl.audioL.data(), (size_t) sl.lengthSamples * sizeof (float));
                            std::memcpy (undoR[(size_t) t].data(), sl.audioR.data(), (size_t) sl.lengthSamples * sizeof (float));
                            undoLen[(size_t) t] = sl.lengthSamples;
                            undoPattern[(size_t) t] = actSec;
                            trackHasUndo[(size_t) t].store (true, std::memory_order_relaxed);
                            localState[(size_t) t] = st = StateOverdubbing;
                        }
                    } else {
                        localState[(size_t) t] = st = StateEmpty;
                    }
                } else if (st == StateArmedPlay && barBoundary) {
                    if (sl.lengthSamples > 0) {
                        sl.playPos = alignPlayPosToActiveTrackOrBar (t, actSec, sl);
                        wsolaPrimed[(size_t) t] = false;
                        wsolaPlayPosFrac[(size_t) t] = (double) sl.playPos;
                        envGain[(size_t) t] = 0.0f;
                        envTarget[(size_t) t] = 1.0f;
                        stopAfterFade[(size_t) t] = false;
                        localState[(size_t) t] = st = StatePlaying;
                    } else {
                        localState[(size_t) t] = st = StateEmpty;
                    }
                }

                // Finish recording on bar boundary (or immediately within 180 ms grace window after bar end)
                const bool inFinishGrace = (quantOn && !barBoundary
                                            && recordWritePos[(size_t) t] >= (barSamples - graceSamples)
                                            && posInBarSamples <= graceSamples);
                if (st == StateRecording && pendingRecordFinish[(size_t) t] && (!quantOn || barBoundary || inFinishGrace)) {
                    pendingRecordFinish[(size_t) t] = false;
                    int recLen = recordWritePos[(size_t) t];
                    if (quantOn && recLen > barSamples / 2) {
                        const int bars = std::max (1, juce::roundToInt ((double) recLen / (double) barSamples));
                        recLen = std::min (maxSlotFrames, bars * barSamples);
                    }
                    finalizeRecordedLoop (t, actSec, recLen, bpm);
                    if (inFinishGrace && sl.lengthSamples > 0) {
                        sl.playPos = posInBarSamples % sl.lengthSamples;
                        wsolaPlayPosFrac[(size_t) t] = (double) sl.playPos;
                    }
                    st = localState[(size_t) t];
                }

                // Smooth volume (per-track knob / soft-takeover expression pedal)
                const float volTarget = trackVolume[(size_t) t].load (std::memory_order_relaxed);
                trackVolSmoothed[(size_t) t] += 0.002f * (volTarget - trackVolSmoothed[(size_t) t]);

                // 5 ms fade envelope
                if (envGain[(size_t) t] < envTarget[(size_t) t])
                    envGain[(size_t) t] = std::min (envTarget[(size_t) t], envGain[(size_t) t] + fadeStep);
                else if (envGain[(size_t) t] > envTarget[(size_t) t])
                    envGain[(size_t) t] = std::max (envTarget[(size_t) t], envGain[(size_t) t] - fadeStep);

                if (stopAfterFade[(size_t) t] && envGain[(size_t) t] <= 1e-5f) {
                    envGain[(size_t) t] = 0.0f;
                    stopAfterFade[(size_t) t] = false;
                    if (deleteAfterFade[(size_t) t]) {
                        deleteAfterFade[(size_t) t] = false;
                        sl.lengthSamples = 0;
                        sl.playPos = 0;
                        trackHasUndo[(size_t) t].store (false, std::memory_order_relaxed);
                        trackDetectedPocketMs[(size_t) t].store (0.0f, std::memory_order_relaxed);
                        localState[(size_t) t] = st = StateEmpty;
                    } else {
                        localState[(size_t) t] = st = (sl.lengthSamples > 0) ? StateStopped : StateEmpty;
                    }
                }

                float trL = 0.0f, trR = 0.0f;

                if (st == StateRecording) {
                    int wp = recordWritePos[(size_t) t];
                    if (wp < maxSlotFrames) {
                        sl.audioL[(size_t) wp] = dryL;
                        sl.audioR[(size_t) wp] = dryR;
                        recordWritePos[(size_t) t] = wp + 1;
                    } else {
                        finalizeRecordedLoop (t, actSec, maxSlotFrames, bpm);
                    }
                    trL = 0.0f; // Live input is monitored directly in graph; don't double it while recording
                    trR = 0.0f;
                } else if ((st == StatePlaying || st == StateOverdubbing || st == StateArmedStop || st == StateArmedDelete || st == StateArmedOverdub) && sl.lengthSamples > 0) {
                    const double recBpm = (sl.recordedBpm >= 40.0) ? sl.recordedBpm : bpm;
                    const bool needStretch = (std::abs (bpm - recBpm) >= 0.05 && st != StateOverdubbing && wsolaGrainLen > 0);
                    if (needStretch) {
                        const double rate = juce::jlimit (0.5, 2.0, bpm / recBpm);
                        readWsolaSample (t, sl, rate, trL, trR);

                        const double nextFrac = wsolaPlayPosFrac[(size_t) t] + rate;
                        if (nextFrac >= (double) sl.lengthSamples) {
                            if (st == StateArmedStop) {
                                envTarget[(size_t) t] = 0.0f;
                                stopAfterFade[(size_t) t] = true;
                            } else if (st == StateArmedDelete) {
                                envTarget[(size_t) t] = 0.0f;
                                stopAfterFade[(size_t) t] = true;
                                deleteAfterFade[(size_t) t] = true;
                            }
                            wsolaPlayPosFrac[(size_t) t] = std::fmod (nextFrac, (double) sl.lengthSamples);
                        } else {
                            wsolaPlayPosFrac[(size_t) t] = nextFrac;
                        }
                        sl.playPos = juce::jlimit (0, sl.lengthSamples - 1, (int) wsolaPlayPosFrac[(size_t) t]);
                    } else {
                        wsolaPrimed[(size_t) t] = false;
                        int rp = sl.playPos;
                        if (rp >= sl.lengthSamples) {
                            // Exact loop wrap
                            if (st == StateArmedStop) {
                                envTarget[(size_t) t] = 0.0f;
                                stopAfterFade[(size_t) t] = true;
                            } else if (st == StateArmedDelete) {
                                envTarget[(size_t) t] = 0.0f;
                                stopAfterFade[(size_t) t] = true;
                                deleteAfterFade[(size_t) t] = true;
                            }
                            rp = 0;
                        }

                        trL = sl.audioL[(size_t) rp];
                        trR = sl.audioR[(size_t) rp];

                        if (st == StateOverdubbing) {
                            sl.audioL[(size_t) rp] = juce::jlimit (-4.0f, 4.0f, trL + dryL);
                            sl.audioR[(size_t) rp] = juce::jlimit (-4.0f, 4.0f, trR + dryR);
                        }

                        sl.playPos = rp + 1;
                        if (sl.playPos >= sl.lengthSamples) {
                            if (st == StateArmedStop) {
                                envTarget[(size_t) t] = 0.0f;
                                stopAfterFade[(size_t) t] = true;
                            } else if (st == StateArmedDelete) {
                                envTarget[(size_t) t] = 0.0f;
                                stopAfterFade[(size_t) t] = true;
                                deleteAfterFade[(size_t) t] = true;
                            }
                            sl.playPos = 0;
                        }
                        wsolaPlayPosFrac[(size_t) t] = (double) sl.playPos;
                    }
                } else if ((st == StateStopped || st == StateArmedPlay) && sl.lengthSamples > 0) {
                    // Advance phantom playhead silently so master grid & cursors keep moving even when stopped
                    const double recBpm = (sl.recordedBpm >= 40.0) ? sl.recordedBpm : bpm;
                    if (std::abs (bpm - recBpm) >= 0.05 && wsolaGrainLen > 0) {
                        const double rate = juce::jlimit (0.5, 2.0, bpm / recBpm);
                        const double nextFrac = wsolaPlayPosFrac[(size_t) t] + rate;
                        wsolaPlayPosFrac[(size_t) t] = (nextFrac >= (double) sl.lengthSamples)
                                                           ? std::fmod (nextFrac, (double) sl.lengthSamples)
                                                           : nextFrac;
                        sl.playPos = juce::jlimit (0, sl.lengthSamples - 1, (int) wsolaPlayPosFrac[(size_t) t]);
                    } else {
                        sl.playPos = (sl.playPos + 1) % sl.lengthSamples;
                        wsolaPlayPosFrac[(size_t) t] = (double) sl.playPos;
                    }
                    wsolaPrimed[(size_t) t] = false;
                    trL = 0.0f;
                    trR = 0.0f;
                }

                const float g = trackVolSmoothed[(size_t) t] * envGain[(size_t) t];
                const float panTarget = juce::jlimit (-1.0f, 1.0f, trackPan[(size_t) t].load (std::memory_order_relaxed));
                trackPanSmoothed[(size_t) t] += 0.002f * (panTarget - trackPanSmoothed[(size_t) t]);
                const float pan = trackPanSmoothed[(size_t) t];
                const float gainL = g * std::min (1.0f, 1.0f - pan);
                const float gainR = g * std::min (1.0f, 1.0f + pan);
                trL *= gainL;
                trR *= gainR;

                if (isMultiOut) {
                    const int pair = juce::jlimit (0, numTracks - 1, trackOutputPair[(size_t) t].load (std::memory_order_relaxed));
                    pairL[pair] += trL;
                    pairR[pair] += trR;
                } else {
                    mixL += trL;
                    mixR += trR;
                }
            }

            if (bypassMuteGain < bypassTarget)
                bypassMuteGain = std::min (bypassTarget, bypassMuteGain + fadeStep);
            else if (bypassMuteGain > bypassTarget)
                bypassMuteGain = std::max (bypassTarget, bypassMuteGain - fadeStep);

            if (isMultiOut) {
                for (int p = 0; p < numTracks; ++p) {
                    const int outChL = p * 2;
                    const int outChR = p * 2 + 1;
                    if (outChL < numCh) buffer.setSample (outChL, s, pairL[p] * bypassMuteGain);
                    if (outChR < numCh) buffer.setSample (outChR, s, pairR[p] * bypassMuteGain);
                }
                for (int c = numTracks * 2; c < numCh; ++c) buffer.setSample (c, s, 0.0f);
            } else {
                if (numCh > 0) buffer.setSample (0, s, mixL * bypassMuteGain);
                if (numCh > 1) buffer.setSample (1, s, mixR * bypassMuteGain);
                for (int c = 2; c < numCh; ++c) buffer.setSample (c, s, 0.0f);
            }

            ++totalSamplesProcessed;
        }

        // Publish UI telemetry atomics once per block
        autoRecSignalValid.store (lastSignalTriggered, std::memory_order_relaxed);
        for (int t = 0; t < numTracks; ++t) {
            const auto& sl = slots[(size_t) t][(size_t) actSec];
            const int pubState = armedRecordForNextSection[(size_t) t] ? (int) StateArmedRecord : localState[(size_t) t];
            trackState[(size_t) t].store (pubState, std::memory_order_relaxed);
            trackLoopLength[(size_t) t].store (sl.lengthSamples, std::memory_order_relaxed);
            trackPlayPos[(size_t) t].store (sl.playPos, std::memory_order_relaxed);
            trackRecordedBpm[(size_t) t].store (sl.recordedBpm, std::memory_order_relaxed);
            trackRecordedBars[(size_t) t].store (sl.recordedBars, std::memory_order_relaxed);
        }
    }

    // Copy downsampled min/max waveform peaks for any track (safe off audio thread)
    void getWaveformPeaksForTrack (int trackIdx, std::vector<float>& outMin, std::vector<float>& outMax, int numBuckets) const
    {
        outMin.assign ((size_t) std::max (1, numBuckets), 0.0f);
        outMax.assign ((size_t) std::max (1, numBuckets), 0.0f);
        const int t = juce::jlimit (0, numTracks - 1, trackIdx);
        const int p = juce::jlimit (0, numPatterns - 1, activeSection.load (std::memory_order_relaxed));
        const auto& sl = slots[(size_t) t][(size_t) p];
        const int len = trackLoopLength[(size_t) t].load (std::memory_order_relaxed);
        if (len <= 0 || len > (int) sl.audioL.size()) return;

        const float step = (float) len / (float) numBuckets;
        for (int b = 0; b < numBuckets; ++b) {
            int i0 = juce::jlimit (0, len - 1, (int) (b * step));
            int i1 = juce::jlimit (i0 + 1, len, (int) ((b + 1) * step));
            int stride = std::max (1, (i1 - i0) / 64);
            float mn = 0.0f, mx = 0.0f;
            for (int i = i0; i < i1; i += stride) {
                const float v = 0.5f * (sl.audioL[(size_t) i] + sl.audioR[(size_t) i]);
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
            outMin[(size_t) b] = mn;
            outMax[(size_t) b] = mx;
        }
    }

    // Copy downsampled min/max waveform peaks for selected track (safe off audio thread)
    void getWaveformPeaksForSelected (std::vector<float>& outMin, std::vector<float>& outMax, int numBuckets) const
    {
        getWaveformPeaksForTrack (selectedTrack.load (std::memory_order_relaxed), outMin, outMax, numBuckets);
    }

    bool hasEditor() const override { return true; }
    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        juce::MemoryOutputStream o (dest, true);
        o.writeInt (0x4C505236); // "LPR6"
        o.writeString (userLabel);
        o.writeBool (multiOutMode.load());
        o.writeInt  (midiChannel.load());
        o.writeInt  (0); // Legacy exprVolumeCC slot preserved for LPR6/LPR7 backward compatibility
        o.writeInt  (quantizeMode.load());
        o.writeFloat (quantizeStrength.load());
        o.writeBool (autoPocketFeel.load());
        o.writeInt  (selectedTrack.load());
        o.writeInt  (activeSection.load());
        for (int s = 0; s < numPatterns; ++s)
            o.writeInt (sectionCCs[(size_t) s].load());
        for (int t = 0; t < numTracks; ++t) {
            o.writeFloat (trackVolume[(size_t) t].load());
            for (int b = 0; b < 4; ++b)
                o.writeInt (trackCCs[(size_t) t][(size_t) b].load());
        }
        // Backward-compatible extension v2.3.3.4 ("LPR7": monoInputMode, output pairs, track pan)
        o.writeInt  (0x4C505237); // "LPR7"
        o.writeBool (monoInputMode.load());
        for (int t = 0; t < numTracks; ++t) {
            o.writeInt   (trackOutputPair[(size_t) t].load());
            o.writeFloat (trackPan[(size_t) t].load());
        }
        // Backward-compatible extension v2.3.3.8 ("LPR8": barSyncPlayStart)
        o.writeInt  (0x4C505238); // "LPR8"
        o.writeBool (barSyncPlayStart.load());
        // Backward-compatible extension v2.3.3.11 ("LPR9": autoRecEnabled, autoRecPickupMode, autoRecThreshDb)
        o.writeInt   (0x4C505239); // "LPR9"
        o.writeBool  (autoRecEnabled.load());
        o.writeBool  (autoRecPickupMode.load());
        o.writeFloat (autoRecThreshDb.load());
    }

    void setStateInformation (const void* data, int size) override
    {
        if (size < 8) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        if (in.readInt() != 0x4C505236) return;
        userLabel = in.readString();
        multiOutMode.store (in.readBool());
        const int loadedCh = in.readInt();
        const int sysCh = reservedSystemChannel.load (std::memory_order_relaxed);
        const int fallback = (sysCh != 16) ? 16 : 15;
        midiChannel.store ((loadedCh >= 1 && loadedCh <= 16 && loadedCh != sysCh) ? loadedCh : fallback);
        (void) in.readInt(); // Legacy exprVolumeCC slot
        quantizeMode.store (juce::jlimit (0, 3, in.readInt()));
        quantizeStrength.store (juce::jlimit (0.0f, 1.0f, in.readFloat()));
        autoPocketFeel.store (in.readBool());
        selectedTrack.store (juce::jlimit (0, numTracks - 1, in.readInt()));
        activeSection.store (juce::jlimit (0, numPatterns - 1, in.readInt()));
        for (int s = 0; s < numPatterns && !in.isExhausted(); ++s)
            sectionCCs[(size_t) s].store (juce::jlimit (0, 127, in.readInt()));
        for (int t = 0; t < numTracks && !in.isExhausted(); ++t) {
            float v = juce::jlimit (0.0f, 1.0f, in.readFloat());
            trackVolume[(size_t) t].store (v);
            trackVolSmoothed[(size_t) t] = v;
            for (int b = 0; b < 4 && !in.isExhausted(); ++b)
                trackCCs[(size_t) t][(size_t) b].store (juce::jlimit (0, 127, in.readInt()));
        }
        if (!in.isExhausted() && in.getNumBytesRemaining() >= 5) {
            if (in.readInt() == 0x4C505237) {
                monoInputMode.store (in.readBool());
                for (int t = 0; t < numTracks && !in.isExhausted(); ++t) {
                    trackOutputPair[(size_t) t].store (juce::jlimit (0, numTracks - 1, in.readInt()));
                    if (!in.isExhausted()) {
                        const float p = juce::jlimit (-1.0f, 1.0f, in.readFloat());
                        trackPan[(size_t) t].store (p, std::memory_order_relaxed);
                        trackPanSmoothed[(size_t) t] = p;
                    }
                }
                if (!in.isExhausted() && in.getNumBytesRemaining() >= 5) {
                    if (in.readInt() == 0x4C505238) {
                        barSyncPlayStart.store (in.readBool());
                        if (!in.isExhausted() && in.getNumBytesRemaining() >= 10) {
                            if (in.readInt() == 0x4C505239) {
                                autoRecEnabled.store    (in.readBool());
                                autoRecPickupMode.store (in.readBool());
                                autoRecThreshDb.store   (juce::jlimit (-55.0f, -10.0f, in.readFloat()));
                            }
                        }
                    }
                }
            }
        }
    }

    struct Editor : public juce::AudioProcessorEditor, private juce::Timer
    {
        Looper6Processor& lp;
        juce::TextButton secBtns[4];
        juce::ComboBox midiChBox, quantModeBox, startSyncBox, autoRecModeBox;
        juce::ToggleButton multiOutBtn { "Multi-Out (12ch)" }, monoInBtn { "Mono In" }, pocketBtn { "Auto Pocket" }, autoRecBtn { "Auto-Rec" };
        juce::Slider strengthSlider, autoRecThreshSlider;
        juce::TextButton midiMapBtn { "MIDI Map" };
        juce::Label midiLbl { {}, "MIDI Ch:" }, quantLbl { {}, "Quant:" }, strLbl { {}, "Str:" }, startSyncLbl { {}, "Start Sync:" };
        int lastShownSysCh = -1;
        int lastShownMidiCh = -1;

        struct TrackStrip
        {
            juce::TextButton selBtn { "SEL" }, recBtn { "REC" }, delBtn { "DEL" }, playBtn { "PLAY" };
            juce::Label outPairLbl { {}, "Audio out" };
            juce::ComboBox outPairBox;
            juce::Label panLbl { {}, "PAN" };
            juce::Slider panKnob;
            juce::Slider volSlider;
            int ledState = StateEmpty;
            bool waitingPickup = false;
            bool panWaitingPickup = false;
            int bars = 0;
        };
        MatrixMixerProcessor::BipolarRotaryLookAndFeel bipolarLnf;
        std::array<TrackStrip, numTracks> strips;
        int flashTick = 0;
        juce::Component::SafePointer<juce::DialogWindow> midiMapDialog;

        std::vector<float> waveMin, waveMax;
        std::vector<float> masterWaveMin, masterWaveMax;
        int masterWaveTrack = -1;
        int masterWaveLen = 0;
        int masterWavePos = 0;
        int masterWaveBars = 0;

        explicit Editor (Looper6Processor& p) : AudioProcessorEditor (&p), lp (p)
        {
            const char* sNames[4] = { "A", "B", "C", "D" };
            for (int i = 0; i < 4; ++i) {
                secBtns[i].setButtonText (sNames[i]);
                secBtns[i].onClick = [this, i]() { lp.pushCommand (CmdArmSection, i); };
                addAndMakeVisible (secBtns[i]);
            }

            addAndMakeVisible (midiLbl);
            rebuildMidiChannelBox();
            midiChBox.onChange = [this]() {
                const int chosen = midiChBox.getSelectedId();
                if (chosen >= 1 && chosen <= 16) {
                    lp.midiChannel.store (chosen, std::memory_order_relaxed);
                    lastShownMidiCh = chosen;
                }
            };
            addAndMakeVisible (midiChBox);

            multiOutBtn.setToggleState (lp.multiOutMode.load(), juce::dontSendNotification);
            multiOutBtn.onClick = [this]() {
                lp.multiOutMode.store (multiOutBtn.getToggleState(), std::memory_order_relaxed);
                if (lp.onOutputModeChanged) lp.onOutputModeChanged();
            };
            addAndMakeVisible (multiOutBtn);

            monoInBtn.setToggleState (lp.monoInputMode.load(), juce::dontSendNotification);
            monoInBtn.onClick = [this]() {
                lp.monoInputMode.store (monoInBtn.getToggleState(), std::memory_order_relaxed);
            };
            addAndMakeVisible (monoInBtn);

            addAndMakeVisible (quantLbl);
            quantModeBox.addItem ("Off", 1);
            quantModeBox.addItem ("Bar Only", 2);
            quantModeBox.addItem ("1/8", 3);
            quantModeBox.addItem ("1/16", 4);
            quantModeBox.setSelectedId (lp.quantizeMode.load() + 1, juce::dontSendNotification);
            quantModeBox.onChange = [this]() { lp.quantizeMode.store (quantModeBox.getSelectedId() - 1, std::memory_order_relaxed); };
            addAndMakeVisible (quantModeBox);

            addAndMakeVisible (strLbl);
            strengthSlider.setSliderStyle (juce::Slider::LinearHorizontal);
            strengthSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 40, 18);
            strengthSlider.setRange (0.0, 100.0, 1.0);
            strengthSlider.setTextValueSuffix ("%");
            strengthSlider.setValue (lp.quantizeStrength.load() * 100.0f, juce::dontSendNotification);
            strengthSlider.onValueChange = [this]() { lp.quantizeStrength.store ((float) strengthSlider.getValue() * 0.01f, std::memory_order_relaxed); };
            addAndMakeVisible (strengthSlider);

            pocketBtn.setToggleState (lp.autoPocketFeel.load(), juce::dontSendNotification);
            pocketBtn.onClick = [this]() { lp.autoPocketFeel.store (pocketBtn.getToggleState(), std::memory_order_relaxed); };
            addAndMakeVisible (pocketBtn);

            addAndMakeVisible (startSyncLbl);
            startSyncBox.addItem ("Instant", 1);
            startSyncBox.addItem ("Next Bar", 2);
            startSyncBox.setSelectedId (lp.barSyncPlayStart.load() ? 2 : 1, juce::dontSendNotification);
            startSyncBox.onChange = [this]() { lp.barSyncPlayStart.store (startSyncBox.getSelectedId() == 2, std::memory_order_relaxed); };
            addAndMakeVisible (startSyncBox);

            const bool initAutoRec = lp.autoRecEnabled.load();
            autoRecBtn.setToggleState (initAutoRec, juce::dontSendNotification);
            autoRecBtn.setTooltip ("Wait for sustained guitar note (120 Hz-2.5 kHz, 45 ms) before recording");
            autoRecBtn.onClick = [this]() {
                const bool on = autoRecBtn.getToggleState();
                lp.autoRecEnabled.store (on, std::memory_order_relaxed);
                autoRecModeBox.setEnabled (on);
                autoRecThreshSlider.setEnabled (on);
            };
            addAndMakeVisible (autoRecBtn);

            autoRecModeBox.addItem ("Beat 1", 1);
            autoRecModeBox.addItem ("+ Pickup", 2);
            autoRecModeBox.setSelectedId (lp.autoRecPickupMode.load() ? 2 : 1, juce::dontSendNotification);
            autoRecModeBox.onChange = [this]() { lp.autoRecPickupMode.store (autoRecModeBox.getSelectedId() == 2, std::memory_order_relaxed); };
            autoRecModeBox.setEnabled (initAutoRec);
            addAndMakeVisible (autoRecModeBox);

            autoRecThreshSlider.setSliderStyle (juce::Slider::LinearHorizontal);
            autoRecThreshSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 44, 18);
            autoRecThreshSlider.setRange (-55.0, -10.0, 0.5);
            autoRecThreshSlider.setTextValueSuffix (" dB");
            autoRecThreshSlider.setValue (lp.autoRecThreshDb.load(), juce::dontSendNotification);
            autoRecThreshSlider.onValueChange = [this]() { lp.autoRecThreshDb.store ((float) autoRecThreshSlider.getValue(), std::memory_order_relaxed); };
            autoRecThreshSlider.setEnabled (initAutoRec);
            addAndMakeVisible (autoRecThreshSlider);

            midiMapBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            midiMapBtn.onClick = [this]() { showMidiMapModal(); };
            addAndMakeVisible (midiMapBtn);

            for (int t = 0; t < numTracks; ++t) {
                auto& s = strips[(size_t) t];
                s.selBtn.onClick  = [this, t]() { lp.pushCommand (CmdSelectTrack, t); };
                s.recBtn.onClick  = [this, t]() { lp.pushCommand (CmdRecordTrack, t); };
                s.delBtn.onClick  = [this, t]() { lp.pushCommand (CmdDeleteTrack, t); };
                s.playBtn.onClick = [this, t]() { lp.pushCommand (CmdPlayStopTrack, t); };
                s.playBtn.setTooltip ("Single tap: stop at end of loop | Double tap (<300 ms): immediate stop");
                addAndMakeVisible (s.selBtn);
                addAndMakeVisible (s.recBtn);
                addAndMakeVisible (s.delBtn);
                addAndMakeVisible (s.playBtn);

                s.outPairLbl.setJustificationType (juce::Justification::centred);
                s.outPairLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (9.5f).withStyle ("Bold")));
                s.outPairLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
                addAndMakeVisible (s.outPairLbl);

                s.outPairBox.addItem ("1-2", 1);
                s.outPairBox.addItem ("3-4", 2);
                s.outPairBox.addItem ("5-6", 3);
                s.outPairBox.addItem ("7-8", 4);
                s.outPairBox.addItem ("9-10", 5);
                s.outPairBox.addItem ("11-12", 6);
                s.outPairBox.setSelectedId (juce::jlimit (0, numTracks - 1, lp.trackOutputPair[(size_t) t].load()) + 1, juce::dontSendNotification);
                s.outPairBox.onChange = [this, t]() {
                    lp.trackOutputPair[(size_t) t].store (juce::jlimit (0, numTracks - 1, strips[(size_t) t].outPairBox.getSelectedId() - 1), std::memory_order_relaxed);
                };
                addAndMakeVisible (s.outPairBox);

                s.panLbl.setJustificationType (juce::Justification::centred);
                s.panLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (9.5f).withStyle ("Bold")));
                s.panLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
                addAndMakeVisible (s.panLbl);

                s.panKnob.setLookAndFeel (&bipolarLnf);
                s.panKnob.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                s.panKnob.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
                s.panKnob.setRange (-1.0, 1.0, 0.01);
                s.panKnob.setDoubleClickReturnValue (true, 0.0);
                s.panKnob.setTooltip ("Stereo Balance / Pan (Double-click = Center; assign 'Selected Track Pan' in MIDI Learn / Modifier)");
                s.panKnob.setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xff4ea8de));
                s.panKnob.setValue (lp.trackPan[(size_t) t].load (std::memory_order_relaxed), juce::dontSendNotification);
                s.panKnob.onValueChange = [this, t]() {
                    lp.setTrackPanFromUI (t, (float) strips[(size_t) t].panKnob.getValue());
                };
                addAndMakeVisible (s.panKnob);

                s.volSlider.setSliderStyle (juce::Slider::LinearVertical);
                s.volSlider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 54, 18);
                s.volSlider.setRange (0.0, 100.0, 0.5);
                s.volSlider.setTextValueSuffix ("%");
                s.volSlider.setValue (lp.trackVolume[(size_t) t].load() * 100.0f, juce::dontSendNotification);
                s.volSlider.onValueChange = [this, t]() {
                    lp.setTrackVolumeFromUI (t, (float) strips[(size_t) t].volSlider.getValue() * 0.01f);
                };
                addAndMakeVisible (s.volSlider);
            }

            setSize (1020, 640);
            startTimerHz (20);
        }

        ~Editor() override
        {
            stopTimer();
            if (midiMapDialog != nullptr)
                midiMapDialog->exitModalState (0);
            for (auto& s : strips) s.panKnob.setLookAndFeel (nullptr);
            lp.editorBeingDeleted (this);
        }

        void showMidiMapModal()
        {
            struct MapPanel : public juce::Component
            {
                Looper6Processor& lp;
                juce::ComboBox secBoxes[4];
                juce::ComboBox trkBoxes[6][4];
                juce::OwnedArray<juce::Label> labels;
                juce::TextButton resetBtn { "Reset Defaults (CC 100..127)" };
                juce::Viewport vp;
                juce::Component inner;

                explicit MapPanel (Looper6Processor& l) : lp (l)
                {
                    auto fillCC = [](juce::ComboBox& cb, int cur) {
                        for (int c = 0; c <= 127; ++c) cb.addItem ("CC " + juce::String (c), c + 1);
                        cb.setSelectedId (juce::jlimit (0, 127, cur) + 1, juce::dontSendNotification);
                    };
                    const char* sNames[4] = { "A", "B", "C", "D" };
                    for (int s = 0; s < 4; ++s) {
                        auto* lbl = labels.add (new juce::Label ({}, juce::String ("Section ") + sNames[s]));
                        inner.addAndMakeVisible (lbl);
                        lbl->setBounds (12, 10 + s * 28, 120, 22);
                        fillCC (secBoxes[s], lp.sectionCCs[(size_t) s].load());
                        secBoxes[s].onChange = [this, s]() { lp.sectionCCs[(size_t) s].store (secBoxes[s].getSelectedId() - 1); };
                        inner.addAndMakeVisible (secBoxes[s]);
                        secBoxes[s].setBounds (140, 10 + s * 28, 92, 22);
                    }
                    const char* bNames[4] = { "Select", "Record", "Delete", "Play/Stop" };
                    constexpr int colLabelW = 68;
                    constexpr int colBoxW   = 92;
                    constexpr int colStep   = colLabelW + colBoxW + 14;
                    for (int t = 0; t < 6; ++t) {
                        int y = 136 + t * 56;
                        auto* tLbl = labels.add (new juce::Label ({}, "Track " + juce::String (t + 1)));
                        tLbl->setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
                        tLbl->setColour (juce::Label::textColourId, juce::Colour (0xff4ea8de));
                        tLbl->setBounds (12, y, 100, 20);
                        inner.addAndMakeVisible (tLbl);
                        for (int b = 0; b < 4; ++b) {
                            int x = 12 + b * colStep;
                            auto* bl = labels.add (new juce::Label ({}, bNames[b]));
                            bl->setBounds (x, y + 20, colLabelW, 22);
                            inner.addAndMakeVisible (bl);
                            fillCC (trkBoxes[t][b], lp.trackCCs[(size_t) t][(size_t) b].load());
                            trkBoxes[t][b].onChange = [this, t, b]() { lp.trackCCs[(size_t) t][(size_t) b].store (trkBoxes[t][b].getSelectedId() - 1); };
                            inner.addAndMakeVisible (trkBoxes[t][b]);
                            trkBoxes[t][b].setBounds (x + colLabelW, y + 20, colBoxW, 22);
                        }
                    }
                    inner.setSize (710, 480);
                    vp.setViewedComponent (&inner, false);
                    addAndMakeVisible (vp);
                    resetBtn.onClick = [this]() {
                        lp.resetDefaultMidiMap();
                        for (int s = 0; s < 4; ++s) secBoxes[s].setSelectedId (lp.sectionCCs[(size_t) s].load() + 1, juce::dontSendNotification);
                        for (int t = 0; t < 6; ++t)
                            for (int b = 0; b < 4; ++b)
                                trkBoxes[t][b].setSelectedId (lp.trackCCs[(size_t) t][(size_t) b].load() + 1, juce::dontSendNotification);
                    };
                    addAndMakeVisible (resetBtn);
                    setSize (740, 534);
                }
                ~MapPanel() override { inner.removeAllChildren(); }
                void paint (juce::Graphics& g) override { g.fillAll (juce::Colour (0xff161920)); }
                void resized() override
                {
                    auto r = getLocalBounds().reduced (8);
                    resetBtn.setBounds (r.removeFromBottom (28));
                    r.removeFromBottom (6);
                    vp.setBounds (r);
                }
            };

            if (midiMapDialog != nullptr)
                midiMapDialog->exitModalState (0);
            juce::DialogWindow::LaunchOptions o;
            o.dialogTitle = juce::String (juce::CharPointer_UTF8 ("LOOPER6 \xe2\x80\x94 MIDI CC Mapping (28 Controls)"));
            o.dialogBackgroundColour = juce::Colour (0xff161920);
            o.content.setOwned (new MapPanel (lp));
            o.useNativeTitleBar = true;
            midiMapDialog = o.launchAsync();
        }

        void rebuildMidiChannelBox()
        {
            const int sysCh = juce::jlimit (1, 16, lp.reservedSystemChannel.load (std::memory_order_relaxed));
            lastShownSysCh = sysCh;
            midiChBox.clear (juce::dontSendNotification);
            for (int ch = 1; ch <= 16; ++ch) {
                if (ch == sysCh) continue;
                midiChBox.addItem ("Ch " + juce::String (ch), ch);
            }
            int cur = lp.midiChannel.load (std::memory_order_relaxed);
            if (cur < 1 || cur > 16 || cur == sysCh) {
                cur = (sysCh != 16) ? 16 : 15;
                lp.midiChannel.store (cur, std::memory_order_relaxed);
            }
            midiChBox.setSelectedId (cur, juce::dontSendNotification);
            lastShownMidiCh = cur;
        }

        void timerCallback() override
        {
            const int curSysCh = juce::jlimit (1, 16, lp.reservedSystemChannel.load (std::memory_order_relaxed));
            const int curMidiCh = lp.midiChannel.load (std::memory_order_relaxed);
            if (!midiChBox.isPopupActive() && (curSysCh != lastShownSysCh || curMidiCh != lastShownMidiCh))
                rebuildMidiChannelBox();

            ++flashTick;
            const bool blinkOn = ((flashTick / 4) % 2) == 0;
            const int actSec = lp.activeSection.load (std::memory_order_relaxed);
            const int pendSec = (lp.sectionSyncPtr != nullptr) ? lp.sectionSyncPtr->pendingSection.load (std::memory_order_relaxed) : -1;

            for (int i = 0; i < 4; ++i) {
                if (i == pendSec) {
                    secBtns[i].setColour (juce::TextButton::buttonColourId, blinkOn ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2a303c));
                    secBtns[i].setColour (juce::TextButton::textColourOffId, blinkOn ? juce::Colours::black : juce::Colours::white);
                } else if (i == actSec) {
                    secBtns[i].setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
                    secBtns[i].setColour (juce::TextButton::textColourOffId, juce::Colours::black);
                } else {
                    secBtns[i].setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
                    secBtns[i].setColour (juce::TextButton::textColourOffId, juce::Colours::white);
                }
            }

            const int selT = lp.selectedTrack.load (std::memory_order_relaxed);
            const float sr = std::max (8000.0f, lp.currentSampleRateAtomic.load (std::memory_order_relaxed));
            const double bpm = std::max (40.0, lp.currentBpm.load (std::memory_order_relaxed));
            const int sigN = std::max (1, lp.currentSigNum.load (std::memory_order_relaxed));
            const int sigD = juce::jlimit (0, 4, lp.currentSigDen.load (std::memory_order_relaxed));
            const double beatScale = (sigD == 3) ? 0.5 : ((sigD == 4) ? 0.25 : ((sigD == 1) ? 2.0 : ((sigD == 0) ? 4.0 : 1.0)));
            const double barSamples = (double) sigN * beatScale * (60.0 / bpm) * (double) sr;

            for (int t = 0; t < numTracks; ++t) {
                auto& s = strips[(size_t) t];
                const int st = lp.trackState[(size_t) t].load (std::memory_order_relaxed);
                s.ledState = st;
                s.waitingPickup = lp.exprWaitingPickup[(size_t) t].load (std::memory_order_relaxed);
                s.panWaitingPickup = lp.panWaitingPickup[(size_t) t].load (std::memory_order_relaxed);
                const int len = lp.trackLoopLength[(size_t) t].load (std::memory_order_relaxed);
                s.bars = (len > 0) ? std::max (1, juce::roundToInt ((double) len / barSamples)) : 0;

                const bool isSel = (t == selT);
                s.selBtn.setColour (juce::TextButton::buttonColourId, isSel ? juce::Colour (0xff4ea8de) : juce::Colour (0xff1f242d));
                s.selBtn.setColour (juce::TextButton::textColourOffId, isSel ? juce::Colours::black : juce::Colours::white);

                const bool isRec = (st == StateRecording);
                const bool isArmRec = (st == StateArmedRecord || st == StateArmedOverdub);
                const bool isOvd = (st == StateOverdubbing);
                if (isRec) {
                    s.recBtn.setButtonText ("REC...");
                    s.recBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xffe04f3e));
                } else if (isArmRec) {
                    const bool waitAttack = (st == StateArmedRecord && lp.autoRecEnabled.load (std::memory_order_relaxed));
                    s.recBtn.setButtonText (st == StateArmedRecord ? (waitAttack ? "WAIT..." : "ARM") : "OVD?");
                    s.recBtn.setColour (juce::TextButton::buttonColourId, blinkOn ? juce::Colour (0xffe04f3e) : juce::Colour (0xff3a2020));
                } else if (isOvd) {
                    s.recBtn.setButtonText ("OVD");
                    s.recBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xffff9f1c));
                } else {
                    s.recBtn.setButtonText ("REC");
                    s.recBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2b1c1f));
                }

                const bool hasUndo = lp.trackHasUndo[(size_t) t].load (std::memory_order_relaxed);
                if (st == StateArmedDelete) {
                    s.delBtn.setButtonText ("DEL?");
                    s.delBtn.setColour (juce::TextButton::buttonColourId, blinkOn ? juce::Colour (0xffe04f3e) : juce::Colour (0xffff9f1c));
                    s.delBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
                } else {
                    s.delBtn.setButtonText ((isRec || isArmRec) ? "CNCL" : (hasUndo ? "UNDO" : "DEL"));
                    s.delBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
                    s.delBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::white);
                }

                if (st == StateArmedStop) {
                    s.playBtn.setButtonText ("STOP?");
                    s.playBtn.setColour (juce::TextButton::buttonColourId, blinkOn ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2a303c));
                    s.playBtn.setColour (juce::TextButton::textColourOffId, blinkOn ? juce::Colours::black : juce::Colours::white);
                } else if (st == StateArmedPlay) {
                    s.playBtn.setButtonText ("PLAY?");
                    s.playBtn.setColour (juce::TextButton::buttonColourId, blinkOn ? juce::Colour (0xff2ec4b6) : juce::Colour (0xff1e3a38));
                    s.playBtn.setColour (juce::TextButton::textColourOffId, blinkOn ? juce::Colours::black : juce::Colours::white);
                } else if (st == StatePlaying || st == StateOverdubbing) {
                    s.playBtn.setButtonText ("PLAY");
                    s.playBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
                    s.playBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
                } else {
                    s.playBtn.setButtonText ("STOP");
                    s.playBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
                    s.playBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::lightgrey);
                }

                if (!startSyncBox.isPopupActive()) {
                    const int wantSyncId = lp.barSyncPlayStart.load (std::memory_order_relaxed) ? 2 : 1;
                    if (startSyncBox.getSelectedId() != wantSyncId)
                        startSyncBox.setSelectedId (wantSyncId, juce::dontSendNotification);
                }

                const bool curAutoRec = lp.autoRecEnabled.load (std::memory_order_relaxed);
                if (autoRecBtn.getToggleState() != curAutoRec)
                    autoRecBtn.setToggleState (curAutoRec, juce::dontSendNotification);
                autoRecModeBox.setEnabled (curAutoRec);
                autoRecThreshSlider.setEnabled (curAutoRec);
                if (!autoRecModeBox.isPopupActive()) {
                    const int wantModeId = lp.autoRecPickupMode.load (std::memory_order_relaxed) ? 2 : 1;
                    if (autoRecModeBox.getSelectedId() != wantModeId)
                        autoRecModeBox.setSelectedId (wantModeId, juce::dontSendNotification);
                }
                if (!autoRecThreshSlider.isMouseButtonDown()) {
                    const float curTh = lp.autoRecThreshDb.load (std::memory_order_relaxed);
                    if (std::abs ((float) autoRecThreshSlider.getValue() - curTh) > 0.2f)
                        autoRecThreshSlider.setValue (curTh, juce::dontSendNotification);
                }

                const bool isMulti = lp.multiOutMode.load (std::memory_order_relaxed);
                s.outPairBox.setEnabled (isMulti);
                if (!s.outPairBox.isPopupActive()) {
                    const int wantOutId = isMulti ? (juce::jlimit (0, numTracks - 1, lp.trackOutputPair[(size_t) t].load (std::memory_order_relaxed)) + 1) : 1;
                    if (s.outPairBox.getSelectedId() != wantOutId)
                        s.outPairBox.setSelectedId (wantOutId, juce::dontSendNotification);
                }

                if (!s.panKnob.isMouseButtonDown()) {
                    const float curP = lp.trackPan[(size_t) t].load (std::memory_order_relaxed);
                    if (std::abs ((float) s.panKnob.getValue() - curP) > 0.005f)
                        s.panKnob.setValue (curP, juce::dontSendNotification);
                }

                if (!s.volSlider.isMouseButtonDown()) {
                    const float curV = lp.trackVolume[(size_t) t].load (std::memory_order_relaxed) * 100.0f;
                    if (std::abs ((float) s.volSlider.getValue() - curV) > 0.4f)
                        s.volSlider.setValue (curV, juce::dontSendNotification);
                }
            }

            int bestTrack = -1;
            int bestLen = 0;
            for (int t = 0; t < numTracks; ++t) {
                const int tLen = lp.trackLoopLength[(size_t) t].load (std::memory_order_relaxed);
                if (tLen > bestLen) { bestLen = tLen; bestTrack = t; }
            }
            masterWaveTrack = bestTrack;
            masterWaveLen = bestLen;
            if (masterWaveTrack >= 0 && masterWaveLen > 0) {
                masterWavePos = lp.trackPlayPos[(size_t) masterWaveTrack].load (std::memory_order_relaxed);
                masterWaveBars = lp.trackRecordedBars[(size_t) masterWaveTrack].load (std::memory_order_relaxed);
                lp.getWaveformPeaksForTrack (masterWaveTrack, masterWaveMin, masterWaveMax, 360);
            } else {
                masterWavePos = 0;
                masterWaveBars = 0;
                masterWaveMin.clear();
                masterWaveMax.clear();
            }

            lp.getWaveformPeaksForSelected (waveMin, waveMax, 360);
            repaint();
        }

        juce::Rectangle<int> waveformBounds() const { return { 14, 82, getWidth() - 28, 128 }; }

        static juce::Colour getTrackColour (int t) noexcept
        {
            switch (juce::jlimit (0, numTracks - 1, t)) {
                case 0:  return juce::Colour (0xff2ec4b6); // Turquoise
                case 1:  return juce::Colour (0xff4ea8de); // Bleu ciel
                case 2:  return juce::Colour (0xffff9f1c); // Orange
                case 3:  return juce::Colour (0xffe9c46a); // Golden yellow
                case 4:  return juce::Colour (0xff9b5de5); // Violet
                case 5:  return juce::Colour (0xfff15bb5); // Rose corail
                default: return juce::Colour (0xff2ec4b6);
            }
        }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff161920));

            // Header bar separator
            g.setColour (juce::Colour (0xff2a303c));
            g.drawLine (0.0f, 74.0f, (float) getWidth(), 74.0f, 1.0f);

            // Auto-Rec green signal LED
            const bool autoRecOn = lp.autoRecEnabled.load (std::memory_order_relaxed);
            const bool sigOk = lp.autoRecSignalValid.load (std::memory_order_relaxed);
            const float ledCx = (float) autoRecBtn.getRight() + 7.0f;
            const float ledCy = (float) autoRecBtn.getBounds().getCentreY();
            g.setColour (autoRecOn ? (sigOk ? juce::Colour (0xff2ec46a) : juce::Colour (0xff24382c)) : juce::Colour (0xff252932));
            g.fillEllipse (ledCx - 4.5f, ledCy - 4.5f, 9.0f, 9.0f);
            g.setColour (juce::Colours::white.withAlpha (0.20f));
            g.drawEllipse (ledCx - 4.5f, ledCy - 4.5f, 9.0f, 9.0f, 1.0f);

            const int selT = lp.selectedTrack.load (std::memory_order_relaxed);
            const auto selCol = getTrackColour (selT);

            // Selected track waveform panel
            auto wf = waveformBounds().toFloat();
            g.setColour (juce::Colour (0xff0e1116));
            g.fillRoundedRectangle (wf, 8.0f);
            g.setColour (selCol.withAlpha (0.75f));
            g.drawRoundedRectangle (wf, 8.0f, 1.4f);
            const int actSec = lp.activeSection.load (std::memory_order_relaxed);
            static const char* secL[4] = { "A", "B", "C", "D" };
            const int len = lp.trackLoopLength[(size_t) selT].load (std::memory_order_relaxed);
            const int pos = lp.trackPlayPos[(size_t) selT].load (std::memory_order_relaxed);
            const float pocketMs = lp.trackDetectedPocketMs[(size_t) selT].load (std::memory_order_relaxed);

            g.setColour (juce::Colours::lightgrey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f).withStyle ("Bold")));
            juce::String info = "TRACK " + juce::String (selT + 1) + "  |  SECTION " + secL[juce::jlimit (0, 3, actSec)];
            if (len > 0) {
                const float sr = std::max (8000.0f, lp.currentSampleRateAtomic.load (std::memory_order_relaxed));
                info += "  |  " + juce::String ((float) len / sr, 2) + " s (" + juce::String (strips[(size_t) selT].bars) + " bars)";
                if (lp.autoPocketFeel.load() && std::abs (pocketMs) > 0.1f)
                    info += "  |  Pocket: " + juce::String (pocketMs >= 0 ? "+" : "") + juce::String (pocketMs, 1) + " ms";
                const double liveBpm = lp.currentBpm.load (std::memory_order_relaxed);
                const double recBpm = lp.trackRecordedBpm[(size_t) selT].load (std::memory_order_relaxed);
                if (recBpm >= 40.0 && std::abs (liveBpm - recBpm) >= 0.05)
                    info += "  |  WSOLA " + juce::String (liveBpm / recBpm, 2) + "x (overdub locked)";
            } else {
                info += "  |  Empty (Press REC)";
            }
            if (masterWaveTrack >= 0 && masterWaveLen > 0 && masterWaveTrack != selT)
                info += "  |  [Ref: TRK " + juce::String (masterWaveTrack + 1) + "]";
            g.drawText (info, wf.toNearestInt().reduced (12, 6), juce::Justification::topLeft);

            // Center line
            const float innerX = wf.getX() + 6.0f;
            const float innerW = wf.getWidth() - 12.0f;
            const float midY = wf.getCentreY() + 10.0f;
            const float ampH = wf.getHeight() * 0.31f;
            g.setColour (juce::Colours::white.withAlpha (0.08f));
            g.drawLine (innerX, midY, innerX + innerW, midY, 1.0f);

            const int refLen = std::max (masterWaveLen, len);
            if (refLen > 0) {
                // Bar Grid (prefers atomic recordedBars so grid stays exact across WSOLA BPM changes)
                const float sr = std::max (8000.0f, lp.currentSampleRateAtomic.load (std::memory_order_relaxed));
                const double bpm = std::max (40.0, lp.currentBpm.load (std::memory_order_relaxed));
                const int sigN = std::max (1, lp.currentSigNum.load (std::memory_order_relaxed));
                const int sigD = juce::jlimit (0, 4, lp.currentSigDen.load (std::memory_order_relaxed));
                const double beatScale = (sigD == 3) ? 0.5 : ((sigD == 4) ? 0.25 : ((sigD == 1) ? 2.0 : ((sigD == 0) ? 4.0 : 1.0)));
                const double barSamples = (double) sigN * beatScale * (60.0 / bpm) * (double) sr;
                const int selRecBars = lp.trackRecordedBars[(size_t) selT].load (std::memory_order_relaxed);
                int totalDisplayBars = 0;
                if (masterWaveTrack >= 0 && masterWaveLen >= len && masterWaveBars > 0)
                    totalDisplayBars = masterWaveBars;
                else if (len >= masterWaveLen && selRecBars > 0)
                    totalDisplayBars = selRecBars;
                else if (barSamples > 64.0)
                    totalDisplayBars = std::max (1, juce::roundToInt ((double) refLen / barSamples));

                if (totalDisplayBars > 0 && totalDisplayBars <= 64) {
                    g.setFont (juce::Font (juce::FontOptions().withPointHeight (9.5f)));
                    for (int b = 0; b < totalDisplayBars; ++b) {
                        const float bx = innerX + ((float) b / (float) totalDisplayBars) * innerW;
                        g.setColour (juce::Colours::white.withAlpha (0.09f));
                        g.drawLine (bx, wf.getY() + 22.0f, bx, wf.getBottom() - 6.0f, 1.0f);
                        g.setColour (juce::Colours::white.withAlpha (0.45f));
                        g.drawText (juce::String (b + 1), (int) bx + 3, (int) wf.getY() + 22, 22, 13, juce::Justification::topLeft);
                    }
                }

                // Layer 1 — Master (longest) loop watermark (also visible when selected track is empty)
                if (masterWaveTrack >= 0 && masterWaveLen > 0 && masterWaveTrack != selT && !masterWaveMax.empty()) {
                    const auto masterCol = getTrackColour (masterWaveTrack);
                    const int mnb = (int) masterWaveMax.size();
                    const float mwStep = innerW / (float) mnb;
                    g.setColour (masterCol.withAlpha (0.28f));
                    for (int i = 0; i < mnb; ++i) {
                        const float x = innerX + (float) i * mwStep;
                        const float y1 = midY - juce::jlimit (-1.0f, 1.0f, masterWaveMax[(size_t) i]) * ampH;
                        const float y2 = midY - juce::jlimit (-1.0f, 1.0f, masterWaveMin[(size_t) i]) * ampH;
                        g.drawLine (x, y1, x, y2, std::max (1.2f, mwStep * 0.7f));
                    }
                    const float mPhX = innerX + ((float) juce::jlimit (0, masterWaveLen, masterWavePos) / (float) masterWaveLen) * innerW;
                    g.setColour (masterCol.withAlpha (0.80f));
                    g.drawLine (mPhX, wf.getY() + 22.0f, mPhX, wf.getBottom() - 6.0f, 1.6f);
                }

                // Layer 2 — Selected track waveform at true proportional time scale
                if (len > 0 && !waveMax.empty()) {
                    const float widthRatio = (masterWaveLen > 0) ? juce::jlimit (0.04f, 1.0f, (float) len / (float) masterWaveLen) : 1.0f;
                    const float selW = innerW * widthRatio;
                    const int nb = (int) waveMax.size();
                    const float wStep = selW / (float) nb;
                    g.setColour (selCol.withAlpha (0.88f));
                    for (int i = 0; i < nb; ++i) {
                        const float x = innerX + (float) i * wStep;
                        const float y1 = midY - juce::jlimit (-1.0f, 1.0f, waveMax[(size_t) i]) * ampH;
                        const float y2 = midY - juce::jlimit (-1.0f, 1.0f, waveMin[(size_t) i]) * ampH;
                        g.drawLine (x, y1, x, y2, std::max (1.2f, wStep * 0.7f));
                    }
                    if (widthRatio < 0.99f) {
                        g.setColour (selCol.withAlpha (0.55f));
                        g.drawLine (innerX + selW, wf.getY() + 22.0f, innerX + selW, wf.getBottom() - 6.0f, 1.2f);
                    }
                    const float phX = innerX + ((float) juce::jlimit (0, len, pos) / (float) len) * selW;
                    g.setColour (selCol);
                    g.drawLine (phX, wf.getY() + 22.0f, phX, wf.getBottom() - 6.0f, 2.2f);
                }
            }

            // Track strip backgrounds & status LEDs
            const int stripTop = 222;
            const int gap = 10;
            const int totalW = getWidth() - 28;
            const int sw = (totalW - gap * (numTracks - 1)) / numTracks;
            const bool blinkOn = ((flashTick / 4) % 2) == 0;

            for (int t = 0; t < numTracks; ++t) {
                const int sx = 14 + t * (sw + gap);
                juce::Rectangle<float> sr ((float) sx, (float) stripTop, (float) sw, (float) (getHeight() - stripTop - 14));
                const bool isSel = (t == selT);
                const auto trkCol = getTrackColour (t);
                g.setColour (isSel ? juce::Colour (0xff1b2432) : juce::Colour (0xff12151c));
                g.fillRoundedRectangle (sr, 8.0f);
                g.setColour (isSel ? trkCol : trkCol.withAlpha (0.35f));
                g.drawRoundedRectangle (sr, 8.0f, isSel ? 1.8f : 1.0f);

                // Top color accent bar
                g.setColour (trkCol);
                g.fillRoundedRectangle ((float) sx + 6.0f, (float) stripTop + 1.0f, (float) sw - 12.0f, 3.0f, 1.5f);

                // Title & bars
                g.setColour (trkCol);
                g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.5f).withStyle ("Bold")));
                g.drawText ("TRK " + juce::String (t + 1), sx + 22, stripTop + 6, sw - 54, 18, juce::Justification::centredLeft);

                // Status LED
                const int st = strips[(size_t) t].ledState;
                juce::Colour ledCol (0xff343a46);
                if (st == StateRecording) ledCol = juce::Colour (0xffe04f3e);
                else if (st == StateArmedRecord) ledCol = blinkOn ? juce::Colour (0xffe04f3e) : juce::Colour (0xff3a1d24);
                else if (st == StateOverdubbing) ledCol = juce::Colour (0xffff9f1c);
                else if (st == StateArmedOverdub || st == StateArmedStop) ledCol = blinkOn ? juce::Colour (0xffff9f1c) : juce::Colour (0xff3a3020);
                else if (st == StateArmedDelete) ledCol = blinkOn ? juce::Colour (0xffe04f3e) : juce::Colour (0xffff9f1c);
                else if (st == StateArmedPlay) ledCol = blinkOn ? trkCol : juce::Colour (0xff1a3331);
                else if (st == StatePlaying) ledCol = trkCol;
                else if (st == StateStopped) ledCol = trkCol.withAlpha (0.45f);

                g.setColour (ledCol);
                g.fillEllipse ((float) sx + 8.0f, (float) stripTop + 10.0f, 10.0f, 10.0f);

                if (strips[(size_t) t].bars > 0) {
                    g.setColour (juce::Colours::lightgrey);
                    g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.0f)));
                    g.drawText (juce::String (strips[(size_t) t].bars) + "b", sx + sw - 34, stripTop + 7, 26, 16, juce::Justification::centredRight);
                }

                // Mini progress bar / playhead per track
                juce::Rectangle<float> pb ((float) sx + 8.0f, (float) stripTop + 25.0f, (float) sw - 16.0f, 4.0f);
                g.setColour (juce::Colour (0xff0b0d11));
                g.fillRoundedRectangle (pb, 2.0f);
                const int tLen = lp.trackLoopLength[(size_t) t].load (std::memory_order_relaxed);
                const int tPos = lp.trackPlayPos[(size_t) t].load (std::memory_order_relaxed);
                if (st == StateRecording) {
                    g.setColour (juce::Colour (0xffe04f3e).withAlpha (blinkOn ? 0.90f : 0.35f));
                    g.fillRoundedRectangle (pb, 2.0f);
                } else if (tLen > 0) {
                    const float frac = juce::jlimit (0.0f, 1.0f, (float) tPos / (float) tLen);
                    g.setColour (trkCol.withAlpha (0.45f));
                    g.fillRoundedRectangle (pb.getX(), pb.getY(), pb.getWidth() * frac, pb.getHeight(), 2.0f);
                    const float curX = pb.getX() + pb.getWidth() * frac;
                    g.setColour (trkCol);
                    g.fillRect (juce::jlimit (pb.getX(), pb.getRight() - 2.0f, curX - 1.0f), pb.getY() - 1.0f, 2.0f, pb.getHeight() + 2.0f);
                }

                // Soft-takeover waiting dots near pan knob & volume slider
                if (strips[(size_t) t].panWaitingPickup && isSel) {
                    g.setColour (juce::Colour (0xffff9f1c));
                    g.fillEllipse ((float) sx + (float) sw - 16.0f, (float) stripTop + 225.0f, 7.0f, 7.0f);
                }
                if (strips[(size_t) t].waitingPickup && isSel) {
                    g.setColour (juce::Colour (0xffff9f1c));
                    g.fillEllipse ((float) sx + (float) sw - 16.0f, (float) stripTop + 268.0f, 7.0f, 7.0f);
                }
            }
        }

        void resized() override
        {
            auto top1 = juce::Rectangle<int> (14, 10, getWidth() - 28, 28);
            for (int i = 0; i < 4; ++i) {
                secBtns[i].setBounds (top1.removeFromLeft (46));
                top1.removeFromLeft (6);
            }
            top1.removeFromLeft (14);
            midiLbl.setBounds (top1.removeFromLeft (58));
            midiChBox.setBounds (top1.removeFromLeft (72)); top1.removeFromLeft (14);
            multiOutBtn.setBounds (top1.removeFromLeft (132)); top1.removeFromLeft (8);
            monoInBtn.setBounds (top1.removeFromLeft (82));
            midiMapBtn.setBounds (top1.removeFromRight (92));

            auto top2 = juce::Rectangle<int> (14, 42, getWidth() - 28, 26);
            quantLbl.setBounds (top2.removeFromLeft (44));
            quantModeBox.setBounds (top2.removeFromLeft (84)); top2.removeFromLeft (10);
            strLbl.setBounds (top2.removeFromLeft (26));
            strengthSlider.setBounds (top2.removeFromLeft (142)); top2.removeFromLeft (10);
            pocketBtn.setBounds (top2.removeFromLeft (100)); top2.removeFromLeft (10);
            startSyncLbl.setBounds (top2.removeFromLeft (66));
            startSyncBox.setBounds (top2.removeFromLeft (80)); top2.removeFromLeft (14);
            autoRecBtn.setBounds (top2.removeFromLeft (78));
            top2.removeFromLeft (16); // Space for Auto-Rec signal LED
            autoRecModeBox.setBounds (top2.removeFromLeft (82)); top2.removeFromLeft (6);
            autoRecThreshSlider.setBounds (top2.removeFromLeft (120));

            const int stripTop = 222;
            const int gap = 10;
            const int totalW = getWidth() - 28;
            const int sw = (totalW - gap * (numTracks - 1)) / numTracks;
            for (int t = 0; t < numTracks; ++t) {
                auto& s = strips[(size_t) t];
                const int sx = 14 + t * (sw + gap) + 8;
                const int bw = sw - 16;
                s.selBtn.setBounds     (sx, stripTop + 32,  bw, 26);
                s.recBtn.setBounds     (sx, stripTop + 63,  bw, 30);
                s.delBtn.setBounds     (sx, stripTop + 98,  bw, 26);
                s.playBtn.setBounds    (sx, stripTop + 129, bw, 30);
                s.outPairLbl.setBounds (sx, stripTop + 163, bw, 12);
                s.outPairBox.setBounds (sx, stripTop + 177, bw, 22);
                s.panLbl.setBounds     (sx, stripTop + 205, bw, 12);
                s.panKnob.setBounds    (juce::Rectangle<int> (sx, stripTop + 219, bw, 36).withSizeKeepingCentre (36, 36));
                s.volSlider.setBounds  (sx, stripTop + 264, bw, getHeight() - (stripTop + 264) - 18);
            }
        }
    };

    juce::AudioProcessorEditor* createEditor() override { return new Editor (*this); }

private:
    struct LoopSlot
    {
        std::vector<float> audioL, audioR;
        int lengthSamples = 0;
        int playPos = 0;
        double recordedBpm = 120.0;
        int recordedBars = 0;
        double recordedBarQuarters = 4.0;
    };

    struct WsolaGrain
    {
        int pos = 0;
        int srcStart = 0;
    };

    std::array<std::array<LoopSlot, numPatterns>, numTracks> slots;
    std::array<std::vector<float>, numTracks> undoL, undoR;
    std::array<int, numTracks> undoLen {}, undoPattern {};
    std::array<std::vector<float>, numTracks> quantOutL, quantOutR;
    std::array<int, numTracks> quantOutLen {}, quantOutPattern {};
    std::array<std::atomic<bool>, numTracks> quantJobPending {};
    std::array<std::atomic<bool>, numTracks> quantResultReady {};
    std::array<int, numTracks> quantJobPattern {};
    std::array<int, numTracks> quantJobLength {};
    std::array<double, numTracks> quantJobBpm {};

    std::vector<float> workerSrcL, workerSrcR, workerOutL, workerOutR;

    // 150 ms pre-capture ring buffer + per-record snapshot
    std::vector<float> preCapL, preCapR;
    std::array<std::vector<float>, numTracks> recPreCapL, recPreCapR;
    std::array<int, numTracks> recPreCapLen {};
    int preCapFrames = 7200;
    int preCapWritePos = 0;

    // Per-track RT state
    std::array<int, numTracks> localState {};
    std::array<int, numTracks> recordWritePos {};
    std::array<bool, numTracks> pendingRecordFinish {};
    std::array<int64_t, numTracks> lastPlayStopSample {};
    std::array<int64_t, numTracks> lastDeleteSample {};
    std::array<float, numTracks> trackVolSmoothed {};
    std::array<float, numTracks> trackPanSmoothed {};
    std::array<float, numTracks> envGain {};
    std::array<float, numTracks> envTarget {};
    std::array<bool, numTracks> stopAfterFade {};
    std::array<bool, numTracks> deleteAfterFade {};
    std::array<bool, numTracks> pendingOverdubCommit {};
    std::array<bool, numTracks> armedRecordForNextSection {};
    std::array<bool, numTracks> exprPickedUp {};
    std::array<bool, numTracks> panPickedUp {};
    float lastExprNorm = -1.0f;
    float lastSelVolParamVal = 0.85f;
    float lastSelPanParamVal = 0.0f;

    // Command ring (lock-free SPSC)
    std::array<LooperCommand, 128> cmdRing {};
    std::atomic<int> cmdRead { 0 }, cmdWrite { 0 };

    double sampleRate = 48000.0;
    int maxSlotFrames = 0;
    int fadeSamples = 240;
    float fadeStep = 1.0f / 240.0f;
    float bypassMuteGain = 1.0f;
    int64_t doubleTapWindowSamples = 14400;
    int64_t totalSamplesProcessed = 0;
    double curClockPpq = 0.0;
    double curClockBarQuarters = 4.0;
    double curClockBarSamplesD = 96000.0;
    double curClockBeatsPerSample = (120.0 / 60.0) / 48000.0;
    bool curClockQuantOn = true;
    uint32_t lastSeenCommitSerial = 0;

    // Automatic keep-pitch WSOLA state (zero allocation in processBlock)
    std::vector<float> wsolaHannLut;
    int wsolaHop = 1056;
    int wsolaGrainLen = 2112;
    int wsolaSearchRadius = 240;
    int wsolaCorrLen = 768;
    std::array<WsolaGrain, numTracks> wsolaGrainA {}, wsolaGrainB {};
    std::array<bool, numTracks> wsolaPrimed {};
    std::array<double, numTracks> wsolaPlayPosFrac {};

    static inline int wrapSlotIdx (int idx, int len) noexcept
    {
        if (len <= 0) return 0;
        int m = idx % len;
        return (m < 0) ? (m + len) : m;
    }

    int findBestWsolaStart (const LoopSlot& sl, int desiredStart, int refPos) const noexcept
    {
        const int len = sl.lengthSamples;
        if (len <= wsolaGrainLen + wsolaSearchRadius * 2)
            return wrapSlotIdx (desiredStart, len);

        int bestStart = wrapSlotIdx (desiredStart, len);
        float bestScore = -2.0f;
        constexpr int stride = 4;
        for (int off = -wsolaSearchRadius; off <= wsolaSearchRadius; off += stride) {
            const int cand = wrapSlotIdx (desiredStart + off, len);
            float dot = 0.0f;
            float eRef = 1e-8f;
            float eCand = 1e-8f;
            for (int k = 0; k < wsolaCorrLen; k += stride) {
                const int ri = wrapSlotIdx (refPos + k, len);
                const int ci = wrapSlotIdx (cand + k, len);
                const float r = sl.audioL[(size_t) ri] + sl.audioR[(size_t) ri];
                const float c = sl.audioL[(size_t) ci] + sl.audioR[(size_t) ci];
                dot += r * c;
                eRef += r * r;
                eCand += c * c;
            }
            float score = dot / std::sqrt (eRef * eCand);
            if (cand + wsolaGrainLen > len)
                score -= 0.25f; // Penalize grains crossing the loop-end seam
            if (score > bestScore) {
                bestScore = score;
                bestStart = cand;
            }
        }
        return bestStart;
    }

    /**
     * @brief Reads one keep-pitch time-stretched stereo sample via two 64 ms Hann grains
     *        (32 ms hop). Strict complementarity (wB = 1.0 - wA) eliminates amplitude ripple
     *        and clicks; renewal searches +-13 ms via normalized cross-correlation (covering low E2).
     */
    void readWsolaSample (int t, const LoopSlot& sl, double rate, float& outL, float& outR) noexcept
    {
        const int len = sl.lengthSamples;
        if (len <= 0 || wsolaGrainLen <= 0 || (int) wsolaHannLut.size() < wsolaGrainLen) {
            outL = 0.0f; outR = 0.0f; return;
        }
        auto& gA = wsolaGrainA[(size_t) t];
        auto& gB = wsolaGrainB[(size_t) t];
        const int basePos = wrapSlotIdx ((int) std::llround (wsolaPlayPosFrac[(size_t) t]), len);

        // Always prime grain A at 0 and grain B exactly one hop ahead (no per-track stagger)
        // so wA + wB == 1.000000f holds from the very first stretched sample.
        if (!wsolaPrimed[(size_t) t]) {
            gA.pos = 0;
            gB.pos = wsolaHop;
            gA.srcStart = basePos;
            gB.srcStart = wrapSlotIdx (basePos - wsolaHop, len);
            wsolaPrimed[(size_t) t] = true;
        }

        if (gA.pos >= wsolaGrainLen) {
            gA.pos = 0;
            const int refPos = wrapSlotIdx (gB.srcStart + gB.pos, len);
            gA.srcStart = findBestWsolaStart (sl, basePos, refPos);
        }
        if (gB.pos >= wsolaGrainLen) {
            gB.pos = 0;
            const int refPos = wrapSlotIdx (gA.srcStart + gA.pos, len);
            gB.srcStart = findBestWsolaStart (sl, basePos, refPos);
        }

        const int idxA = wrapSlotIdx (gA.srcStart + gA.pos, len);
        const int idxB = wrapSlotIdx (gB.srcStart + gB.pos, len);
        const float wA = wsolaHannLut[(size_t) gA.pos];
        const float wB = 1.0f - wA;

        juce::ignoreUnused (rate);
        outL = sl.audioL[(size_t) idxA] * wA + sl.audioL[(size_t) idxB] * wB;
        outR = sl.audioR[(size_t) idxA] * wA + sl.audioR[(size_t) idxB] * wB;

        ++gA.pos;
        ++gB.pos;
    }

    /// @brief Maps the shared Click PPQ position onto a slot's sample index using recordedBars
    ///        (never recomputed from current BPM so tempo changes preserve exact musical bar count).
    static int computeClickAlignedPlayPos (const LoopSlot& sl, double ppq, double barQuarters,
                                           double barSamplesD, double beatsPerSample, bool quantOn) noexcept
    {
        const int slotLenSamples = sl.lengthSamples;
        if (slotLenSamples <= 0) return 0;
        if (quantOn && ((sl.recordedBars > 0 && sl.recordedBarQuarters > 0.0) || (barSamplesD > 64.0 && barQuarters > 0.0))) {
            const int loopBars = (sl.recordedBars > 0) ? sl.recordedBars
                                                       : std::max (1, juce::roundToInt ((double) slotLenSamples / barSamplesD));
            const double loopQuarters = (sl.recordedBarQuarters > 0.0) ? ((double) loopBars * sl.recordedBarQuarters)
                                                                       : ((double) loopBars * barQuarters);
            double phase = std::fmod (std::max (0.0, ppq), loopQuarters) / loopQuarters;
            if (phase < 0.0) phase += 1.0;
            return juce::jlimit (0, slotLenSamples - 1,
                                 (int) (std::llround (phase * (double) slotLenSamples) % (int64_t) slotLenSamples));
        }
        const int64_t freeClockSamples = (int64_t) std::llround (std::max (0.0, ppq) / std::max (1e-9, beatsPerSample));
        return (int) (freeClockSamples % (int64_t) slotLenSamples);
    }
    std::atomic<bool> shuttingDown { false };

    // Auto-Rec anti-friction detector state (120 Hz - 2.5 kHz + 5 ms env + 45 ms hold)
    float autoRecHpCoeff = 0.98f;
    float autoRecLpCoeff = 0.25f;
    float autoRecEnvCoeff = 0.004f;
    float autoRecHpPrevX = 0.0f;
    float autoRecHpPrevY = 0.0f;
    float autoRecLpY = 0.0f;
    float autoRecDetEnv = 0.0f;
    int autoRecHoldSamples = 0;
    int autoRecHoldTargetSamples = 2160;
    std::array<bool, numTracks> autoRecWaitingPickupBar {};
    std::array<int,  numTracks> autoRecPickupStartSamples {};

    /// @brief Copies the latest 150 ms from the 4.0 s circular preCap ring into the pre-allocated
    ///        recPreCap buffer for track t (zero allocations; preserves early attacks before Beat 1).
    void capturePreCapSnapshot (int t) noexcept
    {
        if (preCapFrames <= 0) return;
        const int stdCap = std::min (preCapFrames, std::max (64, juce::roundToInt (0.150 * sampleRate)));
        const int copyN = std::min (stdCap,
                                    (int) std::min (recPreCapL[(size_t) t].size(),
                                                    recPreCapR[(size_t) t].size()));
        if (copyN <= 0) {
            recPreCapLen[(size_t) t] = 0;
            return;
        }
        for (int i = 0; i < copyN; ++i) {
            const int src = (preCapWritePos - copyN + i + preCapFrames) % preCapFrames;
            recPreCapL[(size_t) t][(size_t) i] = preCapL[(size_t) src];
            recPreCapR[(size_t) t][(size_t) i] = preCapR[(size_t) src];
        }
        recPreCapLen[(size_t) t] = copyN;
    }

    /**
     * @brief Finalizes a captured loop: records BPM/bar metadata, folds the pre-capture or
     *        Auto-Rec pickup tail into the end of the loop (up to recLen/2), applies 5 ms
     *        boundary fades, switches to StatePlaying, and queues background Auto Pocket if 1/8 or 1/16.
     */
    void finalizeRecordedLoop (int t, int pat, int recLen, double bpm) noexcept
    {
        auto& sl = slots[(size_t) t][(size_t) pat];
        recLen = juce::jlimit (0, maxSlotFrames, recLen);
        sl.lengthSamples = recLen;
        sl.playPos = 0;
        sl.recordedBpm = (bpm >= 40.0) ? bpm : 120.0;
        sl.recordedBarQuarters = (curClockBarQuarters > 0.0) ? curClockBarQuarters : 4.0;
        sl.recordedBars = (curClockQuantOn && curClockBarSamplesD > 64.0 && recLen > 0)
                              ? std::max (1, juce::roundToInt ((double) recLen / curClockBarSamplesD))
                              : 0;
        wsolaPrimed[(size_t) t] = false;
        wsolaPlayPosFrac[(size_t) t] = 0.0;

        if (recLen > fadeSamples * 2) {
            // Copy pre-capture / Auto-Rec pickup tail into the end of the loop (up to half loop length)
            const int pc = std::min (recPreCapLen[(size_t) t], recLen / 2);
            if (pc > fadeSamples) {
                const int dstStart = recLen - pc;
                for (int i = 0; i < pc; ++i) {
                    const float wIn = (i < fadeSamples) ? ((float) i / (float) fadeSamples) : 1.0f;
                    const int dstIdx = dstStart + i;
                    sl.audioL[(size_t) dstIdx] = sl.audioL[(size_t) dstIdx] * (1.0f - wIn) + recPreCapL[(size_t) t][(size_t) i] * wIn;
                    sl.audioR[(size_t) dstIdx] = sl.audioR[(size_t) dstIdx] * (1.0f - wIn) + recPreCapR[(size_t) t][(size_t) i] * wIn;
                }
            }
            // Apply 5 ms boundary micro-crossfade
            for (int i = 0; i < fadeSamples; ++i) {
                const float g = (float) i / (float) fadeSamples;
                sl.audioL[(size_t) i] *= g;
                sl.audioR[(size_t) i] *= g;
                const int endIdx = recLen - 1 - i;
                sl.audioL[(size_t) endIdx] *= g;
                sl.audioR[(size_t) endIdx] *= g;
            }
        }

        if (recLen > 0) {
            envGain[(size_t) t] = 0.0f;
            envTarget[(size_t) t] = 1.0f;
            stopAfterFade[(size_t) t] = false;
            localState[(size_t) t] = StatePlaying;

            // Trigger background Auto Pocket quantization if 1/8 or 1/16 is active
            const int qm = quantizeMode.load (std::memory_order_relaxed);
            if (qm == QuantEighth || qm == QuantSixteenth) {
                quantJobPattern[(size_t) t] = pat;
                quantJobLength[(size_t) t] = recLen;
                quantJobBpm[(size_t) t] = bpm;
                quantJobPending[(size_t) t].store (true, std::memory_order_release);
            }
        } else {
            localState[(size_t) t] = StateEmpty;
        }
    }

    /// @brief Projects a slot onto its Bar 1 phase locked to the current Click bar (used on A/B/C/D switch).
    int alignPlayPosToBarOne (const LoopSlot& sl) const noexcept
    {
        if (sl.lengthSamples <= 0) return 0;
        if (curClockQuantOn && curClockBarQuarters > 0.0) {
            double barPhase = std::fmod (std::max (0.0, curClockPpq), curClockBarQuarters) / curClockBarQuarters;
            if (barPhase < 0.0) barPhase += 1.0;
            const double oneBarSamples = (sl.recordedBars > 0)
                                             ? ((double) sl.lengthSamples / (double) sl.recordedBars)
                                             : (double) sl.lengthSamples;
            return juce::jlimit (0, sl.lengthSamples - 1,
                                 (int) (std::llround (barPhase * oneBarSamples) % (int64_t) sl.lengthSamples));
        }
        const int64_t freeClockSamples = (int64_t) std::llround (std::max (0.0, curClockPpq) / std::max (1e-9, curClockBeatsPerSample));
        return (int) (freeClockSamples % (int64_t) sl.lengthSamples);
    }

    /**
     * @brief Phase-locks a resuming track to the longest sibling track on the active section
     *        (including StateStopped/StateArmedPlay phantom playheads) via recordedBars parity.
     *        If this track is alone on the section, preserves its own silently-advancing playPos.
     */
    int alignPlayPosToActiveTrackOrBar (int t, int actSec, const LoopSlot& sl) const noexcept
    {
        if (sl.lengthSamples <= 0) return 0;
        int bestOtherIdx = -1;
        int bestOtherLen = 0;
        for (int o = 0; o < numTracks; ++o) {
            if (o == t) continue;
            const int ost = localState[(size_t) o];
            if (ost == StatePlaying || ost == StateOverdubbing || ost == StateArmedStop
                || ost == StateArmedDelete || ost == StateArmedOverdub
                || ost == StateStopped || ost == StateArmedPlay) {
                const int olen = slots[(size_t) o][(size_t) actSec].lengthSamples;
                if (olen > bestOtherLen) {
                    bestOtherLen = olen;
                    bestOtherIdx = o;
                }
            }
        }
        if (bestOtherIdx >= 0 && bestOtherLen > 0) {
            const auto& bestOther = slots[(size_t) bestOtherIdx][(size_t) actSec];
            if (sl.recordedBars > 0 && bestOther.recordedBars > 0 && bestOther.lengthSamples > 0) {
                const double barCycle = std::fmod (((double) bestOther.playPos / (double) bestOther.lengthSamples) * (double) bestOther.recordedBars,
                                                   (double) sl.recordedBars);
                return juce::jlimit (0, sl.lengthSamples - 1,
                                     (int) (std::llround ((barCycle / (double) sl.recordedBars) * (double) sl.lengthSamples) % (int64_t) sl.lengthSamples));
            }
            return juce::jlimit (0, sl.lengthSamples - 1, bestOther.playPos % sl.lengthSamples);
        }
        // Sole track on section: preserve its own silently-advancing phantom playhead
        return juce::jlimit (0, sl.lengthSamples - 1, sl.playPos);
    }

    /**
     * @brief Atomically transitions all 6 tracks to section newSec (0..3 = A..D).
     *        Consumes any armedRecordForNextSection flags to start REC/OVD on Beat 1,
     *        aligns populated slots to Bar 1, and optionally notifies SectionSyncBus.
     */
    void commitSectionSwitch (int newSec, int sampleOffsetInBlock, bool publishToBus) noexcept
    {
        newSec = juce::jlimit (0, numPatterns - 1, newSec);
        activeSection.store (newSec, std::memory_order_release);
        for (int t = 0; t < numTracks; ++t) {
            auto& nxtSlot = slots[(size_t) t][(size_t) newSec];
            nxtSlot.playPos = (nxtSlot.lengthSamples > 0) ? alignPlayPosToBarOne (nxtSlot) : 0;
            wsolaPrimed[(size_t) t] = false;
            wsolaPlayPosFrac[(size_t) t] = (double) nxtSlot.playPos;
            pendingRecordFinish[(size_t) t] = false;
            autoRecWaitingPickupBar[(size_t) t] = false;
            autoRecPickupStartSamples[(size_t) t] = 0;
            if (armedRecordForNextSection[(size_t) t]) {
                armedRecordForNextSection[(size_t) t] = false;
                envGain[(size_t) t] = 0.0f;
                envTarget[(size_t) t] = 1.0f;
                stopAfterFade[(size_t) t] = false;
                deleteAfterFade[(size_t) t] = false;
                if (nxtSlot.lengthSamples == 0) {
                    recordWritePos[(size_t) t] = 0;
                    capturePreCapSnapshot (t);
                    trackHasUndo[(size_t) t].store (false, std::memory_order_relaxed);
                    localState[(size_t) t] = StateRecording;
                } else if (std::abs (currentBpm.load (std::memory_order_relaxed) - nxtSlot.recordedBpm) >= 0.05) {
                    localState[(size_t) t] = StatePlaying;
                } else {
                    std::memcpy (undoL[(size_t) t].data(), nxtSlot.audioL.data(), (size_t) nxtSlot.lengthSamples * sizeof (float));
                    std::memcpy (undoR[(size_t) t].data(), nxtSlot.audioR.data(), (size_t) nxtSlot.lengthSamples * sizeof (float));
                    undoLen[(size_t) t] = nxtSlot.lengthSamples;
                    undoPattern[(size_t) t] = newSec;
                    trackHasUndo[(size_t) t].store (true, std::memory_order_relaxed);
                    localState[(size_t) t] = StateOverdubbing;
                }
            } else if (nxtSlot.lengthSamples > 0) {
                envGain[(size_t) t] = 0.0f;
                envTarget[(size_t) t] = 1.0f;
                stopAfterFade[(size_t) t] = false;
                deleteAfterFade[(size_t) t] = false;
                localState[(size_t) t] = StatePlaying;
            } else {
                localState[(size_t) t] = StateEmpty;
            }
        }
        if (publishToBus && sectionSyncPtr != nullptr) {
            sectionSyncPtr->commitNow (newSec, sampleOffsetInBlock);
            lastSeenCommitSerial = sectionSyncPtr->sectionCommitSerial.load (std::memory_order_acquire);
        }
    }

    void drainCommands() noexcept
    {
        int r = cmdRead.load (std::memory_order_relaxed);
        const int w = cmdWrite.load (std::memory_order_acquire);
        while (r != w) {
            const auto cmd = cmdRing[(size_t) r];
            r = (r + 1) & 127;
            executeCommand (cmd);
        }
        cmdRead.store (r, std::memory_order_release);
    }

    void executeCommand (const LooperCommand& cmd) noexcept
    {
        const int actSec = activeSection.load (std::memory_order_relaxed);
        switch (cmd.type) {
            case CmdArmSection: {
                const int sec = juce::jlimit (0, numPatterns - 1, cmd.arg);
                if (sectionSyncPtr != nullptr)
                    sectionSyncPtr->armSection (sec);
                else
                    commitSectionSwitch (sec, 0, false);
                break;
            }
            case CmdSelectTrack: {
                const int t = juce::jlimit (0, numTracks - 1, cmd.arg);
                const int prev = selectedTrack.load (std::memory_order_relaxed);
                if (t != prev) {
                    selectedTrack.store (t, std::memory_order_relaxed);
                    exprPickedUp[(size_t) t] = false;
                    exprWaitingPickup[(size_t) t].store (true, std::memory_order_relaxed);
                    panPickedUp[(size_t) t] = false;
                    panWaitingPickup[(size_t) t].store (true, std::memory_order_relaxed);
                }
                break;
            }
            case CmdRecordTrack: {
                const int t = juce::jlimit (0, numTracks - 1, cmd.arg);
                const int prevSel = selectedTrack.load (std::memory_order_relaxed);
                if (t != prevSel) {
                    selectedTrack.store (t, std::memory_order_relaxed);
                    exprPickedUp[(size_t) t] = false;
                    exprWaitingPickup[(size_t) t].store (true, std::memory_order_relaxed);
                    panPickedUp[(size_t) t] = false;
                    panWaitingPickup[(size_t) t].store (true, std::memory_order_relaxed);
                }
                const bool sectionSwitchArmed = (sectionSyncPtr != nullptr && sectionSyncPtr->pendingSection.load (std::memory_order_acquire) >= 0);
                if (sectionSwitchArmed) {
                    armedRecordForNextSection[(size_t) t] = !armedRecordForNextSection[(size_t) t];
                    break;
                }
                const int st = localState[(size_t) t];
                if (st == StateEmpty || st == StateStopped || st == StateArmedPlay) {
                    localState[(size_t) t] = StateArmedRecord;
                } else if (st == StateRecording) {
                    pendingRecordFinish[(size_t) t] = true;
                } else if (st == StatePlaying) {
                    const auto& curSlot = slots[(size_t) t][(size_t) actSec];
                    if (curSlot.lengthSamples <= 0 || std::abs (currentBpm.load (std::memory_order_relaxed) - curSlot.recordedBpm) < 0.05)
                        localState[(size_t) t] = StateArmedOverdub;
                } else if (st == StateOverdubbing) {
                    localState[(size_t) t] = StatePlaying;
                } else if (st == StateArmedRecord) {
                    autoRecWaitingPickupBar[(size_t) t] = false;
                    autoRecPickupStartSamples[(size_t) t] = 0;
                    localState[(size_t) t] = (slots[(size_t) t][(size_t) actSec].lengthSamples > 0) ? StateStopped : StateEmpty;
                } else if (st == StateArmedOverdub) {
                    localState[(size_t) t] = StatePlaying;
                }
                break;
            }
            case CmdDeleteTrack: {
                const int t = juce::jlimit (0, numTracks - 1, cmd.arg);
                if (armedRecordForNextSection[(size_t) t]) {
                    armedRecordForNextSection[(size_t) t] = false;
                    break;
                }
                const int st = localState[(size_t) t];
                auto& sl = slots[(size_t) t][(size_t) actSec];
                const bool isDoubleTap = (totalSamplesProcessed - lastDeleteSample[(size_t) t]) < doubleTapWindowSamples;
                lastDeleteSample[(size_t) t] = totalSamplesProcessed;

                if (st == StateArmedRecord || st == StateRecording) {
                    pendingRecordFinish[(size_t) t] = false;
                    autoRecWaitingPickupBar[(size_t) t] = false;
                    autoRecPickupStartSamples[(size_t) t] = 0;
                    stopAfterFade[(size_t) t] = false;
                    deleteAfterFade[(size_t) t] = false;
                    localState[(size_t) t] = StateEmpty;
                    sl.lengthSamples = 0;
                    sl.playPos = 0;
                } else if (st == StateArmedOverdub) {
                    localState[(size_t) t] = StatePlaying;
                } else if (st == StateArmedPlay) {
                    localState[(size_t) t] = StateStopped;
                } else if (trackHasUndo[(size_t) t].load (std::memory_order_relaxed) && undoPattern[(size_t) t] == actSec && undoLen[(size_t) t] > 0) {
                    std::memcpy (sl.audioL.data(), undoL[(size_t) t].data(), (size_t) undoLen[(size_t) t] * sizeof (float));
                    std::memcpy (sl.audioR.data(), undoR[(size_t) t].data(), (size_t) undoLen[(size_t) t] * sizeof (float));
                    sl.lengthSamples = undoLen[(size_t) t];
                    sl.playPos = computeClickAlignedPlayPos (sl, curClockPpq, curClockBarQuarters,
                                                             curClockBarSamplesD, curClockBeatsPerSample, curClockQuantOn);
                    wsolaPrimed[(size_t) t] = false;
                    wsolaPlayPosFrac[(size_t) t] = (double) sl.playPos;
                    trackHasUndo[(size_t) t].store (false, std::memory_order_relaxed);
                    deleteAfterFade[(size_t) t] = false;
                    localState[(size_t) t] = StatePlaying;
                } else if (st == StateStopped) {
                    stopAfterFade[(size_t) t] = false;
                    deleteAfterFade[(size_t) t] = false;
                    sl.lengthSamples = 0;
                    sl.playPos = 0;
                    trackHasUndo[(size_t) t].store (false, std::memory_order_relaxed);
                    trackDetectedPocketMs[(size_t) t].store (0.0f, std::memory_order_relaxed);
                    localState[(size_t) t] = StateEmpty;
                } else if (st == StatePlaying || st == StateOverdubbing || st == StateArmedStop || st == StateArmedDelete) {
                    if (isDoubleTap) {
                        // Immediate emergency delete with 5 ms fade-out
                        envTarget[(size_t) t] = 0.0f;
                        stopAfterFade[(size_t) t] = true;
                        deleteAfterFade[(size_t) t] = true;
                    } else {
                        // Armed delete: finish current loop then cut & clear with 5 ms fade-out
                        localState[(size_t) t] = StateArmedDelete;
                    }
                } else {
                    stopAfterFade[(size_t) t] = false;
                    deleteAfterFade[(size_t) t] = false;
                    sl.lengthSamples = 0;
                    sl.playPos = 0;
                    trackHasUndo[(size_t) t].store (false, std::memory_order_relaxed);
                    trackDetectedPocketMs[(size_t) t].store (0.0f, std::memory_order_relaxed);
                    localState[(size_t) t] = StateEmpty;
                }
                break;
            }
            case CmdPlayStopTrack: {
                const int t = juce::jlimit (0, numTracks - 1, cmd.arg);
                const int st = localState[(size_t) t];
                auto& sl = slots[(size_t) t][(size_t) actSec];
                const bool isDoubleTap = (totalSamplesProcessed - lastPlayStopSample[(size_t) t]) < doubleTapWindowSamples;
                lastPlayStopSample[(size_t) t] = totalSamplesProcessed;

                if (st == StateRecording) {
                    if (isDoubleTap) {
                        pendingRecordFinish[(size_t) t] = false;
                        finalizeRecordedLoop (t, actSec, recordWritePos[(size_t) t], currentBpm.load (std::memory_order_relaxed));
                        envTarget[(size_t) t] = 0.0f;
                        stopAfterFade[(size_t) t] = true;
                    } else {
                        pendingRecordFinish[(size_t) t] = true;
                    }
                } else if (st == StatePlaying || st == StateOverdubbing || st == StateArmedOverdub || st == StateArmedStop) {
                    if (isDoubleTap) {
                        // Immediate emergency stop with 5 ms fade-out
                        envTarget[(size_t) t] = 0.0f;
                        stopAfterFade[(size_t) t] = true;
                    } else {
                        // Armed stop: finish current loop to beat 1 then cut with 5 ms fade-out
                        localState[(size_t) t] = StateArmedStop;
                    }
                } else if (st == StateArmedPlay) {
                    localState[(size_t) t] = (sl.lengthSamples > 0) ? StateStopped : StateEmpty;
                } else if (st == StateStopped && sl.lengthSamples > 0) {
                    if (barSyncPlayStart.load (std::memory_order_relaxed)) {
                        localState[(size_t) t] = StateArmedPlay;
                    } else {
                        sl.playPos = alignPlayPosToActiveTrackOrBar (t, actSec, sl);
                        wsolaPrimed[(size_t) t] = false;
                        wsolaPlayPosFrac[(size_t) t] = (double) sl.playPos;
                        envGain[(size_t) t] = 0.0f;
                        envTarget[(size_t) t] = 1.0f;
                        stopAfterFade[(size_t) t] = false;
                        localState[(size_t) t] = StatePlaying;
                    }
                }
                break;
            }
            case CmdExprCC: {
                const int t = juce::jlimit (0, numTracks - 1, selectedTrack.load (std::memory_order_relaxed));
                const float norm = juce::jlimit (0.0f, 1.0f, (float) cmd.arg / 127.0f);
                const float curVol = trackVolume[(size_t) t].load (std::memory_order_relaxed);
                if (!exprPickedUp[(size_t) t]) {
                    const bool closeEnough = std::abs (norm - curVol) <= 0.04f;
                    const bool crossed = (lastExprNorm >= 0.0f)
                        && ((lastExprNorm <= curVol && norm >= curVol) || (lastExprNorm >= curVol && norm <= curVol));
                    if (closeEnough || crossed) {
                        exprPickedUp[(size_t) t] = true;
                        exprWaitingPickup[(size_t) t].store (false, std::memory_order_relaxed);
                        trackVolume[(size_t) t].store (norm, std::memory_order_relaxed);
                    }
                } else {
                    trackVolume[(size_t) t].store (norm, std::memory_order_relaxed);
                }
                lastExprNorm = norm;
                break;
            }
            default: break;
        }
    }

    // Background Auto Pocket Quantization Thread (never blocks or allocates on audio thread!)
    /// @brief Non-audio worker loop consuming pending quantization jobs and publishing ready buffers
    ///        with release ordering so the audio thread swaps them cleanly with zero locking.
    void run() override
    {
        while (!threadShouldExit() && !shuttingDown.load (std::memory_order_acquire)) {
            bool didWork = false;
            for (int t = 0; t < numTracks; ++t) {
                if (!quantJobPending[(size_t) t].exchange (false, std::memory_order_acq_rel))
                    continue;
                didWork = true;
                const int pat = quantJobPattern[(size_t) t];
                const int len = quantJobLength[(size_t) t];
                const double bpm = quantJobBpm[(size_t) t];
                const int qm = quantizeMode.load (std::memory_order_relaxed);
                const float strength = juce::jlimit (0.0f, 1.0f, quantizeStrength.load (std::memory_order_relaxed));
                const bool usePocket = autoPocketFeel.load (std::memory_order_relaxed);

                if (len <= 512 || len > maxSlotFrames || pat < 0 || pat >= numPatterns) continue;
                if ((int) workerSrcL.size() < len || (int) workerOutL.size() < len) continue;

                const auto& sl = slots[(size_t) t][(size_t) pat];
                std::memcpy (workerSrcL.data(), sl.audioL.data(), (size_t) len * sizeof (float));
                std::memcpy (workerSrcR.data(), sl.audioR.data(), (size_t) len * sizeof (float));

                const float pocketMs = performAutoPocketQuantize (workerSrcL.data(), workerSrcR.data(),
                                                                  workerOutL.data(), workerOutR.data(),
                                                                  len, sampleRate, bpm, qm, strength, usePocket);
                trackDetectedPocketMs[(size_t) t].store (pocketMs, std::memory_order_relaxed);

                if (strength > 0.01f && !quantResultReady[(size_t) t].load (std::memory_order_relaxed)) {
                    std::memcpy (quantOutL[(size_t) t].data(), workerOutL.data(), (size_t) len * sizeof (float));
                    std::memcpy (quantOutR[(size_t) t].data(), workerOutR.data(), (size_t) len * sizeof (float));
                    quantOutLen[(size_t) t] = len;
                    quantOutPattern[(size_t) t] = pat;
                    quantResultReady[(size_t) t].store (true, std::memory_order_release);
                }
            }
            if (!didWork)
                wait (15);
        }
    }

    /**
     * @brief Groove-preserving transient quantizer executed off the audio thread:
     *        1) High-pass spectral flux (>1.8 kHz, 3 ms hop) detects genuine pick attacks.
     *        2) Computes signed errors relative to the chosen 1/8 or 1/16 grid.
     *        3) In Auto Pocket mode, subtracts the median offset to keep laid-back feel.
     *        4) Shifts only attacks outside a +-18 ms deadzone via zero-crossing 5 ms crossfades.
     * @return Detected median pocket offset in milliseconds (negative = rushing, positive = laid-back).
     */
    static float performAutoPocketQuantize (const float* srcL, const float* srcR,
                                            float* dstL, float* dstR,
                                            int len, double sr, double bpm,
                                            int qm, float strength, bool useAutoPocket)
    {
        std::memcpy (dstL, srcL, (size_t) len * sizeof (float));
        std::memcpy (dstR, srcR, (size_t) len * sizeof (float));

        const double beatSamples = (60.0 / std::max (40.0, bpm)) * sr;
        const double gridSamples = (qm == QuantEighth) ? (beatSamples * 0.5) : (beatSamples * 0.25);
        if (gridSamples < 64.0) return 0.0f;

        // 1. HF transient onset detection (> 1.8 kHz)
        const double hpAlpha = 1.0 / (1.0 + (2.0 * juce::MathConstants<double>::pi * 1800.0 / sr));
        const int hop = std::max (16, juce::roundToInt (0.003 * sr)); // 3 ms hop
        const int minGap = std::max (hop * 2, juce::roundToInt (0.055 * sr)); // 55 ms min onset spacing

        float hpPrevX = 0.0f, hpPrevY = 0.0f;
        float prevRms = 0.0f;
        std::vector<int> onsets;
        std::vector<float> fluxVec;
        const int nFrames = len / hop;
        fluxVec.reserve ((size_t) nFrames);

        for (int f = 0; f < nFrames; ++f) {
            float eSum = 0.0f;
            const int start = f * hop;
            for (int i = 0; i < hop; ++i) {
                const float x = 0.5f * (srcL[start + i] + srcR[start + i]);
                const float y = (float) hpAlpha * (hpPrevY + x - hpPrevX);
                hpPrevX = x;
                hpPrevY = y;
                eSum += y * y;
            }
            const float rms = std::sqrt (eSum / (float) hop);
            const float flux = std::max (0.0f, rms - prevRms);
            fluxVec.push_back (flux);
            prevRms = rms * 0.72f + prevRms * 0.28f;
        }

        // Adaptive threshold
        float maxFlux = 0.0f;
        for (float v : fluxVec) if (v > maxFlux) maxFlux = v;
        if (maxFlux < 1e-4f) return 0.0f;
        const float thresh = maxFlux * 0.24f;

        int lastOnsetSample = -minGap;
        for (int f = 1; f + 1 < nFrames; ++f) {
            const float v = fluxVec[(size_t) f];
            if (v > thresh && v >= fluxVec[(size_t) (f - 1)] && v >= fluxVec[(size_t) (f + 1)]) {
                const int sIdx = f * hop;
                if (sIdx - lastOnsetSample >= minGap) {
                    onsets.push_back (sIdx);
                    lastOnsetSample = sIdx;
                }
            }
        }
        if (onsets.size() < 2) return 0.0f;

        // 2. Signed grid offsets
        std::vector<double> offsets;
        offsets.reserve (onsets.size());
        for (int sIdx : onsets) {
            const double gridIdx = std::round ((double) sIdx / gridSamples);
            offsets.push_back ((double) sIdx - gridIdx * gridSamples);
        }

        // 3. Auto Pocket median offset (preserves laid-back feel)
        double pocketOffset = 0.0;
        if (useAutoPocket) {
            auto sorted = offsets;
            std::sort (sorted.begin(), sorted.end());
            pocketOffset = sorted[sorted.size() / 2];
        }

        // 4. ±18 ms deadzone around pocket + zero-crossing crossfade shift
        const double deadzone = 0.018 * sr;
        const int xfade = std::max (16, juce::roundToInt (0.005 * sr));
        const double maxShift = gridSamples * 0.5;

        for (size_t i = 0; i < onsets.size(); ++i) {
            const double err = offsets[i] - pocketOffset;
            if (std::abs (err) <= deadzone) continue;

            const int shift = (int) std::llround (juce::jlimit (-maxShift, maxShift, -err * (double) strength));
            if (std::abs (shift) < 4) continue;

            int onsetPos = onsets[i];
            // Snap to nearest zero crossing just before onset
            int zc = onsetPos;
            const int searchStart = std::max (1, onsetPos - juce::roundToInt (0.004 * sr));
            for (int k = onsetPos; k >= searchStart; --k) {
                const float prev = srcL[k - 1] + srcR[k - 1];
                const float curr = srcL[k] + srcR[k];
                if ((prev <= 0.0f && curr >= 0.0f) || (prev >= 0.0f && curr <= 0.0f)) { zc = k; break; }
            }

            const int segEnd = (i + 1 < onsets.size()) ? onsets[i + 1] : len;
            const int segLen = segEnd - zc;
            if (segLen <= xfade * 2) continue;

            for (int k = 0; k < segLen; ++k) {
                const int dIdx = zc + k + shift;
                const int sIdx = zc + k;
                if (dIdx < 0 || dIdx >= len || sIdx < 0 || sIdx >= len) continue;
                float w = 1.0f;
                if (k < xfade) w = (float) k / (float) xfade;
                else if (k >= segLen - xfade) w = (float) (segLen - k) / (float) xfade;
                dstL[dIdx] = dstL[dIdx] * (1.0f - w) + srcL[sIdx] * w;
                dstR[dIdx] = dstR[dIdx] * (1.0f - w) + srcR[sIdx] * w;
            }
        }

        return (float) (pocketOffset * 1000.0 / sr);
    }
};
