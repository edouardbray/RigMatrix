/**
 * @file FeedbackModules.h
 * @brief Built-in 1-block-delayed feedback loop processors (Feedback & UltraFeedback).
 *
 * Architecture & RT Invariants:
 * - ParallelWaveProcessor breaks graph cycles at Return inputs so downstream effects (delay,
 *   reverb, EQ, pitch) can sit inside the loop without blocking topological wave scheduling.
 * - historyBuf is pre-allocated in prepareToPlay() (max(4096, bs*2)); zero heap alloc in processBlock().
 * - Non-finite guards (std::isfinite) + tanh soft limiting protect ears and monitors from blow-up.
 */

#pragma once
#include <JuceHeader.h>

/// @brief Built-in Mono/Stereo Feedback Loop (0..100%) with soft tanh saturation and pre-allocated historyBuf.
class FeedbackProcessor : public juce::AudioProcessor
{
public:
    bool isStereo = true;
    juce::String userLabel;
    std::atomic<float> feedbackAmount { 0.35f };
    juce::AudioBuffer<float> historyBuf;

    explicit FeedbackProcessor (bool stereo = true)
        : AudioProcessor (BusesProperties()
            .withInput  ("Main In", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withInput  ("Return",  stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Out",     stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)), isStereo (stereo) {}

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "Feedback"; }
    void prepareToPlay (double, int bs) override
    {
        historyBuf.setSize (2, std::max (4096, bs * 2), false, true, true);
        historyBuf.clear();
    }
    void releaseResources() override { historyBuf.clear(); }
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }

    /// @brief Sums dry input with feedback * historyBuf, soft-clips via tanh(), and latches Return into historyBuf.
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        float fb = juce::jlimit (0.0f, 1.0f, feedbackAmount.load (std::memory_order_relaxed));
        int numSamples = buffer.getNumSamples();
        int activeCh = isStereo ? std::min (2, buffer.getNumChannels()) : std::min (1, buffer.getNumChannels());
        int retOffset = isStereo ? 2 : 1;

        int safeCh = std::min (activeCh, historyBuf.getNumChannels());
        int usableSamples = std::min (numSamples, historyBuf.getNumSamples());

        for (int ch = 0; ch < safeCh; ++ch) {
            auto* outPtr = buffer.getWritePointer (ch);
            auto* histPtr = historyBuf.getWritePointer (ch);
            for (int s = 0; s < usableSamples; ++s) {
                float inS = std::isfinite (outPtr[s]) ? outPtr[s] : 0.0f;
                float hS  = std::isfinite (histPtr[s]) ? histPtr[s] : 0.0f;
                float summed = inS + hS * fb;
                outPtr[s] = std::isfinite (summed) ? std::tanh (summed) : 0.0f;
            }
            for (int s = usableSamples; s < numSamples; ++s) {
                float inS = std::isfinite (outPtr[s]) ? outPtr[s] : 0.0f;
                outPtr[s] = std::isfinite (inS) ? std::tanh (inS) : 0.0f;
            }
            if (usableSamples > 0) {
                if (buffer.getNumChannels() > ch + retOffset)
                    historyBuf.copyFrom (ch, 0, buffer, ch + retOffset, 0, usableSamples);
                else
                    historyBuf.clear (ch, 0, usableSamples);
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
    void getStateInformation (juce::MemoryBlock& dest) override { juce::MemoryOutputStream o (dest, true); o.writeFloat (feedbackAmount.load()); o.writeBool (isStereo); o.writeString (userLabel); }
    void setStateInformation (const void* data, int size) override { if (size < 4) return; juce::MemoryInputStream in (data, (size_t) size, false); feedbackAmount.store (in.readFloat()); if (!in.isExhausted()) isStereo = in.readBool(); if (!in.isExhausted()) userLabel = in.readString(); }
};

/// @brief Extended Feedback Loop (0..150%) with Ceiling soft limiter for infinite Freeze pads.
class UltraFeedbackProcessor : public juce::AudioProcessor
{
public:
    bool isStereo = true;
    juce::String userLabel;
    juce::AudioParameterFloat* feedbackParam = nullptr;
    juce::AudioParameterFloat* ceilingDbParam = nullptr;
    juce::AudioBuffer<float> historyBuf;

    explicit UltraFeedbackProcessor (bool stereo = true)
        : AudioProcessor (BusesProperties()
            .withInput  ("Main In", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withInput  ("Return",  stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Out",     stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)), isStereo (stereo)
    {
        addParameter (feedbackParam  = new juce::AudioParameterFloat (juce::ParameterID ("ufbAmount",  1), "Feedback",
            juce::NormalisableRange<float> (0.0f, 1.50f, 0.005f), 0.75f, juce::AudioParameterFloatAttributes().withLabel ("%")));
        addParameter (ceilingDbParam = new juce::AudioParameterFloat (juce::ParameterID ("ufbCeiling", 1), "Ceiling",
            juce::NormalisableRange<float> (-12.0f, 12.0f, 0.1f), 6.0f, juce::AudioParameterFloatAttributes().withLabel ("dB")));
    }

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "UltraFB"; }
    void prepareToPlay (double, int bs) override
    {
        historyBuf.setSize (2, std::max (4096, bs * 2), false, true, true);
        historyBuf.clear();
    }
    void releaseResources() override { historyBuf.clear(); }
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }

    /// @brief Same 1-block feedback loop scaled up to 150% drive with a configurable tanh Ceiling (-12..+12 dB).
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        float fb = juce::jlimit (0.0f, 1.50f, feedbackParam->get());
        float ceilDb = juce::jlimit (-12.0f, 12.0f, ceilingDbParam->get());
        float ceilingLin = juce::Decibels::decibelsToGain (ceilDb);
        float invCeiling = 1.0f / std::max (0.05f, ceilingLin);

        int numSamples = buffer.getNumSamples();
        int activeCh = isStereo ? std::min (2, buffer.getNumChannels()) : std::min (1, buffer.getNumChannels());
        int retOffset = isStereo ? 2 : 1;

        int safeCh = std::min (activeCh, historyBuf.getNumChannels());
        int usableSamples = std::min (numSamples, historyBuf.getNumSamples());

        for (int ch = 0; ch < safeCh; ++ch) {
            auto* outPtr = buffer.getWritePointer (ch);
            auto* histPtr = historyBuf.getWritePointer (ch);
            for (int s = 0; s < usableSamples; ++s) {
                float inS = std::isfinite (outPtr[s]) ? outPtr[s] : 0.0f;
                float hS  = std::isfinite (histPtr[s]) ? histPtr[s] : 0.0f;
                float summed = inS + hS * fb;
                outPtr[s] = std::isfinite (summed) ? (ceilingLin * std::tanh (summed * invCeiling)) : 0.0f;
            }
            for (int s = usableSamples; s < numSamples; ++s) {
                float inS = std::isfinite (outPtr[s]) ? outPtr[s] : 0.0f;
                outPtr[s] = std::isfinite (inS) ? (ceilingLin * std::tanh (inS * invCeiling)) : 0.0f;
            }
            if (usableSamples > 0) {
                if (buffer.getNumChannels() > ch + retOffset)
                    historyBuf.copyFrom (ch, 0, buffer, ch + retOffset, 0, usableSamples);
                else
                    historyBuf.clear (ch, 0, usableSamples);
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
        o.writeFloat (feedbackParam->get());
        o.writeFloat (ceilingDbParam->get());
        o.writeBool (isStereo);
        o.writeString (userLabel);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (size < 4) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        *feedbackParam = in.readFloat();
        if (!in.isExhausted()) *ceilingDbParam = in.readFloat();
        if (!in.isExhausted()) isStereo = in.readBool();
        if (!in.isExhausted()) userLabel = in.readString();
    }
};
