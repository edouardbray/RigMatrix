/**
 * @file GraphCanvas.h
 * @brief Interactive nodal patch editor (GRAPH view) running on the Message Thread.
 *
 * Responsibilities:
 * - Renders RigBlockComponent cards with dynamic port labels (Feedback, A/B Box, PanBox, LOOPER6
 *   12-ch multi-out 1L/1R..6L/6R, MatrixMixer names/colors, and FAMC block badges).
 * - Handles cable creation/repatching, rubber-band multi-select, cross-window drag-cloning,
 *   and floating PluginWindow hosting with native OS title bars.
 * - Respects retired plugin pool nodes (ownerPreset == -999): never renders or deletes them live.
 */

#pragma once
#include <JuceHeader.h>
#include "RigMatrixEngine.h"
#include "ClickModule.h"
#include "BackingTrackModule.h"
#include "LooperModule.h"
#include "MatrixMixerModule.h"
#include "PanBoxModule.h"

/// @brief Floating native-titled window hosting a plugin/module editor with bypass, presets, MIDI Learn, and clone handle.
class PluginEditorWindow : public juce::DocumentWindow
{
public:
    juce::AudioProcessorGraph::NodeID ownerNodeID;
    bool dismissOnFocusLoss = false;
    bool dismissQueued = false;
    std::function<void (juce::uint32 srcUid, juce::Point<int> screenPos)> onCrossWindowDragMove;
    std::function<void (juce::uint32 srcUid, juce::Point<int> screenPos)> onCrossWindowDragDrop;
    std::function<bool (const juce::KeyPress&)> onForwardKeyPress;
    std::function<void()> onClose;

    PluginEditorWindow (const juce::String& name, juce::AudioProcessorEditor* editor, bool initialBypassed,
                        std::function<void()> onToggleByp, std::function<void()> onSavePreset,
                        std::function<void()> onLoadPreset, std::function<void()> onLearnParamClicked, std::function<void()> onCloseCb)
        : DocumentWindow (name, juce::Colour (0xff14161a), DocumentWindow::closeButton), onClose (std::move (onCloseCb))
    {
        setUsingNativeTitleBar (true);
        setResizable (true, false);
        holder = new EditorHolder (*this, editor, initialBypassed, std::move (onToggleByp), std::move (onSavePreset), std::move (onLoadPreset), std::move (onLearnParamClicked));
        setContentOwned (holder, true);
        centreAroundComponent (nullptr, getWidth(), getHeight());
        setVisible (true);
    }
    bool keyPressed (const juce::KeyPress& k) override
    {
        if (onForwardKeyPress && onForwardKeyPress (k)) return true;
        return DocumentWindow::keyPressed (k);
    }
    ~PluginEditorWindow() override
    {
        dismissQueued = true;
        onClose = nullptr;
        onForwardKeyPress = nullptr;
        onCrossWindowDragMove = nullptr;
        onCrossWindowDragDrop = nullptr;
    }
    void triggerCloseOnce()
    {
        if (!dismissQueued && onClose) {
            dismissQueued = true;
            auto cb = onClose;
            onClose = nullptr;
            juce::MessageManager::callAsync ([cb]() { if (cb) cb(); });
        }
    }
    void activeWindowStatusChanged() override
    {
        if (!dismissQueued && dismissOnFocusLoss && !isActiveWindow() && isVisible()
            && juce::ModalComponentManager::getInstance()->getNumModalComponents() == 0)
            triggerCloseOnce();
    }
    void closeButtonPressed() override { triggerCloseOnce(); }
    void syncBypassState (bool bypassed) { if (holder != nullptr) holder->bypBtn.setToggleState (bypassed, juce::dontSendNotification); }
    void setDropHighlight (bool active)
    {
        if (holder != nullptr && holder->isValidDropHover != active) {
            holder->isValidDropHover = active;
            holder->repaint();
        }
    }
    void setActiveParamLabel (const juce::String& paramName)
    {
        if (holder != nullptr)
            holder->learnBtn.setButtonText (paramName.isNotEmpty()
                ? ("MIDI Learn [" + paramName + "]")
                : "MIDI Learn (Touch knob)");
    }

private:
    struct CopyDragHandle : public juce::Component, public juce::SettableTooltipClient
    {
        PluginEditorWindow& ownerWin;
        bool isHovered = false;
        bool isDragging = false;

        explicit CopyDragHandle (PluginEditorWindow& w) : ownerWin (w)
        {
            setMouseCursor (juce::MouseCursor::DraggingHandCursor);
            setTooltip ("Drag & drop onto another matching module window to clone all settings, MIDI/BLK & color");
        }
        void mouseEnter (const juce::MouseEvent&) override { isHovered = true; repaint(); }
        void mouseExit  (const juce::MouseEvent&) override { isHovered = false; repaint(); }
        void mouseDown  (const juce::MouseEvent&) override { isDragging = false; }
        void mouseDrag  (const juce::MouseEvent& e) override
        {
            if (!isDragging && e.getDistanceFromDragStart() > 4) {
                isDragging = true;
                setMouseCursor (juce::MouseCursor::CrosshairCursor);
            }
            if (isDragging && ownerWin.onCrossWindowDragMove)
                ownerWin.onCrossWindowDragMove (ownerWin.ownerNodeID.uid, e.getScreenPosition());
        }
        void mouseUp (const juce::MouseEvent& e) override
        {
            setMouseCursor (juce::MouseCursor::DraggingHandCursor);
            if (isDragging) {
                isDragging = false;
                if (ownerWin.onCrossWindowDragDrop)
                    ownerWin.onCrossWindowDragDrop (ownerWin.ownerNodeID.uid, e.getScreenPosition());
            }
        }
        void paint (juce::Graphics& g) override
        {
            auto b = getLocalBounds().toFloat();
            g.setColour ((isHovered || isDragging) ? juce::Colour (0xff2ec4b6) : juce::Colour (0xff1f2633));
            g.fillRoundedRectangle (b, 4.0f);
            g.setColour ((isHovered || isDragging) ? juce::Colours::black : juce::Colour (0xff2ec4b6));
            g.drawRoundedRectangle (b.reduced (0.5f), 4.0f, 1.0f);

            float cx = b.getCentreX(), cy = b.getCentreY();
            g.drawRect (cx - 5.5f, cy - 2.0f, 7.5f, 7.5f, 1.4f);
            g.drawLine (cx - 2.0f, cy - 5.5f, cx + 5.5f, cy - 5.5f, 1.4f);
            g.drawLine (cx + 5.5f, cy - 5.5f, cx + 5.5f, cy + 2.0f, 1.4f);
        }
    };

    struct EditorHolder : public juce::Component
    {
        PluginEditorWindow& ownerWin;
        juce::TextButton bypBtn { "BYP" }, saveBtn { "Save" }, loadBtn { "Load" }, learnBtn { "MIDI Learn (Touch knob)" };
        CopyDragHandle copyHandle;
        std::unique_ptr<juce::AudioProcessorEditor> pluginEd;
        std::function<void()> triggerLearn;
        bool isValidDropHover = false;

        EditorHolder (PluginEditorWindow& win, juce::AudioProcessorEditor* ed, bool isByp, std::function<void()> onByp,
                      std::function<void()> onSave, std::function<void()> onLoad, std::function<void()> onLearn)
            : ownerWin (win), copyHandle (win), pluginEd (ed), triggerLearn (std::move (onLearn))
        {
            setWantsKeyboardFocus (true);
            bypBtn.setClickingTogglesState (true);
            bypBtn.setToggleState (isByp, juce::dontSendNotification);
            bypBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffe04f3e));
            bypBtn.onClick = std::move (onByp);

            saveBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028));
            saveBtn.onClick = std::move (onSave);
            loadBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028));
            loadBtn.onClick = std::move (onLoad);

            learnBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            learnBtn.onClick = [this]() { if (triggerLearn) triggerLearn(); };

            addAndMakeVisible (bypBtn); addAndMakeVisible (saveBtn); addAndMakeVisible (loadBtn);
            addAndMakeVisible (learnBtn); addAndMakeVisible (copyHandle);
            if (pluginEd != nullptr) {
                int ew = std::max (410, pluginEd->getWidth());
                int eh = std::max (160, pluginEd->getHeight());
                addAndMakeVisible (pluginEd.get());
                setSize (ew, eh + 30);
            } else {
                setSize (410, 220);
            }
        }
        ~EditorHolder() override
        {
            if (pluginEd != nullptr) {
                removeChildComponent (pluginEd.get());
                pluginEd.reset();
            }
        }
        void paintOverChildren (juce::Graphics& g) override
        {
            if (isValidDropHover) {
                g.setColour (juce::Colour (0xff2ec4b6).withAlpha (0.20f));
                g.fillAll();
                g.setColour (juce::Colour (0xff2ec4b6));
                g.drawRect (getLocalBounds().reduced (1), 3.0f);
            }
        }
        bool keyPressed (const juce::KeyPress& k) override
        {
            if (k == juce::KeyPress ('m', juce::ModifierKeys::commandModifier, 0) && triggerLearn) { triggerLearn(); return true; }
            if (ownerWin.onForwardKeyPress && ownerWin.onForwardKeyPress (k)) return true;
            return false;
        }
        void resized() override
        {
            auto top = getLocalBounds().removeFromTop (30).reduced (4, 3);
            bypBtn.setBounds (top.removeFromLeft (46)); top.removeFromLeft (4);
            saveBtn.setBounds (top.removeFromLeft (46)); top.removeFromLeft (4);
            loadBtn.setBounds (top.removeFromLeft (46)); top.removeFromLeft (6);
            copyHandle.setBounds (top.removeFromRight (28)); top.removeFromRight (4);
            learnBtn.setBounds (top);
            if (pluginEd != nullptr)
                pluginEd->setTopLeftPosition (0, 30);
        }
        void childBoundsChanged (juce::Component* child) override
        {
            if (child == pluginEd.get() && pluginEd != nullptr && !isResizingChild) {
                isResizingChild = true;
                int newW = std::max (410, pluginEd->getWidth());
                int newH = std::max (160, pluginEd->getHeight()) + 30;
                if (getWidth() != newW || getHeight() != newH)
                    setSize (newW, newH);
                isResizingChild = false;
            }
        }
        bool isResizingChild = false;
    };
    EditorHolder* holder = nullptr;
};

/// @brief Visual node block representing an audio/MIDI module, I/O bus, or LOOPER6 12-port output labels.
class RigBlockComponent : public juce::Component
{
public:
    int displayIndex = 0;
    juce::AudioProcessorGraph::Node::Ptr node;
    juce::StringArray channelNames;
    bool isLearningCC = false;
    bool isSelected = false;
    int syncMode = 0;
    std::atomic<float>* ioGainDbPtr = nullptr;
    std::atomic<float>* ioPeakPtr = nullptr;
    bool ioIsInputBlock = false;
    bool autoFitIoWidth = false;
    std::function<void (juce::AudioProcessorGraph::NodeID, bool isOut, int chIdx, juce::Point<int> screenPos)> onPortDragStart;
    std::function<void (juce::Point<int> screenPos)> onPortDragMove, onPortDragEnd;
    std::array<juce::uint32, 12>* customPalettePtr = nullptr;
    std::function<void (RigBlockComponent*)> onOpenEditor, onRemoveNode, onToggleBypass, onToggleSpillover, onToggleGlobalOnly, onSelectCC, onColorChanged;
    std::function<void (RigBlockComponent*, bool toggleAdditive)> onBlockClickedForSelect;
    std::function<void (RigBlockComponent*, juce::Point<int> delta)> onSelectedGroupDrag;
    std::function<void()> onBlockMoved, onOpenGlobalEq, onGroupDragEnded;
    bool globalEqActive = false;

    static juce::Colour getBlockAccentColour (const juce::AudioProcessorGraph::Node::Ptr& n)
    {
        juce::String hex = n->properties.getWithDefault ("color", "ff4ea8de").toString();
        return juce::Colour::fromString (hex.length() == 8 ? hex : ("ff" + hex));
    }

    static bool isNodeGlobalRig (const juce::AudioProcessorGraph::Node::Ptr& n)
    {
        if (n == nullptr) return false;
        return ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0
                || (bool) n->properties.getWithDefault ("spillover", false)
                || (bool) n->properties.getWithDefault ("globalOnly", false));
    }

    static bool isNodeBypassedOrSpilling (const juce::AudioProcessorGraph::Node::Ptr& n)
    {
        if (n == nullptr) return false;
        if ((bool) n->properties.getWithDefault ("spillover", false))
            return (bool) n->properties.getWithDefault ("spillBypassed", false);
        return n->isBypassed();
    }

    RigBlockComponent (juce::AudioProcessorGraph::Node::Ptr n) : node (std::move (n))
    {
        auto* proc = node->getProcessor();
        bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (proc) != nullptr);
        auto* mixer   = dynamic_cast<ParallelMixProcessor*> (proc);
        auto* fbProc  = dynamic_cast<FeedbackProcessor*> (proc);
        auto* panProc = dynamic_cast<PanBoxProcessor*> (proc);

        if (!isIO) {
            bypBtn.setButtonText ("BYP"); bypBtn.setClickingTogglesState (true);
            bypBtn.setToggleState (isNodeBypassedOrSpilling (node), juce::dontSendNotification);
            bypBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffe04f3e));
            bypBtn.onClick = [this]() { if (onToggleBypass) onToggleBypass (this); else node->setBypassed (bypBtn.getToggleState()); };
            addAndMakeVisible (bypBtn);

            soBtn.setButtonText ("S/O"); soBtn.setClickingTogglesState (true);
            soBtn.setToggleState ((bool) node->properties.getWithDefault ("spillover", false), juce::dontSendNotification);
            soBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
            soBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
            soBtn.onClick = [this]() {
                bool wantSO = soBtn.getToggleState();
                node->properties.set ("spillover", wantSO);
                if (wantSO) {
                    node->properties.set ("globalOnly", false);
                    glbBtn.setToggleState (false, juce::dontSendNotification);
                }
                if (onToggleSpillover) onToggleSpillover (this);
            };
            addAndMakeVisible (soBtn);

            glbBtn.setButtonText ("GLB"); glbBtn.setClickingTogglesState (true);
            glbBtn.setToggleState ((bool) node->properties.getWithDefault ("globalOnly", false), juce::dontSendNotification);
            glbBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff4ea8de));
            glbBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
            glbBtn.onClick = [this]() {
                bool wantGLB = glbBtn.getToggleState();
                node->properties.set ("globalOnly", wantGLB);
                if (wantGLB) {
                    node->properties.set ("spillover", false);
                    soBtn.setToggleState (false, juce::dontSendNotification);
                }
                if (onToggleGlobalOnly) onToggleGlobalOnly (this);
            };
            addAndMakeVisible (glbBtn);

            if (dynamic_cast<ClickProcessor*> (proc) != nullptr || dynamic_cast<BackingTrackProcessor*> (proc) != nullptr) {
                soBtn.setVisible (false);
                glbBtn.setVisible (false);
            }

            ccBtn.onClick = [this]() { if (onSelectCC) onSelectCC (this); };
            addAndMakeVisible (ccBtn);

            colBtn.setButtonText ("Col");
            colBtn.onClick = [this]() { showColorPicker(); };
            addAndMakeVisible (colBtn);

            auto* ufbProc = dynamic_cast<UltraFeedbackProcessor*> (proc);
            auto* abProc  = dynamic_cast<ABBoxProcessor*> (proc);
            bool isRenamable = (mixer != nullptr || fbProc != nullptr || ufbProc != nullptr || abProc != nullptr || panProc != nullptr || dynamic_cast<MatrixMixerProcessor*> (proc) != nullptr || dynamic_cast<NoiseGateProcessor*> (proc) != nullptr || dynamic_cast<FxLoopProcessor*> (proc) != nullptr || dynamic_cast<MidiMessageProcessor*> (proc) != nullptr || dynamic_cast<ParametricEq9Processor*> (proc) != nullptr || dynamic_cast<Looper6Processor*> (proc) != nullptr);
            if (isRenamable) {
                renBtn.setButtonText ("Ren"); renBtn.onClick = [this]() { promptRename(); };
                addAndMakeVisible (renBtn);
            }
            if (abProc != nullptr) {
                revBtn.setButtonText ("Rev");
                revBtn.setClickingTogglesState (true);
                revBtn.setToggleState (abProc->isReverse, juce::dontSendNotification);
                revBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffff9f1c));
                revBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
                revBtn.onClick = [this, abProc]() {
                    abProc->isReverse = revBtn.getToggleState();
                    if (onColorChanged) onColorChanged (this);
                    syncFromNode();
                };
                addAndMakeVisible (revBtn);
            }

            if (mixer != nullptr || fbProc != nullptr || ufbProc != nullptr || panProc != nullptr) {
                if (panProc != nullptr)
                    mixSlider.setLookAndFeel (&bipolarLnf);
                mixSlider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                mixSlider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 48, 13);
                if (panProc != nullptr) {
                    mixSlider.setRange (-100.0, 100.0, 1.0);
                    mixSlider.setDoubleClickReturnValue (true, 0.0);
                    mixSlider.setValue (panProc->panParam->get() * 100.0f, juce::dontSendNotification);
                } else {
                    mixSlider.setRange (0.0, ufbProc != nullptr ? 150.0 : 100.0, 1.0);
                    mixSlider.setTextValueSuffix (" %");
                    float initVal = (mixer != nullptr) ? mixer->mixParam->get() : (fbProc != nullptr ? fbProc->feedbackAmount.load() : ufbProc->feedbackParam->get());
                    mixSlider.setValue (initVal * 100.0f, juce::dontSendNotification);
                }
                mixSlider.onDragStart = [mixer, ufbProc, panProc]() {
                    if (mixer != nullptr)   mixer->mixParam->beginChangeGesture();
                    if (ufbProc != nullptr) ufbProc->feedbackParam->beginChangeGesture();
                    if (panProc != nullptr) panProc->panParam->beginChangeGesture();
                };
                mixSlider.onValueChange = [this, mixer, fbProc, ufbProc, panProc]() {
                    float v = (float) mixSlider.getValue() / 100.0f;
                    if (mixer != nullptr)   mixer->mixParam->setValueNotifyingHost (mixer->mixParam->convertTo0to1 (v));
                    if (fbProc != nullptr)  fbProc->feedbackAmount.store (v);
                    if (ufbProc != nullptr) ufbProc->feedbackParam->setValueNotifyingHost (ufbProc->feedbackParam->convertTo0to1 (v));
                    if (panProc != nullptr) panProc->panParam->setValueNotifyingHost (panProc->panParam->convertTo0to1 (v));
                };
                mixSlider.onDragEnd = [mixer, ufbProc, panProc]() {
                    if (mixer != nullptr)   mixer->mixParam->endChangeGesture();
                    if (ufbProc != nullptr) ufbProc->feedbackParam->endChangeGesture();
                    if (panProc != nullptr) panProc->panParam->endChangeGesture();
                };
                addAndMakeVisible (mixSlider);

                if (ufbProc != nullptr || mixer != nullptr) {
                    ceilSlider.setLookAndFeel (&bipolarLnf);
                    ceilSlider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
                    ceilSlider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 48, 13);
                    ceilSlider.setRange (-12.0, 12.0, 0.1);
                    ceilSlider.setTextValueSuffix (" dB");
                    ceilSlider.setDoubleClickReturnValue (true, mixer != nullptr ? 0.0 : 6.0);
                    ceilSlider.setValue (mixer != nullptr ? mixer->outGainDbParam->get() : ufbProc->ceilingDbParam->get(), juce::dontSendNotification);
                    ceilSlider.onDragStart = [mixer, ufbProc]() {
                        if (mixer != nullptr) mixer->outGainDbParam->beginChangeGesture();
                        if (ufbProc != nullptr) ufbProc->ceilingDbParam->beginChangeGesture();
                    };
                    ceilSlider.onValueChange = [this, mixer, ufbProc]() {
                        float db = (float) ceilSlider.getValue();
                        if (mixer != nullptr) mixer->outGainDbParam->setValueNotifyingHost (mixer->outGainDbParam->convertTo0to1 (db));
                        if (ufbProc != nullptr) ufbProc->ceilingDbParam->setValueNotifyingHost (ufbProc->ceilingDbParam->convertTo0to1 (db));
                    };
                    ceilSlider.onDragEnd = [mixer, ufbProc]() {
                        if (mixer != nullptr) mixer->outGainDbParam->endChangeGesture();
                        if (ufbProc != nullptr) ufbProc->ceilingDbParam->endChangeGesture();
                    };
                    addAndMakeVisible (ceilSlider);
                }
            } else if (proc->hasEditor()) {
                editBtn.setButtonText ("EDIT"); editBtn.onClick = [this]() { if (onOpenEditor) onOpenEditor (this); };
                addAndMakeVisible (editBtn);
            }
            syncFromNode();
        }
        refreshBlockSize();
    }
    ~RigBlockComponent() override { mixSlider.setLookAndFeel (nullptr); ceilSlider.setLookAndFeel (nullptr); }
    void refreshBlockSize()
    {
        auto* proc = node->getProcessor();
        bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (proc) != nullptr);
        bool isAB = (dynamic_cast<ABBoxProcessor*> (proc) != nullptr);
        bool isMatrix = (dynamic_cast<MatrixMixerProcessor*> (proc) != nullptr);
        bool isDualKnob = (dynamic_cast<ParallelMixProcessor*> (proc) != nullptr
                           || dynamic_cast<UltraFeedbackProcessor*> (proc) != nullptr);
        bool isMixOrFb = (isDualKnob || dynamic_cast<FeedbackProcessor*> (proc) != nullptr
                          || dynamic_cast<PanBoxProcessor*> (proc) != nullptr);
        bool isGate = (dynamic_cast<NoiseGateProcessor*> (proc) != nullptr);
        bool hasBothEditAndRen = ((editBtn.isVisible() || revBtn.isVisible()) && renBtn.isVisible());
        int maxPorts = std::max (numInPorts(), numOutPorts());
        int ioW = 236;
        if (isIO && autoFitIoWidth) {
            juce::Font portFont (juce::FontOptions().withPointHeight (10.5f));
            float maxTextW = 0.0f;
            for (const auto& chName : channelNames)
                maxTextW = std::max (maxTextW, juce::GlyphArrangement::getStringWidth (portFont, chName));
            ioW = juce::jlimit (236, 440, (int) std::ceil (maxTextW) + 122);
        }
        int targetW = isIO ? ioW : (isMatrix ? 284 : (isDualKnob ? 256 : (isAB ? 226 : 196)));
        int targetH = isGate ? 106 : (isMixOrFb ? 128 : (isIO ? std::max (98, 34 + maxPorts * 24) : std::max (hasBothEditAndRen ? 104 : 86, 42 + maxPorts * 16)));
        if (getWidth() != targetW || getHeight() != targetH)
            setSize (targetW, targetH);
    }

    void bindIoGain (std::atomic<float>* gainPtr, std::atomic<float>* peakPtr, bool isInput)
    {
        ioGainDbPtr = gainPtr;
        ioPeakPtr = peakPtr;
        ioIsInputBlock = isInput;
        if (ioGainDbPtr == nullptr) return;
        mixSlider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
        mixSlider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 52, 14);
        mixSlider.setRange (-60.0, 12.0, 0.1);
        mixSlider.setDoubleClickReturnValue (true, 0.0);
        mixSlider.setTextValueSuffix (" dB");
        mixSlider.setValue (ioGainDbPtr->load(), juce::dontSendNotification);
        mixSlider.onValueChange = [this]() { if (ioGainDbPtr != nullptr) ioGainDbPtr->store ((float) mixSlider.getValue()); };
        addAndMakeVisible (mixSlider);
        if (!isInput) {
            eqBtn.setButtonText ("EQ");
            eqBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            eqBtn.onClick = [this]() { if (onOpenGlobalEq) onOpenGlobalEq(); };
            addAndMakeVisible (eqBtn);
        }
        refreshBlockSize();
        resized();
    }

    void syncFromNode()
    {
        refreshBlockSize();
        bypBtn.setToggleState (isNodeBypassedOrSpilling (node), juce::dontSendNotification);
        soBtn.setToggleState ((bool) node->properties.getWithDefault ("spillover", false), juce::dontSendNotification);
        glbBtn.setToggleState ((bool) node->properties.getWithDefault ("globalOnly", false), juce::dontSendNotification);
        auto acc = getBlockAccentColour (node);
        colBtn.setColour (juce::TextButton::buttonColourId, acc);
        colBtn.setColour (juce::TextButton::textColourOffId, acc.getPerceivedBrightness() > 0.55f ? juce::Colours::black : juce::Colours::white);
        if (syncMode == MidiSyncBridge::SyncFAMC) {
            int fId = (int) node->properties.getWithDefault ("famcBlockId", 0);
            int fXY = (int) node->properties.getWithDefault ("famcXY", 0);
            ccBtn.setButtonText (fId > 0 ? MidiSyncBridge::getFamcCodeForId (fId, fXY) : "BLK:--");
            ccBtn.setColour (juce::TextButton::buttonColourId, fId > 0 ? (fXY == 1 ? juce::Colour (0xff7a3e65) : juce::Colour (0xff5c3a6e)) : juce::Colour (0xff1a1d24));
        } else {
            int cc = (int) node->properties.getWithDefault ("bypassCC", -1);
            ccBtn.setButtonText (isLearningCC ? "LEARN..." : (cc >= 0 ? ("CC:" + juce::String (cc)) : "CC:--"));
            ccBtn.setColour (juce::TextButton::buttonColourId, isLearningCC ? juce::Colour (0xffff9f1c) : (cc >= 0 ? juce::Colour (0xff234561) : juce::Colour (0xff1a1d24)));
        }
        if (auto* ab = dynamic_cast<ABBoxProcessor*> (node->getProcessor())) {
            bool isB = isNodeBypassedOrSpilling (node);
            revBtn.setToggleState (ab->isReverse, juce::dontSendNotification);
            // isB == false (active) -> signal routed to A ("OUT A" / "IN A")
            // isB == true (bypassed) -> signal routed to B ("OUT B" / "IN B")
            bypBtn.setButtonText (ab->isReverse ? (isB ? "IN B" : "IN A") : (isB ? "OUT B" : "OUT A"));
            bypBtn.setColour (juce::TextButton::buttonOnColourId,  juce::Colour (0xffff9f1c));
            bypBtn.setColour (juce::TextButton::textColourOnId,   juce::Colours::black);
            bypBtn.setColour (juce::TextButton::buttonColourId,    juce::Colour (0xff2ec4b6));
            bypBtn.setColour (juce::TextButton::textColourOffId,  juce::Colours::black);
        }
        if (auto* m = dynamic_cast<ParallelMixProcessor*> (node->getProcessor())) {
            if (!mixSlider.isMouseButtonDown()) mixSlider.setValue (m->mixParam->get() * 100.0f, juce::dontSendNotification);
            if (!ceilSlider.isMouseButtonDown()) ceilSlider.setValue (m->outGainDbParam->get(), juce::dontSendNotification);
        }
        if (auto* fb = dynamic_cast<FeedbackProcessor*> (node->getProcessor()))
            mixSlider.setValue (fb->feedbackAmount.load() * 100.0f, juce::dontSendNotification);
        if (auto* pb = dynamic_cast<PanBoxProcessor*> (node->getProcessor()))
            if (!mixSlider.isMouseButtonDown())
                mixSlider.setValue (pb->panParam->get() * 100.0f, juce::dontSendNotification);
        if (auto* ufb = dynamic_cast<UltraFeedbackProcessor*> (node->getProcessor())) {
            if (!mixSlider.isMouseButtonDown()) mixSlider.setValue (ufb->feedbackParam->get() * 100.0f, juce::dontSendNotification);
            if (!ceilSlider.isMouseButtonDown()) ceilSlider.setValue (ufb->ceilingDbParam->get(), juce::dontSendNotification);
        }
        if (ioGainDbPtr != nullptr)
            mixSlider.setValue (ioGainDbPtr->load(), juce::dontSendNotification);
        repaint();
    }

    int numInPorts() const
    {
        if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor()))
            return (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode) ? channelNames.size() : 0;
        if (auto* mx = dynamic_cast<MatrixMixerProcessor*> (node->getProcessor()))
            return mx->getTotalPhysicalInputs();
        if (auto* ab = dynamic_cast<ABBoxProcessor*> (node->getProcessor()))
            return ab->isReverse ? (ab->isStereo ? 4 : 2) : (ab->isStereo ? 2 : 1);
        return node->getProcessor()->getTotalNumInputChannels();
    }
    int numOutPorts() const
    {
        if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor()))
            return (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode) ? channelNames.size() : 0;
        if (auto* mx = dynamic_cast<MatrixMixerProcessor*> (node->getProcessor()))
            return mx->getTotalPhysicalOutputs();
        if (auto* lp = dynamic_cast<Looper6Processor*> (node->getProcessor()))
            return lp->multiOutMode.load (std::memory_order_relaxed) ? 12 : 2;
        if (auto* ab = dynamic_cast<ABBoxProcessor*> (node->getProcessor()))
            return ab->isReverse ? (ab->isStereo ? 2 : 1) : (ab->isStereo ? 4 : 2);
        return node->getProcessor()->getTotalNumOutputChannels();
    }

    juce::Point<int> getPortCenterInParent (bool isOut, int idx) const
    {
        if (!isOut) {
            if (auto* ng = dynamic_cast<NoiseGateProcessor*> (node->getProcessor())) {
                int halfIn = ng->isStereo ? 2 : 1;
                if (idx >= halfIn) {
                    int keyIdx = idx - halfIn;
                    float x = getWidth() * (float (keyIdx + 1) / float (halfIn + 1));
                    return getPosition() + juce::Point<int> ((int) x, getHeight() - 5);
                }
                float y = getHeight() * (float (idx + 1) / float (halfIn + 1));
                return getPosition() + juce::Point<int> (6, (int) y);
            }
        }
        int count = isOut ? numOutPorts() : numInPorts();
        float y = getHeight() * (float (idx + 1) / float (count + 1));
        return getPosition() + juce::Point<int> (isOut ? getWidth() - 6 : 6, (int) y);
    }

    void paint (juce::Graphics& g) override
    {
        auto b = getLocalBounds().toFloat().withTrimmedTop (10.0f).reduced (6.0f, 2.0f);
        bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor()) != nullptr);
        auto accent = getBlockAccentColour (node);
        bool isBypVis = isNodeBypassedOrSpilling (node);
        g.setColour (isBypVis ? juce::Colour (0xff18191d) : (isIO ? juce::Colour (0xff1b2430) : accent.darker (0.78f)));
        g.fillRoundedRectangle (b, 7.0f);
        g.setColour (isBypVis ? accent.withAlpha (0.35f) : accent);
        g.drawRoundedRectangle (b, 7.0f, 1.9f);
        if (isSelected) {
            g.setColour (juce::Colour (0xff4ea8de).withAlpha (0.22f));
            g.fillRoundedRectangle (b.expanded (3.0f), 9.0f);
            g.setColour (juce::Colour (0xff7cc6fe));
            g.drawRoundedRectangle (b.expanded (3.0f), 9.0f, 2.0f);
        }

        juce::String titleTxt = node->getProcessor()->getName();
        juce::Font titleFont (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold"));
        float maxPillW = (float) getWidth() - (isIO ? 28.0f : 48.0f);
        float pillW = juce::jlimit (48.0f, std::max (52.0f, maxPillW), juce::GlyphArrangement::getStringWidth (titleFont, titleTxt) + 16.0f);
        juce::Rectangle<float> titlePill { ((float) getWidth() - pillW) * 0.5f, 1.0f, pillW, 17.0f };
        g.setColour (juce::Colour (0xff181b22));
        g.fillRoundedRectangle (titlePill, 8.5f);
        g.setColour (isBypVis ? accent.withAlpha (0.45f) : accent);
        g.drawRoundedRectangle (titlePill, 8.5f, 1.4f);
        g.setColour (juce::Colours::white);
        g.setFont (titleFont);
        g.drawFittedText (titleTxt, titlePill.toNearestInt().reduced (5, 0), juce::Justification::centred, 1);

        juce::String followLbl = node->properties.getWithDefault ("midiFollowLabel", "").toString();
        if (followLbl.isNotEmpty()) {
            auto tagFont = juce::Font (juce::FontOptions().withPointHeight (9.5f).withStyle ("Bold"));
            juce::String tagTxt = "-> " + followLbl;
            int maxW = std::max (20, renBtn.getX() - (int) b.getX() - 10);
            g.setFont (tagFont);
            g.setColour (juce::Colour (0xffff9f1c));
            g.drawFittedText (tagTxt, (int) b.getX() + 7, renBtn.getY(), maxW, renBtn.getHeight(), juce::Justification::centredLeft, 1);
        }

        if (isIO && ioPeakPtr != nullptr) {
            float meterX = ioIsInputBlock ? 82.0f : (float) (getWidth() - 94);
            float meterH = std::min (180.0f, (float) getHeight() - 32.0f);
            juce::Rectangle<float> meterRect { meterX, ((float) getHeight() - meterH) * 0.5f + 6.0f, 10.0f, meterH };
            g.setColour (juce::Colour (0xff0b0d11));
            g.fillRoundedRectangle (meterRect, 2.5f);

            float pk = ioPeakPtr->load (std::memory_order_relaxed);
            float db = (pk > 1e-6f) ? juce::Decibels::gainToDecibels (pk) : -60.0f;
            float norm = juce::jlimit (0.0f, 1.0f, (db + 60.0f) / 66.0f); // -60 dB to +6 dB (0 dB = 60/66 = 0.909)
            float fillH = meterRect.getHeight() * norm;
            if (fillH > 0.5f) {
                g.setColour (db > 0.0f ? juce::Colour (0xffe04f3e) : (db > -6.0f ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6)));
                g.fillRoundedRectangle (meterRect.getX() + 1.0f, meterRect.getBottom() - fillH, meterRect.getWidth() - 2.0f, fillH, 2.0f);
            }
            if (!ioIsInputBlock) {
                float zeroY = meterRect.getBottom() - meterRect.getHeight() * (60.0f / 66.0f);
                g.setColour (juce::Colours::white.withAlpha (0.9f));
                g.drawLine (meterRect.getX() - 2.0f, zeroY, meterRect.getRight() + 2.0f, zeroY, 1.4f);
            }
        }

        auto drawPorts = [&](bool isOut, int cnt) {
            auto* ng = (!isOut) ? dynamic_cast<NoiseGateProcessor*> (node->getProcessor()) : nullptr;
            int ngHalf = (ng != nullptr) ? (ng->isStereo ? 2 : 1) : cnt;
            for (int i = 0; i < cnt; ++i) {
                if (ng != nullptr && i >= ngHalf) {
                    int keyIdx = i - ngHalf;
                    float x = getWidth() * (float (keyIdx + 1) / float (ngHalf + 1));
                    g.setColour (juce::Colour (0xffe9c46a));
                    g.fillEllipse (x - 5.0f, (float) getHeight() - 10.0f, 10.0f, 10.0f);
                    g.setColour (juce::Colour (0xffe9c46a));
                    g.setFont (juce::Font (juce::FontOptions().withPointHeight (8.5f).withStyle ("Bold")));
                    g.drawText (ng->isStereo ? ("Key " + juce::String (keyIdx + 1)) : "Key", (int) x - 18, getHeight() - 22, 36, 11, juce::Justification::centred);
                    continue;
                }
                int sideCnt = (ng != nullptr) ? ngHalf : cnt;
                float y = getHeight() * (float (i + 1) / float (sideCnt + 1));
                g.setColour (isOut ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6));
                g.fillEllipse ((isOut ? getWidth() - 11.0f : 1.0f), y - 5.0f, 10.0f, 10.0f);
                if (isIO && i < channelNames.size() && ((ioIsInputBlock && isOut) || (!ioIsInputBlock && !isOut))) {
                    g.setColour (juce::Colours::lightgrey); g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f)));
                    int textX = ioIsInputBlock ? 98 : 16;
                    int textW = getWidth() - 114;
                    g.drawText (channelNames[i], textX, (int) y - 8, textW, 16, ioIsInputBlock ? juce::Justification::centredRight : juce::Justification::centredLeft);
                }
            }
        };
        drawPorts (false, numInPorts()); drawPorts (true, numOutPorts());
        auto* fb = dynamic_cast<FeedbackProcessor*> (node->getProcessor());
        auto* ufb = dynamic_cast<UltraFeedbackProcessor*> (node->getProcessor());
        if (fb != nullptr || ufb != nullptr) {
            g.setColour (juce::Colours::lightgrey.withAlpha (0.85f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (8.5f).withStyle ("Bold")));
            int halfIn = ((fb != nullptr) ? fb->isStereo : ufb->isStereo) ? 2 : 1;
            for (int i = 0; i < numInPorts(); ++i) {
                float y = getHeight() * (float (i + 1) / float (numInPorts() + 1));
                g.drawText (i < halfIn ? "In" : "Ret", 13, (int) y - 6, 24, 12, juce::Justification::left);
            }
            for (int i = 0; i < numOutPorts(); ++i) {
                float y = getHeight() * (float (i + 1) / float (numOutPorts() + 1));
                g.drawText ("Snd", getWidth() - 37, (int) y - 6, 24, 12, juce::Justification::right);
            }
        }
        if (auto* ab = dynamic_cast<ABBoxProcessor*> (node->getProcessor())) {
            g.setColour (juce::Colours::lightgrey.withAlpha (0.85f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (8.5f).withStyle ("Bold")));
            int chPerBus = ab->isStereo ? 2 : 1;
            if (!ab->isReverse) {
                for (int i = 0; i < numOutPorts(); ++i) {
                    float y = getHeight() * (float (i + 1) / float (numOutPorts() + 1));
                    g.drawText (i < chPerBus ? "Out A" : "Out B", getWidth() - 44, (int) y - 6, 31, 12, juce::Justification::right);
                }
            } else {
                for (int i = 0; i < numInPorts(); ++i) {
                    float y = getHeight() * (float (i + 1) / float (numInPorts() + 1));
                    g.drawText (i < chPerBus ? "In A" : "In B", 13, (int) y - 6, 31, 12, juce::Justification::left);
                }
            }
        }
        if (dynamic_cast<PanBoxProcessor*> (node->getProcessor()) != nullptr) {
            g.setColour (juce::Colours::lightgrey.withAlpha (0.85f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (8.5f).withStyle ("Bold")));
            for (int i = 0; i < numOutPorts(); ++i) {
                float y = getHeight() * (float (i + 1) / float (numOutPorts() + 1));
                g.drawText (i == 0 ? "Out L" : "Out R", getWidth() - 44, (int) y - 6, 31, 12, juce::Justification::right);
            }
        }
        if (auto* mx = dynamic_cast<MatrixMixerProcessor*> (node->getProcessor())) {
            g.setColour (juce::Colours::lightgrey.withAlpha (0.88f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (8.5f).withStyle ("Bold")));
            const bool st = mx->isStereo;
            for (int i = 0; i < numInPorts(); ++i) {
                float y = getHeight() * (float (i + 1) / float (numInPorts() + 1));
                juce::String lbl = st
                    ? ("In " + juce::String ((i / 2) + 1) + ((i % 2 == 0) ? "L" : "R"))
                    : ("In " + juce::String (i + 1));
                g.drawText (lbl, 14, (int) y - 6, 44, 12, juce::Justification::left);
            }
            for (int i = 0; i < numOutPorts(); ++i) {
                float y = getHeight() * (float (i + 1) / float (numOutPorts() + 1));
                juce::String lbl = st
                    ? ("Out " + juce::String ((i / 2) + 1) + ((i % 2 == 0) ? "L" : "R"))
                    : ("Out " + juce::String (i + 1));
                g.drawText (lbl, getWidth() - 58, (int) y - 6, 44, 12, juce::Justification::right);
            }
        }
        if (auto* lp = dynamic_cast<Looper6Processor*> (node->getProcessor())) {
            g.setColour (juce::Colours::lightgrey.withAlpha (0.85f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (8.5f).withStyle ("Bold")));
            const bool isMulti = lp->multiOutMode.load (std::memory_order_relaxed);
            for (int i = 0; i < numOutPorts(); ++i) {
                float y = getHeight() * (float (i + 1) / float (numOutPorts() + 1));
                if (isMulti) {
                    const juce::String lbl = juce::String ((i / 2) + 1) + ((i % 2 == 0) ? "L" : "R");
                    g.drawText (lbl, getWidth() - 40, (int) y - 6, 26, 12, juce::Justification::right);
                } else {
                    g.drawText (i == 0 ? "Out L" : "Out R", getWidth() - 44, (int) y - 6, 31, 12, juce::Justification::right);
                }
            }
        }

        if (!isIO) {
            bool isGlobalSO = isNodeGlobalRig (node) && (dynamic_cast<ClickProcessor*> (node->getProcessor()) == nullptr)
                  && (dynamic_cast<BackingTrackProcessor*> (node->getProcessor()) == nullptr);

            float cx = 11.0f, cy = 8.5f, r = 7.5f;
            g.setColour (juce::Colour (0xff181b22));
            g.fillEllipse (cx - r, cy - r, r * 2.0f, r * 2.0f);
            g.setColour (isGlobalSO ? juce::Colours::grey.withAlpha (0.35f) : juce::Colour (0xffe04f3e));
            g.drawEllipse (cx - r, cy - r, r * 2.0f, r * 2.0f, 1.5f);
            g.drawLine (cx - 3.0f, cy - 3.0f, cx + 3.0f, cy + 3.0f, 1.6f);
            g.drawLine (cx - 3.0f, cy + 3.0f, cx + 3.0f, cy - 3.0f, 1.6f);

            juce::String idTxt = juce::String (displayIndex > 0 ? displayIndex : (int) node->nodeID.uid);
            float badgeW = std::max (18.0f, 8.0f + (float) idTxt.length() * 5.5f);
            float badgeH = 15.0f;
            juce::Rectangle<float> idBadge { (float) getWidth() - badgeW - 3.5f, 1.0f, badgeW, badgeH };
            g.setColour (juce::Colour (0xff181b22));
            g.fillRoundedRectangle (idBadge, 7.5f);
            g.setColour (accent.withAlpha (0.85f));
            g.drawRoundedRectangle (idBadge, 7.5f, 1.3f);
            g.setColour (juce::Colours::lightgrey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (9.5f).withStyle ("Bold")));
            g.drawText (idTxt, idBadge.toNearestInt(), juce::Justification::centred, false);
        }
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (dynamic_cast<MissingPluginProcessor*> (node->getProcessor()) != nullptr) {
            auto b = getLocalBounds().toFloat().withTrimmedTop (10.0f).reduced (6.0f, 2.0f);
            float mx = b.getRight() - 26.0f, my = b.getCentreY() + 13.0f, mr = 11.5f;
            g.setColour (juce::Colour (0xf214171e));
            g.fillEllipse (mx - mr, my - mr, mr * 2.0f, mr * 2.0f);
            g.setColour (juce::Colour (0xffe04f3e));
            g.drawEllipse (mx - mr, my - mr, mr * 2.0f, mr * 2.0f, 2.0f);
            g.drawLine (mx - 5.0f, my - 5.0f, mx + 5.0f, my + 5.0f, 2.3f);
            g.drawLine (mx - 5.0f, my + 5.0f, mx + 5.0f, my - 5.0f, 2.3f);
        }
    }
    void resized() override
    {
        auto innerFrame = getLocalBounds().withTrimmedTop (12).withTrimmedBottom (4).reduced (13, 4);
        if (ioGainDbPtr != nullptr && mixSlider.isVisible()) {
            if (ioIsInputBlock) {
                mixSlider.setBounds (16, innerFrame.getCentreY() - 31, 58, 62);
            } else {
                mixSlider.setBounds (getWidth() - 78, innerFrame.getCentreY() - 39, 58, 56);
                eqBtn.setBounds     (getWidth() - 72, innerFrame.getCentreY() + 20, 46, 18);
                eqBtn.setColour (juce::TextButton::buttonColourId, globalEqActive ? juce::Colour (0xff2ec4b6) : juce::Colour (0xff234561));
                eqBtn.setColour (juce::TextButton::textColourOffId, globalEqActive ? juce::Colours::black : juce::Colours::white);
            }
            return;
        }
             if (mixSlider.isVisible()) {
            int startY = std::max (innerFrame.getY() + 2, innerFrame.getCentreY() - 48);
            bypBtn.setBounds (innerFrame.getX(), startY, 58, 17);
            soBtn.setBounds  (innerFrame.getX(), startY + 19, 58, 17);
            glbBtn.setBounds (innerFrame.getX(), startY + 38, 58, 17);
            ccBtn.setBounds  (innerFrame.getX(), startY + 57, 58, 17);
            colBtn.setBounds (innerFrame.getX(), startY + 76, 58, 17);
            if (ceilSlider.isVisible()) {
                mixSlider.setBounds  (innerFrame.getX() + 62,  startY + 14, 60, 62);
                ceilSlider.setBounds (innerFrame.getX() + 126, startY + 14, 60, 62);
                if (renBtn.isVisible()) renBtn.setBounds (innerFrame.getRight() - 32, startY + 36, 32, 20);
            } else {
                if (renBtn.isVisible()) renBtn.setBounds (innerFrame.getRight() - 32, startY + 36, 32, 20);
                mixSlider.setBounds (innerFrame.getX() + 62, startY + 14, 62, 62);
            }
        } else if (bypBtn.isVisible()) {
            bool isAB = (dynamic_cast<ABBoxProcessor*> (node->getProcessor()) != nullptr);
            bool isMatrix = (dynamic_cast<MatrixMixerProcessor*> (node->getProcessor()) != nullptr);
            bool hasBoth = ((editBtn.isVisible() || revBtn.isVisible()) && renBtn.isVisible());
            int startY = std::max (innerFrame.getY() + 4, innerFrame.getCentreY() - (hasBoth ? 32 : 22));
            int btnOffX = isMatrix ? std::max (0, (innerFrame.getWidth() - 154) / 2) : (isAB ? 12 : 0);
            int bypW    = 62;
            int col2X   = innerFrame.getX() + btnOffX + bypW + 4;
            int col3X   = col2X + 45;
            if (dynamic_cast<ClickProcessor*> (node->getProcessor()) != nullptr) {
                int halfW = (innerFrame.getWidth() - 6) / 2;
                bypBtn.setBounds  (innerFrame.getX(), startY, halfW, 21);
                ccBtn.setBounds   (innerFrame.getX() + halfW + 6, startY, halfW, 21);
                colBtn.setBounds  (innerFrame.getX(), startY + 25, halfW, 19);
                editBtn.setBounds (innerFrame.getX() + halfW + 6, startY + 25, halfW, 19);
            } else {
                bypBtn.setBounds  (innerFrame.getX() + btnOffX, startY, bypW, 21);
                soBtn.setBounds   (col2X, startY, 41, 21);
                glbBtn.setBounds  (col3X, startY, 43, 21);
                ccBtn.setBounds   (innerFrame.getX() + btnOffX, startY + 25, bypW, 19);
                colBtn.setBounds  (col2X, startY + 25, 41, 19);
                if (editBtn.isVisible()) {
                    editBtn.setBounds (col3X, startY + 25, 43, 19);
                    if (renBtn.isVisible())
                        renBtn.setBounds (col3X, startY + 48, 43, 18);
                } else if (revBtn.isVisible()) {
                    revBtn.setBounds (col3X, startY + 25, 43, 19);
                    if (renBtn.isVisible())
                        renBtn.setBounds (col3X, startY + 48, 43, 18);
                } else if (renBtn.isVisible()) {
                    renBtn.setBounds (col3X, startY + 25, 43, 19);
                }
            }
        }
    }

    void mouseDoubleClick (const juce::MouseEvent& e) override { if (e.y <= 24) promptRename(); }

    void promptRename()
    {
        auto* mx  = dynamic_cast<ParallelMixProcessor*> (node->getProcessor());
        auto* fx  = dynamic_cast<FxLoopProcessor*> (node->getProcessor());
        auto* md  = dynamic_cast<MidiMessageProcessor*> (node->getProcessor());
        auto* fb  = dynamic_cast<FeedbackProcessor*> (node->getProcessor());
        auto* ufb = dynamic_cast<UltraFeedbackProcessor*> (node->getProcessor());
        auto* ng  = dynamic_cast<NoiseGateProcessor*> (node->getProcessor());
auto* eq  = dynamic_cast<ParametricEq9Processor*> (node->getProcessor());
auto* ab  = dynamic_cast<ABBoxProcessor*> (node->getProcessor());
auto* mmx = dynamic_cast<MatrixMixerProcessor*> (node->getProcessor());
auto* pb  = dynamic_cast<PanBoxProcessor*> (node->getProcessor());
auto* lp  = dynamic_cast<Looper6Processor*> (node->getProcessor());
if (mx == nullptr && fx == nullptr && md == nullptr && fb == nullptr && ufb == nullptr && ng == nullptr && eq == nullptr && ab == nullptr && mmx == nullptr && pb == nullptr && lp == nullptr) return;

auto* aw = new juce::AlertWindow ("Rename Module", "Enter custom prefix name:", juce::MessageBoxIconType::NoIcon);
juce::String curLbl = mx ? mx->userLabel : (fx ? fx->userLabel : (md ? md->userLabel : (fb ? fb->userLabel : (ufb ? ufb->userLabel : (ng ? ng->userLabel : (eq ? eq->userLabel : (ab ? ab->userLabel : (mmx ? mmx->userLabel : (pb ? pb->userLabel : lp->userLabel)))))))));
aw->addTextEditor ("prefix", curLbl, "Prefix:");
aw->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
aw->enterModalState (true, juce::ModalCallbackFunction::create ([this, aw, mx, fx, md, fb, ufb, ng, eq, ab, mmx, pb, lp](int res) {
    if (res == 1) {
        juce::String txt = aw->getTextEditorContents ("prefix").trim();
        if (mx) mx->userLabel = txt; if (fx) fx->userLabel = txt; if (md) md->userLabel = txt; if (fb) fb->userLabel = txt; if (ufb) ufb->userLabel = txt; if (ng) ng->userLabel = txt; if (eq) eq->userLabel = txt; if (ab) ab->userLabel = txt; if (mmx) mmx->userLabel = txt; if (pb) pb->userLabel = txt; if (lp) lp->userLabel = txt;
                if (onColorChanged) onColorChanged (this);
                repaint();
            }
            delete aw;
        }));
    }


    void mouseDown (const juce::MouseEvent& e) override
    {
        bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor()) != nullptr);
        bool isGlobalSO = isNodeGlobalRig (node) && (dynamic_cast<ClickProcessor*> (node->getProcessor()) == nullptr)
                  && (dynamic_cast<BackingTrackProcessor*> (node->getProcessor()) == nullptr);

        if (!isIO && !isGlobalSO && e.getPosition().getDistanceFrom ({ 11, 8 }) <= 10) {
            juce::Component::SafePointer<RigBlockComponent> safeBlk (this);
            juce::MessageManager::callAsync ([safeBlk]() { if (safeBlk != nullptr && safeBlk->onRemoveNode) safeBlk->onRemoveNode (safeBlk.getComponent()); });
            return;
        }
        if (e.mods.isPopupMenu() && !isIO) {
            juce::Component::SafePointer<RigBlockComponent> safeBlk (this);
            juce::MessageManager::callAsync ([safeBlk]() { if (safeBlk != nullptr) safeBlk->showColorPicker(); });
            return;
        }
        draggingPort = false;
        for (int i = 0; i < numOutPorts(); ++i) if (e.getPosition().getDistanceFrom (getPortCenterInParent (true, i) - getPosition()) < 12) { draggingPort = true; if (onPortDragStart) onPortDragStart (node->nodeID, true, i, e.getScreenPosition()); return; }
        for (int i = 0; i < numInPorts(); ++i)  if (e.getPosition().getDistanceFrom (getPortCenterInParent (false, i) - getPosition()) < 12) { draggingPort = true; if (onPortDragStart) onPortDragStart (node->nodeID, false, i, e.getScreenPosition()); return; }
        if (onBlockClickedForSelect) onBlockClickedForSelect (this, e.mods.isCommandDown() || e.mods.isShiftDown());
        if (onBlockMoved) onBlockMoved();
        dragStartPos = getPosition();
        dragger.startDraggingComponent (this, e);
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (draggingPort) {
            if (onPortDragMove) onPortDragMove (e.getScreenPosition());
        } else {
            auto prevPos = getPosition();
            dragger.dragComponent (this, e, nullptr);
            auto delta = getPosition() - prevPos;
            if (isSelected && onSelectedGroupDrag && (delta.x != 0 || delta.y != 0))
                onSelectedGroupDrag (this, delta);
            if (onBlockMoved) onBlockMoved();
            if (auto* p = getParentComponent()) p->repaint();
        }
    }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (draggingPort && onPortDragEnd) onPortDragEnd (e.getScreenPosition());
        else {
            node->properties.set ("x", getX());
            node->properties.set ("y", getY());
            if (onGroupDragEnded) onGroupDragEnded();
        }
        draggingPort = false;
    }

private:
    void showColorPicker()
    {
        struct WheelSwatchModal : public juce::Component, private juce::ChangeListener
        {
            juce::AudioProcessorGraph::Node::Ptr targetNode;
            std::array<juce::uint32, 12>* palette;
            std::function<void()> onApply;
            juce::ColourSelector selector { juce::ColourSelector::showColourAtTop
                                            | juce::ColourSelector::showSliders
                                            | juce::ColourSelector::showColourspace };
            juce::Label swLbl { {}, "User Swatches (Click = Apply, Right-Click or Store = Save):" };
            juce::OwnedArray<juce::TextButton> swatchBtns;
            juce::TextButton storeBtn { "Save Current to Slot..." }, closeBtn { "OK" };
            int selectedSlot = 0;

            WheelSwatchModal (juce::AudioProcessorGraph::Node::Ptr n, std::array<juce::uint32, 12>* pal, std::function<void()> cb)
                : targetNode (std::move (n)), palette (pal), onApply (std::move (cb))
            {
                selector.setCurrentColour (getBlockAccentColour (targetNode));
                selector.addChangeListener (this);
                addAndMakeVisible (selector);

                swLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f).withStyle ("Bold")));
                addAndMakeVisible (swLbl);

                for (int i = 0; i < 12; ++i) {
                    auto* b = swatchBtns.add (new juce::TextButton (juce::String (i + 1)));
                    b->onClick = [this, i]() {
                        selectedSlot = i;
                        if (palette != nullptr) {
                            juce::Colour c ((*palette)[(size_t) i]);
                            selector.setCurrentColour (c);
                            applyColour (c);
                        }
                        refreshSwatches();
                    };
                    addAndMakeVisible (b);
                }

                storeBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
                storeBtn.onClick = [this]() {
                    if (palette != nullptr) {
                        (*palette)[(size_t) selectedSlot] = selector.getCurrentColour().getARGB();
                        refreshSwatches();
                        if (onApply) onApply();
                    }
                };
                addAndMakeVisible (storeBtn);

                closeBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
                closeBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
                closeBtn.onClick = [this]() {
                    if (auto* dw = findParentComponentOfClass<juce::DialogWindow>())
                        dw->exitModalState (0);
                };
                addAndMakeVisible (closeBtn);

                refreshSwatches();
                setSize (340, 445);
            }
            ~WheelSwatchModal() override { selector.removeChangeListener (this); }

            void changeListenerCallback (juce::ChangeBroadcaster*) override
            {
                applyColour (selector.getCurrentColour());
            }

            void applyColour (juce::Colour c)
            {
                if (targetNode != nullptr) {
                    targetNode->properties.set ("color", c.toDisplayString (true));
                    if (onApply) onApply();
                }
            }

            void refreshSwatches()
            {
                for (int i = 0; i < 12; ++i) {
                    juce::Colour c = (palette != nullptr) ? juce::Colour ((*palette)[(size_t) i]) : juce::Colour (0xff4ea8de);
                    swatchBtns[i]->setColour (juce::TextButton::buttonColourId, c);
                    swatchBtns[i]->setColour (juce::TextButton::textColourOffId, c.getPerceivedBrightness() > 0.55f ? juce::Colours::black : juce::Colours::white);
                    swatchBtns[i]->setButtonText (i == selectedSlot ? ("[" + juce::String (i + 1) + "]") : juce::String (i + 1));
                }
            }

            void resized() override
            {
                auto r = getLocalBounds().reduced (10);
                selector.setBounds (r.removeFromTop (270));
                r.removeFromTop (6);
                swLbl.setBounds (r.removeFromTop (18));
                r.removeFromTop (4);
                int cols = 4, cw = r.getWidth() / cols, ch = 26;
                for (int row = 0; row < 3; ++row) {
                    auto line = r.removeFromTop (ch);
                    for (int col = 0; col < cols; ++col) {
                        int idx = row * cols + col;
                        swatchBtns[idx]->setBounds (line.removeFromLeft (cw).reduced (2));
                    }
                }
                r.removeFromTop (8);
                auto bot = r.removeFromTop (28);
                storeBtn.setBounds (bot.removeFromLeft (185));
                bot.removeFromLeft (8);
                closeBtn.setBounds (bot);
            }
        };

        juce::Component::SafePointer<RigBlockComponent> safeThis (this);
        juce::DialogWindow::LaunchOptions o;
        o.content.setOwned (new WheelSwatchModal (node, customPalettePtr, [safeThis]() {
            if (safeThis != nullptr) {
                safeThis->repaint();
                if (safeThis->onColorChanged) safeThis->onColorChanged (safeThis.getComponent());
            }
        }));
        o.dialogTitle = "Module Colour - " + node->getProcessor()->getName();
        o.useNativeTitleBar = true;
        o.dialogBackgroundColour = juce::Colour (0xff161920);
        o.launchAsync();
    }
    MatrixMixerProcessor::BipolarRotaryLookAndFeel bipolarLnf;
    juce::TextButton bypBtn, soBtn, glbBtn, ccBtn, colBtn, renBtn, revBtn, editBtn, delBtn, eqBtn;
    juce::Slider mixSlider, ceilSlider;
    juce::ComponentDragger dragger;
    bool draggingPort = false;
    juce::Point<int> dragStartPos;
};
/// @brief Zoomable (40%..160%), lasso-selectable nodal canvas supporting live cable repatching and drag-and-drop.
class GraphCanvas : public juce::Component, public juce::DragAndDropTarget
{
public:
    juce::AudioProcessorGraph& graph;
    std::atomic<float>* inputGainPtr = nullptr, *outputGainPtr = nullptr;
    std::atomic<float>* inputPeakPtr = nullptr, *outputPeakPtr = nullptr;
    juce::StringArray activeInputNames, activeOutputNames;
    float zoomFactor = 1.0f;
    int controllerSyncMode = 0;
    std::array<juce::uint32, 12> userColorPalette {{
        0xff4ea8de, 0xffe04f3e, 0xffff9f1c, 0xffe9c46a,
        0xff2ec4b6, 0xff00b4d8, 0xff9b5de5, 0xfff15bb5,
        0xff38b000, 0xfff77f00, 0xff4361ee, 0xffe0e1dd
    }};
    juce::AudioProcessorGraph::NodeID learningNodeID;
    std::function<void (juce::Point<int>)> onRightClickCanvas;
    std::function<void (const juce::String& pluginIdentifier, juce::Point<int> pos)> onPluginDropped;

    bool isInterestedInDragSource (const SourceDetails& details) override
    {
        return details.description.toString().startsWith ("RIGMATRIX_PLUGIN:");
    }
    void itemDropped (const SourceDetails& details) override
    {
        auto desc = details.description.toString();
        if (desc.startsWith ("RIGMATRIX_PLUGIN:") && onPluginDropped)
            onPluginDropped (desc.fromFirstOccurrenceOf ("RIGMATRIX_PLUGIN:", false, false), details.localPosition);
    }
    std::function<void (RigBlockComponent*)> onOpenPluginEditor, onBlockBypassToggled, onBlockSpilloverToggled, onBlockGlobalOnlyToggled, onBlockCCMenuRequested, onBlockAppearanceChanged;
    int activeSceneIndex = 0;
    int activePresetIndexForCanvas = 0;
    bool hasMultipleTopologies = false;
    bool hasBandReturnSlots = false;
    bool hasSlaveReturnSlots = false;
    bool isGlobalEqEngaged = false;
    std::function<void (juce::AudioProcessorGraph::NodeID)> onBeforeNodeRemoved;
    std::function<void()> onAfterGraphTopologyChanged, onGraphModified, onZoomOrBoundsChanged, onBeforeGraphChange, onOpenGlobalEqRequested,
                          onCopyScene1Routing, onCopyScene1All, onPickSceneRoutingMenu, onPickSceneAllMenu, onResetBandSlots, onResetSlaveReturnSlots;

    std::unique_ptr<juce::Drawable> watermarkDrawable;

    explicit GraphCanvas (juce::AudioProcessorGraph& g) : graph (g)
    {
        watermarkDrawable = juce::Drawable::createFromImageData (BinaryData::RigMatrixIcon_svg, BinaryData::RigMatrixIcon_svgSize);

        copySc1RoutingBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
        copySc1RoutingBtn.onClick = [this]() { if (onCopyScene1Routing) onCopyScene1Routing(); };
        addChildComponent (copySc1RoutingBtn);

        pickScRoutingBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1b364d));
        pickScRoutingBtn.onClick = [this]() { if (onPickSceneRoutingMenu) onPickSceneRoutingMenu(); };
        addChildComponent (pickScRoutingBtn);

        copySc1AllBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2c5282));
        copySc1AllBtn.onClick = [this]() { if (onCopyScene1All) onCopyScene1All(); };
        addChildComponent (copySc1AllBtn);

        pickScAllBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff224066));
        pickScAllBtn.onClick = [this]() { if (onPickSceneAllMenu) onPickSceneAllMenu(); };
        addChildComponent (pickScAllBtn);

        resetBandSlotsBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff5c2633));
        resetBandSlotsBtn.setColour (juce::TextButton::textColourOffId, juce::Colour (0xffffb3c1));
        resetBandSlotsBtn.onClick = [this]() { if (onResetBandSlots) onResetBandSlots(); };
        addChildComponent (resetBandSlotsBtn);

        resetSlaveRetBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff5c2633));
        resetSlaveRetBtn.setColour (juce::TextButton::textColourOffId, juce::Colour (0xffffb3c1));
        resetSlaveRetBtn.onClick = [this]() { if (onResetSlaveReturnSlots) onResetSlaveReturnSlots(); };
        addChildComponent (resetSlaveRetBtn);
    }

    void updateInputHelperButtons()
    {
        RigBlockComponent* inBlk = nullptr;
        RigBlockComponent* outBlk = nullptr;
        for (auto* b : blocks) {
            if (b->ioIsInputBlock) inBlk = b;
            else if (b->ioGainDbPtr != nullptr && !b->ioIsInputBlock) outBlk = b;
        }

        bool showScene = (inBlk != nullptr && (activeSceneIndex > 0 || hasMultipleTopologies));
        bool showReset = (inBlk != nullptr && hasBandReturnSlots);
        bool showSlaveReset = (outBlk != nullptr && hasSlaveReturnSlots);
        copySc1RoutingBtn.setVisible (showScene);
        pickScRoutingBtn.setVisible  (showScene);
        copySc1AllBtn.setVisible     (showScene);
        pickScAllBtn.setVisible      (showScene);
        resetBandSlotsBtn.setVisible (showReset);
        resetSlaveRetBtn.setVisible  (showSlaveReset);

        if (inBlk != nullptr) {
            int bx = inBlk->getX() + 6;
            int bw = inBlk->getWidth() - 12;
            int dropW = 24;
            int mainW = bw - dropW - 2;
            int by = inBlk->getY() - 6;
            if (showScene) {
                copySc1RoutingBtn.setBounds (bx, by - 21, mainW, 20);
                pickScRoutingBtn.setBounds  (bx + mainW + 2, by - 21, dropW, 20);
                copySc1AllBtn.setBounds     (bx, by - 44, mainW, 20);
                pickScAllBtn.setBounds      (bx + mainW + 2, by - 44, dropW, 20);
                by -= 46;
            }
            if (showReset)
                resetBandSlotsBtn.setBounds (bx, by - 21, bw, 20);
        }
        if (outBlk != nullptr && showSlaveReset) {
            int ox = outBlk->getX() + 6;
            int ow = outBlk->getWidth() - 12;
            int oy = outBlk->getY() - 6;
            resetSlaveRetBtn.setBounds (ox, oy - 21, ow, 20);
        }
    }

    void repaintIoMeters() { for (auto* b : blocks) if (b->ioGainDbPtr != nullptr) b->repaint(); }

    bool hideUnwiredModules = false;
    bool hideMidiModules = false;
    bool autoFitIoBlockWidth = false;
    std::set<juce::uint32> newlyAddedUnwiredUIDs;

    void updateBlockVisibility()
    {
        std::set<juce::uint32> wiredUIDs;
        for (const auto& c : graph.getConnections()) {
            wiredUIDs.insert (c.source.nodeID.uid);
            wiredUIDs.insert (c.destination.nodeID.uid);
        }
        for (auto uid : wiredUIDs)
            newlyAddedUnwiredUIDs.erase (uid);

        for (auto* b : blocks) {
            auto* proc = b->node->getProcessor();
            bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (proc) != nullptr);
            bool isMidiBlock = (dynamic_cast<MidiMessageProcessor*> (proc) != nullptr);
            bool isWired = (wiredUIDs.count (b->node->nodeID.uid) > 0);
            bool isNew = (newlyAddedUnwiredUIDs.count (b->node->nodeID.uid) > 0);

            if (isIO) {
                b->setVisible (true);
            } else if (isMidiBlock) {
                b->setVisible (!hideMidiModules || isNew);
            } else {
                b->setVisible (!hideUnwiredModules || isWired || isNew);
            }
        }
        updateInputHelperButtons();
        if (onZoomOrBoundsChanged) onZoomOrBoundsChanged();
        repaint();
    }

    int viewW = 1200, viewH = 700;

    void updateDynamicSize (int minW, int minH)
    {
        viewW = std::max (100, (int) std::ceil (minW / zoomFactor));
        viewH = std::max (100, (int) std::ceil (minH / zoomFactor));
        int maxR = 0, maxB = 0;
        for (auto* b : blocks) if (b->isVisible()) { maxR = std::max (maxR, b->getRight() + 140); maxB = std::max (maxB, b->getBottom() + 140); }
        setSize (std::max (viewW, maxR), std::max (viewH, maxB));
        setTransform (juce::AffineTransform::scale (zoomFactor));
    }


    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
    {
        if (e.mods.isCommandDown()) { zoomFactor = juce::jlimit (0.4f, 1.6f, zoomFactor + wheel.deltaY * 0.25f); if (onZoomOrBoundsChanged) onZoomOrBoundsChanged(); }
        else Component::mouseWheelMove (e, wheel);
    }

    void rebuildBlocks()
    {
        isDraggingCable = false;
        isLassoSelecting = false;
        blocks.clear();
        std::vector<juce::AudioProcessorGraph::Node*> orderedNodes;
        for (auto* n : graph.getNodes()) {
            bool isGlobal = RigBlockComponent::isNodeGlobalRig (n);
            int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
            if (ownerP == -999) continue;
            if (!isGlobal && ownerP >= 0 && ownerP != activePresetIndexForCanvas) continue;
            if (isGlobal)
                orderedNodes.push_back (n);
        }
        for (auto* n : graph.getNodes()) {
            bool isGlobal = RigBlockComponent::isNodeGlobalRig (n);
            int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
            if (ownerP == -999) continue;
            if (!isGlobal && ownerP >= 0 && ownerP != activePresetIndexForCanvas) continue;
            if (!isGlobal)
                orderedNodes.push_back (n);
        }

        int nextDisplayId = 1;
        for (auto* node : orderedNodes) {
            auto* b = blocks.add (new RigBlockComponent (node));
            if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor()) == nullptr)
                b->displayIndex = nextDisplayId++;
            b->isLearningCC = (learningNodeID.uid != 0 && node->nodeID == learningNodeID);
            b->syncMode = controllerSyncMode;
            b->customPalettePtr = &userColorPalette;
            if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor())) {
                bool isIn = (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode);
                b->autoFitIoWidth = autoFitIoBlockWidth;
                b->channelNames = isIn ? activeInputNames : activeOutputNames;
                b->bindIoGain (isIn ? inputGainPtr : outputGainPtr, isIn ? inputPeakPtr : outputPeakPtr, isIn);
            }
            b->setTopLeftPosition (node->properties.getWithDefault ("x", 120), node->properties.getWithDefault ("y", 120));
            b->onOpenEditor   = [this](RigBlockComponent* blk) { if (onOpenPluginEditor) onOpenPluginEditor (blk); };
            b->onRemoveNode   = [this](RigBlockComponent* blk) {
                if (blk == nullptr || blk->node == nullptr) return;
                auto targetNode = blk->node;
                auto targetId = targetNode->nodeID;
                bool keepRetiredInPool = (dynamic_cast<juce::AudioPluginInstance*> (targetNode->getProcessor()) != nullptr);

                if (onBeforeGraphChange) onBeforeGraphChange();
                if (onBeforeNodeRemoved) onBeforeNodeRemoved (targetId);
                {
                    const juce::ScopedLock sl (graph.getCallbackLock());
                    auto allConns = graph.getConnections();
                    for (const auto& c : allConns)
                        if (c.source.nodeID == targetId || c.destination.nodeID == targetId)
                            graph.removeConnection (c);
                    if (keepRetiredInPool) {
                        targetNode->setBypassed (true);
                        targetNode->properties.set ("spillover", false);
                        targetNode->properties.set ("globalOnly", false);
                        targetNode->properties.set ("globalSpilloverId", 0);
                        targetNode->properties.set ("ownerPreset", -999);
                        targetNode->properties.set ("pooledUid", -1);
                    } else {
                        graph.removeNode (targetId);
                    }
                    if (onAfterGraphTopologyChanged) onAfterGraphTopologyChanged();
                }
                if (!keepRetiredInPool)
                    juce::Timer::callAfterDelay (150, [keepAlive = targetNode]() {});
                if (onGraphModified)
                    onGraphModified();
                else
                    rebuildBlocks();
            };
            b->onToggleBypass     = [this](RigBlockComponent* blk) { if (onBlockBypassToggled) onBlockBypassToggled (blk); };
            b->onToggleSpillover  = [this](RigBlockComponent* blk) { if (onBlockSpilloverToggled) onBlockSpilloverToggled (blk); };
            b->onToggleGlobalOnly = [this](RigBlockComponent* blk) { if (onBlockGlobalOnlyToggled) onBlockGlobalOnlyToggled (blk); };
            b->onSelectCC     = [this](RigBlockComponent* blk) { if (onBlockCCMenuRequested) onBlockCCMenuRequested (blk); };
            b->globalEqActive = isGlobalEqEngaged;
            b->onOpenGlobalEq = [this]() { if (onOpenGlobalEqRequested) onOpenGlobalEqRequested(); };
            b->onColorChanged = [this](RigBlockComponent* blk) { if (onBlockAppearanceChanged) onBlockAppearanceChanged (blk); };
            b->isSelected = (selectedNodeUIDs.count (node->nodeID.uid) > 0);
            b->onBlockClickedForSelect = [this](RigBlockComponent* blk, bool additive) {
                if (blk == nullptr) return;
                auto uid = blk->node->nodeID.uid;
                if (additive) {
                    if (selectedNodeUIDs.count (uid)) selectedNodeUIDs.erase (uid);
                    else selectedNodeUIDs.insert (uid);
                } else if (selectedNodeUIDs.count (uid) == 0) {
                    selectedNodeUIDs.clear();
                    selectedNodeUIDs.insert (uid);
                }
                for (auto* item : blocks) {
                    item->isSelected = (selectedNodeUIDs.count (item->node->nodeID.uid) > 0);
                    item->repaint();
                }
            };
            b->onSelectedGroupDrag = [this](RigBlockComponent* leader, juce::Point<int> delta) {
                for (auto* item : blocks) {
                    if (item != leader && item->isSelected) {
                        item->setTopLeftPosition (item->getPosition() + delta);
                        item->node->properties.set ("x", item->getX());
                        item->node->properties.set ("y", item->getY());
                    }
                }
            };
            b->onGroupDragEnded = [this]() {
                for (auto* item : blocks) {
                    item->node->properties.set ("x", item->getX());
                    item->node->properties.set ("y", item->getY());
                }
            };
            b->onBlockMoved = [this]() { updateInputHelperButtons(); if (!isGroupMovingUndoCaptured && onBeforeGraphChange) { onBeforeGraphChange(); isGroupMovingUndoCaptured = true; } if (onZoomOrBoundsChanged) onZoomOrBoundsChanged(); };
            b->onPortDragStart = [this](juce::AudioProcessorGraph::NodeID id, bool isOut, int ch, juce::Point<int> sp) { dragFromNode = id; dragFromOut = isOut; dragFromCh = ch; isDraggingCable = true; dragCurPos = getLocalPoint (nullptr, sp); repaint(); };
            b->onPortDragMove  = [this](juce::Point<int> sp) { dragCurPos = getLocalPoint (nullptr, sp); repaint(); };
            b->onPortDragEnd   = [this](juce::Point<int> sp) { finishCableDrag (getLocalPoint (nullptr, sp)); isDraggingCable = false; isRepatchingCable = false; repaint(); };
            b->syncFromNode();
            addAndMakeVisible (b);
        }
        updateBlockVisibility();
    }

    void syncBlockStates() { for (auto* b : blocks) { b->autoFitIoWidth = autoFitIoBlockWidth; b->globalEqActive = isGlobalEqEngaged; b->node->properties.set ("x", b->getX()); b->node->properties.set ("y", b->getY()); b->isLearningCC = (learningNodeID.uid != 0 && b->node->nodeID == learningNodeID); b->syncMode = controllerSyncMode; b->syncFromNode(); } updateBlockVisibility(); }


    void paint (juce::Graphics& g) override
    {
        int hiddenAudioCnt = 0, hiddenMidiCnt = 0;
        RigBlockComponent* inBlk = nullptr;
        for (auto* b : blocks) {
            if (b->ioIsInputBlock) inBlk = b;
            if (!b->isVisible()) {
                if (dynamic_cast<MidiMessageProcessor*> (b->node->getProcessor()) != nullptr) ++hiddenMidiCnt;
                else ++hiddenAudioCnt;
            }
        }
        if (hideUnwiredModules || hideMidiModules) {
            int fx = (inBlk != nullptr) ? (inBlk->getX() + 6) : 14;
            int fy = (inBlk != nullptr) ? (inBlk->getBottom() + 6) : (viewH - 42);
            g.setColour (juce::Colour (0xffff9f1c).withAlpha (0.78f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.0f).withStyle ("Bold")));
            if (hideUnwiredModules) {
                g.drawText ("Unwired audio hidden (" + juce::String (hiddenAudioCnt) + ")", fx, fy, 240, 16, juce::Justification::centredLeft, false);
                fy += 16;
            }
            if (hideMidiModules) {
                g.drawText ("MIDI blocks hidden (" + juce::String (hiddenMidiCnt) + ")", fx, fy, 240, 16, juce::Justification::centredLeft, false);
            }
        }
        if (blocks.size() <= 2) {
            auto hintBox = juce::Rectangle<int> (0, viewH / 2 - 28, viewW, 56);
            g.setColour (juce::Colours::white.withAlpha (0.28f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (17.0f).withStyle ("Bold")));
            g.drawText ("Right-click anywhere to add plugins or utility blocks", hintBox.removeFromTop (28), juce::Justification::centred, false);
            g.setColour (juce::Colours::lightgrey.withAlpha (0.20f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.5f)));
            g.drawText ("or drag & drop from the \"Scan VST3/AU\" browser", hintBox, juce::Justification::centred, false);
        }
        for (auto& conn : graph.getConnections()) {
            auto* src = findBlock (conn.source.nodeID); auto* dst = findBlock (conn.destination.nodeID);
            if (src != nullptr && dst != nullptr) {
                bool isBottomKey = false;
                if (auto* ng = dynamic_cast<NoiseGateProcessor*> (dst->node->getProcessor()))
                    isBottomKey = (conn.destination.channelIndex >= (ng->isStereo ? 2 : 1));
                bool isGhostOld = (isRepatchingCable && conn == repatchOriginalConn);
                auto baseCol = isBottomKey ? juce::Colour (0xffe9c46a) : juce::Colour (0xff4ea8de);
                drawCable (g, src->getPortCenterInParent (true, conn.source.channelIndex),
                           dst->getPortCenterInParent (false, conn.destination.channelIndex),
                           isGhostOld ? juce::Colour (0xff233140) : baseCol, !isGhostOld, isBottomKey);
            }
        }
        if (isDraggingCable) {
            if (auto* blk = findBlock (dragFromNode)) {
                auto portPt = blk->getPortCenterInParent (dragFromOut, dragFromCh);
                bool keyBottom = false;
                if (!dragFromOut)
                    if (auto* ng = dynamic_cast<NoiseGateProcessor*> (blk->node->getProcessor()))
                        keyBottom = (dragFromCh >= (ng->isStereo ? 2 : 1));
                drawCable (g, dragFromOut ? portPt : dragCurPos,
                              dragFromOut ? dragCurPos : portPt,
                              juce::Colour (0xffff9f1c), false, keyBottom);
            }
        }
        if (isLassoSelecting && !lassoRect.isEmpty()) {
            g.setColour (juce::Colour (0xff4ea8de).withAlpha (0.14f));
            g.fillRect (lassoRect);
            g.setColour (juce::Colour (0xff7cc6fe).withAlpha (0.85f));
            g.drawRect (lassoRect, 1.4f);
        }
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        isGroupMovingUndoCaptured = false;
        if (e.mods.isPopupMenu() && onRightClickCanvas) { onRightClickCanvas (e.getPosition()); return; }
        for (auto& conn : graph.getConnections()) {
            auto* s = findBlock (conn.source.nodeID); auto* d = findBlock (conn.destination.nodeID);
            if (s && d) {
                bool isBottomKey = false;
                if (auto* ng = dynamic_cast<NoiseGateProcessor*> (d->node->getProcessor()))
                    isBottomKey = (conn.destination.channelIndex >= (ng->isStereo ? 2 : 1));
                auto pSrc = s->getPortCenterInParent (true, conn.source.channelIndex);
                auto pDst = d->getPortCenterInParent (false, conn.destination.channelIndex);
                auto midPt = getCableMidPoint (pSrc, pDst, isBottomKey);
                auto clickPt = e.getPosition().toFloat();

                if (clickPt.getDistanceFrom (midPt) < 16.0f) {
                    if (onBeforeGraphChange) onBeforeGraphChange();
                    {
                        const juce::ScopedLock sl (graph.getCallbackLock());
                        graph.removeConnection (conn);
                    }
                    updateBlockVisibility();
                    if (onGraphModified) onGraphModified();
                    return;
                }

                if (pSrc.getDistanceFrom (pDst) >= 42) {
                    auto hSrc = getCablePointAtT (pSrc, pDst, isBottomKey, 0.14f);
                    auto hDst = getCablePointAtT (pSrc, pDst, isBottomKey, 0.86f);
                    float distDst = clickPt.getDistanceFrom (hDst);
                    float distSrc = clickPt.getDistanceFrom (hSrc);
                    if (distDst <= 10.5f || distSrc <= 10.5f) {
                        bool grabDstEnd     = (distDst <= distSrc);
                        isRepatchingCable   = true;
                        repatchOriginalConn = conn;
                        dragFromNode        = grabDstEnd ? conn.source.nodeID      : conn.destination.nodeID;
                        dragFromOut         = grabDstEnd ? true                    : false;
                        dragFromCh          = grabDstEnd ? conn.source.channelIndex : conn.destination.channelIndex;
                        isDraggingCable     = true;
                        dragCurPos          = e.getPosition();
                        repaint();
                        return;
                    }
                }
            }
        }
        if (!e.mods.isCommandDown() && !e.mods.isShiftDown())
            selectedNodeUIDs.clear();
        lassoBaseSelection = selectedNodeUIDs;
        lassoStartPos = e.getPosition();
        lassoRect = {};
        isLassoSelecting = true;
        for (auto* b : blocks) { b->isSelected = (selectedNodeUIDs.count (b->node->nodeID.uid) > 0); b->repaint(); }
        repaint();
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (isRepatchingCable && isDraggingCable) {
            dragCurPos = e.getPosition();
            repaint();
            return;
        }
        if (!isLassoSelecting) return;
        lassoRect = juce::Rectangle<int>::leftTopRightBottom (
            std::min (lassoStartPos.x, e.x), std::min (lassoStartPos.y, e.y),
            std::max (lassoStartPos.x, e.x), std::max (lassoStartPos.y, e.y));
        selectedNodeUIDs = lassoBaseSelection;
        for (auto* b : blocks) {
            if (b->isVisible() && b->getBounds().intersects (lassoRect))
                selectedNodeUIDs.insert (b->node->nodeID.uid);
            bool sel = (selectedNodeUIDs.count (b->node->nodeID.uid) > 0);
            if (b->isSelected != sel) { b->isSelected = sel; b->repaint(); }
        }
        repaint();
    }

    void mouseUp (const juce::MouseEvent& e) override
    {
        isGroupMovingUndoCaptured = false;
        if (isRepatchingCable && isDraggingCable) {
            finishCableDrag (e.getPosition());
            isDraggingCable = false;
            isRepatchingCable = false;
            repaint();
            return;
        }
        if (isLassoSelecting) {
            isLassoSelecting = false;
            lassoRect = {};
            repaint();
        }
    }

private:
    juce::OwnedArray<RigBlockComponent> blocks;
    std::set<juce::uint32> selectedNodeUIDs, lassoBaseSelection;
    bool isLassoSelecting = false, isGroupMovingUndoCaptured = false;
    juce::Point<int> lassoStartPos;
    juce::Rectangle<int> lassoRect;
    juce::TextButton copySc1RoutingBtn { "Match Sc.1 Routing" }, pickScRoutingBtn { "v" },
                     copySc1AllBtn { "Match Sc.1 All" }, pickScAllBtn { "v" },
                     resetBandSlotsBtn { "Reset Band Slots" }, resetSlaveRetBtn { "Reset Return Slots" };
    juce::AudioProcessorGraph::NodeID dragFromNode; bool dragFromOut = true, isDraggingCable = false; int dragFromCh = 0; juce::Point<int> dragCurPos;
    bool isRepatchingCable = false;
    juce::AudioProcessorGraph::Connection repatchOriginalConn {};
    RigBlockComponent* findBlock (juce::AudioProcessorGraph::NodeID id) { for (auto* b : blocks) if (b->node->nodeID == id) return b; return nullptr; }
    static juce::Point<float> getCablePointAtT (juce::Point<int> p1, juce::Point<int> p2, bool dstIsBottom, float t)
    {
        float dx = std::max (40.0f, std::abs (p2.x - p1.x) * 0.5f);
        float c1x = p1.x + dx, c1y = (float) p1.y;
        float c2x = dstIsBottom ? (float) p2.x : (p2.x - dx);
        float c2y = dstIsBottom ? ((float) p2.y + std::max (40.0f, std::abs (p2.y - p1.y) * 0.45f)) : (float) p2.y;
        float u = 1.0f - t;
        float b0 = u * u * u, b1 = 3.0f * u * u * t, b2 = 3.0f * u * t * t, b3 = t * t * t;
        return { b0 * p1.x + b1 * c1x + b2 * c2x + b3 * p2.x,
                 b0 * p1.y + b1 * c1y + b2 * c2y + b3 * p2.y };
    }
    static juce::Point<float> getCableMidPoint (juce::Point<int> p1, juce::Point<int> p2, bool dstIsBottom)
    {
        return getCablePointAtT (p1, p2, dstIsBottom, 0.5f);
    }
    void drawCable (juce::Graphics& g, juce::Point<int> p1, juce::Point<int> p2, juce::Colour c, bool showDeleteBadge, bool dstIsBottom = false)
    {
        juce::Path p; p.startNewSubPath (p1.toFloat());
        float dx = std::max (40.0f, std::abs (p2.x - p1.x) * 0.5f);
        if (dstIsBottom)
            p.cubicTo (p1.x + dx, (float) p1.y, (float) p2.x, (float) p2.y + std::max (40.0f, std::abs (p2.y - p1.y) * 0.45f), (float) p2.x, (float) p2.y);
        else
            p.cubicTo (p1.x + dx, (float) p1.y, p2.x - dx, (float) p2.y, (float) p2.x, (float) p2.y);
        g.setColour (c.withAlpha (0.85f)); g.strokePath (p, juce::PathStrokeType (2.6f));
        if (showDeleteBadge) {
            bool showHandles = (p1.getDistanceFrom (p2) >= 42);
            if (showHandles) {
                for (float handleT : { 0.14f, 0.86f }) {
                    auto hp = getCablePointAtT (p1, p2, dstIsBottom, handleT);
                    g.setColour (juce::Colour (0xff121419));
                    g.fillEllipse (hp.x - 4.8f, hp.y - 4.8f, 9.6f, 9.6f);
                    g.setColour (c);
                    g.drawEllipse (hp.x - 4.8f, hp.y - 4.8f, 9.6f, 9.6f, 1.6f);
                }
            }
            auto mid = getCableMidPoint (p1, p2, dstIsBottom);
            g.setColour (juce::Colour (0xff181b22)); g.fillEllipse (mid.x - 8.5f, mid.y - 8.5f, 17.0f, 17.0f);
            g.setColour (juce::Colour (0xffe04f3e)); g.drawEllipse (mid.x - 8.5f, mid.y - 8.5f, 17.0f, 17.0f, 1.5f);
            g.drawLine (mid.x - 3.5f, mid.y - 3.5f, mid.x + 3.5f, mid.y + 3.5f, 1.6f);
            g.drawLine (mid.x - 3.5f, mid.y + 3.5f, mid.x + 3.5f, mid.y - 3.5f, 1.6f);
        }
    }
    void finishCableDrag (juce::Point<int> pos)
    {
        for (auto* b : blocks) {
            if (!b->isVisible()) continue;
            int cnt = dragFromOut ? b->numInPorts() : b->numOutPorts();
            for (int i = 0; i < cnt; ++i) if (pos.getDistanceFrom (b->getPortCenterInParent (!dragFromOut, i)) < 16) {
                juce::AudioProcessorGraph::Connection newConn {
                    { dragFromOut ? dragFromNode : b->node->nodeID, dragFromOut ? dragFromCh : i },
                    { dragFromOut ? b->node->nodeID : dragFromNode, dragFromOut ? i : dragFromCh }
                };
                if (isRepatchingCable && newConn == repatchOriginalConn)
                    return;
                if (onBeforeGraphChange) onBeforeGraphChange();
                {
                    const juce::ScopedLock sl (graph.getCallbackLock());
                    if (isRepatchingCable)
                        graph.removeConnection (repatchOriginalConn);
                    graph.addConnection (newConn);
                }
                updateBlockVisibility();
                if (onGraphModified) onGraphModified(); return;
            }
        }
    }
};
