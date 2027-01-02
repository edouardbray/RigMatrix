/**
 * @file MatrixMixerModule.h
 * @brief Built-in 1..32-strip Mono/Stereo Matrix Mixer (up to 64 ch) with Reverse routing mode,
 *        dynamic connected-block naming/coloring, per-strip gain/pan/bypass, and crosspoint grid.
 *
 * Threading & RT Invariants:
 * - scratchOut is pre-allocated in prepareToPlay() (std::max(4096, maxSamples * 2)); processBlock()
 *   performs zero heap allocations and zero blocking locks.
 * - Reads all input channels before clearing/writing outputs to remain safe under JUCE in-place aliasing.
 * - Provides BipolarRotaryLookAndFeel (reused by LOOPER6 per-track Pan knobs).
 */

#pragma once
#include <JuceHeader.h>
#include <array>
#include <atomic>

/// @brief Lock-free 1..32 strip routing matrix processor with pre-allocated scratchOut buffer.
class MatrixMixerProcessor : public juce::AudioProcessor
{
public:
    static constexpr int maxStrips       = 32;
    static constexpr int maxChannels     = 64;
    static constexpr int paramsPerStrip  = 3 + maxStrips; // Level, Mute/Byp, Pan, 32 route toggles
    // Virtual MIDI Modifier parameter indices for per-crosspoint send trim/pan (avoids adding
    // 2,048 extra AudioParameters to scene XML snapshots while keeping all existing indices intact).
    static constexpr int sendGainBaseIdx = 10000;
    static constexpr int sendPanBaseIdx  = 12000;

    static int makeSendGainIdx (int inIdx, int outIdx) noexcept { return sendGainBaseIdx + inIdx * maxStrips + outIdx; }
    static int makeSendPanIdx  (int inIdx, int outIdx) noexcept { return sendPanBaseIdx  + inIdx * maxStrips + outIdx; }

    static bool decodeVirtualSendIdx (int paramIdx, bool& isPan, int& inIdx, int& outIdx) noexcept
    {
        if (paramIdx >= sendGainBaseIdx && paramIdx < sendGainBaseIdx + maxStrips * maxStrips) {
            int off = paramIdx - sendGainBaseIdx;
            isPan = false;
            inIdx = off / maxStrips;
            outIdx = off % maxStrips;
            return true;
        }
        if (paramIdx >= sendPanBaseIdx && paramIdx < sendPanBaseIdx + maxStrips * maxStrips) {
            int off = paramIdx - sendPanBaseIdx;
            isPan = true;
            inIdx = off / maxStrips;
            outIdx = off % maxStrips;
            return true;
        }
        return false;
    }

    static juce::NormalisableRange<float> sendGainRange() noexcept
    {
        return juce::NormalisableRange<float> (-60.0f, 12.0f, 0.1f, 2.2f);
    }

    void setVirtualParamNormalized (int paramIdx, float norm01) noexcept
    {
        bool isPan = false;
        int inIdx = 0, outIdx = 0;
        if (!decodeVirtualSendIdx (paramIdx, isPan, inIdx, outIdx)) return;
        const float n = juce::jlimit (0.0f, 1.0f, norm01);
        if (isPan) {
            sendPan[(size_t) inIdx][(size_t) outIdx].store (n * 2.0f - 1.0f, std::memory_order_relaxed);
        } else {
            const float db = sendGainRange().convertFrom0to1 (n);
            sendGainDb[(size_t) inIdx][(size_t) outIdx].store (db, std::memory_order_relaxed);
        }
    }

    float getVirtualParamNormalized (int paramIdx) const noexcept
    {
        bool isPan = false;
        int inIdx = 0, outIdx = 0;
        if (!decodeVirtualSendIdx (paramIdx, isPan, inIdx, outIdx)) return 0.0f;
        if (isPan)
            return juce::jlimit (0.0f, 1.0f, (sendPan[(size_t) inIdx][(size_t) outIdx].load (std::memory_order_relaxed) + 1.0f) * 0.5f);
        return sendGainRange().convertTo0to1 (sendGainDb[(size_t) inIdx][(size_t) outIdx].load (std::memory_order_relaxed));
    }

    static juce::String getVirtualParamText (int paramIdx, float norm01)
    {
        bool isPan = false;
        int inIdx = 0, outIdx = 0;
        if (!decodeVirtualSendIdx (paramIdx, isPan, inIdx, outIdx)) return {};
        const float n = juce::jlimit (0.0f, 1.0f, norm01);
        if (isPan) {
            int pct = juce::roundToInt (std::abs (n * 2.0f - 1.0f) * 100.0f);
            if (pct == 0) return "C";
            return (n < 0.5f ? "L" : "R") + juce::String (pct);
        }
        return juce::String (sendGainRange().convertFrom0to1 (n), 1) + " dB";
    }

    static float parseVirtualParamText (int paramIdx, const juce::String& txt, float fallback)
    {
        bool isPan = false;
        int inIdx = 0, outIdx = 0;
        if (!decodeVirtualSendIdx (paramIdx, isPan, inIdx, outIdx)) return fallback;
        auto clean = txt.trim().toUpperCase();
        if (clean.isEmpty()) return fallback;
        if (isPan) {
            if (clean == "C" || clean == "CENTER" || clean == "0") return 0.5f;
            float sign = clean.startsWithChar ('L') ? -1.0f : (clean.startsWithChar ('R') ? 1.0f : 0.0f);
            auto digits = clean.replaceCharacter (',', '.').retainCharacters ("-0123456789.");
            if (digits.isEmpty()) return fallback;
            float v = digits.getFloatValue();
            if (sign != 0.0f) v = sign * std::abs (v) * 0.01f;
            else if (std::abs (v) > 1.0f) v *= 0.01f;
            return juce::jlimit (0.0f, 1.0f, (v + 1.0f) * 0.5f);
        }
        auto digits = clean.replaceCharacter (',', '.').retainCharacters ("-0123456789.");
        if (digits.isEmpty()) return fallback;
        return sendGainRange().convertTo0to1 (juce::jlimit (-60.0f, 12.0f, digits.getFloatValue()));
    }

    juce::String getDisplayLabelForParam (int paramIdx) const
    {
        auto isDefaultName = [](const juce::String& s, int oneBasedIdx) -> bool {
            if (s.isEmpty()) return true;
            const juce::String num = juce::String (oneBasedIdx);
            return s == ("In " + num) || s == ("St In " + num)
                || s == ("Out " + num) || s == ("St Out " + num);
        };
        auto getSideName = [&](bool isInputSide, int idx) -> juce::String {
            const auto& arr = isInputSide ? resolvedInputNames : resolvedOutputNames;
            if (idx >= 0 && idx < arr.size() && !isDefaultName (arr[idx], idx + 1))
                return arr[idx];
            const bool isStripSide = isReverse ? !isInputSide : isInputSide;
            if (isStripSide) return "Strip " + juce::String (idx + 1);
            return (isReverse ? "In " : "Out ") + juce::String (idx + 1);
        };
        auto formatSend = [&](int inIdx, int outIdx, const char* suffix) -> juce::String {
            if (!isReverse)
                return getSideName (true, inIdx) + " -> " + getSideName (false, outIdx) + " " + suffix;
            return getSideName (false, outIdx) + " <- " + getSideName (true, inIdx) + " " + suffix;
        };

        bool isPan = false;
        int inIdx = 0, outIdx = 0;
        if (decodeVirtualSendIdx (paramIdx, isPan, inIdx, outIdx))
            return formatSend (inIdx, outIdx, isPan ? "Pan" : "Level");

        if (paramIdx >= 0 && paramIdx < maxStrips * paramsPerStrip) {
            const int sIdx = paramIdx / paramsPerStrip;
            const int sub  = paramIdx % paramsPerStrip;
            const bool stripIsInput = !isReverse;
            if (sub == 0) return getSideName (stripIsInput, sIdx) + " Level";
            if (sub == 1) return getSideName (stripIsInput, sIdx) + " Byp";
            if (sub == 2) return getSideName (stripIsInput, sIdx) + " Pan";
            const int dstIdx = sub - 3;
            return formatSend (sIdx, dstIdx, "Byp");
        }
        return {};
    }

    bool isStereo  = false;
    bool isReverse = false;
    juce::String userLabel;
    std::atomic<int> activeInputs  { 4 };
    std::atomic<int> activeOutputs { 2 };
    std::atomic<bool> isGlobalBypassed { false };

    int getMaxStrips() const noexcept { return maxStrips; }
    int getChannelsPerStrip() const noexcept { return isStereo ? 2 : 1; }
    int getTotalPhysicalInputs() const noexcept  { return activeInputs.load()  * getChannelsPerStrip(); }
    int getTotalPhysicalOutputs() const noexcept { return activeOutputs.load() * getChannelsPerStrip(); }

    std::array<juce::AudioParameterFloat*, maxStrips> stripGainParams {};
    std::array<juce::AudioParameterFloat*, maxStrips> stripPanParams {};
    std::array<juce::AudioParameterBool*,  maxStrips> stripBypassParams {};
    std::array<std::array<juce::AudioParameterBool*, maxStrips>, maxStrips> routeParams {};
    // Lock-free per-crosspoint send trim (dB) and stereo balance/pan, saved via "MXS2" state block
    // to avoid adding 2,048 extra AudioParameters to MIDI Learn and scene parameter dumps.
    std::array<std::array<std::atomic<float>, maxStrips>, maxStrips> sendGainDb {};
    std::array<std::array<std::atomic<float>, maxStrips>, maxStrips> sendPan {};
    std::array<std::array<std::atomic<bool>, maxStrips>, maxStrips>  sendClipFlags {};
    std::array<std::atomic<float>, maxStrips> stripPeakLevelsL {};
    std::array<std::atomic<float>, maxStrips> stripPeakLevelsR {};

juce::StringArray resolvedInputNames;
juce::StringArray resolvedOutputNames;
std::array<juce::uint32, maxStrips> resolvedInputColours {};
std::array<juce::uint32, maxStrips> resolvedOutputColours {};
std::function<void()> onPortsCountChanged;

explicit MatrixMixerProcessor (bool stereoMode = false, bool reverseMode = false)
    : AudioProcessor (BusesProperties()
        .withInput  ("In",  juce::AudioChannelSet::discreteChannels (maxChannels), true)
        .withOutput ("Out", juce::AudioChannelSet::discreteChannels (maxChannels), true)),
      isStereo (stereoMode), isReverse (reverseMode)
{
    resolvedInputColours.fill (0);
    resolvedOutputColours.fill (0);
    for (int i = 0; i < maxStrips; ++i) {
        stripPeakLevelsL[(size_t) i].store (0.0f, std::memory_order_relaxed);
        stripPeakLevelsR[(size_t) i].store (0.0f, std::memory_order_relaxed);
        resolvedInputNames.add  ((isStereo ? "St In " : "In ") + juce::String (i + 1));
        resolvedOutputNames.add ((isStereo ? "St Out " : "Out ") + juce::String (i + 1));

            auto* gParam = new juce::AudioParameterFloat (
                juce::ParameterID { "mx_strip_gain_" + juce::String (i + 1), 1 },
                "Strip " + juce::String (i + 1) + " Level",
                juce::NormalisableRange<float> (-60.0f, 12.0f, 0.1f, 2.2f), 0.0f);
            addParameter (gParam);
            stripGainParams[(size_t) i] = gParam;

            auto* bParam = new juce::AudioParameterBool (
                juce::ParameterID { "mx_strip_byp_" + juce::String (i + 1), 1 },
                "Strip " + juce::String (i + 1) + " Mute", false);
            addParameter (bParam);
            stripBypassParams[(size_t) i] = bParam;

            auto* pParam = new juce::AudioParameterFloat (
                juce::ParameterID { "mx_strip_pan_" + juce::String (i + 1), 1 },
                "Strip " + juce::String (i + 1) + " Pan",
                juce::NormalisableRange<float> (-1.0f, 1.0f, 0.01f), 0.0f);
            addParameter (pParam);
            stripPanParams[(size_t) i] = pParam;

            for (int o = 0; o < maxStrips; ++o) {
                bool defaultRouted = (i == o) || (i < 2 && o == i);
                auto* rParam = new juce::AudioParameterBool (
                    juce::ParameterID { "mx_rt_" + juce::String (i + 1) + "_" + juce::String (o + 1), 1 },
                    "In " + juce::String (i + 1) + " -> Out " + juce::String (o + 1),
                    defaultRouted);
                addParameter (rParam);
                routeParams[(size_t) i][(size_t) o] = rParam;
                sendGainDb[(size_t) i][(size_t) o].store (0.0f, std::memory_order_relaxed);
                sendPan[(size_t) i][(size_t) o].store (0.0f, std::memory_order_relaxed);
                sendClipFlags[(size_t) i][(size_t) o].store (false, std::memory_order_relaxed);
                smoothedSendGains[(size_t) i][(size_t) o] = defaultRouted ? 1.0f : 0.0f;
            }
        }
        smoothedGains.fill (1.0f);
    }

    const juce::String getName() const override
    {
        juce::String modeTag = (isStereo ? "Stereo Matrix" : "Mono Matrix") + juce::String (isReverse ? " [Rev]" : "");
        juce::String base = modeTag + " (" + juce::String (activeInputs.load()) + "x" + juce::String (activeOutputs.load()) + ")";
        return userLabel.isNotEmpty() ? (userLabel + " - " + base) : base;
    }

    void setChannelCounts (int newIn, int newOut)
    {
        int clampedIn  = juce::jlimit (1, maxStrips, newIn);
        int clampedOut = juce::jlimit (1, maxStrips, newOut);
        if (clampedIn == activeInputs.load() && clampedOut == activeOutputs.load()) return;

        activeInputs.store  (clampedIn,  std::memory_order_relaxed);
        activeOutputs.store (clampedOut, std::memory_order_relaxed);
        if (onPortsCountChanged)
            onPortsCountChanged();
    }

    void prepareToPlay (double sr, int maxSamples) override
    {
        sampleRateHz = (sr > 8000.0) ? sr : 48000.0;
        scratchOut.setSize (maxChannels, std::max (4096, maxSamples * 2), false, true, true);
        scratchOut.clear();
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        return layouts.getMainInputChannelSet().size() >= 1 && layouts.getMainOutputChannelSet().size() >= 1;
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        int numSamples = buffer.getNumSamples();
        int totalBufCh = buffer.getNumChannels();
        if (numSamples <= 0 || totalBufCh <= 0) return;

        int chPerStrip = getChannelsPerStrip();
        int nIn  = juce::jlimit (1, std::min (maxStrips, totalBufCh / chPerStrip), activeInputs.load (std::memory_order_relaxed));
        int nOut = juce::jlimit (1, std::min (maxStrips, totalBufCh / chPerStrip), activeOutputs.load (std::memory_order_relaxed));

        const int copyN = std::min (numSamples, scratchOut.getNumSamples());
        if (copyN <= 0) return;
        scratchOut.clear (0, copyN);

        const float smoothCoeff = (float) (1.0 - std::exp (-2.0 * juce::MathConstants<double>::pi * 35.0 / sampleRateHz));
        int blockN = std::min (4096, copyN);
        bool globalOff = isGlobalBypassed.load (std::memory_order_relaxed);

        if (!isReverse) {
            for (int i = 0; i < nIn; ++i) {
                int inCh0 = i * chPerStrip;
                float pkL = globalOff ? 0.0f : buffer.getMagnitude (inCh0, 0, numSamples);
                float pkR = (!globalOff && isStereo) ? buffer.getMagnitude (inCh0 + 1, 0, numSamples) : pkL;
                stripPeakLevelsL[(size_t) i].store (std::max (pkL, stripPeakLevelsL[(size_t) i].load (std::memory_order_relaxed) * 0.86f), std::memory_order_relaxed);
                stripPeakLevelsR[(size_t) i].store (std::max (pkR, stripPeakLevelsR[(size_t) i].load (std::memory_order_relaxed) * 0.86f), std::memory_order_relaxed);

                bool muted = globalOff || stripBypassParams[(size_t) i]->get();
                float db   = stripGainParams[(size_t) i]->get();
                float targetGain = (muted || db <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (db);

                float pan = isStereo ? juce::jlimit (-1.0f, 1.0f, stripPanParams[(size_t) i]->get()) : 0.0f;
                float panL = isStereo ? std::min (1.0f, 1.0f - pan) : 1.0f;
                float panR = isStereo ? std::min (1.0f, 1.0f + pan) : 1.0f;

                float g = smoothedGains[(size_t) i];
                if (targetGain == 0.0f && g < 1e-5f) { smoothedGains[(size_t) i] = 0.0f; continue; }

                float sliceL[4096], sliceR[4096];
                const float* srcL = buffer.getReadPointer (inCh0);
                const float* srcR = isStereo ? buffer.getReadPointer (inCh0 + 1) : nullptr;
                for (int s = 0; s < blockN; ++s) {
                    g += smoothCoeff * (targetGain - g);
                    sliceL[s] = srcL[s] * g * panL;
                    if (isStereo) sliceR[s] = srcR[s] * g * panR;
                }
                smoothedGains[(size_t) i] = g;

                for (int o = 0; o < nOut; ++o) {
                    if (!routeParams[(size_t) i][(size_t) o]->get()) {
                        smoothedSendGains[(size_t) i][(size_t) o] = 0.0f;
                        continue;
                    }
                    const float sDb = sendGainDb[(size_t) i][(size_t) o].load (std::memory_order_relaxed);
                    const float targetSg = (sDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (sDb);
                    const float sPan = isStereo ? juce::jlimit (-1.0f, 1.0f, sendPan[(size_t) i][(size_t) o].load (std::memory_order_relaxed)) : 0.0f;
                    const float sPanL = isStereo ? std::min (1.0f, 1.0f - sPan) : 1.0f;
                    const float sPanR = isStereo ? std::min (1.0f, 1.0f + sPan) : 1.0f;
                    float sg = smoothedSendGains[(size_t) i][(size_t) o];

                    int outCh0 = o * chPerStrip;
                    float* dstL = scratchOut.getWritePointer (outCh0);
                    float* dstR = isStereo ? scratchOut.getWritePointer (outCh0 + 1) : nullptr;
                    if (std::abs (targetSg - sg) < 1e-5f) {
                        sg = targetSg;
                        if (sg > 1e-5f) {
                            juce::FloatVectorOperations::addWithMultiply (dstL, sliceL, sg * sPanL, blockN);
                            if (isStereo)
                                juce::FloatVectorOperations::addWithMultiply (dstR, sliceR, sg * sPanR, blockN);
                        }
                    } else {
                        for (int s = 0; s < blockN; ++s) {
                            sg += smoothCoeff * (targetSg - sg);
                            dstL[s] += sliceL[s] * sg * sPanL;
                            if (isStereo) dstR[s] += sliceR[s] * sg * sPanR;
                        }
                    }
                    smoothedSendGains[(size_t) i][(size_t) o] = sg;
                    const float sendPk = std::max (pkL * g * panL * sg * sPanL,
                                                   isStereo ? (pkR * g * panR * sg * sPanR) : 0.0f);
                    if (sendPk > 1.0f)
                        sendClipFlags[(size_t) i][(size_t) o].store (true, std::memory_order_relaxed);
                }
            }
        } else {
            float inPkL[maxStrips] {}, inPkR[maxStrips] {};
            if (!globalOff) {
                for (int i = 0; i < nIn; ++i) {
                    const int inCh0 = i * chPerStrip;
                    inPkL[i] = buffer.getMagnitude (inCh0, 0, blockN);
                    inPkR[i] = isStereo ? buffer.getMagnitude (inCh0 + 1, 0, blockN) : inPkL[i];
                }
            }
            for (int o = 0; o < nOut; ++o) {
                int outCh0 = o * chPerStrip;
                float* dstL = scratchOut.getWritePointer (outCh0);
                float* dstR = isStereo ? scratchOut.getWritePointer (outCh0 + 1) : nullptr;

                for (int i = 0; i < nIn; ++i) {
                    if (!routeParams[(size_t) i][(size_t) o]->get()) {
                        smoothedSendGains[(size_t) i][(size_t) o] = 0.0f;
                        continue;
                    }
                    const float sDb = sendGainDb[(size_t) i][(size_t) o].load (std::memory_order_relaxed);
                    const float targetSg = (sDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (sDb);
                    const float sPan = isStereo ? juce::jlimit (-1.0f, 1.0f, sendPan[(size_t) i][(size_t) o].load (std::memory_order_relaxed)) : 0.0f;
                    const float sPanL = isStereo ? std::min (1.0f, 1.0f - sPan) : 1.0f;
                    const float sPanR = isStereo ? std::min (1.0f, 1.0f + sPan) : 1.0f;
                    float sg = smoothedSendGains[(size_t) i][(size_t) o];

                    int inCh0 = i * chPerStrip;
                    const float* srcL = buffer.getReadPointer (inCh0);
                    const float* srcR = isStereo ? buffer.getReadPointer (inCh0 + 1) : nullptr;
                    if (std::abs (targetSg - sg) < 1e-5f) {
                        sg = targetSg;
                        if (sg > 1e-5f) {
                            juce::FloatVectorOperations::addWithMultiply (dstL, srcL, sg * sPanL, blockN);
                            if (isStereo)
                                juce::FloatVectorOperations::addWithMultiply (dstR, srcR, sg * sPanR, blockN);
                        }
                    } else {
                        for (int s = 0; s < blockN; ++s) {
                            sg += smoothCoeff * (targetSg - sg);
                            dstL[s] += srcL[s] * sg * sPanL;
                            if (isStereo) dstR[s] += srcR[s] * sg * sPanR;
                        }
                    }
                    smoothedSendGains[(size_t) i][(size_t) o] = sg;
                    const float sendPk = std::max (inPkL[i] * sg * sPanL,
                                                   isStereo ? (inPkR[i] * sg * sPanR) : 0.0f);
                    if (sendPk > 1.0f)
                        sendClipFlags[(size_t) i][(size_t) o].store (true, std::memory_order_relaxed);
                }

                bool muted = globalOff || stripBypassParams[(size_t) o]->get();
                float db   = stripGainParams[(size_t) o]->get();
                float targetGain = (muted || db <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (db);
                float pan = isStereo ? juce::jlimit (-1.0f, 1.0f, stripPanParams[(size_t) o]->get()) : 0.0f;
                float panL = isStereo ? std::min (1.0f, 1.0f - pan) : 1.0f;
                float panR = isStereo ? std::min (1.0f, 1.0f + pan) : 1.0f;

                float g = smoothedGains[(size_t) o];
                for (int s = 0; s < blockN; ++s) {
                    g += smoothCoeff * (targetGain - g);
                    dstL[s] *= g * panL;
                    if (isStereo) dstR[s] *= g * panR;
                }
                smoothedGains[(size_t) o] = g;

                float pkL = scratchOut.getMagnitude (outCh0, 0, blockN);
                float pkR = isStereo ? scratchOut.getMagnitude (outCh0 + 1, 0, blockN) : pkL;
                stripPeakLevelsL[(size_t) o].store (std::max (pkL, stripPeakLevelsL[(size_t) o].load (std::memory_order_relaxed) * 0.86f), std::memory_order_relaxed);
                stripPeakLevelsR[(size_t) o].store (std::max (pkR, stripPeakLevelsR[(size_t) o].load (std::memory_order_relaxed) * 0.86f), std::memory_order_relaxed);
            }
        }

        int totalOutPhys = nOut * chPerStrip;
        for (int c = 0; c < totalOutPhys; ++c) {
            buffer.copyFrom (c, 0, scratchOut, c, 0, copyN);
            if (copyN < numSamples)
                buffer.clear (c, copyN, numSamples - copyN);
        }
        for (int c = totalOutPhys; c < totalBufCh; ++c)
            buffer.clear (c, 0, numSamples);
    }
    /// @brief Shared dark bipolar pan knob LookAndFeel (reused by MatrixMixer and LOOPER6).
    struct BipolarRotaryLookAndFeel : public juce::LookAndFeel_V4
    {
        void drawRotarySlider (juce::Graphics& g, int x, int y, int width, int height,
                               float sliderPos, float rotaryStartAngle, float rotaryEndAngle,
                               juce::Slider& slider) override
        {
            auto& defLnf = juce::LookAndFeel::getDefaultLookAndFeel();
            auto outline = slider.isColourSpecified (juce::Slider::rotarySliderOutlineColourId)
                               ? slider.findColour (juce::Slider::rotarySliderOutlineColourId)
                               : defLnf.findColour (juce::Slider::rotarySliderOutlineColourId);
            auto fill    = slider.isColourSpecified (juce::Slider::rotarySliderFillColourId)
                               ? slider.findColour (juce::Slider::rotarySliderFillColourId)
                               : defLnf.findColour (juce::Slider::rotarySliderFillColourId);
            auto thumb   = slider.isColourSpecified (juce::Slider::thumbColourId)
                               ? slider.findColour (juce::Slider::thumbColourId)
                               : defLnf.findColour (juce::Slider::thumbColourId);

            auto bounds  = juce::Rectangle<int> (x, y, width, height).toFloat().reduced (4.0f);
            auto radius  = std::min (bounds.getWidth(), bounds.getHeight()) * 0.5f;
            auto toAngle = rotaryStartAngle + sliderPos * (rotaryEndAngle - rotaryStartAngle);
            auto cAngle  = (rotaryStartAngle + rotaryEndAngle) * 0.5f;
            auto lineW   = std::min (8.0f, radius * 0.35f);
            auto arcR    = radius - lineW * 0.5f;
            auto centre  = bounds.getCentre();

            juce::Path backgroundArc;
            backgroundArc.addCentredArc (centre.x, centre.y, arcR, arcR, 0.0f, rotaryStartAngle, rotaryEndAngle, true);
            g.setColour (outline);
            g.strokePath (backgroundArc, juce::PathStrokeType (lineW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

            if (slider.isEnabled() && std::abs (toAngle - cAngle) > 0.01f) {
                juce::Path valueArc;
                valueArc.addCentredArc (centre.x, centre.y, arcR, arcR, 0.0f,
                                        std::min (cAngle, toAngle), std::max (cAngle, toAngle), true);
                g.setColour (fill);
                g.strokePath (valueArc, juce::PathStrokeType (lineW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }

            auto thumbWidth = lineW * 1.65f;
            juce::Point<float> thumbPoint (centre.x + arcR * std::cos (toAngle - juce::MathConstants<float>::halfPi),
                                           centre.y + arcR * std::sin (toAngle - juce::MathConstants<float>::halfPi));
            g.setColour (thumb);
            g.fillEllipse (juce::Rectangle<float> (thumbWidth, thumbWidth).withCentre (thumbPoint));
        }
    };

    /// @brief Compact unipolar rotary LookAndFeel matching BipolarRotaryLookAndFeel proportions at 22px.
    struct MiniGainRotaryLookAndFeel : public juce::LookAndFeel_V4
    {
        void drawRotarySlider (juce::Graphics& g, int x, int y, int width, int height,
                               float sliderPos, float rotaryStartAngle, float rotaryEndAngle,
                               juce::Slider& slider) override
        {
            auto& defLnf = juce::LookAndFeel::getDefaultLookAndFeel();
            auto outline = slider.isColourSpecified (juce::Slider::rotarySliderOutlineColourId)
                               ? slider.findColour (juce::Slider::rotarySliderOutlineColourId)
                               : defLnf.findColour (juce::Slider::rotarySliderOutlineColourId);
            auto fill    = slider.isColourSpecified (juce::Slider::rotarySliderFillColourId)
                               ? slider.findColour (juce::Slider::rotarySliderFillColourId)
                               : defLnf.findColour (juce::Slider::rotarySliderFillColourId);
            auto thumb   = slider.isColourSpecified (juce::Slider::thumbColourId)
                               ? slider.findColour (juce::Slider::thumbColourId)
                               : defLnf.findColour (juce::Slider::thumbColourId);

            auto bounds  = juce::Rectangle<int> (x, y, width, height).toFloat().reduced (2.5f);
            auto radius  = std::min (bounds.getWidth(), bounds.getHeight()) * 0.5f;
            auto toAngle = rotaryStartAngle + sliderPos * (rotaryEndAngle - rotaryStartAngle);
            auto lineW   = std::min (4.0f, std::max (2.2f, radius * 0.34f));
            auto arcR    = radius - lineW * 0.5f;
            auto centre  = bounds.getCentre();

            juce::Path backgroundArc;
            backgroundArc.addCentredArc (centre.x, centre.y, arcR, arcR, 0.0f, rotaryStartAngle, rotaryEndAngle, true);
            g.setColour (outline);
            g.strokePath (backgroundArc, juce::PathStrokeType (lineW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

            if (slider.isEnabled() && sliderPos > 0.005f) {
                juce::Path valueArc;
                valueArc.addCentredArc (centre.x, centre.y, arcR, arcR, 0.0f, rotaryStartAngle, toAngle, true);
                g.setColour (fill);
                g.strokePath (valueArc, juce::PathStrokeType (lineW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }

            auto thumbWidth = lineW * 1.65f;
            juce::Point<float> thumbPoint (centre.x + arcR * std::cos (toAngle - juce::MathConstants<float>::halfPi),
                                           centre.y + arcR * std::sin (toAngle - juce::MathConstants<float>::halfPi));
            g.setColour (thumb);
            g.fillEllipse (juce::Rectangle<float> (thumbWidth, thumbWidth).withCentre (thumbPoint));
        }
    };

    struct Editor : public juce::AudioProcessorEditor, private juce::Timer
    {
        struct ChannelStrip : public juce::Component
        {
            MatrixMixerProcessor& proc;
            int stripIdx = 0;
            bool revMode = false;
            juce::OwnedArray<juce::TextButton> switchBtns;
            juce::OwnedArray<juce::Slider> sendGainKnobs;
            juce::OwnedArray<juce::Slider> sendPanKnobs;
            std::array<float, maxStrips> sendClipHold {};
            juce::Label panLbl { {}, "PAN" };
            BipolarRotaryLookAndFeel bipolarLnf;
            MiniGainRotaryLookAndFeel miniGainLnf;
            juce::Slider panKnob, fader;
            ~ChannelStrip() override
            {
                panKnob.setLookAndFeel (nullptr);
                for (auto* gk : sendGainKnobs) gk->setLookAndFeel (nullptr);
                for (auto* pk : sendPanKnobs)  pk->setLookAndFeel (nullptr);
            }
            juce::TextButton bypBtn { "BYP" };
            juce::Label stripNameLbl;

            ChannelStrip (MatrixMixerProcessor& p, int idx, bool isRev)
                : proc (p), stripIdx (idx), revMode (isRev)
            {
                int numSwitches = juce::jlimit (1, maxStrips, revMode ? proc.activeInputs.load() : proc.activeOutputs.load());
                const auto& swNames = revMode ? proc.resolvedInputNames : proc.resolvedOutputNames;
                const auto& stNames = revMode ? proc.resolvedOutputNames : proc.resolvedInputNames;

                for (int k = 0; k < numSwitches; ++k) {
                    juce::String fallback = (revMode ? (proc.isStereo ? "St In " : "In ") : (proc.isStereo ? "St Out " : "Out ")) + juce::String (k + 1);
                    juce::String lbl = (k < swNames.size() && swNames[k].isNotEmpty()) ? swNames[k] : fallback;
                    auto* rb = switchBtns.add (new juce::TextButton (lbl));
                    rb->setClickingTogglesState (true);

                    int inIdx  = revMode ? k : stripIdx;
                    int outIdx = revMode ? stripIdx : k;
                    auto* rParam = proc.routeParams[(size_t) inIdx][(size_t) outIdx];

                    rb->setToggleState (rParam->get(), juce::dontSendNotification);
                    rb->setColour (juce::TextButton::buttonOnColourId, revMode ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6));
                    rb->setColour (juce::TextButton::textColourOnId, juce::Colours::black);
                    rb->setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1a1e26));
                    rb->setTooltip (revMode ? ("Route " + lbl + " -> " + stNames[stripIdx]) : ("Route " + stNames[stripIdx] + " -> " + lbl));
                    rb->onClick = [rb, rParam]() {
                        rParam->beginChangeGesture();
                        rParam->setValueNotifyingHost (rb->getToggleState() ? 1.0f : 0.0f);
                        rParam->endChangeGesture();
                    };
                    addAndMakeVisible (rb);

                    auto* gk = sendGainKnobs.add (new juce::Slider());
                    gk->setLookAndFeel (&miniGainLnf);
                    gk->setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                    gk->setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
                    gk->setRange (-60.0, 12.0, 0.1);
                    gk->setSkewFactorFromMidPoint (-12.0);
                    gk->setDoubleClickReturnValue (true, 0.0);
                    gk->setScrollWheelEnabled (false);
                    gk->setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xff4ea8de));
                    gk->setColour (juce::Slider::rotarySliderOutlineColourId, juce::Colour (0xff262b36));
                    gk->setColour (juce::Slider::thumbColourId, juce::Colour (0xff4ea8de));
                    float initDb = proc.sendGainDb[(size_t) inIdx][(size_t) outIdx].load (std::memory_order_relaxed);
                    gk->setValue (initDb, juce::dontSendNotification);
                    gk->setTooltip (lbl + " Send Level: " + juce::String (initDb, 1) + " dB (Double-click = 0 dB)");
                    gk->onValueChange = [this, gk, inIdx, outIdx, lbl]() {
                        float db = (float) gk->getValue();
                        proc.sendGainDb[(size_t) inIdx][(size_t) outIdx].store (db, std::memory_order_relaxed);
                        gk->setTooltip (lbl + " Send Level: " + juce::String (db, 1) + " dB (Double-click = 0 dB)");
                    };
                    addAndMakeVisible (gk);

                    if (proc.isStereo) {
                        auto* pk = sendPanKnobs.add (new juce::Slider());
                        pk->setLookAndFeel (&bipolarLnf);
                        pk->setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                        pk->setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
                        pk->setRange (-1.0, 1.0, 0.01);
                        pk->setDoubleClickReturnValue (true, 0.0);
                        pk->setScrollWheelEnabled (false);
                        pk->setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xffe9c46a));
                        pk->setColour (juce::Slider::rotarySliderOutlineColourId, juce::Colour (0xff262b36));
                        pk->setColour (juce::Slider::thumbColourId, juce::Colour (0xffe9c46a));
                        float initPan = proc.sendPan[(size_t) inIdx][(size_t) outIdx].load (std::memory_order_relaxed);
                        pk->setValue (initPan, juce::dontSendNotification);
                        pk->setTooltip (lbl + " Send Pan: " + formatPanText (initPan) + " (Double-click = C)");
                        pk->onValueChange = [this, pk, inIdx, outIdx, lbl]() {
                            float pv = (float) pk->getValue();
                            proc.sendPan[(size_t) inIdx][(size_t) outIdx].store (pv, std::memory_order_relaxed);
                            pk->setTooltip (lbl + " Send Pan: " + formatPanText (pv) + " (Double-click = C)");
                        };
                        addAndMakeVisible (pk);
                    }
                }

                if (proc.isStereo) {
                    panLbl.setJustificationType (juce::Justification::centred);
                    panLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (9.5f).withStyle ("Bold")));
                    panLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
                    addAndMakeVisible (panLbl);

                    auto* pParam = proc.stripPanParams[(size_t) stripIdx];
                    panKnob.setLookAndFeel (&bipolarLnf);
                    panKnob.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                    panKnob.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
                    panKnob.setRange (-1.0, 1.0, 0.01);
                    panKnob.setDoubleClickReturnValue (true, 0.0);
                    panKnob.setScrollWheelEnabled (false);
                    panKnob.setTooltip ("Stereo Balance / Pan (Double-click = Center)");
                    panKnob.setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xff4ea8de));
                    panKnob.setValue (pParam->get(), juce::dontSendNotification);
                    panKnob.onDragStart = [pParam]() { pParam->beginChangeGesture(); };
                    panKnob.onValueChange = [this, pParam]() {
                        pParam->setValueNotifyingHost (pParam->convertTo0to1 ((float) panKnob.getValue()));
                    };
                    panKnob.onDragEnd = [pParam]() { pParam->endChangeGesture(); };
                    addAndMakeVisible (panKnob);
                }

                auto* gParam = proc.stripGainParams[(size_t) stripIdx];
                fader.setSliderStyle (juce::Slider::LinearVertical);
                fader.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 64, 18);
                fader.setRange (-60.0, 12.0, 0.1);
                fader.setSkewFactorFromMidPoint (-12.0);
                fader.setTextValueSuffix (" dB");
                fader.setDoubleClickReturnValue (true, 0.0);
                fader.setScrollWheelEnabled (false);
                fader.setColour (juce::Slider::trackColourId, juce::Colour (0xff4ea8de));
                fader.setColour (juce::Slider::backgroundColourId, juce::Colour (0xff101318));
                fader.setValue (gParam->get(), juce::dontSendNotification);
                fader.onDragStart = [gParam]() { gParam->beginChangeGesture(); };
                fader.onValueChange = [this, gParam]() {
                    gParam->setValueNotifyingHost (gParam->convertTo0to1 ((float) fader.getValue()));
                };
                fader.onDragEnd = [gParam]() { gParam->endChangeGesture(); };
                addAndMakeVisible (fader);

                auto* bParam = proc.stripBypassParams[(size_t) stripIdx];
                bypBtn.setClickingTogglesState (true);
                bypBtn.setToggleState (bParam->get(), juce::dontSendNotification);
                bypBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffe04f3e));
                bypBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
                bypBtn.onClick = [this, bParam]() {
                    bParam->beginChangeGesture();
                    bParam->setValueNotifyingHost (bypBtn.getToggleState() ? 1.0f : 0.0f);
                    bParam->endChangeGesture();
                };
                addAndMakeVisible (bypBtn);

                juce::String fallbackSt = (revMode ? (proc.isStereo ? "St Out " : "Out ") : (proc.isStereo ? "St In " : "In ")) + juce::String (stripIdx + 1);
                juce::String sName = (stripIdx < stNames.size() && stNames[stripIdx].isNotEmpty()) ? stNames[stripIdx] : fallbackSt;
                stripNameLbl.setText (sName, juce::dontSendNotification);
                stripNameLbl.setJustificationType (juce::Justification::centred);
                stripNameLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f).withStyle ("Bold")));
                stripNameLbl.setColour (juce::Label::textColourId, revMode ? juce::Colour (0xff2ec4b6) : juce::Colour (0xffff9f1c));
                stripNameLbl.setColour (juce::Label::backgroundColourId, juce::Colour (0xff101318));
                stripNameLbl.setTooltip (sName);
                addAndMakeVisible (stripNameLbl);
                syncFromProcessor();
            }

            static juce::String formatPanText (float p)
            {
                int pct = juce::roundToInt (std::abs (p) * 100.0f);
                if (pct == 0) return "C";
                return (p < 0.0f ? "L" : "R") + juce::String (pct);
            }

            void syncFromProcessor()
        {
            const auto& swNames = revMode ? proc.resolvedInputNames : proc.resolvedOutputNames;
            const auto& stNames = revMode ? proc.resolvedOutputNames : proc.resolvedInputNames;
            const auto& swCols  = revMode ? proc.resolvedInputColours : proc.resolvedOutputColours;
            const auto& stCols  = revMode ? proc.resolvedOutputColours : proc.resolvedInputColours;

            int nSw = std::min (switchBtns.size(), swNames.size());
            for (int k = 0; k < nSw; ++k) {
                if (swNames[k].isNotEmpty())
                    switchBtns[k]->setButtonText (swNames[k]);
                juce::uint32 argb = swCols[(size_t) k];
                juce::Colour onCol = (argb != 0) ? juce::Colour (argb)
                                                 : (revMode ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6));
                switchBtns[k]->setColour (juce::TextButton::buttonOnColourId, onCol);
                switchBtns[k]->setColour (juce::TextButton::textColourOnId, onCol.getPerceivedBrightness() > 0.55f ? juce::Colours::black : juce::Colours::white);
                switchBtns[k]->setColour (juce::TextButton::buttonColourId, argb != 0 ? onCol.darker (0.82f) : juce::Colour (0xff1a1e26));

                int inIdx  = revMode ? k : stripIdx;
                int outIdx = revMode ? stripIdx : k;
                bool active = proc.routeParams[(size_t) inIdx][(size_t) outIdx]->get();
                switchBtns[k]->setToggleState (active, juce::dontSendNotification);
                if (k < sendGainKnobs.size()) {
                    auto* gk = sendGainKnobs[k];
                    gk->setAlpha (active ? 1.0f : 0.35f);
                    if (!gk->isMouseButtonDown())
                        gk->setValue (proc.sendGainDb[(size_t) inIdx][(size_t) outIdx].load (std::memory_order_relaxed), juce::dontSendNotification);
                }
                if (proc.sendClipFlags[(size_t) inIdx][(size_t) outIdx].exchange (false, std::memory_order_relaxed))
                    sendClipHold[(size_t) k] = 1.5f;
                else if (sendClipHold[(size_t) k] > 0.0f)
                    sendClipHold[(size_t) k] = std::max (0.0f, sendClipHold[(size_t) k] - (1.0f / 15.0f));
                if (k < sendPanKnobs.size()) {
                    auto* pk = sendPanKnobs[k];
                    pk->setAlpha (active ? 1.0f : 0.35f);
                    if (!pk->isMouseButtonDown())
                        pk->setValue (proc.sendPan[(size_t) inIdx][(size_t) outIdx].load (std::memory_order_relaxed), juce::dontSendNotification);
                }
            }

            if (proc.isStereo && !panKnob.isMouseButtonDown())
                panKnob.setValue (proc.stripPanParams[(size_t) stripIdx]->get(), juce::dontSendNotification);
            if (!fader.isMouseButtonDown())
                fader.setValue (proc.stripGainParams[(size_t) stripIdx]->get(), juce::dontSendNotification);

            juce::uint32 stArgb = stCols[(size_t) stripIdx];
            juce::Colour stCol  = (stArgb != 0) ? juce::Colour (stArgb)
                                                : (revMode ? juce::Colour (0xff2ec4b6) : juce::Colour (0xffff9f1c));
            bypBtn.setToggleState (proc.stripBypassParams[(size_t) stripIdx]->get(), juce::dontSendNotification);
            if (stArgb != 0) {
                bypBtn.setColour (juce::TextButton::buttonColourId, stCol);
                bypBtn.setColour (juce::TextButton::textColourOffId, stCol.getPerceivedBrightness() > 0.55f ? juce::Colours::black : juce::Colours::white);
            } else {
                bypBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
                bypBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::white);
            }

            if (stripIdx < stNames.size() && stNames[stripIdx].isNotEmpty())
                stripNameLbl.setText (stNames[stripIdx], juce::dontSendNotification);
            stripNameLbl.setColour (juce::Label::textColourId, stCol);
            repaint();
        }

            void paint (juce::Graphics& g) override
            {
                auto b = getLocalBounds().toFloat().reduced (2.0f);
                g.setColour (juce::Colour (0xff181c24));
                g.fillRoundedRectangle (b, 6.0f);
                g.setColour (juce::Colours::white.withAlpha (0.14f));
                g.drawRoundedRectangle (b, 6.0f, 1.0f);

                auto fb = fader.getBounds().withTrimmedBottom (20);
                auto drawBar = [&](float xPos, float barW, float pkVal) {
                    juce::Rectangle<float> meter { xPos, (float) fb.getY() + 4.0f, barW, (float) fb.getHeight() - 8.0f };
                    g.setColour (juce::Colour (0xff0c0e12));
                    g.fillRoundedRectangle (meter, 2.0f);
                    float db = (pkVal > 1e-6f) ? juce::Decibels::gainToDecibels (pkVal) : -60.0f;
                    float norm = juce::jlimit (0.0f, 1.0f, (db + 60.0f) / 66.0f);
                    if (norm > 0.01f) {
                        float fh = meter.getHeight() * norm;
                        g.setColour (db > 0.0f ? juce::Colour (0xffe04f3e) : (db > -6.0f ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6)));
                        g.fillRoundedRectangle (meter.getX(), meter.getBottom() - fh, meter.getWidth(), fh, 2.0f);
                    }
                };
                float pkL = proc.stripPeakLevelsL[(size_t) stripIdx].load (std::memory_order_relaxed);
                if (proc.isStereo) {
                    float pkR = proc.stripPeakLevelsR[(size_t) stripIdx].load (std::memory_order_relaxed);
                    drawBar ((float) fb.getRight() - 15.0f, 5.0f, pkL);
                    drawBar ((float) fb.getRight() - 8.5f,  5.0f, pkR);
                } else {
                    drawBar ((float) fb.getRight() - 12.0f, 6.0f, pkL);
                }
            }

            void paintOverChildren (juce::Graphics& g) override
            {
                for (int k = 0; k < switchBtns.size() && k < maxStrips; ++k) {
                    const float hold = sendClipHold[(size_t) k];
                    if (hold <= 0.0f) continue;
                    const float alpha = juce::jlimit (0.0f, 1.0f, hold * 2.0f);
                    auto b = switchBtns[k]->getBounds().toFloat();
                    juce::Rectangle<float> led { b.getRight() - 7.5f, b.getY() + 2.0f, 5.0f, 5.0f };
                    g.setColour (juce::Colour (0xffe04f3e).withAlpha (0.35f * alpha));
                    g.fillEllipse (led.expanded (2.0f));
                    g.setColour (juce::Colour (0xffe04f3e).withAlpha (alpha));
                    g.fillEllipse (led);
                }
            }

            void resized() override
            {
                auto r = getLocalBounds().reduced (6, 6);
                int switchCols = std::max (1, (switchBtns.size() + 7) / 8);
                int numRows = std::min (8, switchBtns.size()); // Items wrap at 8 rows per column (col = k / 8, row = k % 8)
                const int rowStep = 26;
                const int knobSz  = 22;
                int swAreaH = std::max (26, numRows * rowStep);
                auto swArea = r.removeFromTop (swAreaH);
                int colW = swArea.getWidth() / switchCols;
                for (int k = 0; k < switchBtns.size(); ++k) {
                    int col = k / 8;
                    int row = k % 8;
                    auto cell = juce::Rectangle<int> (swArea.getX() + col * colW + 1, swArea.getY() + row * rowStep, colW - 2, 22);
                    if (proc.isStereo && k < sendPanKnobs.size()) {
                        sendPanKnobs[k]->setBounds (cell.removeFromRight (knobSz));
                        cell.removeFromRight (2);
                    }
                    if (k < sendGainKnobs.size()) {
                        sendGainKnobs[k]->setBounds (cell.removeFromRight (knobSz));
                        cell.removeFromRight (2);
                    }
                    switchBtns[k]->setBounds (cell);
                }
                r.removeFromTop (3);
                if (proc.isStereo) {
                    panLbl.setBounds  (r.removeFromTop (12));
                    panKnob.setBounds (r.removeFromTop (30).withSizeKeepingCentre (30, 30));
                    r.removeFromTop (2);
                }
                stripNameLbl.setBounds (r.removeFromBottom (22));
                r.removeFromBottom (4);
                bypBtn.setBounds (r.removeFromBottom (22));
                r.removeFromBottom (4);
                fader.setBounds (r);
            }
        };
        MatrixMixerProcessor& proc;
        juce::Label inLbl { {}, "Inputs:" }, outLbl { {}, "Outputs:" };
        juce::ComboBox inCountBox, outCountBox;
        juce::ToggleButton revToggleBtn { "Reverse (Faders = Outputs / Switches = Inputs)" };
        juce::Viewport stripsViewport;
        juce::Component stripsContainer;
        juce::OwnedArray<ChannelStrip> strips;
        int lastInCount = -1, lastOutCount = -1;
        bool lastRevState = false;

        explicit Editor (MatrixMixerProcessor& p) : AudioProcessorEditor (&p), proc (p)
        {
            juce::String unit = proc.isStereo ? " Stereo" : "";
            for (int c = 1; c <= maxStrips; ++c) {
                inCountBox.addItem  (juce::String (c) + unit + (c == 1 ? " Input"  : " Inputs"),  c);
                outCountBox.addItem (juce::String (c) + unit + (c == 1 ? " Output" : " Outputs"), c);
            }
            inCountBox.setSelectedId  (proc.activeInputs.load(),  juce::dontSendNotification);
            outCountBox.setSelectedId (proc.activeOutputs.load(), juce::dontSendNotification);

            inCountBox.onChange = [this]() {
                proc.setChannelCounts (inCountBox.getSelectedId(), outCountBox.getSelectedId());
                rebuildStrips();
            };
            outCountBox.onChange = [this]() {
                proc.setChannelCounts (inCountBox.getSelectedId(), outCountBox.getSelectedId());
                rebuildStrips();
            };

            revToggleBtn.setToggleState (proc.isReverse, juce::dontSendNotification);
            revToggleBtn.setColour (juce::ToggleButton::tickColourId, juce::Colour (0xffff9f1c));
            revToggleBtn.onClick = [this]() {
                proc.isReverse = revToggleBtn.getToggleState();
                if (proc.onPortsCountChanged) proc.onPortsCountChanged();
                rebuildStrips();
            };

            addAndMakeVisible (inLbl);  addAndMakeVisible (inCountBox);
            addAndMakeVisible (outLbl); addAndMakeVisible (outCountBox);
            addAndMakeVisible (revToggleBtn);

            stripsViewport.setViewedComponent (&stripsContainer, false);
            stripsViewport.setScrollBarsShown (true, true);
            addAndMakeVisible (stripsViewport);

            rebuildStrips();
            startTimerHz (15);
        }

        ~Editor() override { stopTimer(); proc.editorBeingDeleted (this); }

        bool isEmbedded = false;
        void rebuildStrips()
        {
            int nIn  = juce::jlimit (1, maxStrips, proc.activeInputs.load());
            int nOut = juce::jlimit (1, maxStrips, proc.activeOutputs.load());
            bool rev = proc.isReverse;
            lastInCount  = nIn;
            lastOutCount = nOut;
            lastRevState = rev;

            int numStrips   = rev ? nOut : nIn;
            int numSwitches = rev ? nIn  : nOut;
            int swCols      = std::max (1, (numSwitches + 7) / 8); // 1..4 colonnes de 8 lignes max
            int swRows      = std::min (8, numSwitches);

            strips.clear();
            const int perColW = proc.isStereo ? 114 : 92;
            const int stripW  = swCols * perColW + 14;
            const int stripH  = swRows * 26 + 236;
            const int maxPerRow = 16; // Max 16 strips per row => 2 rows for 32 channels
            int stripRows = (numStrips + maxPerRow - 1) / maxPerRow;
            int colsInFirstRow = std::min (maxPerRow, numStrips);

            for (int i = 0; i < numStrips; ++i) {
                int rIdx = i / maxPerRow;
                int cIdx = i % maxPerRow;
                auto* st = strips.add (new ChannelStrip (proc, i, rev));
                st->setBounds (cIdx * (stripW + 4), rIdx * (stripH + 8), stripW, stripH);
                stripsContainer.addAndMakeVisible (st);
            }

            int totalContW = std::max (360, colsInFirstRow * (stripW + 4));
            int totalContH = stripRows * (stripH + 8);
            stripsContainer.setSize (totalContW, totalContH);

            if (!isEmbedded) {
                int winW = juce::jlimit (560, 1340, totalContW + 26);
                int winH = juce::jlimit (330, 820, totalContH + 62);
                setSize (winW, winH);
            } else {
                resized();
            }
        }

        void timerCallback() override
        {
            int curIn  = proc.activeInputs.load();
            int curOut = proc.activeOutputs.load();
            if (curIn != lastInCount || curOut != lastOutCount || proc.isReverse != lastRevState) {
                inCountBox.setSelectedId  (curIn,  juce::dontSendNotification);
                outCountBox.setSelectedId (curOut, juce::dontSendNotification);
                revToggleBtn.setToggleState (proc.isReverse, juce::dontSendNotification);
                rebuildStrips();
                return;
            }
            for (auto* st : strips)
                st->syncFromProcessor();
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (10);
            auto top = r.removeFromTop (26);
            inLbl.setBounds  (top.removeFromLeft (52));
            inCountBox.setBounds  (top.removeFromLeft (115));
            top.removeFromLeft (12);
            outLbl.setBounds (top.removeFromLeft (60));
            outCountBox.setBounds (top.removeFromLeft (120));
            top.removeFromLeft (14);
            revToggleBtn.setBounds (top);
            r.removeFromTop (8);
            stripsViewport.setBounds (r);
        }
    };

    juce::AudioProcessorEditor* createEditor() override { return new Editor (*this); }
    bool hasEditor() const override { return true; }
    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return false; }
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
        o.writeString (userLabel);
        o.writeBool   (isReverse);
        o.writeInt    (activeInputs.load());
        o.writeInt    (activeOutputs.load());
        for (int i = 0; i < maxStrips; ++i) {
            o.writeFloat (stripGainParams[(size_t) i]->get());
            o.writeBool  (stripBypassParams[(size_t) i]->get());
            for (int c = 0; c < maxStrips; ++c)
                o.writeBool (routeParams[(size_t) i][(size_t) c]->get());
        }
        for (int i = 0; i < maxStrips; ++i)
            o.writeFloat (stripPanParams[(size_t) i]->get());
        // Backward-compatible MXS2 block: per-crosspoint send level (dB) and stereo balance/pan
        o.writeInt (0x4D585332);
        for (int i = 0; i < maxStrips; ++i)
            for (int c = 0; c < maxStrips; ++c) {
                o.writeFloat (sendGainDb[(size_t) i][(size_t) c].load (std::memory_order_relaxed));
                o.writeFloat (sendPan[(size_t) i][(size_t) c].load (std::memory_order_relaxed));
            }
    }

    void setStateInformation (const void* data, int size) override
    {
        if (size < 12) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        userLabel = in.readString();
        isReverse = in.readBool();
        activeInputs.store  (juce::jlimit (1, maxStrips, in.readInt()));
        activeOutputs.store (juce::jlimit (1, maxStrips, in.readInt()));
        for (int i = 0; i < maxStrips && !in.isExhausted(); ++i) {
            *stripGainParams[(size_t) i]   = in.readFloat();
            *stripBypassParams[(size_t) i] = in.readBool();
            for (int c = 0; c < maxStrips && !in.isExhausted(); ++c)
                *routeParams[(size_t) i][(size_t) c] = in.readBool();
        }
        for (int i = 0; i < maxStrips && !in.isExhausted(); ++i)
            *stripPanParams[(size_t) i] = in.readFloat();
        for (int i = 0; i < maxStrips; ++i)
            for (int c = 0; c < maxStrips; ++c) {
                sendGainDb[(size_t) i][(size_t) c].store (0.0f, std::memory_order_relaxed);
                sendPan[(size_t) i][(size_t) c].store (0.0f, std::memory_order_relaxed);
            }
        if (in.getNumBytesRemaining() >= 4 && in.readInt() == 0x4D585332) {
            for (int i = 0; i < maxStrips && !in.isExhausted(); ++i)
                for (int c = 0; c < maxStrips && !in.isExhausted(); ++c) {
                    sendGainDb[(size_t) i][(size_t) c].store (juce::jlimit (-60.0f, 12.0f, in.readFloat()), std::memory_order_relaxed);
                    if (!in.isExhausted())
                        sendPan[(size_t) i][(size_t) c].store (juce::jlimit (-1.0f, 1.0f, in.readFloat()), std::memory_order_relaxed);
                }
        }
        if (onPortsCountChanged) onPortsCountChanged();
    }

private:
    double sampleRateHz = 48000.0;
    juce::AudioBuffer<float> scratchOut { maxChannels, 4096 };
    std::array<float, maxStrips> smoothedGains {};
    std::array<std::array<float, maxStrips>, maxStrips> smoothedSendGains {};
};
