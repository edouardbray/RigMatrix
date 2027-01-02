/**
 * @file ParametricEq9.h
 * @brief 64-bit-precision 9-band biquad Parametric EQ DSP core with constant per-sample CPU cost.
 *        Shared between the insertable EQ9 graph module and ParallelWaveProcessor::globalOutputEq
 *        (hardware PA/FRFR room compensation profiles). Zero allocations in audio callbacks.
 */

#pragma once
#include <JuceHeader.h>
#include <complex>

struct EqBandParams
{
    enum Type { HighPass = 0, LowShelf, Bell, HighShelf, LowPass };
    Type type = Bell;
    bool enabled = false;
    float freqHz = 1000.0f;
    float gainDb = 0.0f;
    float q = 1.0f;
    int slopeDb = 12; // Pass: 6, 12, 24 | Shelf: 6, 12
};

struct BiquadCoeffs
{
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
};

/// @brief Double-precision transposed direct-form-II biquad filter with smooth coefficient interpolation.
class Biquad64
{
public:
    void reset() { z1 = z2 = 0.0; initialized = false; }

    inline void snapTo (const BiquadCoeffs& c) noexcept
    {
        cur = c;
        initialized = true;
    }

    inline double processSampleSmooth (double x, const BiquadCoeffs& target, double smooth = 0.008) noexcept
    {
        if (!initialized) { snapTo (target); }
        cur.b0 += (target.b0 - cur.b0) * smooth;
        cur.b1 += (target.b1 - cur.b1) * smooth;
        cur.b2 += (target.b2 - cur.b2) * smooth;
        cur.a1 += (target.a1 - cur.a1) * smooth;
        cur.a2 += (target.a2 - cur.a2) * smooth;

        double y = cur.b0 * x + z1;
        z1 = cur.b1 * x - cur.a1 * y + z2;
        z2 = cur.b2 * x - cur.a2 * y;
        if (std::abs (z1) < 1e-24) z1 = 0.0;
        if (std::abs (z2) < 1e-24) z2 = 0.0;
        return y;
    }

    static std::complex<double> getResponseAtFreq (const BiquadCoeffs& c, double fHz, double sr)
    {
        double w = 2.0 * 3.14159265358979323846 * fHz / sr;
        std::complex<double> zInv1 (std::cos (w), -std::sin (w));
        std::complex<double> zInv2 = zInv1 * zInv1;
        std::complex<double> num = c.b0 + c.b1 * zInv1 + c.b2 * zInv2;
        std::complex<double> den = 1.0 + c.a1 * zInv1 + c.a2 * zInv2;
        return (std::abs (den) > 1e-18) ? (num / den) : std::complex<double> (1.0, 0.0);
    }

private:
    BiquadCoeffs cur;
    double z1 = 0.0, z2 = 0.0;
    bool initialized = false;
};
/// @brief 9-band EQ processor (LC/LS/Bell/HS/HC) with real-time FFT spectrum capture.
class ParametricEq9Core
{
public:
    static constexpr int numBands = 9;
    static constexpr int fftOrder = 11;
    static constexpr int fftSize  = 1 << fftOrder;

    std::array<EqBandParams, numBands> bands;
    std::atomic<bool> globalBypass { false };
    std::atomic<float> outputGainDb { 0.0f };

    ParametricEq9Core() { resetDefaults(); }

    void resetDefaults()
    {
        const float defFreqs[numBands] = { 80.0f, 120.0f, 250.0f, 500.0f, 1200.0f, 3200.0f, 6500.0f, 8000.0f, 12000.0f };
        for (int i = 0; i < numBands; ++i) {
            bands[(size_t) i].enabled = false;
            bands[(size_t) i].freqHz  = defFreqs[i];
            bands[(size_t) i].gainDb  = 0.0f;
            bands[(size_t) i].q       = (i == 0 || i == 8) ? 0.707f : 1.2f;
            bands[(size_t) i].slopeDb = 12;
            bands[(size_t) i].type    = (i == 0) ? EqBandParams::HighPass
                                      : (i == 1) ? EqBandParams::LowShelf
                                      : (i == 7) ? EqBandParams::HighShelf
                                      : (i == 8) ? EqBandParams::LowPass
                                                 : EqBandParams::Bell;
        }
        globalBypass.store (false, std::memory_order_relaxed);
        outputGainDb.store (0.0f, std::memory_order_relaxed);
        updateAllFilters();
    }

    void prepare (double sr, int maxChannels)
    {
        sampleRate = (sr > 8000.0) ? sr : 48000.0;
        coeffSmoothAlpha.store (1.0 - std::exp (-1.0 / (sampleRate * 0.0025)), std::memory_order_relaxed);
        numCh = juce::jlimit (1, 16, maxChannels);
        for (auto& b : filtersStage1) b.resize ((size_t) numCh);
        for (auto& b : filtersStage2) b.resize ((size_t) numCh);
        resetState();
        updateAllFilters();
    }

    void resetState()
    {
        for (int i = 0; i < numBands; ++i) {
            for (auto& f : filtersStage1[(size_t) i]) f.reset();
            for (auto& f : filtersStage2[(size_t) i]) f.reset();
        }
        fftRing.fill (0.0f);
        fftWritePos.store (0, std::memory_order_relaxed);
    }

    void updateBandFilter (int idx)
    {
        if (idx < 0 || idx >= numBands) return;
        const auto& p = bands[(size_t) idx];
        double f0 = juce::jlimit (15.0, sampleRate * 0.48, (double) p.freqHz);
        double Q  = juce::jlimit (0.2, 24.0, (double) p.q);
        double dB = juce::jlimit (-24.0, 24.0, (double) p.gainDb);
        double A  = std::pow (10.0, dB / 40.0);
        double w0 = 2.0 * 3.14159265358979323846 * f0 / sampleRate;
        double cosW = std::cos (w0), sinW = std::sin (w0);
        double alpha = sinW / (2.0 * Q);
        double t = std::tan (w0 * 0.5);
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a0 = 1.0, a1 = 0.0, a2 = 0.0;

        switch (p.type) {
            case EqBandParams::HighPass:
                if (p.slopeDb == 6) {
                    b0 = 1.0; b1 = -1.0; b2 = 0.0;
                    a0 = 1.0 + t; a1 = t - 1.0; a2 = 0.0;
                } else {
                    b0 = (1.0 + cosW) * 0.5; b1 = -(1.0 + cosW); b2 = (1.0 + cosW) * 0.5;
                    a0 = 1.0 + alpha;        a1 = -2.0 * cosW;   a2 = 1.0 - alpha;
                }
                break;
            case EqBandParams::LowPass:
                if (p.slopeDb == 6) {
                    b0 = t; b1 = t; b2 = 0.0;
                    a0 = 1.0 + t; a1 = t - 1.0; a2 = 0.0;
                } else {
                    b0 = (1.0 - cosW) * 0.5; b1 = 1.0 - cosW;    b2 = (1.0 - cosW) * 0.5;
                    a0 = 1.0 + alpha;        a1 = -2.0 * cosW;   a2 = 1.0 - alpha;
                }
                break;
            case EqBandParams::Bell:
                b0 = 1.0 + alpha * A;    b1 = -2.0 * cosW;   b2 = 1.0 - alpha * A;
                a0 = 1.0 + alpha / A;    a1 = -2.0 * cosW;   a2 = 1.0 - alpha / A;
                break;
            case EqBandParams::LowShelf:
                if (p.slopeDb == 6) {
                    double g = A * A, sqG = std::sqrt (g);
                    b0 = g * t + sqG; b1 = g * t - sqG; b2 = 0.0;
                    a0 = t + sqG;     a1 = t - sqG;     a2 = 0.0;
                } else {
                    double sq = 2.0 * std::sqrt (A) * alpha;
                    b0 = A * ((A + 1.0) - (A - 1.0) * cosW + sq); b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cosW); b2 = A * ((A + 1.0) - (A - 1.0) * cosW - sq);
                    a0 = (A + 1.0) + (A - 1.0) * cosW + sq;       a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cosW);      a2 = (A + 1.0) + (A - 1.0) * cosW - sq;
                }
                break;
            case EqBandParams::HighShelf:
                if (p.slopeDb == 6) {
                    double g = A * A, sqG = std::sqrt (g);
                    b0 = sqG * t + g;   b1 = sqG * t - g;   b2 = 0.0;
                    a0 = sqG * t + 1.0; a1 = sqG * t - 1.0; a2 = 0.0;
                } else {
                    double sq = 2.0 * std::sqrt (A) * alpha;
                    b0 = A * ((A + 1.0) + (A - 1.0) * cosW + sq); b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cosW); b2 = A * ((A + 1.0) + (A - 1.0) * cosW - sq);
                    a0 = (A + 1.0) - (A - 1.0) * cosW + sq;       a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cosW);       a2 = (A + 1.0) - (A - 1.0) * cosW - sq;
                }
                break;
        }
        double invA0 = (std::abs (a0) > 1e-18) ? (1.0 / a0) : 1.0;
        BiquadCoeffs nc { b0 * invA0, b1 * invA0, b2 * invA0, a1 * invA0, a2 * invA0 };
        int nextSlot = 1 - activeCoeffSlot[(size_t) idx].load (std::memory_order_relaxed);
        bandCoeffs[(size_t) idx][(size_t) nextSlot] = nc;
        bandEnabledAtomic[(size_t) idx].store (p.enabled, std::memory_order_relaxed);
        bandSlopeAtomic[(size_t) idx].store (p.slopeDb, std::memory_order_relaxed);
        activeCoeffSlot[(size_t) idx].store (nextSlot, std::memory_order_release);
    }
    void updateAllFilters() { for (int i = 0; i < numBands; ++i) updateBandFilter (i); }
    void processAudio (juce::AudioBuffer<float>& buffer, int channelsToProcess = -1) noexcept
    {
        juce::ScopedNoDenormals noDenormals;
        int n = buffer.getNumSamples();
        int chCount = (channelsToProcess > 0) ? std::min (channelsToProcess, buffer.getNumChannels()) : buffer.getNumChannels();
        chCount = std::min (chCount, numCh);
        if (n <= 0 || chCount <= 0) return;

        bool byp = globalBypass.load (std::memory_order_relaxed);
        float gDb = outputGainDb.load (std::memory_order_relaxed);
        float outLin = (gDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (gDb);

        if (!byp) {
            double smooth = coeffSmoothAlpha.load (std::memory_order_relaxed);
            for (int b = 0; b < numBands; ++b) {
                if (!bandEnabledAtomic[(size_t) b].load (std::memory_order_relaxed)) {
                    for (int c = 0; c < chCount; ++c) {
                        filtersStage1[(size_t) b][(size_t) c].reset();
                        filtersStage2[(size_t) b][(size_t) c].reset();
                    }
                    continue;
                }
                int slot = activeCoeffSlot[(size_t) b].load (std::memory_order_acquire);
                const auto targetC = bandCoeffs[(size_t) b][(size_t) slot];
                int slp = bandSlopeAtomic[(size_t) b].load (std::memory_order_relaxed);
                bool twoStages = ((bands[(size_t) b].type == EqBandParams::HighPass || bands[(size_t) b].type == EqBandParams::LowPass) && slp == 24);
                for (int c = 0; c < chCount; ++c) {
                    auto* ptr = buffer.getWritePointer (c);
                    auto& f1 = filtersStage1[(size_t) b][(size_t) c];
                    auto& f2 = filtersStage2[(size_t) b][(size_t) c];
                    if (twoStages) {
                        for (int s = 0; s < n; ++s) ptr[s] = (float) f2.processSampleSmooth (f1.processSampleSmooth ((double) ptr[s], targetC, smooth), targetC, smooth);
                    } else {
                        for (int s = 0; s < n; ++s) ptr[s] = (float) f1.processSampleSmooth ((double) ptr[s], targetC, smooth);
                    }
                }
            }
            if (std::abs (outLin - 1.0f) > 1e-4f)
                for (int c = 0; c < chCount; ++c) buffer.applyGain (c, 0, n, outLin);
        }

        int wp = fftWritePos.load (std::memory_order_relaxed);
        for (int s = 0; s < n; ++s) {
            float mono = 0.0f;
            for (int c = 0; c < chCount; ++c) mono += buffer.getSample (c, s);
            fftRing[(size_t) wp] = mono / (float) chCount;
            wp = (wp + 1) & (fftSize - 1);
        }
        fftWritePos.store (wp, std::memory_order_release);
    }

    float getMagnitudeDbAt (double freqHz) const
    {
        std::complex<double> total (1.0, 0.0);
        for (int b = 0; b < numBands; ++b) {
            if (!bands[(size_t) b].enabled) continue;
            int slot = activeCoeffSlot[(size_t) b].load (std::memory_order_acquire);
            auto h = Biquad64::getResponseAtFreq (bandCoeffs[(size_t) b][(size_t) slot], freqHz, sampleRate);
            total *= h;
            if ((bands[(size_t) b].type == EqBandParams::HighPass || bands[(size_t) b].type == EqBandParams::LowPass) && bands[(size_t) b].slopeDb == 24)
                total *= h;
        }
        double mag = std::max (1e-6, std::abs (total));
        return (float) (20.0 * std::log10 (mag));
    }

    void copyFftSamples (std::array<float, fftSize>& dest) const
    {
        int wp = fftWritePos.load (std::memory_order_acquire);
        for (int i = 0; i < fftSize; ++i)
            dest[(size_t) i] = fftRing[(size_t) ((wp + i) & (fftSize - 1))];
    }

    void writeToXml (juce::XmlElement& parent) const
    {
        parent.setAttribute ("eqBypass", globalBypass.load());
        parent.setAttribute ("eqOutGain", (double) outputGainDb.load());
        for (int i = 0; i < numBands; ++i) {
            const auto& bp = bands[(size_t) i];
            auto* bx = parent.createNewChildElement ("EQ_BAND");
            bx->setAttribute ("idx", i); bx->setAttribute ("en", bp.enabled);
            bx->setAttribute ("freq", (double) bp.freqHz); bx->setAttribute ("gain", (double) bp.gainDb);
            bx->setAttribute ("q", (double) bp.q); bx->setAttribute ("slope", bp.slopeDb);
        }
    }

    void readFromXml (const juce::XmlElement& parent)
    {
        resetDefaults();
        globalBypass.store (parent.getBoolAttribute ("eqBypass", false));
        outputGainDb.store ((float) parent.getDoubleAttribute ("eqOutGain", 0.0));
        for (auto* bx : parent.getChildIterator()) {
            if (bx->hasTagName ("EQ_BAND")) {
                int i = bx->getIntAttribute ("idx", -1);
                if (i >= 0 && i < numBands) {
                    auto& bp = bands[(size_t) i];
                    bp.enabled = bx->getBoolAttribute ("en", false);
                    bp.freqHz  = (float) bx->getDoubleAttribute ("freq", bp.freqHz);
                    bp.gainDb  = (float) bx->getDoubleAttribute ("gain", 0.0);
                    bp.q       = (float) bx->getDoubleAttribute ("q", bp.q);
                    bp.slopeDb = bx->getIntAttribute ("slope", 12);
                }
            }
        }
        updateAllFilters();
    }

    double getSampleRate() const { return sampleRate; }

private:
    double sampleRate = 48000.0;
    std::atomic<double> coeffSmoothAlpha { 0.008 };
    int numCh = 2;
    std::array<std::array<BiquadCoeffs, 2>, numBands> bandCoeffs {};
    std::array<std::atomic<int>, numBands> activeCoeffSlot {};
    std::array<std::atomic<bool>, numBands> bandEnabledAtomic {};
    std::array<std::atomic<int>, numBands> bandSlopeAtomic {};
    std::array<std::vector<Biquad64>, numBands> filtersStage1, filtersStage2;
    std::array<float, fftSize> fftRing {};
    std::atomic<int> fftWritePos { 0 };
};
/// @brief AudioProcessor wrapper exposing all 9 bands and output gain as automatable JUCE parameters.
class ParametricEq9Processor : public juce::AudioProcessor
{
public:
    bool isStereo = true;
    juce::String userLabel;
    ParametricEq9Core eqCore;
    juce::AudioParameterFloat* gainParam = nullptr;
    std::array<juce::AudioParameterBool*,  9> bandEnParams {};
    std::array<juce::AudioParameterFloat*, 9> bandFreqParams {};
    std::array<juce::AudioParameterFloat*, 9> bandGainParams {};
    std::array<juce::AudioParameterFloat*, 9> bandQParams {};
    std::array<juce::AudioParameterInt*,   9> bandSlopeParams {};

    explicit ParametricEq9Processor (bool stereo = true)
        : AudioProcessor (BusesProperties()
            .withInput  ("In",  stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Out", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)), isStereo (stereo)
    {
        addParameter (gainParam = new juce::AudioParameterFloat (juce::ParameterID ("outGain", 1), "Output Gain",
            juce::NormalisableRange<float> (-60.0f, 15.0f, 0.1f), 0.0f, juce::AudioParameterFloatAttributes().withLabel ("dB")));

        const char* bNames[9] = { "1:LC", "2:LS", "3:B1", "4:B2", "5:B3", "6:B4", "7:B5", "8:HS", "9:HC" };
        for (int i = 0; i < 9; ++i) {
            const auto& bp = eqCore.bands[(size_t) i];
            juce::String prefix (bNames[i]);
            addParameter (bandEnParams[(size_t) i] = new juce::AudioParameterBool (
                juce::ParameterID ("b" + juce::String (i) + "_en", 1), prefix + " On", bp.enabled));
            addParameter (bandFreqParams[(size_t) i] = new juce::AudioParameterFloat (
                juce::ParameterID ("b" + juce::String (i) + "_freq", 1), prefix + " Freq",
                juce::NormalisableRange<float> (20.0f, 20000.0f, 0.1f, 0.25f), bp.freqHz, juce::AudioParameterFloatAttributes().withLabel ("Hz")));
            addParameter (bandGainParams[(size_t) i] = new juce::AudioParameterFloat (
                juce::ParameterID ("b" + juce::String (i) + "_gain", 1), prefix + " Gain",
                juce::NormalisableRange<float> (-15.0f, 15.0f, 0.1f), bp.gainDb, juce::AudioParameterFloatAttributes().withLabel ("dB")));
            addParameter (bandQParams[(size_t) i] = new juce::AudioParameterFloat (
                juce::ParameterID ("b" + juce::String (i) + "_q", 1), prefix + " Q",
                juce::NormalisableRange<float> (0.3f, 18.0f, 0.01f, 0.45f), bp.q));
            addParameter (bandSlopeParams[(size_t) i] = new juce::AudioParameterInt (
                juce::ParameterID ("b" + juce::String (i) + "_slope", 1), prefix + " Slope",
                6, 24, bp.slopeDb));
        }
    }

    void syncParamsFromCore()
    {
        *gainParam = eqCore.outputGainDb.load();
        for (int i = 0; i < 9; ++i) {
            const auto& bp = eqCore.bands[(size_t) i];
            *bandEnParams[(size_t) i]    = bp.enabled;
            *bandFreqParams[(size_t) i]  = bp.freqHz;
            *bandGainParams[(size_t) i]  = bp.gainDb;
            *bandQParams[(size_t) i]     = bp.q;
            *bandSlopeParams[(size_t) i] = bp.slopeDb;
        }
    }

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "EQ-9"; }
    void prepareToPlay (double sr, int) override { eqCore.prepare (sr, isStereo ? 2 : 1); }
    void releaseResources() override { eqCore.resetState(); }
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        eqCore.outputGainDb.store (gainParam->get(), std::memory_order_relaxed);
        for (int i = 0; i < 9; ++i) {
            auto& bp = eqCore.bands[(size_t) i];
            bool en = bandEnParams[(size_t) i]->get();
            float f = bandFreqParams[(size_t) i]->get();
            float g = bandGainParams[(size_t) i]->get();
            float q = bandQParams[(size_t) i]->get();
            int slp = bandSlopeParams[(size_t) i]->get();
            if (bp.enabled != en || std::abs (bp.freqHz - f) > 0.05f || std::abs (bp.gainDb - g) > 0.02f || std::abs (bp.q - q) > 0.005f || bp.slopeDb != slp) {
                bp.enabled = en; bp.freqHz = f; bp.gainDb = g; bp.q = q; bp.slopeDb = slp;
                eqCore.updateBandFilter (i);
            }
        }
        eqCore.processAudio (buffer, isStereo ? 2 : 1);
    }

    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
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
        juce::XmlElement x ("EQ9_STATE");
        x.setAttribute ("stereo", isStereo);
        x.setAttribute ("label", userLabel);
        eqCore.writeToXml (x);
        juce::MemoryOutputStream o (dest, true);
        o.writeString (x.toString());
    }
    void setStateInformation (const void* data, int size) override
    {
        if (size < 4) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        if (auto x = juce::XmlDocument::parse (in.readString())) {
            isStereo  = x->getBoolAttribute ("stereo", isStereo);
            userLabel = x->getStringAttribute ("label", userLabel);
            eqCore.readFromXml (*x);
            syncParamsFromCore();
        }
    }
};