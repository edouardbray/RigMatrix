/**
 * @file ClickModule.h
 * @brief Global mono metronome (sine / woodblock / cowbell) locked to MasterTempoEngine::ppqPosition.
 *
 * Threading & Sync Invariants:
 * - When !isDrivenByTrack, compensates -n * beatsPerSample because MasterTempoEngine::advanceBlock()
 *   executes before the graph — keeping Beat 1 strictly identical to Looper6Processor (0 sample drift).
 * - Publishes timeSigNum/timeSigDen to MasterTempoEngine whenever no BackingTrack is driving.
 * - Synthesizes pure analytical sine-partial envelopes (zero allocations, constant CPU).
 */

#pragma once
#include <JuceHeader.h>
#include "RigMatrixEngine.h"

/// @brief Lock-free global click generator (Soft Sine, Woodblock, Cowbell) with beat-1 accent.
class ClickProcessor : public juce::AudioProcessor
{
public:
    juce::String userLabel;
    MasterTempoEngine* tempoPtr = nullptr;

    // Arbitrage externe (StageNetworkSync Slave / BackingTrack / Looper)
    std::atomic<bool> externalClockLocked    { false };
    std::atomic<bool> externalMasterActive   { false };
    std::atomic<double> externalBpm          { 120.0 };
    std::atomic<int> externalNum             { 4 };
    std::atomic<int> externalDen             { 2 };
    std::atomic<uint32_t> externalBeatSerial { 0 };
    std::atomic<int> externalBeatIndex       { 0 };

    // Publish local beat index/serial for the Stage Network Master beacon
    std::atomic<uint32_t> emittedBeatSerial  { 0 };
    std::atomic<int> emittedBeatIndex        { 0 };

    juce::AudioParameterInt*   numParam       = nullptr;
    juce::AudioParameterInt*   denParam       = nullptr;
    juce::AudioParameterInt*   timbreParam    = nullptr; // 0=Soft Sine, 1=Woodblock, 2=Cowbell
    juce::AudioParameterFloat* normFreqParam  = nullptr;
    juce::AudioParameterFloat* normVolParam   = nullptr;
    juce::AudioParameterFloat* accFreqParam   = nullptr;
    juce::AudioParameterFloat* accVolParam    = nullptr;
    juce::AudioParameterFloat* masterVolParam = nullptr;
    std::atomic<int> currentBeatDisplay { -1 };

    ClickProcessor()
        : AudioProcessor (BusesProperties().withOutput ("Out", juce::AudioChannelSet::mono(), true))
    {
        addParameter (numParam       = new juce::AudioParameterInt   (juce::ParameterID ("clkNum",    1), "Beats/Bar",   1, 32, 4));
        addParameter (denParam       = new juce::AudioParameterInt   (juce::ParameterID ("clkDen",    1), "Beat Unit",   0, 4,  2));
        addParameter (timbreParam    = new juce::AudioParameterInt   (juce::ParameterID ("clkTimbre", 1), "Timbre",      0, 2,  1));
        addParameter (normFreqParam  = new juce::AudioParameterFloat (juce::ParameterID ("clkNFreq",  1), "Normal Freq", juce::NormalisableRange<float> (250.0f, 3500.0f, 1.0f, 0.4f),  800.0f));
        addParameter (normVolParam   = new juce::AudioParameterFloat (juce::ParameterID ("clkNVol",   1), "Normal Vol",  juce::NormalisableRange<float> (-60.0f,   6.0f, 0.1f, 1.6f),  -6.0f));
        addParameter (accFreqParam   = new juce::AudioParameterFloat (juce::ParameterID ("clkAFreq",  1), "Accent Freq", juce::NormalisableRange<float> (250.0f, 3500.0f, 1.0f, 0.4f), 1600.0f));
        addParameter (accVolParam    = new juce::AudioParameterFloat (juce::ParameterID ("clkAVol",   1), "Accent Vol",  juce::NormalisableRange<float> (-60.0f,   6.0f, 0.1f, 1.6f),   0.0f));
        addParameter (masterVolParam = new juce::AudioParameterFloat (juce::ParameterID ("clkMVol",   1), "Master Vol",  juce::NormalisableRange<float> (-60.0f,   6.0f, 0.1f, 1.6f),  -6.0f));
    }

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "Click"; }
    void prepareToPlay (double sr, int) override { sampleRate = (sr > 8000.0) ? sr : 48000.0; resetDownbeat(); }
    void releaseResources() override { currentBeatDisplay.store (-1, std::memory_order_relaxed); }
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }
    void resetDownbeat() noexcept { needReset = true; envSamplesLeft = 0; currentBeatDisplay.store (-1, std::memory_order_relaxed); }
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        int n = buffer.getNumSamples();
        buffer.clear();
        if (n <= 0 || buffer.getNumChannels() <= 0) return;

        bool extLock = externalClockLocked.load (std::memory_order_relaxed);
        float mDb = masterVolParam->get();
        float masterLin = (mDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (mDb);
        auto* out = buffer.getWritePointer (0);

        if (extLock) {
            // Dummy Slave mode: strictly follows the Master's active state and beat pulses (zero drift)
            bool masterOn = externalMasterActive.load (std::memory_order_relaxed);
            uint32_t bSer = externalBeatSerial.load (std::memory_order_relaxed);
            if (!masterOn) {
                currentBeatDisplay.store (-1, std::memory_order_relaxed);
            } else if (bSer != lastHandledExtTick) {
                lastHandledExtTick = bSer;
                triggerBeat (externalBeatIndex.load (std::memory_order_relaxed));
            }
            for (int s = 0; s < n; ++s) {
                if (envSamplesLeft > 0) {
                    float env = (float) envSamplesLeft / (float) std::max (1, envTotalSamples);
                    env *= env;
                    double w = 2.0 * 3.14159265358979323846 * oscFreq / sampleRate;
                    double sig = std::sin (oscPhase);
                    int tmb = timbreParam->get();
                    if (tmb == 1)      sig = 0.75 * std::sin (oscPhase) + 0.25 * std::sin (oscPhase * 2.75);
                    else if (tmb == 2) sig = 0.60 * std::sin (oscPhase) + 0.40 * std::sin (oscPhase * 1.48);
                    out[s] = (float) (sig * env * oscGain * masterLin);
                    oscPhase += w;
                    --envSamplesLeft;
                }
            }
            return;
        }

        double bpm = (tempoPtr != nullptr) ? juce::jlimit (40.0, 300.0, tempoPtr->bpm.load (std::memory_order_relaxed)) : 120.0;
        bool trackLocked = (tempoPtr != nullptr && tempoPtr->isDrivenByTrack.load (std::memory_order_relaxed));
        int denIdx = trackLocked
            ? juce::jlimit (0, 4, tempoPtr->timeSigDen.load (std::memory_order_relaxed))
            : juce::jlimit (0, 4, denParam->get());
        int beatsPerBar = trackLocked
            ? juce::jlimit (1, 32, tempoPtr->timeSigNum.load (std::memory_order_relaxed))
            : juce::jlimit (1, 32, numParam->get());
        static const double unitMults[5] = { 0.25, 0.5, 1.0, 2.0, 4.0 };
        double mult = unitMults[denIdx];
        double unitPerSample = ((bpm * mult) / 60.0) / sampleRate;

        const bool clockLocked = (tempoPtr != nullptr);
        if (tempoPtr != nullptr && !trackLocked) {
            tempoPtr->timeSigNum.store (beatsPerBar, std::memory_order_relaxed);
            tempoPtr->timeSigDen.store (denIdx, std::memory_order_relaxed);
            trackSigNum = beatsPerBar;
            trackSigDen = denIdx;
            barOriginBeat = 0;
        }
        const double beatsPerSample = (bpm / 60.0) / sampleRate;
        const double basePpq = clockLocked
            ? (trackLocked
                ? tempoPtr->ppqPosition.load (std::memory_order_relaxed)
                : std::max (0.0, tempoPtr->ppqPosition.load (std::memory_order_relaxed) - (double) n * beatsPerSample))
            : 0.0;
        if (trackLocked && (beatsPerBar != trackSigNum || denIdx != trackSigDen)) {
            // Re-anchor Beat 1 cleanly on mid-song meter transitions (e.g. 4/4 -> 3/4)
            trackSigNum = beatsPerBar;
            trackSigDen = denIdx;
            barOriginBeat = (int) std::llround (basePpq * mult);
        }
        if (needReset) {
            phaseUnits = clockLocked ? (basePpq * mult) : 0.0;
            beatCounter = ((int) std::floor (phaseUnits) - barOriginBeat) % beatsPerBar;
            if (beatCounter < 0) beatCounter += beatsPerBar;
            if (!clockLocked)
                triggerBeat (beatCounter);
            needReset = false;
        }

        double baseTrackUnits = clockLocked ? (basePpq * mult) : 0.0;
        for (int s = 0; s < n; ++s) {
            if (envSamplesLeft > 0) {
                float env = (float) envSamplesLeft / (float) std::max (1, envTotalSamples);
                env *= env;
                double w = 2.0 * 3.14159265358979323846 * oscFreq / sampleRate;
                double sig = std::sin (oscPhase);
                int tmb = timbreParam->get();
                if (tmb == 1)      sig = 0.75 * std::sin (oscPhase) + 0.25 * std::sin (oscPhase * 2.75); // Woodblock
                else if (tmb == 2) sig = 0.60 * std::sin (oscPhase) + 0.40 * std::sin (oscPhase * 1.48); // Cowbell
                out[s] = (float) (sig * env * oscGain * masterLin);
                oscPhase += w;
                --envSamplesLeft;
            }
            double prev = phaseUnits;
            phaseUnits = clockLocked ? (baseTrackUnits + (double) (s + 1) * unitPerSample) : (phaseUnits + unitPerSample);
            if ((int) std::floor (phaseUnits) > (int) std::floor (prev)) {
                beatCounter = ((int) std::floor (phaseUnits) - barOriginBeat) % beatsPerBar;
                if (beatCounter < 0) beatCounter += beatsPerBar;
                triggerBeat (beatCounter);
            }
        }
    }
    struct Editor : public juce::AudioProcessorEditor, private juce::Timer
    {
        ClickProcessor& clk;
        juce::Label sigLbl { {}, "Time Signature:" }, slashLbl { {}, "/" }, tmbLbl { {}, "Timbre:" };
        juce::ComboBox numBox, denBox, tmbBox;
        juce::Slider nFreqKnob, nVolKnob, aFreqKnob, aVolKnob, mVolKnob;
        juce::Label nFreqLbl { {}, "Normal Freq" }, nVolLbl { {}, "Normal Vol" },
                    aFreqLbl { {}, "Accent Freq" }, aVolLbl { {}, "Accent Vol" }, mVolLbl { {}, "Master Vol" };

        explicit Editor (ClickProcessor& p) : AudioProcessorEditor (&p), clk (p)
        {
            for (int i = 1; i <= 32; ++i) numBox.addItem (juce::String (i), i);
            numBox.setSelectedId (clk.numParam->get(), juce::dontSendNotification);
            numBox.onChange = [this]() { *clk.numParam = numBox.getSelectedId(); clk.resetDownbeat(); };

            const char* units[5] = { "1 (Whole)", "2 (Half)", "4 (Quarter)", "8 (Eighth)", "16 (Sixteenth)" };
            for (int i = 0; i < 5; ++i) denBox.addItem (units[i], i + 1);
            denBox.setSelectedId (clk.denParam->get() + 1, juce::dontSendNotification);
            denBox.onChange = [this]() { *clk.denParam = denBox.getSelectedId() - 1; clk.resetDownbeat(); };

            tmbBox.addItem ("Soft Sine", 1); tmbBox.addItem ("Woodblock", 2); tmbBox.addItem ("Cowbell", 3);
            tmbBox.setSelectedId (clk.timbreParam->get() + 1, juce::dontSendNotification);
            tmbBox.onChange = [this]() { *clk.timbreParam = tmbBox.getSelectedId() - 1; };

            slashLbl.setJustificationType (juce::Justification::centred);
            addAndMakeVisible (sigLbl); addAndMakeVisible (numBox); addAndMakeVisible (slashLbl); addAndMakeVisible (denBox);
            addAndMakeVisible (tmbLbl); addAndMakeVisible (tmbBox);

            auto setupK = [&](juce::Slider& k, juce::Label& l, const juce::String& suf, juce::AudioParameterFloat* prm) {
                l.setJustificationType (juce::Justification::centred);
                l.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f).withStyle ("Bold")));
                addAndMakeVisible (l);
                k.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                k.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 64, 17);
                auto rng = prm->getNormalisableRange();
                k.setRange (rng.start, rng.end, rng.interval);
                k.setSkewFactor (rng.skew);
                k.setTextValueSuffix (suf);
                k.setValue (prm->get(), juce::dontSendNotification);
                k.onDragStart   = [prm]() { prm->beginChangeGesture(); };
                k.onValueChange = [&k, prm]() { prm->setValueNotifyingHost (prm->convertTo0to1 ((float) k.getValue())); };
                k.onDragEnd     = [prm]() { prm->endChangeGesture(); };
                addAndMakeVisible (k);
            };
            setupK (nFreqKnob, nFreqLbl, " Hz", clk.normFreqParam);
            setupK (nVolKnob,  nVolLbl,  " dB", clk.normVolParam);
            setupK (aFreqKnob, aFreqLbl, " Hz", clk.accFreqParam);
            setupK (aVolKnob,  aVolLbl,  " dB", clk.accVolParam);
            setupK (mVolKnob,  mVolLbl,  " dB", clk.masterVolParam);

            setSize (520, 228);
            startTimerHz (24);
        }
        ~Editor() override { stopTimer(); clk.editorBeingDeleted (this); }
        void timerCallback() override
        {
            bool locked = clk.externalClockLocked.load (std::memory_order_relaxed);
            numBox.setEnabled (!locked);
            denBox.setEnabled (!locked);
            if (!nFreqKnob.isMouseButtonDown()) nFreqKnob.setValue (clk.normFreqParam->get(),  juce::dontSendNotification);
            if (!nVolKnob.isMouseButtonDown())  nVolKnob.setValue  (clk.normVolParam->get(),   juce::dontSendNotification);
            if (!aFreqKnob.isMouseButtonDown()) aFreqKnob.setValue (clk.accFreqParam->get(),   juce::dontSendNotification);
            if (!aVolKnob.isMouseButtonDown())  aVolKnob.setValue  (clk.accVolParam->get(),    juce::dontSendNotification);
            if (!mVolKnob.isMouseButtonDown())  mVolKnob.setValue  (clk.masterVolParam->get(), juce::dontSendNotification);
            int dispNum = locked ? clk.externalNum.load (std::memory_order_relaxed) : clk.numParam->get();
            int dispDen = locked ? clk.externalDen.load (std::memory_order_relaxed) : clk.denParam->get();
            numBox.setSelectedId (dispNum, juce::dontSendNotification);
            denBox.setSelectedId (dispDen + 1, juce::dontSendNotification);
            repaint (0, 0, getWidth(), 44);
        }
        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff14171e));
            int beat = clk.currentBeatDisplay.load (std::memory_order_relaxed);
            bool locked = clk.externalClockLocked.load (std::memory_order_relaxed);
            int totalBeats = locked ? clk.externalNum.load (std::memory_order_relaxed) : clk.numParam->get();
            bool isAcc = (beat == 0);
            g.setColour (beat >= 0 ? (isAcc ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6)) : juce::Colour (0xff262b36));
            g.fillEllipse (14.0f, 13.0f, 16.0f, 16.0f);
            g.setColour (juce::Colours::white);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (13.0f).withStyle ("Bold")));
            juce::String status = beat >= 0 ? ("Beat " + juce::String (beat + 1) + " / " + juce::String (totalBeats)) : "Click Ready (Bypassed)";
            if (locked) status += "  [SYNC LOCKED]";
            g.drawText (status, 38, 10, 260, 22, juce::Justification::centredLeft);
        }
        void resized() override
        {
            auto r = getLocalBounds().reduced (14, 10);
            auto top = r.removeFromTop (24);
            tmbBox.setBounds (top.removeFromRight (115));
            tmbLbl.setBounds (top.removeFromRight (54));
            r.removeFromTop (10);
            auto sigRow = r.removeFromTop (24);
            sigLbl.setBounds (sigRow.removeFromLeft (105));
            numBox.setBounds (sigRow.removeFromLeft (64));
            slashLbl.setBounds (sigRow.removeFromLeft (20));
            denBox.setBounds (sigRow.removeFromLeft (120));
            r.removeFromTop (12);
            int cw = r.getWidth() / 5;
            auto place = [&](juce::Label& l, juce::Slider& k, juce::Rectangle<int> cell) { l.setBounds (cell.removeFromTop (16)); k.setBounds (cell); };
            place (nFreqLbl, nFreqKnob, r.removeFromLeft (cw));
            place (nVolLbl,  nVolKnob,  r.removeFromLeft (cw));
            place (aFreqLbl, aFreqKnob, r.removeFromLeft (cw));
            place (aVolLbl,  aVolKnob,  r.removeFromLeft (cw));
            place (mVolLbl,  mVolKnob,  r);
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
        o.writeString (userLabel); o.writeInt (numParam->get()); o.writeInt (denParam->get()); o.writeInt (timbreParam->get());
        o.writeFloat (normFreqParam->get()); o.writeFloat (normVolParam->get());
        o.writeFloat (accFreqParam->get());  o.writeFloat (accVolParam->get()); o.writeFloat (masterVolParam->get());
    }
    void setStateInformation (const void* data, int size) override
    {
        if (size < 4) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        userLabel = in.readString();
        if (in.getNumBytesRemaining() < 28) return;
        *numParam = in.readInt(); *denParam = in.readInt(); *timbreParam = in.readInt();
        *normFreqParam = in.readFloat(); *normVolParam = in.readFloat();
        *accFreqParam  = in.readFloat(); *accVolParam  = in.readFloat();
        if (!in.isExhausted()) *masterVolParam = in.readFloat();
    }

private:
    void triggerBeat (int beatIdx) noexcept
    {
        bool isAcc = (beatIdx == 0);
        oscFreq = isAcc ? accFreqParam->get() : normFreqParam->get();
        float db = isAcc ? accVolParam->get() : normVolParam->get();
        oscGain = (db <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (db);
        oscPhase = 0.0;
        envTotalSamples = std::max (64, juce::roundToInt (sampleRate * 0.032));
        envSamplesLeft = envTotalSamples;
        currentBeatDisplay.store (beatIdx, std::memory_order_relaxed);
        emittedBeatIndex.store (beatIdx, std::memory_order_relaxed);
        emittedBeatSerial.fetch_add (1, std::memory_order_relaxed);
    }
    double sampleRate = 48000.0, phaseUnits = 0.0, oscPhase = 0.0, oscFreq = 800.0;
    float oscGain = 0.5f;
    int beatCounter = 0, envSamplesLeft = 0, envTotalSamples = 1500;
    int trackSigNum = 4, trackSigDen = 2, barOriginBeat = 0;
    uint32_t lastHandledExtTick = 0;
    bool needReset = true;
};
