/**
 * @file PanBoxModule.h
 * @brief Built-in Mono-to-Stereo constant-power (-3 dB center) panner with 4 ms parameter smoothing.
 *        Strictly lock-free and allocation-free; ideal for splitting mono chains into stereo FX/mixers.
 */

#pragma once
#include <JuceHeader.h>

/// @brief Constant-power Mono -> Stereo pan processor exposing panPos (-1..+1).
class PanBoxProcessor : public juce::AudioProcessor
{
public:
    juce::String userLabel;
    juce::AudioParameterFloat* panParam = nullptr;

    PanBoxProcessor()
        : AudioProcessor (BusesProperties()
            .withInput  ("In",  juce::AudioChannelSet::mono(),   true)
            .withOutput ("Out", juce::AudioChannelSet::stereo(), true))
    {
        addParameter (panParam = new juce::AudioParameterFloat (
            juce::ParameterID ("panPos", 1), "Pan",
            juce::NormalisableRange<float> (-1.0f, 1.0f, 0.01f), 0.0f));
    }

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "PanBox"; }

    void prepareToPlay (double sr, int) override
    {
        double safeSr = (sr > 8000.0) ? sr : 48000.0;
        smoothAlpha = 1.0f - std::exp (-1.0f / (float) (safeSr * 0.004));
        curPan = juce::jlimit (-1.0f, 1.0f, panParam->get());
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        return layouts.getMainInputChannelSet().size() >= 1 && layouts.getMainOutputChannelSet().size() >= 2;
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        int n = buffer.getNumSamples();
        int numCh = buffer.getNumChannels();
        if (n <= 0 || numCh < 2) return;

        float targetPan = juce::jlimit (-1.0f, 1.0f, panParam->get());
        auto* ch0 = buffer.getWritePointer (0);
        auto* ch1 = buffer.getWritePointer (1);

        for (int s = 0; s < n; ++s) {
            curPan += smoothAlpha * (targetPan - curPan);
            // Constant-power pan law (-3 dB at center)
            float angle = (curPan + 1.0f) * 0.25f * juce::MathConstants<float>::pi;
            float gL = std::cos (angle);
            float gR = std::sin (angle);
            float inMono = ch0[s];
            ch0[s] = inMono * gL;
            ch1[s] = inMono * gR;
        }
        for (int c = 2; c < numCh; ++c)
            buffer.clear (c, 0, n);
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
        o.writeFloat (panParam->get());
        o.writeString (userLabel);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (size < 4) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        float p = juce::jlimit (-1.0f, 1.0f, in.readFloat());
        *panParam = p;
        curPan = p;
        if (!in.isExhausted()) userLabel = in.readString();
    }

private:
    float smoothAlpha = 0.01f;
    float curPan = 0.0f;
};
