/**
 * @file NoiseGateModule.h
 * @brief Built-in Mono/Stereo Noise Gate with external Sidechain Key detection and lookahead.
 *
 * Threading & RT Invariants:
 * - Signal path is strictly lock-free and allocation-free (1.5 ms delayBuf allocated in prepareToPlay()).
 * - Sidechain detector applies 1st-order HPF (20..500 Hz) + LPF (500..20 kHz) before envelope
 *   following (0.4 ms attack / 12 ms release) to reject pick noise and sub-rumble.
 * - Telemetry (currentGainDb, currentDetDb, gateState) is published via relaxed atomics for the 25 Hz Editor.
 */

#pragma once
#include <JuceHeader.h>

/// @brief Mono/Stereo Noise Gate with Sidechain Key bus, HPF/LPF sidechain filters, and 1.5 ms lookahead.
class NoiseGateProcessor : public juce::AudioProcessor
{
public:
    bool isStereo = true;
    juce::String userLabel;
    juce::AudioParameterFloat* thresholdParam  = nullptr;
    juce::AudioParameterFloat* hysteresisParam = nullptr;
    juce::AudioParameterFloat* reductionParam  = nullptr;
    juce::AudioParameterFloat* attackParam     = nullptr;
    juce::AudioParameterFloat* holdParam       = nullptr;
    juce::AudioParameterFloat* releaseParam    = nullptr;
    juce::AudioParameterFloat* scLowCutParam   = nullptr;
    juce::AudioParameterFloat* scHighCutParam  = nullptr;
    juce::AudioParameterBool*  lookaheadParam  = nullptr;

    std::atomic<float> currentGainDb { 0.0f };
    std::atomic<float> currentDetDb  { -100.0f };
    std::atomic<int>   gateState     { 0 };

    explicit NoiseGateProcessor (bool stereo = true)
        : AudioProcessor (BusesProperties()
            .withInput  ("Main In",   stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withInput  ("Sidechain", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)
            .withOutput ("Output",    stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)), isStereo (stereo)
    {
        addParameter (thresholdParam  = new juce::AudioParameterFloat (juce::ParameterID ("threshold",  1), "Threshold",  juce::NormalisableRange<float> (-90.0f,   0.0f, 0.5f),  -45.0f, juce::AudioParameterFloatAttributes().withLabel ("dB")));
        addParameter (hysteresisParam = new juce::AudioParameterFloat (juce::ParameterID ("hysteresis", 1), "Hysteresis", juce::NormalisableRange<float> (-20.0f,   0.0f, 0.5f),   -6.0f, juce::AudioParameterFloatAttributes().withLabel ("dB")));
        addParameter (reductionParam  = new juce::AudioParameterFloat (juce::ParameterID ("reduction",  1), "Reduction",  juce::NormalisableRange<float> (-100.0f,  0.0f, 1.0f), -100.0f, juce::AudioParameterFloatAttributes().withLabel ("dB")));
        addParameter (attackParam     = new juce::AudioParameterFloat (juce::ParameterID ("attack",     1), "Attack",     juce::NormalisableRange<float> (  0.1f,  50.0f, 0.1f),    0.5f, juce::AudioParameterFloatAttributes().withLabel ("ms")));
        addParameter (holdParam       = new juce::AudioParameterFloat (juce::ParameterID ("hold",       1), "Hold",       juce::NormalisableRange<float> (  0.0f, 500.0f, 1.0f),   40.0f, juce::AudioParameterFloatAttributes().withLabel ("ms")));
        addParameter (releaseParam    = new juce::AudioParameterFloat (juce::ParameterID ("release",    1), "Release",    juce::NormalisableRange<float> (  5.0f,1000.0f, 1.0f),  120.0f, juce::AudioParameterFloatAttributes().withLabel ("ms")));
        addParameter (scLowCutParam   = new juce::AudioParameterFloat (juce::ParameterID ("scLowCut",   1), "SC LowCut",  juce::NormalisableRange<float> ( 20.0f, 500.0f, 1.0f),   85.0f, juce::AudioParameterFloatAttributes().withLabel ("Hz")));
        addParameter (scHighCutParam  = new juce::AudioParameterFloat (juce::ParameterID ("scHighCut",  1), "SC HighCut", juce::NormalisableRange<float> (500.0f,20000.0f,10.0f),4500.0f, juce::AudioParameterFloatAttributes().withLabel ("Hz")));
        addParameter (lookaheadParam  = new juce::AudioParameterBool  (juce::ParameterID ("lookahead",  1), "Lookahead",  true));
    }

    const juce::String getName() const override { return (userLabel.isNotEmpty() ? (userLabel + " ") : "") + "Gate"; }

    void prepareToPlay (double sr, int bs) override
    {
        sampleRate = (sr > 8000.0) ? sr : 48000.0;
        int ch = isStereo ? 2 : 1;
        delaySamples = std::max (1, juce::roundToInt (sampleRate * 0.0015));
        setLatencySamples ((lookaheadParam != nullptr && lookaheadParam->get()) ? delaySamples : 0);
        delayBuf.setSize (ch, delaySamples + std::max (512, bs));
        delayBuf.clear();
        delayWritePos = 0; envLinear = 0.0f; gainLinear = 0.0f; holdSamplesLeft = 0;
        isOpen = false; scHpMem = 0.0; scLpMem = 0.0;
    }
    void releaseResources() override { delayBuf.clear(); }
    bool isBusesLayoutSupported (const BusesLayout&) const override { return true; }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        int numSamples = buffer.getNumSamples(), numCh = buffer.getNumChannels();
        int activeCh = isStereo ? std::min (2, numCh) : std::min (1, numCh);
        int scOffset = isStereo ? 2 : 1;
        if (numSamples <= 0 || activeCh <= 0) return;

        // Auto-detect external Sidechain Key bus: fall back to Main In if nothing is wired/active on SC.
        bool hasSidechainSignal = false;
        if (numCh > scOffset)
            for (int c = 0; c < activeCh; ++c)
                if (numCh > c + scOffset && buffer.getMagnitude (c + scOffset, 0, numSamples) > 1e-7f) { hasSidechainSignal = true; break; }

        float threshLin = juce::Decibels::decibelsToGain (thresholdParam->get());
        float closeLin  = juce::Decibels::decibelsToGain (thresholdParam->get() + std::min (0.0f, hysteresisParam->get()));
        float redDb     = reductionParam->get();
        float minGain   = (redDb <= -99.5f) ? 0.0f : juce::Decibels::decibelsToGain (redDb);

        double dt = 1.0 / sampleRate;
        float atkCoeff = 1.0f - std::exp (- (float) dt / std::max (0.00005f, attackParam->get() * 0.001f));
        float relCoeff = 1.0f - std::exp (- (float) dt / std::max (0.001f,   releaseParam->get() * 0.001f));
        float detAtk   = 1.0f - std::exp (- (float) dt / 0.0004f);
        float detRel   = 1.0f - std::exp (- (float) dt / 0.012f);
        int holdTotal  = juce::roundToInt (sampleRate * std::max (0.0f, holdParam->get() * 0.001f));

        double fLo = juce::jlimit (20.0, 500.0, (double) scLowCutParam->get());
        double fHi = juce::jlimit (500.0, 20000.0, (double) scHighCutParam->get());
        double aHp = (1.0 / (2.0 * 3.141592653589793 * fLo)) / ((1.0 / (2.0 * 3.141592653589793 * fLo)) + dt);
        double wLp = 2.0 * 3.141592653589793 * fHi * dt;
        double aLp = wLp / (1.0 + wLp);

        bool useLookahead = lookaheadParam->get();
        int targetLat = useLookahead ? delaySamples : 0;
        if (getLatencySamples() != targetLat) setLatencySamples (targetLat);
        int ringLen = delayBuf.getNumSamples();
        float peakDet = 0.0f;

        for (int s = 0; s < numSamples; ++s) {
            float keySample = 0.0f;
            for (int c = 0; c < activeCh; ++c) {
                float v = hasSidechainSignal ? buffer.getSample (c + scOffset, s) : buffer.getSample (c, s);
                if (std::abs (v) > std::abs (keySample)) keySample = v;
            }
            double hp = (double) keySample - scHpMem;
            scHpMem = (double) keySample * (1.0 - aHp) + scHpMem * aHp;
            scLpMem += aLp * (hp - scLpMem);
            float filteredDet = (float) std::abs (scLpMem);

            envLinear += ((filteredDet > envLinear) ? detAtk : detRel) * (filteredDet - envLinear);
            peakDet = std::max (peakDet, envLinear);

            // Hysteresis state machine: opens above threshold, stays open while above threshold + hysteresis
            // or while holdSamplesLeft > 0, preventing chatter on decaying guitar chords.
            if (!isOpen) {
                if (envLinear >= threshLin) { isOpen = true; holdSamplesLeft = holdTotal; }
            } else {
                if (envLinear >= closeLin) holdSamplesLeft = holdTotal;
                else if (holdSamplesLeft > 0) --holdSamplesLeft;
                else isOpen = false;
            }

            float targetGain = isOpen ? 1.0f : minGain;
            gainLinear += ((targetGain > gainLinear) ? atkCoeff : relCoeff) * (targetGain - gainLinear);

            for (int c = 0; c < activeCh; ++c) {
                float dryIn = buffer.getSample (c, s);
                float audioToGate = dryIn;
                if (useLookahead && ringLen > delaySamples) {
                    delayBuf.setSample (c, delayWritePos, dryIn);
                    int readPos = (delayWritePos - delaySamples + ringLen) % ringLen;
                    audioToGate = delayBuf.getSample (c, readPos);
                }
                buffer.setSample (c, s, audioToGate * gainLinear);
            }
            if (ringLen > 0) delayWritePos = (delayWritePos + 1) % ringLen;
        }

        currentDetDb.store (peakDet > 1e-6f ? juce::Decibels::gainToDecibels (peakDet) : -100.0f, std::memory_order_relaxed);
        currentGainDb.store (gainLinear > 1e-6f ? juce::Decibels::gainToDecibels (gainLinear) : -100.0f, std::memory_order_relaxed);
        gateState.store (isOpen ? (envLinear >= closeLin ? 1 : 2) : 0, std::memory_order_relaxed);
    }
    struct Editor : public juce::AudioProcessorEditor, private juce::Timer
    {
        NoiseGateProcessor& ng;
        juce::Slider thrKnob, hysKnob, redKnob, atkKnob, hldKnob, relKnob, loCutKnob, hiCutKnob;
        juce::Label thrLbl { {}, "Threshold" }, hysLbl { {}, "Hysteresis" }, redLbl { {}, "Reduction" },
                    atkLbl { {}, "Attack" }, hldLbl { {}, "Hold" }, relLbl { {}, "Release" },
                    loLbl { {}, "SC LowCut" }, hiLbl { {}, "SC HighCut" };
        juce::ToggleButton lookBtn { "Lookahead (1.5 ms)" };

        explicit Editor (NoiseGateProcessor& p) : AudioProcessorEditor (&p), ng (p)
        {
            auto setupK = [&](juce::Slider& k, juce::Label& l, const juce::String& suf, juce::AudioParameterFloat* param) {
                l.setJustificationType (juce::Justification::centred);
                l.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f).withStyle ("Bold")));
                addAndMakeVisible (l);
                k.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                k.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 64, 16);
                auto rng = param->getNormalisableRange();
                k.setRange (rng.start, rng.end, rng.interval);
                k.setTextValueSuffix (suf);
                k.setValue (param->get(), juce::dontSendNotification);
                k.onDragStart   = [param]() { param->beginChangeGesture(); };
                k.onValueChange = [&k, param]() { param->setValueNotifyingHost (param->convertTo0to1 ((float) k.getValue())); };
                k.onDragEnd     = [param]() { param->endChangeGesture(); };
                addAndMakeVisible (k);
            };
            setupK (thrKnob,   thrLbl, " dB", ng.thresholdParam);
            setupK (hysKnob,   hysLbl, " dB", ng.hysteresisParam);
            setupK (redKnob,   redLbl, " dB", ng.reductionParam);
            setupK (atkKnob,   atkLbl, " ms", ng.attackParam);
            setupK (hldKnob,   hldLbl, " ms", ng.holdParam);
            setupK (relKnob,   relLbl, " ms", ng.releaseParam);
            setupK (loCutKnob, loLbl, " Hz", ng.scLowCutParam);
            setupK (hiCutKnob, hiLbl, " Hz", ng.scHighCutParam);

            lookBtn.setToggleState (ng.lookaheadParam->get(), juce::dontSendNotification);
            lookBtn.onClick = [this]() {
                ng.lookaheadParam->beginChangeGesture();
                ng.lookaheadParam->setValueNotifyingHost (lookBtn.getToggleState() ? 1.0f : 0.0f);
                ng.lookaheadParam->endChangeGesture();
            };
            addAndMakeVisible (lookBtn);

            setSize (476, 265);
            startTimerHz (25);
        }
        ~Editor() override { stopTimer(); ng.editorBeingDeleted (this); }
        void timerCallback() override
        {
            if (!thrKnob.isMouseButtonDown())   thrKnob.setValue   (ng.thresholdParam->get(),  juce::dontSendNotification);
            if (!hysKnob.isMouseButtonDown())   hysKnob.setValue   (ng.hysteresisParam->get(), juce::dontSendNotification);
            if (!redKnob.isMouseButtonDown())   redKnob.setValue   (ng.reductionParam->get(),  juce::dontSendNotification);
            if (!atkKnob.isMouseButtonDown())   atkKnob.setValue   (ng.attackParam->get(),     juce::dontSendNotification);
            if (!hldKnob.isMouseButtonDown())   hldKnob.setValue   (ng.holdParam->get(),       juce::dontSendNotification);
            if (!relKnob.isMouseButtonDown())   relKnob.setValue   (ng.releaseParam->get(),    juce::dontSendNotification);
            if (!loCutKnob.isMouseButtonDown()) loCutKnob.setValue (ng.scLowCutParam->get(),   juce::dontSendNotification);
            if (!hiCutKnob.isMouseButtonDown()) hiCutKnob.setValue (ng.scHighCutParam->get(),  juce::dontSendNotification);
            lookBtn.setToggleState (ng.lookaheadParam->get(), juce::dontSendNotification);
            repaint();
        }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff14171e));
            auto top = getLocalBounds().reduced (14, 10).removeFromTop (28);
            int st = ng.gateState.load (std::memory_order_relaxed);
            juce::Colour stCol = (st == 1) ? juce::Colour (0xff2ec4b6) : ((st == 2) ? juce::Colour (0xffff9f1c) : juce::Colour (0xffe04f3e));
            juce::String stTxt = (st == 1) ? "OPEN" : ((st == 2) ? "HOLD" : "CLOSED");

            g.setColour (stCol);
            g.fillEllipse ((float) top.getX(), (float) top.getY() + 6.0f, 12.0f, 12.0f);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
            g.drawText (stTxt, top.getX() + 18, top.getY(), 75, 24, juce::Justification::centredLeft);

            float grDb = ng.currentGainDb.load (std::memory_order_relaxed);
            float grNorm = juce::jlimit (0.0f, 1.0f, -grDb / 60.0f);
            auto grRect = juce::Rectangle<float> ((float) top.getX() + 92.0f, (float) top.getY() + 6.0f, 165.0f, 12.0f);
            g.setColour (juce::Colour (0xff0b0d11)); g.fillRoundedRectangle (grRect, 3.0f);
            if (grNorm > 0.005f) {
                g.setColour (juce::Colour (0xff1e4e79));
                g.fillRoundedRectangle (grRect.withX (grRect.getRight() - grRect.getWidth() * grNorm).withWidth (grRect.getWidth() * grNorm), 3.0f);
            }
            g.setColour (juce::Colours::lightgrey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f)));
            g.drawText ("GR " + juce::String (grDb, 1) + " dB", grRect.toNearestInt(), juce::Justification::centred);
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (12, 10);
            auto top = r.removeFromTop (28);
            lookBtn.setBounds (top.removeFromRight (152));
            r.removeFromTop (8);

            auto row1 = r.removeFromTop (102);
            int cw = row1.getWidth() / 4;
            auto place = [&](juce::Label& l, juce::Slider& k, juce::Rectangle<int> cell) {
                l.setBounds (cell.removeFromTop (16));
                k.setBounds (cell);
            };
            place (thrLbl, thrKnob, row1.removeFromLeft (cw));
            place (hysLbl, hysKnob, row1.removeFromLeft (cw));
            place (redLbl, redKnob, row1.removeFromLeft (cw));
            place (atkLbl, atkKnob, row1);

            r.removeFromTop (8);
            auto row2 = r.removeFromTop (102);
            place (hldLbl, hldKnob,   row2.removeFromLeft (cw));
            place (relLbl, relKnob,   row2.removeFromLeft (cw));
            place (loLbl,  loCutKnob, row2.removeFromLeft (cw));
            place (hiLbl,  hiCutKnob, row2);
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
        o.writeBool (isStereo); o.writeString (userLabel);
        o.writeFloat (thresholdParam->get()); o.writeFloat (hysteresisParam->get()); o.writeFloat (reductionParam->get());
        o.writeFloat (attackParam->get()); o.writeFloat (holdParam->get()); o.writeFloat (releaseParam->get());
        o.writeFloat (scLowCutParam->get()); o.writeFloat (scHighCutParam->get()); o.writeBool (lookaheadParam->get());
    }
    void setStateInformation (const void* data, int size) override
    {
        if (size < 4) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        isStereo = in.readBool(); userLabel = in.readString();
        if (in.getNumBytesRemaining() < 32) return;
        *thresholdParam  = in.readFloat(); *hysteresisParam = in.readFloat(); *reductionParam  = in.readFloat();
        *attackParam     = in.readFloat(); *holdParam       = in.readFloat(); *releaseParam    = in.readFloat();
        *scLowCutParam   = in.readFloat(); *scHighCutParam  = in.readFloat();
        if (!in.isExhausted()) *lookaheadParam = in.readBool();
    }

private:
    double sampleRate = 48000.0;
    juce::AudioBuffer<float> delayBuf;
    int delaySamples = 72, delayWritePos = 0, holdSamplesLeft = 0;
    float envLinear = 0.0f, gainLinear = 0.0f;
    bool isOpen = false;
    double scHpMem = 0.0, scLpMem = 0.0;
};
