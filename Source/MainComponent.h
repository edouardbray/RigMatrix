/**
 * @file MainComponent.h
 * @brief Top-level host controller and stage-view component declarations.
 *
 * Key Components:
 * - GalvanometerDisplay: Chromatic tuner needle (shared by floating TunerWindow and Live View).
 * - LiveStageView: Full-screen performance view with SCENES / LOOPER tabs; embeddedLooperEditor
 *   MUST be cleared via clearEmbeddedLooper() before any node removal or preset/rig reload.
 * - SplashOverlay: Startup progress overlay used during sequential preset pre-warming.
 * - RightTelemetrySidebar: CPU/worker-core meters, peak I/O, and Stage Network Slave/Return controls.
 * - MainComponent: Orchestrates graph, presets/scenes, MIDI/FAMC sync, persistence, and HTML manual.
 */

#pragma once
#include <JuceHeader.h>
#include "GraphCanvas.h"
#include "StageNetworkSync.h"
#include "PresetSceneTreePanel.h"
#include "ParametricEq9Editor.h"
#include "PedalboardView.h"

/// @brief Analog-style galvanometer tuner meter (compact header mode or fullscreen Live View mode).
class GalvanometerDisplay : public juce::Component
{
public:
    juce::String noteName { "--" };
    float cents = 0.0f;
    float hz = 0.0f;
    float refA4 = 440.0f;
    bool isCompact = false;

    void paint (juce::Graphics& g) override
    {
        auto b = getLocalBounds().toFloat().reduced (2.0f);
        g.setColour (juce::Colour (0xff101318));
        g.fillRoundedRectangle (b, isCompact ? 8.0f : 14.0f);
        g.setColour (juce::Colour (0xff4ea8de).withAlpha (0.7f));
        g.drawRoundedRectangle (b, isCompact ? 8.0f : 14.0f, isCompact ? 1.5f : 2.5f);

        bool hasSignal = (hz > 20.0f && noteName != "--");
        bool inTune = (hasSignal && std::abs (cents) <= 3.0f);

        float cx = b.getCentreX();
        float cy = isCompact ? (b.getBottom() + b.getHeight() * 0.42f) : (b.getBottom() - b.getHeight() * 0.14f);
        float radius = isCompact ? (b.getHeight() * 1.15f) : std::min (b.getWidth() * 0.42f, b.getHeight() * 0.66f);

        for (int c = -50; c <= 50; c += 5) {
            float ang = juce::degreesToRadians ((float) c * 0.85f);
            float rIn = radius * ((c % 25 == 0) ? 0.82f : ((c % 10 == 0) ? 0.87f : 0.91f));
            float rOut = radius * 0.96f;
            g.setColour (c == 0 ? juce::Colour (0xff2ec4b6) : (std::abs (c) <= 10 ? juce::Colours::white.withAlpha (0.8f) : juce::Colours::grey.withAlpha (0.55f)));
            g.drawLine (cx + std::sin (ang) * rIn, cy - std::cos (ang) * rIn,
                        cx + std::sin (ang) * rOut, cy - std::cos (ang) * rOut, c == 0 ? (isCompact ? 2.5f : 3.5f) : 1.4f);
        }

        float clampedCents = hasSignal ? juce::jlimit (-50.0f, 50.0f, cents) : 0.0f;
        float needleAng = juce::degreesToRadians (clampedCents * 0.85f);
        g.setColour (hasSignal ? (inTune ? juce::Colour (0xff2ec4b6) : juce::Colour (0xffff9f1c)) : juce::Colours::grey.withAlpha (0.4f));
        g.drawLine (cx, cy, cx + std::sin (needleAng) * (radius * 0.93f), cy - std::cos (needleAng) * (radius * 0.93f), isCompact ? 2.2f : 3.6f);

        g.setColour (inTune ? juce::Colour (0xff2ec4b6) : juce::Colours::white);
        g.setFont (juce::Font (juce::FontOptions().withPointHeight (isCompact ? 22.0f : 68.0f).withStyle ("Bold")));
        g.drawText (noteName, b.toNearestInt().reduced (10, isCompact ? 4 : 16), isCompact ? juce::Justification::topLeft : juce::Justification::centredTop);

        if (!isCompact) {
            g.setColour (juce::Colours::lightgrey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (20.0f).withStyle ("Bold")));
            juce::String sub = hasSignal ? (juce::String (cents >= 0 ? "+" : "") + juce::String (cents, 1) + " cents   |   " + juce::String (hz, 1) + " Hz") : "Play a note...";
            g.drawText (sub, b.toNearestInt().reduced (16, 18), juce::Justification::bottomLeft);
            g.setColour (juce::Colours::grey);
            g.drawText ("A4 = " + juce::String (refA4, 1) + " Hz", b.toNearestInt().reduced (16, 18), juce::Justification::bottomRight);
        }
    }
};

/**
 * @brief Fullscreen stage view offering SCENES (4-col pad grid), LOOPER (dedicated embedded
 *        Looper6Processor::Editor), BACKING (dedicated embedded BackingTrackProcessor::Editor),
 *        and MIXER (dedicated embedded MatrixMixerProcessor::Editor) tabs, plus fullscreen tuner.
 *        Call clearEmbeddedLooper() before removing any node or reloading a Rig.
 */
class LiveStageView : public juce::Component
{
public:
    enum LiveTab { TabScenes = 0, TabLooper = 1, TabBacking = 2, TabMixer = 3 };

    int presetNum = 0, presetOffset = 0, sceneNum = 0, maxScenes = 128;
    juce::String presetName { "Preset 000" }, sceneName { "Scene 1" };
    juce::StringArray padSceneNames;
    float cpuLoad = 0.0f;
    bool fullScreenTuner = false;
    int activeTab = TabScenes;
    bool looperTabActive = false;
    GalvanometerDisplay tunerMeter;
    std::function<void (int)> onSelectScene;
    std::function<void (int delta)> onStepPreset;
    std::function<Looper6Processor*()> onFindLooper;
    std::function<BackingTrackProcessor*()> onFindBackingTrack;
    std::function<std::vector<MatrixMixerProcessor*>()> onFindMatrixMixers;
    std::function<void()> onTabChanged;

    LiveStageView()
    {
        prevPresetBtn.setButtonText ("<");
        prevPresetBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
        prevPresetBtn.onClick = [this]() { if (onStepPreset) onStepPreset (-1); };
        addAndMakeVisible (prevPresetBtn);

        nextPresetBtn.setButtonText (">");
        nextPresetBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
        nextPresetBtn.onClick = [this]() { if (onStepPreset) onStepPreset (1); };
        addAndMakeVisible (nextPresetBtn);

        scenesTabBtn.setClickingTogglesState (true);
        scenesTabBtn.setRadioGroupId (881);
        scenesTabBtn.setToggleState (true, juce::dontSendNotification);
        scenesTabBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
        scenesTabBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff4ea8de));
        scenesTabBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
        scenesTabBtn.onClick = [this]() {
            if (activeTab != TabScenes) {
                activeTab = TabScenes;
                looperTabActive = false;
                refreshEmbeddedLooper();
                if (onTabChanged) onTabChanged();
            }
        };
        addAndMakeVisible (scenesTabBtn);

        looperTabBtn.setClickingTogglesState (true);
        looperTabBtn.setRadioGroupId (881);
        looperTabBtn.setToggleState (false, juce::dontSendNotification);
        looperTabBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
        looperTabBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
        looperTabBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
        looperTabBtn.onClick = [this]() {
            if (activeTab != TabLooper) {
                activeTab = TabLooper;
                looperTabActive = true;
                refreshEmbeddedLooper();
                if (onTabChanged) onTabChanged();
            }
        };
        addAndMakeVisible (looperTabBtn);

        backingTabBtn.setClickingTogglesState (true);
        backingTabBtn.setRadioGroupId (881);
        backingTabBtn.setToggleState (false, juce::dontSendNotification);
        backingTabBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
        backingTabBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffff9f1c));
        backingTabBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
        backingTabBtn.onClick = [this]() {
            if (activeTab != TabBacking) {
                activeTab = TabBacking;
                looperTabActive = false;
                refreshEmbeddedLooper();
                if (onTabChanged) onTabChanged();
            }
        };
        addAndMakeVisible (backingTabBtn);

        mixerTabBtn.setClickingTogglesState (true);
        mixerTabBtn.setRadioGroupId (881);
        mixerTabBtn.setToggleState (false, juce::dontSendNotification);
        mixerTabBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
        mixerTabBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff9b5de5));
        mixerTabBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::white);
        mixerTabBtn.onClick = [this]() {
            if (activeTab != TabMixer) {
                activeTab = TabMixer;
                looperTabActive = false;
                refreshEmbeddedLooper();
                if (onTabChanged) onTabChanged();
            }
        };
        addAndMakeVisible (mixerTabBtn);

        mixerSelectBox.setColour (juce::ComboBox::backgroundColourId, juce::Colour (0xff1f242d));
        mixerSelectBox.setColour (juce::ComboBox::outlineColourId, juce::Colour (0xff9b5de5).withAlpha (0.65f));
        mixerSelectBox.onChange = [this]() {
            const int sel = mixerSelectBox.getSelectedId() - 1;
            if (sel >= 0) {
                selectedMixerIdx = sel;
                if (activeTab == TabMixer && !fullScreenTuner)
                    refreshEmbeddedLooper();
            }
        };
        addChildComponent (mixerSelectBox);

        noLooperLabel.setText ("No LOOPER6 module in current Rig \u2014 add one in Patch Editor", juce::dontSendNotification);
        noLooperLabel.setJustificationType (juce::Justification::centred);
        noLooperLabel.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
        noLooperLabel.setColour (juce::Label::backgroundColourId, juce::Colour (0xff14171d));
        noLooperLabel.setFont (juce::Font (juce::FontOptions().withPointHeight (16.0f).withStyle ("Bold")));
        addChildComponent (noLooperLabel);

        gridContent.owner = this;
        gridViewport.setViewedComponent (&gridContent, false);
        gridViewport.setScrollBarsShown (true, false);
        addAndMakeVisible (gridViewport);

        tunerMeter.isCompact = true;
        addAndMakeVisible (tunerMeter);
    }

    ~LiveStageView() override
    {
        embeddedLooperEditor.reset();
        embeddedLooperProc = nullptr;
        embeddedBackingEditor.reset();
        embeddedBackingProc = nullptr;
        embeddedMixerEditor.reset();
        embeddedMixerProc = nullptr;
    }

    void setActiveTab (int tab)
    {
        activeTab = juce::jlimit ((int) TabScenes, (int) TabMixer, tab);
        looperTabActive = (activeTab == TabLooper);
        scenesTabBtn.setToggleState  (activeTab == TabScenes,  juce::dontSendNotification);
        looperTabBtn.setToggleState  (activeTab == TabLooper,  juce::dontSendNotification);
        backingTabBtn.setToggleState (activeTab == TabBacking, juce::dontSendNotification);
        mixerTabBtn.setToggleState   (activeTab == TabMixer,   juce::dontSendNotification);
        if (isVisible())
            refreshEmbeddedLooper();
    }

    void setLooperTabActive (bool active)
    {
        setActiveTab (active ? TabLooper : TabScenes);
    }

    void clearEmbeddedLooper()
    {
        embeddedLooperEditor.reset();
        embeddedLooperProc = nullptr;
        embeddedBackingEditor.reset();
        embeddedBackingProc = nullptr;
        embeddedMixerEditor.reset();
        embeddedMixerProc = nullptr;
        mixerSelectBox.setVisible (false);
        if (activeTab != TabScenes && !fullScreenTuner) {
            juce::String msg = "No LOOPER6 module in current Rig \u2014 add one in Patch Editor";
            if (activeTab == TabBacking) msg = "No Backing Track module in current Rig \u2014 add one in Patch Editor";
            else if (activeTab == TabMixer) msg = "No Matrix Mixer module in current Rig \u2014 add one in Patch Editor";
            noLooperLabel.setText (msg, juce::dontSendNotification);
            noLooperLabel.setVisible (true);
        }
    }

    void refreshEmbeddedLooper()
    {
        if (fullScreenTuner) {
            embeddedLooperEditor.reset();
            embeddedLooperProc = nullptr;
            embeddedBackingEditor.reset();
            embeddedBackingProc = nullptr;
            embeddedMixerEditor.reset();
            embeddedMixerProc = nullptr;
            mixerSelectBox.setVisible (false);
            noLooperLabel.setVisible (false);
            gridViewport.setVisible (false);
            return;
        }
        if (activeTab == TabScenes) {
            embeddedLooperEditor.reset();
            embeddedLooperProc = nullptr;
            embeddedBackingEditor.reset();
            embeddedBackingProc = nullptr;
            embeddedMixerEditor.reset();
            embeddedMixerProc = nullptr;
            mixerSelectBox.setVisible (false);
            noLooperLabel.setVisible (false);
            gridViewport.setVisible (true);
            resized();
            return;
        }
        gridViewport.setVisible (false);

        if (activeTab == TabLooper) {
            embeddedBackingEditor.reset();
            embeddedBackingProc = nullptr;
            embeddedMixerEditor.reset();
            embeddedMixerProc = nullptr;
            mixerSelectBox.setVisible (false);
            Looper6Processor* lp = onFindLooper ? onFindLooper() : nullptr;
            if (lp == nullptr) {
                embeddedLooperEditor.reset();
                embeddedLooperProc = nullptr;
                noLooperLabel.setText ("No LOOPER6 module in current Rig \u2014 add one in Patch Editor", juce::dontSendNotification);
                noLooperLabel.setVisible (true);
                resized();
                return;
            }
            noLooperLabel.setVisible (false);
            if (embeddedLooperEditor == nullptr || embeddedLooperProc != lp) {
                embeddedLooperEditor.reset();
                embeddedLooperProc = lp;
                embeddedLooperEditor = std::make_unique<Looper6Processor::Editor> (*lp);
                addAndMakeVisible (*embeddedLooperEditor);
            } else {
                embeddedLooperEditor->setVisible (true);
            }
            resized();
            return;
        }

        if (activeTab == TabBacking) {
            embeddedLooperEditor.reset();
            embeddedLooperProc = nullptr;
            embeddedMixerEditor.reset();
            embeddedMixerProc = nullptr;
            mixerSelectBox.setVisible (false);
            BackingTrackProcessor* bt = onFindBackingTrack ? onFindBackingTrack() : nullptr;
            if (bt == nullptr) {
                embeddedBackingEditor.reset();
                embeddedBackingProc = nullptr;
                noLooperLabel.setText ("No Backing Track module in current Rig \u2014 add one in Patch Editor", juce::dontSendNotification);
                noLooperLabel.setVisible (true);
                resized();
                return;
            }
            noLooperLabel.setVisible (false);
            if (embeddedBackingEditor == nullptr || embeddedBackingProc != bt) {
                embeddedBackingEditor.reset();
                embeddedBackingProc = bt;
                embeddedBackingEditor = std::make_unique<BackingTrackProcessor::Editor> (*bt);
                addAndMakeVisible (*embeddedBackingEditor);
            } else {
                embeddedBackingEditor->setVisible (true);
            }
            resized();
            return;
        }

        // TabMixer
        embeddedLooperEditor.reset();
        embeddedLooperProc = nullptr;
        embeddedBackingEditor.reset();
        embeddedBackingProc = nullptr;
        auto mixers = onFindMatrixMixers ? onFindMatrixMixers() : std::vector<MatrixMixerProcessor*>{};
        if (mixers.empty()) {
            embeddedMixerEditor.reset();
            embeddedMixerProc = nullptr;
            mixerSelectBox.setVisible (false);
            noLooperLabel.setText ("No Matrix Mixer module in current Rig \u2014 add one in Patch Editor", juce::dontSendNotification);
            noLooperLabel.setVisible (true);
            resized();
            return;
        }
        selectedMixerIdx = juce::jlimit (0, (int) mixers.size() - 1, selectedMixerIdx);
        mixerSelectBox.clear (juce::dontSendNotification);
        for (int i = 0; i < (int) mixers.size(); ++i)
            mixerSelectBox.addItem (mixers[(size_t) i]->getName(), i + 1);
        mixerSelectBox.setSelectedId (selectedMixerIdx + 1, juce::dontSendNotification);
        mixerSelectBox.setVisible (mixers.size() > 1);

        MatrixMixerProcessor* mx = mixers[(size_t) selectedMixerIdx];
        noLooperLabel.setVisible (false);
        if (embeddedMixerEditor == nullptr || embeddedMixerProc != mx) {
            embeddedMixerEditor.reset();
            embeddedMixerProc = mx;
            embeddedMixerEditor = std::make_unique<MatrixMixerProcessor::Editor> (*mx);
            embeddedMixerEditor->isEmbedded = true;
            addAndMakeVisible (*embeddedMixerEditor);
        } else {
            embeddedMixerEditor->setVisible (true);
        }
        resized();
    }

    void updateTunerData (const juce::String& note, float cents, float hz, bool fullScreen)
    {
        tunerMeter.noteName = note; tunerMeter.cents = cents; tunerMeter.hz = hz;
        if (fullScreenTuner != fullScreen) {
            fullScreenTuner = fullScreen;
            tunerMeter.isCompact = !fullScreen;
            prevPresetBtn.setVisible (!fullScreen);
            nextPresetBtn.setVisible (!fullScreen);
            scenesTabBtn.setVisible (!fullScreen);
            looperTabBtn.setVisible (!fullScreen);
            backingTabBtn.setVisible (!fullScreen);
            mixerTabBtn.setVisible (!fullScreen);
            if (fullScreen) {
                gridViewport.setVisible (false);
                noLooperLabel.setVisible (false);
                mixerSelectBox.setVisible (false);
                if (embeddedLooperEditor != nullptr) embeddedLooperEditor->setVisible (false);
                if (embeddedBackingEditor != nullptr) embeddedBackingEditor->setVisible (false);
                if (embeddedMixerEditor != nullptr) embeddedMixerEditor->setVisible (false);
            } else {
                refreshEmbeddedLooper();
            }
            resized(); repaint();
        } else {
            tunerMeter.repaint();
        }
    }
    void refreshScenePads()
    {
        int rows = std::max (1, (maxScenes + 3) / 4);
        int w = std::max (200, gridViewport.getWidth() - 14);
        gridContent.setSize (w, rows * 74);
        gridContent.repaint();
        int row = sceneNum / 4;
        int cellH = 74;
        int targetY = row * cellH;
        int viewY = gridViewport.getViewPositionY();
        int viewH = gridViewport.getHeight();
        if (viewH > 0 && (targetY < viewY || targetY + cellH > viewY + viewH))
            gridViewport.setViewPosition (0, std::max (0, targetY - viewH / 3));
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff090a0d));
        if (fullScreenTuner) return;

        auto area = getLocalBounds().reduced (28);
        auto top = area.removeFromTop (150);
        g.setColour (juce::Colour (0xff14171d)); g.fillRoundedRectangle (top.toFloat(), 12.0f);
        g.setColour (juce::Colour (0xff4ea8de)); g.drawRoundedRectangle (top.toFloat(), 12.0f, 2.5f);

        auto textZone = top.reduced (20, 12).withTrimmedRight (280);
        auto presetRow = textZone.removeFromTop (34).withTrimmedLeft (86);
        g.setColour (juce::Colour (0xffff9f1c)); g.setFont (juce::Font (juce::FontOptions().withPointHeight (22.0f).withStyle ("Bold")));
        g.drawText (presetName.toUpperCase(), presetRow, juce::Justification::centred);
        g.setColour (juce::Colours::white); g.setFont (juce::Font (juce::FontOptions().withPointHeight (48.0f).withStyle ("Bold")));
        g.drawText (sceneName, textZone.removeFromTop (62), juce::Justification::centred);
        g.setColour (juce::Colours::lightgrey); g.setFont (juce::Font (juce::FontOptions().withPointHeight (14.0f).withStyle ("Bold")));
        g.drawText ("CPU: " + juce::String (cpuLoad * 100.0f, 1) + " %", textZone, juce::Justification::bottomLeft);
    }

    void resized() override
    {
        if (fullScreenTuner) { tunerMeter.setBounds (getLocalBounds().reduced (28)); return; }
        auto area = getLocalBounds().reduced (28);
        auto top = area.removeFromTop (150);
        tunerMeter.setBounds (top.reduced (14).removeFromRight (260));
        prevPresetBtn.setBounds (top.getX() + 18, top.getY() + 13, 36, 30);
        nextPresetBtn.setBounds (top.getX() + 58, top.getY() + 13, 36, 30);

        auto tabArea = top.reduced (20, 12).withTrimmedRight (280);
        const int tabY = tabArea.getBottom() - 26;
        mixerTabBtn.setBounds   (tabArea.getRight() - 78,  tabY, 78, 26);
        backingTabBtn.setBounds (tabArea.getRight() - 168, tabY, 84, 26);
        looperTabBtn.setBounds  (tabArea.getRight() - 258, tabY, 84, 26);
        scenesTabBtn.setBounds  (tabArea.getRight() - 348, tabY, 84, 26);

        area.removeFromTop (14);
        gridViewport.setBounds (area);
        noLooperLabel.setBounds (area);
        if (embeddedLooperEditor != nullptr)
            embeddedLooperEditor->setBounds (area);
        if (embeddedBackingEditor != nullptr)
            embeddedBackingEditor->setBounds (area);
        if (mixerSelectBox.isVisible()) {
            auto mxArea = area;
            mixerSelectBox.setBounds (mxArea.removeFromTop (26).removeFromLeft (260));
            mxArea.removeFromTop (6);
            if (embeddedMixerEditor != nullptr)
                embeddedMixerEditor->setBounds (mxArea);
        } else if (embeddedMixerEditor != nullptr) {
            embeddedMixerEditor->setBounds (area);
        }
        int rows = std::max (1, (maxScenes + 3) / 4);
        int w = std::max (200, area.getWidth() - 14);
        gridContent.setSize (w, rows * 74);
    }

private:
    struct SceneGridContent : public juce::Component
    {
        LiveStageView* owner = nullptr;
        void paint (juce::Graphics& g) override
        {
            if (owner == nullptr) return;
            int cols = 4, cw = getWidth() / cols, ch = 74;
            for (int i = 0; i < owner->maxScenes; ++i) {
                auto cell = juce::Rectangle<int> ((i % cols) * cw, (i / cols) * ch, cw, ch).reduced (5);
                bool active = (i == owner->sceneNum);
                g.setColour (active ? juce::Colour (0xff4ea8de) : juce::Colour (0xff161920)); g.fillRoundedRectangle (cell.toFloat(), 8.0f);
                g.setColour (active ? juce::Colours::white : juce::Colours::grey.withAlpha (0.35f)); g.drawRoundedRectangle (cell.toFloat(), 8.0f, 1.5f);
                g.setColour (active ? juce::Colours::black : juce::Colours::white); g.setFont (juce::Font (juce::FontOptions().withPointHeight (18.0f).withStyle ("Bold")));
                juce::String padLabel = (i < owner->padSceneNames.size()) ? owner->padSceneNames[i] : ("Scene " + juce::String (i + 1));
                g.drawFittedText (padLabel, cell.reduced (6), juce::Justification::centred, 2);
            }
        }
        void mouseDown (const juce::MouseEvent& e) override
        {
            if (owner == nullptr) return;
            int cols = 4, cw = std::max (1, getWidth() / cols), ch = 74;
            int idx = juce::jlimit (0, std::max (0, owner->maxScenes - 1), (e.y / ch) * cols + std::min (3, e.x / cw));
            if (owner->onSelectScene) owner->onSelectScene (idx);
        }
    };

    juce::TextButton prevPresetBtn, nextPresetBtn;
    juce::TextButton scenesTabBtn { "SCENES" }, looperTabBtn { "LOOPER" }, backingTabBtn { "BACKING" }, mixerTabBtn { "MIXER" };
    juce::ComboBox mixerSelectBox;
    int selectedMixerIdx = 0;
    juce::Label noLooperLabel;
    std::unique_ptr<Looper6Processor::Editor> embeddedLooperEditor;
    Looper6Processor* embeddedLooperProc = nullptr;
    std::unique_ptr<BackingTrackProcessor::Editor> embeddedBackingEditor;
    BackingTrackProcessor* embeddedBackingProc = nullptr;
    std::unique_ptr<MatrixMixerProcessor::Editor> embeddedMixerEditor;
    MatrixMixerProcessor* embeddedMixerProc = nullptr;
    juce::Viewport gridViewport;
    SceneGridContent gridContent;
};
/// @brief Startup pre-warming progress overlay displayed while configured plugins initialize.
class SplashOverlay : public juce::Component
{
public:
    std::unique_ptr<juce::Drawable> logo;
    double progress = 0.0;
    juce::String status { "Initializing RigMatrix..." };

    SplashOverlay()
    {
        logo = juce::Drawable::createFromImageData (BinaryData::RigMatrixIcon_svg, BinaryData::RigMatrixIcon_svgSize);
        setInterceptsMouseClicks (true, true);
    }

    void setProgress (double pct, const juce::String& statusTxt)
    {
        progress = juce::jlimit (0.0, 1.0, pct);
        status = statusTxt;
        repaint();
        if (auto* peer = getPeer())
            peer->performAnyPendingRepaintsNow();
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xd80b0d12));
        auto card = getLocalBounds().withSizeKeepingCentre (460, 235).toFloat();
        g.setColour (juce::Colour (0xff12151c));
        g.fillRoundedRectangle (card, 14.0f);
        g.setColour (juce::Colour (0xff4ea8de).withAlpha (0.85f));
        g.drawRoundedRectangle (card, 14.0f, 2.0f);

        if (logo != nullptr)
            logo->drawWithin (g, juce::Rectangle<float> (card.getCentreX() - 32.0f, card.getY() + 18.0f, 64.0f, 64.0f), juce::RectanglePlacement::centred, 1.0f);

        g.setColour (juce::Colours::white);
        g.setFont (juce::Font (juce::FontOptions().withPointHeight (19.0f).withStyle ("Bold")));
        g.drawText ("RigMatrix  v" + juce::String (ProjectInfo::versionString), (int) card.getX() + 20, (int) card.getY() + 88, (int) card.getWidth() - 40, 24, juce::Justification::centred);

        g.setColour (juce::Colour (0xffff9f1c));
        g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.5f).withStyle ("Bold")));
        g.drawText ("DoudMusic  -  Preloading Rig Modules", (int) card.getX() + 20, (int) card.getY() + 114, (int) card.getWidth() - 40, 20, juce::Justification::centred);

        auto barArea = juce::Rectangle<float> (card.getX() + 36.0f, card.getY() + 148.0f, card.getWidth() - 72.0f, 14.0f);
        g.setColour (juce::Colour (0xff1f242d));
        g.fillRoundedRectangle (barArea, 7.0f);
        if (progress > 0.005) {
            g.setColour (juce::Colour (0xff2ec4b6));
            g.fillRoundedRectangle (barArea.withWidth (std::max (14.0f, barArea.getWidth() * (float) progress)), 7.0f);
        }
        g.setColour (juce::Colours::white.withAlpha (0.25f));
        g.drawRoundedRectangle (barArea, 7.0f, 1.0f);

        g.setColour (juce::Colours::lightgrey);
        g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f)));
        g.drawText (status, (int) card.getX() + 24, (int) card.getY() + 174, (int) card.getWidth() - 48, 22, juce::Justification::centred, true);
    }
};

/// @brief Central host coordinating audio graph, MIDI sync, networking, UI views, and .rigmatrix persistence.
class MainComponent : public juce::Component, public IRigStateContributor, public juce::MenuBarModel, public juce::ApplicationCommandTarget, public juce::DragAndDropContainer, private juce::KeyListener,
                      private juce::MidiInputCallback, private juce::ChangeListener, private juce::Timer, private juce::AudioProcessorListener
{
public:
    MainComponent(); ~MainComponent() override;
    void paint (juce::Graphics&) override; void resized() override;
    void parentHierarchyChanged() override;
    bool keyPressed (const juce::KeyPress& key) override;
    bool keyPressed (const juce::KeyPress& key, juce::Component*) override { return keyPressed (key); }
    void requestQuitWithSaveCheck();
    void openExternalRigFile (const juce::File& file, bool isInitialStartup = false);
    std::function<juce::String()> getWindowBoundsString;
    std::function<void()> onToggleFullScreen;
    std::function<bool()> isFullScreenActive;
    juce::String savedWindowBoundsString;

    juce::ApplicationCommandManager commandManager;
    ApplicationCommandTarget* getNextCommandTarget() override { return nullptr; }
    void getAllCommands (juce::Array<juce::CommandID>& commands) override;
    void getCommandInfo (juce::CommandID commandID, juce::ApplicationCommandInfo& result) override;
    bool perform (const InvocationInfo& info) override;

    juce::StringArray getMenuBarNames() override;
    juce::PopupMenu getMenuForIndex (int topLevelMenuIndex, const juce::String& menuName) override;
    void menuItemSelected (int menuItemID, int topLevelMenuIndex) override;

private:
    bool hasUnsavedChanges = false;
    bool sceneDirtyFlag = false;
    juce::int64 ignoreParamDirtyUntilMs = 0;
    void toggleFullScreenMode();
    bool isFullScreenMode() const;
    void markDirty(); void pushUndoSnapshot(); void performUndo(); void performRedo();
    void runWithSaveCheck (std::function<void()> proceedAction);
    std::vector<std::unique_ptr<juce::XmlElement>> undoStack, redoStack;

    void audioProcessorParameterChanged (juce::AudioProcessor* proc, int paramIndex, float newValue) override;
    void audioProcessorParameterChangeGestureBegin (juce::AudioProcessor* proc, int paramIndex) override;
    void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails& details) override
    {
        if (details.latencyChanged && waveEngine.pdcEnabled.load (std::memory_order_relaxed))
            juce::MessageManager::callAsync ([this]() { waveEngine.rebuildSchedule(); });
    }

    void triggerNewRig(); void triggerOpenConcert(); void triggerSaveConcert(); void triggerSaveConcertAs();
    void timerCallback() override; void changeListenerCallback (juce::ChangeBroadcaster*) override;
    void handleIncomingMidiMessage (juce::MidiInput* source, const juce::MidiMessage& msg) override;
    void ensurePermanentRigIoNodes();
    void prewarmAllConfiguredPresets (std::function<void()> onFinished = nullptr);
    std::unique_ptr<SplashOverlay> splashOverlay;
    uint32_t prewarmGeneration = 0;
    void clearPresetPluginPool();
    void initDefaultGraph(); void syncAudioChannelsFromDevice(); void refreshMatrixMixerConnectionsInfo();
    void attachProcessorListeners();
    void showAddPluginMenu (juce::Point<int> pos); void addPluginByIdentifier (const juce::String& fileOrId, juce::Point<int> pos);
    bool saveConcertToFile (const juce::File& file); void loadConcertFromFile (const juce::File& file);
    void captureCurrentScene (bool recordUndo = true); void recallScene (int sceneIdx); bool isCurrentSceneModified() const;
    void copyFromScene (int srcSceneIdx, bool includeModuleSettings);
    std::vector<int> getUniqueTopologySceneIndices() const;
    void showSceneCopyMenu (bool includeModuleSettings);
    void savePresetToMemory (int presetIdx); void loadPresetFromMemory (int presetIdx, int initialSceneIdx = 0);
    void renameCurrentPreset(); void refreshPresetMenuLabels(); void refreshOpenWindowTitles();
    void renameCurrentScene(); void setSceneDefaultBpm(); void refreshSceneMenuLabels();
    void showPresetOrganizer(); void showGroupsModal(); void refreshGroupsWindow(); void openGlobalOutputEqModal(); void updateGlobalEqIndicator(); void showPcMappingModal(); void showFamcBlockMapModal(); void showAboutModal(); void showUserManualModal();
    void openMidiMessageEditor (MidiMessageProcessor* midiProc, const juce::String& title, juce::AudioProcessorGraph::Node::Ptr node = nullptr);
    void openBlockCCMenu (RigBlockComponent* blk);
    void setNodeBypassedWithGroups (juce::AudioProcessorGraph::Node::Ptr node, bool shouldBypass, bool skipControllerSync = false);
    void toggleGlobalRigMode (juce::AudioProcessorGraph::Node::Ptr node, bool withSpillover);
    juce::uint32 allocateNextLocalNodeUID() const;
    static void applyPluginStateSmoothly (juce::AudioProcessor* proc, const juce::MemoryBlock& stateData);
    bool areNodesSameModuleType (juce::uint32 srcUid, juce::uint32 dstUid) const;
    void copyModuleSettingsBetweenNodes (juce::uint32 srcUid, juce::uint32 dstUid);
    void pushFullFamcSyncNow();
    void sendFamcBlocksMapOnly (bool withDirtyHeader);
    void syncAllSlotsToController (bool isPresetLoad = false);
    void applySyncModeConstraints();
    void openPluginModifierLearn (juce::AudioProcessorGraph::Node::Ptr node);
    void applyModifierCC (int ch, int cc, int val);
    void savePluginPresetToFile (juce::AudioProcessorGraph::Node::Ptr node);
    void loadPluginPresetFromFile (juce::AudioProcessorGraph::Node::Ptr node);
    void setTunerEngaged (bool engaged);

    int presetDisplayOffset = 0;
    int pendingAudioSyncTicks = 0;
    bool isSyncingAudioDevice = false;
    juce::BigInteger autoOpenedLoopIn, autoOpenedLoopOut;
    int lastPedalPresetIdx = 0;
    uint32_t syncGeneration = 0;
    uint32_t mappedPcGeneration = 0;
    juce::int64 lastFamcSyncReplyMs = 0;
    juce::int64 lastPresetRecallMs = 0;
    juce::int64 lastSceneRecallMs = 0;
    bool isApplyingMidiModifier = false;
    std::map<int, bool> famcLastIsY;
    juce::uint32 lastTouchedNodeUID = 0;
    int lastTouchedParamIdx = -1;
    std::map<juce::uint32, uint32_t> autoEngageTimers;
    std::function<void (int ch, int cc)> pendingModifierLearnCallback;

    void openAudioMidiSettings(); void openStageNetworkModal(); void openFamcMidiPortsModal(); void openMidiMonitorModal(); void scanPlugins(); void openPluginPathsModal();
    void applyNetworkSampleRateAndBuffer (double targetSr, int targetBuf);
    void refreshFohBandContextSelector();
    void logMidiTraffic (const juce::String& dir, const juce::MidiMessage& msg);
    juce::StringArray midiLogLines;
    juce::SpinLock midiLogLock;
    std::unique_ptr<juce::DocumentWindow> midiMonitorWindow;
    juce::String famcMidiInId, famcMidiOutId;
    juce::StringArray enabledMidiOutIds, collapsedPluginManufacturers, customPluginPaths;
    void startBackgroundPluginScan(); void stepBackgroundPluginScan();
    struct ResilientScannerCoordinator;
    std::unique_ptr<ResilientScannerCoordinator> bgScanner;

    juce::File getAppDataDir() const; juce::File getPluginCacheFile() const; juce::File getHardwarePrefsFile() const;
    void saveHardwarePrefs() const;
    void patchLastPresetSceneInRigFile (const juce::File& file, int presetIdx, int sceneIdx) const;
    std::unique_ptr<juce::XmlElement> serializeCurrentGraphToXml() const;
    void loadGraphFromXml (const juce::XmlElement& presetXml, bool skipConnections = false);
    juce::String getStateKey() const override { return "MATRIX_CORE"; }
    std::unique_ptr<juce::XmlElement> saveModuleState() const override;
    void loadModuleState (const juce::XmlElement& xml) override;
    RigStateRegistry stateRegistry;

    juce::AudioDeviceManager deviceManager; juce::AudioProcessorPlayer graphPlayer; juce::AudioProcessorGraph mainGraph;
    ParallelWaveProcessor waveEngine { mainGraph }; juce::AudioPluginFormatManager formatManager; juce::KnownPluginList knownPlugins;
    MidiOutputMerger midiMerger;
    RigMatrixStore matrixStore; std::array<std::map<int, SceneSnapshot>, 128> tempLiveScenesByPreset; MidiSyncBridge midiBridge;
    StageNetworkSyncEngine stageNet;
    int preHomeBufferSize = 0;
    uint32_t localClickResetCounter = 0;
    struct RightTelemetrySidebar : public juce::Component
    {
        float globalCpuLoad = 0.0f;
        bool cpuOverloaded = false;
        std::vector<float> physicalCoreLoads;
        std::vector<bool> isEfficiencyCore;
        double usedRamMb = 0.0, totalRamMb = 0.0;

        bool networkEnabled = false, isMaster = false, isSynced = false, isFohMode = false, isMulticast = false, isSlaveSrMismatch = false;
        int slaveGrantedRetCh = 0;
        juce::String activeBandName { "Rig-01" }, masterDisplayName, masterIp;
        std::vector<SlaveDisplayEntry> slaves;

        std::array<float, 60> txHistoryKbps {}, rxHistoryKbps {};
        int histHead = 0;
        float latestTxKbps = 0.0f, latestRxKbps = 0.0f;

        juce::Label fohContextLbl { {}, "FOH Band:" };
        juce::ComboBox fohContextBox;
        juce::TextButton quickNetRoleBtn { "Promote Master" }, clearOfflineBtn { "Clear" };
        juce::OwnedArray<juce::ComboBox> slaveReturnCombos;
        std::vector<uint64_t> slaveComboUuids;
        std::function<void (uint64_t slaveUUID, int channels)> onSlaveReturnGrantChanged;

        RightTelemetrySidebar()
        {
            fohContextLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold")));
            fohContextLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
            addChildComponent (fohContextLbl);
            addChildComponent (fohContextBox);
            addChildComponent (quickNetRoleBtn);
            clearOfflineBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff3a1d24));
            clearOfflineBtn.setColour (juce::TextButton::textColourOffId, juce::Colour (0xffff8585));
            addChildComponent (clearOfflineBtn);
        }

        void pushNetworkRates (float txKbps, float rxKbps)
        {
            latestTxKbps = txKbps; latestRxKbps = rxKbps;
            txHistoryKbps[(size_t) histHead] = txKbps;
            rxHistoryKbps[(size_t) histHead] = rxKbps;
            histHead = (histHead + 1) % (int) txHistoryKbps.size();
        }

        static juce::Colour getLoadColour (float load, bool isECore = false)
        {
            if (load > 0.80f) return juce::Colour (0xffe04f3e);
            if (load > 0.55f) return juce::Colour (0xffff9f1c);
            return isECore ? juce::Colour (0xff4ea8de) : juce::Colour (0xff2ec4b6);
        }
        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff12151c));
            g.setColour (juce::Colour (0xff2a303c));
            g.drawLine (0.5f, 0.0f, 0.5f, (float) getHeight(), 1.0f);

            int x = 10, w = getWidth() - 20, y = 8;
            auto drawBar = [&](int bx, int by, int bw, int bh, float norm, juce::Colour col) {
                juce::Rectangle<float> r ((float) bx, (float) by, (float) bw, (float) bh);
                g.setColour (juce::Colour (0xff232833));
                g.fillRoundedRectangle (r, 2.5f);
                float cl = juce::jlimit (0.0f, 1.0f, norm);
                if (cl > 0.005f) { g.setColour (col); g.fillRoundedRectangle (r.withWidth (std::max (3.0f, r.getWidth() * cl)), 2.5f); }
            };

            g.setColour (juce::Colour (0xff4ea8de));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.0f).withStyle ("Bold")));
            g.drawText ("DSP & CPU CORES", x, y, w, 15, juce::Justification::centredLeft); y += 17;

            g.setColour (cpuOverloaded ? juce::Colour (0xffe04f3e) : juce::Colours::white);
            g.drawText (cpuOverloaded ? "OVERLOAD!" : ("Total: " + juce::String (globalCpuLoad * 100.0f, 1) + " %"), x, y, w, 14, juce::Justification::centredLeft); y += 15;
            drawBar (x, y, w, 8, globalCpuLoad, getLoadColour (globalCpuLoad)); y += 12;

            g.setFont (juce::Font (juce::FontOptions().withPointHeight (9.5f).withStyle ("Bold")));
            for (int i = 0; i < (int) physicalCoreLoads.size(); ++i) {
                bool eCore = (i < (int) isEfficiencyCore.size()) ? isEfficiencyCore[(size_t) i] : false;
                juce::String tag = !isEfficiencyCore.empty() ? (eCore ? " E" : " P") : "";
                float ld = physicalCoreLoads[(size_t) i];
                juce::Colour col = getLoadColour (ld, eCore);
                g.setColour (eCore ? juce::Colour (0xff8ecae6) : juce::Colours::lightgrey);
                g.drawText ("C" + juce::String (i + 1) + tag, x, y, 44, 12, juce::Justification::centredLeft);
                drawBar (x + 46, y + 2, w - 84, 8, ld, col);
                g.setColour (col);
                g.drawText (juce::String (ld * 100.0f, 1) + "%", x + w - 36, y, 36, 12, juce::Justification::centredRight);
                y += 13;
            }

            y += 5; g.setColour (juce::Colour (0xff262c38)); g.drawLine ((float) x, (float) y, (float) (x + w), (float) y, 1.0f); y += 6;

            g.setColour (juce::Colour (0xff9b5de5));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.0f).withStyle ("Bold")));
            g.drawText ("MEMORY (RAM)", x, y, w, 14, juce::Justification::centredLeft); y += 15;

            double ramRatio = (totalRamMb > 1.0) ? (usedRamMb / totalRamMb) : 0.0;
            juce::String ramTxt = (usedRamMb >= 1024.0 ? (juce::String (usedRamMb / 1024.0, 2) + " Go") : (juce::String (usedRamMb, 0) + " Mo")) + " / " + juce::String (totalRamMb / 1024.0, 0) + " Go";
            g.setColour (juce::Colours::white); g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold")));
            g.drawText (ramTxt, x, y, w, 13, juce::Justification::centredLeft); y += 14;
            juce::Colour ramCol = (ramRatio > 0.85) ? juce::Colour (0xffe04f3e) : ((ramRatio > 0.65) ? juce::Colour (0xffff9f1c) : juce::Colour (0xff9b5de5));
            drawBar (x, y, w, 8, (float) ramRatio, ramCol); y += 14;

            g.setColour (juce::Colour (0xff262c38)); g.drawLine ((float) x, (float) y, (float) (x + w), (float) y, 1.0f); y += 6;

            g.setColour (juce::Colour (0xffff9f1c)); g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.0f).withStyle ("Bold")));
            g.drawText ("STAGE NETWORK", x, y, w, 15, juce::Justification::centredLeft); y += 16;

            if (!networkEnabled) { g.setColour (juce::Colours::grey); g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f))); g.drawText ("Network OFF", x, y, w, 15, juce::Justification::centredLeft); return; }

            g.setColour (juce::Colour (0xff4ea8de)); g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold")));
            g.drawText ("Band: " + activeBandName, x, y, w, 15, juce::Justification::centredLeft, true); y += 17;
            if (isFohMode) y += 23;
            y += 27;

            if (isMaster) {
                int audioCnt = 0; for (const auto& s : slaves) if (s.state == 0) ++audioCnt;
                g.setColour (juce::Colour (0xffff9f1c)); g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold")));
                juce::String hdrSlaves = isMulticast ? ("Slaves (" + juce::String (audioCnt) + " Mcast):") : ("Slaves (" + juce::String (audioCnt) + "/8):");
                g.drawText (hdrSlaves, x, y, w - 44, 16, juce::Justification::centredLeft); y += 18;
                if (slaves.empty()) { g.setColour (juce::Colours::grey); g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.0f))); g.drawText ("Waiting for slaves...", x + 2, y, w - 4, 15, juce::Justification::centredLeft); y += 16; }
                else {
                    g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold")));
                    for (const auto& s : slaves) {
                        if (y > getHeight() - 96) break;
                        bool isRed = (s.state != 0);
                        g.setColour (isRed ? juce::Colour (0xffe04f3e) : juce::Colour (0xff2ec4b6));
                        g.fillEllipse ((float) x + 2.0f, (float) y + 4.0f, 6.0f, 6.0f);
                        g.setColour (s.state == 3 ? juce::Colours::white : (isRed ? juce::Colour (0xffff8585) : juce::Colours::white));
                        juce::String label = s.name;
                        if (s.state == 2) label += " (Max)";
                        else if (s.state == 3) label += " (" + juce::String (s.sampleRate / 1000.0, 1) + "k)";
                        else if (s.state == 4) label += " (Audio Full)";
                        g.drawText (label, x + 12, y, w - 12, 15, juce::Justification::centredLeft, true);
                        y += (s.state == 0 ? 38 : 17);
                    }
                }
            } else {
                g.setColour (juce::Colours::lightgrey); g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.0f).withStyle ("Bold")));
                g.drawText ("Master Host:", x, y, w, 14, juce::Justification::centredLeft); y += 15;
                bool redDot = (!isSynced || isSlaveSrMismatch);
                g.setColour (redDot ? juce::Colour (0xffe04f3e) : juce::Colour (0xff2ec4b6));
                g.fillEllipse ((float) x + 2.0f, (float) y + 4.0f, 6.0f, 6.0f);
                g.setColour (!isSynced ? juce::Colour (0xffff8585) : juce::Colours::white);
                juce::String mTxt = !isSynced ? "Searching Master..."
                                              : ((masterDisplayName.isNotEmpty() ? masterDisplayName : masterIp)
                                                 + (isSlaveSrMismatch ? " (SR Mismatch)" : (slaveGrantedRetCh > 0 ? (" [Tx " + juce::String (slaveGrantedRetCh) + "ch]") : "")));
                g.drawText (mTxt, x + 12, y, w - 12, 15, juce::Justification::centredLeft, true);
                y += 16;
            }

            int graphH = 54, gy = std::max (y + 8, getHeight() - graphH - 10);
            if (gy + graphH <= getHeight() - 4) {
                juce::Rectangle<float> gb ((float) x, (float) gy, (float) w, (float) graphH);
                g.setColour (juce::Colour (0xff0b0d12)); g.fillRoundedRectangle (gb, 5.0f);
                g.setColour (juce::Colour (0xff262c38)); g.drawRoundedRectangle (gb, 5.0f, 1.0f);
                auto fmtRate = [](float kbps) { return kbps >= 1000.0f ? (juce::String (kbps / 1000.0f, 1) + "M") : (juce::String (juce::roundToInt (kbps)) + "k"); };
                g.setFont (juce::Font (juce::FontOptions().withPointHeight (9.0f).withStyle ("Bold")));
                g.setColour (juce::Colour (0xff2ec4b6)); g.drawText ("TX " + fmtRate (latestTxKbps), x + 4, gy + 2, w / 2 - 4, 12, juce::Justification::centredLeft);
                g.setColour (juce::Colour (0xffff9f1c)); g.drawText ("RX " + fmtRate (latestRxKbps), x + w / 2, gy + 2, w / 2 - 4, 12, juce::Justification::centredRight);
                float peak = 100.0f;
                for (int i = 0; i < (int) txHistoryKbps.size(); ++i) peak = std::max ({ peak, txHistoryKbps[(size_t) i], rxHistoryKbps[(size_t) i] });
                juce::Path txPath, rxPath;
                int nPts = (int) txHistoryKbps.size();
                float plotX0 = gb.getX() + 3.0f, plotW = gb.getWidth() - 6.0f, plotY0 = gb.getBottom() - 3.0f, plotH = gb.getHeight() - 18.0f;
                for (int i = 0; i < nPts; ++i) {
                    int idx = (histHead + i) % nPts;
                    float px = plotX0 + (plotW * (float) i / (float) (nPts - 1));
                    float ty = plotY0 - plotH * juce::jlimit (0.0f, 1.0f, txHistoryKbps[(size_t) idx] / peak);
                    float ry = plotY0 - plotH * juce::jlimit (0.0f, 1.0f, rxHistoryKbps[(size_t) idx] / peak);
                    if (i == 0) { txPath.startNewSubPath (px, ty); rxPath.startNewSubPath (px, ry); } else { txPath.lineTo (px, ty); rxPath.lineTo (px, ry); }
                }
                g.setColour (juce::Colour (0xff2ec4b6)); g.strokePath (txPath, juce::PathStrokeType (1.4f));
                g.setColour (juce::Colour (0xffff9f1c)); g.strokePath (rxPath, juce::PathStrokeType (1.4f));
            }
        }

        void syncSlaveReturnCombos()
        {
            for (auto* cb : slaveReturnCombos)
                if (cb != nullptr && cb->isPopupActive())
                    return;

            std::vector<uint64_t> activeUuids;
            int activeRetCnt = 0;
            for (const auto& s : slaves) {
                if (s.state == 0) activeUuids.push_back (s.uuid);
                if (s.returnChannels > 0) ++activeRetCnt;
            }
            if (!isMaster || !networkEnabled) activeUuids.clear();

            if (slaveComboUuids != activeUuids) {
                slaveComboUuids = activeUuids;
                slaveReturnCombos.clear();
                for (size_t i = 0; i < slaveComboUuids.size(); ++i) {
                    auto* cb = slaveReturnCombos.add (new juce::ComboBox());
                    cb->addItem ("Ret: OFF", 1);
                    cb->addItem ("Ret: 2 ch", 2);
                    cb->addItem ("Ret: 4 ch", 4);
                    cb->addItem ("Ret: 6 ch", 6);
                    cb->addItem ("Ret: 8 ch", 8);
                    uint64_t suid = slaveComboUuids[i];
                    cb->onChange = [this, cb, suid]() {
                        int sel = cb->getSelectedId();
                        if (onSlaveReturnGrantChanged)
                            onSlaveReturnGrantChanged (suid, sel >= 2 ? sel : 0);
                    };
                    addAndMakeVisible (cb);
                }
                resized();
            }

            size_t comboIdx = 0;
            for (const auto& s : slaves) {
                if (s.state != 0) continue;
                if (comboIdx < (size_t) slaveReturnCombos.size()) {
                    auto* cb = slaveReturnCombos[(int) comboIdx];
                    int wantedId = (s.returnChannels > 0) ? s.returnChannels : 1;
                    if (cb->getSelectedId() != wantedId)
                        cb->setSelectedId (wantedId, juce::dontSendNotification);
                    cb->setEnabled (s.returnChannels > 0 || activeRetCnt < StageNetworkSyncEngine::maxReturnSlaves);
                    ++comboIdx;
                }
            }
        }

        void resized() override
        {
            int x = 10, w = getWidth() - 20;
            int y = 8 + 17 + 15 + 12 + std::max (1, (int) physicalCoreLoads.size()) * 13 + 11 + 15 + 14 + 14 + 11 + 16 + 17;
            if (isFohMode) { fohContextLbl.setBounds (x, y, 56, 20); fohContextBox.setBounds (x + 58, y, w - 58, 20); y += 23; }
            quickNetRoleBtn.setBounds (x, y, w, 22); y += 27;
            clearOfflineBtn.setBounds (x + w - 42, y, 42, 16);
            y += 18;

            size_t comboIdx = 0;
            for (const auto& s : slaves) {
                if (y > getHeight() - 96) {
                    if (s.state == 0 && comboIdx < (size_t) slaveReturnCombos.size()) {
                        slaveReturnCombos[(int) comboIdx]->setVisible (false);
                        ++comboIdx;
                    }
                    continue;
                }
                if (s.state == 0 && comboIdx < (size_t) slaveReturnCombos.size()) {
                    auto* cb = slaveReturnCombos[(int) comboIdx];
                    cb->setVisible (true);
                    cb->setBounds (x + 12, y + 16, w - 12, 19);
                    ++comboIdx;
                    y += 38;
                } else {
                    y += 17;
                }
            }
            for (; comboIdx < (size_t) slaveReturnCombos.size(); ++comboIdx)
                slaveReturnCombos[(int) comboIdx]->setVisible (false);
        }
    };
    RightTelemetrySidebar rightSidebar;
    std::array<std::unique_ptr<juce::XmlElement>, 128> tempLivePresetGraphs;
    std::map<juce::uint32, juce::MemoryBlock> lastAppliedPluginState;
    std::map<juce::String, juce::MemoryBlock> factoryPluginStates;
    int loadingPresetPoolIdx = -1;
    GraphCanvas graphCanvas { mainGraph };
    juce::Viewport graphViewport;
    PresetSceneTreePanel presetTreePanel { matrixStore, presetDisplayOffset };
    bool showPresetSidebar = false, showRightSidebar = true, hideUnwiredModules = false, hideMidiModules = false, autoFitIoWidth = false, startOnLastPreset = false;
    LiveStageView liveView;
    PedalboardView pedalboardView { mainGraph, matrixStore };

    GalvanometerDisplay canvasTunerOverlay;
    juce::OwnedArray<PluginEditorWindow> openWindows;
    std::unique_ptr<juce::DocumentWindow> pluginBrowserWindow, groupsWindow, globalEqWindow, manualWindow, tunerWindow;
    std::vector<EqHardwareProfile> eqHardwareProfiles;
    juce::File currentConcertFile; std::unique_ptr<juce::FileChooser> fileChooser;
    struct TapTempoButton : public juce::TextButton
    {
        bool ledOn = false;
        TapTempoButton() : juce::TextButton ("  TAP") {}
        void paintButton (juce::Graphics& g, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown) override
        {
            juce::TextButton::paintButton (g, shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);
            auto led = juce::Rectangle<float> (6.0f, (float) getHeight() * 0.5f - 4.0f, 8.0f, 8.0f);
            if (ledOn) { g.setColour (juce::Colour (0x55ff2a2a)); g.fillEllipse (led.expanded (2.5f)); }
            g.setColour (ledOn ? juce::Colour (0xffff2e2e) : juce::Colour (0xff4a1818));
            g.fillEllipse (led);
            g.setColour (juce::Colours::black.withAlpha (0.5f)); g.drawEllipse (led, 0.8f);
        }
    };
    TapTempoButton tapBtn;
    struct CpuMeterDisplay : public juce::Component
    {
        float load = 0.0f;
        bool overloaded = false;
        void paint (juce::Graphics& g) override
        {
            auto b = getLocalBounds().toFloat().reduced (1.0f);
            auto textArea = b.removeFromTop (14.0f);
            g.setColour (overloaded ? juce::Colour (0xffe04f3e) : juce::Colours::lightgrey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold")));
            g.drawText (overloaded ? "OVERLOAD!" : ("CPU " + juce::String (load * 100.0f, 1) + "%"), textArea.toNearestInt(), juce::Justification::centredRight);

            auto barArea = b.withHeight (12.0f).withCentre ({ b.getCentreX(), b.getCentreY() });
            g.setColour (juce::Colour (0xff3a404d));
            g.fillRoundedRectangle (barArea, 3.5f);

            float clamped = juce::jlimit (0.0f, 1.0f, load);
            if (clamped > 0.005f) {
                g.setColour (clamped > 0.80f ? juce::Colour (0xffe04f3e) : (clamped > 0.55f ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6)));
                g.fillRoundedRectangle (barArea.withWidth (std::max (4.0f, barArea.getWidth() * clamped)), 3.5f);
            }
            g.setColour (juce::Colours::white.withAlpha (0.22f));
            g.drawRoundedRectangle (barArea, 3.5f, 1.0f);
        }
    };
    CpuMeterDisplay cpuMeter;
    juce::TextButton scanBtn { "Scan VST3/AU" }, groupsBtn { "Groups" },
                     renPresetBtn { "Rename" }, renSceneBtn { "Rename" }, storeSceneBtn { "Save Scene" },
                     tunerBtn { "TUNER" }, bpmBtn { "120 BPM" }, graphModeBtn { "GRAPH" }, pedalboardBtn { "PEDALBOARD" }, liveModeBtn { "LIVE VIEW" }, multiCpuBtn { "MULTI-CPU" };
    juce::ComboBox presetMenu, sceneMenu; juce::Label presetLbl, sceneLbl;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainComponent)
};
