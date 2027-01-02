/**
 * @file TunerAndTempo.h
 * @brief Core timing & tuning primitives shared across the engine, built-in modules, and UI.
 *
 * Threading & RT Invariants:
 * - ChromaticTunerEngine: Audio Thread writes a lock-free 4096-sample ring buffer via
 *   release-ordered writePos; UI/timer thread runs YIN pitch detection (analyze()).
 * - MasterTempoEngine: Audio Thread calls advanceBlock() to integrate PPQ and emit 24-PPQN
 *   MIDI Clock counts; hosted plugins query getPosition() lock-free.
 * - SectionSyncBus: Pure atomic handshake coupling BackingTrackProcessor (Loop mode) and
 *   Looper6Processor so A/B/C/D switches commit at the exact same sample boundary.
 */

#pragma once
#include <JuceHeader.h>

/**
 * @brief Real-time chromatic pitch detector (note name, cents deviation, frequency Hz)
 *        feeding both the UI galvanometer and remote Fractal SysEx 0x0D tuner packets.
 */
class ChromaticTunerEngine
{
public:
    static constexpr int bufferSize = 4096;
    std::atomic<float> detectedHz { 0.0f };
    std::atomic<float> centsOffset { 0.0f };
    std::atomic<float> referenceA4Hz { 440.0f };
    std::atomic<int> midiNote { -1 };

    /// @brief Sets the analysis sample rate and resets the capture ring write cursor.
    void prepare (double sr) { sampleRate = (sr > 8000.0) ? sr : 48000.0; writePos.store (0); }

    /// @brief Audio-thread producer: copies mono pre-FX samples into the circular capture buffer.
    void pushSamples (const float* src, int numSamples)
    {
        if (src == nullptr || numSamples <= 0) return;
        int wp = writePos.load (std::memory_order_relaxed);
        for (int i = 0; i < numSamples; ++i) {
            ring[(size_t) wp] = src[i];
            wp = (wp + 1) & (bufferSize - 1);
        }
        writePos.store (wp, std::memory_order_release);
    }

    /**
     * @brief Runs simplified YIN pitch detection (CMNDF threshold 0.15, decimated by 4)
     *        over the latest 4096 samples with parabolic lag interpolation (35..1200 Hz).
     * @note Call from the Message/Timer thread — never inside processBlock().
     */
    void analyze()
    {
        int wp = writePos.load (std::memory_order_acquire);
        std::array<float, bufferSize> buf;
        float rms = 0.0f;
        for (int i = 0; i < bufferSize; ++i) {
            float s = ring[(size_t) ((wp + i) & (bufferSize - 1))];
            buf[(size_t) i] = s;
            rms += s * s;
        }
        rms = std::sqrt (rms / (float) bufferSize);
        if (rms < 0.0005f) { detectedHz.store (0.0f); midiNote.store (-1); return; }

        int half = bufferSize / 2;
        int minTau = std::max (20, (int) (sampleRate / 1200.0));
        int maxTau = std::min (half - 2, (int) (sampleRate / 35.0));
        std::array<float, bufferSize / 2> diff {};

        for (int tau = 1; tau < maxTau; ++tau) {
            float sum = 0.0f;
            for (int j = 0; j < half; j += 4) { float d = buf[(size_t) j] - buf[(size_t) (j + tau)]; sum += d * d; }
            diff[(size_t) tau] = sum;
        }
        // Step 2: Cumulative Mean Normalized Difference Function (CMNDF) suppresses octave errors.
        float runningSum = 0.0f;
        diff[0] = 1.0f;
        for (int tau = 1; tau < maxTau; ++tau) {
            runningSum += diff[(size_t) tau];
            diff[(size_t) tau] = (runningSum > 0.0f) ? (diff[(size_t) tau] * (float) tau / runningSum) : 1.0f;
        }

        int bestTau = -1;
        for (int tau = minTau; tau < maxTau; ++tau) {
            if (diff[(size_t) tau] < 0.15f) {
                while (tau + 1 < maxTau && diff[(size_t) (tau + 1)] < diff[(size_t) tau]) ++tau;
                bestTau = tau; break;
            }
        }
        if (bestTau <= 0) return;

        // Step 3: Parabolic interpolation around bestTau refines pitch resolution to sub-cent accuracy.
        float s0 = diff[(size_t) (bestTau - 1)], s1 = diff[(size_t) bestTau], s2 = diff[(size_t) (bestTau + 1)];
        float denom = 2.0f * (2.0f * s1 - s2 - s0);
        float betterTau = (float) bestTau + ((std::abs (denom) > 1e-6f) ? ((s2 - s0) / denom) : 0.0f);
        float freq = (float) (sampleRate / betterTau);
        float refA4 = juce::jlimit (400.0f, 480.0f, referenceA4Hz.load (std::memory_order_relaxed));
        float noteFloat = 69.0f + 12.0f * std::log2 (freq / refA4);
        int nearestNote = juce::roundToInt (noteFloat);
        detectedHz.store (freq);
        midiNote.store (nearestNote);
        centsOffset.store ((noteFloat - (float) nearestNote) * 100.0f);
    }

    /// @brief Converts a MIDI note number (0..127) to scientific pitch notation (e.g. "E2").
    static juce::String getNoteName (int noteNum)
    {
        if (noteNum < 0 || noteNum > 127) return "--";
        static const char* names[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
        return juce::String (names[noteNum % 12]) + juce::String ((noteNum / 12) - 1);
    }

private:
    double sampleRate = 48000.0;
    std::array<float, bufferSize> ring {};
    std::atomic<int> writePos { 0 };
};

/**
 * @brief Single source of truth for BPM (40..300), continuous PPQ position, and time signature
 *        (timeSigNum / 2^timeSigDen). Exposed to hosted VST3/AU plugins via AudioPlayHead.
 *
 * Priority order: Stage Network Master > BackingTrack (.mid / manual) > Standalone
 * (Scene BPM, Tap Tempo 2..5 taps w/ +-12% median filter, incoming 24 PPQN MIDI Clock).
 */
class MasterTempoEngine : public juce::AudioPlayHead
{
public:
    std::atomic<double> bpm { 120.0 };
    std::atomic<int> timeSigNum { 4 };
    std::atomic<int> timeSigDen { 2 }; // log2(den): 2=/4, 3=/8, etc.
    std::atomic<int> targetTaps { 4 };
    std::atomic<bool> isPlaying { true };
    std::atomic<bool> isDrivenByTrack { false };
    std::atomic<int64_t> sampleCount { 0 };
    std::atomic<double> ppqPosition { 0.0 };
    double sampleRate = 48000.0;

    void prepare (double sr) { sampleRate = (sr > 8000.0) ? sr : 48000.0; }

    std::atomic<bool> sendMidiClockOut { false };

    /**
     * @brief Advances sampleCount and (when not driven externally by BackingTrack) integrates
     *        ppqPosition by numSamples * (bpm / 60) / sampleRate.
     * @return Number of 24-PPQN MIDI Clock ticks crossed during this block (0 if disabled).
     */
    int advanceBlock (int numSamples)
    {
        double curBpm = juce::jlimit (40.0, 300.0, bpm.load (std::memory_order_relaxed));
        double beatsPerSample = (curBpm / 60.0) / sampleRate;
        double prevPpq = ppqPosition.load (std::memory_order_relaxed);
        double nextPpq = prevPpq + (double) numSamples * beatsPerSample;
        if (!isDrivenByTrack.load (std::memory_order_relaxed))
            ppqPosition.store (nextPpq, std::memory_order_relaxed);
        else
            nextPpq = ppqPosition.load (std::memory_order_relaxed);
        sampleCount.fetch_add (numSamples, std::memory_order_relaxed);

        if (!sendMidiClockOut.load (std::memory_order_relaxed))
            return 0;

        int prevTick = (int) std::floor (prevPpq * 24.0);
        int nextTick = (int) std::floor (nextPpq * 24.0);
        return std::max (0, nextTick - prevTick);
    }

    /**
     * @brief Registers a user Tap Tempo press (2..5 taps, 180 ms debounce, 1500 ms timeout).
     *        Rejects outliers beyond +-12% of the median interval and nudges PPQ to the next beat.
     */
    void triggerTap()
    {
        const juce::SpinLock::ScopedLockType sl (tapLock);
        constexpr double timeoutMs = 1500.0;
        double nowMs = juce::Time::getMillisecondCounterHiRes();
        lastUserTapMs = nowMs;

        if (lastTapMs <= 0.0 || (nowMs - lastTapMs) > timeoutMs) {
            rawIntervals.clear();
            tapCount = 1;
            lastTapMs = nowMs;
            return;
        }

        double dt = nowMs - lastTapMs;
        lastTapMs = nowMs;
        if (dt < 180.0) return;

        rawIntervals.push_back (dt);
        ++tapCount;

        int requiredTaps = juce::jlimit (2, 5, targetTaps.load (std::memory_order_relaxed));
        if (tapCount >= requiredTaps && !rawIntervals.empty()) {
            std::vector<double> sorted = rawIntervals;
            std::sort (sorted.begin(), sorted.end());
            double median = sorted[sorted.size() / 2];

            double sum = 0.0;
            int validCount = 0;
            for (double v : rawIntervals) {
                if (std::abs (v - median) <= 0.12 * median) {
                    sum += v;
                    ++validCount;
                }
            }
            double finalMs = (validCount > 0) ? (sum / (double) validCount) : median;
            bpm.store (juce::jlimit (40.0, 300.0, 60000.0 / finalMs), std::memory_order_relaxed);
            ppqPosition.store (std::floor (ppqPosition.load (std::memory_order_relaxed)) + 1.0, std::memory_order_relaxed);
        }
    }

    /// @brief Tracks incoming 24-PPQN MIDI Clock pulses using an exponential filter (yields to user taps for 1.5 s).
    void processMidiClockPulse()
    {
        double nowMs = juce::Time::getMillisecondCounterHiRes();
        if (lastClockMs > 0.0 && (nowMs - lastClockMs) < 500.0) {
            double instantBpm = 60000.0 / ((nowMs - lastClockMs) * 24.0);
            if (instantBpm >= 40.0 && instantBpm <= 300.0) {
                double cur = bpm.load (std::memory_order_relaxed);
                double next = cur * 0.85 + instantBpm * 0.15;
                if ((nowMs - lastUserTapMs) > 1500.0)
                    bpm.store (next, std::memory_order_relaxed);
            }
        }
        lastClockMs = nowMs;
    }

    /// @brief AudioPlayHead implementation read lock-free by hosted VST3/AU plugins.
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo info;
        info.setBpm (bpm.load (std::memory_order_relaxed));
        const int num = juce::jlimit (1, 32, timeSigNum.load (std::memory_order_relaxed));
        const int denLog2 = juce::jlimit (0, 4, timeSigDen.load (std::memory_order_relaxed));
        const int den = 1 << denLog2;
        info.setTimeSignature (TimeSignature { num, den });
        info.setIsPlaying (isPlaying.load (std::memory_order_relaxed));
        info.setTimeInSamples (sampleCount.load (std::memory_order_relaxed));
        info.setTimeInSeconds ((double) sampleCount.load (std::memory_order_relaxed) / sampleRate);
        double ppq = ppqPosition.load (std::memory_order_relaxed);
        info.setPpqPosition (ppq);
        const double barQuarters = (double) num * (4.0 / (double) den);
        info.setPpqPositionOfLastBarStart (std::floor (ppq / barQuarters) * barQuarters);
        return info;
    }

private:
    juce::SpinLock tapLock;
    double lastTapMs = 0.0, lastClockMs = 0.0, lastUserTapMs = 0.0;
    int tapCount = 0;
    std::vector<double> rawIntervals;
};

/**
 * @brief Lock-free shared bus coordinating sample-exact A/B/C/D section switches between
 *        BackingTrackProcessor (Loop mode) and Looper6Processor at loop boundaries.
 */
struct SectionSyncBus
{
    std::atomic<int>      activeSection        { 0 };   // 0=A, 1=B, 2=C, 3=D
    std::atomic<int>      pendingSection       { -1 };  // -1=none armed, 0..3=armed for end of loop
    std::atomic<uint32_t> sectionCommitSerial  { 0 };
    std::atomic<int>      commitSampleOffset   { 0 };
    std::atomic<bool>     backingLoopActive    { false };
    std::atomic<bool>     looperHasActiveLoop  { false };
    std::atomic<int64_t>  masterLoopLengthSamples { 0 };

    /// @brief Requests a switch to section 0..3 (A..D); commits immediately if no loop is active,
    ///        otherwise waits for the active loop boundary.
    void armSection (int sec) noexcept
    {
        if (sec < 0 || sec > 3) return;
        if (!backingLoopActive.load (std::memory_order_relaxed)
            && !looperHasActiveLoop.load (std::memory_order_relaxed))
        {
            commitNow (sec, 0);
            return;
        }
        pendingSection.store (sec, std::memory_order_release);
    }

    /// @brief Atomically commits section sec at sampleOffsetInBlock and increments sectionCommitSerial.
    void commitNow (int sec, int sampleOffsetInBlock) noexcept
    {
        if (sec < 0 || sec > 3) return;
        commitSampleOffset.store (sampleOffsetInBlock, std::memory_order_relaxed);
        activeSection.store (sec, std::memory_order_release);
        pendingSection.store (-1, std::memory_order_release);
        sectionCommitSerial.fetch_add (1, std::memory_order_acq_rel);
    }
};
