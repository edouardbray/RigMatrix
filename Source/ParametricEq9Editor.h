/**
 * @file ParametricEq9Editor.h
 * @brief Message-Thread interactive dark-studio editor for ParametricEq9.
 *        Features a live FFT spectrum analyzer, draggable band nodes, mouse-wheel Q adjustment,
 *        double-click band bypass toggle, and reusable hardware output-EQ profile persistence.
 */

#pragma once
#include <JuceHeader.h>
#include "ParametricEq9.h"
#include "MatrixMixerModule.h"

/// @brief Saved Global Output EQ hardware profile (e.g., FRFR, Wedge, Studio).
struct EqHardwareProfile
{
    juce::String name { "Flat / Default" };
    std::unique_ptr<juce::XmlElement> eqXml;
};

/// @brief Interactive frequency-response and FFT UI for ParametricEq9Core / Global Output EQ.
class ParametricEq9Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    ParametricEq9Core& eqCore;
    ParametricEq9Processor* eqProcessor = nullptr;
    juce::AudioParameterFloat* linkedGainParam = nullptr;
    std::vector<EqHardwareProfile>* profilesPtr = nullptr;
    std::function<void()> onStateChanged, onProfilesSaved;
    int selectedBand = 2;
    int draggingBand = -1;

    static juce::Colour getBandColour (int idx)
    {
        static const juce::uint32 cols[9] = {
            0xffe04f3e, // 1: LC (Corail)
            0xffff9f1c, // 2: LS (Ambre)
            0xffe9c46a, // 3: B1 (Jaune or)
            0xff38b000, // 4: B2 (Vert)
            0xff2ec4b6, // 5: B3 (Turquoise)
            0xff00b4d8, // 6: B4 (Cyan)
            0xff4ea8de, // 7: B5 (Bleu)
            0xff9b5de5, // 8: HS (Violet)
            0xfff15bb5  // 9: HC (Magenta)
        };
        return juce::Colour (cols[juce::jlimit (0, 8, idx)]);
    }

    ParametricEq9Editor (ParametricEq9Core& core,
                         ParametricEq9Processor* procOwner = nullptr,
                         juce::AudioParameterFloat* gainParam = nullptr,
                         std::vector<EqHardwareProfile>* hwProfiles = nullptr,
                         std::function<void()> onChanged = nullptr,
                         std::function<void()> onProfSaved = nullptr)
        : AudioProcessorEditor (procOwner),
          eqCore (core), eqProcessor (procOwner), linkedGainParam (gainParam), profilesPtr (hwProfiles),
          onStateChanged (std::move (onChanged)), onProfilesSaved (std::move (onProfSaved)),
          forwardFFT (ParametricEq9Core::fftOrder),
          window (ParametricEq9Core::fftSize, juce::dsp::WindowingFunction<float>::hann)
    {
        outGainKnob.onDragStart = [this]() { if (linkedGainParam != nullptr) linkedGainParam->beginChangeGesture(); };
        outGainKnob.onDragEnd   = [this]() { if (linkedGainParam != nullptr) linkedGainParam->endChangeGesture(); };        
        bypassAllBtn.setClickingTogglesState (true);
        bypassAllBtn.setToggleState (eqCore.globalBypass.load(), juce::dontSendNotification);
        bypassAllBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffe04f3e));
        bypassAllBtn.onClick = [this]() {
            eqCore.globalBypass.store (bypassAllBtn.getToggleState(), std::memory_order_relaxed);
            notifyChanged();
            repaint();
        };
        addAndMakeVisible (bypassAllBtn);

        flatBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
        flatBtn.onClick = [this]() {
            eqCore.resetDefaults();
            if (eqProcessor != nullptr) eqProcessor->syncParamsFromCore();
            else if (linkedGainParam != nullptr) *linkedGainParam = 0.0f;
            syncControlsFromBand();
            notifyChanged();
            repaint();
        };
        addAndMakeVisible (flatBtn);
                const char* shortNames[9] = { "1:LC", "2:LS", "3:B1", "4:B2", "5:B3", "6:B4", "7:B5", "8:HS", "9:HC" };
        for (int i = 0; i < 9; ++i) {
            auto* b = bandSelectBtns.add (new juce::TextButton (shortNames[i]));
            b->onClick = [this, i]() { selectedBand = i; syncControlsFromBand(); repaint(); };
            addAndMakeVisible (b);
        }

        bandEnableBtn.setClickingTogglesState (true);
        bandEnableBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
        bandEnableBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
        bandEnableBtn.onClick = [this]() {
            eqCore.bands[(size_t) selectedBand].enabled = bandEnableBtn.getToggleState();
            eqCore.updateBandFilter (selectedBand);
            pushBandToHostParams (selectedBand, false, false, false, true);
            syncControlsFromBand(); notifyChanged(); repaint();
        };
        addAndMakeVisible (bandEnableBtn);

        auto setupKnob = [&](juce::Slider& s, juce::Label& l, double minV, double maxV, double skew, int decimals) {
            l.setJustificationType (juce::Justification::centred);
            l.setFont (juce::Font (juce::FontOptions().withPointHeight (11.0f).withStyle ("Bold")));
            l.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
            addAndMakeVisible (l);
            s.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 68, 17);
            s.setRange (minV, maxV, decimals == 1 ? 0.1 : 0.01);
            s.setNumDecimalPlacesToDisplay (decimals);
            if (skew != 1.0) s.setSkewFactor (skew);
            addAndMakeVisible (s);
        };
        setupKnob (freqKnob, freqLbl, 20.0, 20000.0, 0.25, 1);
        freqKnob.onValueChange = [this]() {
            auto& bp = eqCore.bands[(size_t) selectedBand];
            bp.freqHz = (float) freqKnob.getValue();
            bp.enabled = true;
            eqCore.updateBandFilter (selectedBand);
            pushBandToHostParams (selectedBand, true, false, false, false);
            syncControlsFromBand(); notifyChanged(); repaint();
        };
        gainKnob.setLookAndFeel (&bipolarGainLnf);
        setupKnob (gainKnob, gainLbl, -15.0, 15.0, 1.0, 1);
        gainKnob.onValueChange = [this]() {
            auto& bp = eqCore.bands[(size_t) selectedBand];
            bp.gainDb = (float) gainKnob.getValue();
            bp.enabled = true;
            eqCore.updateBandFilter (selectedBand);
            pushBandToHostParams (selectedBand, false, true, false, false);
            syncControlsFromBand(); notifyChanged(); repaint();
        };
        setupKnob (qKnob, qLbl, 0.3, 18.0, 0.45, 2);
        qKnob.onValueChange = [this]() {
            auto& bp = eqCore.bands[(size_t) selectedBand];
            bp.q = (float) qKnob.getValue();
            bp.enabled = true;
            eqCore.updateBandFilter (selectedBand);
            pushBandToHostParams (selectedBand, false, false, true, false);
            syncControlsFromBand(); notifyChanged(); repaint();
        };

        slopeBox.onChange = [this]() {
            int id = slopeBox.getSelectedId();
            if (id == 6 || id == 12 || id == 24) {
                eqCore.bands[(size_t) selectedBand].slopeDb = id;
                eqCore.bands[(size_t) selectedBand].enabled = true;
                eqCore.updateBandFilter (selectedBand);
                if (eqProcessor != nullptr && eqProcessor->bandSlopeParams[(size_t) selectedBand] != nullptr) {
                    auto* sp = eqProcessor->bandSlopeParams[(size_t) selectedBand];
                    sp->beginChangeGesture();
                    sp->setValueNotifyingHost (sp->convertTo0to1 (id));
                    sp->endChangeGesture();
                }
                pushBandToHostParams (selectedBand, false, false, false, true);
                syncControlsFromBand(); notifyChanged(); repaint();
            }
        };
        addAndMakeVisible (slopeBox);

        setupKnob (outGainKnob, outGainLbl, -60.0, 15.0, 1.8, 1);
        outGainKnob.setDoubleClickReturnValue (true, 0.0);
        outGainKnob.setValue (linkedGainParam != nullptr ? linkedGainParam->get() : eqCore.outputGainDb.load(), juce::dontSendNotification);
        outGainKnob.onValueChange = [this]() {
            float g = (float) outGainKnob.getValue();
            eqCore.outputGainDb.store (g, std::memory_order_relaxed);
            if (linkedGainParam != nullptr)
                linkedGainParam->setValueNotifyingHost (linkedGainParam->convertTo0to1 (g));
            notifyChanged();
        };

        if (profilesPtr != nullptr) {
            addAndMakeVisible (profileBox);
            addAndMakeVisible (saveProfBtn);
            addAndMakeVisible (delProfBtn);
            profileBox.onChange = [this]() { applySelectedProfile(); };
            saveProfBtn.onClick = [this]() { promptSaveProfile(); };
            delProfBtn.onClick  = [this]() { deleteSelectedProfile(); };
            refreshProfilesCombo();
        }
        syncControlsFromBand();
        setSize (760, profilesPtr != nullptr ? 470 : 434);
        startTimerHz (24);
    }
    void timerCallback() override
    {
        if (linkedGainParam != nullptr && !outGainKnob.isMouseButtonDown())
            outGainKnob.setValue (linkedGainParam->get(), juce::dontSendNotification);
        if (!freqKnob.isMouseButtonDown() && !gainKnob.isMouseButtonDown() && !qKnob.isMouseButtonDown() && draggingBand < 0)
            syncControlsFromBand();
        bypassAllBtn.setToggleState (eqCore.globalBypass.load(), juce::dontSendNotification);
        std::array<float, ParametricEq9Core::fftSize> raw {};
        eqCore.copyFftSamples (raw);
        fftData.fill (0.0f);
        std::copy (raw.begin(), raw.end(), fftData.begin());
        window.multiplyWithWindowingTable (fftData.data(), ParametricEq9Core::fftSize);
        forwardFFT.performFrequencyOnlyForwardTransform (fftData.data());
        for (int i = 0; i < ParametricEq9Core::fftSize / 2; ++i) {
            float mag = fftData[(size_t) i] / (float) (ParametricEq9Core::fftSize / 2);
            float db = (mag > 1e-6f) ? juce::Decibels::gainToDecibels (mag) : -90.0f;
            smoothedFft[(size_t) i] = std::max (db, smoothedFft[(size_t) i] - 2.2f);
        }
        repaint (graphBounds.toNearestInt());
    }

    float freqToX (double f) const
    {
        double norm = std::log10 (juce::jlimit (20.0, 20000.0, f) / 20.0) / 3.0;
        return graphBounds.getX() + (float) (norm * graphBounds.getWidth());
    }
    double xToFreq (float x) const
    {
        double norm = juce::jlimit (0.0, 1.0, (double) (x - graphBounds.getX()) / std::max (1.0f, graphBounds.getWidth()));
        return 20.0 * std::pow (1000.0, norm);
    }
    float dbToY (float db) const
    {
        float norm = juce::jlimit (-18.0f, 18.0f, db);
        return graphBounds.getCentreY() - (norm / 18.0f) * (graphBounds.getHeight() * 0.5f);
    }
    float yToDb (float y) const
    {
        float norm = (graphBounds.getCentreY() - y) / std::max (1.0f, graphBounds.getHeight() * 0.5f);
        return juce::jlimit (-15.0f, 15.0f, norm * 15.0f);
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff12151c));
        g.setColour (juce::Colour (0xff0b0d12));
        g.fillRoundedRectangle (graphBounds, 8.0f);

        g.saveState();
        g.reduceClipRegion (graphBounds.toNearestInt());

        // Frequency & dB grid
        const double gridFreqs[] = { 30, 50, 80, 100, 200, 300, 500, 800, 1000, 2000, 3000, 5000, 8000, 10000, 15000 };
        g.setFont (juce::Font (juce::FontOptions().withPointHeight (9.5f)));
        for (double f : gridFreqs) {
            float x = freqToX (f);
            g.setColour (juce::Colours::white.withAlpha (f == 100.0 || f == 1000.0 || f == 10000.0 ? 0.14f : 0.06f));
            g.drawVerticalLine ((int) x, graphBounds.getY(), graphBounds.getBottom());
            if (f == 50 || f == 100 || f == 200 || f == 500 || f == 1000 || f == 2000 || f == 5000 || f == 10000) {
                g.setColour (juce::Colours::grey.withAlpha (0.65f));
                g.drawText (f >= 1000 ? (juce::String ((int) (f / 1000)) + "k") : juce::String ((int) f), (int) x - 16, (int) graphBounds.getBottom() - 15, 32, 13, juce::Justification::centred);
            }
        }
        for (int db = -12; db <= 12; db += 6) {
            float y = dbToY ((float) db);
            g.setColour (db == 0 ? juce::Colours::white.withAlpha (0.22f) : juce::Colours::white.withAlpha (0.07f));
            g.drawHorizontalLine ((int) y, graphBounds.getX(), graphBounds.getRight());
        }

        // Real-time FFT spectrum
        juce::Path fftPath;
        bool started = false;
        double sr = eqCore.getSampleRate();
        int maxBin = ParametricEq9Core::fftSize / 2;
        for (int px = 0; px < (int) graphBounds.getWidth(); px += 2) {
            double f = xToFreq (graphBounds.getX() + (float) px);
            int bin = juce::jlimit (1, maxBin - 1, juce::roundToInt (f * ParametricEq9Core::fftSize / sr));
            float db = smoothedFft[(size_t) bin];
            float y = juce::jmap (juce::jlimit (-84.0f, 0.0f, db), -84.0f, 0.0f, graphBounds.getBottom(), graphBounds.getY() + 10.0f);
            if (!started) { fftPath.startNewSubPath (graphBounds.getX() + (float) px, y); started = true; }
            else fftPath.lineTo (graphBounds.getX() + (float) px, y);
        }
        if (started) {
            g.setColour (juce::Colour (0xff2ec4b6).withAlpha (0.35f));
            g.strokePath (fftPath, juce::PathStrokeType (1.3f));
        }

        // Selected band Q bandwidth region
        {
            const auto& selBp = eqCore.bands[(size_t) selectedBand];
            auto selCol = getBandColour (selectedBand);
            double f0 = selBp.freqHz;
            double qVal = std::max (0.25, (double) selBp.q);
            double halfBw = 1.0 / (2.0 * qVal);
            double root = std::sqrt (1.0 + halfBw * halfBw);
            double fLow  = (selBp.type == EqBandParams::HighPass) ? 20.0 : (f0 * (root - halfBw));
            double fHigh = (selBp.type == EqBandParams::LowPass)  ? 20000.0 : (f0 * (root + halfBw));

            float xL = freqToX (fLow);
            float xR = freqToX (fHigh);
            if (xR > xL + 1.0f) {
                g.setColour (selCol.withAlpha (selBp.enabled ? 0.11f : 0.05f));
                g.fillRect (xL, graphBounds.getY(), xR - xL, graphBounds.getHeight());
                g.setColour (selCol.withAlpha (selBp.enabled ? 0.55f : 0.25f));
                if (selBp.type != EqBandParams::HighPass)
                    g.drawLine (xL, graphBounds.getY(), xL, graphBounds.getBottom(), 1.2f);
                if (selBp.type != EqBandParams::LowPass)
                    g.drawLine (xR, graphBounds.getY(), xR, graphBounds.getBottom(), 1.2f);
            }
        }

        // 9-band EQ magnitude response curve
        juce::Path eqPath;
        bool byp = eqCore.globalBypass.load();
        for (int px = 0; px <= (int) graphBounds.getWidth(); px += 2) {
            double f = xToFreq (graphBounds.getX() + (float) px);
            float magDb = byp ? 0.0f : eqCore.getMagnitudeDbAt (f);
            float y = dbToY (magDb);
            if (px == 0) eqPath.startNewSubPath (graphBounds.getX(), y);
            else eqPath.lineTo (graphBounds.getX() + (float) px, y);
        }
        g.setColour (byp ? juce::Colours::grey : juce::Colours::white.withAlpha (0.9f));
        g.strokePath (eqPath, juce::PathStrokeType (2.3f));

        // Color-coded nodes for the 9 bands (unnumbered)
        for (int i = 0; i < 9; ++i) {
            const auto& bp = eqCore.bands[(size_t) i];
            float bx = freqToX (bp.freqHz);
            float by = dbToY ((bp.type == EqBandParams::HighPass || bp.type == EqBandParams::LowPass) ? 0.0f : bp.gainDb);
            bool isSel = (i == selectedBand);
            auto bandCol = getBandColour (i);
            float r = isSel ? 7.5f : 6.0f;

            if (isSel) {
                g.setColour (bandCol.withAlpha (0.30f));
                g.fillEllipse (bx - r - 3.5f, by - r - 3.5f, (r + 3.5f) * 2.0f, (r + 3.5f) * 2.0f);
            }
            g.setColour (bp.enabled ? bandCol : juce::Colour (0xff181b22));
            g.fillEllipse (bx - r, by - r, r * 2.0f, r * 2.0f);
            g.setColour (bp.enabled ? (isSel ? juce::Colours::white : bandCol.brighter (0.3f)) : bandCol.withAlpha (0.5f));
            g.drawEllipse (bx - r, by - r, r * 2.0f, r * 2.0f, isSel ? 2.0f : 1.4f);
        }
        g.restoreState();
        g.setColour (juce::Colour (0xff4ea8de).withAlpha (0.4f));
        g.drawRoundedRectangle (graphBounds, 8.0f, 1.2f);
    }
    void mouseDown (const juce::MouseEvent& e) override
    {
        draggingBand = -1;
        for (int i = 0; i < 9; ++i) {
            const auto& bp = eqCore.bands[(size_t) i];
            float bx = freqToX (bp.freqHz);
            float by = dbToY ((bp.type == EqBandParams::HighPass || bp.type == EqBandParams::LowPass) ? 0.0f : bp.gainDb);
            if (e.position.getDistanceFrom ({ bx, by }) < 14.0f) {
                selectedBand = i;
                draggingBand = i;
                if (e.mods.isPopupMenu() || e.getNumberOfClicks() == 2) {
                    eqCore.bands[(size_t) i].enabled = !eqCore.bands[(size_t) i].enabled;
                    eqCore.updateBandFilter (i);
                } else {
                    eqCore.bands[(size_t) i].enabled = true;
                    eqCore.updateBandFilter (i);
                }
                syncControlsFromBand(); notifyChanged(); repaint();
                return;
            }
        }
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (draggingBand < 0 || draggingBand >= 9) return;
        auto& bp = eqCore.bands[(size_t) draggingBand];
        float minF = (bp.type == EqBandParams::HighPass) ? 20.0f : ((bp.type == EqBandParams::LowPass) ? 2000.0f : 20.0f);
        float maxF = (bp.type == EqBandParams::HighPass) ? 500.0f : ((bp.type == EqBandParams::LowShelf) ? 600.0f : 20000.0f);
        bp.freqHz = juce::jlimit (minF, maxF, (float) xToFreq (e.position.x));
        bool hasGain = (bp.type != EqBandParams::HighPass && bp.type != EqBandParams::LowPass);
        if (hasGain)
            bp.gainDb = yToDb (e.position.y);
        eqCore.updateBandFilter (draggingBand);
        pushBandToHostParams (draggingBand, true, hasGain, false, false);
        syncControlsFromBand(); notifyChanged(); repaint();
    }

    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (graphBounds.contains (e.position)) {
            auto& bp = eqCore.bands[(size_t) selectedBand];
            bp.q = juce::jlimit (0.3f, 18.0f, bp.q + w.deltaY * 1.8f);
            eqCore.updateBandFilter (selectedBand);
            syncControlsFromBand(); notifyChanged(); repaint();
        }
    }

    void syncControlsFromBand()
    {
        const auto& bp = eqCore.bands[(size_t) selectedBand];
        for (int i = 0; i < 9; ++i) {
            bool isSel = (i == selectedBand);
            bool isOn  = eqCore.bands[(size_t) i].enabled;
            auto bCol  = getBandColour (i);
            bandSelectBtns[i]->setColour (juce::TextButton::buttonColourId, isSel ? bCol : (isOn ? bCol.darker (0.65f) : juce::Colour (0xff1a1e26)));
            bandSelectBtns[i]->setColour (juce::TextButton::textColourOffId, (isSel && bCol.getPerceivedBrightness() > 0.55f) ? juce::Colours::black : juce::Colours::white);
        }
        bandEnableBtn.setToggleState (bp.enabled, juce::dontSendNotification);
        bandEnableBtn.setButtonText (bp.enabled ? "Band ON" : "Band OFF");

        bool isPass  = (bp.type == EqBandParams::HighPass || bp.type == EqBandParams::LowPass);
        bool isShelf = (bp.type == EqBandParams::LowShelf || bp.type == EqBandParams::HighShelf);
        double minF = isPass ? (bp.type == EqBandParams::HighPass ? 20.0 : 2000.0) : (bp.type == EqBandParams::HighShelf ? 1000.0 : 20.0);
        double maxF = isPass ? (bp.type == EqBandParams::HighPass ? 500.0 : 20000.0) : (bp.type == EqBandParams::LowShelf ? 600.0 : 20000.0);
        freqKnob.setRange (minF, maxF, 0.1);
        freqKnob.setValue (juce::jlimit (minF, maxF, (double) bp.freqHz), juce::dontSendNotification);

        gainKnob.setEnabled (!isPass);
        gainKnob.setValue (isPass ? 0.0 : bp.gainDb, juce::dontSendNotification);

        qKnob.setEnabled (!isPass || bp.slopeDb >= 12);
        qKnob.setValue (bp.q, juce::dontSendNotification);

        slopeBox.clear (juce::dontSendNotification);
        if (isPass) {
            slopeBox.setVisible (true);
            slopeBox.addItem ("6 dB/oct", 6); slopeBox.addItem ("12 dB/oct", 12); slopeBox.addItem ("24 dB/oct", 24);
            slopeBox.setSelectedId (bp.slopeDb, juce::dontSendNotification);
        } else if (isShelf) {
            slopeBox.setVisible (true);
            slopeBox.addItem ("6 dB/oct (Soft)", 6); slopeBox.addItem ("12 dB/oct", 12);
            slopeBox.setSelectedId (bp.slopeDb == 6 ? 6 : 12, juce::dontSendNotification);
        } else {
            slopeBox.setVisible (false);
        }
    }

    void refreshProfilesCombo()
    {
        if (profilesPtr == nullptr) return;
        profileBox.clear (juce::dontSendNotification);
        profileBox.addItem ("-- Speaker / Room Profiles --", 1);
        for (int i = 0; i < (int) profilesPtr->size(); ++i)
            profileBox.addItem ((*profilesPtr)[(size_t) i].name, i + 2);
        profileBox.setSelectedId (1, juce::dontSendNotification);
    }

    void applySelectedProfile()
    {
        if (profilesPtr == nullptr) return;
        int idx = profileBox.getSelectedId() - 2;
        if (idx >= 0 && idx < (int) profilesPtr->size() && (*profilesPtr)[(size_t) idx].eqXml != nullptr) {
            eqCore.readFromXml (*(*profilesPtr)[(size_t) idx].eqXml);
            outGainKnob.setValue (eqCore.outputGainDb.load(), juce::dontSendNotification);
            syncControlsFromBand(); notifyChanged(); repaint();
        }
    }

    void promptSaveProfile()
    {
        if (profilesPtr == nullptr) return;
        auto* aw = new juce::AlertWindow ("Save Speaker / Room Profile", "Enter profile name (e.g. FRFR Headrush, Live Club):", juce::MessageBoxIconType::NoIcon);
        aw->addTextEditor ("name", "FRFR Cabinet", "Profile Name:");
        aw->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
        aw->addButton ("Cancel", 0);
        aw->enterModalState (true, juce::ModalCallbackFunction::create ([this, aw](int res) {
            if (res == 1 && profilesPtr != nullptr) {
                juce::String nm = aw->getTextEditorContents ("name").trim();
                if (nm.isNotEmpty()) {
                    auto x = std::make_unique<juce::XmlElement> ("PROFILE");
                    eqCore.writeToXml (*x);
                    bool updated = false;
                    for (auto& pr : *profilesPtr) if (pr.name.equalsIgnoreCase (nm)) { pr.eqXml = std::move (x); updated = true; break; }
                    if (!updated) { EqHardwareProfile hp; hp.name = nm; hp.eqXml = std::move (x); profilesPtr->push_back (std::move (hp)); }
                    refreshProfilesCombo();
                    if (onProfilesSaved) onProfilesSaved();
                }
            }
            delete aw;
        }));
    }

    void deleteSelectedProfile()
    {
        if (profilesPtr == nullptr) return;
        int idx = profileBox.getSelectedId() - 2;
        if (idx >= 0 && idx < (int) profilesPtr->size()) {
            profilesPtr->erase (profilesPtr->begin() + idx);
            refreshProfilesCombo();
            if (onProfilesSaved) onProfilesSaved();
        }
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (12);
        if (profilesPtr != nullptr) {
            auto pBar = r.removeFromTop (26);
            profileBox.setBounds  (pBar.removeFromLeft (260)); pBar.removeFromLeft (6);
            saveProfBtn.setBounds (pBar.removeFromLeft (110)); pBar.removeFromLeft (6);
            delProfBtn.setBounds  (pBar.removeFromLeft (80));
            r.removeFromTop (8);
        }
        auto topBar = r.removeFromTop (26);
        bypassAllBtn.setBounds (topBar.removeFromLeft (96)); topBar.removeFromLeft (6);
        flatBtn.setBounds      (topBar.removeFromLeft (80)); topBar.removeFromLeft (10);
        int bw = (topBar.getWidth() - 32) / 9;
        for (int i = 0; i < 9; ++i) {
            bandSelectBtns[i]->setBounds (topBar.removeFromLeft (bw));
            topBar.removeFromLeft (4);
        }
        r.removeFromTop (8);
        auto bot = r.removeFromBottom (88);
        r.removeFromBottom (8);
        graphBounds = r.toFloat();

        auto leftCtrl = bot.removeFromLeft (130);
        bandEnableBtn.setBounds (leftCtrl.removeFromTop (28)); leftCtrl.removeFromTop (8);
        slopeBox.setBounds      (leftCtrl.removeFromTop (26));

        auto placeKnob = [](juce::Label& l, juce::Slider& k, juce::Rectangle<int> cell) {
            l.setBounds (cell.removeFromTop (15));
            k.setBounds (cell);
        };
        bot.removeFromLeft (12);
        placeKnob (freqLbl,    freqKnob,    bot.removeFromLeft (95)); bot.removeFromLeft (10);
        placeKnob (gainLbl,    gainKnob,    bot.removeFromLeft (95)); bot.removeFromLeft (10);
        placeKnob (qLbl,       qKnob,       bot.removeFromLeft (95));
        placeKnob (outGainLbl, outGainKnob, bot.removeFromRight (95));
    }

private:
    void notifyChanged() { if (onStateChanged) onStateChanged(); }
    void pushBandToHostParams (int idx, bool touchFreq = false, bool touchGain = false, bool touchQ = false, bool touchEn = false)
    {
        if (eqProcessor == nullptr || idx < 0 || idx >= 9) return;
        const auto& bp = eqCore.bands[(size_t) idx];
        auto pushF = [](juce::AudioParameterFloat* p, float v, bool touch) {
            if (p == nullptr) return;
            if (touch) p->beginChangeGesture();
            p->setValueNotifyingHost (p->convertTo0to1 (v));
            if (touch) p->endChangeGesture();
        };
        if (touchEn && eqProcessor->bandEnParams[(size_t) idx] != nullptr) {
            auto* ep = eqProcessor->bandEnParams[(size_t) idx];
            ep->beginChangeGesture(); ep->setValueNotifyingHost (bp.enabled ? 1.0f : 0.0f); ep->endChangeGesture();
        }
        pushF (eqProcessor->bandFreqParams[(size_t) idx], bp.freqHz, touchFreq);
        pushF (eqProcessor->bandGainParams[(size_t) idx], bp.gainDb, touchGain);
        pushF (eqProcessor->bandQParams[(size_t) idx],    bp.q,      touchQ);
    }
    
    juce::Rectangle<float> graphBounds;
    juce::TextButton bypassAllBtn { "EQ Bypass" }, flatBtn { "Reset Flat" }, bandEnableBtn { "Band ON" },
                     saveProfBtn { "Save Profile..." }, delProfBtn { "Delete" };
    juce::OwnedArray<juce::TextButton> bandSelectBtns;
    juce::ComboBox slopeBox, profileBox;
    ~ParametricEq9Editor() override { stopTimer(); gainKnob.setLookAndFeel (nullptr); }
    MatrixMixerProcessor::BipolarRotaryLookAndFeel bipolarGainLnf;
    juce::Label freqLbl { {}, "Freq (Hz)" }, gainLbl { {}, "Gain (dB)" }, qLbl { {}, "Q" }, outGainLbl { {}, "Out (dB)" };
    juce::Slider freqKnob, gainKnob, qKnob, outGainKnob;
    juce::dsp::FFT forwardFFT;
    juce::dsp::WindowingFunction<float> window;
    std::array<float, ParametricEq9Core::fftSize * 2> fftData {};
    std::array<float, ParametricEq9Core::fftSize / 2> smoothedFft {};
};