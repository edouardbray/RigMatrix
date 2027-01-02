/**
 * @file RoutingModules.h
 * @brief Built-in real-time signal routing modules executed inside ParallelWaveProcessor.
 *
 * Threading & RT Invariants:
 * - ParallelMixProcessor & ABBoxProcessor: strictly allocation-free and lock-free.
 * - FxLoopProcessor: routes audio to/from physical interface buffers via ParallelWaveProcessor's
 *   hwInputCache/hwSendAccum; Editor runs exclusively on the Message Thread.
 */

#pragma once
#include <JuceHeader.h>

/// @brief Built-in Mono/Stereo Parallel Mixer blending Main (In 1/2) and Parallel (In 3/4).
class ParallelMixProcessor : public juce::AudioProcessor
{
public:
    bool isStereo = true;
    juce::String userLabel;
    std::atomic<float> mixWet { 0.5f }, outputGainDb { 0.0f };
    juce::AudioParameterFloat* mixParam = nullptr;
    juce::AudioParameterFloat* outGainDbParam = nullptr;

    explicit ParallelMixProcessor (bool stereo = true)
        : AudioProcessor (BusesProperties()
            .withInput  ("Main In",     stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withInput  ("Parallel In", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Output",      stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)), isStereo (stereo)
    {
        addParameter (mixParam = new juce::AudioParameterFloat (juce::ParameterID ("mixWet", 1), "Mix",
            juce::NormalisableRange<float> (0.0f, 1.0f, 0.005f), 0.5f, juce::AudioParameterFloatAttributes().withLabel ("%")));
        addParameter (outGainDbParam = new juce::AudioParameterFloat (juce::ParameterID ("mixOutGain", 1), "Output Level",
            juce::NormalisableRange<float> (-12.0f, 12.0f, 0.1f), 0.0f, juce::AudioParameterFloatAttributes().withLabel ("dB")));
    }

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "Mixer"; }
    void prepareToPlay (double, int) override {}
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }

    /// @brief Linearly crossfades Main (ch 0..activeCh-1) and Parallel (offset by activeCh) with output gain.
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        float w = juce::jlimit (0.0f, 1.0f, mixParam->get());
        float d = 1.0f - w;
        float gDb = juce::jlimit (-12.0f, 12.0f, outGainDbParam->get());
        mixWet.store (w, std::memory_order_relaxed);
        outputGainDb.store (gDb, std::memory_order_relaxed);
        float lvl = juce::Decibels::decibelsToGain (gDb);

        int numSamples = buffer.getNumSamples(), numCh = buffer.getNumChannels();
        int activeCh = isStereo ? std::min (2, numCh) : std::min (1, numCh), parOffset = isStereo ? 2 : 1;
        for (int ch = 0; ch < activeCh; ++ch) {
            auto* mainPtr = buffer.getWritePointer (ch);
            const auto* parPtr = (numCh > ch + parOffset) ? buffer.getReadPointer (ch + parOffset) : nullptr;
            for (int s = 0; s < numSamples; ++s) mainPtr[s] = ((mainPtr[s] * d) + ((parPtr != nullptr ? parPtr[s] : 0.0f) * w)) * lvl;
        }
    }

    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }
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
        o.writeFloat (mixParam->get());
        o.writeBool (isStereo);
        o.writeString (userLabel);
        o.writeFloat (outGainDbParam->get());
    }
    void setStateInformation (const void* data, int size) override
    {
        if (size < 4) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        float m = in.readFloat();
        *mixParam = m;
        mixWet.store (m, std::memory_order_relaxed);
        if (!in.isExhausted()) isStereo = in.readBool();
        if (!in.isExhausted()) userLabel = in.readString();
        if (!in.isExhausted()) {
            float g = in.readFloat();
            *outGainDbParam = g;
            outputGainDb.store (g, std::memory_order_relaxed);
        }
    }
};

/// @brief Clickless (2 ms crossfade) 1->2 or reverse 2->1 A/B router driven by bypass/spillBypassed.
class ABBoxProcessor : public juce::AudioProcessor
{
public:
    bool isStereo = true;
    bool isReverse = false; // false: 1 In -> Out A / Out B | true: In A / In B -> 1 Out
    std::atomic<bool> routeToA { false };
    juce::String userLabel;
    float currentMixB = 1.0f;

    explicit ABBoxProcessor (bool stereo = true, bool reverseMode = false)
        : AudioProcessor (BusesProperties()
            .withInput  ("In A",  stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withInput  ("In B",  stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Out A", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Out B", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)),
          isStereo (stereo), isReverse (reverseMode) {}

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "A/B Box"; }
    void prepareToPlay (double sr, int) override { smoothAlpha = 1.0f - std::exp (-1.0f / (float) (((sr > 8000.0) ? sr : 48000.0) * 0.002)); }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }

    /// @brief Performs a 2 ms exponential crossfade between Path A (active) and Path B (bypassed).
    ///        In reverse mode (2->1), sums In A and In B into Out A while silencing Out B.
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        int n = buffer.getNumSamples(), numCh = buffer.getNumChannels();
        int chPerBus = isStereo ? 2 : 1;
        float targetB = routeToA.load (std::memory_order_relaxed) ? 1.0f : 0.0f; // Active (non-bypassed) = A, Bypassed = B

        for (int s = 0; s < n; ++s) {
            currentMixB += smoothAlpha * (targetB - currentMixB);
            float gB = currentMixB;
            float gA = 1.0f - gB;
            for (int c = 0; c < chPerBus; ++c) {
                float inA = (c < numCh) ? buffer.getSample (c, s) : 0.0f;
                if (!isReverse) {
                    if (c < numCh)            buffer.setSample (c, s, inA * gA);
                    if (c + chPerBus < numCh) buffer.setSample (c + chPerBus, s, inA * gB);
                } else {
                    float inB = (c + chPerBus < numCh) ? buffer.getSample (c + chPerBus, s) : 0.0f;
                    if (c < numCh)            buffer.setSample (c, s, inA * gA + inB * gB);
                    if (c + chPerBus < numCh) buffer.setSample (c + chPerBus, s, 0.0f);
                }
            }
        }
    }

    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }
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
        o.writeBool (isStereo);
        o.writeString (userLabel);
        o.writeBool (isReverse);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (size < 1) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        isStereo = in.readBool();
        if (!in.isExhausted()) userLabel = in.readString();
        if (!in.isExhausted()) isReverse = in.readBool();
    }

private:
    float smoothAlpha = 0.01f;
};

/// @brief Hardware FX insert loop routing to physical audio interface send/return pairs.
class FxLoopProcessor : public juce::AudioProcessor
{
public:
    bool isStereo = true;
    juce::String userLabel;
    juce::StringArray availInNames, availOutNames;
    std::atomic<int> sendCh0 { -1 }, sendCh1 { -1 }, retCh0 { -1 }, retCh1 { -1 };
    std::atomic<float> sendGainDb { 0.0f }, retGainDb { 0.0f };
    const juce::AudioBuffer<float>* hwInputBuffer = nullptr;
    juce::AudioBuffer<float>* hwSendBuffer = nullptr;
    juce::SpinLock* hwSendLock = nullptr;
    const std::vector<int>* hwInMap = nullptr;
    const std::vector<int>* hwOutMap = nullptr;
    std::function<void()> onPortsChanged;

    /// @brief Translates a physical interface channel index into the active compact buffer index (-1 if unmapped).
    static int mapPhysicalToBufferCh (int physCh, const std::vector<int>* chMap) noexcept
    {
        if (chMap == nullptr || chMap->empty()) return physCh;
        for (size_t i = 0; i < chMap->size(); ++i)
            if ((*chMap)[i] == physCh) return (int) i;
        return -1;
    }

    explicit FxLoopProcessor (bool stereo = true)
        : AudioProcessor (BusesProperties()
            .withInput  ("In",  stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Out", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)), isStereo (stereo) {}

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "Loop"; }
    void prepareToPlay (double, int) override {}
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        int n = buffer.getNumSamples(), chCount = isStereo ? std::min (2, buffer.getNumChannels()) : std::min (1, buffer.getNumChannels());
        float sDb = sendGainDb.load(), rDb = retGainDb.load();
        float sG = (sDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (sDb), rG = (rDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (rDb);
        if (hwSendBuffer != nullptr && hwSendLock != nullptr && sG > 0.0f) {
            const juce::SpinLock::ScopedLockType lock (*hwSendLock);
            int sIdx[2] = { mapPhysicalToBufferCh (sendCh0.load(), hwOutMap), mapPhysicalToBufferCh (sendCh1.load(), hwOutMap) };
            for (int c = 0; c < chCount; ++c) if (sIdx[c] >= 0 && sIdx[c] < hwSendBuffer->getNumChannels()) hwSendBuffer->addFrom (sIdx[c], 0, buffer, c, 0, n, sG);
        }
        buffer.clear();
        if (hwInputBuffer != nullptr && rG > 0.0f) {
            int rIdx[2] = { mapPhysicalToBufferCh (retCh0.load(), hwInMap), mapPhysicalToBufferCh (retCh1.load(), hwInMap) };
            for (int c = 0; c < chCount; ++c) if (rIdx[c] >= 0 && rIdx[c] < hwInputBuffer->getNumChannels()) buffer.addFrom (c, 0, *hwInputBuffer, rIdx[c], 0, n, rG);
        }
    }

    struct Editor : public juce::AudioProcessorEditor
    {
        FxLoopProcessor& fx;
        juce::Label sLbl0 { {}, "Send Out 1:" }, sLbl1 { {}, "Send Out 2:" }, rLbl0 { {}, "Return In 1:" }, rLbl1 { {}, "Return In 2:" }, sgLbl { {}, "Send Gain" }, rgLbl { {}, "Return Gain" };
        juce::ComboBox sBox0, sBox1, rBox0, rBox1;
        juce::Slider sKnob, rKnob;
        explicit Editor (FxLoopProcessor& p) : AudioProcessorEditor (&p), fx (p)
        {
            auto fill = [this](juce::ComboBox& b, const juce::StringArray& names, std::atomic<int>& target) {
                b.addItem ("None", 1);
                for (int i = 0; i < names.size(); ++i)
                    b.addItem (names[i], i + 2);
                int curVal = target.load();
                b.setSelectedId ((curVal >= 0 && curVal < names.size()) ? (curVal + 2) : 1, juce::dontSendNotification);
                b.onChange = [this, &b, &target]() {
                    int sel = b.getSelectedId();
                    target.store (sel >= 2 ? (sel - 2) : -1);
                    if (fx.onPortsChanged) fx.onPortsChanged();
                };
            };
            fill (sBox0, fx.availOutNames, fx.sendCh0); fill (rBox0, fx.availInNames, fx.retCh0);
            addAndMakeVisible (sLbl0); addAndMakeVisible (sBox0); addAndMakeVisible (rLbl0); addAndMakeVisible (rBox0);
            if (fx.isStereo) { fill (sBox1, fx.availOutNames, fx.sendCh1); fill (rBox1, fx.availInNames, fx.retCh1); addAndMakeVisible (sLbl1); addAndMakeVisible (sBox1); addAndMakeVisible (rLbl1); addAndMakeVisible (rBox1); }
            auto setupK = [&](juce::Slider& k, juce::Label& l, std::atomic<float>& val) {
                l.setJustificationType (juce::Justification::centred); addAndMakeVisible (l);
                k.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag); k.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 64, 18);
                k.setRange (-60.0, 12.0, 0.1); k.setTextValueSuffix (" dB"); k.setValue (val.load(), juce::dontSendNotification);
                k.onValueChange = [&k, &val]() { val.store ((float) k.getValue()); }; addAndMakeVisible (k);
            };
            setupK (sKnob, sgLbl, fx.sendGainDb); setupK (rKnob, rgLbl, fx.retGainDb);
            setSize (340, fx.isStereo ? 270 : 210);
        }
        ~Editor() override { fx.editorBeingDeleted (this); }
        void paint (juce::Graphics& g) override { g.fillAll (juce::Colour (0xff16181e)); }
        void resized() override
        {
            auto r = getLocalBounds().reduced (14);
            auto row = [&](juce::Label& l, juce::ComboBox& b) { auto line = r.removeFromTop (24); l.setBounds (line.removeFromLeft (95)); b.setBounds (line); r.removeFromTop (6); };
            row (sLbl0, sBox0); if (fx.isStereo) row (sLbl1, sBox1); row (rLbl0, rBox0); if (fx.isStereo) row (rLbl1, rBox1); r.removeFromTop (6);
            auto left = r.removeFromLeft (r.getWidth() / 2); sgLbl.setBounds (left.removeFromTop (18)); sKnob.setBounds (left); rgLbl.setBounds (r.removeFromTop (18)); rKnob.setBounds (r);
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
    void getStateInformation (juce::MemoryBlock& dest) override { juce::MemoryOutputStream o (dest, true); o.writeBool (isStereo); o.writeString (userLabel); o.writeInt (sendCh0.load()); o.writeInt (sendCh1.load()); o.writeInt (retCh0.load()); o.writeInt (retCh1.load()); o.writeFloat (sendGainDb.load()); o.writeFloat (retGainDb.load()); }
    void setStateInformation (const void* data, int size) override { if (size < 4) return; juce::MemoryInputStream in (data, (size_t) size, false); isStereo = in.readBool(); userLabel = in.readString(); sendCh0.store (in.readInt()); sendCh1.store (in.readInt()); retCh0.store (in.readInt()); retCh1.store (in.readInt()); sendGainDb.store (in.readFloat()); retGainDb.store (in.readFloat()); }
};
