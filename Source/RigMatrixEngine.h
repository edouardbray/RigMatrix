/**
 * @file RigMatrixEngine.h
 * @brief Core real-time parallel audio graph engine, Concert/Preset/Scene data model,
 *        and umbrella include header for all extracted RigMatrix core modules.
 *
 * Architecture & Threading Model:
 * - Audio Thread: Executes ParallelWaveProcessor::processBlock() under a non-blocking
 *   ScopedTryLock on graph.getCallbackLock(). If the Message Thread is mutating the graph,
 *   the last output snapshot is decayed smoothly (x0.85) instead of blocking or clicking.
 * - Worker Threads (1..7): Owned by RealtimeWorkerPool at RT priority 9; woken per wave
 *   through dedicated WaitableEvents + acquire/release generation counters.
 * - Message Thread: Owns graph mutations, preset/scene serialization (RigStateRegistry),
 *   and calls rebuildSchedule() under graph.getCallbackLock().
 *
 * Real-Time Invariants:
 * - Zero heap allocations, zero blocking locks, and zero syscalls inside processBlock().
 * - All node, spillover, PDC delay-ring, hardware cache, and network scratch buffers are
 *   pre-allocated in prepareToPlay() / rebuildSchedule().
 * - Built-in modules live in dedicated headers included below so GraphCanvas.h,
 *   ClickModule.h, BackingTrackModule.h, LooperModule.h, and MainComponent.cpp keep
 *   a single clean include entry point with zero circular dependencies.
 */

#pragma once
#include <JuceHeader.h>
#include "ParametricEq9.h"
#include "MatrixMixerModule.h"
#include "TunerAndTempo.h"
#include "MidiBridgeAndMerger.h"
#include "RoutingModules.h"
#include "FeedbackModules.h"
#include "NoiseGateModule.h"

/**
 * @brief Opt-in interface for modules whose bypass mutes output internally while continuing
 *        to advance clocks/playheads (e.g., Looper6Processor). Exempt from S/O silence sleep.
 */
struct SyncedBypassProcessor
{
    std::atomic<bool> isGlobalBypassed { false };
    virtual ~SyncedBypassProcessor() = default;
};

/**
 * @brief Lock-free-barrier worker thread pool for parallel graph wave execution.
 *        Each worker owns its own WaitableEvent and tracks generation counters via
 *        acquire/release atomics to prevent missed wakeups and minimize audio-thread jitter.
 */
class RealtimeWorkerPool
{
public:
    static constexpr int maxTrackedWorkers = 8;
    std::array<std::atomic<int64_t>, maxTrackedWorkers> workerAccumTicks {};
    std::array<std::atomic<float>, maxTrackedWorkers> workerLoads {};

    int getWorkerCount() const noexcept { return workers.size(); }

    RealtimeWorkerPool()
    {
        for (int i = 0; i < maxTrackedWorkers; ++i) {
            workerAccumTicks[(size_t) i].store (0, std::memory_order_relaxed);
            workerLoads[(size_t) i].store (0.0f, std::memory_order_relaxed);
        }
        int numWorkers = juce::jlimit (1, 7, (int) std::thread::hardware_concurrency() - 1);
        for (int i = 0; i < numWorkers; ++i) workers.add (new WorkerThread (*this, i));
    }
    ~RealtimeWorkerPool()
    {
        shuttingDown.store (true, std::memory_order_release);
        for (auto* w : workers) {
            w->signalThreadShouldExit();
            w->wakeEvent.signal();
        }
        workers.clear (true);
    }

    /**
     * @brief Dispatches numTasks invocations of fn(taskIndex) across the calling audio thread
     *        and up to (numTasks - 1) RT worker threads, returning only once every task finishes.
     * @note Zero heap allocation: wraps the callable in a stack-local static function trampoline
     *       instead of std::function. Safe strictly while the caller stays alive on stack.
     */
    template <typename Fn>
    void dispatchAndWait (Fn&& fn, int numTasks)
    {
        if (numTasks <= 0) return;
        if (numTasks == 1 || workers.isEmpty()) { fn (0); return; }

        using FnType = std::remove_reference_t<Fn>;
        auto* fnPtr = std::addressof (fn);
        auto trampoline = [](void* ctx, int idx) {
            (*static_cast<FnType*> (ctx)) (idx);
        };

        // Step 1: Publish task descriptor before advancing the atomic generation counter.
        //         Task 0 is reserved for the calling audio thread to eliminate wakeup latency.
        const int toWake = std::min (numTasks - 1, workers.size());
        taskFn = trampoline;
        taskCtx = static_cast<void*> (fnPtr);
        numTasksTotal = numTasks;
        nextTaskIdx.store (1, std::memory_order_relaxed);
        activeWorkersRemaining.store (toWake, std::memory_order_relaxed);

        // Step 2: Release-store a unique generation ID per worker so no wakeup is ever missed,
        //         even if a worker is still exiting the previous spin/wait cycle.
        const uint64_t gen = ++localGeneration;
        for (int i = 0; i < toWake; ++i) {
            workers[i]->targetGen.store (gen, std::memory_order_release);
            workers[i]->wakeEvent.signal();
        }

        fn (0);

        for (;;) {
            const int idx = nextTaskIdx.fetch_add (1, std::memory_order_relaxed);
            if (idx >= numTasks) break;
            fn (idx);
        }

        // Step 3: Barrier wait — spin briefly with architectural pause/yield hints to avoid
        //         expensive OS context switches at low buffer sizes, then yield cooperatively.
        int spinCount = 0;
        while (activeWorkersRemaining.load (std::memory_order_acquire) > 0) {
            if (++spinCount < 64)
                cpuPause();
            else
                juce::Thread::yield();
        }

        taskFn = nullptr;
        taskCtx = nullptr;
        numTasksTotal = 0;
    }

private:
    using TaskTrampoline = void (*) (void*, int);

    /// @brief Architecture-specific spin-wait hint reducing power draw and pipeline contention.
    static inline void cpuPause() noexcept
    {
       #if defined(__aarch64__)
        __asm__ __volatile__ ("yield");
       #elif defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__ ("pause");
       #elif defined(_MSC_VER)
        juce::Thread::yield();
       #endif
    }

    struct WorkerThread : public juce::Thread
    {
        RealtimeWorkerPool& pool;
        int workerIdx = 0;
        juce::WaitableEvent wakeEvent { false };
        std::atomic<uint64_t> targetGen { 0 };
        uint64_t lastSeenGen = 0;

        WorkerThread (RealtimeWorkerPool& p, int idx) : Thread ("RigMatrixAudioWorker_" + juce::String (idx)), pool (p), workerIdx (idx)
        { startRealtimeThread (RealtimeOptions().withPriority (9)); }

        void run() override
        {
            while (!threadShouldExit() && !pool.shuttingDown.load (std::memory_order_acquire))
            {
                uint64_t g = targetGen.load (std::memory_order_acquire);
                if (g == lastSeenGen) {
                    wakeEvent.wait (4);
                    g = targetGen.load (std::memory_order_acquire);
                    if (g == lastSeenGen) continue;
                }
                lastSeenGen = g;

                const TaskTrampoline fn = pool.taskFn;
                void* const ctx = pool.taskCtx;
                const int total = pool.numTasksTotal;
                if (fn != nullptr) {
                    for (;;) {
                        const int idx = pool.nextTaskIdx.fetch_add (1, std::memory_order_relaxed);
                        if (idx >= total) break;
                        const auto t0 = juce::Time::getHighResolutionTicks();
                        fn (ctx, idx);
                        const auto dt = juce::Time::getHighResolutionTicks() - t0;
                        if (workerIdx >= 0 && workerIdx < maxTrackedWorkers)
                            pool.workerAccumTicks[(size_t) workerIdx].fetch_add (dt, std::memory_order_relaxed);
                    }
                }
                pool.activeWorkersRemaining.fetch_sub (1, std::memory_order_release);
            }
        }
    };

    juce::OwnedArray<WorkerThread> workers;
    TaskTrampoline taskFn = nullptr;
    void* taskCtx = nullptr;
    int numTasksTotal = 0;
    uint64_t localGeneration = 0;
    std::atomic<int> nextTaskIdx { 0 }, activeWorkersRemaining { 0 };
    std::atomic<bool> shuttingDown { false };
};

/// @brief Pass-through placeholder keeping graph wiring intact when a third-party plugin is missing.
class MissingPluginProcessor : public juce::AudioProcessor
{
public:
    juce::String originalName { "Missing Plugin" };
    std::unique_ptr<juce::XmlElement> savedDescXml;
    juce::MemoryBlock rawPluginState;
    int numIn = 2, numOut = 2;

    MissingPluginProcessor (const juce::String& name, int inCh, int outCh,
                            const juce::XmlElement* descXml, const juce::MemoryBlock& stateData)
        : AudioProcessor (BusesProperties()
            .withInput  ("In",  juce::AudioChannelSet::canonicalChannelSet (std::max (1, inCh)),  true)
            .withOutput ("Out", juce::AudioChannelSet::canonicalChannelSet (std::max (1, outCh)), true)),
          originalName (name),
          savedDescXml (descXml != nullptr ? std::make_unique<juce::XmlElement> (*descXml) : nullptr),
          rawPluginState (stateData),
          numIn (std::max (1, inCh)),
          numOut (std::max (1, outCh))
    {
        setPlayConfigDetails (numIn, numOut, 48000.0, 512);
    }

    const juce::String getName() const override { return originalName; }
    void prepareToPlay (double, int) override {}
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        int n = buffer.getNumSamples();
        int totalCh = buffer.getNumChannels();
        if (numIn == 1 && numOut >= 2 && totalCh >= 2)
            buffer.copyFrom (1, 0, buffer, 0, 0, n);
        for (int ch = numOut; ch < totalCh; ++ch)
            buffer.clear (ch, 0, n);
    }

    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock& dest) override { dest = rawPluginState; }
    void setStateInformation (const void* data, int size) override { if (data != nullptr && size > 0) rawPluginState.replaceAll (data, (size_t) size); }
};

struct ExclusiveGroup { juce::String name { "Group" }; std::vector<juce::uint32> memberUIDs; };
struct MidiModifierBinding
{
    juce::uint32 nodeUID = 0;
    int paramIndex = 0; // -1 = Block Bypass (Auto-Engage)
    juce::String paramName;
    int midiChannel = 2;
    int ccNumber = 1;
    int famcBlockId = 0;
    int famcXY = 0;
    bool isMomentarySwitch = false;
    int autoEngageOffDelayMs = 250;
    float minVal = 0.0f, maxVal = 1.0f;

    // 5-point response curve: X ordered in [0..1], Y in [0..1].
    // curveBezier == false: Exact C1 monotone cubic Hermite (PCHIP), passes through all 5 points.
    // curveBezier == true:  Quartic Bezier (degree 4), P0/P4 exact, P1..P3 act as smooth C-inf attractors.
    bool curveBezier = false;
    std::array<float, 5> curveX      { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };
    std::array<float, 5> curvePoints { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };

    // Optional internal LFO modulator source (evaluated on the Message Thread at 60 Hz)
    bool  lfoEnabled    = false;
    int   lfoWaveform   = 0;     // 0 = Sine, 1 = Triangle, 2 = Square
    bool  lfoTempoSync  = true;  // true = Sync (PPQ subdivision), false = Manual (ms)
    int   lfoSyncDivIdx = 6;     // 0="4 Bars" .. 6="1/4." .. 12="1/32"
    float lfoPeriodMs   = 500.0f;// 20.0 .. 10000.0 ms (Manual mode)

    /// @brief Evaluates a 5-point curve in either Quartic Bezier or Exact PCHIP mode for t in [0..1].
    static float evaluateCurveWithMode (const std::array<float, 5>& cx,
                                        const std::array<float, 5>& cy,
                                        bool bezier,
                                        float t) noexcept
    {
        const float x = juce::jlimit (0.0f, 1.0f, t);
        if (x <= cx[0]) return juce::jlimit (0.0f, 1.0f, cy[0]);
        if (x >= cx[4]) return juce::jlimit (0.0f, 1.0f, cy[4]);

        if (bezier) {
            // Quartic Bezier B(u) using Bernstein basis; strictly increasing in X when cx[0..4] are ordered.
            auto evalBernstein4 = [](const std::array<float, 5>& p, float u) noexcept -> float {
                const float v  = 1.0f - u;
                const float v2 = v * v;
                const float u2 = u * u;
                return (v2 * v2) * p[0]
                     + (4.0f * v2 * v * u) * p[1]
                     + (6.0f * v2 * u2) * p[2]
                     + (4.0f * v * u2 * u) * p[3]
                     + (u2 * u2) * p[4];
            };
            float lo = 0.0f, hi = 1.0f;
            for (int it = 0; it < 14; ++it) {
                const float mid = 0.5f * (lo + hi);
                if (evalBernstein4 (cx, mid) < x) lo = mid;
                else                              hi = mid;
            }
            const float u = 0.5f * (lo + hi);
            return juce::jlimit (0.0f, 1.0f, evalBernstein4 (cy, u));
        }

        float h[4], d[4];
        for (int i = 0; i < 4; ++i) {
            h[i] = std::max (0.005f, cx[(size_t) (i + 1)] - cx[(size_t) i]);
            d[i] = (cy[(size_t) (i + 1)] - cy[(size_t) i]) / h[i];
        }

        // Fritsch-Carlson weighted harmonic mean tangents for non-uniform knots
        float m[5];
        m[0] = d[0];
        m[4] = d[3];
        for (int i = 1; i <= 3; ++i) {
            if (d[i - 1] * d[i] <= 0.0f) {
                m[i] = 0.0f;
            } else {
                const float w1 = 2.0f * h[i] + h[i - 1];
                const float w2 = h[i] + 2.0f * h[i - 1];
                m[i] = (w1 + w2) / (w1 / d[i - 1] + w2 / d[i]);
            }
        }
        // Limit tangent magnitudes for strict monotonicity per interval
        for (int i = 0; i < 4; ++i) {
            if (std::abs (d[i]) < 1e-6f) {
                m[i] = 0.0f;
                m[i + 1] = 0.0f;
            } else {
                const float a = m[i] / d[i];
                const float b = m[i + 1] / d[i];
                const float sq = a * a + b * b;
                if (sq > 9.0f) {
                    const float tau = 3.0f / std::sqrt (sq);
                    m[i]     = tau * a * d[i];
                    m[i + 1] = tau * b * d[i];
                }
            }
        }

        int seg = 0;
        for (int i = 0; i < 4; ++i) {
            if (x <= cx[(size_t) (i + 1)]) { seg = i; break; }
            seg = i;
        }
        const float u = juce::jlimit (0.0f, 1.0f, (x - cx[(size_t) seg]) / h[seg]);
        const float u2 = u * u, u3 = u2 * u;
        const float y0 = cy[(size_t) seg];
        const float y1 = cy[(size_t) (seg + 1)];
        const float y = (2.0f * u3 - 3.0f * u2 + 1.0f) * y0
                      + (u3 - 2.0f * u2 + u) * (h[seg] * m[seg])
                      + (-2.0f * u3 + 3.0f * u2) * y1
                      + (u3 - u2) * (h[seg] * m[seg + 1]);
        return juce::jlimit (0.0f, 1.0f, y);
    }

    /// @brief Evaluates this modifier's response curve for t in [0..1].
    float evaluateCurve (float t) const noexcept
    {
        return evaluateCurveWithMode (curveX, curvePoints, curveBezier, t);
    }

    /// @brief Returns the human-readable musical label for sync subdivision index 0..12.
    static const char* getLfoSyncLabel (int idx) noexcept
    {
        static const char* labels[13] = {
            "4 Bars", "2 Bars", "1 Bar", "1/2", "1/2.", "1/4", "1/4.",
            "1/4T", "1/8", "1/8.", "1/8T", "1/16", "1/32"
        };
        return labels[juce::jlimit (0, 12, idx)];
    }

    /// @brief Returns the cycle length in quarter notes (PPQ) for sync subdivision index 0..12.
    static double getLfoSyncQuarters (int idx) noexcept
    {
        static const double quarters[13] = {
            16.0, 8.0, 4.0, 2.0, 3.0, 1.0, 1.5,
            2.0 / 3.0, 0.5, 0.75, 1.0 / 3.0, 0.25, 0.125
        };
        return quarters[juce::jlimit (0, 12, idx)];
    }

    /// @brief Evaluates the unipolar LFO waveform (0..1) at normalized phase [0..1).
    float evaluateLfoRaw01 (double phase01) const noexcept
    {
        double p = phase01 - std::floor (phase01);
        if (p < 0.0) p += 1.0;
        switch (lfoWaveform) {
            case 1:  return (p < 0.5) ? (float) (p * 2.0) : (float) (2.0 - p * 2.0); // Triangle
            case 2:  return (p < 0.5) ? 1.0f : 0.0f;                                 // Square
            default: return 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) p); // Sine (starts at 0 on beat 1)
        }
    }

    juce::String serializeCurve() const
    {
        return juce::String (curvePoints[0], 4) + "," + juce::String (curvePoints[1], 4) + ","
             + juce::String (curvePoints[2], 4) + "," + juce::String (curvePoints[3], 4) + ","
             + juce::String (curvePoints[4], 4);
    }

    void deserializeCurve (const juce::String& str)
    {
        if (str.isEmpty()) return;
        auto toks = juce::StringArray::fromTokens (str, ",", "");
        if (toks.size() == 5) {
            for (int i = 0; i < 5; ++i)
                curvePoints[(size_t) i] = juce::jlimit (0.0f, 1.0f, toks[i].getFloatValue());
        }
    }

    juce::String serializeCurveX() const
    {
        return juce::String (curveX[0], 4) + "," + juce::String (curveX[1], 4) + ","
             + juce::String (curveX[2], 4) + "," + juce::String (curveX[3], 4) + ","
             + juce::String (curveX[4], 4);
    }

    void deserializeCurveX (const juce::String& str)
    {
        if (str.isEmpty()) return;
        auto toks = juce::StringArray::fromTokens (str, ",", "");
        if (toks.size() == 5) {
            for (int i = 0; i < 5; ++i)
                curveX[(size_t) i] = juce::jlimit (0.0f, 1.0f, toks[i].getFloatValue());
            // Enforce strict ordering within [0, 1] with minimum 0.03 gap between adjacent knots
            for (int i = 1; i < 5; ++i)
                curveX[(size_t) i] = std::max (curveX[(size_t) i], curveX[(size_t) (i - 1)] + 0.03f);
            curveX[4] = juce::jlimit (0.12f, 1.0f, curveX[4]);
            for (int i = 3; i >= 0; --i)
                curveX[(size_t) i] = std::min (curveX[(size_t) i], curveX[(size_t) (i + 1)] - 0.03f);
            curveX[0] = juce::jlimit (0.0f, 1.0f - 0.12f, curveX[0]);
        }
    }
};

struct NodeSnapshotState { juce::uint32 nodeUID = 0; bool bypassed = false; int bypassCC = -1; int famcBlockId = 0; int famcXY = 0; int x = 120; int y = 120; bool hasPos = false; float mixValue = 0.5f; juce::MemoryBlock pluginState; std::vector<float> paramValues; };
struct SceneConnectionState { juce::uint32 srcUID = 0; int srcCh = 0; juce::uint32 dstUID = 0; int dstCh = 0; };
struct SceneSnapshot { juce::String name { "Scene" }; bool isConfigured = false; bool isUsedInSidebar = false; float inputGainDb = 0.0f; float outputGainDb = 0.0f; float defaultBpm = 0.0f; std::vector<NodeSnapshotState> nodeStates; std::vector<SceneConnectionState> connections; std::vector<MidiModifierBinding> modifiers; };
struct PedalboardItemRef { bool isGlobal = false; int globalId = 0; juce::uint32 localNodeUID = 0; };
struct PresetSlot
{
    juce::String name { "Init Rig" };
    bool isConfigured = false;
    std::unique_ptr<juce::XmlElement> graphStateXml;
    std::array<SceneSnapshot, 128> scenes;
    std::vector<ExclusiveGroup> groups;
    std::vector<MidiModifierBinding> modifiers;
    std::vector<PedalboardItemRef> pedalboardItems;

    PresetSlot() { for (int i = 0; i < 128; ++i) scenes[(size_t) i].name = "Scene " + juce::String (i + 1); }
    void copyFrom (const PresetSlot& other)
    {
        name = other.name; isConfigured = other.isConfigured;
        graphStateXml = (other.graphStateXml != nullptr) ? std::make_unique<juce::XmlElement> (*other.graphStateXml) : nullptr;
        scenes = other.scenes; groups = other.groups; modifiers = other.modifiers;
        pedalboardItems = other.pedalboardItems;
    }
};
struct RigGlobalGroup { juce::String name { "Rig Group" }; std::vector<int> globalSpilloverIds; };

/// @brief Rig-wide reusable Expression Pedal response curve slot (4 slots shared across all presets/scenes).
struct CurveMemorySlot
{
    bool used = false;
    bool curveBezier = false;
    std::array<float, 5> curveX      { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };
    std::array<float, 5> curvePoints { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };

    float evaluate (float t) const noexcept
    {
        return MidiModifierBinding::evaluateCurveWithMode (curveX, curvePoints, curveBezier, t);
    }
};

/// @brief In-memory Concert container holding 128 Presets x 128 Scenes, Rig Global Radio Groups, and 4 curve memory slots.
class RigMatrixStore {
public:
    std::array<PresetSlot, 128> presets;
    std::vector<RigGlobalGroup> rigGroups;
    std::array<CurveMemorySlot, 4> curveMemorySlots;
    int currentPreset = 0, currentScene = 0; bool sceneRevert = true;
    RigMatrixStore() { for (int i = 0; i < 128; ++i) presets[(size_t) i].name = "Preset " + juce::String (i).paddedLeft ('0', 3); }
    PresetSlot& activePreset() { return presets[(size_t) juce::jlimit (0, 127, currentPreset)]; }
    SceneSnapshot& activeScene() { return activePreset().scenes[(size_t) juce::jlimit (0, 127, currentScene)]; }
};

/**
 * @brief Levelized parallel AudioProcessorGraph scheduler with optional low-latency PDC-off mode,
 *        global spillover tail handling (< -90 dBFS CPU sleep), and SyncedBypassProcessor exemption.
 */
class ParallelWaveProcessor : public juce::AudioProcessor
{
public:
    juce::AudioProcessorGraph& graph;
    SectionSyncBus sectionSyncBus;
    std::atomic<bool> multiCoreEnabled { true }, pdcEnabled { false }, tunerMuteActive { false }, pauseFamcClock { false };
    std::atomic<int> crossfadeTriggerCount { 0 };
    int activePresetFilter = 0;
    std::atomic<float> inputGainDb { 0.0f }, outputGainDb { 0.0f };
    ParametricEq9Core globalOutputEq;
    float presetFadeGain = 1.0f;
    int lastSeenCrossfadeCount = 0;
    juce::AudioBuffer<float> lastOutputSnapshot;
    std::atomic<float> inputPeakLevel { 0.0f }, outputPeakLevel { 0.0f }; std::atomic<float> audioThreadLoad { 0.0f };
    std::atomic<bool> overloadWarning { false };
    int consecutiveOverloads = 0, overloadCooldownBlocks = 0;
    ChromaticTunerEngine tunerEngine;
    MasterTempoEngine tempoEngine;
    MidiOutputMerger* midiOutPtr = nullptr;
    std::vector<int> mainInMap, mainOutMap;
    int netVirtualInCh0 = -1, netVirtualOutCh0 = -1, netVirtualActiveCount = 2;
    int slaveReturnInCh0 = -1, slaveReturnInTotalCount = 0;
    int slaveReturnOutCh0 = -1, slaveReturnOutCount = 0;
    std::function<void (float* const* destPtrs, int numCh, int n)> onPullNetworkAudioIn;
    std::function<void (const float* const* srcPtrs, int numCh, int n)> onPushNetworkAudioOut;
    std::function<void (float* const* destPtrs, int totalCh, int n)> onPullSlaveReturnAudioIn;
    std::function<void (const float* const* srcPtrs, int numCh, int n)> onPushSlaveReturnAudioOut;
    RealtimeWorkerPool workerPool;

    explicit ParallelWaveProcessor (juce::AudioProcessorGraph& g)
        : AudioProcessor (BusesProperties().withInput ("In", juce::AudioChannelSet::discreteChannels (256), true)
                                           .withOutput ("Out", juce::AudioChannelSet::discreteChannels (256), true)), graph (g)
    {
        graph.setPlayHead (&tempoEngine);
    }

    const juce::String getName() const override { return "RigMatrixEngine"; }
    void prepareToPlay (double sr, int bs) override
    {
        const juce::ScopedLock sl (graph.getCallbackLock());
        setRateAndBufferSizeDetails (sr, bs);
        int maxSamples = std::max (4096, bs * 2);
        int dynCh = std::max ({ 32, (int) mainInMap.size(), (int) mainOutMap.size(), getTotalNumInputChannels(), getTotalNumOutputChannels() });
        hwInputCache.setSize       (dynCh, maxSamples, false, true, true);
        hwSendAccum.setSize        (dynCh, maxSamples, false, true, true);
        tunerMixBuf.setSize        (1,     maxSamples, false, true, true);
        lastOutputSnapshot.setSize (dynCh, maxSamples, false, true, true);
        netOutScratch.setSize      (32,    maxSamples, false, true, true);
        slaveRetOutScratch.setSize (8,     maxSamples, false, true, true);
        lastOutputSnapshot.clear();
        tunerEngine.prepare (sr);
        tempoEngine.prepare (sr);
        globalOutputEq.prepare (sr, dynCh);
        graph.setPlayHead (&tempoEngine);
        graph.releaseResources();
        graph.setPlayConfigDetails (std::max (1, (int) mainInMap.size()), std::max (1, (int) mainOutMap.size()), sr, bs);
        for (auto* n : graph.getNodes()) {
            auto* p = n->getProcessor();
            p->releaseResources();
            p->setRateAndBufferSizeDetails (sr, bs);
            p->prepareToPlay (sr, bs);
        }
        graph.prepareToPlay (sr, bs);
        rebuildSchedule();
    }
    void releaseResources() override { graph.releaseResources(); }
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }

    /**
     * @brief Compiles the AudioProcessorGraph into levelized parallel execution waves
     *        (Kahn topological sort), pre-allocating node, spillover, and PDC delay buffers.
     *
     * Key rules:
     * - Filters nodes to the active preset (ownerPreset == activePresetFilter), I/O nodes,
     *   and global Rig blocks (globalSpilloverId > 0). Retired pool nodes (-999) are skipped.
     * - Feedback/UltraFeedback Return ports are broken out as 1-block delayed routes so cycles
     *   remain legal inside an acyclic wave schedule.
     * - PDC delay rings are allocated strictly when pdcEnabled is true (default false live).
     */
    void rebuildSchedule()
    {
        const juce::ScopedLock sl (graph.getCallbackLock());
        scheduledWaves.clear(); outputRoutes.clear(); delayedFeedbackRoutes.clear(); feedbackNodes.clear(); nodeBuffers.clear(); spillBuffers.clear(); inputNodeID = {}; outputNodeID = {};
        int bs = (getBlockSize() > 0) ? getBlockSize() : 512;
        int allocSamples = std::max (4096, bs * 2);
        auto isNodeActiveInCurrentPreset = [this](juce::AudioProcessorGraph::Node* n) -> bool {
            if (n == nullptr) return false;
            if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr) return true;
            if ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0) return true;
            int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
            return (ownerP < 0 || ownerP == activePresetFilter);
        };

        std::map<juce::uint32, int> inDegree, depth;
        for (auto* n : graph.getNodes()) {
            if (!isNodeActiveInCurrentPreset (n)) continue;
            auto* proc = n->getProcessor();
            proc->setPlayHead (&tempoEngine);
            inDegree[n->nodeID.uid] = 0; depth[n->nodeID.uid] = 0;
            int maxCh = std::max ({ 8, proc->getTotalNumInputChannels(), proc->getTotalNumOutputChannels() });
            nodeBuffers[n->nodeID.uid].setSize (maxCh, allocSamples);
            spillBuffers[n->nodeID.uid].setSize (maxCh, allocSamples);
            if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (proc)) {
                if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode)  inputNodeID = n->nodeID;
                if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode) outputNodeID = n->nodeID;
            }
            if (auto* fb = dynamic_cast<FeedbackProcessor*> (proc))
                feedbackNodes.push_back ({ n, fb, nullptr, &nodeBuffers[n->nodeID.uid] });
            else if (auto* ufb = dynamic_cast<UltraFeedbackProcessor*> (proc))
                feedbackNodes.push_back ({ n, nullptr, ufb, &nodeBuffers[n->nodeID.uid] });
        }
        auto isDelayedFbReturn = [this](const juce::AudioProcessorGraph::Connection& c) -> bool {
            if (auto* dstNode = graph.getNodeForId (c.destination.nodeID)) {
                if (auto* fb = dynamic_cast<FeedbackProcessor*> (dstNode->getProcessor()))
                    return c.destination.channelIndex >= (fb->isStereo ? 2 : 1);
                if (auto* ufb = dynamic_cast<UltraFeedbackProcessor*> (dstNode->getProcessor()))
                    return c.destination.channelIndex >= (ufb->isStereo ? 2 : 1);
            }
            return false;
        };
        std::vector<juce::AudioProcessorGraph::Connection> allConns;
        for (const auto& c : graph.getConnections()) {
            auto* sN = graph.getNodeForId (c.source.nodeID);
            auto* dN = graph.getNodeForId (c.destination.nodeID);
            if (isNodeActiveInCurrentPreset (sN) && isNodeActiveInCurrentPreset (dN))
                allConns.push_back (c);
        }
        for (auto& c : allConns)
            if (!isDelayedFbReturn (c))
                inDegree[c.destination.nodeID.uid]++;

        std::vector<juce::AudioProcessorGraph::Node*> q;
        for (auto* n : graph.getNodes()) {
            if (!isNodeActiveInCurrentPreset (n)) continue;
            if (inDegree[n->nodeID.uid] == 0) q.push_back (n);
            if (auto* fx = dynamic_cast<FxLoopProcessor*> (n->getProcessor())) { fx->hwInputBuffer = &hwInputCache; fx->hwSendBuffer = &hwSendAccum; fx->hwSendLock = &hwSendLock; fx->hwInMap = &mainInMap; fx->hwOutMap = &mainOutMap; }
        }
        for (size_t i = 0; i < q.size(); ++i) {
            auto* cur = q[i];
            if (cur->nodeID != inputNodeID && cur->nodeID != outputNodeID) {
                int d = depth[cur->nodeID.uid];
                if ((int) scheduledWaves.size() <= d) scheduledWaves.resize ((size_t) d + 1);
                ScheduledNode sn;
                sn.node = cur;
                sn.uid  = cur->nodeID.uid;
                sn.proc = cur->getProcessor();
                sn.isABBox = (dynamic_cast<ABBoxProcessor*> (sn.proc) != nullptr);
                sn.isMatrixMixer = (dynamic_cast<MatrixMixerProcessor*> (sn.proc) != nullptr);
                sn.syncedBypass = dynamic_cast<SyncedBypassProcessor*> (sn.proc);
                sn.isLooper6 = (sn.syncedBypass != nullptr);
                sn.isThirdParty = (dynamic_cast<juce::AudioPluginInstance*> (sn.proc) != nullptr);
                sn.buf  = &nodeBuffers[cur->nodeID.uid];
                sn.spillBuf = &spillBuffers[cur->nodeID.uid];
                sn.spilloverEnabled = (bool) cur->properties.getWithDefault ("spillover", false);
                auto& flagAtom = spillBypassFlags[sn.uid];
                flagAtom.store ((bool) cur->properties.getWithDefault ("spillBypassed", false), std::memory_order_relaxed);
                sn.spillBypAtomic = &flagAtom;
                sn.silentSamples = 0;
                sn.silenceThresholdSamples = juce::roundToInt (((getSampleRate() > 8000.0) ? getSampleRate() : 48000.0) * 0.5);
                sn.numOutCh = std::max (1, std::max (sn.proc->getTotalNumInputChannels(), sn.proc->getTotalNumOutputChannels()));
                for (auto& c : allConns) {
                    if (c.destination.nodeID == cur->nodeID && c.source.channelIndex >= 0 && c.destination.channelIndex >= 0) {
                        if (isDelayedFbReturn (c))
                            delayedFeedbackRoutes.push_back ({ &nodeBuffers[c.source.nodeID.uid], c.source.channelIndex, &nodeBuffers[cur->nodeID.uid], c.destination.channelIndex });
                        else
                            sn.inputs.push_back ({ &nodeBuffers[c.source.nodeID.uid], c.source.channelIndex, c.destination.channelIndex });
                    }
                }
                scheduledWaves[(size_t) d].push_back (std::move (sn));
            }
            for (auto& c : allConns) if (c.source.nodeID == cur->nodeID && !isDelayedFbReturn (c)) {
                depth[c.destination.nodeID.uid] = std::max (depth[c.destination.nodeID.uid], depth[cur->nodeID.uid] + 1);
                if (--inDegree[c.destination.nodeID.uid] == 0) if (auto* nxt = graph.getNodeForId (c.destination.nodeID)) q.push_back (nxt);
            }
        }
        if (outputNodeID.uid != 0)
            for (auto& c : allConns)
                if (c.destination.nodeID == outputNodeID)
                    outputRoutes.push_back ({ &nodeBuffers[c.source.nodeID.uid], c.source.channelIndex, c.destination.channelIndex });

        // Parallel-path PDC (Plugin Delay Compensation): compute cumulative arrival/exit latency
        // per node, then insert matching sample delays on shorter parallel branches.
        bool usePdc = pdcEnabled.load (std::memory_order_relaxed);
        std::map<juce::uint32, int> nodeOwnLat, nodeArrivalLat, nodeExitLat;
        for (auto* n : graph.getNodes()) {
            if (!isNodeActiveInCurrentPreset (n)) continue;
            int lat = (!usePdc || n->nodeID == inputNodeID || n->nodeID == outputNodeID) ? 0 : std::max (0, n->getProcessor()->getLatencySamples());
            nodeOwnLat[n->nodeID.uid] = lat;
            nodeArrivalLat[n->nodeID.uid] = 0;
            nodeExitLat[n->nodeID.uid] = lat;
        }
        for (auto& wave : scheduledWaves) {
            for (auto& sn : wave) {
                int maxInLat = 0;
                for (const auto& c : allConns)
                    if (c.destination.nodeID == sn.node->nodeID && !isDelayedFbReturn (c))
                        maxInLat = std::max (maxInLat, nodeExitLat[c.source.nodeID.uid]);
                nodeArrivalLat[sn.uid] = maxInLat;
                nodeExitLat[sn.uid] = maxInLat + nodeOwnLat[sn.uid];

                size_t rIdx = 0;
                for (const auto& c : allConns) {
                    if (c.destination.nodeID == sn.node->nodeID && c.source.channelIndex >= 0 && c.destination.channelIndex >= 0 && !isDelayedFbReturn (c)) {
                        if (rIdx < sn.inputs.size()) {
                            int comp = std::max (0, maxInLat - nodeExitLat[c.source.nodeID.uid]);
                            sn.inputs[rIdx].delaySamples = comp;
                            if (comp > 0)
                                sn.inputs[rIdx].delayRing.assign ((size_t) (comp + allocSamples), 0.0f);
                            ++rIdx;
                        }
                    }
                }
            }
        }
        int totalOutLat = 0;
        if (outputNodeID.uid != 0) {
            for (const auto& c : allConns)
                if (c.destination.nodeID == outputNodeID)
                    totalOutLat = std::max (totalOutLat, nodeExitLat[c.source.nodeID.uid]);
            size_t outIdx = 0;
            for (const auto& c : allConns) {
                if (c.destination.nodeID == outputNodeID && outIdx < outputRoutes.size()) {
                    int comp = std::max (0, totalOutLat - nodeExitLat[c.source.nodeID.uid]);
                    outputRoutes[outIdx].delaySamples = comp;
                    if (comp > 0)
                        outputRoutes[outIdx].delayRing.assign ((size_t) (comp + allocSamples), 0.0f);
                    ++outIdx;
                }
            }
        }
        setLatencySamples (totalOutLat);
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        int numSamples = buffer.getNumSamples();
        if (numSamples <= 0) return;

        if (overloadCooldownBlocks > 0) {
            --overloadCooldownBlocks;
            buffer.clear();
            lastOutputSnapshot.clear();
            return;
        }

        // Non-blocking lock: if the UI thread is rebuilding the schedule, smoothly decay the
        // previous audio block snapshot instead of stalling the real-time callback.
        const juce::ScopedTryLock tryLock (graph.getCallbackLock());
        if (!tryLock.isLocked()) {
            int nCh = std::min (buffer.getNumChannels(), lastOutputSnapshot.getNumChannels());
            int nSm = std::min (numSamples, lastOutputSnapshot.getNumSamples());
            for (int ch = 0; ch < nCh; ++ch)
                buffer.copyFrom (ch, 0, lastOutputSnapshot, ch, 0, nSm);
            buffer.applyGain (0.85f);
            lastOutputSnapshot.applyGain (0.85f);
            return;
        }

        const auto blockStartTicks = juce::Time::getHighResolutionTicks();
        int nWorkers = workerPool.getWorkerCount();
        for (int w = 0; w < nWorkers; ++w)
            workerPool.workerAccumTicks[(size_t) w].store (0, std::memory_order_relaxed);

        // Step 1: Advance the master BPM/PPQ clock and emit 24-PPQN MIDI Clock pulses if enabled.
        //         FAMC clock output can be paused separately during SysEx transfers.
        int clockTicks = tempoEngine.advanceBlock (numSamples);
        if (clockTicks > 0 && midiOutPtr != nullptr) {
            auto clkMsg = juce::MidiMessage::midiClock();
            for (int t = 0; t < std::min (clockTicks, 8); ++t) {
                midiOutPtr->sendMessage (clkMsg);
                if (midiOutPtr->famcOutput != nullptr && !pauseFamcClock.load (std::memory_order_relaxed))
                    midiOutPtr->sendFamcMessage (clkMsg);
            }
        }
        int cacheCh = std::min (buffer.getNumChannels(), hwInputCache.getNumChannels());
        int cacheSamples = std::min (numSamples, hwInputCache.getNumSamples());
        hwInputCache.clear (0, cacheSamples);
        hwSendAccum.clear  (0, cacheSamples);
        for (int ch = 0; ch < cacheCh; ++ch)
            hwInputCache.copyFrom (ch, 0, buffer, ch, 0, cacheSamples);

        // Step 2: Feed a mono sum of raw physical inputs into the chromatic tuner ring buffer
        //         (pre-gain, pre-FX) so tuning works accurately even when the output is muted.
        if (tunerMixBuf.getNumSamples() >= cacheSamples) {
            tunerMixBuf.clear (0, cacheSamples);
            for (int ch = 0; ch < cacheCh; ++ch)
                tunerMixBuf.addFrom (0, 0, hwInputCache, ch, 0, cacheSamples);
            tunerEngine.pushSamples (tunerMixBuf.getReadPointer (0), cacheSamples);
        }

        float inDb  = inputGainDb.load (std::memory_order_relaxed);
        float inG   = (inDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (inDb);
        float outDb = outputGainDb.load (std::memory_order_relaxed);
        float outG  = (outDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (outDb);

        if (std::abs (inG - 1.0f) > 1e-4f)
            buffer.applyGain (inG);

        float inPk = 0.0f;
        for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
            inPk = std::max (inPk, buffer.getMagnitude (ch, 0, numSamples));
        inputPeakLevel.store (std::max (inPk, inputPeakLevel.load (std::memory_order_relaxed) * 0.88f), std::memory_order_relaxed);

        auto measureOut = [&]() {
            float outPk = 0.0f;
            for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
                outPk = std::max (outPk, buffer.getMagnitude (ch, 0, numSamples));
            outputPeakLevel.store (std::max (outPk, outputPeakLevel.load (std::memory_order_relaxed) * 0.88f), std::memory_order_relaxed);
        };

        auto applyPresetFade = [&](juce::AudioBuffer<float>& buf) {
            int n = buf.getNumSamples();
            int trig = crossfadeTriggerCount.load (std::memory_order_acquire);
            if (trig != lastSeenCrossfadeCount) {
                lastSeenCrossfadeCount = trig;
                presetFadeGain = 0.0f;
            }
            float target = tunerMuteActive.load (std::memory_order_relaxed) ? 0.0f : 1.0f;
            if (std::abs (presetFadeGain - target) < 1e-5f) {
                presetFadeGain = target;
                if (target == 0.0f) buf.clear();
            } else {
                float stepPerSample = (target > presetFadeGain ? 1.0f : -1.0f) * (1.0f / std::max (1.0f, (float) (getSampleRate() * 0.0015)));
                for (int ch = 0; ch < buf.getNumChannels(); ++ch) {
                    auto* ptr = buf.getWritePointer (ch);
                    float g = presetFadeGain;
                    for (int s = 0; s < n; ++s) {
                        g = juce::jlimit (0.0f, 1.0f, g + stepPerSample);
                        ptr[s] *= g;
                    }
                }
                presetFadeGain = juce::jlimit (0.0f, 1.0f, presetFadeGain + stepPerSample * (float) n);
            }
        };

        for (auto& kv : nodeBuffers)
            kv.second.clear (0, std::min (numSamples, kv.second.getNumSamples()));

        if (inputNodeID.uid != 0) {
            auto& inBuf = nodeBuffers[inputNodeID.uid];
            int physLimit = std::min (buffer.getNumChannels(), inBuf.getNumChannels());
            if (netVirtualInCh0 >= 0) physLimit = std::min (physLimit, netVirtualInCh0);
            if (slaveReturnInCh0 >= 0) physLimit = std::min (physLimit, slaveReturnInCh0);
            for (int i = 0; i < physLimit; ++i)
                inBuf.copyFrom (i, 0, buffer, i, 0, numSamples);

            int nNetCh = juce::jlimit (2, 32, netVirtualActiveCount);
            if (netVirtualInCh0 >= 0 && netVirtualInCh0 + nNetCh <= inBuf.getNumChannels() && onPullNetworkAudioIn) {
                float* dests[32] {};
                for (int c = 0; c < nNetCh; ++c) dests[c] = inBuf.getWritePointer (netVirtualInCh0 + c);
                onPullNetworkAudioIn (dests, nNetCh, numSamples);
            }
            if (slaveReturnInCh0 >= 0 && slaveReturnInTotalCount > 0 && slaveReturnInCh0 + slaveReturnInTotalCount <= inBuf.getNumChannels() && onPullSlaveReturnAudioIn) {
                float* retDests[64] {};
                int cap = std::min (64, slaveReturnInTotalCount);
                for (int c = 0; c < cap; ++c) retDests[c] = inBuf.getWritePointer (slaveReturnInCh0 + c);
                onPullSlaveReturnAudioIn (retDests, cap, numSamples);
            }
        }

        for (auto& wave : scheduledWaves) {
            if (wave.empty()) continue;
            for (auto& sn : wave) {
                if (sn.buf == nullptr || sn.buf->getNumSamples() < numSamples) continue;
                for (auto& r : sn.inputs) {
                    if (r.srcBuf == nullptr || r.srcCh < 0 || r.srcCh >= r.srcBuf->getNumChannels() || r.srcBuf->getNumSamples() < numSamples
                        || r.dstCh < 0 || r.dstCh >= sn.buf->getNumChannels())
                        continue;
                    if (r.delaySamples <= 0 || r.delayRing.empty()) {
                        sn.buf->addFrom (r.dstCh, 0, *r.srcBuf, r.srcCh, 0, numSamples);
                    } else {
                        const float* src = r.srcBuf->getReadPointer (r.srcCh);
                        float* dst = sn.buf->getWritePointer (r.dstCh);
                        int ringSz = (int) r.delayRing.size();
                        int wp = r.ringWritePos;
                        for (int s = 0; s < numSamples; ++s) {
                            r.delayRing[(size_t) wp] = src[s];
                            int rp = wp - r.delaySamples;
                            if (rp < 0) rp += ringSz;
                            dst[s] += r.delayRing[(size_t) rp];
                            if (++wp >= ringSz) wp = 0;
                        }
                        r.ringWritePos = wp;
                    }
                }
            }

            auto runNode = [&](int idx) {
                auto& sn = wave[(size_t) idx];
                if (sn.node == nullptr || sn.proc == nullptr || sn.buf == nullptr || sn.buf->getNumSamples() < numSamples)
                    return;
                int chToUse = std::min (sn.numOutCh, sn.buf->getNumChannels());
                if (chToUse <= 0) return;

                bool spillByp = (sn.spillBypAtomic != nullptr) ? sn.spillBypAtomic->load (std::memory_order_relaxed) : false;
                // Global SyncedBypassProcessor blocks (LOOPER6) MUST NEVER enter spillover sleep:
                // they handle bypass via an internal 5 ms mute while keeping clocks/loops advancing.
                bool isSpilling = (sn.spilloverEnabled && spillByp && !sn.isLooper6);
                if (isSpilling && sn.spillBuf != nullptr && sn.spillBuf->getNumSamples() >= numSamples) {
                    if (sn.silentSamples >= sn.silenceThresholdSamples) {
                        // CPU sleep: spillover tail stayed below -90 dBFS (0.0000316f) for >500 ms.
                    } else {
                        for (int c = 0; c < chToUse; ++c)
                            sn.spillBuf->copyFrom (c, 0, *sn.buf, c, 0, numSamples);
                        sn.buf->clear (0, numSamples);
                        juce::AudioBuffer<float> view (sn.buf->getArrayOfWritePointers(), chToUse, numSamples);
                        juce::MidiBuffer emptyMidi;
                        sn.proc->processBlock (view, emptyMidi);
                        float tailPk = 0.0f;
                        for (int c = 0; c < chToUse; ++c)
                            tailPk = std::max (tailPk, view.getMagnitude (c, 0, numSamples));
                        if (tailPk < 0.0000316f) // -90 dBFS
                            sn.silentSamples += numSamples;
                        else
                            sn.silentSamples = 0;
                        for (int c = 0; c < chToUse; ++c)
                            sn.buf->addFrom (c, 0, *sn.spillBuf, c, 0, numSamples);
                    }
                } else if (!sn.node->isBypassed() || sn.isABBox || sn.isMatrixMixer || sn.isLooper6) {
                    if (sn.isABBox) {
                        bool isA = sn.node->isBypassed() || spillByp;
                        static_cast<ABBoxProcessor*> (sn.proc)->routeToA.store (isA, std::memory_order_relaxed);
                    } else if (sn.isMatrixMixer) {
                        bool isOff = sn.node->isBypassed() || spillByp;
                        static_cast<MatrixMixerProcessor*> (sn.proc)->isGlobalBypassed.store (isOff, std::memory_order_relaxed);
                    } else if (sn.isLooper6 && sn.syncedBypass != nullptr) {
                        bool isOff = sn.node->isBypassed() || spillByp;
                        sn.syncedBypass->isGlobalBypassed.store (isOff, std::memory_order_relaxed);
                    }
                    sn.silentSamples = 0;
                    juce::AudioBuffer<float> view (sn.buf->getArrayOfWritePointers(), chToUse, numSamples);
                    juce::MidiBuffer emptyMidi;
                    sn.proc->processBlock (view, emptyMidi);
                }
            };
            bool hasThirdPartyPlugin = false;
            for (const auto& sn : wave)
                if (sn.isThirdParty)
                    { hasThirdPartyPlugin = true; break; }

            // Third-party VST3/AU waves stay on the main audio thread to avoid plugin thread-safety
            // violations, and tiny buffers (<128 samples) avoid parallel dispatch overhead.
            if (multiCoreEnabled.load (std::memory_order_relaxed) && !hasThirdPartyPlugin && numSamples >= 128)
                workerPool.dispatchAndWait (runNode, (int) wave.size());
            else
                for (int idx = 0; idx < (int) wave.size(); ++idx) runNode (idx);
        }

        // Step 5: Deliver 1-block-delayed feedback return audio and refresh history buffers.
        for (const auto& fbR : delayedFeedbackRoutes) {
            if (fbR.srcBuf != nullptr && fbR.dstBuf != nullptr)
                fbR.dstBuf->addFrom (fbR.dstCh, 0, *fbR.srcBuf, fbR.srcCh, 0, numSamples);
        }

        for (auto& fbInfo : feedbackNodes) {
            if (fbInfo.node == nullptr || (fbInfo.fb == nullptr && fbInfo.ufb == nullptr) || fbInfo.buf == nullptr) continue;
            bool stMode = (fbInfo.fb != nullptr) ? fbInfo.fb->isStereo : fbInfo.ufb->isStereo;
            auto& hBuf  = (fbInfo.fb != nullptr) ? fbInfo.fb->historyBuf : fbInfo.ufb->historyBuf;
            int activeCh = stMode ? 2 : 1;
            int retOffset = stMode ? 2 : 1;
            if (fbInfo.node->isBypassed()) {
                hBuf.clear();
            } else {
                for (int ch = 0; ch < activeCh; ++ch) {
                    if (fbInfo.buf->getNumChannels() > ch + retOffset && hBuf.getNumSamples() >= numSamples)
                        hBuf.copyFrom (ch, 0, *fbInfo.buf, ch + retOffset, 0, numSamples);
                    else
                        hBuf.clear (ch, 0, std::min (numSamples, hBuf.getNumSamples()));
                }
            }
        }

        auto sumRouteWithPdc = [&](CopyRoute& r, juce::AudioBuffer<float>& targetBuf, int targetCh) {
            if (r.delaySamples <= 0 || r.delayRing.empty()) {
                targetBuf.addFrom (targetCh, 0, *r.srcBuf, r.srcCh, 0, numSamples);
            } else {
                const float* src = r.srcBuf->getReadPointer (r.srcCh);
                float* dst = targetBuf.getWritePointer (targetCh);
                int ringSz = (int) r.delayRing.size();
                int wp = r.ringWritePos;
                for (int s = 0; s < numSamples; ++s) {
                    r.delayRing[(size_t) wp] = src[s];
                    int rp = wp - r.delaySamples;
                    if (rp < 0) rp += ringSz;
                    dst[s] += r.delayRing[(size_t) rp];
                    if (++wp >= ringSz) wp = 0;
                }
                r.ringWritePos = wp;
            }
        };

        buffer.clear();
        int nNetOut = juce::jlimit (2, 32, netVirtualActiveCount);
        int nRetOut = juce::jlimit (0, 8, slaveReturnOutCount);
        bool hasMasterNetOut = (netVirtualOutCh0 >= 0 && netOutScratch.getNumChannels() >= nNetOut && netOutScratch.getNumSamples() >= numSamples);
        bool hasSlaveRetOut  = (slaveReturnOutCh0 >= 0 && nRetOut > 0 && slaveRetOutScratch.getNumChannels() >= nRetOut && slaveRetOutScratch.getNumSamples() >= numSamples);

        if (hasMasterNetOut || hasSlaveRetOut) {
            if (hasMasterNetOut) netOutScratch.clear (0, numSamples);
            if (hasSlaveRetOut)  slaveRetOutScratch.clear (0, numSamples);

            for (auto& r : outputRoutes) {
                if (r.srcBuf == nullptr || r.srcCh < 0 || r.srcCh >= r.srcBuf->getNumChannels() || r.srcBuf->getNumSamples() < numSamples)
                    continue;
                if (hasMasterNetOut && r.dstCh >= netVirtualOutCh0 && r.dstCh < netVirtualOutCh0 + nNetOut)
                    sumRouteWithPdc (r, netOutScratch, r.dstCh - netVirtualOutCh0);
                else if (hasSlaveRetOut && r.dstCh >= slaveReturnOutCh0 && r.dstCh < slaveReturnOutCh0 + nRetOut)
                    sumRouteWithPdc (r, slaveRetOutScratch, r.dstCh - slaveReturnOutCh0);
                else if (r.dstCh >= 0 && r.dstCh < buffer.getNumChannels())
                    sumRouteWithPdc (r, buffer, r.dstCh);
            }
            if (hasMasterNetOut) {
                float netPk = 0.0f;
                for (int c = 0; c < nNetOut; ++c)
                    netPk = std::max (netPk, netOutScratch.getMagnitude (c, 0, numSamples));
                outputPeakLevel.store (std::max (netPk, outputPeakLevel.load (std::memory_order_relaxed) * 0.88f), std::memory_order_relaxed);
                if (onPushNetworkAudioOut)
                    onPushNetworkAudioOut (netOutScratch.getArrayOfReadPointers(), nNetOut, numSamples);
            }
            if (hasSlaveRetOut && onPushSlaveReturnAudioOut)
                onPushSlaveReturnAudioOut (slaveRetOutScratch.getArrayOfReadPointers(), nRetOut, numSamples);
        } else {
            for (auto& r : outputRoutes) {
                if (r.srcBuf == nullptr || r.srcCh < 0 || r.srcCh >= r.srcBuf->getNumChannels() || r.srcBuf->getNumSamples() < numSamples)
                    continue;
                if (r.dstCh >= 0 && r.dstCh < buffer.getNumChannels())
                    sumRouteWithPdc (r, buffer, r.dstCh);
            }
        }
        for (int ch = 0; ch < std::min (buffer.getNumChannels(), hwSendAccum.getNumChannels()); ++ch)
            buffer.addFrom (ch, 0, hwSendAccum, ch, 0, cacheSamples);
        globalOutputEq.processAudio (buffer);
        if (std::abs (outG - 1.0f) > 1e-4f) buffer.applyGain (outG);
        applyPresetFade (buffer);
        int snapCh = std::min (buffer.getNumChannels(), lastOutputSnapshot.getNumChannels());
        int snapSm = std::min (numSamples, lastOutputSnapshot.getNumSamples());
        for (int ch = 0; ch < snapCh; ++ch)
            lastOutputSnapshot.copyFrom (ch, 0, buffer, ch, 0, snapSm);
        measureOut();

        double elapsedSec = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - blockStartTicks);
        double budgetSec  = (double) numSamples / std::max (8000.0, getSampleRate());
        float mainLoad = juce::jlimit (0.0f, 1.5f, (float) (elapsedSec / std::max (1e-6, budgetSec)));
        float prevMain = audioThreadLoad.load (std::memory_order_relaxed);
        audioThreadLoad.store (prevMain * 0.85f + mainLoad * 0.15f, std::memory_order_relaxed);

        for (int w = 0; w < nWorkers; ++w) {
            int64_t wTicks = workerPool.workerAccumTicks[(size_t) w].load (std::memory_order_relaxed);
            float wLoad = juce::jlimit (0.0f, 1.5f, (float) (juce::Time::highResolutionTicksToSeconds (wTicks) / std::max (1e-6, budgetSec)));
            float prevW = workerPool.workerLoads[(size_t) w].load (std::memory_order_relaxed);
            workerPool.workerLoads[(size_t) w].store (prevW * 0.85f + wLoad * 0.15f, std::memory_order_relaxed);
        }

        // Thermal/overload circuit breaker: after 16 consecutive overruns (>115% of buffer budget),
        // mute output for ~40 ms so the host recovers cleanly instead of howling or freezing.
        if (elapsedSec > budgetSec * 1.15) {
            if (++consecutiveOverloads >= 16) {
                consecutiveOverloads = 0;
                overloadCooldownBlocks = std::max (4, juce::roundToInt (0.04 / std::max (0.0005, budgetSec)));
                overloadWarning.store (true, std::memory_order_relaxed);
            }
        } else {
            consecutiveOverloads = 0;
            if (elapsedSec < budgetSec * 0.75)
                overloadWarning.store (false, std::memory_order_relaxed);
        }
    }

    /**
     * @brief Updates the per-node spillover bypass flag without mutating the map.
     * @note Uses find() under graph.getCallbackLock() rather than operator[] to avoid
     *       allocations or data races against rebuildSchedule().
     */
    void setNodeSpillBypassed (juce::uint32 uid, bool isSpillByp) noexcept
    {
        const juce::ScopedLock sl (graph.getCallbackLock());
        auto it = spillBypassFlags.find (uid);
        if (it != spillBypassFlags.end())
            it->second.store (isSpillByp, std::memory_order_relaxed);
    }

    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock&) override {}
    void setStateInformation (const void*, int) override {}
private:
    struct CopyRoute { juce::AudioBuffer<float>* srcBuf = nullptr; int srcCh = 0, dstCh = 0; int delaySamples = 0; int ringWritePos = 0; std::vector<float> delayRing; };
    struct DelayedFbRoute { juce::AudioBuffer<float>* srcBuf = nullptr; int srcCh = 0; juce::AudioBuffer<float>* dstBuf = nullptr; int dstCh = 0; };
    struct FeedbackNodeRef { juce::AudioProcessorGraph::Node* node = nullptr; FeedbackProcessor* fb = nullptr; UltraFeedbackProcessor* ufb = nullptr; juce::AudioBuffer<float>* buf = nullptr; };
    struct ScheduledNode { juce::AudioProcessorGraph::Node::Ptr node; juce::uint32 uid = 0; juce::AudioProcessor* proc = nullptr; bool isABBox = false; bool isMatrixMixer = false; bool isLooper6 = false; SyncedBypassProcessor* syncedBypass = nullptr; bool isThirdParty = false; std::atomic<bool>* spillBypAtomic = nullptr; juce::AudioBuffer<float>* buf = nullptr; juce::AudioBuffer<float>* spillBuf = nullptr; int numOutCh = 2; bool spilloverEnabled = false; int silentSamples = 0; int silenceThresholdSamples = 24000; std::vector<CopyRoute> inputs; };
    std::map<juce::uint32, std::atomic<bool>> spillBypassFlags;
    std::vector<std::vector<ScheduledNode>> scheduledWaves;
    std::vector<CopyRoute> outputRoutes;
    std::vector<DelayedFbRoute> delayedFeedbackRoutes;
    std::vector<FeedbackNodeRef> feedbackNodes;
    std::map<juce::uint32, juce::AudioBuffer<float>> nodeBuffers, spillBuffers;
    juce::AudioProcessorGraph::NodeID inputNodeID, outputNodeID;
    juce::AudioBuffer<float> hwInputCache, hwSendAccum, tunerMixBuf, netOutScratch { 32, 4096 }, slaveRetOutScratch { 8, 4096 };
    juce::SpinLock hwSendLock;
};

/// @brief Persistence contract for subsystems contributing an XML child section to .rigmatrix.
struct IRigStateContributor { virtual ~IRigStateContributor() = default; virtual juce::String getStateKey() const = 0; virtual std::unique_ptr<juce::XmlElement> saveModuleState() const = 0; virtual void loadModuleState (const juce::XmlElement& xml) = 0; };
/// @brief Orchestrates schema-versioned XML save/load across all registered IRigStateContributors.
class RigStateRegistry
{
public:
    void registerModule (IRigStateContributor* m) { if (m != nullptr) modules.push_back (m); }
    std::unique_ptr<juce::XmlElement> saveAllToXml (const juce::String& rootTag) const {
        auto root = std::make_unique<juce::XmlElement> (rootTag);
        root->setAttribute ("appVersion", ProjectInfo::versionString);
        root->setAttribute ("schemaVersion", 3);
        for (auto* m : modules) if (auto sub = m->saveModuleState()) { sub->setTagName (m->getStateKey()); root->addChildElement (sub.release()); }
        return root;
    }
    void loadAllFromXml (const juce::XmlElement& root) { for (auto* m : modules) if (auto* sub = root.getChildByName (m->getStateKey())) m->loadModuleState (*sub); }
private:
    std::vector<IRigStateContributor*> modules;
};

