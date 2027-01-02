/**
 * @file MainComponent.cpp
 * @brief Main host orchestrator implementation (Message Thread + audio/MIDI callbacks).
 *
 * Critical Architectural Invariants:
 * - Retired Plugin Pool (ownerPreset = -999): VST3/AU instances are NEVER destroyed while a rig
 *   is running (prevents third-party DLL/AU destructor crashes). Removed blocks move to -999
 *   and are recycled instantaneously via tryRecycleRetiredPlugin() with factory state restore.
 * - Single-Copy Globals (<RIG_GLOBAL>): Global blocks (S/O & GLB) store Base64 plugin state
 *   ONCE at the root of <MATRIX_CORE>; <PRESET_DATA> and <NSTATE> omit them to prevent bloat.
 * - Scene Revert = OFF Protection: loadPresetFromMemory() temporarily enables sceneRevert while
 *   running the technical init pass recallScene(0) so target initSc drafts are never overwritten.
 * - FAMC Wiring Exposure: Unwired audio blocks are intentionally hidden from FAMC 0x0E snapshots;
 *   MIDI Message Blocks stay exposed unless linked to a master block (midiFollowGlobalId/LocalUid).
 * - Embedded Manual & UTF-8: Uses WebBrowserComponent serving BinaryData (fallback export on Windows).
 *   All non-ASCII UI literals use ASCII-escaped juce::CharPointer_UTF8.
 * - Always preserve .rigmatrix XML backward compatibility (schema v1..v3 + optional attributes).
 * - Never modify MidiSyncBridge SysEx bytes, hardcoded checksums, or sendFractalPacket() pacing.
 * - Retire removed nodes into the anti-crash pool (ownerPreset == -999) rather than destroying live audio.
 * - Always call liveView.clearEmbeddedLooper() before graph node removal or full Rig reload.
 */

#include "MainComponent.h"
#if JUCE_MAC
 #include <mach/mach.h>
 #include <mach/processor_info.h>
 #include <mach/mach_host.h>
 #include <sys/sysctl.h>
#elif JUCE_WINDOWS
 #include <psapi.h>
 #include <winternl.h>
#endif

MainComponent::MainComponent()
{
    if (auto* lf4 = dynamic_cast<juce::LookAndFeel_V4*> (&juce::LookAndFeel::getDefaultLookAndFeel()))
        lf4->setColourScheme (juce::LookAndFeel_V4::getDarkColourScheme());
    auto& lf = juce::LookAndFeel::getDefaultLookAndFeel();
    lf.setColour (juce::ResizableWindow::backgroundColourId,   juce::Colour (0xff161920));
    lf.setColour (juce::AlertWindow::backgroundColourId,       juce::Colour (0xff161920));
    lf.setColour (juce::AlertWindow::textColourId,             juce::Colours::white);
    lf.setColour (juce::AlertWindow::outlineColourId,          juce::Colour (0xff4ea8de));
    lf.setColour (juce::Label::textColourId,                   juce::Colours::white);
    lf.setColour (juce::ToggleButton::textColourId,            juce::Colours::white);
    lf.setColour (juce::ComboBox::backgroundColourId,          juce::Colour (0xff1f242d));
    lf.setColour (juce::ComboBox::textColourId,                juce::Colours::white);
    lf.setColour (juce::PopupMenu::backgroundColourId,         juce::Colour (0xff1a1e26));
    lf.setColour (juce::PopupMenu::textColourId,               juce::Colours::white);
    lf.setColour (juce::PopupMenu::highlightedBackgroundColourId, juce::Colour (0xff2c5282));
    lf.setColour (juce::TextEditor::backgroundColourId,        juce::Colour (0xff101318));
    lf.setColour (juce::TextEditor::textColourId,              juce::Colours::white);
    lf.setColour (juce::Slider::rotarySliderFillColourId,      juce::Colour (0xff4ea8de));
    lf.setColour (juce::Slider::rotarySliderOutlineColourId,   juce::Colour (0xff262b36));
    lf.setColour (juce::Slider::thumbColourId,                 juce::Colour (0xff4ea8de));

    setSize (1260, 760);
    setWantsKeyboardFocus (true);
    stateRegistry.registerModule (this);
    graphCanvas.inputGainPtr  = &waveEngine.inputGainDb;
    graphCanvas.outputGainPtr = &waveEngine.outputGainDb;
    graphCanvas.inputPeakPtr  = &waveEngine.inputPeakLevel;
    graphCanvas.outputPeakPtr = &waveEngine.outputPeakLevel;
    waveEngine.midiOutPtr = &midiMerger;
    waveEngine.onPullNetworkAudioIn = [this](float* const* destPtrs, int numCh, int n) {
        double sr = (waveEngine.getSampleRate() > 8000.0) ? waveEngine.getSampleRate() : 48000.0;
        stageNet.audioRing.popMulti (destPtrs, numCh, n, stageNet.getTargetJitterSamples (sr));
    };
    waveEngine.onPushNetworkAudioOut = [this](const float* const* srcPtrs, int numCh, int n) {
        stageNet.broadcastMultiAudio (srcPtrs, numCh, n);
    };
    waveEngine.onPullSlaveReturnAudioIn = [this](float* const* destPtrs, int totalCh, int n) {
        double sr = (waveEngine.getSampleRate() > 8000.0) ? waveEngine.getSampleRate() : 48000.0;
        int jitter = stageNet.getTargetJitterSamples (sr);
        int chOffset = 0;
        for (int s = 0; s < StageNetworkSyncEngine::maxReturnSlaves; ++s) {
            auto& slot = stageNet.masterReturnSlots[(size_t) s];
            if (!slot.reservedForSession && (slot.slaveUUID == 0 || slot.numChannels <= 0)) continue;
            if (chOffset + 8 > totalCh) break;
            int activePop = (slot.slaveUUID != 0 && slot.numChannels > 0) ? slot.numChannels : 0;
            if (activePop > 0)
                slot.ring->popMulti (destPtrs + chOffset, activePop, n, jitter);
            for (int c = activePop; c < 8; ++c)
                if (destPtrs[chOffset + c] != nullptr)
                    juce::FloatVectorOperations::clear (destPtrs[chOffset + c], n);
            chOffset += 8;
        }
    };
    waveEngine.onPushSlaveReturnAudioOut = [this](const float* const* srcPtrs, int numCh, int n) {
        stageNet.pushSlaveReturnAudio (srcPtrs, numCh, n);
    };

    midiMerger.onTxLogged = [this](const juce::MidiMessage& m) { logMidiTraffic ("TX", m); };
   #if JUCE_PLUGINHOST_VST3
    formatManager.addFormat (std::make_unique<juce::VST3PluginFormat>());
   #endif
   #if JUCE_PLUGINHOST_AU && JUCE_MAC
    formatManager.addFormat (std::make_unique<juce::AudioUnitPluginFormat>());
   #endif

    if (auto xml = juce::XmlDocument::parse (getPluginCacheFile())) knownPlugins.recreateFromXml (*xml);
    knownPlugins.addChangeListener (this);

    auto hwXml = juce::XmlDocument::parse (getHardwarePrefsFile());
    bool savedMultiCpu         = hwXml ? hwXml->getBoolAttribute ("multiCpu", true) : true;
    bool savedLowLatencyNoPdc  = hwXml ? hwXml->getBoolAttribute ("lowLatencyNoPdc", true) : true;
    showPresetSidebar          = hwXml ? hwXml->getBoolAttribute ("showPresetSidebar", false) : false;
    showRightSidebar           = hwXml ? hwXml->getBoolAttribute ("showRightSidebar", true) : true;
    hideUnwiredModules         = hwXml ? hwXml->getBoolAttribute ("hideUnwiredModules", false) : false;
    hideMidiModules            = hwXml ? hwXml->getBoolAttribute ("hideMidiModules", false) : false;
    autoFitIoWidth             = hwXml ? hwXml->getBoolAttribute ("autoFitIoWidth", false) : false;
    startOnLastPreset          = hwXml ? hwXml->getBoolAttribute ("startOnLastPreset", false) : false;
    graphCanvas.hideUnwiredModules  = hideUnwiredModules;
    graphCanvas.hideMidiModules     = hideMidiModules;
    graphCanvas.autoFitIoBlockWidth = autoFitIoWidth;
    graphCanvas.zoomFactor         = juce::jlimit (0.4f, 1.6f, hwXml ? (float) hwXml->getDoubleAttribute ("canvasZoom", 1.0) : 1.0f);
    midiBridge.syncMode        = juce::jlimit (0, 2, hwXml ? hwXml->getIntAttribute ("syncMode", 0) : 0);

    midiBridge.systemChannel   = juce::jlimit (1, 16, hwXml ? hwXml->getIntAttribute ("systemChannel", 1) : 1);
midiBridge.tunerToggleCC   = juce::jlimit (0, 127, hwXml ? hwXml->getIntAttribute ("tunerCC", 15) : 15);
midiBridge.tapTempoCC      = juce::jlimit (0, 127, hwXml ? hwXml->getIntAttribute ("tapCC", 36) : 36);
midiBridge.saveSceneCC     = juce::jlimit (0, 127, hwXml ? hwXml->getIntAttribute ("saveSceneCC", 16) : 16);
midiBridge.savePresetCC    = juce::jlimit (0, 127, hwXml ? hwXml->getIntAttribute ("savePresetCC", 17) : 17);
midiBridge.revertAllCC     = juce::jlimit (0, 127, hwXml ? hwXml->getIntAttribute ("revertAllCC", 18) : 18);
    int savedTapTaps           = hwXml ? hwXml->getIntAttribute ("tapTargetTaps", 4) : 4;
    waveEngine.tempoEngine.targetTaps.store (juce::jlimit (2, 5, savedTapTaps));
    float savedA4              = hwXml ? (float) hwXml->getDoubleAttribute ("tunerRefA4", 440.0) : 440.0f;
    waveEngine.tunerEngine.referenceA4Hz.store (juce::jlimit (415.0f, 466.0f, savedA4));
    presetDisplayOffset        = hwXml ? hwXml->getIntAttribute ("presetOffset", 0) : 0;
    midiMerger.softThruEnabled = hwXml ? hwXml->getBoolAttribute ("softThru", true) : true;
    waveEngine.tempoEngine.sendMidiClockOut.store (hwXml ? hwXml->getBoolAttribute ("midiClockOut", false) : false);
    famcMidiInId               = hwXml ? hwXml->getStringAttribute ("famcMidiInId")  : juce::String();
    famcMidiOutId              = hwXml ? hwXml->getStringAttribute ("famcMidiOutId") : juce::String();
    enabledMidiOutIds.clear();
    if (hwXml != nullptr) {
        for (auto* mo : hwXml->getChildIterator())
            if (mo->hasTagName ("MIDI_OUT"))
                enabledMidiOutIds.addIfNotAlreadyThere (mo->getStringAttribute ("id"));
        if (enabledMidiOutIds.isEmpty() && hwXml->hasAttribute ("midiOutId") && hwXml->getStringAttribute ("midiOutId").isNotEmpty())
            enabledMidiOutIds.add (hwXml->getStringAttribute ("midiOutId"));
        for (auto* fm : hwXml->getChildIterator()) if (fm->hasTagName ("FAMC_CC")) {
            int bId = fm->getIntAttribute ("id");
            midiBridge.famcBlockToCC[bId] = juce::jlimit (0, 127, fm->getIntAttribute ("cc"));
            if (fm->hasAttribute ("xycc"))
                midiBridge.famcBlockToXYCC[bId] = fm->getIntAttribute ("xycc", -1);
        }
        for (int i = 0; i < 12; ++i)
            if (hwXml->hasAttribute ("pal" + juce::String (i)))
                graphCanvas.userColorPalette[(size_t) i] = (juce::uint32) hwXml->getStringAttribute ("pal" + juce::String (i)).getHexValue32();
        for (auto* cm : hwXml->getChildIterator())
            if (cm->hasTagName ("COLLAPSED_MFG"))
                collapsedPluginManufacturers.addIfNotAlreadyThere (cm->getStringAttribute ("name"));
        for (auto* cp : hwXml->getChildIterator())
            if (cp->hasTagName ("PLUGIN_PATH"))
                customPluginPaths.addIfNotAlreadyThere (cp->getStringAttribute ("path"));
        if (auto* gEqXml = hwXml->getChildByName ("GLOBAL_OUTPUT_EQ"))
            waveEngine.globalOutputEq.readFromXml (*gEqXml);
        eqHardwareProfiles.clear();
        for (auto* ep : hwXml->getChildIterator())
            if (ep->hasTagName ("EQ_PROFILE")) {
                EqHardwareProfile prof;
                prof.name = ep->getStringAttribute ("name", "Profile");
                prof.eqXml = std::make_unique<juce::XmlElement> (*ep);
                eqHardwareProfiles.push_back (std::move (prof));
            }
        savedWindowBoundsString = hwXml->getStringAttribute ("windowState");
    }
    updateGlobalEqIndicator();

    juce::String lastConcertPath = hwXml ? hwXml->getStringAttribute ("lastConcert") : juce::String();
    auto* devXml = hwXml ? hwXml->getChildByName ("DEVICESETUP") : nullptr;

    deviceManager.initialise (256, 256, devXml, true);
    if (hwXml != nullptr && hwXml->hasAttribute ("midiOutId"))
        deviceManager.setDefaultMidiOutputDevice (hwXml->getStringAttribute ("midiOutId"));
    deviceManager.addChangeListener (this);
    deviceManager.addMidiInputDeviceCallback ({}, this);
    graphPlayer.setProcessor (&waveEngine);
    deviceManager.addAudioCallback (&graphPlayer);

    auto setupBtn = [&](juce::TextButton& b, std::function<void()> fn) { b.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028)); b.onClick = std::move (fn); addAndMakeVisible (b); };
    setupBtn (scanBtn, [this]() { scanPlugins(); }); setupBtn (groupsBtn, [this]() { showGroupsModal(); });
    setupBtn (renPresetBtn, [this]() { renameCurrentPreset(); }); setupBtn (renSceneBtn, [this]() { renameCurrentScene(); });
    setupBtn (storeSceneBtn, [this]() { captureCurrentScene(); });

    commandManager.registerAllCommandsForTarget (this);
    setApplicationCommandManagerToWatch (&commandManager);
    addKeyListener (commandManager.getKeyMappings());
   #if JUCE_MAC
    juce::MenuBarModel::setMacMainMenu (this);
   #endif

    tunerBtn.setClickingTogglesState (true);
    tunerBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
    tunerBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
    tunerBtn.onClick = [this]() { setTunerEngaged (tunerBtn.getToggleState()); };
    addAndMakeVisible (tunerBtn);

    tapBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028));
    tapBtn.onClick = [this]() { waveEngine.tempoEngine.triggerTap(); };
    addAndMakeVisible (tapBtn);

    bpmBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028));
    bpmBtn.onClick = [this]() { setSceneDefaultBpm(); };
    addAndMakeVisible (bpmBtn);
    pedalboardView.cardSizePreset = juce::jlimit (0, 3, hwXml ? hwXml->getIntAttribute ("pedalboardSize", 1) : 1);
    pedalboardView.onToggleBypass = [this](juce::AudioProcessorGraph::Node::Ptr n) {
        setNodeBypassedWithGroups (n, !RigBlockComponent::isNodeBypassedOrSpilling (n));
    };
    pedalboardView.isExternalEditorOpenForNode = [this](juce::uint32 uid) -> bool {
        for (auto* w : openWindows) if (w->ownerNodeID.uid == uid && w->isVisible()) return true;
        return false;
    };
    pedalboardView.onRequestOpenPluginWindow = [this](juce::AudioProcessorGraph::Node::Ptr nodePtr) {
        if (nodePtr == nullptr) return;
        auto targetId = nodePtr->nodeID;
        for (int i = openWindows.size(); --i >= 0;) {
            if (openWindows[i]->ownerNodeID == targetId) {
                if (!openWindows[i]->isVisible()) { openWindows.remove (i); break; }
                openWindows[i]->toFront (true);
                return;
            }
        }
        if (auto* md = dynamic_cast<MidiMessageProcessor*> (nodePtr->getProcessor())) {
            openMidiMessageEditor (md, md->getName(), nodePtr);
            return;
        }
        if (nodePtr->getProcessor()->getActiveEditor() != nullptr) return;
        juce::AudioProcessorEditor* ed = nullptr;
        if (auto* eqProc = dynamic_cast<ParametricEq9Processor*> (nodePtr->getProcessor()))
            ed = new ParametricEq9Editor (eqProc->eqCore, eqProc, eqProc->gainParam, nullptr, [this]() { markDirty(); });
        else
            ed = nodePtr->getProcessor()->createEditorAndMakeActive();

        if (ed != nullptr) {
            auto* win = new PluginEditorWindow (nodePtr->getProcessor()->getName(), ed, RigBlockComponent::isNodeBypassedOrSpilling (nodePtr),
                [this, nodePtr]() { setNodeBypassedWithGroups (nodePtr, !RigBlockComponent::isNodeBypassedOrSpilling (nodePtr)); },
                [this, nodePtr]() { savePluginPresetToFile (nodePtr); },
                [this, nodePtr]() { loadPluginPresetFromFile (nodePtr); },
                [this, nodePtr]() { openPluginModifierLearn (nodePtr); },
                [this, targetId]() {
                    for (auto* w : openWindows) if (w->ownerNodeID == targetId) w->setVisible (false);
                    pedalboardView.setCardEditingState (targetId.uid, false);
                    juce::MessageManager::callAsync ([this, targetId]() {
                        for (int i = openWindows.size(); --i >= 0;) if (openWindows[i]->ownerNodeID == targetId) openWindows.remove (i);
                    });
                });
            win->ownerNodeID = targetId;
            win->onForwardKeyPress = [this](const juce::KeyPress& k) { return keyPressed (k); };
            win->dismissOnFocusLoss = true;
            win->setAlwaysOnTop (true);
            openWindows.add (win);
            pedalboardView.setCardEditingState (targetId.uid, true);
        }
    };
    pedalboardView.onBoardLayoutModified = [this]() { markDirty(); };
    pedalboardView.onSizePresetChanged   = [this]() { saveHardwarePrefs(); };
    addChildComponent (pedalboardView);

    auto switchMainViewMode = [this](int mode) { // 0 = GRAPH, 1 = PEDALBOARD, 2 = LIVE VIEW
        graphModeBtn.setToggleState  (mode == 0, juce::dontSendNotification);
        pedalboardBtn.setToggleState (mode == 1, juce::dontSendNotification);
        liveModeBtn.setToggleState   (mode == 2, juce::dontSendNotification);

        bool isGraph = (mode == 0);
        bool isPb    = (mode == 1);
        bool isLive  = (mode == 2);

        if (!isPb && pedalboardView.isVisible())
            pedalboardView.setBoardActive (false);

        pedalboardView.controllerSyncMode = midiBridge.syncMode;
        pedalboardView.setVisible (isPb);
        if (isPb)
            pedalboardView.setBoardActive (true);

        liveView.setVisible (isLive);
        if (isLive)
            liveView.refreshEmbeddedLooper();
        else
            liveView.clearEmbeddedLooper();
        graphViewport.setVisible (isGraph);
        presetTreePanel.setVisible (showPresetSidebar && isGraph);
        setTunerEngaged (tunerBtn.getToggleState());
        resized();
    };

    graphModeBtn.setClickingTogglesState (true);
    graphModeBtn.setRadioGroupId (880);
    graphModeBtn.setToggleState (true, juce::dontSendNotification);
    graphModeBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff4ea8de));
    graphModeBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
    graphModeBtn.onClick = [switchMainViewMode]() { switchMainViewMode (0); };
    addAndMakeVisible (graphModeBtn);

    pedalboardBtn.setClickingTogglesState (true);
    pedalboardBtn.setRadioGroupId (880);
    pedalboardBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
    pedalboardBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
    pedalboardBtn.onClick = [switchMainViewMode]() { switchMainViewMode (1); };
    addAndMakeVisible (pedalboardBtn);

    liveModeBtn.setClickingTogglesState (true);
    liveModeBtn.setRadioGroupId (880);
    liveModeBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffff9f1c));
    liveModeBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
    liveModeBtn.onClick = [switchMainViewMode]() { switchMainViewMode (2); };
    addAndMakeVisible (liveModeBtn);

    multiCpuBtn.setClickingTogglesState (true); multiCpuBtn.setToggleState (savedMultiCpu, juce::dontSendNotification);
    waveEngine.multiCoreEnabled.store (savedMultiCpu);
    waveEngine.pdcEnabled.store (!savedLowLatencyNoPdc);
    multiCpuBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6)); multiCpuBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
    multiCpuBtn.onClick = [this]() { waveEngine.multiCoreEnabled.store (multiCpuBtn.getToggleState()); saveHardwarePrefs(); };

    presetLbl.setText ("PRESET", juce::dontSendNotification); addAndMakeVisible (presetLbl);
    for (int i = 0; i < 128; ++i) presetMenu.addItem (juce::String (i).paddedLeft ('0', 3) + " - " + matrixStore.presets[(size_t) i].name, i + 1);
    refreshPresetMenuLabels();
    presetMenu.setSelectedId (1, juce::dontSendNotification); presetMenu.onChange = [this]() { loadPresetFromMemory (presetMenu.getSelectedId() - 1); };
    addAndMakeVisible (presetMenu);

    sceneLbl.setText ("SCENE", juce::dontSendNotification); addAndMakeVisible (sceneLbl);
    for (int i = 0; i < 128; ++i) sceneMenu.addItem (juce::String (i + 1).paddedLeft ('0', 3) + " - Scene " + juce::String (i + 1), i + 1);
    sceneMenu.setSelectedId (1, juce::dontSendNotification); sceneMenu.onChange = [this]() { recallScene (sceneMenu.getSelectedId() - 1); };
    addAndMakeVisible (sceneMenu);
    addAndMakeVisible (cpuMeter);

    graphCanvas.onBeforeGraphChange      = [this]() { pushUndoSnapshot(); };
    graphCanvas.onRightClickCanvas       = [this](juce::Point<int> p) { showAddPluginMenu (p); };
    graphCanvas.onPluginDropped          = [this](const juce::String& id, juce::Point<int> p) { addPluginByIdentifier (id, p); };
    graphCanvas.onBeforeNodeRemoved = [this](juce::AudioProcessorGraph::NodeID targetId) {
        bool hadControllerBinding = false;
        if (auto* n = mainGraph.getNodeForId (targetId)) {
            if (dynamic_cast<Looper6Processor*> (n->getProcessor()) != nullptr)
                liveView.clearEmbeddedLooper();
            hadControllerBinding = ((int) n->properties.getWithDefault ("famcBlockId", 0) > 0
                                    || (int) n->properties.getWithDefault ("bypassCC", -1) >= 0);
            if (dynamic_cast<ClickProcessor*> (n->getProcessor()) != nullptr
                || dynamic_cast<BackingTrackProcessor*> (n->getProcessor()) != nullptr) {
                int oldGId = (int) n->properties.getWithDefault ("globalSpilloverId", 0);
                if (oldGId > 0) {
                    for (auto& rGrp : matrixStore.rigGroups)
                        rGrp.globalSpilloverIds.erase (std::remove (rGrp.globalSpilloverIds.begin(), rGrp.globalSpilloverIds.end(), oldGId), rGrp.globalSpilloverIds.end());
                    for (int p = 0; p < 128; ++p) {
                        auto& otherPr = matrixStore.presets[(size_t) p];
                        if (otherPr.graphStateXml == nullptr) continue;
                        for (int i = otherPr.graphStateXml->getNumChildElements(); --i >= 0;) {
                            auto* ch = otherPr.graphStateXml->getChildElement (i);
                            if (ch->hasTagName ("NODE") && ch->getIntAttribute ("globalSpilloverId", 0) == oldGId) {
                                int u = ch->getIntAttribute ("uid");
                                for (int c = otherPr.graphStateXml->getNumChildElements(); --c >= 0;) {
                                    auto* cx = otherPr.graphStateXml->getChildElement (c);
                                    if (cx->hasTagName ("CONN") && (cx->getIntAttribute ("src") == u || cx->getIntAttribute ("dst") == u))
                                        otherPr.graphStateXml->removeChildElement (cx, true);
                                }
                                otherPr.graphStateXml->removeChildElement (ch, true);
                            }
                        }
                    }
                }
            }
            n->getProcessor()->removeListener (this);
        }
        for (int i = openWindows.size(); --i >= 0;)
            if (openWindows[i]->ownerNodeID == targetId) {
                openWindows[i]->dismissQueued = true;
                openWindows[i]->onClose = nullptr;
                openWindows.remove (i);
            }

        if (hadControllerBinding && midiBridge.syncMode != MidiSyncBridge::SyncFAMC)
            juce::MessageManager::callAsync ([this]() { syncAllSlotsToController (false); });
    };
    graphCanvas.onAfterGraphTopologyChanged = [this]() {
        waveEngine.rebuildSchedule();
    };
    graphCanvas.onGraphModified          = [this]() {
        auto nodeStillExists = [this](juce::uint32 uid) {
            if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (uid)))
                return (int) n->properties.getWithDefault ("ownerPreset", -1) != -999;
            return false;
        };
         for (int i = openWindows.size(); --i >= 0;)
            if (mainGraph.getNodeForId (openWindows[i]->ownerNodeID) == nullptr)
                openWindows.remove (i);
        if (liveView.isVisible() && liveView.activeTab != LiveStageView::TabScenes)
            liveView.refreshEmbeddedLooper();
       auto& pr = matrixStore.activePreset();
        for (auto& sc : pr.scenes) {
            sc.nodeStates.erase (std::remove_if (sc.nodeStates.begin(), sc.nodeStates.end(), [&](const NodeSnapshotState& s) { return !nodeStillExists (s.nodeUID); }), sc.nodeStates.end());
            sc.connections.erase (std::remove_if (sc.connections.begin(), sc.connections.end(), [&](const SceneConnectionState& c) { return !nodeStillExists (c.srcUID) || !nodeStillExists (c.dstUID); }), sc.connections.end());
        }
        for (auto& grp : pr.groups)
            grp.memberUIDs.erase (std::remove_if (grp.memberUIDs.begin(), grp.memberUIDs.end(), [&](juce::uint32 u) { return !nodeStillExists (u); }), grp.memberUIDs.end());
        pr.modifiers.erase (std::remove_if (pr.modifiers.begin(), pr.modifiers.end(), [&](const MidiModifierBinding& m) { return !nodeStillExists (m.nodeUID); }), pr.modifiers.end());
        pr.pedalboardItems.erase (std::remove_if (pr.pedalboardItems.begin(), pr.pedalboardItems.end(), [&](const PedalboardItemRef& pb) { return !pb.isGlobal && !nodeStillExists (pb.localNodeUID); }), pr.pedalboardItems.end());

        if (!matrixStore.sceneRevert && pr.isConfigured)
            tempLivePresetGraphs[(size_t) matrixStore.currentPreset] = serializeCurrentGraphToXml();

        syncAudioChannelsFromDevice(); refreshGroupsWindow();
        if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC)
            pushFullFamcSyncNow();
    };
    graphCanvas.onBlockBypassToggled     = [this](RigBlockComponent* blk) {
        bool curByp = RigBlockComponent::isNodeBypassedOrSpilling (blk->node);
        setNodeBypassedWithGroups (blk->node, !curByp);
    };
    graphCanvas.onBlockSpilloverToggled  = [this](RigBlockComponent* blk) {
        if (blk != nullptr && blk->node != nullptr)
            toggleGlobalRigMode (blk->node, true);
    };
    graphCanvas.onBlockGlobalOnlyToggled = [this](RigBlockComponent* blk) {
        if (blk != nullptr && blk->node != nullptr)
            toggleGlobalRigMode (blk->node, false);
    };
    graphCanvas.onBlockCCMenuRequested   = [this](RigBlockComponent* blk) { openBlockCCMenu (blk); };
    graphCanvas.onBlockAppearanceChanged = [this](RigBlockComponent* blk) {
        if (blk != nullptr && blk->node != nullptr) {
            int gId = (int) blk->node->properties.getWithDefault ("globalSpilloverId", 0);
            if (gId > 0) {
                juce::String newCol = blk->node->properties.getWithDefault ("color", "ff4ea8de").toString();
                juce::MemoryBlock mb; blk->node->getProcessor()->getStateInformation (mb);
                juce::String stateB64 = mb.toBase64Encoding();
                for (int p = 0; p < 128; ++p) {
                    auto& pr = matrixStore.presets[(size_t) p];
                    if (pr.graphStateXml != nullptr)
                        for (auto* nx : pr.graphStateXml->getChildIterator())
                            if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId) {
                                nx->setAttribute ("color", newCol);
                                nx->setAttribute ("state", stateB64);
                            }
                    if (tempLivePresetGraphs[(size_t) p] != nullptr)
                        for (auto* nx : tempLivePresetGraphs[(size_t) p]->getChildIterator())
                            if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId) {
                                nx->setAttribute ("color", newCol);
                                nx->setAttribute ("state", stateB64);
                            }
                }
            }
        }
        refreshMatrixMixerConnectionsInfo();
        saveHardwarePrefs(); syncAllSlotsToController (false); markDirty();
    };
    graphCanvas.onOpenPluginEditor = [this](RigBlockComponent* blk) {
        if (blk == nullptr || blk->node == nullptr) return;
        auto nodePtr = blk->node;
        auto targetId = nodePtr->nodeID;
        int ownerP = (int) nodePtr->properties.getWithDefault ("ownerPreset", -1);
        bool isGlob = RigBlockComponent::isNodeGlobalRig (nodePtr);
        int targetP = isGlob ? matrixStore.currentPreset : juce::jlimit (0, 127, ownerP >= 0 ? ownerP : matrixStore.currentPreset);

        int dispIdx = 1;
        bool foundIdx = false;
        for (auto* n : mainGraph.getNodes()) {
            if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr) continue;
            if (RigBlockComponent::isNodeGlobalRig (n)) {
                if (n->nodeID == targetId) { foundIdx = true; break; }
                ++dispIdx;
            }
        }
        if (!foundIdx) {
            for (auto* n : mainGraph.getNodes()) {
                if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr) continue;
                if (RigBlockComponent::isNodeGlobalRig (n)) continue;
                int op = (int) n->properties.getWithDefault ("ownerPreset", -1);
                if (op >= 0 && op != targetP) continue;
                if (n->nodeID == targetId) { foundIdx = true; break; }
                ++dispIdx;
            }
        }
        if (!foundIdx) dispIdx = (int) targetId.uid;

        juce::String contextTag = isGlob ? "Global" : matrixStore.presets[(size_t) targetP].name;
        auto title = nodePtr->getProcessor()->getName() + " [" + contextTag + " - #" + juce::String (dispIdx) + "]";
        if (auto* md = dynamic_cast<MidiMessageProcessor*> (nodePtr->getProcessor())) { openMidiMessageEditor (md, title, nodePtr); return; }
        for (int i = openWindows.size(); --i >= 0;) {
            if (openWindows[i]->ownerNodeID == targetId) {
                if (!openWindows[i]->isVisible()) { openWindows.remove (i); break; }
                openWindows[i]->toFront (true);
                return;
            }
        }
        if (auto* eqProc = dynamic_cast<ParametricEq9Processor*> (nodePtr->getProcessor())) {
            auto* ed = new ParametricEq9Editor (eqProc->eqCore, eqProc, eqProc->gainParam, nullptr, [this]() { markDirty(); });
            auto* win = new PluginEditorWindow (title, ed, RigBlockComponent::isNodeBypassedOrSpilling (nodePtr),
                [this, nodePtr]() { setNodeBypassedWithGroups (nodePtr, !RigBlockComponent::isNodeBypassedOrSpilling (nodePtr)); },
                [this, nodePtr]() { savePluginPresetToFile (nodePtr); },
                [this, nodePtr]() { loadPluginPresetFromFile (nodePtr); },
                [this, nodePtr]() { openPluginModifierLearn (nodePtr); },
                [this, targetId]() {
                    for (auto* w : openWindows) if (w->ownerNodeID == targetId) w->setVisible (false);
                    juce::MessageManager::callAsync ([this, targetId]() {
                        for (int i = openWindows.size(); --i >= 0;) if (openWindows[i]->ownerNodeID == targetId) openWindows.remove (i);
                    });
                });
            win->ownerNodeID = targetId;
            win->onForwardKeyPress = [this](const juce::KeyPress& k) { return keyPressed (k); };
            win->onCrossWindowDragMove = [this](juce::uint32 srcUid, juce::Point<int> screenPt) {
                for (auto* w : openWindows) {
                    bool hit = w->isVisible() && w->getScreenBounds().contains (screenPt)
                               && areNodesSameModuleType (srcUid, w->ownerNodeID.uid);
                    w->setDropHighlight (hit);
                }
            };
            win->onCrossWindowDragDrop = [this](juce::uint32 srcUid, juce::Point<int> screenPt) {
                juce::uint32 matchedDstUid = 0;
                for (auto* w : openWindows) {
                    w->setDropHighlight (false);
                    if (matchedDstUid == 0 && w->isVisible() && w->getScreenBounds().contains (screenPt)
                        && areNodesSameModuleType (srcUid, w->ownerNodeID.uid))
                        matchedDstUid = w->ownerNodeID.uid;
                }
                if (matchedDstUid != 0)
                    copyModuleSettingsBetweenNodes (srcUid, matchedDstUid);
            };
            openWindows.add (win);
            return;
        }
        if (nodePtr->getProcessor()->getActiveEditor() != nullptr) return;
        if (auto* ed = nodePtr->getProcessor()->createEditorAndMakeActive()) {
            auto* win = new PluginEditorWindow (title, ed, RigBlockComponent::isNodeBypassedOrSpilling (nodePtr),
                [this, nodePtr]() { setNodeBypassedWithGroups (nodePtr, !RigBlockComponent::isNodeBypassedOrSpilling (nodePtr)); },
                [this, nodePtr]() { savePluginPresetToFile (nodePtr); },
                [this, nodePtr]() { loadPluginPresetFromFile (nodePtr); },
                [this, nodePtr]() { openPluginModifierLearn (nodePtr); },
                [this, targetId]() {
                    for (auto* w : openWindows) if (w->ownerNodeID == targetId) w->setVisible (false);
                    juce::MessageManager::callAsync ([this, targetId]() {
                        for (int i = openWindows.size(); --i >= 0;) if (openWindows[i]->ownerNodeID == targetId) openWindows.remove (i);
                    });
                });
            win->ownerNodeID = targetId;
            win->onForwardKeyPress = [this](const juce::KeyPress& k) { return keyPressed (k); };
            win->onCrossWindowDragMove = [this](juce::uint32 srcUid, juce::Point<int> screenPt) {
                for (auto* w : openWindows) {
                    bool hit = w->isVisible() && w->getScreenBounds().contains (screenPt)
                               && areNodesSameModuleType (srcUid, w->ownerNodeID.uid);
                    w->setDropHighlight (hit);
                }
            };
            win->onCrossWindowDragDrop = [this](juce::uint32 srcUid, juce::Point<int> screenPt) {
                juce::uint32 matchedDstUid = 0;
                for (auto* w : openWindows) {
                    w->setDropHighlight (false);
                    if (matchedDstUid == 0 && w->isVisible() && w->getScreenBounds().contains (screenPt)
                        && areNodesSameModuleType (srcUid, w->ownerNodeID.uid))
                        matchedDstUid = w->ownerNodeID.uid;
                }
                if (matchedDstUid != 0)
                    copyModuleSettingsBetweenNodes (srcUid, matchedDstUid);
            };
            openWindows.add (win);
        }
    };
    graphCanvas.onZoomOrBoundsChanged  = [this]() {
        graphCanvas.updateDynamicSize (graphViewport.getWidth(), graphViewport.getHeight());
        static float lastSavedZoom = 1.0f;
        if (std::abs (graphCanvas.zoomFactor - lastSavedZoom) > 0.01f) {
            lastSavedZoom = graphCanvas.zoomFactor;
            saveHardwarePrefs();
        }
    };
    graphCanvas.onOpenGlobalEqRequested = [this]() { openGlobalOutputEqModal(); };
    graphCanvas.onCopyScene1Routing    = [this]() { copyFromScene (0, false); };
    graphCanvas.onCopyScene1All        = [this]() { copyFromScene (0, true); };
    graphCanvas.onPickSceneRoutingMenu = [this]() { showSceneCopyMenu (false); };
    graphCanvas.onPickSceneAllMenu     = [this]() { showSceneCopyMenu (true); };
    graphCanvas.onResetBandSlots       = [this]() {
        if (!stageNet.hasInactiveReservedReturnSlots()) return;
        juce::AlertWindow::showOkCancelBox (juce::MessageBoxIconType::WarningIcon,
            "Reset Band Slots",
            "Remove reserved audio return slots for Slaves that are currently Offline or set to Ret: OFF?\n(Active online Slaves will remain untouched.)",
            "Reset Slots", "Cancel", this,
            juce::ModalCallbackFunction::create ([this](int res) {
                if (res != 1) return;
                stageNet.resetSessionReturnSlots (false);
                markDirty();
            }));
    };
    graphCanvas.onResetSlaveReturnSlots = [this]() {
        if (!stageNet.hasInactiveSlaveReturnReservation()) return;
        juce::AlertWindow::showOkCancelBox (juce::MessageBoxIconType::WarningIcon,
            "Reset Return Slots",
            "Remove reserved Return Out ports from Audio Output?\n(Any cables connected to those return ports will be cleared.)",
            "Reset Return Slots", "Cancel", this,
            juce::ModalCallbackFunction::create ([this](int res) {
                if (res != 1) return;
                stageNet.resetSlaveReturnReservation();
                markDirty();
            }));
    };
    graphCanvas.setOpaque (false);
    graphViewport.setOpaque (false);
    graphViewport.setViewedComponent (&graphCanvas, false);
    graphViewport.setScrollBarsShown (true, true);
    addAndMakeVisible (graphViewport);

    presetTreePanel.onSelectPreset = [this](int pIdx) {
        if (pIdx != matrixStore.currentPreset) presetMenu.setSelectedId (pIdx + 1, juce::sendNotification);
        else loadPresetFromMemory (pIdx, 0);
    };
    presetTreePanel.onSelectScene = [this](int pIdx, int sIdx) {
        if (pIdx != matrixStore.currentPreset) { presetMenu.setSelectedId (pIdx + 1, juce::dontSendNotification); loadPresetFromMemory (pIdx); }
        recallScene (sIdx);
    };

    presetTreePanel.onRenamePreset = [this](int pIdx) {
        if (pIdx != matrixStore.currentPreset) { presetMenu.setSelectedId (pIdx + 1, juce::dontSendNotification); loadPresetFromMemory (pIdx); }
        renameCurrentPreset();
    };
    presetTreePanel.onRenameScene = [this](int pIdx, int sIdx) {
        if (pIdx != matrixStore.currentPreset) { presetMenu.setSelectedId (pIdx + 1, juce::dontSendNotification); loadPresetFromMemory (pIdx); }
        if (sIdx != matrixStore.currentScene) recallScene (sIdx);
        renameCurrentScene();
    };
    presetTreePanel.onPresetsReordered = [this]() {
        markDirty(); refreshPresetMenuLabels();
        presetMenu.setSelectedId (matrixStore.currentPreset + 1, juce::dontSendNotification);
     prewarmAllConfiguredPresets ([this]() {
         loadingPresetPoolIdx = matrixStore.currentPreset;
         auto& active = matrixStore.activePreset();
         if (active.isConfigured && active.graphStateXml != nullptr) loadGraphFromXml (*active.graphStateXml);
         else initDefaultGraph();
         loadingPresetPoolIdx = -1;
         refreshSceneMenuLabels(); recallScene (matrixStore.currentScene);
     });
    };
    presetTreePanel.onSceneVisibilityChanged = [this]() { markDirty(); };
    presetTreePanel.onExpandedChanged = [this]() { markDirty(); };
    presetTreePanel.setVisible (showPresetSidebar);
    addChildComponent (presetTreePanel);

    addChildComponent (canvasTunerOverlay);
    liveView.onSelectScene = [this](int sIdx) { sceneMenu.setSelectedId (sIdx + 1, juce::sendNotification); };
    liveView.onStepPreset  = [this](int delta) {
        int next = (matrixStore.currentPreset + delta + 128) % 128;
        presetMenu.setSelectedId (next + 1, juce::sendNotification);
    };
    liveView.onFindLooper  = [this]() -> Looper6Processor* {
        for (auto* n : mainGraph.getNodes())
            if (auto* lp = dynamic_cast<Looper6Processor*> (n->getProcessor()))
                if ((int) n->properties.getWithDefault ("ownerPreset", -1) != -999)
                    return lp;
        return nullptr;
    };
    liveView.onFindBackingTrack = [this]() -> BackingTrackProcessor* {
        BackingTrackProcessor* fallback = nullptr;
        for (auto* n : mainGraph.getNodes()) {
            if (auto* bt = dynamic_cast<BackingTrackProcessor*> (n->getProcessor())) {
                const int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
                if (ownerP == -999) continue;
                const bool isGlobal = (int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0;
                if (isGlobal || ownerP == matrixStore.currentPreset || ownerP < 0)
                    return bt;
                if (fallback == nullptr) fallback = bt;
            }
        }
        return fallback;
    };
    liveView.onFindMatrixMixers = [this]() -> std::vector<MatrixMixerProcessor*> {
        std::vector<MatrixMixerProcessor*> globals, locals;
        for (auto* n : mainGraph.getNodes()) {
            if (auto* mx = dynamic_cast<MatrixMixerProcessor*> (n->getProcessor())) {
                const int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
                if (ownerP == -999) continue;
                const bool isGlobal = (int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0;
                if (isGlobal) globals.push_back (mx);
                else if (ownerP == matrixStore.currentPreset || ownerP < 0) locals.push_back (mx);
            }
        }
        globals.insert (globals.end(), locals.begin(), locals.end());
        return globals;
    };
    liveView.onTabChanged  = [this]() { markDirty(); };
    addChildComponent (liveView);

    midiBridge.onIncomingPresetChange = [this](int p) {
        juce::MessageManager::callAsync ([this, p]() {
            int clampedP = juce::jlimit (0, 127, p);
            lastPedalPresetIdx = clampedP;
            if (clampedP != matrixStore.currentPreset)
                presetMenu.setSelectedId (clampedP + 1, juce::sendNotification);
            else
                loadPresetFromMemory (clampedP, 0);
        });
    };
    midiBridge.onIncomingSceneChange  = [this](int s) { juce::MessageManager::callAsync ([this, s]() { sceneMenu.setSelectedId (s + 1, juce::sendNotification); }); };
    midiBridge.onIncomingMappedPc     = [this](int pIdx, int sIdx) {
        uint32_t pcGen = ++mappedPcGeneration;
        juce::MessageManager::callAsync ([this, pIdx, sIdx, pcGen]() {
            if (pcGen != mappedPcGeneration) return;
            int clampedP = juce::jlimit (0, 127, pIdx);
            int clampedS = juce::jlimit (0, (midiBridge.syncMode == MidiSyncBridge::SyncFAMC ? 7 : 127), sIdx);
            lastPedalPresetIdx = clampedP;
            if (clampedP != matrixStore.currentPreset) {
                presetMenu.setSelectedId (clampedP + 1, juce::dontSendNotification);
                loadPresetFromMemory (clampedP, clampedS);
            } else {
                recallScene (clampedS);
            }
        });
    };
    midiBridge.onIncomingTunerCC = [this](bool active) {
        juce::MessageManager::callAsync ([this, active]() { setTunerEngaged (active); });
    };
midiBridge.onIncomingTapTempo  = [this]() { waveEngine.tempoEngine.triggerTap(); };
midiBridge.onIncomingMidiClock = [this]() { waveEngine.tempoEngine.processMidiClockPulse(); };
midiBridge.onIncomingSaveScene = [this]() {
    juce::MessageManager::callAsync ([this]() {
        captureCurrentScene();
        storeSceneBtn.setButtonText ("Scene Saved!");
        storeSceneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
        storeSceneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
        juce::Timer::callAfterDelay (750, [this]() {
            storeSceneBtn.setButtonText ("Save Scene");
            storeSceneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028));
            storeSceneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::white);
        });
    });
};
midiBridge.onIncomingSavePreset = [this]() {
    juce::MessageManager::callAsync ([this]() {
        captureCurrentScene();
        savePresetToMemory (matrixStore.currentPreset);
        if (currentConcertFile.existsAsFile())
            saveConcertToFile (currentConcertFile);
        storeSceneBtn.setButtonText (currentConcertFile.existsAsFile() ? "Rig Saved!" : "Preset Saved!");
        storeSceneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xffff9f1c));
        storeSceneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
        juce::Timer::callAfterDelay (850, [this]() {
            storeSceneBtn.setButtonText ("Save Scene");
            storeSceneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028));
            storeSceneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::white);
        });
    });
};
midiBridge.onIncomingRevertAll = [this]() {
    juce::MessageManager::callAsync ([this]() {
        for (int p = 0; p < 128; ++p) {
            tempLivePresetGraphs[(size_t) p].reset();
            tempLiveScenesByPreset[(size_t) p].clear();
        }
        lastAppliedPluginState.clear();
        int curP = matrixStore.currentPreset;
        int curS = matrixStore.currentScene;
        bool prevRevert = matrixStore.sceneRevert;
        matrixStore.sceneRevert = true;

        const auto& pr = matrixStore.activePreset();
        if (pr.isConfigured && pr.graphStateXml != nullptr) {
            for (auto* nx : pr.graphStateXml->getChildIterator()) {
                if (!nx->hasTagName ("NODE")) continue;
                int gId = nx->getIntAttribute ("globalSpilloverId", 0);
                juce::String stB64 = nx->getStringAttribute ("state");
                if (gId > 0 && stB64.isNotEmpty()) {
                    for (auto* n : mainGraph.getNodes()) {
                        if ((int) n->properties.getWithDefault ("globalSpilloverId", 0) == gId) {
                            juce::MemoryBlock mb;
                            if (mb.fromBase64Encoding (stB64) && mb.getSize() > 0) {
                                applyPluginStateSmoothly (n->getProcessor(), mb);
                                lastAppliedPluginState[n->nodeID.uid] = mb;
                            }
                            break;
                        }
                    }
                }
            }
            loadingPresetPoolIdx = curP;
            loadGraphFromXml (*pr.graphStateXml, false);
            loadingPresetPoolIdx = -1;
        }
        if (curS != 0) recallScene (0);
        recallScene (curS);

        matrixStore.sceneRevert = prevRevert;
        sceneDirtyFlag = false;
        if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
            sendFamcBlocksMapOnly (true);
            midiBridge.sendSceneOnlyToFamc (midiMerger, curS);
        }
        if (pedalboardView.isVisible())
            pedalboardView.notifySceneOrPresetChanged (false);

        storeSceneBtn.setButtonText ("Scenes Reverted!");
        storeSceneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff4ea8de));
        storeSceneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
        juce::Timer::callAfterDelay (850, [this]() {
            storeSceneBtn.setButtonText ("Save Scene");
            storeSceneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1c2028));
            storeSceneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::white);
        });
    });
};
    midiBridge.onIncomingBlockBypassCC = [this](int cc, bool active) {
        juce::MessageManager::callAsync ([this, cc, active]() {
            if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
                int xyBlkId = midiBridge.getBlockIdForIncomingXYCC (cc);
                int targetBlkId = (xyBlkId > 0) ? xyBlkId : midiBridge.getBlockIdForIncomingCC (cc);
                int targetXY = (xyBlkId > 0) ? 1 : 0;
                if (targetBlkId > 0) {
                    bool anyMatched = false;
                    for (auto* n : mainGraph.getNodes()) {
                        bool isGlobal = ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0 || (bool) n->properties.getWithDefault ("spillover", false));
                        int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
                        if (!isGlobal && ownerP >= 0 && ownerP != matrixStore.currentPreset) continue;
                        if ((int) n->properties.getWithDefault ("famcBlockId", 0) == targetBlkId
                            && (int) n->properties.getWithDefault ("famcXY", 0) == targetXY) {
                            setNodeBypassedWithGroups (n, !active, true);
                            anyMatched = true;
                        }
                    }
                    for (const auto& mod : matrixStore.activePreset().modifiers)
                        if (mod.famcBlockId == targetBlkId && mod.famcXY == targetXY)
                            if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID))) {
                                auto& params = n->getProcessor()->getParameters();
                                if (mod.paramIndex >= 0 && mod.paramIndex < params.size()) {
                                    isApplyingMidiModifier = true;
                                    params[mod.paramIndex]->setValueNotifyingHost (active ? mod.maxVal : mod.minVal);
                                    isApplyingMidiModifier = false;
                                    anyMatched = true;
                                }
                            }
                    bool isInAnyGroup = false;
                    for (auto* n : mainGraph.getNodes()) {
                        if ((int) n->properties.getWithDefault ("famcBlockId", 0) != targetBlkId
                            || (int) n->properties.getWithDefault ("famcXY", 0) != targetXY) continue;
                        for (const auto& grp : matrixStore.activePreset().groups)
                            if (std::find (grp.memberUIDs.begin(), grp.memberUIDs.end(), n->nodeID.uid) != grp.memberUIDs.end())
                                { isInAnyGroup = true; break; }
                        int gId = (int) n->properties.getWithDefault ("globalSpilloverId", 0);
                        if (gId > 0)
                            for (const auto& rGrp : matrixStore.rigGroups)
                                if (std::find (rGrp.globalSpilloverIds.begin(), rGrp.globalSpilloverIds.end(), gId) != rGrp.globalSpilloverIds.end())
                                    { isInAnyGroup = true; break; }
                    }
                    if (anyMatched && isInAnyGroup && midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
                        uint32_t gen = ++syncGeneration;
                        juce::Timer::callAfterDelay (75, [this, gen]() {
                            if (gen != syncGeneration || midiBridge.syncMode != MidiSyncBridge::SyncFAMC) return;
                            sendFamcBlocksMapOnly (false);
                            uint8_t sc = (uint8_t) (matrixStore.currentScene & 0x07);
                            uint8_t cs = (uint8_t) ((0xF0 ^ 0x00 ^ 0x01 ^ 0x74 ^ midiBridge.fractalModelId ^ 0x29 ^ sc) & 0x7F);
                            uint8_t scPkt[] = { 0xF0, 0x00, 0x01, 0x74, midiBridge.fractalModelId, 0x29, sc, cs, 0xF7 };
                            midiMerger.sendFamcMessage (juce::MidiMessage (scPkt, sizeof (scPkt)));
                        });
                    }
////
                }
                return;
            }
            if (graphCanvas.learningNodeID.uid != 0) {
                if (auto* n = mainGraph.getNodeForId (graphCanvas.learningNodeID)) n->properties.set ("bypassCC", cc);
                graphCanvas.learningNodeID = {}; graphCanvas.syncBlockStates(); syncAllSlotsToController (false); return;
            }
            for (auto* n : mainGraph.getNodes())
                if ((int) n->properties.getWithDefault ("bypassCC", -1) == cc)
                        setNodeBypassedWithGroups (n, !active, false);
        });
    };
    midiBridge.onIncomingModifierCC = [this](int ch, int cc, int val) {
        juce::MessageManager::callAsync ([this, ch, cc, val]() {
            if (pendingModifierLearnCallback) { auto cb = std::move (pendingModifierLearnCallback); pendingModifierLearnCallback = nullptr; cb (ch, cc); return; }
            applyModifierCC (ch, cc, val);
        });
    };
    midiBridge.onControllerSyncRequest = [this]() {
        juce::MessageManager::callAsync ([this]() {
            if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
                lastFamcSyncReplyMs = juce::Time::currentTimeMillis();
                sendFamcBlocksMapOnly (false);
            } else {
                syncAllSlotsToController (false);
            }
        });
    };
    midiBridge.onControllerNameRequest = [this]() {
        juce::MessageManager::callAsync ([this]() {
            if (midiBridge.syncMode != MidiSyncBridge::SyncFAMC) return;
            juce::String rawDisplay = midiBridge.useCustomPcMap
                                          ? (matrixStore.activePreset().name + " " + matrixStore.activeScene().name)
                                          : matrixStore.activePreset().name;
            juce::String pName = rawDisplay.paddedRight (' ', 32).substring (0, 32);
            std::vector<uint8_t> pkt = { 0xF0, 0x00, 0x01, 0x74, midiBridge.fractalModelId, 0x0F };
            uint8_t chk = 0xF0 ^ 0x00 ^ 0x01 ^ 0x74 ^ midiBridge.fractalModelId ^ 0x0F;
            for (int i = 0; i < 32; ++i) {
                uint8_t c = (uint8_t) (pName[i] & 0x7F);
                pkt.push_back (c);
                chk ^= c;
            }
            pkt.push_back (chk & 0x7F);
            pkt.push_back (0xF7);
            midiMerger.sendFamcMessage (juce::MidiMessage (pkt.data(), (int) pkt.size()));
            midiBridge.sendSceneOnlyToFamc (midiMerger, matrixStore.currentScene);
        });
    };

    midiBridge.onControllerSceneRequest = [this]() {
        juce::MessageManager::callAsync ([this]() {
            if (midiBridge.syncMode != MidiSyncBridge::SyncFAMC) return;
            midiBridge.sendSceneOnlyToFamc (midiMerger, matrixStore.currentScene);
        });
    };

    midiBridge.onControllerVersionRequest = [this](uint8_t cmd) {
        juce::MessageManager::callAsync ([this, cmd]() {
            midiBridge.sendFirmwareVersionToFamc (midiMerger, cmd);
        });
    };

    rightSidebar.fohContextBox.onChange = [this]() {
        int selId = rightSidebar.fohContextBox.getSelectedId();
        if (selId >= 1) {
            stageNet.activeBandIndex = selId - 1;
            stageNet.audioRing.reset();
            saveHardwarePrefs();
        }
    };
    rightSidebar.quickNetRoleBtn.onClick = [this]() {
        if (!stageNet.networkEnabled || stageNet.isFohMultiBandMode() || stageNet.getSingleEnabledBandIndex() < 0) return;
        if (stageNet.isMasterRole.load()) stageNet.demoteToSlave();
        else stageNet.promoteToMaster();
        syncAudioChannelsFromDevice();
        saveHardwarePrefs();
    };
    rightSidebar.clearOfflineBtn.onClick = [this]() {
        stageNet.clearOfflineSlaves();
    };
    rightSidebar.onSlaveReturnGrantChanged = [this](uint64_t slaveUUID, int channels) {
        stageNet.setSlaveReturnGrant (slaveUUID, channels);
        markDirty();
    };
    addAndMakeVisible (rightSidebar);

    if (hwXml != nullptr) {
        stageNet.networkEnabled      = hwXml->getBoolAttribute ("netEnabled", false);
        stageNet.allowWifiInterfaces = hwXml->getBoolAttribute ("netAllowWifi", false);
        stageNet.fohModeForced       = hwXml->getBoolAttribute ("netFohForced", false);
        stageNet.allowMidiInFoh      = hwXml->getBoolAttribute ("netFohAllowMidi", false);
        stageNet.latencyProfile          = juce::jlimit (0, 2, hwXml->getIntAttribute ("netProfile", 0));
        stageNet.homeBufferMs.store      (juce::jlimit (350, 1000, hwXml->getIntAttribute ("netHomeBufferMs", 500)));
        stageNet.transportMode           = juce::jlimit (0, 1, hwXml->getIntAttribute ("netTransport", 0));
        stageNet.preferredBitDepth       = hwXml->getIntAttribute ("netBitDepth", 16);
        stageNet.preferredMasterChannels = stageNet.sanitizeChannelsForTransport (hwXml->getIntAttribute ("netChannels", 2), stageNet.transportMode);
        stageNet.activeTransportMode.store (stageNet.transportMode, std::memory_order_relaxed);
        stageNet.activeBitDepth.store      (stageNet.preferredBitDepth, std::memory_order_relaxed);
        stageNet.activeNetChannels.store   (stageNet.preferredMasterChannels, std::memory_order_relaxed);
        stageNet.masterPriority          = (uint16_t) juce::jlimit (1, 9999, hwXml->getIntAttribute ("netPriority", 10));
        if (hwXml->hasAttribute ("netNodeName") && hwXml->getStringAttribute ("netNodeName").isNotEmpty())
            stageNet.localNodeName = hwXml->getStringAttribute ("netNodeName").substring (0, 22);
        stageNet.selectedInterfaceIp = hwXml->getStringAttribute ("netInterfaceIp");
        std::vector<BandCredential> loadedBands;
        for (auto* bx : hwXml->getChildIterator())
            if (bx->hasTagName ("STAGE_BAND"))
                loadedBands.push_back ({ bx->getStringAttribute ("name", "Rig-01"),
                                         bx->getStringAttribute ("pass", "stage"),
                                         bx->getBoolAttribute ("enabled", true) });
        if (!loadedBands.empty()) stageNet.bands = std::move (loadedBands);
        stageNet.activeBandIndex = juce::jlimit (0, (int) stageNet.bands.size() - 1, hwXml->getIntAttribute ("netActiveBand", 0));
    }
    stageNet.onMasterSampleRateChanged = [this](double newSr) {
        if (!stageNet.isMasterRole.load())
            applyNetworkSampleRateAndBuffer (newSr, stageNet.getRequiredHardwareBufferSize());
    };
    stageNet.onMasterChannelsChanged = [this](int) {
        if (!stageNet.isMasterRole.load())
            syncAudioChannelsFromDevice();
    };
    stageNet.onIncomingNetworkMidi = [this](const juce::MidiMessage& m) {
        midiBridge.handleIncomingMidi (m);
    };
    stageNet.onSlaveReturnGrantChanged = [this](int) {
        syncAudioChannelsFromDevice();
    };
    stageNet.onMasterReturnTopologyChanged = [this]() {
        syncAudioChannelsFromDevice();
    };

    refreshFohBandContextSelector();
    if (stageNet.networkEnabled) stageNet.startNetwork();

    applySyncModeConstraints();
    juce::File lastF (lastConcertPath);
    if (lastF.existsAsFile()) {
        juce::MessageManager::callAsync ([this, lastF]() { loadConcertFromFile (lastF); });
    } else {
        for (int p = 0; p < 128; ++p) {
            auto& pr = matrixStore.presets[(size_t) p];
            pr.isConfigured = true;
            auto gx = std::make_unique<juce::XmlElement> ("PRESET_DATA");
            auto* inX = gx->createNewChildElement ("NODE");
            inX->setAttribute ("uid", 100); inX->setAttribute ("io", 0); inX->setAttribute ("x", 40); inX->setAttribute ("y", 240);
            auto* outX = gx->createNewChildElement ("NODE");
            outX->setAttribute ("uid", 101); outX->setAttribute ("io", 1); outX->setAttribute ("x", 940); outX->setAttribute ("y", 240);
            auto* cx = gx->createNewChildElement ("CONN");
            cx->setAttribute ("src", 100); cx->setAttribute ("srcCh", 0);
            cx->setAttribute ("dst", 101); cx->setAttribute ("dstCh", 0);
            pr.graphStateXml = std::move (gx);
        }
        loadGraphFromXml (*matrixStore.presets[0].graphStateXml);
    }
    hasUnsavedChanges = false; undoStack.clear(); redoStack.clear(); sceneDirtyFlag = false;
    if (!getPluginCacheFile().existsAsFile())
        startBackgroundPluginScan();
    startTimerHz (60);
}
MainComponent::~MainComponent()
{
    stopTimer();
   #if JUCE_MAC
    juce::MenuBarModel::setMacMainMenu (nullptr);
   #endif
    if (auto* top = getTopLevelComponent()) top->removeKeyListener (this);
    juce::Desktop::getInstance().setScreenSaverEnabled (true);
    stageNet.stopNetwork();
    bgScanner.reset();
    if (startOnLastPreset && currentConcertFile.existsAsFile())
        patchLastPresetSceneInRigFile (currentConcertFile, matrixStore.currentPreset, matrixStore.currentScene);
    saveHardwarePrefs();

    // Stop audio and MIDI streams BEFORE destroying windows and VST3/AU plugins
    knownPlugins.removeChangeListener (this);
    deviceManager.removeChangeListener (this);
    deviceManager.removeMidiInputDeviceCallback ({}, this);
    deviceManager.removeAudioCallback (&graphPlayer);
    graphPlayer.setProcessor (nullptr);

    liveView.clearEmbeddedLooper();
    for (auto* w : openWindows) w->setVisible (false);
    pluginBrowserWindow.reset();
    groupsWindow.reset();
    globalEqWindow.reset();
    midiMonitorWindow.reset();
    manualWindow.reset();
    tunerWindow.reset();
    openWindows.clear();
    clearPresetPluginPool();
    deviceManager.closeAudioDevice();
}

void MainComponent::parentHierarchyChanged()
{
    if (auto* top = getTopLevelComponent()) { top->removeKeyListener (this); top->addKeyListener (this); }
}
juce::File MainComponent::getAppDataDir() const { auto d = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("RigMatrix"); d.createDirectory(); return d; }
juce::File MainComponent::getPluginCacheFile() const { return getAppDataDir().getChildFile ("RigMatrix_Plugins.xml"); }
juce::File MainComponent::getHardwarePrefsFile() const { return getAppDataDir().getChildFile ("RigMatrix_Hardware.xml"); }

void MainComponent::saveHardwarePrefs() const
{
    juce::XmlElement root ("RIGMATRIX_HW");
    root.setAttribute ("multiCpu", multiCpuBtn.getToggleState());
    root.setAttribute ("lowLatencyNoPdc", !waveEngine.pdcEnabled.load());
    root.setAttribute ("showPresetSidebar", showPresetSidebar);
    root.setAttribute ("showRightSidebar", showRightSidebar);
    root.setAttribute ("hideUnwiredModules", hideUnwiredModules);
    root.setAttribute ("hideMidiModules", hideMidiModules);
    root.setAttribute ("autoFitIoWidth", autoFitIoWidth);
    root.setAttribute ("startOnLastPreset", startOnLastPreset);
    root.setAttribute ("pedalboardSize", pedalboardView.cardSizePreset);
    root.setAttribute ("canvasZoom", (double) graphCanvas.zoomFactor);
    root.setAttribute ("syncMode", midiBridge.syncMode);

    root.setAttribute ("systemChannel", midiBridge.systemChannel);
    root.setAttribute ("tunerCC", midiBridge.tunerToggleCC);
    root.setAttribute ("tapCC", midiBridge.tapTempoCC);
    root.setAttribute ("saveSceneCC", midiBridge.saveSceneCC);
    root.setAttribute ("savePresetCC", midiBridge.savePresetCC);
    root.setAttribute ("revertAllCC", midiBridge.revertAllCC);
    root.setAttribute ("tapTargetTaps", waveEngine.tempoEngine.targetTaps.load());
    root.setAttribute ("tunerRefA4", (double) waveEngine.tunerEngine.referenceA4Hz.load());
    root.setAttribute ("presetOffset", presetDisplayOffset);
    root.setAttribute ("softThru", midiMerger.softThruEnabled);
    root.setAttribute ("midiClockOut", waveEngine.tempoEngine.sendMidiClockOut.load());
    root.setAttribute ("lastConcert", currentConcertFile.getFullPathName());
    root.setAttribute ("famcMidiInId", famcMidiInId);
    root.setAttribute ("famcMidiOutId", famcMidiOutId);
    if (getWindowBoundsString)
        root.setAttribute ("windowState", getWindowBoundsString());
    else if (savedWindowBoundsString.isNotEmpty())
        root.setAttribute ("windowState", savedWindowBoundsString);
    for (int i = 0; i < 12; ++i)
        root.setAttribute ("pal" + juce::String (i), juce::String::toHexString ((int) graphCanvas.userColorPalette[(size_t) i]));
    for (const auto& mfg : collapsedPluginManufacturers)
        root.createNewChildElement ("COLLAPSED_MFG")->setAttribute ("name", mfg);
    for (const auto& path : customPluginPaths)
        root.createNewChildElement ("PLUGIN_PATH")->setAttribute ("path", path);
    for (const auto& id : enabledMidiOutIds)
        root.createNewChildElement ("MIDI_OUT")->setAttribute ("id", id);
    for (const auto& kv : midiBridge.famcBlockToCC) {
        auto* fm =  root.createNewChildElement ("FAMC_CC");
        fm->setAttribute ("id", kv.first); fm->setAttribute ("cc", kv.second);
        int xy = midiBridge.famcBlockToXYCC.count (kv.first) ? midiBridge.famcBlockToXYCC.at (kv.first) : -1;
        fm->setAttribute ("xycc", xy);
    }
    auto* gEqXml = root.createNewChildElement ("GLOBAL_OUTPUT_EQ");
    waveEngine.globalOutputEq.writeToXml (*gEqXml);
    for (const auto& prof : eqHardwareProfiles)
        if (prof.eqXml != nullptr) {
            auto* px = new juce::XmlElement (*prof.eqXml);
            px->setTagName ("EQ_PROFILE");
            px->setAttribute ("name", prof.name);
            root.addChildElement (px);
        }
    root.setAttribute ("netEnabled",      stageNet.networkEnabled);
    root.setAttribute ("netAllowWifi",    stageNet.allowWifiInterfaces);
    root.setAttribute ("netFohForced",    stageNet.fohModeForced);
    root.setAttribute ("netFohAllowMidi", stageNet.allowMidiInFoh);
    root.setAttribute ("netProfile",      stageNet.latencyProfile);
    root.setAttribute ("netHomeBufferMs", stageNet.homeBufferMs.load());
    root.setAttribute ("netTransport",    stageNet.transportMode);
    root.setAttribute ("netBitDepth",     stageNet.preferredBitDepth);
    root.setAttribute ("netChannels",     stageNet.preferredMasterChannels);
    root.setAttribute ("netPriority",     (int) stageNet.masterPriority);
    root.setAttribute ("netNodeName",     stageNet.localNodeName);
    root.setAttribute ("netInterfaceIp",  stageNet.selectedInterfaceIp);
    root.setAttribute ("netActiveBand",   stageNet.activeBandIndex);
    for (const auto& b : stageNet.bands) {
        auto* bx = root.createNewChildElement ("STAGE_BAND");
        bx->setAttribute ("name", b.bandName);
        bx->setAttribute ("pass", b.passphrase);
        bx->setAttribute ("enabled", b.enabled);
    }
    if (auto devXml = deviceManager.createStateXml()) root.addChildElement (devXml.release());
    root.writeTo (getHardwarePrefsFile());
}

void MainComponent::changeListenerCallback (juce::ChangeBroadcaster* s)
{
    if (s == &knownPlugins) { if (auto x = knownPlugins.createXml()) x->writeTo (getPluginCacheFile()); }
    else if (s == &deviceManager && !isSyncingAudioDevice) { pendingAudioSyncTicks = 4; }
}

void MainComponent::syncAudioChannelsFromDevice()
{
    if (isSyncingAudioDevice) return;
    isSyncingAudioDevice = true;

    auto setup = deviceManager.getAudioDeviceSetup();
    auto* dev  = deviceManager.getCurrentAudioDevice();
    juce::StringArray inNames, outNames;
    auto allIn  = dev ? dev->getInputChannelNames()  : juce::StringArray();
    auto allOut = dev ? dev->getOutputChannelNames() : juce::StringArray();

    int maxHwCh = std::max ({ 32, allIn.size(), allOut.size(), setup.inputChannels.getHighestBit() + 1, setup.outputChannels.getHighestBit() + 1 });
    juce::BigInteger userInMask  = setup.inputChannels;
    juce::BigInteger userOutMask = setup.outputChannels;
    for (int i = 0; i < maxHwCh; ++i) {
        if (autoOpenedLoopIn[i])  userInMask.clearBit (i);
        if (autoOpenedLoopOut[i]) userOutMask.clearBit (i);
    }

    juce::BigInteger reqLoopIn, reqLoopOut;
    for (auto* n : mainGraph.getNodes()) {
        bool isGlobal = RigBlockComponent::isNodeGlobalRig (n);
        int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
        if (!isGlobal && ownerP >= 0 && ownerP != matrixStore.currentPreset) continue;
        if (auto* fx = dynamic_cast<FxLoopProcessor*> (n->getProcessor())) {
            int r0 = fx->retCh0.load(), s0 = fx->sendCh0.load();
            if (r0 >= 0 && r0 < allIn.size())  reqLoopIn.setBit  (r0);
            if (s0 >= 0 && s0 < allOut.size()) reqLoopOut.setBit (s0);
            if (fx->isStereo) {
                int r1 = fx->retCh1.load(), s1 = fx->sendCh1.load();
                if (r1 >= 0 && r1 < allIn.size())  reqLoopIn.setBit  (r1);
                if (s1 >= 0 && s1 < allOut.size()) reqLoopOut.setBit (s1);
            }
        }
    }

    juce::BigInteger newAutoIn, newAutoOut;
    for (int i = 0; i < maxHwCh; ++i) {
        if (reqLoopIn[i]  && !userInMask[i])  newAutoIn.setBit (i);
        if (reqLoopOut[i] && !userOutMask[i]) newAutoOut.setBit (i);
    }
    juce::BigInteger desiredIn  = setup.inputChannels  | reqLoopIn;
    juce::BigInteger desiredOut = setup.outputChannels | reqLoopOut;

    double checkSr = (setup.sampleRate > 8000.0) ? setup.sampleRate : (dev ? dev->getCurrentSampleRate() : 48000.0);
    int minSafeBuf = (checkSr >= 176000.0) ? 256 : ((checkSr >= 88000.0) ? 128 : 64);
    int targetBuf  = setup.bufferSize;
    if (dev != nullptr && targetBuf > 0 && targetBuf < minSafeBuf) {
        for (int candidate : dev->getAvailableBufferSizes())
            if (candidate >= minSafeBuf) { targetBuf = candidate; break; }
    }

    if (desiredIn != setup.inputChannels || desiredOut != setup.outputChannels || (targetBuf > 0 && targetBuf != setup.bufferSize)) {
        autoOpenedLoopIn  = newAutoIn;
        autoOpenedLoopOut = newAutoOut;
        setup.inputChannels  = desiredIn;
        setup.outputChannels = desiredOut;
        if (targetBuf > 0) setup.bufferSize = targetBuf;
        deviceManager.setAudioDeviceSetup (setup, true);
        setup = deviceManager.getAudioDeviceSetup();
    } else {
        autoOpenedLoopIn  = newAutoIn;
        autoOpenedLoopOut = newAutoOut;
    }
    isSyncingAudioDevice = false;

    for (int i = 0; i < maxHwCh; ++i)
        if (setup.inputChannels[i] && !reqLoopIn[i])
            inNames.add (i < allIn.size() ? allIn[i] : ("In " + juce::String (i + 1)));
    for (int i = 0; i < maxHwCh; ++i)
        if (setup.outputChannels[i] && !reqLoopOut[i])
            outNames.add (i < allOut.size() ? allOut[i] : ("Out " + juce::String (i + 1)));
    if (inNames.isEmpty())  inNames.add (allIn.size()  > 0 ? allIn[0]  : "In 1");
    if (outNames.isEmpty()) outNames.add (allOut.size() > 0 ? allOut[0] : "Out 1");

    auto oldInMap  = waveEngine.mainInMap;
    auto oldOutMap = waveEngine.mainOutMap;

    waveEngine.mainInMap.clear();  for (int i = 0; i < maxHwCh; ++i) if (setup.inputChannels[i])  waveEngine.mainInMap.push_back (i);
    waveEngine.mainOutMap.clear(); for (int i = 0; i < maxHwCh; ++i) if (setup.outputChannels[i]) waveEngine.mainOutMap.push_back (i);

    auto remapPort = [](int oldPort, const std::vector<int>& prevMap, const std::vector<int>& nextMap) -> int {
        if (nextMap.empty()) return oldPort;
        if (oldPort >= 0 && oldPort < (int) prevMap.size()) {
            int hwCh = prevMap[(size_t) oldPort];
            auto it = std::find (nextMap.begin(), nextMap.end(), hwCh);
            if (it != nextMap.end())
                return (int) std::distance (nextMap.begin(), it);
            return juce::jlimit (0, (int) nextMap.size() - 1, oldPort);
        }
        return (int) nextMap.size() + (oldPort - (int) prevMap.size());
    };

    if (!oldInMap.empty() || !oldOutMap.empty()) {
        juce::uint32 inUid = 0, outUid = 0;
        for (auto* n : mainGraph.getNodes()) {
            if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor())) {
                if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode)  inUid = n->nodeID.uid;
                if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode) outUid = n->nodeID.uid;
            }
        }
        auto existingConns = mainGraph.getConnections();
        bool anyChanged = false;
        for (const auto& c : existingConns) {
            int newSrcCh = (inUid != 0 && c.source.nodeID.uid == inUid) ? remapPort (c.source.channelIndex, oldInMap, waveEngine.mainInMap) : c.source.channelIndex;
            int newDstCh = (outUid != 0 && c.destination.nodeID.uid == outUid) ? remapPort (c.destination.channelIndex, oldOutMap, waveEngine.mainOutMap) : c.destination.channelIndex;
            if (newSrcCh != c.source.channelIndex || newDstCh != c.destination.channelIndex) { anyChanged = true; break; }
        }
        if (anyChanged) {
            const juce::ScopedLock sl (mainGraph.getCallbackLock());
            mainGraph.setPlayConfigDetails (std::max (2, inNames.size()), std::max (2, outNames.size()),
                                            mainGraph.getSampleRate() > 0 ? mainGraph.getSampleRate() : 48000.0,
                                            mainGraph.getBlockSize() > 0 ? mainGraph.getBlockSize() : 512);
            for (const auto& c : existingConns) mainGraph.removeConnection (c);
            for (const auto& c : existingConns) {
                int newSrcCh = (inUid != 0 && c.source.nodeID.uid == inUid) ? remapPort (c.source.channelIndex, oldInMap, waveEngine.mainInMap) : c.source.channelIndex;
                int newDstCh = (outUid != 0 && c.destination.nodeID.uid == outUid) ? remapPort (c.destination.channelIndex, oldOutMap, waveEngine.mainOutMap) : c.destination.channelIndex;
                mainGraph.addConnection ({ { c.source.nodeID, newSrcCh }, { c.destination.nodeID, newDstCh } });
            }
            waveEngine.rebuildSchedule();
        }
        auto remapSceneVec = [&](std::vector<SceneConnectionState>& vec) {
            for (auto& scConn : vec) {
                if (inUid != 0 && scConn.srcUID == inUid)  scConn.srcCh = remapPort (scConn.srcCh, oldInMap, waveEngine.mainInMap);
                if (outUid != 0 && scConn.dstUID == outUid) scConn.dstCh = remapPort (scConn.dstCh, oldOutMap, waveEngine.mainOutMap);
            }
        };
        for (auto& pr : matrixStore.presets) {
            for (auto& sc : pr.scenes) remapSceneVec (sc.connections);
            if (pr.graphStateXml != nullptr)
                for (auto* cx : pr.graphStateXml->getChildIterator())
                    if (cx->hasTagName ("CONN")) {
                        if (inUid != 0 && (juce::uint32) cx->getIntAttribute ("src") == inUid)
                            cx->setAttribute ("srcCh", remapPort (cx->getIntAttribute ("srcCh"), oldInMap, waveEngine.mainInMap));
                        if (outUid != 0 && (juce::uint32) cx->getIntAttribute ("dst") == outUid)
                            cx->setAttribute ("dstCh", remapPort (cx->getIntAttribute ("dstCh"), oldOutMap, waveEngine.mainOutMap));
                    }
        }
        for (auto& pMap : tempLiveScenesByPreset)
            for (auto& kv : pMap) remapSceneVec (kv.second.connections);
    }

    double sr = (setup.sampleRate > 8000.0) ? setup.sampleRate : (dev ? dev->getCurrentSampleRate() : 48000.0);
    stageNet.localHardwareSampleRate.store (sr, std::memory_order_relaxed);

    waveEngine.netVirtualInCh0         = -1;
    waveEngine.netVirtualOutCh0        = -1;
    waveEngine.netVirtualActiveCount   = stageNet.sanitizeChannelsForTransport (stageNet.activeNetChannels.load (std::memory_order_relaxed),
                                                                                stageNet.activeTransportMode.load (std::memory_order_relaxed));
    waveEngine.slaveReturnInCh0        = -1;
    waveEngine.slaveReturnInTotalCount = 0;
    waveEngine.slaveReturnOutCh0       = -1;
    waveEngine.slaveReturnOutCount     = 0;

    if (stageNet.networkEnabled) {
        bool isMaster = stageNet.isMasterRole.load();
        int nActive   = waveEngine.netVirtualActiveCount;
        int busBlocks = (nActive > 8) ? nActive : 8;

        if (!isMaster)
            waveEngine.netVirtualInCh0 = inNames.size();
        for (int c = 1; c <= busBlocks; ++c) {
            if (isMaster) inNames.add ("Net In " + juce::String (c) + " (Slave Only)");
            else          inNames.add ("Net In " + juce::String (c) + (c <= nActive ? "" : " (Inactive)"));
        }

        if (isMaster) {
            int totalRet = 0;
            for (int s = 0; s < StageNetworkSyncEngine::maxReturnSlaves; ++s) {
                const auto& slot = stageNet.masterReturnSlots[(size_t) s];
                if (!slot.reservedForSession && (slot.slaveUUID == 0 || slot.numChannels <= 0)) continue;
                if (totalRet == 0) waveEngine.slaveReturnInCh0 = inNames.size();
                bool online = (slot.slaveUUID != 0);
                for (int c = 1; c <= 8; ++c) {
                    juce::String stateTag = !online ? " (Offline)" : (c <= slot.numChannels ? "" : " (Not used)");
                    inNames.add ("[" + slot.slaveName + "] In " + juce::String (c) + stateTag);
                }
                totalRet += 8;
            }
            waveEngine.slaveReturnInTotalCount = totalRet;
        }

        if (isMaster)
            waveEngine.netVirtualOutCh0 = outNames.size();
        for (int c = 1; c <= busBlocks; ++c) {
            if (!isMaster) outNames.add ("Net Out " + juce::String (c) + " (Master Only)");
            else           outNames.add ("Net Out " + juce::String (c) + (c <= nActive ? "" : " (Inactive)"));
        }

        if (!isMaster) {
            int retGrant = stageNet.slaveGrantedReturnChannels.load (std::memory_order_relaxed);
            int retRes   = std::max (retGrant, stageNet.slaveReservedReturnChannels.load (std::memory_order_relaxed));
            if (retRes > 0) {
                waveEngine.slaveReturnOutCh0   = outNames.size();
                waveEngine.slaveReturnOutCount = retGrant;
                bool syncedNow = stageNet.isSyncedToMaster.load (std::memory_order_relaxed);
                for (int c = 1; c <= 8; ++c) {
                    juce::String tag = !syncedNow ? " (Offline)" : (c <= retGrant ? " (To Master)" : " (Not used)");
                    outNames.add ("Return Out " + juce::String (c) + tag);
                }
            }
        }
    }

    int bs    = (setup.bufferSize > 0)      ? setup.bufferSize : (dev ? dev->getCurrentBufferSizeSamples() : 512);
    waveEngine.setPlayConfigDetails (std::max (inNames.size(), allIn.size()), std::max (outNames.size(), allOut.size()), sr, bs);
    {
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        bool graphConfigChanged = (mainGraph.getTotalNumInputChannels() != inNames.size()
                                || mainGraph.getTotalNumOutputChannels() != outNames.size()
                                || std::abs (mainGraph.getSampleRate() - sr) > 1.0
                                || mainGraph.getBlockSize() != bs);
        if (graphConfigChanged) {
            mainGraph.setPlayConfigDetails (inNames.size(), outNames.size(), sr, bs);
            for (auto* n : mainGraph.getNodes())
                if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor())) {
                    bool isOutNode = (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode);
                    auto layout = io->getBusesLayout();
                    if (isOutNode && !layout.inputBuses.isEmpty())
                        layout.inputBuses.getReference (0) = juce::AudioChannelSet::discreteChannels (outNames.size());
                    else if (!isOutNode && !layout.outputBuses.isEmpty())
                        layout.outputBuses.getReference (0) = juce::AudioChannelSet::discreteChannels (inNames.size());
                    io->setBusesLayout (layout);
                    io->setPlayConfigDetails (isOutNode ? outNames.size() : 0, isOutNode ? 0 : inNames.size(), sr, bs);
                }
            mainGraph.prepareToPlay (sr, bs);
        }
    }

    bool isFamc = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC);
    if (isFamc && famcMidiInId.isNotEmpty() && !deviceManager.isMidiInputDeviceEnabled (famcMidiInId))
        deviceManager.setMidiInputDeviceEnabled (famcMidiInId, true);
    midiMerger.setOutputs (enabledMidiOutIds, famcMidiOutId, isFamc);

    graphCanvas.activeInputNames    = inNames;
    graphCanvas.activeOutputNames   = outNames;
    graphCanvas.hasBandReturnSlots  = stageNet.hasInactiveReservedReturnSlots();
    graphCanvas.hasSlaveReturnSlots = (!stageNet.isMasterRole.load() && stageNet.hasInactiveSlaveReturnReservation());
    graphCanvas.rebuildBlocks();
    attachProcessorListeners();
    for (auto* n : mainGraph.getNodes())
        if (auto* fx = dynamic_cast<FxLoopProcessor*> (n->getProcessor())) {
            fx->availInNames  = allIn.isEmpty()  ? inNames  : allIn;
            fx->availOutNames = allOut.isEmpty() ? outNames : allOut;
        }
    refreshMatrixMixerConnectionsInfo();
    waveEngine.rebuildSchedule();
}

void MainComponent::refreshMatrixMixerConnectionsInfo()
{
    const auto& inNames  = graphCanvas.activeInputNames;
    const auto& outNames = graphCanvas.activeOutputNames;
    auto allConns = mainGraph.getConnections();

    for (auto* n : mainGraph.getNodes()) {
        if (auto* mmx = dynamic_cast<MatrixMixerProcessor*> (n->getProcessor())) {
            int chPerStrip = mmx->getChannelsPerStrip();
            int maxS = mmx->getMaxStrips();
            for (int i = 0; i < maxS; ++i) {
                int ch0 = i * chPerStrip;
                juce::String foundIn = (mmx->isStereo ? "St In " : "In ") + juce::String (i + 1);
                juce::uint32 foundInCol = 0;
                for (const auto& c : allConns) {
                    if (c.destination.nodeID == n->nodeID && c.destination.channelIndex == ch0) {
                        if (auto* srcNode = mainGraph.getNodeForId (c.source.nodeID)) {
                            if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (srcNode->getProcessor()) != nullptr)
                                foundIn = juce::isPositiveAndBelow (c.source.channelIndex, inNames.size()) ? inNames[c.source.channelIndex] : foundIn;
                            else {
                                foundIn = srcNode->getProcessor()->getName() + (mmx->isStereo ? "" : (" [" + juce::String (c.source.channelIndex + 1) + "]"));
                                foundInCol = RigBlockComponent::getBlockAccentColour (srcNode).getARGB();
                            }
                        }
                        break;
                    }
                }
                mmx->resolvedInputNames.set (i, foundIn);
                mmx->resolvedInputColours[(size_t) i] = foundInCol;

                juce::String foundOut = (mmx->isStereo ? "St Out " : "Out ") + juce::String (i + 1);
                juce::uint32 foundOutCol = 0;
                for (const auto& c : allConns) {
                    if (c.source.nodeID == n->nodeID && c.source.channelIndex == ch0) {
                        if (auto* dstNode = mainGraph.getNodeForId (c.destination.nodeID)) {
                            if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (dstNode->getProcessor()) != nullptr)
                                foundOut = juce::isPositiveAndBelow (c.destination.channelIndex, outNames.size()) ? outNames[c.destination.channelIndex] : foundOut;
                            else {
                                foundOut = dstNode->getProcessor()->getName() + (mmx->isStereo ? "" : (" [" + juce::String (c.destination.channelIndex + 1) + "]"));
                                foundOutCol = RigBlockComponent::getBlockAccentColour (dstNode).getARGB();
                            }
                        }
                        break;
                    }
                }
                mmx->resolvedOutputNames.set (i, foundOut);
                mmx->resolvedOutputColours[(size_t) i] = foundOutCol;
            }
        }
    }
}

void MainComponent::attachProcessorListeners()
{
    for (auto* n : mainGraph.getNodes()) {
        n->getProcessor()->removeListener (this);
        n->getProcessor()->addListener (this);
        if (auto* md = dynamic_cast<MidiMessageProcessor*> (n->getProcessor()))
            md->onSendList = [this](const std::vector<MidiEventItem>& list) {
                for (const auto& it : list) midiMerger.sendMessage (it.toJuceMessage());
            };
        if (auto* fx = dynamic_cast<FxLoopProcessor*> (n->getProcessor()))
            fx->onPortsChanged = [this]() { pendingAudioSyncTicks = 2; };
        if (auto* ck = dynamic_cast<ClickProcessor*> (n->getProcessor()))
            ck->tempoPtr = &waveEngine.tempoEngine;
        if (auto* bt = dynamic_cast<BackingTrackProcessor*> (n->getProcessor())) {
            bt->tempoPtr = &waveEngine.tempoEngine;
            bt->sectionSyncPtr = &waveEngine.sectionSyncBus;
        }
        if (auto* lp = dynamic_cast<Looper6Processor*> (n->getProcessor())) {
            lp->tempoPtr = &waveEngine.tempoEngine;
            lp->sectionSyncPtr = &waveEngine.sectionSyncBus;
            lp->setReservedSystemChannel (midiBridge.systemChannel);
            auto nodeId = n->nodeID;
            lp->onOutputModeChanged = [this, nodeId]() {
                juce::MessageManager::callAsync ([this, nodeId]() {
                    if (auto* liveNode = mainGraph.getNodeForId (nodeId))
                        if (auto* liveLp = dynamic_cast<Looper6Processor*> (liveNode->getProcessor())) {
                            if (!liveLp->multiOutMode.load (std::memory_order_relaxed)) {
                                const juce::ScopedLock sl (mainGraph.getCallbackLock());
                                for (const auto& c : mainGraph.getConnections())
                                    if (c.source.nodeID == nodeId && c.source.channelIndex >= 2)
                                        mainGraph.removeConnection (c);
                            }
                            waveEngine.rebuildSchedule();
                        }
                    graphCanvas.rebuildBlocks();
                    markDirty();
                });
            };
        }
        if (auto* mmx = dynamic_cast<MatrixMixerProcessor*> (n->getProcessor())) {
            auto nodeId = n->nodeID;
            mmx->onPortsCountChanged = [this, nodeId]() {
                juce::MessageManager::callAsync ([this, nodeId]() {
                    if (auto* liveNode = mainGraph.getNodeForId (nodeId))
                        if (auto* liveMmx = dynamic_cast<MatrixMixerProcessor*> (liveNode->getProcessor())) {
                            int maxIn  = liveMmx->getTotalPhysicalInputs();
                            int maxOut = liveMmx->getTotalPhysicalOutputs();
                            const juce::ScopedLock sl (mainGraph.getCallbackLock());
                            for (const auto& c : mainGraph.getConnections())
                                if ((c.destination.nodeID == nodeId && c.destination.channelIndex >= maxIn)
                                    || (c.source.nodeID == nodeId && c.source.channelIndex >= maxOut))
                                    mainGraph.removeConnection (c);
                            waveEngine.rebuildSchedule();
                        }
                    graphCanvas.rebuildBlocks();
                    markDirty();
                });
            };
        }
    }
}

void MainComponent::audioProcessorParameterChangeGestureBegin (juce::AudioProcessor* proc, int paramIndex)
{
    for (auto* n : mainGraph.getNodes())
        if (n->getProcessor() == proc) {
            lastTouchedNodeUID = n->nodeID.uid;
            lastTouchedParamIdx = paramIndex;
            auto targetId = n->nodeID;
            auto& params = proc->getParameters();
            juce::String pName = (paramIndex >= 0 && paramIndex < params.size()) ? params[paramIndex]->getName (32) : juce::String();
            juce::MessageManager::callAsync ([this, targetId, pName]() {
                for (auto* w : openWindows) if (w->ownerNodeID == targetId) w->setActiveParamLabel (pName);
            });
            break;
        }
}

void MainComponent::audioProcessorParameterChanged (juce::AudioProcessor* proc, int paramIndex, float newValue)
{
    if (auto* mm = juce::MessageManager::getInstanceWithoutCreating()) {
        if (!mm->isThisTheMessageThread()) {
            juce::MessageManager::callAsync ([this, proc, paramIndex, newValue]() {
                for (auto* n : mainGraph.getNodes())
                    if (n->getProcessor() == proc) {
                        audioProcessorParameterChanged (proc, paramIndex, newValue);
                        break;
                    }
            });
            return;
        }
    }
    bool isBoundModifier = isApplyingMidiModifier;
    if (!isBoundModifier) {
        for (auto* n : mainGraph.getNodes())
            if (n->getProcessor() == proc) {
                for (const auto& mod : matrixStore.activePreset().modifiers)
                    if (mod.nodeUID == n->nodeID.uid && mod.paramIndex == paramIndex)
                        { isBoundModifier = true; break; }
                break;
            }
    }
    if (!isBoundModifier && juce::Time::currentTimeMillis() > ignoreParamDirtyUntilMs)
        markDirty();
    for (auto* n : mainGraph.getNodes())
        if (n->getProcessor() == proc) {
            auto uid = n->nodeID.uid;
            if (!isApplyingMidiModifier && midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
                for (const auto& mod : matrixStore.activePreset().modifiers)
                    if (mod.nodeUID == uid && mod.paramIndex == paramIndex && mod.famcBlockId > 0) {
                        int sharedBlk = mod.famcBlockId;
                        int sharedXY  = mod.famcXY;
                        auto& ps = proc->getParameters();
                        float v = (paramIndex >= 0 && paramIndex < ps.size()) ? ps[paramIndex]->getValue() : 0.0f;
                        bool isOn = (mod.maxVal >= mod.minVal)
                                        ? (v >= (mod.minVal + mod.maxVal) * 0.5f)
                                        : (v <= (mod.minVal + mod.maxVal) * 0.5f);
                        juce::MessageManager::callAsync ([this, uid, sharedBlk, sharedXY, isOn]() {
                            isApplyingMidiModifier = true;
                            for (const auto& otherMod : matrixStore.activePreset().modifiers)
                                if (otherMod.famcBlockId == sharedBlk && otherMod.famcXY == sharedXY && otherMod.nodeUID != uid)
                                    if (auto* otherNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (otherMod.nodeUID))) {
                                        auto& ops = otherNode->getProcessor()->getParameters();
                                        if (otherMod.paramIndex >= 0 && otherMod.paramIndex < ops.size())
                                            ops[otherMod.paramIndex]->setValueNotifyingHost (isOn ? otherMod.maxVal : otherMod.minVal);
                                    }
                            for (auto* blkNode : mainGraph.getNodes())
                                if ((int) blkNode->properties.getWithDefault ("famcBlockId", 0) == sharedBlk
                                    && (int) blkNode->properties.getWithDefault ("famcXY", 0) == sharedXY)
                                    setNodeBypassedWithGroups (blkNode, !isOn, true);
                            isApplyingMidiModifier = false;
                            pushFullFamcSyncNow();
                        });
                        break;
                    }
            }
            break;
        }
}


void MainComponent::clearPresetPluginPool()
{
    std::vector<juce::AudioProcessorGraph::NodeID> pooledToRemove;
    for (auto* n : mainGraph.getNodes())
        if ((int) n->properties.getWithDefault ("ownerPreset", -1) >= 0)
            pooledToRemove.push_back (n->nodeID);
    liveView.clearEmbeddedLooper();
    {
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        for (auto id : pooledToRemove) mainGraph.removeNode (id);
    }
    for (auto& g : tempLivePresetGraphs)
        g.reset();
    for (auto& pMap : tempLiveScenesByPreset)
        pMap.clear();
    lastAppliedPluginState.clear();
}

/**
 * @brief Sequentially instantiates all local VST3/AU modules referenced across the 128 configured
 *        presets at Rig load time (driving SplashOverlay without blocking UI painting).
 *        Each pooled node receives a unique physical UID (0x40000000u + ...) while keeping
 *        ownerPreset = p and logical pooledUid so stage preset switches run instantaneously.
 */
void MainComponent::prewarmAllConfiguredPresets (std::function<void()> onFinished)
{
    uint32_t gen = ++prewarmGeneration;
    clearPresetPluginPool();

    struct PrewarmTask
    {
        int presetIdx = 0;
        juce::String presetName;
        juce::String modName;
        std::unique_ptr<juce::XmlElement> nodeXml;
    };

    auto tasks = std::make_shared<std::vector<PrewarmTask>>();
    for (int p = 0; p < 128; ++p) {
        const auto& pr = matrixStore.presets[(size_t) p];
        if (!pr.isConfigured || pr.graphStateXml == nullptr) continue;
        for (auto* nx : pr.graphStateXml->getChildIterator()) {
            if (!nx->hasTagName ("NODE")) continue;
            int uid = nx->getIntAttribute ("uid");
            bool isXmlSp = nx->getBoolAttribute ("spillover", false) || nx->getBoolAttribute ("globalOnly", false);
            int gId = nx->getIntAttribute ("globalSpilloverId", isXmlSp ? uid : 0);
            bool isInternalIn  = (nx->getFirstChildElement() != nullptr && nx->getFirstChildElement()->getStringAttribute ("name") == "Audio Input");
            bool isInternalOut = (nx->getFirstChildElement() != nullptr && nx->getFirstChildElement()->getStringAttribute ("name") == "Audio Output");
            if (nx->hasAttribute ("io") || isInternalIn || isInternalOut || gId > 0) continue;

            juce::String mName = nx->getStringAttribute ("type", "Plugin");
            if (auto* dXml = nx->getFirstChildElement())
                if (dXml->getStringAttribute ("name").isNotEmpty())
                    mName = dXml->getStringAttribute ("name");
            tasks->push_back ({ p, pr.name, mName, std::make_unique<juce::XmlElement> (*nx) });
        }
    }

    if (tasks->empty()) {
        splashOverlay.reset();
        if (onFinished) onFinished();
        return;
    }

    splashOverlay = std::make_unique<SplashOverlay>();
    splashOverlay->setBounds (getLocalBounds());
    addAndMakeVisible (splashOverlay.get());
    splashOverlay->toFront (false);
    splashOverlay->setProgress (0.02, "Preparing " + juce::String ((int) tasks->size()) + " rig modules...");

    auto stepLoader = std::make_shared<std::function<void (size_t)>>();
    *stepLoader = [this, gen, tasks, stepLoader, onFinished](size_t idx) {
        if (gen != prewarmGeneration) return;

        if (idx >= tasks->size()) {
            if (splashOverlay != nullptr)
                splashOverlay->setProgress (1.0, "Ready!");
            juce::Timer::callAfterDelay (60, [this, gen, onFinished]() {
                if (gen != prewarmGeneration) return;
                splashOverlay.reset();
                if (onFinished) onFinished();
            });
            return;
        }

        const auto& t = (*tasks)[idx];
        double pct = (double) (idx + 1) / (double) tasks->size();
        if (splashOverlay != nullptr)
            splashOverlay->setProgress (pct, "[" + t.presetName + "]  Loading " + t.modName + " (" + juce::String ((int) idx + 1) + "/" + juce::String ((int) tasks->size()) + ")...");

        juce::Timer::callAfterDelay (8, [this, gen, tasks, idx, stepLoader]() {
            if (gen != prewarmGeneration) return;
            const auto& task = (*tasks)[idx];
            const auto* nx = task.nodeXml.get();
            int p = task.presetIdx;
            int uid = nx->getIntAttribute ("uid");
            double sr = (mainGraph.getSampleRate() > 8000.0) ? mainGraph.getSampleRate() : 48000.0;
            int bs    = (mainGraph.getBlockSize() > 0) ? mainGraph.getBlockSize() : 512;

            std::unique_ptr<juce::AudioProcessor> proc;
            auto typeStr = nx->getStringAttribute ("type");
            if (typeStr == "MIXER")         proc = std::make_unique<ParallelMixProcessor> (nx->getBoolAttribute ("stereo", true));
            else if (typeStr == "MIDIMSG")  proc = std::make_unique<MidiMessageProcessor>();
            else if (typeStr == "FXLOOP")   proc = std::make_unique<FxLoopProcessor> (nx->getBoolAttribute ("stereo", true));
            else if (typeStr == "FEEDBACK")      proc = std::make_unique<FeedbackProcessor> (nx->getBoolAttribute ("stereo", true));
            else if (typeStr == "ULTRAFEEDBACK") proc = std::make_unique<UltraFeedbackProcessor> (nx->getBoolAttribute ("stereo", true));
            else if (typeStr == "GATE")          proc = std::make_unique<NoiseGateProcessor> (nx->getBoolAttribute ("stereo", true));
            else if (typeStr == "EQ9")         proc = std::make_unique<ParametricEq9Processor> (nx->getBoolAttribute ("stereo", true));
            else if (typeStr == "ABBOX")       proc = std::make_unique<ABBoxProcessor> (nx->getBoolAttribute ("stereo", true), nx->getBoolAttribute ("reverse", false));
            else if (typeStr == "PANBOX")      proc = std::make_unique<PanBoxProcessor>();
            else if (typeStr == "MATRIXMIXER") proc = std::make_unique<MatrixMixerProcessor> (nx->getBoolAttribute ("stereo", false), nx->getBoolAttribute ("reverse", false));
            else if (auto* dXml = nx->getFirstChildElement()) {
                juce::PluginDescription desc;
                if (desc.loadFromXml (*dXml)) {
                    juce::String err;
                    proc = formatManager.createPluginInstance (desc, sr, bs, err);
                    if (proc == nullptr) {
                        const juce::PluginDescription* bestMatch = nullptr;
                        for (const auto& candidate : knownPlugins.getTypes()) {
                            if (candidate.name.equalsIgnoreCase (desc.name)) {
                                bestMatch = &candidate;
                                if (candidate.pluginFormatName == "VST3") break;
                            }
                        }
                        if (bestMatch != nullptr)
                            proc = formatManager.createPluginInstance (*bestMatch, sr, bs, err);
                    }
                }
            }

            if (proc != nullptr) {
                juce::MemoryBlock mb;
                if (mb.fromBase64Encoding (nx->getStringAttribute ("state")) && mb.getSize() > 0)
                    proc->setStateInformation (mb.getData(), (int) mb.getSize());
                proc->setPlayHead (&waveEngine.tempoEngine);
                proc->setRateAndBufferSizeDetails (sr, bs);
                proc->prepareToPlay (sr, bs);
                const juce::ScopedLock sl (mainGraph.getCallbackLock());
                juce::uint32 poolGraphUid = 0x40000000u + (juce::uint32) (p * 256 + (uid & 0xFF));
                while (mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (poolGraphUid)) != nullptr)
                    ++poolGraphUid;
                if (auto n = mainGraph.addNode (std::move (proc), juce::AudioProcessorGraph::NodeID (poolGraphUid))) {
                    n->properties.set ("ownerPreset", p);
                    n->properties.set ("pooledUid", uid);
                }
            }

            (*stepLoader) (idx + 1);
        });
    };

    juce::Timer::callAfterDelay (15, [stepLoader]() { (*stepLoader) (0); });
}

void MainComponent::ensurePermanentRigIoNodes()
{
    juce::AudioProcessorGraph::Node::Ptr inNode = nullptr, outNode = nullptr;
    for (auto* n : mainGraph.getNodes()) {
        if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor())) {
            if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode)  inNode = n;
            if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode) outNode = n;
        }
    }
    if (inNode == nullptr) {
        inNode = mainGraph.addNode (std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor> (juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode), juce::AudioProcessorGraph::NodeID (100));
        inNode->properties.set ("x", 40); inNode->properties.set ("y", 240);
    }
    if (outNode == nullptr) {
        outNode = mainGraph.addNode (std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor> (juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode), juce::AudioProcessorGraph::NodeID (101));
        outNode->properties.set ("x", 940); outNode->properties.set ("y", 240);
    }
}

void MainComponent::initDefaultGraph()
{
    std::vector<juce::AudioProcessorGraph::NodeID> localToRemove;
    int globalSlotIdx = 0;
    for (auto* n : mainGraph.getNodes()) {
        n->getProcessor()->removeListener (this);
        bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr);
        if (isIO) continue;
        if ((int) n->properties.getWithDefault ("globalSpilloverId", 0) <= 0)
            localToRemove.push_back (n->nodeID);
        else {
            n->properties.set ("spillBypassed", true);
            n->setBypassed (false);
            n->properties.set ("x", 480 + globalSlotIdx * 195);
            n->properties.set ("y", 60);
            ++globalSlotIdx;
        }
    }
    liveView.clearEmbeddedLooper();
    {
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        for (const auto& c : mainGraph.getConnections()) mainGraph.removeConnection (c);
        for (auto id : localToRemove) mainGraph.removeNode (id);
        ensurePermanentRigIoNodes();
        juce::AudioProcessorGraph::NodeID inId, outId;
        for (auto* n : mainGraph.getNodes()) {
            if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor())) {
                if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode)  { inId = n->nodeID;  n->properties.set ("x", 40);  n->properties.set ("y", 240); }
                if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode) { outId = n->nodeID; n->properties.set ("x", 940); n->properties.set ("y", 240); }
            }
        }
        if (inId.uid != 0 && outId.uid != 0)
            mainGraph.addConnection ({ { inId, 0 }, { outId, 0 } });
        waveEngine.rebuildSchedule();
    }
    syncAudioChannelsFromDevice();
    savePresetToMemory (matrixStore.currentPreset);
}
/**
 * @brief Recycles an already-loaded third-party plugin parked in the retired pool (ownerPreset = -999)
 *        matching desc, restoring its captured factory state without reloading the DLL/Component.
 * @return true if a pooled instance was revived and placed at pos; false to instantiate fresh.
 */
static bool tryRecycleRetiredPlugin (juce::AudioProcessorGraph& graph, ParallelWaveProcessor& engine,
                                     const juce::PluginDescription& desc, juce::Point<int> pos,
                                     int presetIdx, juce::uint32 newLogicalUid, bool startBypassed,
                                     std::set<juce::uint32>& newlyAddedSet,
                                     const std::map<juce::String, juce::MemoryBlock>& factoryStates)
{
    for (auto* n : graph.getNodes()) {
        if ((int) n->properties.getWithDefault ("ownerPreset", -1) != -999) continue;
        if (auto* inst = dynamic_cast<juce::AudioPluginInstance*> (n->getProcessor())) {
            if (inst->getPluginDescription().isDuplicateOf (desc)) {
                const juce::ScopedLock sl (graph.getCallbackLock());
                n->setBypassed (startBypassed);
                n->properties.set ("x", pos.x);
                n->properties.set ("y", pos.y);
                n->properties.set ("ownerPreset", presetIdx);
                n->properties.set ("pooledUid", (int) newLogicalUid);
                n->properties.set ("bypassCC", -1);
                n->properties.set ("famcBlockId", 0);
                n->properties.set ("famcXY", 0);
                n->properties.set ("color", "ff4ea8de");
                auto it = factoryStates.find (desc.fileOrIdentifier);
                if (it != factoryStates.end() && it->second.getSize() > 0) {
                    inst->setStateInformation (it->second.getData(), (int) it->second.getSize());
                } else {
                    if (inst->getNumPrograms() > 1)
                        inst->setCurrentProgram (0);
                    for (auto* p : inst->getParameters())
                        p->setValueNotifyingHost (p->getDefaultValue());
                }
                newlyAddedSet.insert (n->nodeID.uid);
                engine.rebuildSchedule();
                return true;
            }
        }
    }
    return false;
}

void MainComponent::showAddPluginMenu (juce::Point<int> pos)
{
    juce::PopupMenu m, rigMatrixSub;
    rigMatrixSub.addItem (1,  "Mono Parallel Mixer");
    rigMatrixSub.addItem (2,  "Stereo Parallel Mixer");
    rigMatrixSub.addItem (6,  "Mono Feedback Loop (Send / Return)");
    rigMatrixSub.addItem (7,  "Stereo Feedback Loop (Send / Return)");
    rigMatrixSub.addItem (12, "Mono UltraFeedback Loop (Infinite / Ceiling)");
    rigMatrixSub.addItem (13, "Stereo UltraFeedback Loop (Infinite / Ceiling)");
    rigMatrixSub.addItem (8,  "Mono Noise Gate (Sidechain)");
    rigMatrixSub.addItem (9,  "Stereo Noise Gate (Sidechain)");
    rigMatrixSub.addItem (10, "Mono 9-Band Parametric EQ + Gain");
    rigMatrixSub.addItem (11, "Stereo 9-Band Parametric EQ + Gain");
    rigMatrixSub.addItem (14, "Mono A/B Box (Splitter / Selector)");
    rigMatrixSub.addItem (15, "Stereo A/B Box (Splitter / Selector)");
    rigMatrixSub.addItem (20, "PanBox (Mono -> Stereo Panner)");
    rigMatrixSub.addItem (18, "Mono Matrix Mixer (1..32 In / Out)");
    rigMatrixSub.addItem (19, "Stereo Matrix Mixer (1..32 Stereo In / Out)");
    bool hasRigClick = false, hasRigBacking = false;
    for (auto* n : mainGraph.getNodes()) {
        if (dynamic_cast<ClickProcessor*> (n->getProcessor()) != nullptr) hasRigClick = true;
        if (dynamic_cast<BackingTrackProcessor*> (n->getProcessor()) != nullptr) hasRigBacking = true;
    }

    rigMatrixSub.addItem (3,  "Mono FX Loop (Hardware Send/Return)");
    rigMatrixSub.addItem (4,  "Stereo FX Loop (Hardware Send/Return)");
    rigMatrixSub.addItem (5,  "MIDI Message Block (ON / OFF Lists)");
    rigMatrixSub.addItem (16, hasRigClick ? "Click (Metronome Mono - Already in Rig)" : "Click (Metronome Mono - Global Rig)", !hasRigClick);
    rigMatrixSub.addItem (17, hasRigBacking ? "Backing Track (Stereo - Already in Rig)" : "Backing Track (Stereo - Global Rig)", !hasRigBacking);
    rigMatrixSub.addItem (21, "LOOPER6 (6-Track A/B/C/D Looper)");

    juce::PopupMenu doudSub;
    doudSub.addSubMenu ("RigMatrix", rigMatrixSub);

    auto pluginTypes = knownPlugins.getTypes();
    std::map<juce::String, juce::PopupMenu> byManufacturer;
    bool hasDoudPlugins = false;
    for (int i = 0; i < pluginTypes.size(); ++i) {
        auto mfg = pluginTypes[i].manufacturerName.isNotEmpty() ? pluginTypes[i].manufacturerName : "Other";
        juce::String itemLabel = pluginTypes[i].name + " (" + pluginTypes[i].pluginFormatName + ")";
        if (mfg.equalsIgnoreCase ("Doud")) {
            if (!hasDoudPlugins) {
                doudSub.addSeparator();
                hasDoudPlugins = true;
            }
            doudSub.addItem (100 + i, itemLabel);
        } else {
            byManufacturer[mfg].addItem (100 + i, itemLabel);
        }
    }
    m.addSubMenu ("Doud", doudSub);
    m.addSeparator();
    for (auto& kv : byManufacturer)
        m.addSubMenu (kv.first, kv.second);

    m.showMenuAsync (juce::PopupMenu::Options(), [this, pos, pluginTypes](int res) {
        if (res <= 0) return;
        pushUndoSnapshot();
        auto addAndSchedule = [&](std::unique_ptr<juce::AudioProcessor> proc) {
            const juce::ScopedLock sl (mainGraph.getCallbackLock());
            auto newUid = allocateNextLocalNodeUID();
            auto n = mainGraph.addNode (std::move (proc), juce::AudioProcessorGraph::NodeID (newUid));
            if (n != nullptr) {
                n->properties.set ("x", pos.x);
                n->properties.set ("y", pos.y);
                n->properties.set ("ownerPreset", matrixStore.currentPreset);
                n->properties.set ("pooledUid", (int) newUid);
                graphCanvas.newlyAddedUnwiredUIDs.insert (n->nodeID.uid);
            }

            waveEngine.rebuildSchedule();
        };
        if (res == 1 || res == 2) {
            addAndSchedule (std::make_unique<ParallelMixProcessor> (res == 2));
            graphCanvas.rebuildBlocks();
        } else if (res == 3 || res == 4) {
            auto fx = std::make_unique<FxLoopProcessor> (res == 4);
            auto* dev = deviceManager.getCurrentAudioDevice();
            fx->availInNames  = (dev && !dev->getInputChannelNames().isEmpty())  ? dev->getInputChannelNames()  : graphCanvas.activeInputNames;
            fx->availOutNames = (dev && !dev->getOutputChannelNames().isEmpty()) ? dev->getOutputChannelNames() : graphCanvas.activeOutputNames;
            addAndSchedule (std::move (fx));
            syncAudioChannelsFromDevice();
        } else if (res == 5) {
            addAndSchedule (std::make_unique<MidiMessageProcessor>());
            attachProcessorListeners(); graphCanvas.rebuildBlocks();
        } else if (res == 6 || res == 7) {
            addAndSchedule (std::make_unique<FeedbackProcessor> (res == 7));
            graphCanvas.rebuildBlocks();
        } else if (res == 12 || res == 13) {
            addAndSchedule (std::make_unique<UltraFeedbackProcessor> (res == 13));
            attachProcessorListeners(); graphCanvas.rebuildBlocks();
        } else if (res == 8 || res == 9) {
            addAndSchedule (std::make_unique<NoiseGateProcessor> (res == 9));
            graphCanvas.rebuildBlocks();
        } else if (res == 10 || res == 11) {
            addAndSchedule (std::make_unique<ParametricEq9Processor> (res == 11));
            graphCanvas.rebuildBlocks();
        } else if (res == 14 || res == 15) {
            addAndSchedule (std::make_unique<ABBoxProcessor> (res == 15));
            graphCanvas.rebuildBlocks();
        } else if (res == 20) {
            addAndSchedule (std::make_unique<PanBoxProcessor>());
            graphCanvas.rebuildBlocks();
        } else if (res == 18 || res == 19) {
            addAndSchedule (std::make_unique<MatrixMixerProcessor> (res == 19));
            attachProcessorListeners(); graphCanvas.rebuildBlocks();
        } else if (res == 16) {
            auto ck = std::make_unique<ClickProcessor>();
            ck->tempoPtr = &waveEngine.tempoEngine;
            juce::AudioProcessorGraph::Node::Ptr addedClick;
            {
                const juce::ScopedLock sl (mainGraph.getCallbackLock());
                auto newUid = allocateNextLocalNodeUID();
                addedClick = mainGraph.addNode (std::move (ck), juce::AudioProcessorGraph::NodeID (newUid));
                if (addedClick != nullptr) {
                    addedClick->properties.set ("x", pos.x);
                    addedClick->properties.set ("y", pos.y);
                    addedClick->properties.set ("globalOnly", true);
                    graphCanvas.newlyAddedUnwiredUIDs.insert (addedClick->nodeID.uid);
                }
            }
            if (addedClick != nullptr)
                toggleGlobalRigMode (addedClick, false);
    } else if (res == 17) {
        auto bt = std::make_unique<BackingTrackProcessor>();
        bt->tempoPtr = &waveEngine.tempoEngine;
        bt->sectionSyncPtr = &waveEngine.sectionSyncBus;
        juce::AudioProcessorGraph::Node::Ptr addedBt;
        {
            const juce::ScopedLock sl (mainGraph.getCallbackLock());
            auto newUid = allocateNextLocalNodeUID();
            addedBt = mainGraph.addNode (std::move (bt), juce::AudioProcessorGraph::NodeID (newUid));
            if (addedBt != nullptr) {
                addedBt->properties.set ("x", pos.x);
                addedBt->properties.set ("y", pos.y);
                addedBt->properties.set ("globalOnly", true);
                graphCanvas.newlyAddedUnwiredUIDs.insert (addedBt->nodeID.uid);
            }
        }
        if (addedBt != nullptr)
            toggleGlobalRigMode (addedBt, false);
        } else if (res == 21) {
            auto lp = std::make_unique<Looper6Processor>();
            lp->tempoPtr = &waveEngine.tempoEngine;
            lp->sectionSyncPtr = &waveEngine.sectionSyncBus;
            lp->setReservedSystemChannel (midiBridge.systemChannel);
            addAndSchedule (std::move (lp));
            attachProcessorListeners();
            graphCanvas.rebuildBlocks();
        } else if (res >= 100 && (res - 100) < pluginTypes.size()) {
            const auto& chosenDesc = pluginTypes[res - 100];
            if (tryRecycleRetiredPlugin (mainGraph, waveEngine, chosenDesc, pos, matrixStore.currentPreset, allocateNextLocalNodeUID(), false, graphCanvas.newlyAddedUnwiredUIDs, factoryPluginStates)) {
                attachProcessorListeners(); graphCanvas.rebuildBlocks(); return;
            }
            formatManager.createPluginInstanceAsync (chosenDesc, mainGraph.getSampleRate(), mainGraph.getBlockSize(), [this, pos](std::unique_ptr<juce::AudioPluginInstance> inst, const juce::String&) {
                if (inst != nullptr) {
                    double sr = (mainGraph.getSampleRate() > 8000.0) ? mainGraph.getSampleRate() : 48000.0;
                    int bs    = (mainGraph.getBlockSize() > 0) ? mainGraph.getBlockSize() : 512;
                    inst->setPlayHead (&waveEngine.tempoEngine);
                    inst->setRateAndBufferSizeDetails (sr, bs);
                    inst->prepareToPlay (sr, bs);
                    if (factoryPluginStates.count (inst->getPluginDescription().fileOrIdentifier) == 0) {
                        juce::MemoryBlock fMb;
                        inst->getStateInformation (fMb);
                        if (fMb.getSize() > 0)
                            factoryPluginStates[inst->getPluginDescription().fileOrIdentifier] = std::move (fMb);
                    }
                    auto newUid = allocateNextLocalNodeUID();
                    {
                        const juce::ScopedLock sl (mainGraph.getCallbackLock());
                        auto n = mainGraph.addNode (std::move (inst), juce::AudioProcessorGraph::NodeID (newUid));
                        if (n != nullptr) {
                            n->properties.set ("x", pos.x);
                            n->properties.set ("y", pos.y);
                            n->properties.set ("ownerPreset", matrixStore.currentPreset);
                            n->properties.set ("pooledUid", (int) newUid);
                            graphCanvas.newlyAddedUnwiredUIDs.insert (n->nodeID.uid);
                        }
                        waveEngine.rebuildSchedule();
                    }
                    attachProcessorListeners(); graphCanvas.rebuildBlocks();
                }
            });
        }
    });
}
void MainComponent::addPluginByIdentifier (const juce::String& fileOrIdList, juce::Point<int> pos)
{
    auto ids = juce::StringArray::fromLines (fileOrIdList);
    ids.removeEmptyStrings();
    if (ids.isEmpty()) return;

    pushUndoSnapshot();
    int idx = 0;
    for (const auto& id : ids) {
        if (id.startsWith ("BUILTIN:")) {
            auto dropPos = pos + juce::Point<int> (idx * 35, idx * 45);
            ++idx;
            std::unique_ptr<juce::AudioProcessor> builtInProc;
            if (id == "BUILTIN:MIXER_MONO")        builtInProc = std::make_unique<ParallelMixProcessor> (false);
            else if (id == "BUILTIN:MIXER_STEREO") builtInProc = std::make_unique<ParallelMixProcessor> (true);
            else if (id == "BUILTIN:FB_MONO")      builtInProc = std::make_unique<FeedbackProcessor> (false);
            else if (id == "BUILTIN:FB_STEREO")    builtInProc = std::make_unique<FeedbackProcessor> (true);
            else if (id == "BUILTIN:UFB_MONO")     builtInProc = std::make_unique<UltraFeedbackProcessor> (false);
            else if (id == "BUILTIN:UFB_STEREO")   builtInProc = std::make_unique<UltraFeedbackProcessor> (true);
            else if (id == "BUILTIN:GATE_MONO")    builtInProc = std::make_unique<NoiseGateProcessor> (false);
            else if (id == "BUILTIN:GATE_STEREO")  builtInProc = std::make_unique<NoiseGateProcessor> (true);
            else if (id == "BUILTIN:EQ9_MONO")     builtInProc = std::make_unique<ParametricEq9Processor> (false);
            else if (id == "BUILTIN:EQ9_STEREO")   builtInProc = std::make_unique<ParametricEq9Processor> (true);
            else if (id == "BUILTIN:AB_MONO")      builtInProc = std::make_unique<ABBoxProcessor> (false);
            else if (id == "BUILTIN:AB_STEREO")    builtInProc = std::make_unique<ABBoxProcessor> (true);
            else if (id == "BUILTIN:PANBOX")       builtInProc = std::make_unique<PanBoxProcessor>();
            else if (id == "BUILTIN:MATRIXMIXER_MONO")   builtInProc = std::make_unique<MatrixMixerProcessor> (false);
            else if (id == "BUILTIN:MATRIXMIXER_STEREO") builtInProc = std::make_unique<MatrixMixerProcessor> (true);
            else if (id == "BUILTIN:MIDIMSG")      builtInProc = std::make_unique<MidiMessageProcessor>();
            else if (id == "BUILTIN:CLICK") {
                bool alreadyExists = false;
                for (auto* n : mainGraph.getNodes())
                    if (dynamic_cast<ClickProcessor*> (n->getProcessor()) != nullptr) { alreadyExists = true; break; }
                if (!alreadyExists) {
                    auto ck = std::make_unique<ClickProcessor>();
                    ck->tempoPtr = &waveEngine.tempoEngine;
                    juce::AudioProcessorGraph::Node::Ptr addedClick;
                    {
                        const juce::ScopedLock sl (mainGraph.getCallbackLock());
                        auto newUid = allocateNextLocalNodeUID();
                        addedClick = mainGraph.addNode (std::move (ck), juce::AudioProcessorGraph::NodeID (newUid));
                        if (addedClick != nullptr) {
                            addedClick->properties.set ("x", dropPos.x);
                            addedClick->properties.set ("y", dropPos.y);
                            addedClick->properties.set ("globalOnly", true);
                            graphCanvas.newlyAddedUnwiredUIDs.insert (addedClick->nodeID.uid);
                        }
                    }
                    if (addedClick != nullptr)
                        toggleGlobalRigMode (addedClick, false);
                }
                 continue;
            }
        else if (id == "BUILTIN:BACKINGTRACK") {
            bool alreadyExists = false;
            for (auto* n : mainGraph.getNodes())
                if (dynamic_cast<BackingTrackProcessor*> (n->getProcessor()) != nullptr) { alreadyExists = true; break; }
            if (!alreadyExists) {
                auto bt = std::make_unique<BackingTrackProcessor>();
                bt->tempoPtr = &waveEngine.tempoEngine;
                bt->sectionSyncPtr = &waveEngine.sectionSyncBus;
                juce::AudioProcessorGraph::Node::Ptr addedBt;
                {
                    const juce::ScopedLock sl (mainGraph.getCallbackLock());
                    auto newUid = allocateNextLocalNodeUID();
                    addedBt = mainGraph.addNode (std::move (bt), juce::AudioProcessorGraph::NodeID (newUid));
                    if (addedBt != nullptr) {
                        addedBt->properties.set ("x", dropPos.x);
                        addedBt->properties.set ("y", dropPos.y);
                        addedBt->properties.set ("globalOnly", true);
                        graphCanvas.newlyAddedUnwiredUIDs.insert (addedBt->nodeID.uid);
                    }
                }
                if (addedBt != nullptr)
                    toggleGlobalRigMode (addedBt, false);
            }
            continue;
        }
            else if (id == "BUILTIN:LOOPER6") {
                auto lp = std::make_unique<Looper6Processor>();
                lp->tempoPtr = &waveEngine.tempoEngine;
                lp->sectionSyncPtr = &waveEngine.sectionSyncBus;
                lp->setReservedSystemChannel (midiBridge.systemChannel);
                builtInProc = std::move (lp);
            }
            else if (id == "BUILTIN:FX_MONO" || id == "BUILTIN:FX_STEREO") {
                auto fx = std::make_unique<FxLoopProcessor> (id == "BUILTIN:FX_STEREO");
                auto* dev = deviceManager.getCurrentAudioDevice();
                fx->availInNames  = (dev && !dev->getInputChannelNames().isEmpty())  ? dev->getInputChannelNames()  : graphCanvas.activeInputNames;
                fx->availOutNames = (dev && !dev->getOutputChannelNames().isEmpty()) ? dev->getOutputChannelNames() : graphCanvas.activeOutputNames;
                builtInProc = std::move (fx);
            }
            if (builtInProc != nullptr) {
                {
                    const juce::ScopedLock sl (mainGraph.getCallbackLock());
                    auto newUid = allocateNextLocalNodeUID();
                    auto n = mainGraph.addNode (std::move (builtInProc), juce::AudioProcessorGraph::NodeID (newUid));
                    if (n != nullptr) {
                        n->properties.set ("x", dropPos.x);
                        n->properties.set ("y", dropPos.y);
                        n->properties.set ("ownerPreset", matrixStore.currentPreset);
                        n->properties.set ("pooledUid", (int) newUid);
                        graphCanvas.newlyAddedUnwiredUIDs.insert (n->nodeID.uid);

                        n->getProcessor()->setRateAndBufferSizeDetails (mainGraph.getSampleRate(), mainGraph.getBlockSize());
                        n->getProcessor()->prepareToPlay (mainGraph.getSampleRate(), mainGraph.getBlockSize());
                    }
                    waveEngine.rebuildSchedule();
                }
                syncAudioChannelsFromDevice();
            }
            continue;
        }
        for (const auto& desc : knownPlugins.getTypes()) {
            if (desc.fileOrIdentifier == id) {
                auto dropPos = pos + juce::Point<int> (idx * 35, idx * 45);
                ++idx;
                if (tryRecycleRetiredPlugin (mainGraph, waveEngine, desc, dropPos, matrixStore.currentPreset, allocateNextLocalNodeUID(), true, graphCanvas.newlyAddedUnwiredUIDs, factoryPluginStates)) {
                    attachProcessorListeners(); graphCanvas.rebuildBlocks(); break;
                }
                formatManager.createPluginInstanceAsync (desc, mainGraph.getSampleRate(), mainGraph.getBlockSize(), [this, dropPos](std::unique_ptr<juce::AudioPluginInstance> inst, const juce::String&) {
                    if (inst != nullptr) {
                        double sr = (mainGraph.getSampleRate() > 8000.0) ? mainGraph.getSampleRate() : 48000.0;
                        int bs    = (mainGraph.getBlockSize() > 0) ? mainGraph.getBlockSize() : 512;
                        inst->setPlayHead (&waveEngine.tempoEngine);
                        inst->setRateAndBufferSizeDetails (sr, bs);
                        inst->prepareToPlay (sr, bs);
                        if (factoryPluginStates.count (inst->getPluginDescription().fileOrIdentifier) == 0) {
                            juce::MemoryBlock fMb;
                            inst->getStateInformation (fMb);
                            if (fMb.getSize() > 0)
                                factoryPluginStates[inst->getPluginDescription().fileOrIdentifier] = std::move (fMb);
                        }
                        auto newUid = allocateNextLocalNodeUID();
                        {
                            const juce::ScopedLock sl (mainGraph.getCallbackLock());
                            auto n = mainGraph.addNode (std::move (inst), juce::AudioProcessorGraph::NodeID (newUid));
                            if (n != nullptr) {
                                n->setBypassed (true);
                                n->properties.set ("x", dropPos.x);
                                n->properties.set ("y", dropPos.y);
                                n->properties.set ("ownerPreset", matrixStore.currentPreset);
                                n->properties.set ("pooledUid", (int) newUid);
                                graphCanvas.newlyAddedUnwiredUIDs.insert (n->nodeID.uid);
                            }
                            waveEngine.rebuildSchedule();
                        }
                        attachProcessorListeners(); graphCanvas.rebuildBlocks();
                    }
                });
                break;
            }
        }
    }
}

/**
 * @brief Toggles node bypass while enforcing cascading mutual-exclusion Radio Groups:
 *        both preset-local groups (PresetSlot::groups) and rig-wide global groups (RigMatrixStore::rigGroups).
 *        Activating one member bypasses all siblings and schedules a deferred 75 ms FAMC resync.
 */
void MainComponent::setNodeBypassedWithGroups (juce::AudioProcessorGraph::Node::Ptr node, bool shouldBypass, bool skipControllerSync)
{
    if (node == nullptr) return;
    markDirty();

    auto applySingle = [&](juce::AudioProcessorGraph::Node::Ptr n, bool byp) {
        bool wasBypassed = RigBlockComponent::isNodeBypassedOrSpilling (n);
        if ((bool) n->properties.getWithDefault ("spillover", false)) {
            n->properties.set ("spillBypassed", byp);
            waveEngine.setNodeSpillBypassed (n->nodeID.uid, byp);
            n->setBypassed (false);
        } else {
            n->properties.set ("spillBypassed", false);
            waveEngine.setNodeSpillBypassed (n->nodeID.uid, false);
            n->setBypassed (byp);
        }
        for (auto* w : openWindows) if (w->ownerNodeID == n->nodeID) w->syncBypassState (byp);
        if (wasBypassed != byp) {
            if (auto* md = dynamic_cast<MidiMessageProcessor*> (n->getProcessor())) { if (!byp) md->triggerOn(); else md->triggerOff(); }
            if (auto* ck = dynamic_cast<ClickProcessor*> (n->getProcessor())) {
                if (!byp) { ck->resetDownbeat(); ++localClickResetCounter; }
                else      { ck->releaseResources(); }
            }
        }
        int cc = (int) n->properties.getWithDefault ("bypassCC", -1);
        if (cc >= 0) midiBridge.sendSlotStatusToController (midiMerger, cc, !byp, n->properties.getWithDefault ("color", "ff4ea8de").toString(), n->getProcessor()->getName());
    };

    std::vector<juce::uint32> changedOnUIDs;
    auto applyWithLinkedPartners = [&](juce::AudioProcessorGraph::Node::Ptr targetNode, bool byp, bool trackActivated) {
        if (targetNode == nullptr) return;
        applySingle (targetNode, byp);
        if (trackActivated && !byp)
            changedOnUIDs.push_back (targetNode->nodeID.uid);

        int sharedFamc = (int) targetNode->properties.getWithDefault ("famcBlockId", 0);
        int sharedXY   = (int) targetNode->properties.getWithDefault ("famcXY", 0);
        int sharedCC   = (int) targetNode->properties.getWithDefault ("bypassCC", -1);
        if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC && sharedFamc > 0 && !byp)
            famcLastIsY[sharedFamc] = (sharedXY == 1);

        for (auto* other : mainGraph.getNodes()) {
            if (other->nodeID == targetNode->nodeID) continue;
            bool otherGlobal = ((int) other->properties.getWithDefault ("globalSpilloverId", 0) > 0 || (bool) other->properties.getWithDefault ("spillover", false));
            int otherOwnerP  = (int) other->properties.getWithDefault ("ownerPreset", -1);
            if (!otherGlobal && otherOwnerP >= 0 && otherOwnerP != matrixStore.currentPreset) continue;
            if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC && sharedFamc > 0
                && (int) other->properties.getWithDefault ("famcBlockId", 0) == sharedFamc
                && (int) other->properties.getWithDefault ("famcXY", 0) == sharedXY) {
                applySingle (other, byp);
                if (trackActivated && !byp) changedOnUIDs.push_back (other->nodeID.uid);
            }
            else if (midiBridge.syncMode != MidiSyncBridge::SyncFAMC && sharedCC >= 0
                       && (int) other->properties.getWithDefault ("bypassCC", -1) == sharedCC) {
                applySingle (other, byp);
                if (trackActivated && !byp) changedOnUIDs.push_back (other->nodeID.uid);
            }
        }
    };

    applyWithLinkedPartners (node, shouldBypass, true);

    if (!shouldBypass && !changedOnUIDs.empty()) {
        for (const auto& grp : matrixStore.activePreset().groups) {
            juce::uint32 triggerUid = 0;
            for (auto actUid : changedOnUIDs)
                if (std::find (grp.memberUIDs.begin(), grp.memberUIDs.end(), actUid) != grp.memberUIDs.end()) { triggerUid = actUid; break; }

            if (triggerUid != 0)
                for (auto uid : grp.memberUIDs)
                    if (std::find (changedOnUIDs.begin(), changedOnUIDs.end(), uid) == changedOnUIDs.end())
                        if (auto* other = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (uid)))
                            applyWithLinkedPartners (other, true, false);
        }

        std::set<int> triggeredGlobalIds;
        for (auto actUid : changedOnUIDs)
            if (auto* actNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (actUid))) {
                int gId = (int) actNode->properties.getWithDefault ("globalSpilloverId", 0);
                if (gId > 0) triggeredGlobalIds.insert (gId);
            }

        if (!triggeredGlobalIds.empty()) {
            for (const auto& rGrp : matrixStore.rigGroups) {
                bool groupTriggered = false;
                for (int g : rGrp.globalSpilloverIds)
                    if (triggeredGlobalIds.count (g) > 0) { groupTriggered = true; break; }

                if (groupTriggered)
                    for (int targetGId : rGrp.globalSpilloverIds)
                        if (triggeredGlobalIds.count (targetGId) == 0)
                            for (auto* other : mainGraph.getNodes())
                                if ((int) other->properties.getWithDefault ("globalSpilloverId", 0) == targetGId
                                    && std::find (changedOnUIDs.begin(), changedOnUIDs.end(), other->nodeID.uid) == changedOnUIDs.end())
                                    applyWithLinkedPartners (other, true, false);
            }
        }
    }
    int nodeFamcBlk = (int) node->properties.getWithDefault ("famcBlockId", 0);
    int nodeFamcXY  = (int) node->properties.getWithDefault ("famcXY", 0);
    if (!isApplyingMidiModifier && midiBridge.syncMode == MidiSyncBridge::SyncFAMC && nodeFamcBlk > 0) {
        bool targetOn = !shouldBypass;
        isApplyingMidiModifier = true;
        for (const auto& mod : matrixStore.activePreset().modifiers)
            if (mod.famcBlockId == nodeFamcBlk && mod.famcXY == nodeFamcXY)
                if (auto* targetNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID))) {
                    auto& ps = targetNode->getProcessor()->getParameters();
                    if (mod.paramIndex >= 0 && mod.paramIndex < ps.size())
                        ps[mod.paramIndex]->setValueNotifyingHost (targetOn ? mod.maxVal : mod.minVal);
                }
        isApplyingMidiModifier = false;
    }

    graphCanvas.syncBlockStates();
    pedalboardView.syncCardStates();
    if (!skipControllerSync && midiBridge.syncMode == MidiSyncBridge::SyncFAMC)
        pushFullFamcSyncNow();
}

/**
 * @brief Scans active graph wiring to compute wiredNodeUIDs, filters nodes through
 *        isNodeExposedToFamc() (hiding unwired audio blocks and following MIDI block links),
 *        and pushes the Fractal 0x0E block-state/X-Y snapshot to the foot controller.
 */
void MainComponent::sendFamcBlocksMapOnly (bool withDirtyHeader)
{
    if (midiBridge.syncMode != MidiSyncBridge::SyncFAMC) return;
    lastFamcSyncReplyMs = juce::Time::currentTimeMillis();

    std::set<juce::uint32> wiredNodeUIDs;
    for (const auto& c : mainGraph.getConnections()) {
        wiredNodeUIDs.insert (c.source.nodeID.uid);
        wiredNodeUIDs.insert (c.destination.nodeID.uid);
    }
    auto isNodeExposedToFamc = [this, &wiredNodeUIDs](juce::AudioProcessorGraph::Node* n) -> bool {
        if (n == nullptr) return false;
        if (dynamic_cast<MidiMessageProcessor*> (n->getProcessor()) != nullptr) {
            int followGId = (int) n->properties.getWithDefault ("midiFollowGlobalId", 0);
            juce::uint32 followUid = (juce::uint32) (int) n->properties.getWithDefault ("midiFollowLocalUid", 0);
            if (followGId <= 0 && followUid == 0) return true;
            for (auto* cand : mainGraph.getNodes()) {
                if (cand == nullptr) continue;
                int gId = (int) cand->properties.getWithDefault ("globalSpilloverId", 0);
                if (followGId > 0 && gId == followGId)
                    return wiredNodeUIDs.count (cand->nodeID.uid) > 0;
                int ownerP = (int) cand->properties.getWithDefault ("ownerPreset", -1);
                if (followGId <= 0 && gId <= 0 && (ownerP < 0 || ownerP == matrixStore.currentPreset) && cand->nodeID.uid == followUid)
                    return wiredNodeUIDs.count (cand->nodeID.uid) > 0;
            }
            return false;
        }
        return wiredNodeUIDs.count (n->nodeID.uid) > 0;
    };

    std::map<int, FamcBlockRuntimeState> presentBlocks;
    for (const auto& mod : matrixStore.activePreset().modifiers)
        if (mod.famcBlockId > 0)
            if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID))) {
                if (!isNodeExposedToFamc (n)) continue;
                auto* mmxSync = dynamic_cast<MatrixMixerProcessor*> (n->getProcessor());
                const bool isVirtualSync = (mmxSync != nullptr && mod.paramIndex >= MatrixMixerProcessor::sendGainBaseIdx);
                auto& params = n->getProcessor()->getParameters();
                if (isVirtualSync || (mod.paramIndex >= 0 && mod.paramIndex < params.size())) {
                    float v = isVirtualSync ? mmxSync->getVirtualParamNormalized (mod.paramIndex)
                                            : params[mod.paramIndex]->getValue();
                    bool isOn = (mod.maxVal >= mod.minVal)
                                    ? (v >= (mod.minVal + mod.maxVal) * 0.5f)
                                    : (v <= (mod.minVal + mod.maxVal) * 0.5f);
                    auto& st = presentBlocks[mod.famcBlockId];
                    if (mod.famcXY == 1) {
                        st.isY = isOn;
                        famcLastIsY[mod.famcBlockId] = isOn;
                    } else if (isOn) {
                        st.active = true;
                    }
                }
            }
    for (auto* n : mainGraph.getNodes()) {
        bool isGlobal = RigBlockComponent::isNodeGlobalRig (n);
        int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
        if (!isGlobal && ownerP >= 0 && ownerP != matrixStore.currentPreset) continue;
        if (!isNodeExposedToFamc (n)) continue;
        int fId = (int) n->properties.getWithDefault ("famcBlockId", 0);
        if (fId > 0) {
            int fXY = (int) n->properties.getWithDefault ("famcXY", 0);
            bool isOn = !RigBlockComponent::isNodeBypassedOrSpilling (n);
            auto& st = presentBlocks[fId];
            if (fXY == 1) {
                st.isY = isOn;
                famcLastIsY[fId] = isOn;
            } else if (isOn) {
                st.active = true;
            }
        }
    }
    midiBridge.sendFamcPresetBlocksSnapshot (midiMerger, presentBlocks, withDirtyHeader);
}

void MainComponent::pushFullFamcSyncNow()
{
    if (midiBridge.syncMode != MidiSyncBridge::SyncFAMC) return;
    sendFamcBlocksMapOnly (true);
    midiBridge.sendStateToController (midiMerger, matrixStore.currentPreset, matrixStore.activePreset().name, matrixStore.currentScene, matrixStore.activeScene().name, false);
}


juce::uint32 MainComponent::allocateNextLocalNodeUID() const
{
    juce::uint32 maxUid = 101;
    for (auto* n : mainGraph.getNodes())
        if (n->nodeID.uid < 0x40000000u)
            maxUid = std::max (maxUid, n->nodeID.uid);
    for (const auto& pr : matrixStore.presets)
        if (pr.graphStateXml != nullptr)
            for (auto* nx : pr.graphStateXml->getChildIterator())
                if (nx->hasTagName ("NODE"))
                    maxUid = std::max (maxUid, (juce::uint32) nx->getIntAttribute ("uid", 0));
    juce::uint32 candidate = maxUid + 1;
    while (mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (candidate)) != nullptr)
        ++candidate;
    return candidate;
}

/**
 * @brief Restores a plugin's binary state via a single setStateInformation() call.
 * @note IMPORTANT: Never loop params[i]->setValueNotifyingHost() immediately afterwards —
 *       multi-channel VST3/AU plugins (e.g. CAE3+, SilverJubileePreamp) can reset internal state.
 */
void MainComponent::applyPluginStateSmoothly (juce::AudioProcessor* proc, const juce::MemoryBlock& stateData)
{
    if (proc == nullptr || stateData.getSize() == 0) return;
    proc->setStateInformation (stateData.getData(), (int) stateData.getSize());
}

bool MainComponent::areNodesSameModuleType (juce::uint32 srcUid, juce::uint32 dstUid) const
{
    if (srcUid == 0 || dstUid == 0 || srcUid == dstUid) return false;
    auto* srcNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (srcUid));
    auto* dstNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (dstUid));
    if (srcNode == nullptr || dstNode == nullptr) return false;

    // Clone target must belong to the active preset (or be a Global block)
    int dstOwnerP = (int) dstNode->properties.getWithDefault ("ownerPreset", -1);
    if (!RigBlockComponent::isNodeGlobalRig (dstNode) && dstOwnerP >= 0 && dstOwnerP != matrixStore.currentPreset)
        return false;

    auto* sp = srcNode->getProcessor();
    auto* dp = dstNode->getProcessor();
    if (auto* si = dynamic_cast<juce::AudioPluginInstance*> (sp)) {
        if (auto* di = dynamic_cast<juce::AudioPluginInstance*> (dp))
            return si->getPluginDescription().isDuplicateOf (di->getPluginDescription());
        return false;
    }
    if (typeid (*sp) != typeid (*dp)) return false;
    if (auto* a = dynamic_cast<ParallelMixProcessor*> (sp))   return a->isStereo == static_cast<ParallelMixProcessor*> (dp)->isStereo;
    if (auto* a = dynamic_cast<FeedbackProcessor*> (sp))      return a->isStereo == static_cast<FeedbackProcessor*> (dp)->isStereo;
    if (auto* a = dynamic_cast<UltraFeedbackProcessor*> (sp)) return a->isStereo == static_cast<UltraFeedbackProcessor*> (dp)->isStereo;
    if (auto* a = dynamic_cast<NoiseGateProcessor*> (sp))     return a->isStereo == static_cast<NoiseGateProcessor*> (dp)->isStereo;
    if (auto* a = dynamic_cast<ParametricEq9Processor*> (sp)) return a->isStereo == static_cast<ParametricEq9Processor*> (dp)->isStereo;
    if (auto* a = dynamic_cast<ABBoxProcessor*> (sp))         return a->isStereo == static_cast<ABBoxProcessor*> (dp)->isStereo;
    if (auto* a = dynamic_cast<FxLoopProcessor*> (sp))        return a->isStereo == static_cast<FxLoopProcessor*> (dp)->isStereo;
    if (auto* a = dynamic_cast<MatrixMixerProcessor*> (sp))   return a->isStereo == static_cast<MatrixMixerProcessor*> (dp)->isStereo;
    return true;
}

void MainComponent::copyModuleSettingsBetweenNodes (juce::uint32 srcUid, juce::uint32 dstUid)
{
    if (!areNodesSameModuleType (srcUid, dstUid)) return;
    auto* srcNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (srcUid));
    auto* dstNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (dstUid));
    if (srcNode == nullptr || dstNode == nullptr) return;

    pushUndoSnapshot();

    // 1. Copy full DSP state / parameters of the source module
    juce::MemoryBlock stateMb;
    srcNode->getProcessor()->getStateInformation (stateMb);
    if (stateMb.getSize() > 0) {
        applyPluginStateSmoothly (dstNode->getProcessor(), stateMb);
        lastAppliedPluginState[dstUid] = stateMb;
    }

    // 2. Copy block color and MIDI / FAMC assignments
    juce::String srcCol = srcNode->properties.getWithDefault ("color", "ff4ea8de").toString();
    int srcCC           = (int) srcNode->properties.getWithDefault ("bypassCC", -1);
    int srcFamcBlk      = (int) srcNode->properties.getWithDefault ("famcBlockId", 0);
    int srcFamcXY       = (int) srcNode->properties.getWithDefault ("famcXY", 0);

    dstNode->properties.set ("color", srcCol);
    dstNode->properties.set ("bypassCC", srcCC);
    dstNode->properties.set ("famcBlockId", srcFamcBlk);
    dstNode->properties.set ("famcXY", srcFamcXY);

    // 3. Copy custom user name prefix if set
    auto* sp = srcNode->getProcessor();
    auto* dp = dstNode->getProcessor();
    if (auto* a = dynamic_cast<ParallelMixProcessor*> (sp))        static_cast<ParallelMixProcessor*> (dp)->userLabel      = a->userLabel;
    else if (auto* a = dynamic_cast<FeedbackProcessor*> (sp))      static_cast<FeedbackProcessor*> (dp)->userLabel      = a->userLabel;
    else if (auto* a = dynamic_cast<UltraFeedbackProcessor*> (sp)) static_cast<UltraFeedbackProcessor*> (dp)->userLabel = a->userLabel;
    else if (auto* a = dynamic_cast<NoiseGateProcessor*> (sp))     static_cast<NoiseGateProcessor*> (dp)->userLabel     = a->userLabel;
    else if (auto* a = dynamic_cast<ParametricEq9Processor*> (sp)) static_cast<ParametricEq9Processor*> (dp)->userLabel = a->userLabel;
    else if (auto* a = dynamic_cast<ABBoxProcessor*> (sp))         static_cast<ABBoxProcessor*> (dp)->userLabel         = a->userLabel;
    else if (auto* a = dynamic_cast<PanBoxProcessor*> (sp))        static_cast<PanBoxProcessor*> (dp)->userLabel        = a->userLabel;
    else if (auto* a = dynamic_cast<FxLoopProcessor*> (sp))        static_cast<FxLoopProcessor*> (dp)->userLabel        = a->userLabel;
    else if (auto* a = dynamic_cast<MatrixMixerProcessor*> (sp))   static_cast<MatrixMixerProcessor*> (dp)->userLabel   = a->userLabel;
    else if (auto* a = dynamic_cast<MidiMessageProcessor*> (sp))   static_cast<MidiMessageProcessor*> (dp)->userLabel   = a->userLabel;

    // 4. Copy MIDI modifiers bound to the source module parameters onto the target
    int srcOwnerP = (int) srcNode->properties.getWithDefault ("ownerPreset", matrixStore.currentPreset);
    int dstOwnerP = (int) dstNode->properties.getWithDefault ("ownerPreset", matrixStore.currentPreset);
    auto& srcPreset = matrixStore.presets[(size_t) juce::jlimit (0, 127, srcOwnerP >= 0 ? srcOwnerP : matrixStore.currentPreset)];
    auto& dstPreset = matrixStore.presets[(size_t) juce::jlimit (0, 127, dstOwnerP >= 0 ? dstOwnerP : matrixStore.currentPreset)];

    dstPreset.modifiers.erase (std::remove_if (dstPreset.modifiers.begin(), dstPreset.modifiers.end(),
        [dstUid](const MidiModifierBinding& m) { return m.nodeUID == dstUid; }), dstPreset.modifiers.end());
    for (const auto& mod : srcPreset.modifiers) {
        if (mod.nodeUID == srcUid) {
            auto copiedMod = mod;
            copiedMod.nodeUID = dstUid;
            dstPreset.modifiers.push_back (copiedMod);
        }
    }

    // 5. Persist target preset when it is not the currently displayed preset
    if (dstOwnerP >= 0 && dstOwnerP != matrixStore.currentPreset) {
        auto& targetPr = matrixStore.presets[(size_t) dstOwnerP];
        int dstLogicalUid = (int) dstNode->properties.getWithDefault ("pooledUid", (int) dstUid);
        juce::String b64 = stateMb.toBase64Encoding();
        auto patchXmlNode = [&](juce::XmlElement* xmlRoot) {
            if (xmlRoot == nullptr) return;
            for (auto* nx : xmlRoot->getChildIterator())
                if (nx->hasTagName ("NODE") && nx->getIntAttribute ("uid", 0) == dstLogicalUid) {
                    nx->setAttribute ("color", srcCol);
                    nx->setAttribute ("bypassCC", srcCC);
                    nx->setAttribute ("famcBlockId", srcFamcBlk);
                    nx->setAttribute ("famcXY", srcFamcXY);
                    nx->setAttribute ("state", b64);
                }
        };
        patchXmlNode (targetPr.graphStateXml.get());
        patchXmlNode (tempLivePresetGraphs[(size_t) dstOwnerP].get());
    }

    graphCanvas.syncBlockStates();
    graphCanvas.repaint();
    refreshMatrixMixerConnectionsInfo();
    refreshOpenWindowTitles();
    pedalboardView.syncCardStates();
    syncAllSlotsToController (false);
    markDirty();
}


void MainComponent::toggleGlobalRigMode (juce::AudioProcessorGraph::Node::Ptr node, bool withSpillover)
{
    if (node == nullptr) return;
    pushUndoSnapshot();

    bool wantSO  = (bool) node->properties.getWithDefault ("spillover", false);
    bool wantGLB = (bool) node->properties.getWithDefault ("globalOnly", false);
    bool promoteToRig = (wantSO || wantGLB);
    int existingGId = (int) node->properties.getWithDefault ("globalSpilloverId", 0);

    if (promoteToRig) {
        int gId = existingGId;
        if (gId <= 0) {
            std::set<int> used;
            for (auto* n : mainGraph.getNodes()) {
                int ex = (int) n->properties.getWithDefault ("globalSpilloverId", 0);
                if (ex > 0) used.insert (ex);
            }
            for (const auto& pr : matrixStore.presets)
                if (pr.isConfigured && pr.graphStateXml != nullptr)
                    for (auto* nx : pr.graphStateXml->getChildIterator())
                        if (nx->hasTagName ("NODE")) {
                            int ex = nx->getIntAttribute ("globalSpilloverId", 0);
                            if (ex > 0) used.insert (ex);
                        }
            for (int id = 1; id < 100; ++id)
                if (used.count (id) == 0) { gId = id; break; }
        }

        bool curLogicalByp = RigBlockComponent::isNodeBypassedOrSpilling (node);
        node->properties.set ("spillover", withSpillover && wantSO);
        node->properties.set ("globalOnly", !withSpillover && wantGLB);
        node->properties.set ("globalSpilloverId", gId);
        node->properties.remove ("ownerPreset");
        node->properties.remove ("pooledUid");
        if (withSpillover && wantSO) {
            node->properties.set ("spillBypassed", curLogicalByp);
            waveEngine.setNodeSpillBypassed (node->nodeID.uid, curLogicalByp);
            node->setBypassed (false);
        } else {
            node->properties.set ("spillBypassed", false);
            waveEngine.setNodeSpillBypassed (node->nodeID.uid, false);
            node->setBypassed (curLogicalByp);
        }

        if (matrixStore.activePreset().isConfigured)
            savePresetToMemory (matrixStore.currentPreset);
        captureCurrentScene (false);

        juce::XmlElement* protoNodeXml = nullptr;
        auto tmpXml = serializeCurrentGraphToXml();
        if (tmpXml != nullptr)
            for (auto* nx : tmpXml->getChildIterator())
                if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId)
                    { protoNodeXml = new juce::XmlElement (*nx); break; }

        if (protoNodeXml != nullptr) {
            for (int p = 0; p < 128; ++p) {
                if (p == matrixStore.currentPreset) continue;
                auto& otherPr = matrixStore.presets[(size_t) p];
                if (!otherPr.isConfigured || otherPr.graphStateXml == nullptr) continue;
                bool alreadyThere = false;
                for (auto* nx : otherPr.graphStateXml->getChildIterator())
                    if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId) {
                        alreadyThere = true;
                        nx->setAttribute ("spillover", withSpillover && wantSO);
                        nx->setAttribute ("globalOnly", !withSpillover && wantGLB);
                        break;
                    }
                if (!alreadyThere) {
                    juce::uint32 maxInOther = 101;
                    for (auto* nx : otherPr.graphStateXml->getChildIterator())
                        if (nx->hasTagName ("NODE"))
                            maxInOther = std::max (maxInOther, (juce::uint32) nx->getIntAttribute ("uid", 0));
                    auto* copyNx = new juce::XmlElement (*protoNodeXml);
                    copyNx->setAttribute ("uid", (int) (maxInOther + 1));
                    copyNx->setAttribute ("byp", true);
                    copyNx->setAttribute ("spillover", withSpillover && wantSO);
                    copyNx->setAttribute ("globalOnly", !withSpillover && wantGLB);
                    copyNx->setAttribute ("globalSpilloverId", gId);
                    copyNx->setAttribute ("bypassCC", (int) node->properties.getWithDefault ("bypassCC", -1));
                    copyNx->setAttribute ("famcBlockId", (int) node->properties.getWithDefault ("famcBlockId", 0));
                    copyNx->setAttribute ("famcXY", (int) node->properties.getWithDefault ("famcXY", 0));
                    otherPr.graphStateXml->addChildElement (copyNx);
                }
                juce::uint32 targetUidInOther = 0;
                for (auto* nx : otherPr.graphStateXml->getChildIterator())
                    if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId)
                        { targetUidInOther = (juce::uint32) nx->getIntAttribute ("uid"); break; }
                if (targetUidInOther != 0) {
                    otherPr.modifiers.erase (std::remove_if (otherPr.modifiers.begin(), otherPr.modifiers.end(),
                        [targetUidInOther](const MidiModifierBinding& m) { return m.nodeUID == targetUidInOther; }), otherPr.modifiers.end());
                    for (const auto& mod : matrixStore.activePreset().modifiers)
                        if (mod.nodeUID == node->nodeID.uid) {
                            auto copyMod = mod;
                            copyMod.nodeUID = targetUidInOther;
                            otherPr.modifiers.push_back (copyMod);
                        }
                }
            }
            delete protoNodeXml;
        }
    } else {
        int oldGId = existingGId;
        bool wasByp = RigBlockComponent::isNodeBypassedOrSpilling (node);
        node->properties.set ("spillover", false);
        node->properties.set ("globalOnly", false);
        node->properties.set ("globalSpilloverId", 0);
        node->properties.set ("ownerPreset", matrixStore.currentPreset);
        node->properties.set ("pooledUid", (int) node->nodeID.uid);
        node->properties.set ("spillBypassed", false);
        waveEngine.setNodeSpillBypassed (node->nodeID.uid, false);
        node->setBypassed (wasByp);

        if (matrixStore.activePreset().isConfigured)
            savePresetToMemory (matrixStore.currentPreset);

        if (oldGId > 0) {
            for (auto& rGrp : matrixStore.rigGroups)
                rGrp.globalSpilloverIds.erase (std::remove (rGrp.globalSpilloverIds.begin(), rGrp.globalSpilloverIds.end(), oldGId), rGrp.globalSpilloverIds.end());
            for (int p = 0; p < 128; ++p) {
                if (p == matrixStore.currentPreset) continue;
                auto& otherPr = matrixStore.presets[(size_t) p];
                if (!otherPr.isConfigured || otherPr.graphStateXml == nullptr) continue;

                for (int i = otherPr.graphStateXml->getNumChildElements(); --i >= 0;) {
                    auto* ch = otherPr.graphStateXml->getChildElement (i);
                    if (ch->hasTagName ("NODE") && ch->getIntAttribute ("globalSpilloverId", 0) == oldGId) {
                        int targetUid = ch->getIntAttribute ("uid");
                        bool isWired = false;
                        for (auto* cx : otherPr.graphStateXml->getChildIterator())
                            if (cx->hasTagName ("CONN") && (cx->getIntAttribute ("src") == targetUid || cx->getIntAttribute ("dst") == targetUid))
                                { isWired = true; break; }
                        if (!isWired)
                            for (const auto& sc : otherPr.scenes)
                                for (const auto& cn : sc.connections)
                                    if ((int) cn.srcUID == targetUid || (int) cn.dstUID == targetUid) { isWired = true; break; }

                        if (isWired) {
                            ch->setAttribute ("spillover", false);
                            ch->setAttribute ("globalOnly", false);
                            ch->setAttribute ("globalSpilloverId", 0);
                        } else {
                            otherPr.graphStateXml->removeChildElement (ch, true);
                            otherPr.modifiers.erase (std::remove_if (otherPr.modifiers.begin(), otherPr.modifiers.end(),
                                [targetUid](const MidiModifierBinding& m) { return (int) m.nodeUID == targetUid; }), otherPr.modifiers.end());
                            for (auto& sc : otherPr.scenes) {
                                sc.nodeStates.erase (std::remove_if (sc.nodeStates.begin(), sc.nodeStates.end(), [&](const NodeSnapshotState& s) { return (int) s.nodeUID == targetUid; }), sc.nodeStates.end());
                                sc.connections.erase (std::remove_if (sc.connections.begin(), sc.connections.end(), [&](const SceneConnectionState& cn) { return (int) cn.srcUID == targetUid || (int) cn.dstUID == targetUid; }), sc.connections.end());
                            }
                        }
                    }
                }
            }
        }
    }

    for (int p = 0; p < 128; ++p) {
        if (p == matrixStore.currentPreset) {
            tempLivePresetGraphs[(size_t) p].reset();
            tempLiveScenesByPreset[(size_t) p].erase (matrixStore.currentScene);
        }
    }

    waveEngine.rebuildSchedule();
    graphCanvas.rebuildBlocks();
    markDirty();
}
void MainComponent::openBlockCCMenu (RigBlockComponent* blk)
{
    if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
        std::map<int, juce::StringArray> usedBlocks;
        for (auto* n : mainGraph.getNodes()) {
            int fId = (int) n->properties.getWithDefault ("famcBlockId", 0);
            int fXY = (int) n->properties.getWithDefault ("famcXY", 0);
            if (fId > 0) usedBlocks[fId * 2 + fXY].addIfNotAlreadyThere (n->getProcessor()->getName());
        }
        for (const auto& mod : matrixStore.activePreset().modifiers)
            if (mod.famcBlockId > 0)
                if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID)))
                    usedBlocks[mod.famcBlockId * 2].addIfNotAlreadyThere (n->getProcessor()->getName() + " (Param)");
        int curId = (int) blk->node->properties.getWithDefault ("famcBlockId", 0);
        int curXY = (int) blk->node->properties.getWithDefault ("famcXY", 0);
        juce::PopupMenu m;
        m.addItem (1, "None (Unassigned)", true, curId == 0);
        m.addSeparator();
        for (const auto& def : MidiSyncBridge::getFamcBlocks()) {
            if (def.defaultXYCC >= 0) {
                bool takenX = usedBlocks.count (def.blockId * 2) > 0;
                bool takenY = usedBlocks.count (def.blockId * 2 + 1) > 0;
                juce::String lblX = juce::String (def.code).paddedRight (' ', 11) + " - " + def.label + (takenX ? ("  [Link: " + usedBlocks[def.blockId * 2].joinIntoString (", ") + "]") : "");
                juce::String lblY = (juce::String (def.code) + "-X/Y").paddedRight (' ', 11) + " - " + def.label + " X/Y" + (takenY ? ("  [Link: " + usedBlocks[def.blockId * 2 + 1].joinIntoString (", ") + "]") : "");
                m.addItem (1000 + def.blockId, lblX, true, curId == def.blockId && curXY == 0);
                m.addItem (2000 + def.blockId, lblY, true, curId == def.blockId && curXY == 1);
            } else {
                bool taken = usedBlocks.count (def.blockId * 2) > 0;
                juce::String lbl = juce::String (def.code).paddedRight (' ', 11) + " - " + def.label + (taken ? ("  [Link: " + usedBlocks[def.blockId * 2].joinIntoString (", ") + "]") : "");
                m.addItem (1000 + def.blockId, lbl, true, curId == def.blockId);
            }
        }
        auto targetNode = blk->node;
        m.showMenuAsync (juce::PopupMenu::Options(), [this, targetNode](int res) {
            if (targetNode == nullptr || res <= 0) return;
            int newBlk = (res == 1) ? 0 : (res >= 2000 ? (res - 2000) : (res - 1000));
            int newXY  = (res >= 2000) ? 1 : 0;
            targetNode->properties.set ("famcBlockId", newBlk);
            targetNode->properties.set ("famcXY", newXY);
            int gId = (int) targetNode->properties.getWithDefault ("globalSpilloverId", 0);
            if (gId > 0) {
                for (int p = 0; p < 128; ++p) {
                    auto& pr = matrixStore.presets[(size_t) p];
                    if (pr.graphStateXml != nullptr)
                        for (auto* nx : pr.graphStateXml->getChildIterator())
                            if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId) {
                                nx->setAttribute ("famcBlockId", newBlk);
                                nx->setAttribute ("famcXY", newXY);
                            }
                }
            }
            graphCanvas.syncBlockStates(); graphCanvas.repaint();
            if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC)
                sendFamcBlocksMapOnly (true);
            else
                syncAllSlotsToController (false);
            markDirty();
        });
        return;
    }

    std::map<int, juce::String> usedCC;
    for (auto* n : mainGraph.getNodes()) {
        int c = (int) n->properties.getWithDefault ("bypassCC", -1);
        if (c >= 0 && n->nodeID != blk->node->nodeID) usedCC[c] = n->getProcessor()->getName();
    }
    juce::PopupMenu m;
    m.addItem (1, "Learn (Press pedalboard switch...)");
    m.addItem (2, "None (Clear CC)");
    m.addSeparator();
    for (int cc = 0; cc < 128; ++cc) {
        if (cc == midiBridge.sceneSelectCC) { m.addItem (100 + cc, "CC " + juce::String (cc) + " (Reserved: Scenes)", false); continue; }
    if (cc == midiBridge.tunerToggleCC) { m.addItem (100 + cc, "CC " + juce::String (cc) + " (Reserved: Tuner)", false); continue; }
    if (cc == midiBridge.tapTempoCC)    { m.addItem (100 + cc, "CC " + juce::String (cc) + " (Reserved: Tap Tempo)", false); continue; }
    if (cc == midiBridge.saveSceneCC)   { m.addItem (100 + cc, "CC " + juce::String (cc) + " (Reserved: Save Scene)", false); continue; }
    if (cc == midiBridge.savePresetCC)  { m.addItem (100 + cc, "CC " + juce::String (cc) + " (Reserved: Save Preset)", false); continue; }
    if (cc == midiBridge.revertAllCC)   { m.addItem (100 + cc, "CC " + juce::String (cc) + " (Reserved: Revert All Scenes)", false); continue; }
        bool taken = usedCC.count (cc) > 0;
        juce::String lbl = "CC " + juce::String (cc) + (taken ? ("  [Link: " + usedCC[cc] + "]") : "");
        m.addItem (100 + cc, lbl, true, (int) blk->node->properties.getWithDefault ("bypassCC", -1) == cc);
    }
    auto targetNode = blk->node;
    m.showMenuAsync (juce::PopupMenu::Options(), [this, targetNode](int res) {
        if (targetNode == nullptr || res <= 0) return;
        if (res == 1) { graphCanvas.learningNodeID = targetNode->nodeID; graphCanvas.syncBlockStates(); return; }
        int newCC = (res == 2) ? -1 : (res - 100);
        graphCanvas.learningNodeID = {};
        targetNode->properties.set ("bypassCC", newCC);
        int gId = (int) targetNode->properties.getWithDefault ("globalSpilloverId", 0);
        if (gId > 0) {
            for (int p = 0; p < 128; ++p) {
                auto& pr = matrixStore.presets[(size_t) p];
                if (pr.graphStateXml != nullptr)
                    for (auto* nx : pr.graphStateXml->getChildIterator())
                        if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId)
                            nx->setAttribute ("bypassCC", newCC);
            }
        }
        graphCanvas.syncBlockStates(); graphCanvas.repaint(); syncAllSlotsToController (false); markDirty();
    });
}

bool MainComponent::isCurrentSceneModified() const
{
    if (sceneDirtyFlag) return true;
    const auto& sc = matrixStore.presets[(size_t) juce::jlimit (0, 127, matrixStore.currentPreset)]
                                .scenes[(size_t) juce::jlimit (0, 127, matrixStore.currentScene)];
    if (!sc.isConfigured)
        return mainGraph.getNumNodes() > 2 || mainGraph.getConnections().size() > 1;

    if (std::abs (sc.inputGainDb  - waveEngine.inputGainDb.load())  > 0.05f) return true;
    if (std::abs (sc.outputGainDb - waveEngine.outputGainDb.load()) > 0.05f) return true;
    return false;
}

void MainComponent::captureCurrentScene (bool recordUndo)
{
    if (recordUndo) pushUndoSnapshot();
    graphCanvas.syncBlockStates();
    auto& curLiveMap = tempLiveScenesByPreset[(size_t) juce::jlimit (0, 127, matrixStore.currentPreset)];
    auto& sc = recordUndo ? matrixStore.activeScene() : curLiveMap[matrixStore.currentScene];
    if (!recordUndo)
        sc.name = matrixStore.activeScene().name;
    else
        curLiveMap.erase (matrixStore.currentScene);
    sc.isConfigured = true;
    if (recordUndo) sc.isUsedInSidebar = true;
    sc.inputGainDb  = waveEngine.inputGainDb.load();
    sc.outputGainDb = waveEngine.outputGainDb.load();
    if (!recordUndo || sc.defaultBpm >= 40.0f)
        sc.defaultBpm = (float) waveEngine.tempoEngine.bpm.load (std::memory_order_relaxed);
    sc.nodeStates.clear(); sc.connections.clear();
    for (auto* n : mainGraph.getNodes()) {
        bool isGlobal = ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0 || (bool) n->properties.getWithDefault ("spillover", false));
        int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
        if (ownerP == -999) continue;
        if (!isGlobal && ownerP >= 0 && ownerP != matrixStore.currentPreset) continue;
        NodeSnapshotState st;
        st.nodeUID     = n->nodeID.uid;
        st.bypassed    = RigBlockComponent::isNodeBypassedOrSpilling (n);
        st.bypassCC    = (int) n->properties.getWithDefault ("bypassCC", -1);
        st.famcBlockId = (int) n->properties.getWithDefault ("famcBlockId", 0);
        st.famcXY      = (int) n->properties.getWithDefault ("famcXY", 0);
        st.x           = (int) n->properties.getWithDefault ("x", 120);
        st.y           = (int) n->properties.getWithDefault ("y", 120);
        st.hasPos      = true;
        if (auto* mx = dynamic_cast<ParallelMixProcessor*> (n->getProcessor())) st.mixValue = mx->mixWet.load();
        else if (auto* fb = dynamic_cast<FeedbackProcessor*> (n->getProcessor())) st.mixValue = fb->feedbackAmount.load();
        else {
            n->getProcessor()->getStateInformation (st.pluginState);
            const auto& params = n->getProcessor()->getParameters();
            st.paramValues.reserve ((size_t) params.size());
            for (auto* p : params)
                st.paramValues.push_back (p->getValue());
        }
        sc.nodeStates.push_back (std::move (st));
    }
    for (const auto& c : mainGraph.getConnections())
        sc.connections.push_back ({ c.source.nodeID.uid, c.source.channelIndex, c.destination.nodeID.uid, c.destination.channelIndex });
    sc.modifiers.clear();
    for (const auto& mod : matrixStore.activePreset().modifiers) {
        auto* modNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID));
        if (modNode == nullptr || !RigBlockComponent::isNodeGlobalRig (modNode))
            sc.modifiers.push_back (mod);
    }

    if (recordUndo) sceneDirtyFlag = false;
    graphCanvas.hasMultipleTopologies = (getUniqueTopologySceneIndices().size() > 1);
    graphCanvas.updateInputHelperButtons();
}

/// @brief Switches the active scene (respecting Scene Revert ON/OFF and FAMC 8-scene constraint).
void MainComponent::recallScene (int sceneIdx)
{
    int maxSc = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) ? 7 : 127;
    int targetIdx = juce::jlimit (0, maxSc, sceneIdx);
    if (!matrixStore.sceneRevert && targetIdx != matrixStore.currentScene)
        captureCurrentScene (false);

    matrixStore.currentScene = targetIdx;
    graphCanvas.newlyAddedUnwiredUIDs.clear();
    graphCanvas.updateBlockVisibility();
    const auto& curLiveMap = tempLiveScenesByPreset[(size_t) juce::jlimit (0, 127, matrixStore.currentPreset)];
    const auto& sc = (!matrixStore.sceneRevert && curLiveMap.count (targetIdx) > 0)
                         ? curLiveMap.at (targetIdx)
                         : matrixStore.activeScene();
    bool famcBlocksChanged = false;
    bool anyPosChanged = false;
    if (sc.isConfigured) {
        waveEngine.inputGainDb.store  (sc.inputGainDb);
        waveEngine.outputGainDb.store (sc.outputGainDb);
        if (sc.defaultBpm >= 40.0f && sc.defaultBpm <= 300.0f) {
            waveEngine.tempoEngine.bpm.store ((double) sc.defaultBpm, std::memory_order_relaxed);
            waveEngine.tempoEngine.ppqPosition.store (std::floor (waveEngine.tempoEngine.ppqPosition.load (std::memory_order_relaxed)) + 1.0, std::memory_order_relaxed);
        }
        std::vector<juce::AudioProcessorGraph::Connection> desiredConns;
        for (const auto& scConn : sc.connections) {
            juce::AudioProcessorGraph::NodeID srcId (scConn.srcUID), dstId (scConn.dstUID);
            if (mainGraph.getNodeForId (srcId) != nullptr && mainGraph.getNodeForId (dstId) != nullptr)
                desiredConns.push_back ({ { srcId, scConn.srcCh }, { dstId, scConn.dstCh } });
        }

        {
            auto currentConns = mainGraph.getConnections();
            bool wiringDiffers = (currentConns.size() != desiredConns.size());
            if (!wiringDiffers) {
                for (const auto& dc : desiredConns)
                    if (std::find (currentConns.begin(), currentConns.end(), dc) == currentConns.end())
                        { wiringDiffers = true; break; }
            }
            if (wiringDiffers) {
                {
                    const juce::ScopedLock sl (mainGraph.getCallbackLock());
                    for (const auto& c : currentConns) mainGraph.removeConnection (c);
                    for (const auto& dc : desiredConns) mainGraph.addConnection (dc);
                    waveEngine.rebuildSchedule();
                }
                syncAudioChannelsFromDevice();
            }
        }

        for (const auto& st : sc.nodeStates) if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (st.nodeUID))) {
            bool isSp = (bool) n->properties.getWithDefault ("spillover", false);
            bool isGlobalNode = RigBlockComponent::isNodeGlobalRig (n);
            bool nextSpillByp = (isSp && st.bypassed);
            n->properties.set ("spillBypassed", nextSpillByp);
            waveEngine.setNodeSpillBypassed (n->nodeID.uid, nextSpillByp);
            n->setBypassed (isSp ? false : st.bypassed);
            if (st.hasPos) {
                int curX = (int) n->properties.getWithDefault ("x", 120);
                int curY = (int) n->properties.getWithDefault ("y", 120);
                if (curX != st.x || curY != st.y) {
                    n->properties.set ("x", st.x);
                    n->properties.set ("y", st.y);
                    anyPosChanged = true;
                }
            }
            if (!isGlobalNode) {
                n->properties.set ("bypassCC", st.bypassCC);
                int prevFamc = (int) n->properties.getWithDefault ("famcBlockId", 0);
                int prevXY   = (int) n->properties.getWithDefault ("famcXY", 0);
                if (prevFamc != st.famcBlockId || prevXY != st.famcXY) famcBlocksChanged = true;
                n->properties.set ("famcBlockId", st.famcBlockId);
                n->properties.set ("famcXY", st.famcXY);
            }
            for (auto* w : openWindows) if (w->ownerNodeID == n->nodeID) w->syncBypassState (st.bypassed);
            if (auto* md = dynamic_cast<MidiMessageProcessor*> (n->getProcessor())) {
                if (!st.bypassed) md->triggerOn(); else md->triggerOff();
            }
        }

        if (sc.isConfigured) {
            std::vector<MidiModifierBinding> mergedMods;
            for (const auto& existingMod : matrixStore.activePreset().modifiers) {
                auto* mNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (existingMod.nodeUID));
                if (mNode != nullptr && RigBlockComponent::isNodeGlobalRig (mNode))
                    mergedMods.push_back (existingMod);
            }
            for (const auto& scMod : sc.modifiers) {
                auto* mNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (scMod.nodeUID));
                if (mNode != nullptr && !RigBlockComponent::isNodeGlobalRig (mNode))
                    mergedMods.push_back (scMod);
            }
            matrixStore.activePreset().modifiers = std::move (mergedMods);
        }

        lastSceneRecallMs = juce::Time::currentTimeMillis();
        ++syncGeneration;
        syncAllSlotsToController (false);

        for (const auto& st : sc.nodeStates) if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (st.nodeUID))) {
            bool isGlobalNode = RigBlockComponent::isNodeGlobalRig (n);
            if (auto* mx = dynamic_cast<ParallelMixProcessor*> (n->getProcessor())) mx->mixWet.store (st.mixValue);
            else if (auto* fb = dynamic_cast<FeedbackProcessor*> (n->getProcessor())) fb->feedbackAmount.store (st.mixValue);
            else if (!isGlobalNode) {
                if (st.pluginState.getSize() > 0) {
                    auto& cached = lastAppliedPluginState[n->nodeID.uid];
                    if (cached != st.pluginState) {
                        applyPluginStateSmoothly (n->getProcessor(), st.pluginState);
                        cached = st.pluginState;
                    }
                } else {
                    const auto& params = n->getProcessor()->getParameters();
                    if (!params.isEmpty() && (int) st.paramValues.size() == params.size()) {
                        for (int i = 0; i < params.size(); ++i) {
                            float curVal = params[i]->getValue();
                            float dstVal = st.paramValues[(size_t) i];
                            if (std::abs (curVal - dstVal) > 1e-4f)
                                params[i]->setValueNotifyingHost (dstVal);
                        }
                    }
                }
            }
        }
        if (anyPosChanged) graphCanvas.rebuildBlocks();
        graphCanvas.syncBlockStates();
        graphCanvas.repaint();
    } else {
        waveEngine.inputGainDb.store  (0.0f);
        waveEngine.outputGainDb.store (0.0f);
        graphCanvas.syncBlockStates();
        lastSceneRecallMs = juce::Time::currentTimeMillis();
        ++syncGeneration;
        syncAllSlotsToController (false);
    }
    sceneDirtyFlag = false;
    ignoreParamDirtyUntilMs = juce::Time::currentTimeMillis() + 400;
    sceneMenu.setSelectedId (targetIdx + 1, juce::dontSendNotification);
    graphCanvas.activeSceneIndex = targetIdx;
    graphCanvas.hasMultipleTopologies = (getUniqueTopologySceneIndices().size() > 1);
    graphCanvas.updateInputHelperButtons();
    liveView.sceneNum = targetIdx;
    liveView.refreshScenePads();
    if (liveView.isVisible() && liveView.activeTab != LiveStageView::TabScenes)
        liveView.refreshEmbeddedLooper();
    presetTreePanel.rebuildRows (true);
    refreshGroupsWindow();
    if (pedalboardView.isVisible())
        pedalboardView.notifySceneOrPresetChanged (false);
}

std::vector<int> MainComponent::getUniqueTopologySceneIndices() const
{
    std::vector<int> uniqueScenes;
    std::set<juce::String> seenSignatures;
    int maxSc = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) ? 8 : 128;
    const auto& pr = matrixStore.presets[(size_t) juce::jlimit (0, 127, matrixStore.currentPreset)];

    for (int s = 0; s < maxSc; ++s) {
        const auto& sc = pr.scenes[(size_t) s];
        if (!sc.isConfigured) continue;

        juce::StringArray tokens;
        for (const auto& c : sc.connections)
            tokens.add ("C:" + juce::String (c.srcUID) + "." + juce::String (c.srcCh)
                        + "->" + juce::String (c.dstUID) + "." + juce::String (c.dstCh));
        for (const auto& st : sc.nodeStates)
            tokens.add ("N:" + juce::String (st.nodeUID) + ":" + juce::String (st.bypassCC) + ":" + juce::String (st.famcBlockId));
        tokens.sort (false);

        juce::String sig = tokens.joinIntoString ("|");
        if (seenSignatures.insert (sig).second)
            uniqueScenes.push_back (s);
    }
    return uniqueScenes;
}

void MainComponent::showSceneCopyMenu (bool includeModuleSettings)
{
    int maxSc = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) ? 8 : 128;
    const auto& pr = matrixStore.activePreset();
    juce::PopupMenu m;

    if (!includeModuleSettings) {
        auto uniqueTopos = getUniqueTopologySceneIndices();
        m.addSectionHeader ("Distinct Wiring / CC Topologies:");
        for (int sIdx : uniqueTopos) {
            juce::String lbl = juce::String (sIdx + 1).paddedLeft ('0', 3) + " - " + pr.scenes[(size_t) sIdx].name
                             + "  (" + juce::String ((int) pr.scenes[(size_t) sIdx].connections.size()) + " wires)";
            m.addItem (sIdx + 1, lbl, sIdx != matrixStore.currentScene);
        }
    } else {
        m.addSectionHeader ("Copy All Settings From Scene:");
        for (int s = 0; s < maxSc; ++s) {
            if (!pr.scenes[(size_t) s].isConfigured) continue;
            juce::String lbl = juce::String (s + 1).paddedLeft ('0', 3) + " - " + pr.scenes[(size_t) s].name;
            m.addItem (s + 1, lbl, s != matrixStore.currentScene);
        }
    }

    if (m.getNumItems() == 0)
        m.addItem (999, "No saved scenes yet (use Save Scene)", false);

    m.showMenuAsync (juce::PopupMenu::Options(), [this, includeModuleSettings](int res) {
        if (res >= 1 && res <= 128)
            copyFromScene (res - 1, includeModuleSettings);
    });
}

void MainComponent::copyFromScene (int srcSceneIdx, bool includeModuleSettings)
{
    if (srcSceneIdx < 0 || srcSceneIdx >= 128 || srcSceneIdx == matrixStore.currentScene) return;
    const auto& srcSc = matrixStore.activePreset().scenes[(size_t) srcSceneIdx];
    if (!srcSc.isConfigured) return;

    pushUndoSnapshot();

    bool hasValidSceneConns = false;
    for (const auto& scConn : srcSc.connections)
        if (mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (scConn.srcUID)) != nullptr
            && mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (scConn.dstUID)) != nullptr) { hasValidSceneConns = true; break; }

    if (hasValidSceneConns) {
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        for (const auto& c : mainGraph.getConnections()) mainGraph.removeConnection (c);
        for (const auto& scConn : srcSc.connections)
            mainGraph.addConnection ({ { juce::AudioProcessorGraph::NodeID (scConn.srcUID), scConn.srcCh },
                                       { juce::AudioProcessorGraph::NodeID (scConn.dstUID), scConn.dstCh } });
        waveEngine.rebuildSchedule();
    }

    if (includeModuleSettings) {
        waveEngine.inputGainDb.store  (srcSc.inputGainDb);
        waveEngine.outputGainDb.store (srcSc.outputGainDb);
        if (srcSc.defaultBpm >= 40.0f && srcSc.defaultBpm <= 300.0f)
            waveEngine.tempoEngine.bpm.store ((double) srcSc.defaultBpm, std::memory_order_relaxed);
    }

    if (includeModuleSettings) {
        for (const auto& st : srcSc.nodeStates) {
            if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (st.nodeUID))) {
                bool isGlobalNode = RigBlockComponent::isNodeGlobalRig (n);
                bool wasBypassed = RigBlockComponent::isNodeBypassedOrSpilling (n);
                bool isSp = (bool) n->properties.getWithDefault ("spillover", false);
                bool nextSpillByp = (isSp && st.bypassed);
                n->properties.set ("spillBypassed", nextSpillByp);
                waveEngine.setNodeSpillBypassed (n->nodeID.uid, nextSpillByp);
                n->setBypassed (isSp ? false : st.bypassed);
                for (auto* w : openWindows) if (w->ownerNodeID == n->nodeID) w->syncBypassState (st.bypassed);
                if (wasBypassed != st.bypassed)
                    if (auto* md = dynamic_cast<MidiMessageProcessor*> (n->getProcessor())) { if (!st.bypassed) md->triggerOn(); else md->triggerOff(); }

                if (!isGlobalNode) {
                    n->properties.set ("bypassCC", st.bypassCC);
                    n->properties.set ("famcBlockId", st.famcBlockId);
                    n->properties.set ("famcXY", st.famcXY);
                    if (auto* mx = dynamic_cast<ParallelMixProcessor*> (n->getProcessor())) mx->mixWet.store (st.mixValue);
                    else if (auto* fb = dynamic_cast<FeedbackProcessor*> (n->getProcessor())) fb->feedbackAmount.store (st.mixValue);
                    else if (st.pluginState.getSize() > 0) {
                        applyPluginStateSmoothly (n->getProcessor(), st.pluginState);
                        lastAppliedPluginState[n->nodeID.uid] = st.pluginState;
                    }
                }
            }
        }
        std::vector<MidiModifierBinding> mergedMods;
        for (const auto& existingMod : matrixStore.activePreset().modifiers) {
            auto* mNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (existingMod.nodeUID));
            if (mNode != nullptr && RigBlockComponent::isNodeGlobalRig (mNode))
                mergedMods.push_back (existingMod);
        }
        for (const auto& scMod : srcSc.modifiers) {
            auto* mNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (scMod.nodeUID));
            if (mNode == nullptr || !RigBlockComponent::isNodeGlobalRig (mNode))
                mergedMods.push_back (scMod);
        }
        matrixStore.activePreset().modifiers = std::move (mergedMods);
    }

    graphCanvas.syncBlockStates();
    graphCanvas.repaint();
    syncAllSlotsToController (true);
}

std::unique_ptr<juce::XmlElement> MainComponent::serializeCurrentGraphToXml() const
{
    auto px = std::make_unique<juce::XmlElement> ("PRESET_DATA");
    std::set<juce::String> serializedNodeKeys;
    std::set<juce::uint32> writtenUids;
    for (auto* n : mainGraph.getNodes()) {
        int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
        if (ownerP == -999) continue;
        bool isSp = ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0 || (bool) n->properties.getWithDefault ("spillover", false) || (bool) n->properties.getWithDefault ("globalOnly", false));
        if (ownerP >= 0 && ownerP != matrixStore.currentPreset && !isSp) continue;
        bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr);
        if (!isIO && !isSp) {
            juce::String dedupKey = n->getProcessor()->getName() + "_" + juce::String ((int) n->properties.getWithDefault ("x", 0)) + "_" + juce::String ((int) n->properties.getWithDefault ("y", 0));
            if (serializedNodeKeys.count (dedupKey) > 0) continue;
            serializedNodeKeys.insert (dedupKey);
        }
        int logicalUid = (int) n->properties.getWithDefault ("pooledUid", (int) n->nodeID.uid);
        if (logicalUid <= 0 || (juce::uint32) logicalUid >= 0x40000000u)
            logicalUid = (int) n->nodeID.uid;
        writtenUids.insert (n->nodeID.uid);
        auto* nx = px->createNewChildElement ("NODE");
        nx->setAttribute ("uid", logicalUid);
        nx->setAttribute ("x", (int) n->properties.getWithDefault ("x", 120));
        nx->setAttribute ("y", (int) n->properties.getWithDefault ("y", 120));
        nx->setAttribute ("byp", RigBlockComponent::isNodeBypassedOrSpilling (n));
        nx->setAttribute ("spillover", (bool) n->properties.getWithDefault ("spillover", false));
        nx->setAttribute ("globalOnly", (bool) n->properties.getWithDefault ("globalOnly", false));
        nx->setAttribute ("globalSpilloverId", (int) n->properties.getWithDefault ("globalSpilloverId", 0));
        nx->setAttribute ("bypassCC", (int) n->properties.getWithDefault ("bypassCC", -1));
        nx->setAttribute ("famcBlockId", (int) n->properties.getWithDefault ("famcBlockId", 0));
        nx->setAttribute ("famcXY", (int) n->properties.getWithDefault ("famcXY", 0));
        nx->setAttribute ("color", n->properties.getWithDefault ("color", "ff4ea8de").toString());
int fGId = (int) n->properties.getWithDefault ("midiFollowGlobalId", 0);
int fUid = (int) n->properties.getWithDefault ("midiFollowLocalUid", 0);
if (fGId > 0) nx->setAttribute ("midiFollowGlobalId", fGId);
if (fUid > 0) nx->setAttribute ("midiFollowLocalUid", fUid);


        if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor())) nx->setAttribute ("io", (int) io->getType());
        else if (auto* mx = dynamic_cast<ParallelMixProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "MIXER"); nx->setAttribute ("stereo", mx->isStereo); }
        else if (auto* fx = dynamic_cast<FxLoopProcessor*> (n->getProcessor()))      { nx->setAttribute ("type", "FXLOOP"); nx->setAttribute ("stereo", fx->isStereo); }
        else if (dynamic_cast<MidiMessageProcessor*> (n->getProcessor()))            { nx->setAttribute ("type", "MIDIMSG"); }
        else if (auto* inst = dynamic_cast<juce::AudioPluginInstance*> (n->getProcessor())) { nx->setAttribute ("type", "VST"); if (auto dXml = inst->getPluginDescription().createXml()) nx->addChildElement (dXml.release()); }
        else if (auto* miss = dynamic_cast<MissingPluginProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "VST"); if (miss->savedDescXml != nullptr) nx->addChildElement (new juce::XmlElement (*miss->savedDescXml)); }
        else if (auto* fb = dynamic_cast<FeedbackProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "FEEDBACK"); nx->setAttribute ("stereo", fb->isStereo); }
        else if (auto* ufb = dynamic_cast<UltraFeedbackProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "ULTRAFEEDBACK"); nx->setAttribute ("stereo", ufb->isStereo); }
        else if (auto* ng = dynamic_cast<NoiseGateProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "GATE"); nx->setAttribute ("stereo", ng->isStereo); }
        else if (auto* eq = dynamic_cast<ParametricEq9Processor*> (n->getProcessor())) { nx->setAttribute ("type", "EQ9"); nx->setAttribute ("stereo", eq->isStereo); }
    else if (auto* ab = dynamic_cast<ABBoxProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "ABBOX"); nx->setAttribute ("stereo", ab->isStereo); nx->setAttribute ("reverse", ab->isReverse); }
    else if (dynamic_cast<PanBoxProcessor*> (n->getProcessor()))           { nx->setAttribute ("type", "PANBOX"); }
    else if (auto* mmx = dynamic_cast<MatrixMixerProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "MATRIXMIXER"); nx->setAttribute ("stereo", mmx->isStereo); nx->setAttribute ("reverse", mmx->isReverse); }
    else if (dynamic_cast<ClickProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "CLICK"); }
    else if (dynamic_cast<BackingTrackProcessor*> (n->getProcessor())) { nx->setAttribute ("type", "BACKINGTRACK"); }
    else if (dynamic_cast<Looper6Processor*> (n->getProcessor())) { nx->setAttribute ("type", "LOOPER6"); }

        juce::MemoryBlock mb; n->getProcessor()->getStateInformation (mb); nx->setAttribute ("state", mb.toBase64Encoding());
    }
    auto getLogicalUid = [this](juce::AudioProcessorGraph::NodeID id) -> int {
        if (auto* node = mainGraph.getNodeForId (id)) {
            int pUid = (int) node->properties.getWithDefault ("pooledUid", (int) id.uid);
            if (pUid > 0 && (juce::uint32) pUid < 0x40000000u)
                return pUid;
        }
        return (int) id.uid;
    };
    for (const auto& c : mainGraph.getConnections()) {
        if (writtenUids.count (c.source.nodeID.uid) == 0 || writtenUids.count (c.destination.nodeID.uid) == 0)
            continue;
        auto* cx = px->createNewChildElement ("CONN");
        cx->setAttribute ("src", getLogicalUid (c.source.nodeID)); cx->setAttribute ("srcCh", c.source.channelIndex);
        cx->setAttribute ("dst", getLogicalUid (c.destination.nodeID)); cx->setAttribute ("dstCh", c.destination.channelIndex);
    }
    
    return px;
}
void MainComponent::loadGraphFromXml (const juce::XmlElement& px, bool skipConnections)
{
    graphCanvas.newlyAddedUnwiredUIDs.clear();
    for (int i = openWindows.size(); --i >= 0;) {
        auto* n = mainGraph.getNodeForId (openWindows[i]->ownerNodeID);
        if (n == nullptr || ((int) n->properties.getWithDefault ("globalSpilloverId", 0) <= 0
                             && (int) n->properties.getWithDefault ("ownerPreset", -1) < 0))
            openWindows.remove (i);
    }

    std::vector<juce::AudioProcessorGraph::NodeID> localNodesToRemove;
    juce::AudioProcessorGraph::Node::Ptr permInNode = nullptr, permOutNode = nullptr;
    int activeP = (loadingPresetPoolIdx >= 0) ? loadingPresetPoolIdx : matrixStore.currentPreset;
    waveEngine.activePresetFilter = activeP;
    graphCanvas.activePresetIndexForCanvas = activeP;
    for (auto* n : mainGraph.getNodes()) {
        n->getProcessor()->removeListener (this);
        if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor())) {
            if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode)  permInNode = n;
            if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode) permOutNode = n;
            continue;
        }
        int op = (int) n->properties.getWithDefault ("ownerPreset", -1);
        if (op >= 0 || op == -999)
            continue;
        if ((int) n->properties.getWithDefault ("globalSpilloverId", 0) <= 0)
            localNodesToRemove.push_back (n->nodeID);
    }
    liveView.clearEmbeddedLooper();
    {
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        for (const auto& c : mainGraph.getConnections()) mainGraph.removeConnection (c);
        for (auto id : localNodesToRemove) mainGraph.removeNode (id);
        ensurePermanentRigIoNodes();
    }
    for (auto* n : mainGraph.getNodes()) {
        if (auto* io = dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor())) {
            if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode)  permInNode = n;
            if (io->getType() == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode) permOutNode = n;
        }
    }
    int numIn  = std::max (2, graphCanvas.activeInputNames.size());
    int numOut = std::max (2, graphCanvas.activeOutputNames.size());
    mainGraph.setPlayConfigDetails (numIn, numOut, mainGraph.getSampleRate(), mainGraph.getBlockSize());

    std::map<int, juce::AudioProcessorGraph::NodeID> idMap; bool hasIn = (permInNode != nullptr), hasOut = (permOutNode != nullptr);
    std::set<int> seenGlobalIdsInXml;
    for (auto* nx : px.getChildIterator()) if (nx->hasTagName ("NODE")) {
        int oldUid = nx->getIntAttribute ("uid");
        bool isXmlSp = nx->getBoolAttribute ("spillover", false) || nx->getBoolAttribute ("globalOnly", false);
        int gId = nx->getIntAttribute ("globalSpilloverId", isXmlSp ? oldUid : 0);
        if (gId > 0) {
            if (seenGlobalIdsInXml.count (gId) > 0) {
                for (auto* existing : mainGraph.getNodes())
                    if ((int) existing->properties.getWithDefault ("globalSpilloverId", 0) == gId)
                        { idMap[oldUid] = existing->nodeID; break; }
                continue;
            }
            seenGlobalIdsInXml.insert (gId);
        }
        juce::AudioProcessorGraph::Node::Ptr node = nullptr;
        bool isInternalIn  = (nx->getFirstChildElement() != nullptr && nx->getFirstChildElement()->getStringAttribute ("name") == "Audio Input");
        bool isInternalOut = (nx->getFirstChildElement() != nullptr && nx->getFirstChildElement()->getStringAttribute ("name") == "Audio Output");
        if (nx->hasAttribute ("io") || isInternalIn || isInternalOut) {
            auto t = nx->hasAttribute ("io") ? (juce::AudioProcessorGraph::AudioGraphIOProcessor::IODeviceType) nx->getIntAttribute ("io")
                                             : (isInternalIn ? juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode : juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode);
            node = (t == juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode) ? permInNode : permOutNode;
        } else if (gId > 0) {
            for (auto* existing : mainGraph.getNodes())
                if ((int) existing->properties.getWithDefault ("globalSpilloverId", 0) == gId)
                    { node = existing; break; }
        }
        bool reusedGlobalNode = (node != nullptr);
        auto reqId = (oldUid > 0 && mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID ((juce::uint32) oldUid)) == nullptr)
                         ? juce::AudioProcessorGraph::NodeID ((juce::uint32) oldUid)
                         : juce::AudioProcessorGraph::NodeID (allocateNextLocalNodeUID());
        if (!reusedGlobalNode) {
            for (auto* existing : mainGraph.getNodes()) {
                if ((int) existing->properties.getWithDefault ("ownerPreset", -1) == activeP
                    && (int) existing->properties.getWithDefault ("pooledUid", -1) == oldUid) {
                    node = existing;
                    reusedGlobalNode = true;
                    if (auto* fx = dynamic_cast<FxLoopProcessor*> (node->getProcessor())) {
                        auto* dev = deviceManager.getCurrentAudioDevice();
                        fx->availInNames  = (dev && !dev->getInputChannelNames().isEmpty())  ? dev->getInputChannelNames()  : graphCanvas.activeInputNames;
                        fx->availOutNames = (dev && !dev->getOutputChannelNames().isEmpty()) ? dev->getOutputChannelNames() : graphCanvas.activeOutputNames;
                    }
                    break;
                }
            }
        }
        if (!reusedGlobalNode) {
            auto addNativeLocked = [&](std::unique_ptr<juce::AudioProcessor> p) {
                const juce::ScopedLock sl (mainGraph.getCallbackLock());
                return mainGraph.addNode (std::move (p), reqId);
            };
            if (nx->getStringAttribute ("type") == "MIXER")   node = addNativeLocked (std::make_unique<ParallelMixProcessor> (nx->getBoolAttribute ("stereo", true)));
            else if (nx->getStringAttribute ("type") == "MIDIMSG") node = addNativeLocked (std::make_unique<MidiMessageProcessor>());
            else if (nx->getStringAttribute ("type") == "FXLOOP") {
                auto fx = std::make_unique<FxLoopProcessor> (nx->getBoolAttribute ("stereo", true));
                auto* dev = deviceManager.getCurrentAudioDevice();
                fx->availInNames  = (dev && !dev->getInputChannelNames().isEmpty())  ? dev->getInputChannelNames()  : graphCanvas.activeInputNames;
                fx->availOutNames = (dev && !dev->getOutputChannelNames().isEmpty()) ? dev->getOutputChannelNames() : graphCanvas.activeOutputNames;
                node = addNativeLocked (std::move (fx));
            } else if (nx->getStringAttribute ("type") == "FEEDBACK") node = addNativeLocked (std::make_unique<FeedbackProcessor> (nx->getBoolAttribute ("stereo", true)));
            else if (nx->getStringAttribute ("type") == "ULTRAFEEDBACK") node = addNativeLocked (std::make_unique<UltraFeedbackProcessor> (nx->getBoolAttribute ("stereo", true)));
            else if (nx->getStringAttribute ("type") == "GATE") node = addNativeLocked (std::make_unique<NoiseGateProcessor> (nx->getBoolAttribute ("stereo", true)));
            else if (nx->getStringAttribute ("type") == "EQ9") node = addNativeLocked (std::make_unique<ParametricEq9Processor> (nx->getBoolAttribute ("stereo", true)));
        else if (nx->getStringAttribute ("type") == "ABBOX") node = addNativeLocked (std::make_unique<ABBoxProcessor> (nx->getBoolAttribute ("stereo", true), nx->getBoolAttribute ("reverse", false)));
        else if (nx->getStringAttribute ("type") == "PANBOX") node = addNativeLocked (std::make_unique<PanBoxProcessor>());
        else if (nx->getStringAttribute ("type") == "MATRIXMIXER") node = addNativeLocked (std::make_unique<MatrixMixerProcessor> (nx->getBoolAttribute ("stereo", false), nx->getBoolAttribute ("reverse", false)));
        else if (nx->getStringAttribute ("type") == "CLICK") {
            auto ck = std::make_unique<ClickProcessor>();
            ck->tempoPtr = &waveEngine.tempoEngine;
            node = addNativeLocked (std::move (ck));
        }
        else if (nx->getStringAttribute ("type") == "BACKINGTRACK") {
            auto bt = std::make_unique<BackingTrackProcessor>();
            bt->tempoPtr = &waveEngine.tempoEngine;
            bt->sectionSyncPtr = &waveEngine.sectionSyncBus;
            node = addNativeLocked (std::move (bt));
        }
        else if (nx->getStringAttribute ("type") == "LOOPER6") {
            auto lp = std::make_unique<Looper6Processor>();
            lp->tempoPtr = &waveEngine.tempoEngine;
            lp->sectionSyncPtr = &waveEngine.sectionSyncBus;
            lp->setReservedSystemChannel (midiBridge.systemChannel);
            node = addNativeLocked (std::move (lp));
        }
            else if (auto* dXml = nx->getFirstChildElement()) {
                juce::PluginDescription desc;
                if (desc.loadFromXml (*dXml)) {
                    juce::String err;
                    auto inst = formatManager.createPluginInstance (desc, mainGraph.getSampleRate(), mainGraph.getBlockSize(), err);
                    if (inst == nullptr) {
                        const juce::PluginDescription* bestMatch = nullptr;
                        for (const auto& candidate : knownPlugins.getTypes()) {
                            if (candidate.name.equalsIgnoreCase (desc.name)) {
                                bestMatch = &candidate;
                                if (candidate.pluginFormatName == "VST3") break;
                            }
                        }
                        if (bestMatch != nullptr)
                            inst = formatManager.createPluginInstance (*bestMatch, mainGraph.getSampleRate(), mainGraph.getBlockSize(), err);
                    }
                    if (inst != nullptr) {
                        const juce::ScopedLock sl (mainGraph.getCallbackLock());
                        node = mainGraph.addNode (std::move (inst), reqId);
                    } else {
                        juce::MemoryBlock savedState;
                        savedState.fromBase64Encoding (nx->getStringAttribute ("state"));
                        const juce::ScopedLock sl (mainGraph.getCallbackLock());
                        node = mainGraph.addNode (std::make_unique<MissingPluginProcessor> (
                            desc.name.isNotEmpty() ? desc.name : "Missing Plugin",
                            desc.numInputChannels, desc.numOutputChannels, dXml, savedState), reqId);
                    }
                }
            }
        }

        if (node != nullptr) {
            idMap[oldUid] = node->nodeID;
            idMap[(int) node->nodeID.uid] = node->nodeID;
            if (!reusedGlobalNode && gId <= 0
                && dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor()) == nullptr) {
                node->properties.set ("ownerPreset", activeP);
                node->properties.set ("pooledUid", oldUid);
            }
            node->properties.set ("globalSpilloverId", gId);
            node->properties.set ("x", nx->getIntAttribute ("x", 120));
            node->properties.set ("y", nx->getIntAttribute ("y", 120));
            int xmlCC  = nx->getIntAttribute ("bypassCC", -1);
            int xmlBlk = nx->getIntAttribute ("famcBlockId", 0);
            int xmlXY  = nx->getIntAttribute ("famcXY", 0);
            if (gId <= 0 || !reusedGlobalNode || xmlCC >= 0)
                node->properties.set ("bypassCC", xmlCC);
            if (gId <= 0 || !reusedGlobalNode || xmlBlk > 0) {
                node->properties.set ("famcBlockId", xmlBlk);
                node->properties.set ("famcXY", xmlXY);
            }
            node->properties.set ("color", nx->getStringAttribute ("color", "ff4ea8de"));
int fGId = nx->getIntAttribute ("midiFollowGlobalId", 0);
juce::uint32 oldFUid = (juce::uint32) nx->getIntAttribute ("midiFollowLocalUid", 0);
if (gId > 0 && reusedGlobalNode && fGId <= 0)
    fGId = (int) node->properties.getWithDefault ("midiFollowGlobalId", 0);
juce::uint32 newFUid = (oldFUid > 0 && idMap.count ((int) oldFUid)) ? idMap[(int) oldFUid].uid : oldFUid;
node->properties.set ("midiFollowGlobalId", fGId);
node->properties.set ("midiFollowLocalUid", (int) newFUid);

            bool isSp = nx->getBoolAttribute ("spillover", false);
            bool isGlb = nx->getBoolAttribute ("globalOnly", false);
            bool isByp = nx->getBoolAttribute ("byp");
            node->properties.set ("spillover", isSp);
            node->properties.set ("globalOnly", isGlb);
            bool nextSpillByp = (isSp && isByp);
            node->properties.set ("spillBypassed", nextSpillByp);
            waveEngine.setNodeSpillBypassed (node->nodeID.uid, nextSpillByp);
            node->setBypassed (isSp ? false : isByp);
            if (!skipConnections)
                if (auto* md = dynamic_cast<MidiMessageProcessor*> (node->getProcessor())) {
                    if (!isByp) md->triggerOn(); else md->triggerOff();
                }
            if (!reusedGlobalNode) {
                juce::MemoryBlock mb;
                if (mb.fromBase64Encoding (nx->getStringAttribute ("state")) && mb.getSize() > 0) {
                    node->getProcessor()->setStateInformation (mb.getData(), (int) mb.getSize());
                    lastAppliedPluginState[node->nodeID.uid] = mb;
                }
            }
        }
    }

    std::set<juce::uint32> validLoadedNodeUIDs;
    for (const auto& kv : idMap) validLoadedNodeUIDs.insert (kv.second.uid);
    std::vector<juce::AudioProcessorGraph::NodeID> stalePoolNodes;
    for (auto* n : mainGraph.getNodes()) {
        if ((int) n->properties.getWithDefault ("ownerPreset", -1) == activeP
            && validLoadedNodeUIDs.count (n->nodeID.uid) == 0)
            stalePoolNodes.push_back (n->nodeID);
    }
    if (!stalePoolNodes.empty()) {
        liveView.clearEmbeddedLooper();
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        for (auto id : stalePoolNodes) mainGraph.removeNode (id);
    }

    auto remapUid = [&idMap](juce::uint32& uid) { auto it = idMap.find ((int) uid); if (it != idMap.end()) uid = it->second.uid; };
    auto& pr = matrixStore.activePreset();
    for (auto& sc : pr.scenes) {
        for (auto& st : sc.nodeStates) remapUid (st.nodeUID);
        for (auto& cn : sc.connections) { remapUid (cn.srcUID); remapUid (cn.dstUID); }
        for (auto& mod : sc.modifiers) remapUid (mod.nodeUID);
    }
    if (juce::isPositiveAndBelow (activeP, 128)) {
        for (auto& kv : tempLiveScenesByPreset[(size_t) activeP]) {
            for (auto& st : kv.second.nodeStates) remapUid (st.nodeUID);
            for (auto& cn : kv.second.connections) { remapUid (cn.srcUID); remapUid (cn.dstUID); }
            for (auto& mod : kv.second.modifiers) remapUid (mod.nodeUID);
        }
    }
    for (auto& grp : pr.groups) for (auto& mUid : grp.memberUIDs) remapUid (mUid);
    for (auto& mod : pr.modifiers) remapUid (mod.nodeUID);
    for (auto& pb : pr.pedalboardItems) if (!pb.isGlobal) remapUid (pb.localNodeUID);
    if (!hasIn)  { auto n = mainGraph.addNode (std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor> (juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode));  n->properties.set ("x", 40);  n->properties.set ("y", 240); }
    if (!hasOut) { auto n = mainGraph.addNode (std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor> (juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode)); n->properties.set ("x", 940); n->properties.set ("y", 240); }

    for (auto* n : mainGraph.getNodes()) {
        bool isAlreadyPrepared = ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0)
                              || ((int) n->properties.getWithDefault ("ownerPreset", -1) >= 0)
                              || (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr);
        if (!isAlreadyPrepared) {
            n->getProcessor()->setRateAndBufferSizeDetails (mainGraph.getSampleRate(), mainGraph.getBlockSize());
            n->getProcessor()->prepareToPlay (mainGraph.getSampleRate(), mainGraph.getBlockSize());
        }
    }
    if (!skipConnections) {
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        for (auto* cx : px.getChildIterator()) if (cx->hasTagName ("CONN"))
            if (idMap.count (cx->getIntAttribute ("src")) && idMap.count (cx->getIntAttribute ("dst")))
                mainGraph.addConnection ({ { idMap[cx->getIntAttribute ("src")], cx->getIntAttribute ("srcCh") }, { idMap[cx->getIntAttribute ("dst")], cx->getIntAttribute ("dstCh") } });
        waveEngine.rebuildSchedule();
    }
    attachProcessorListeners();
for (auto* n : mainGraph.getNodes()) {
    if (dynamic_cast<MidiMessageProcessor*> (n->getProcessor()) == nullptr) continue;
    int fGId = (int) n->properties.getWithDefault ("midiFollowGlobalId", 0);
    juce::uint32 fUid = (juce::uint32) (int) n->properties.getWithDefault ("midiFollowLocalUid", 0);
    juce::String resolvedLbl;
    for (auto* cand : mainGraph.getNodes()) {
        if (cand == nullptr) continue;
        int gId = (int) cand->properties.getWithDefault ("globalSpilloverId", 0);
        if (fGId > 0 && gId == fGId) { resolvedLbl = cand->getProcessor()->getName(); break; }
        int ownerP = (int) cand->properties.getWithDefault ("ownerPreset", -1);
        if (fGId <= 0 && gId <= 0 && (ownerP < 0 || ownerP == activeP) && cand->nodeID.uid == fUid) {
            resolvedLbl = cand->getProcessor()->getName(); break;
        }
    }
    n->properties.set ("midiFollowLabel", resolvedLbl);
}

    graphCanvas.rebuildBlocks();
    if (!skipConnections) {
        syncAudioChannelsFromDevice();
        syncAllSlotsToController (true);
    }
}

void MainComponent::savePresetToMemory (int idx)
{
    int pIdx = juce::jlimit (0, 127, idx);
    graphCanvas.syncBlockStates();
    for (auto* n : mainGraph.getNodes()) {
        bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr);
        bool isSp = ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0 || (bool) n->properties.getWithDefault ("spillover", false));
        int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
        if (ownerP == -999) continue;
        if (!isIO && !isSp && (ownerP == -1 || ownerP == pIdx)) {
            n->properties.set ("ownerPreset", pIdx);
            n->properties.set ("pooledUid", (int) n->nodeID.uid);
        }
    }
    auto& pr = matrixStore.presets[(size_t) pIdx];
    pr.isConfigured = true;
    pr.graphStateXml = serializeCurrentGraphToXml();
    tempLivePresetGraphs[(size_t) pIdx].reset();
    tempLiveScenesByPreset[(size_t) pIdx].clear();
}

/**
 * @brief Switches instantaneously to preset idx using pre-warmed nodes in mainGraph.
 *        Temporarily forces sceneRevert = true during the technical recallScene(0) pass
 *        when initialSceneIdx > 0 so Scene-Revert-OFF drafts of initSc are never clobbered.
 */
void MainComponent::loadPresetFromMemory (int idx, int initialSceneIdx)
{
    int targetPreset = juce::jlimit (0, 127, idx);
    int oldPreset = matrixStore.currentPreset;
    juce::int64 nowMs = juce::Time::currentTimeMillis();
    bool isSecondRecallOfSamePreset = (targetPreset == oldPreset && (nowMs - lastPresetRecallMs) > 600);
    lastPresetRecallMs = nowMs;

    if (targetPreset == oldPreset && !isSecondRecallOfSamePreset)
        return;

    if (isSecondRecallOfSamePreset) {
        tempLivePresetGraphs[(size_t) targetPreset].reset();
        tempLiveScenesByPreset[(size_t) targetPreset].clear();
    } else if (targetPreset != oldPreset) {
        undoStack.clear();
        redoStack.clear();
        graphCanvas.syncBlockStates();

        if (!matrixStore.sceneRevert) {
            captureCurrentScene (false);
            tempLivePresetGraphs[(size_t) oldPreset] = serializeCurrentGraphToXml();
        } else {
            tempLivePresetGraphs[(size_t) oldPreset].reset();
            tempLiveScenesByPreset[(size_t) oldPreset].clear();
        }

        for (auto* n : mainGraph.getNodes()) {
            bool isIO = (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr);
            bool isSp = ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0);
            int curOwner = (int) n->properties.getWithDefault ("ownerPreset", -1);
            if (!isIO && !isSp && curOwner < 0 && curOwner != -999) {
                n->properties.set ("ownerPreset", oldPreset);
                n->properties.set ("pooledUid", (int) n->nodeID.uid);
            }
        }
    }

    matrixStore.currentPreset = targetPreset;
    loadingPresetPoolIdx = targetPreset;
    int maxSc = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) ? 7 : 127;
    int initSc = juce::jlimit (0, maxSc, initialSceneIdx);

    auto& pr = matrixStore.activePreset();
    bool hasTempLiveGraph = (!matrixStore.sceneRevert && tempLivePresetGraphs[(size_t) targetPreset] != nullptr);
    const juce::XmlElement* xmlToLoad = hasTempLiveGraph
                                          ? tempLivePresetGraphs[(size_t) targetPreset].get()
                                          : pr.graphStateXml.get();
    const auto& liveScMap = tempLiveScenesByPreset[(size_t) targetPreset];
    const auto& effectiveInitSc = (!matrixStore.sceneRevert && liveScMap.count (initSc) > 0)
                                    ? liveScMap.at (initSc)
                                    : pr.scenes[(size_t) initSc];
    bool hasConfiguredScene = (effectiveInitSc.isConfigured && !effectiveInitSc.connections.empty());
    if (pr.isConfigured && xmlToLoad != nullptr) loadGraphFromXml (*xmlToLoad, false);
    else initDefaultGraph();
    loadingPresetPoolIdx = -1;

    sceneMenu.setSelectedId (initSc + 1, juce::dontSendNotification);
    refreshSceneMenuLabels();
    for (auto* n : mainGraph.getNodes())
        if (!RigBlockComponent::isNodeGlobalRig (n))
            lastAppliedPluginState.erase (n->nodeID.uid);
    if (initSc != 0) {
        bool prevRev = matrixStore.sceneRevert;
        matrixStore.sceneRevert = true;
        recallScene (0);
        matrixStore.sceneRevert = prevRev;
    }
    matrixStore.currentScene = initSc;
    recallScene (initSc);
    if (hasConfiguredScene) {
        graphCanvas.updateBlockVisibility();
        syncAllSlotsToController (true);
    }
    if (isSecondRecallOfSamePreset && midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
        sendFamcBlocksMapOnly (true);
        midiBridge.sendSceneOnlyToFamc (midiMerger, initSc);
    }
    if (pedalboardView.isVisible())
        pedalboardView.notifySceneOrPresetChanged (true);
}
void MainComponent::renameCurrentPreset()
{
    int idx = matrixStore.currentPreset;
    auto* aw = new juce::AlertWindow ("Rename Preset " + juce::String (idx + presetDisplayOffset).paddedLeft ('0', 3), "Enter new preset name:", juce::MessageBoxIconType::NoIcon);
    aw->addTextEditor ("name", matrixStore.activePreset().name, "Preset Name:");
    aw->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey)); aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    aw->enterModalState (true, juce::ModalCallbackFunction::create ([this, aw, idx](int res) {
        if (res == 1) {
            juce::String newName = aw->getTextEditorContents ("name").trim();
            if (newName.isNotEmpty()) {
                pushUndoSnapshot();
                matrixStore.presets[(size_t) idx].name = newName;
                refreshOpenWindowTitles();
                refreshPresetMenuLabels();
                midiBridge.sendFamcDirtyNotify (midiMerger);
                syncAllSlotsToController (false);
            }
        }
        delete aw;
    }));
}
void MainComponent::refreshOpenWindowTitles()
{
    for (auto* w : openWindows) {
        if (auto* targetNode = mainGraph.getNodeForId (w->ownerNodeID)) {
            int ownerP = (int) targetNode->properties.getWithDefault ("ownerPreset", -1);
            bool isGlob = RigBlockComponent::isNodeGlobalRig (targetNode);
            int targetP = isGlob ? matrixStore.currentPreset : juce::jlimit (0, 127, ownerP >= 0 ? ownerP : matrixStore.currentPreset);

            int dispIdx = 1;
            bool foundIdx = false;
            for (auto* n : mainGraph.getNodes()) {
                if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr) continue;
                if (RigBlockComponent::isNodeGlobalRig (n)) {
                    if (n->nodeID == w->ownerNodeID) { foundIdx = true; break; }
                    ++dispIdx;
                }
            }
            if (!foundIdx) {
                for (auto* n : mainGraph.getNodes()) {
                    if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr) continue;
                    if (RigBlockComponent::isNodeGlobalRig (n)) continue;
                    int op = (int) n->properties.getWithDefault ("ownerPreset", -1);
                    if (op >= 0 && op != targetP) continue;
                    if (n->nodeID == w->ownerNodeID) { foundIdx = true; break; }
                    ++dispIdx;
                }
            }
            if (!foundIdx) dispIdx = (int) w->ownerNodeID.uid;

            juce::String contextTag = isGlob ? "Global" : matrixStore.presets[(size_t) targetP].name;
            w->setName (targetNode->getProcessor()->getName() + " [" + contextTag + " - #" + juce::String (dispIdx) + "]");
        }
    }
}

void MainComponent::refreshPresetMenuLabels()
{
    for (int i = 0; i < 128; ++i) presetMenu.changeItemText (i + 1, juce::String (i + presetDisplayOffset).paddedLeft ('0', 3) + " - " + matrixStore.presets[(size_t) i].name);
    int cur = matrixStore.currentPreset;
    presetMenu.setText (juce::String (cur + presetDisplayOffset).paddedLeft ('0', 3) + " - " + matrixStore.presets[(size_t) cur].name, juce::dontSendNotification);
    presetTreePanel.rebuildRows (true);
    refreshGroupsWindow();
}

void MainComponent::renameCurrentScene()
{
    int pIdx = matrixStore.currentPreset, sIdx = matrixStore.currentScene;
    auto* aw = new juce::AlertWindow ("Rename Scene " + juce::String (sIdx + 1).paddedLeft ('0', 3), "Enter new scene name:", juce::MessageBoxIconType::NoIcon);
    aw->addTextEditor ("name", matrixStore.activeScene().name, "Scene Name:");
    aw->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey)); aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    aw->enterModalState (true, juce::ModalCallbackFunction::create ([this, aw, pIdx, sIdx](int res) {
        if (res == 1) {
            juce::String newName = aw->getTextEditorContents ("name").trim();
            if (newName.isNotEmpty()) {
                pushUndoSnapshot();
                auto& scene = matrixStore.presets[(size_t) pIdx].scenes[(size_t) sIdx];
                scene.name = newName; scene.isConfigured = true; scene.isUsedInSidebar = true;
                refreshSceneMenuLabels(); syncAllSlotsToController (false);
            }
        }
        delete aw;
    }));
}
void MainComponent::setSceneDefaultBpm()
{
    int pIdx = matrixStore.currentPreset, sIdx = matrixStore.currentScene;
    float curDef = matrixStore.presets[(size_t) pIdx].scenes[(size_t) sIdx].defaultBpm;
    int liveBpm  = juce::roundToInt (waveEngine.tempoEngine.bpm.load (std::memory_order_relaxed));
    auto* aw = new juce::AlertWindow ("Scene " + juce::String (sIdx + 1).paddedLeft ('0', 3) + " Initial BPM",
                                      "Set initial BPM for this scene (40 - 300), or 0 to keep current / Tap tempo:",
                                      juce::MessageBoxIconType::NoIcon);
    aw->addTextEditor ("bpm", curDef >= 40.0f ? juce::String (curDef, 1) : juce::String (liveBpm), "BPM (0 = Unassigned):");
    aw->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
    aw->addButton ("Clear (0)", 2);
    aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    aw->enterModalState (true, juce::ModalCallbackFunction::create ([this, aw, pIdx, sIdx](int res) {
        if (res == 1 || res == 2) {
            pushUndoSnapshot();
            auto& scene = matrixStore.presets[(size_t) pIdx].scenes[(size_t) sIdx];
            float val = (res == 2) ? 0.0f : aw->getTextEditorContents ("bpm").trim().getFloatValue();
            scene.defaultBpm = (val >= 40.0f && val <= 300.0f) ? val : 0.0f;
            scene.isConfigured = true;
            if (scene.defaultBpm >= 40.0f)
                waveEngine.tempoEngine.bpm.store ((double) scene.defaultBpm, std::memory_order_relaxed);
        }
        delete aw;
    }));
}

void MainComponent::refreshSceneMenuLabels()
{
    int maxSc = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) ? 8 : 128;
    auto& pr = matrixStore.activePreset(); liveView.padSceneNames.clear();
    sceneMenu.clear (juce::dontSendNotification);
    for (int i = 0; i < maxSc; ++i) {
        sceneMenu.addItem (juce::String (i + 1).paddedLeft ('0', 3) + " - " + pr.scenes[(size_t) i].name, i + 1);
        liveView.padSceneNames.add (pr.scenes[(size_t) i].name);
    }
    if (matrixStore.currentScene >= maxSc) matrixStore.currentScene = 0;
    int cur = matrixStore.currentScene;
    sceneMenu.setSelectedId (cur + 1, juce::dontSendNotification);
    liveView.maxScenes = maxSc;
    liveView.sceneNum = cur;
    liveView.refreshScenePads();
    presetTreePanel.maxScenesPerPreset = maxSc;
    presetTreePanel.rebuildRows (true);
    refreshGroupsWindow();
}

void MainComponent::applySyncModeConstraints()
{
    graphCanvas.controllerSyncMode = midiBridge.syncMode;
    graphCanvas.syncBlockStates();
    refreshSceneMenuLabels();
    if (matrixStore.currentScene >= liveView.maxScenes) recallScene (0);
    syncAllSlotsToController (true);
}

void MainComponent::syncAllSlotsToController (bool isPresetLoad)
{
    if (midiBridge.syncMode != MidiSyncBridge::SyncFAMC)
        midiBridge.sendStateToController (midiMerger, matrixStore.currentPreset, matrixStore.activePreset().name, matrixStore.currentScene, matrixStore.activeScene().name, isPresetLoad);
    if (midiBridge.syncMode == MidiSyncBridge::SyncRigMatrix) {
        for (auto* n : mainGraph.getNodes()) {
            int cc = (int) n->properties.getWithDefault ("bypassCC", -1);
            if (cc >= 0)
                midiBridge.sendSlotStatusToController (midiMerger, cc, !n->isBypassed(), n->properties.getWithDefault ("color", "ff4ea8de").toString(), n->getProcessor()->getName());
        }
    } else if (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) {
        std::set<juce::uint32> wiredNodeUIDs;
        for (const auto& c : mainGraph.getConnections()) {
            wiredNodeUIDs.insert (c.source.nodeID.uid);
            wiredNodeUIDs.insert (c.destination.nodeID.uid);
        }
        auto isNodeExposedToFamc = [this, &wiredNodeUIDs](juce::AudioProcessorGraph::Node* n) -> bool {
            if (n == nullptr) return false;
            if (dynamic_cast<MidiMessageProcessor*> (n->getProcessor()) != nullptr) {
                int followGId = (int) n->properties.getWithDefault ("midiFollowGlobalId", 0);
                juce::uint32 followUid = (juce::uint32) (int) n->properties.getWithDefault ("midiFollowLocalUid", 0);
                if (followGId <= 0 && followUid == 0) return true;
                for (auto* cand : mainGraph.getNodes()) {
                    if (cand == nullptr) continue;
                    int gId = (int) cand->properties.getWithDefault ("globalSpilloverId", 0);
                    if (followGId > 0 && gId == followGId)
                        return wiredNodeUIDs.count (cand->nodeID.uid) > 0;
                    int ownerP = (int) cand->properties.getWithDefault ("ownerPreset", -1);
                    if (followGId <= 0 && gId <= 0 && (ownerP < 0 || ownerP == matrixStore.currentPreset) && cand->nodeID.uid == followUid)
                        return wiredNodeUIDs.count (cand->nodeID.uid) > 0;
                }
                return false;
            }
            return wiredNodeUIDs.count (n->nodeID.uid) > 0;
        };

        std::map<int, FamcBlockRuntimeState> presentBlocks;
        for (const auto& mod : matrixStore.activePreset().modifiers)
            if (mod.famcBlockId > 0)
                if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID))) {
                    if (!isNodeExposedToFamc (n)) continue;
                    auto& params = n->getProcessor()->getParameters();
                    if (mod.paramIndex >= 0 && mod.paramIndex < params.size()) {
                        float v = params[mod.paramIndex]->getValue();
                        bool isOn = (mod.maxVal >= mod.minVal)
                                        ? (v >= (mod.minVal + mod.maxVal) * 0.5f)
                                        : (v <= (mod.minVal + mod.maxVal) * 0.5f);
                        auto& st = presentBlocks[mod.famcBlockId];
                        if (mod.famcXY == 1) {
                            st.isY = isOn;
                            famcLastIsY[mod.famcBlockId] = isOn;
                        } else if (isOn) {
                            st.active = true;
                        }
                    }
                }
        for (auto* n : mainGraph.getNodes()) {
            bool isGlobal = RigBlockComponent::isNodeGlobalRig (n);
            int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
            if (!isGlobal && ownerP >= 0 && ownerP != matrixStore.currentPreset) continue;
            if (!isNodeExposedToFamc (n)) continue;
            int fId = (int) n->properties.getWithDefault ("famcBlockId", 0);
            if (fId > 0) {
                int fXY = (int) n->properties.getWithDefault ("famcXY", 0);
                bool isOn = !RigBlockComponent::isNodeBypassedOrSpilling (n);
                auto& st = presentBlocks[fId];
                if (fXY == 1) {
                    st.isY = isOn;
                    famcLastIsY[fId] = isOn;
                } else if (isOn) {
                    st.active = true;
                }
            }
        }
        midiBridge.sendStateToController (midiMerger, matrixStore.currentPreset, matrixStore.activePreset().name, matrixStore.currentScene, matrixStore.activeScene().name, isPresetLoad);
        if (!isPresetLoad)
            midiBridge.sendFamcDirtyNotify (midiMerger);
    }
}
void MainComponent::showPresetOrganizer()
{
    if (!matrixStore.sceneRevert) {
        juce::AlertWindow::showOkCancelBox (juce::MessageBoxIconType::InfoIcon,
            "Organize Presets",
            "Scene Revert is currently OFF.\nOpening the Setlist Manager will commit any live edits to the active Scene and Preset in memory before copying or reordering.\n\nContinue?",
            "Continue", "Cancel", this,
            juce::ModalCallbackFunction::create ([this](int res) {
                if (res == 1) {
                    bool prevRev = matrixStore.sceneRevert;
                    matrixStore.sceneRevert = true;
                    showPresetOrganizer();
                    matrixStore.sceneRevert = prevRev;
                }
            }));
        return;
    }
    captureCurrentScene(); savePresetToMemory (matrixStore.currentPreset);
    struct OrganizerModal : public juce::Component, public juce::TableListBoxModel, public juce::DragAndDropContainer, public juce::DragAndDropTarget
    {
        RigMatrixStore& store;
        juce::AudioProcessorGraph& graphRef;
        int offset;
        std::function<void (int pastedPresetIdx)> onSyncUI;
        juce::TableListBox table { {}, this };
        juce::Label clipLbl { {}, "Drag & drop rows to reorder setlist, or select a preset to Copy / Paste:" };
        juce::TextButton copyBtn { "Copy" }, pasteBtn { "Paste" }, swapBtn { "Swap" }, renBtn { "Rename" }, clearBtn { "Clear" };
        int clipboardIdx = -1;
        int dropInsertRow = -1;

        OrganizerModal (RigMatrixStore& st, juce::AudioProcessorGraph& g, int off, std::function<void (int pastedPresetIdx)> syncCb)
            : store (st), graphRef (g), offset (off), onSyncUI (std::move (syncCb))
        {
            table.getHeader().addColumn ("#", 1, 56, 56, 56, juce::TableHeaderComponent::notSortable);
            table.getHeader().addColumn ("Preset Name", 2, 310, 150, 600, juce::TableHeaderComponent::notSortable);
            table.getHeader().addColumn ("Status", 3, 145, 100, 220, juce::TableHeaderComponent::notSortable);
            table.setRowHeight (25);
            table.setColour (juce::TableListBox::backgroundColourId, juce::Colour (0xff121419));
            table.selectRow (store.currentPreset);
            table.scrollToEnsureRowIsOnscreen (store.currentPreset);
            addAndMakeVisible (table);

            clipLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
            clipLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
            addAndMakeVisible (clipLbl);

            copyBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            copyBtn.onClick = [this]() {
                int sel = table.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, 128)) { clipboardIdx = sel; updateClipboardLabel(); }
            };

            pasteBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
            pasteBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
            pasteBtn.onClick = [this]() {
                int dst = table.getSelectedRow();
                if (!juce::isPositiveAndBelow (clipboardIdx, 128) || !juce::isPositiveAndBelow (dst, 128) || clipboardIdx == dst)
                    return;

                int srcIdx = clipboardIdx;
                juce::String dstLabel = juce::String (dst + offset).paddedLeft ('0', 3) + " - " + store.presets[(size_t) dst].name;
                juce::String srcLabel = juce::String (srcIdx + offset).paddedLeft ('0', 3) + " - " + store.presets[(size_t) srcIdx].name;
                juce::Component::SafePointer<OrganizerModal> safeThis (this);

                juce::AlertWindow::showOkCancelBox (juce::MessageBoxIconType::WarningIcon,
                    "Overwrite Preset",
                    "You are about to overwrite preset \"" + dstLabel + "\" with the contents of \"" + srcLabel + "\".\nThis will also save your active Rig.\n\nAre you sure?",
                    "Overwrite & Save", "Cancel", this,
                    juce::ModalCallbackFunction::create ([safeThis, srcIdx, dst](int res) {
                        if (res != 1 || safeThis == nullptr) return;
                        auto& targetPr = safeThis->store.presets[(size_t) dst];
                        targetPr.copyFrom (safeThis->store.presets[(size_t) srcIdx]);
                        if (targetPr.graphStateXml != nullptr) {
                            int nextUid = 102;
                            for (const auto& pr : safeThis->store.presets)
                                if (pr.graphStateXml != nullptr)
                                    for (auto* nx : pr.graphStateXml->getChildIterator())
                                        if (nx->hasTagName ("NODE"))
                                            nextUid = std::max (nextUid, nx->getIntAttribute ("uid", 0) + 1);
                            std::map<int, int> remap;
                            for (auto* nx : targetPr.graphStateXml->getChildIterator()) {
                                if (!nx->hasTagName ("NODE")) continue;
                                bool isSp = (nx->getIntAttribute ("globalSpilloverId", 0) > 0 || nx->getBoolAttribute ("spillover", false) || nx->getBoolAttribute ("globalOnly", false));
                                if (nx->hasAttribute ("io") || isSp) continue;
                                int oldU = nx->getIntAttribute ("uid", 0);
                                if (oldU > 0) { remap[oldU] = nextUid; nx->setAttribute ("uid", nextUid++); }
                            }
                            for (auto* cx : targetPr.graphStateXml->getChildIterator())
                                if (cx->hasTagName ("CONN")) {
                                    if (remap.count (cx->getIntAttribute ("src"))) cx->setAttribute ("src", remap[cx->getIntAttribute ("src")]);
                                    if (remap.count (cx->getIntAttribute ("dst"))) cx->setAttribute ("dst", remap[cx->getIntAttribute ("dst")]);
                                }
                            for (auto& sc : targetPr.scenes) {
                                for (auto& st : sc.nodeStates) if (remap.count ((int) st.nodeUID)) st.nodeUID = (juce::uint32) remap[(int) st.nodeUID];
                                for (auto& cn : sc.connections) {
                                    if (remap.count ((int) cn.srcUID)) cn.srcUID = (juce::uint32) remap[(int) cn.srcUID];
                                    if (remap.count ((int) cn.dstUID)) cn.dstUID = (juce::uint32) remap[(int) cn.dstUID];
                                }
                                for (auto& mod : sc.modifiers) if (remap.count ((int) mod.nodeUID)) mod.nodeUID = (juce::uint32) remap[(int) mod.nodeUID];
                            }
                            for (auto& grp : targetPr.groups) for (auto& mU : grp.memberUIDs) if (remap.count ((int) mU)) mU = (juce::uint32) remap[(int) mU];
                            for (auto& mod : targetPr.modifiers) if (remap.count ((int) mod.nodeUID)) mod.nodeUID = (juce::uint32) remap[(int) mod.nodeUID];
                            for (auto& pb : targetPr.pedalboardItems) if (!pb.isGlobal && remap.count ((int) pb.localNodeUID)) pb.localNodeUID = (juce::uint32) remap[(int) pb.localNodeUID];
                        }
                        safeThis->table.updateContent(); safeThis->table.repaint();
                        if (safeThis->onSyncUI) safeThis->onSyncUI (dst);
                    }));
            };

            swapBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2c5282));
            swapBtn.onClick = [this]() {
                int dst = table.getSelectedRow();
                if (juce::isPositiveAndBelow (clipboardIdx, 128) && juce::isPositiveAndBelow (dst, 128) && clipboardIdx != dst) {
                    PresetSlot tmp; tmp.copyFrom (store.presets[(size_t) clipboardIdx]);
                    store.presets[(size_t) clipboardIdx].copyFrom (store.presets[(size_t) dst]);
                    store.presets[(size_t) dst].copyFrom (tmp);
                    if (store.currentPreset == clipboardIdx) store.currentPreset = dst;
                    else if (store.currentPreset == dst) store.currentPreset = clipboardIdx;
                    clipboardIdx = -1; updateClipboardLabel();
                    table.updateContent(); table.repaint();
                    if (onSyncUI) onSyncUI (-1);
                }
            };

            renBtn.onClick = [this]() { promptRenameSelected(); };

            clearBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff6e2525));
            clearBtn.onClick = [this]() {
                int sel = table.getSelectedRow();
                if (!juce::isPositiveAndBelow (sel, 128)) return;
                juce::String lbl = juce::String (sel + offset).paddedLeft ('0', 3) + " - " + store.presets[(size_t) sel].name;
                juce::Component::SafePointer<OrganizerModal> safeThis (this);
                juce::AlertWindow::showOkCancelBox (juce::MessageBoxIconType::WarningIcon,
                    "Clear Preset",
                    "Are you sure you want to clear \"" + lbl + "\"?\nThis will reset all scenes and wiring in this slot.",
                    "Clear Preset", "Cancel", this,
                    juce::ModalCallbackFunction::create ([safeThis, sel](int res) {
                        if (res != 1 || safeThis == nullptr) return;
                        safeThis->store.presets[(size_t) sel] = PresetSlot();
                        safeThis->store.presets[(size_t) sel].name = "Preset " + juce::String (sel).paddedLeft ('0', 3);
                        safeThis->table.updateContent(); safeThis->table.repaint();
                        if (safeThis->onSyncUI) safeThis->onSyncUI (-1);
                    }));
            };


            addAndMakeVisible (copyBtn); addAndMakeVisible (pasteBtn);
            addAndMakeVisible (swapBtn); addAndMakeVisible (renBtn); addAndMakeVisible (clearBtn);
            updateClipboardLabel();
            setSize (560, 520);
        }
        void updateClipboardLabel()
        {
            bool hasClip = juce::isPositiveAndBelow (clipboardIdx, 128);
            pasteBtn.setEnabled (hasClip);
            swapBtn.setEnabled (hasClip);
            if (hasClip) {
                clipLbl.setText ("Copied: " + juce::String (clipboardIdx + offset).paddedLeft ('0', 3) + " - " + store.presets[(size_t) clipboardIdx].name, juce::dontSendNotification);
                clipLbl.setColour (juce::Label::textColourId, juce::Colour (0xffff9f1c));
            } else {
                clipLbl.setText ("Drag & drop rows to reorder setlist, or select a preset to Copy / Paste:", juce::dontSendNotification);
                clipLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
            }
        }

        void promptRenameSelected()
        {
            int sel = table.getSelectedRow();
            if (!juce::isPositiveAndBelow (sel, 128)) return;
            juce::Component::SafePointer<OrganizerModal> safeThis (this);
            auto* aw = new juce::AlertWindow ("Rename Preset " + juce::String (sel + offset).paddedLeft ('0', 3), "Enter preset name:", juce::MessageBoxIconType::NoIcon);
            aw->addTextEditor ("name", store.presets[(size_t) sel].name, "Name:");
            aw->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
            aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
            aw->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, aw, sel](int res) {
                if (res == 1 && safeThis != nullptr) {
                    juce::String txt = aw->getTextEditorContents ("name").trim();
                    if (txt.isNotEmpty()) {
                        safeThis->store.presets[(size_t) sel].name = txt;
                        safeThis->updateClipboardLabel();
                        safeThis->table.repaintRow (sel);
                        if (safeThis->onSyncUI) safeThis->onSyncUI (-1);
                    }
                }
                delete aw;
            }));
        }

        int getNumRows() override { return 128; }
        void cellDoubleClicked (int row, int, const juce::MouseEvent&) override { table.selectRow (row); promptRenameSelected(); }
        juce::var getDragSourceDescription (const juce::SparseSet<int>& selectedRows) override { return selectedRows.size() > 0 ? juce::var ("PRESET_ROW:" + juce::String (selectedRows[0])) : juce::var(); }
        bool isInterestedInDragSource (const SourceDetails& details) override { return details.description.toString().startsWith ("PRESET_ROW:"); }

        void itemDragMove (const SourceDetails& details) override
        {
            auto posInTable = table.getLocalPoint (this, details.localPosition);
            int y = posInTable.y - table.getHeaderHeight() + table.getViewport()->getViewPositionY();
            dropInsertRow = juce::jlimit (0, 128, juce::roundToInt ((float) y / 25.0f));
            repaint();
        }
        void itemDragExit (const SourceDetails&) override { dropInsertRow = -1; repaint(); }

        void itemDropped (const SourceDetails& details) override
        {
            int insertAt = dropInsertRow; dropInsertRow = -1; repaint();
            auto desc = details.description.toString();
            if (!desc.startsWith ("PRESET_ROW:")) return;
            int src = desc.fromFirstOccurrenceOf ("PRESET_ROW:", false, false).getIntValue();
            if (!juce::isPositiveAndBelow (src, 128) || insertAt < 0 || insertAt > 128) return;

            int dst = (insertAt > src) ? (insertAt - 1) : insertAt;
            if (src == dst) return;

            PresetSlot moved; moved.copyFrom (store.presets[(size_t) src]);
            if (src < dst) {
                for (int i = src; i < dst; ++i) store.presets[(size_t) i].copyFrom (store.presets[(size_t) (i + 1)]);
                if (store.currentPreset == src) store.currentPreset = dst;
                else if (store.currentPreset > src && store.currentPreset <= dst) store.currentPreset--;
            } else {
                for (int i = src; i > dst; --i) store.presets[(size_t) i].copyFrom (store.presets[(size_t) (i - 1)]);
                if (store.currentPreset == src) store.currentPreset = dst;
                else if (store.currentPreset >= dst && store.currentPreset < src) store.currentPreset++;
            }
            store.presets[(size_t) dst].copyFrom (moved);
            if (clipboardIdx == src) clipboardIdx = dst;

            table.selectRow (dst); table.updateContent(); table.repaint();
            updateClipboardLabel();
            if (onSyncUI) onSyncUI (-1);
        }
        void paintRowBackground (juce::Graphics& g, int row, int, int, bool isSelected) override
        {
            if (isSelected) g.fillAll (juce::Colour (0xff234561));
            else if (row == store.currentPreset) g.fillAll (juce::Colour (0xff1d2b38));
            else g.fillAll (row % 2 == 0 ? juce::Colour (0xff161920) : juce::Colour (0xff1b1f27));
        }

        void paintCell (juce::Graphics& g, int row, int col, int w, int h, bool) override
        {
            if (!juce::isPositiveAndBelow (row, 128)) return;
            const auto& pr = store.presets[(size_t) row];
            bool isActive = (row == store.currentPreset);

            if (col == 1) {
                g.setColour (isActive ? juce::Colour (0xffff9f1c) : juce::Colours::grey);
                g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.5f).withStyle ("Bold")));
                g.drawText (juce::String (row + offset).paddedLeft ('0', 3), 8, 0, w - 12, h, juce::Justification::centredLeft, false);
            } else if (col == 2) {
                g.setColour (pr.isConfigured ? juce::Colours::white : juce::Colours::grey.withAlpha (0.65f));
                g.setFont (juce::Font (juce::FontOptions().withPointHeight (13.0f).withStyle (isActive ? "Bold" : "Plain")));
                g.drawText (pr.name + (isActive ? "  [ACTIVE]" : ""), 8, 0, w - 16, h, juce::Justification::centredLeft, true);
            } else if (col == 3) {
                int scCount = 0;
                for (const auto& sc : pr.scenes) if (sc.isConfigured) ++scCount;
                g.setColour (pr.isConfigured ? juce::Colour (0xff2ec4b6) : juce::Colours::grey.withAlpha (0.45f));
                g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f)));
                g.drawText (pr.isConfigured ? ("Configured (" + juce::String (scCount) + " sc)") : "Empty", 8, 0, w - 16, h, juce::Justification::centredLeft, false);
            }
        }

        void paintOverChildren (juce::Graphics& g) override
        {
            if (dropInsertRow >= 0 && dropInsertRow <= 128) {
                int lineY = table.getY() + table.getHeaderHeight() + (dropInsertRow * 25) - table.getViewport()->getViewPositionY();
                if (lineY >= table.getY() + table.getHeaderHeight() && lineY <= table.getBottom()) {
                    g.setColour (juce::Colour (0xff4ea8de));
                    g.fillRect (table.getX() + 4, lineY - 1, table.getWidth() - 8, 3);
                    juce::Path tri;
                    tri.addTriangle ((float) table.getX() + 4.0f, (float) lineY - 5.0f,
                                     (float) table.getX() + 12.0f, (float) lineY,
                                     (float) table.getX() + 4.0f, (float) lineY + 5.0f);
                    g.fillPath (tri);
                }
            }
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (12);
            clipLbl.setBounds (r.removeFromTop (22));
            r.removeFromTop (6);
            auto bot = r.removeFromBottom (30);
            int bw = (bot.getWidth() - 32) / 5;
            copyBtn.setBounds  (bot.removeFromLeft (bw)); bot.removeFromLeft (8);
            pasteBtn.setBounds (bot.removeFromLeft (bw)); bot.removeFromLeft (8);
            swapBtn.setBounds  (bot.removeFromLeft (bw)); bot.removeFromLeft (8);
            renBtn.setBounds   (bot.removeFromLeft (bw)); bot.removeFromLeft (8);
            clearBtn.setBounds (bot);
            r.removeFromBottom (8);
            table.setBounds (r);
        }
    };

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new OrganizerModal (matrixStore, mainGraph, presetDisplayOffset, [this](int pastedPresetIdx) {
        refreshOpenWindowTitles();
        for (int p = 0; p < 128; ++p) {
            tempLivePresetGraphs[(size_t) p].reset();
            tempLiveScenesByPreset[(size_t) p].clear();
        }
        if (juce::isPositiveAndBelow (pastedPresetIdx, 128)) {
            matrixStore.currentPreset = pastedPresetIdx;
            matrixStore.currentScene  = 0;
        }
        refreshPresetMenuLabels();
        presetMenu.setSelectedId (matrixStore.currentPreset + 1, juce::dontSendNotification);
        prewarmAllConfiguredPresets ([this, pastedPresetIdx]() {
            loadingPresetPoolIdx = matrixStore.currentPreset;
            auto& active = matrixStore.activePreset();
            if (active.isConfigured && active.graphStateXml != nullptr) loadGraphFromXml (*active.graphStateXml);
            else initDefaultGraph();
            loadingPresetPoolIdx = -1;
            refreshSceneMenuLabels();
            recallScene (matrixStore.currentScene);
            if (juce::isPositiveAndBelow (pastedPresetIdx, 128)) {
                captureCurrentScene (false);
                savePresetToMemory (pastedPresetIdx);
                if (currentConcertFile.existsAsFile()) saveConcertToFile (currentConcertFile);
                else markDirty();
            } else if (currentConcertFile.existsAsFile()) {
                saveConcertToFile (currentConcertFile);
            } else {
                markDirty();
            }
        });
    }));
    o.dialogTitle = "Organize Presets (Setlist Manager)";
    o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}

void MainComponent::refreshGroupsWindow()
{
    if (groupsWindow != nullptr)
        groupsWindow->postCommandMessage (1);
}

void MainComponent::showGroupsModal()
{
    if (groupsWindow != nullptr) { groupsWindow->toFront (true); return; }

    struct GroupsFloatingContent : public juce::Component
    {
        MainComponent& owner;
        juce::ComboBox scopeBox, groupBox;
        juce::TextButton addGrpBtn { "+ New" }, renGrpBtn { "Rename" }, delGrpBtn { "Delete" };
        juce::Viewport membersView;
        juce::Component membersComp;
        juce::OwnedArray<juce::ToggleButton> memberToggles;

        bool isRigScope() const { return scopeBox.getSelectedId() == 2; }

        explicit GroupsFloatingContent (MainComponent& o) : owner (o)
        {
            scopeBox.addItem ("Scope: Preset Groups (Active Preset)", 1);
            scopeBox.addItem ("Scope: Rig Global Groups (S/O Modules)", 2);
            scopeBox.setSelectedId (1, juce::dontSendNotification);
            scopeBox.onChange = [this]() {
                refreshGroupList (0);
                if (auto* dw = findParentComponentOfClass<juce::DocumentWindow>())
                    dw->postCommandMessage (1);
            };
            addAndMakeVisible (scopeBox);

            addAndMakeVisible (groupBox);
            groupBox.onChange = [this]() { rebuildCheckboxes(); };
            addGrpBtn.onClick = [this]() {
                if (isRigScope()) {
                    RigGlobalGroup rg; rg.name = "Rig Group " + juce::String ((int) owner.matrixStore.rigGroups.size() + 1);
                    owner.matrixStore.rigGroups.push_back (rg); owner.markDirty(); refreshGroupList ((int) owner.matrixStore.rigGroups.size() - 1);
                } else {
                    auto& pr = owner.matrixStore.activePreset();
                    ExclusiveGroup eg; eg.name = "Group " + juce::String ((int) pr.groups.size() + 1);
                    pr.groups.push_back (eg); owner.markDirty(); refreshGroupList ((int) pr.groups.size() - 1);
                }
            };
            renGrpBtn.onClick = [this]() {
                int idx = groupBox.getSelectedId() - 1;
                bool rigMode = isRigScope();
                int count = rigMode ? (int) owner.matrixStore.rigGroups.size() : (int) owner.matrixStore.activePreset().groups.size();
                if (idx < 0 || idx >= count) return;
                juce::String curName = rigMode ? owner.matrixStore.rigGroups[(size_t) idx].name : owner.matrixStore.activePreset().groups[(size_t) idx].name;
                juce::Component::SafePointer<GroupsFloatingContent> safeThis (this);
                auto* aw = new juce::AlertWindow (rigMode ? "Rename Rig Group" : "Rename Preset Group", "Enter new group name:", juce::MessageBoxIconType::NoIcon);
                aw->addTextEditor ("name", curName, "Group Name:");
                aw->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
                aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
                aw->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, aw, idx, rigMode](int res) {
                    if (res == 1 && safeThis != nullptr) {
                        juce::String txt = aw->getTextEditorContents ("name").trim();
                        if (txt.isNotEmpty()) {
                            if (rigMode && idx < (int) safeThis->owner.matrixStore.rigGroups.size())
                                safeThis->owner.matrixStore.rigGroups[(size_t) idx].name = txt;
                            else if (!rigMode && idx < (int) safeThis->owner.matrixStore.activePreset().groups.size())
                                safeThis->owner.matrixStore.activePreset().groups[(size_t) idx].name = txt;
                            safeThis->owner.markDirty();
                            safeThis->refreshGroupList (idx);
                        }
                    }
                    delete aw;
                }));
            };
            delGrpBtn.onClick = [this]() {
                int idx = groupBox.getSelectedId() - 1;
                if (isRigScope()) {
                    if (idx >= 0 && idx < (int) owner.matrixStore.rigGroups.size()) {
                        owner.matrixStore.rigGroups.erase (owner.matrixStore.rigGroups.begin() + idx);
                        owner.markDirty(); refreshGroupList (0);
                    }
                } else {
                    auto& pr = owner.matrixStore.activePreset();
                    if (idx >= 0 && idx < (int) pr.groups.size()) {
                        pr.groups.erase (pr.groups.begin() + idx);
                        owner.markDirty(); refreshGroupList (0);
                    }
                }
            };
            membersView.setViewedComponent (&membersComp, false);
            membersView.setScrollBarsShown (true, false);
            addAndMakeVisible (membersView);
            addAndMakeVisible (addGrpBtn); addAndMakeVisible (renGrpBtn); addAndMakeVisible (delGrpBtn);
            refreshGroupList (0); setSize (460, 375);
        }
        void refreshGroupList (int selectIdx = -1)
        {
            int prevIdx = (selectIdx >= 0) ? selectIdx : std::max (0, groupBox.getSelectedId() - 1);
            groupBox.clear (juce::dontSendNotification);
            if (isRigScope()) {
                const auto& rgs = owner.matrixStore.rigGroups;
                for (int i = 0; i < (int) rgs.size(); ++i) groupBox.addItem (rgs[(size_t) i].name, i + 1);
                if (!rgs.empty()) groupBox.setSelectedId (juce::jlimit (1, (int) rgs.size(), prevIdx + 1), juce::dontSendNotification);
            } else {
                const auto& pgs = owner.matrixStore.activePreset().groups;
                for (int i = 0; i < (int) pgs.size(); ++i) groupBox.addItem (pgs[(size_t) i].name, i + 1);
                if (!pgs.empty()) groupBox.setSelectedId (juce::jlimit (1, (int) pgs.size(), prevIdx + 1), juce::dontSendNotification);
            }
            rebuildCheckboxes();
        }
        void rebuildCheckboxes()
        {
            memberToggles.clear();
            int gIdx = groupBox.getSelectedId() - 1;
            int displayIdx = 1, y = 4;

            if (isRigScope()) {
                auto& rgs = owner.matrixStore.rigGroups;
                if (gIdx < 0 || gIdx >= (int) rgs.size()) { membersComp.setSize (420, 40); return; }
                auto& rGrp = rgs[(size_t) gIdx];
                for (auto* n : owner.mainGraph.getNodes()) {
                    if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr) continue;
                    int gId = (int) n->properties.getWithDefault ("globalSpilloverId", 0);
                    if (gId <= 0) continue;
                    auto* tb = memberToggles.add (new juce::ToggleButton (n->getProcessor()->getName() + "  [S/O #" + juce::String (gId) + "]"));
                    tb->setToggleState (std::find (rGrp.globalSpilloverIds.begin(), rGrp.globalSpilloverIds.end(), gId) != rGrp.globalSpilloverIds.end(), juce::dontSendNotification);
                    tb->onClick = [this, tb, gId, gIdx]() {
                        if (gIdx >= (int) owner.matrixStore.rigGroups.size()) return;
                        auto& list = owner.matrixStore.rigGroups[(size_t) gIdx].globalSpilloverIds;
                        list.erase (std::remove (list.begin(), list.end(), gId), list.end());
                        if (tb->getToggleState()) list.push_back (gId);
                        owner.markDirty();
                    };
                    tb->setBounds (4, y, 410, 26); y += 30;
                    membersComp.addAndMakeVisible (tb);
                }
            } else {
                auto& pr = owner.matrixStore.activePreset();
                if (gIdx < 0 || gIdx >= (int) pr.groups.size()) { membersComp.setSize (420, 40); return; }
                auto& grp = pr.groups[(size_t) gIdx];
                for (auto* n : owner.mainGraph.getNodes()) {
                    if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) != nullptr) continue;
                    bool isGlobal = ((int) n->properties.getWithDefault ("globalSpilloverId", 0) > 0 || (bool) n->properties.getWithDefault ("spillover", false));
                    int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
                    if (ownerP == -999) continue;
                    if (!isGlobal && ownerP >= 0 && ownerP != owner.matrixStore.currentPreset) continue;
                    auto* tb = memberToggles.add (new juce::ToggleButton (n->getProcessor()->getName() + (isGlobal ? " [S/O]" : "") + "  [ID " + juce::String (displayIdx++) + "]"));
                    juce::uint32 uid = n->nodeID.uid;
                    tb->setToggleState (std::find (grp.memberUIDs.begin(), grp.memberUIDs.end(), uid) != grp.memberUIDs.end(), juce::dontSendNotification);
                    tb->onClick = [this, tb, uid, gIdx]() {
                        auto& curPr = owner.matrixStore.activePreset();
                        if (gIdx >= (int) curPr.groups.size()) return;
                        auto& list = curPr.groups[(size_t) gIdx].memberUIDs;
                        list.erase (std::remove (list.begin(), list.end(), uid), list.end());
                        if (tb->getToggleState()) list.push_back (uid);
                        owner.markDirty();
                    };
                    tb->setBounds (4, y, 410, 26); y += 30;
                    membersComp.addAndMakeVisible (tb);
                }
            }
            membersComp.setSize (420, std::max (40, y + 4));
        }
        void resized() override
        {
            auto r = getLocalBounds().reduced (12);
            scopeBox.setBounds (r.removeFromTop (26)); r.removeFromTop (8);
            auto top = r.removeFromTop (28);
            groupBox.setBounds  (top.removeFromLeft (200)); top.removeFromLeft (6);
            addGrpBtn.setBounds (top.removeFromLeft (72));  top.removeFromLeft (6);
            renGrpBtn.setBounds (top.removeFromLeft (74));  top.removeFromLeft (6);
            delGrpBtn.setBounds (top); r.removeFromTop (10);
            membersView.setBounds (r);
        }
    };

    struct FloatingGroupsWindow : public juce::DocumentWindow
    {
        MainComponent& owner;
        FloatingGroupsWindow (MainComponent& o)
            : DocumentWindow ("Groups", juce::Colour (0xff161920), DocumentWindow::closeButton), owner (o)
        {
            setUsingNativeTitleBar (true);
            setAlwaysOnTop (true);
            setContentOwned (new GroupsFloatingContent (owner), true);
            syncTitleAndContent();
        }
        void syncTitleAndContent()
        {
            auto* c = dynamic_cast<GroupsFloatingContent*> (getContentComponent());
            bool rigScope = (c != nullptr && c->isRigScope());
            setName (rigScope ? "Groups - Rig Global (S/O)"
                              : ("Groups - " + owner.matrixStore.activePreset().name + " / " + owner.matrixStore.activeScene().name));
            if (c != nullptr)
                c->refreshGroupList();
        }
        void handleCommandMessage (int commandId) override { if (commandId == 1) syncTitleAndContent(); }
        void closeButtonPressed() override { juce::MessageManager::callAsync ([this]() { owner.groupsWindow.reset(); }); }
    };

    auto* win = new FloatingGroupsWindow (*this);
    win->setResizable (true, false);
    win->centreAroundComponent (this, win->getWidth(), win->getHeight());
    win->setVisible (true);
    groupsWindow.reset (win);
}
void MainComponent::updateGlobalEqIndicator()
{
    bool anyBandOn = !waveEngine.globalOutputEq.globalBypass.load();
    if (anyBandOn) {
        anyBandOn = false;
        for (const auto& b : waveEngine.globalOutputEq.bands)
            if (b.enabled) { anyBandOn = true; break; }
    }
    graphCanvas.isGlobalEqEngaged = anyBandOn;
    graphCanvas.syncBlockStates();
}

void MainComponent::openGlobalOutputEqModal()
{
    if (globalEqWindow != nullptr) { globalEqWindow->toFront (true); return; }
    struct FloatingGlobalEqWin : public juce::DocumentWindow
    {
        MainComponent& owner;
        explicit FloatingGlobalEqWin (MainComponent& o)
            : DocumentWindow ("Global Output EQ (Speaker / Room Correction)", juce::Colour (0xff12151c), DocumentWindow::closeButton), owner (o)
        {
            setUsingNativeTitleBar (true);
            setAlwaysOnTop (true);
            setContentOwned (new ParametricEq9Editor (owner.waveEngine.globalOutputEq, nullptr, nullptr, &owner.eqHardwareProfiles,
                [this]() { owner.updateGlobalEqIndicator(); owner.saveHardwarePrefs(); },
                [this]() { owner.saveHardwarePrefs(); }), true);
        }
        void closeButtonPressed() override { juce::MessageManager::callAsync ([this]() { owner.globalEqWindow.reset(); }); }
    };
    auto* win = new FloatingGlobalEqWin (*this);
    win->centreAroundComponent (this, win->getWidth(), win->getHeight());
    win->setVisible (true);
    globalEqWindow.reset (win);
}

void MainComponent::showPcMappingModal()
{
    struct PcMapModal : public juce::Component
    {
        MidiSyncBridge& bridge;
        RigMatrixStore& store;
        int offset;
        std::function<void()> onModified;
        juce::ToggleButton enableBtn { "Enable Custom PC -> Preset + Scene Mapping (Zero-Latency if same Preset)" };
        juce::ComboBox pcBox, presetBox, sceneBox;
        juce::Label pcLbl { {}, "Incoming PC:" }, prLbl { {}, "Target Preset:" }, scLbl { {}, "Target Scene:" };

        PcMapModal (MidiSyncBridge& b, RigMatrixStore& st, int off, std::function<void()> modCb) : bridge (b), store (st), offset (off), onModified (std::move (modCb))
        {
            enableBtn.setToggleState (bridge.useCustomPcMap, juce::dontSendNotification);
            enableBtn.onClick = [this]() { bridge.useCustomPcMap = enableBtn.getToggleState(); if (onModified) onModified(); };
            addAndMakeVisible (enableBtn);

            int maxSc = (bridge.syncMode == MidiSyncBridge::SyncFAMC) ? 8 : 128;
            for (int i = 0; i < 128; ++i) {
                pcBox.addItem ("PC " + juce::String (i + offset).paddedLeft ('0', 3), i + 1);
                presetBox.addItem (juce::String (i + offset).paddedLeft ('0', 3) + " - " + store.presets[(size_t) i].name, i + 1);
            }
            for (int s = 0; s < maxSc; ++s)
                sceneBox.addItem ("Scene " + juce::String (s + 1).paddedLeft ('0', 3), s + 1);

            pcBox.setSelectedId (1, juce::dontSendNotification);
            pcBox.onChange = [this]() { loadSelectedPc(); };
            presetBox.onChange = [this]() { int pc = pcBox.getSelectedId() - 1; bridge.pcMap[(size_t) pc].targetPreset = presetBox.getSelectedId() - 1; if (onModified) onModified(); };
            sceneBox.onChange  = [this]() { int pc = pcBox.getSelectedId() - 1; bridge.pcMap[(size_t) pc].targetScene  = sceneBox.getSelectedId() - 1; if (onModified) onModified(); };

            addAndMakeVisible (pcLbl); addAndMakeVisible (pcBox);
            addAndMakeVisible (prLbl); addAndMakeVisible (presetBox);
            addAndMakeVisible (scLbl); addAndMakeVisible (sceneBox);
            loadSelectedPc(); setSize (460, 195);
        }
        void loadSelectedPc()
        {
            int pc = pcBox.getSelectedId() - 1;
            presetBox.setSelectedId (bridge.pcMap[(size_t) pc].targetPreset + 1, juce::dontSendNotification);
            sceneBox.setSelectedId  (juce::jlimit (1, sceneBox.getNumItems(), bridge.pcMap[(size_t) pc].targetScene + 1), juce::dontSendNotification);
        }
        void resized() override
        {
            auto r = getLocalBounds().reduced (14);
            enableBtn.setBounds (r.removeFromTop (28)); r.removeFromTop (10);
            auto r1 = r.removeFromTop (26); pcLbl.setBounds (r1.removeFromLeft (120)); pcBox.setBounds (r1); r.removeFromTop (8);
            auto r2 = r.removeFromTop (26); prLbl.setBounds (r2.removeFromLeft (120)); presetBox.setBounds (r2); r.removeFromTop (8);
            auto r3 = r.removeFromTop (26); scLbl.setBounds (r3.removeFromLeft (120)); sceneBox.setBounds (r3);
        }
    };
    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new PcMapModal (midiBridge, matrixStore, presetDisplayOffset, [this]() { markDirty(); }));
    o.dialogTitle = "Rig MIDI PC Mapping"; o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}

void MainComponent::showFamcBlockMapModal()
{
    struct FamcMapModal : public juce::Component
    {
        MidiSyncBridge& bridge;
        std::function<void()> onModified;
        juce::Label blkLbl { {}, "Axe-Fx II Block:" }, ccLbl { {}, "MIDI CC (0-127):" };
        juce::ComboBox blkBox, ccBox;
        juce::TextButton resetBtn { "Reset Fractal Factory Defaults" };

        FamcMapModal (MidiSyncBridge& b, std::function<void()> modCb) : bridge (b), onModified (std::move (modCb))
        {
            for (const auto& def : MidiSyncBridge::getFamcBlocks()) {
                blkBox.addItem (juce::String (def.code).paddedRight (' ', 10) + " - " + def.label, 1000 + def.blockId);
                if (def.defaultXYCC >= 0)
                    blkBox.addItem ((juce::String (def.code) + "-X/Y").paddedRight (' ', 10) + " - " + def.label + " X/Y", 2000 + def.blockId);
            }
            blkBox.setSelectedId (1106, juce::dontSendNotification);
            for (int cc = 0; cc < 128; ++cc)
                ccBox.addItem ("CC " + juce::String (cc), cc + 1);

            auto syncFromBlk = [this]() {
                int sel = blkBox.getSelectedId();
                bool isXY = (sel >= 2000);
                int id = isXY ? (sel - 2000) : (sel - 1000);
                int cc = isXY ? (bridge.famcBlockToXYCC.count (id) ? bridge.famcBlockToXYCC[id] : 100)
                              : (bridge.famcBlockToCC.count (id)   ? bridge.famcBlockToCC[id]   : 37);
                ccBox.setSelectedId (juce::jlimit (1, 128, cc + 1), juce::dontSendNotification);
            };
            blkBox.onChange = syncFromBlk;
            ccBox.onChange = [this]() {
                int sel = blkBox.getSelectedId();
                bool isXY = (sel >= 2000);
                int id = isXY ? (sel - 2000) : (sel - 1000);
                if (isXY) bridge.famcBlockToXYCC[id] = ccBox.getSelectedId() - 1;
                else      bridge.famcBlockToCC[id]   = ccBox.getSelectedId() - 1;
                if (onModified) onModified();
            };
            resetBtn.onClick = [this, syncFromBlk]() {
                bridge.resetFamcDefaults();
                syncFromBlk();
                if (onModified) onModified();
            };

            addAndMakeVisible (blkLbl); addAndMakeVisible (blkBox);
            addAndMakeVisible (ccLbl);  addAndMakeVisible (ccBox);
            addAndMakeVisible (resetBtn);
            syncFromBlk();
            setSize (420, 154);
        }
        void resized() override
        {
            auto r = getLocalBounds().reduced (14);
            auto r1 = r.removeFromTop (26); blkLbl.setBounds (r1.removeFromLeft (135)); blkBox.setBounds (r1); r.removeFromTop (8);
            auto r2 = r.removeFromTop (26); ccLbl.setBounds  (r2.removeFromLeft (135)); ccBox.setBounds  (r2); r.removeFromTop (14);
            resetBtn.setBounds (r.removeFromTop (28));
        }
    };
    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new FamcMapModal (midiBridge, [this]() { saveHardwarePrefs(); markDirty(); }));
    o.dialogTitle = "Axe-Fx II (FAMC / MFC-101 / RJM) Block -> CC Table"; o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}
void MainComponent::openMidiMessageEditor (MidiMessageProcessor* midiProc, const juce::String& title, juce::AudioProcessorGraph::Node::Ptr node)
{
    if (midiProc == nullptr) return;
    struct MidiMsgModal : public juce::Component
    {
        MainComponent& owner;
        MidiMessageProcessor& proc;
        MidiOutputMerger& merger;
        juce::AudioProcessorGraph::Node::Ptr targetNode;
        std::function<void()> onModified;
        juce::Label linkLbl { {}, "Link to Block (FAMC):" };
        juce::ComboBox linkBox;
        std::vector<std::pair<int, juce::uint32>> linkTargets;
        juce::Label onHeader { {}, "ON Messages (Sent when module activates):" }, offHeader { {}, "OFF Messages (Sent when module bypasses):" };
        juce::TextButton addOnBtn { "+ Add ON" }, testOnBtn { "Test ON" }, addOffBtn { "+ Add OFF" }, testOffBtn { "Test OFF" };
        juce::Viewport onView, offView;
        juce::Component onContent, offContent;
        juce::OwnedArray<juce::Component> rowComps;

        MidiMsgModal (MainComponent& o, MidiMessageProcessor& p, MidiOutputMerger& m, juce::AudioProcessorGraph::Node::Ptr n, std::function<void()> modCb)
            : owner (o), proc (p), merger (m), targetNode (std::move (n)), onModified (std::move (modCb))
        {
            addAndMakeVisible (linkLbl);
            linkBox.addItem ("None (Always Exposed)", 1);
            linkTargets.push_back ({ 0, 0 });
            int curFollowGId = targetNode != nullptr ? (int) targetNode->properties.getWithDefault ("midiFollowGlobalId", 0) : 0;
            juce::uint32 curFollowUid = targetNode != nullptr ? (juce::uint32) (int) targetNode->properties.getWithDefault ("midiFollowLocalUid", 0) : 0;
            int selLinkItem = 1;

            for (auto* cand : owner.mainGraph.getNodes()) {
                if (cand == nullptr || cand == targetNode.get()) continue;
                if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (cand->getProcessor()) != nullptr) continue;
                if (dynamic_cast<MidiMessageProcessor*> (cand->getProcessor()) != nullptr) continue;
                int gId = (int) cand->properties.getWithDefault ("globalSpilloverId", 0);
                int ownerP = (int) cand->properties.getWithDefault ("ownerPreset", -1);
                if (ownerP == -999) continue;
                if (gId <= 0 && ownerP >= 0 && ownerP != owner.matrixStore.currentPreset) continue;

                int itemIdx = (int) linkTargets.size() + 1;
                linkTargets.push_back ({ gId, cand->nodeID.uid });
                juce::String dispName = (gId > 0 ? "[Global] " : "") + cand->getProcessor()->getName();
                linkBox.addItem (dispName, itemIdx);
                if ((gId > 0 && gId == curFollowGId) || (gId <= 0 && curFollowGId <= 0 && cand->nodeID.uid == curFollowUid))
                    selLinkItem = itemIdx;
            }
            linkBox.setSelectedId (selLinkItem, juce::dontSendNotification);

            bool isFamcMode = (owner.midiBridge.syncMode == MidiSyncBridge::SyncFAMC && targetNode != nullptr);
            linkLbl.setEnabled (isFamcMode);
            linkBox.setEnabled (isFamcMode);
            linkBox.setAlpha (isFamcMode ? 1.0f : 0.45f);
            linkBox.setTooltip (isFamcMode ? "Expose this MIDI block to FAMC only when the linked block is wired"
                                           : "Available only in Axe-Fx II / FAMC sync mode");

            linkBox.onChange = [this]() {
                if (targetNode == nullptr) return;
                int idx = linkBox.getSelectedId() - 1;
                if (juce::isPositiveAndBelow (idx, (int) linkTargets.size())) {
                    int gId = linkTargets[(size_t) idx].first;
                    juce::uint32 uId = linkTargets[(size_t) idx].second;
                    targetNode->properties.set ("midiFollowGlobalId", gId);
                    targetNode->properties.set ("midiFollowLocalUid", (int) uId);
                    juce::String lbl = (idx == 0) ? "" : linkBox.getText().fromFirstOccurrenceOf ("[Global] ", false, false);
                    targetNode->properties.set ("midiFollowLabel", lbl);

                    int selfGlobalId = (int) targetNode->properties.getWithDefault ("globalSpilloverId", 0);
                    if (selfGlobalId > 0) {
                        for (int p = 0; p < 128; ++p) {
                            auto* gXml = (p == owner.matrixStore.currentPreset) ? nullptr : owner.matrixStore.presets[(size_t) p].graphStateXml.get();
                            if (gXml != nullptr)
                                for (auto* nx : gXml->getChildIterator())
                                    if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == selfGlobalId) {
                                        if (gId > 0) nx->setAttribute ("midiFollowGlobalId", gId); else nx->removeAttribute ("midiFollowGlobalId");
                                        if (uId > 0) nx->setAttribute ("midiFollowLocalUid", (int) uId); else nx->removeAttribute ("midiFollowLocalUid");
                                    }
                        }
                    }

                    owner.graphCanvas.repaint();
                    owner.pushFullFamcSyncNow();
                    if (onModified) onModified();
                }
            };
            addAndMakeVisible (linkBox);

            addOnBtn.onClick   = [this]() { editRowDialog (proc.onMessages, -1); };
            testOnBtn.onClick  = [this]() { for (const auto& it : proc.onMessages) merger.sendMessage (it.toJuceMessage()); };
            addOffBtn.onClick  = [this]() { editRowDialog (proc.offMessages, -1); };
            testOffBtn.onClick = [this]() { for (const auto& it : proc.offMessages) merger.sendMessage (it.toJuceMessage()); };

            addAndMakeVisible (onHeader); addAndMakeVisible (addOnBtn); addAndMakeVisible (testOnBtn);
            onView.setViewedComponent (&onContent, false); onView.setScrollBarsShown (true, false); addAndMakeVisible (onView);

            addAndMakeVisible (offHeader); addAndMakeVisible (addOffBtn); addAndMakeVisible (testOffBtn);
            offView.setViewedComponent (&offContent, false); offView.setScrollBarsShown (true, false); addAndMakeVisible (offView);

            rebuildRows(); setSize (540, 446);
        }

        void editRowDialog (std::vector<MidiEventItem>& list, int editIdx)
        {
            bool isEdit = (editIdx >= 0 && editIdx < (int) list.size());
            MidiEventItem cur = isEdit ? list[(size_t) editIdx] : MidiEventItem();

            auto* aw = new juce::AlertWindow (isEdit ? "Edit MIDI Message" : "Add MIDI Message",
                                              "For Transport: Data1 = 0 (Start), 1 (Stop), 2 (Continue)\nFor PitchBend: Data1 = 0..16383 (8192 = Center)",
                                              juce::MessageBoxIconType::NoIcon);
            aw->addComboBox ("ch", { "Ch 1","Ch 2","Ch 3","Ch 4","Ch 5","Ch 6","Ch 7","Ch 8","Ch 9","Ch 10","Ch 11","Ch 12","Ch 13","Ch 14","Ch 15","Ch 16" }, "Channel:");
            aw->getComboBoxComponent ("ch")->setSelectedId (juce::jlimit (1, 16, cur.channel), juce::dontSendNotification);

            aw->addComboBox ("type", {
                "Program Change (PC)", "Control Change (CC)", "Note On", "Note Off",
                "Pitch Bend (0..16383)", "Channel Pressure (Aftertouch)", "Poly Key Pressure",
                "Transport (0=Start, 1=Stop, 2=Cont)", "SysEx (Hex Bytes)"
            }, "Message Type:");
            aw->getComboBoxComponent ("type")->setSelectedId (juce::jlimit (1, 9, cur.type + 1), juce::dontSendNotification);

            aw->addTextEditor ("d1", juce::String (cur.data1), "Data 1 (PC# / CC# / Note / Bend):");
            aw->addTextEditor ("d2", juce::String (cur.data2), "Data 2 (CC Val / Velocity / Pressure):");
            aw->addTextEditor ("sx", cur.sysexHex.isNotEmpty() ? cur.sysexHex : "F0 7F 7F 06 02 F7", "SysEx Hex (used if SysEx selected):");
            aw->addButton (isEdit ? "Save" : "Add", 1, juce::KeyPress (juce::KeyPress::returnKey));
            aw->addButton ("Cancel", 0);

            aw->enterModalState (true, juce::ModalCallbackFunction::create ([this, aw, &list, isEdit, editIdx](int res) {
                if (res == 1) {
                    MidiEventItem it;
                    it.channel  = aw->getComboBoxComponent ("ch")->getSelectedId();
                    it.type     = aw->getComboBoxComponent ("type")->getSelectedId() - 1;
                    int maxD1   = (it.type == 4) ? 16383 : 127;
                    it.data1    = juce::jlimit (0, maxD1, aw->getTextEditorContents ("d1").getIntValue());
                    it.data2    = juce::jlimit (0, 127, aw->getTextEditorContents ("d2").getIntValue());
                    it.sysexHex = aw->getTextEditorContents ("sx").trim();
                    if (isEdit && editIdx < (int) list.size()) list[(size_t) editIdx] = it;
                    else list.push_back (it);
                    if (onModified) onModified();
                    rebuildRows();
                }
                delete aw;
            }));
        }

        void rebuildRows()
        {
            rowComps.clear();
            auto buildList = [&](std::vector<MidiEventItem>& list, juce::Component& container, int width) {
                const char* tNames[] = { "PC", "CC", "Note On", "Note Off", "PitchBend", "ChanPress", "PolyPress", "Transport", "SysEx" };
                int y = 4;
                for (int i = 0; i < (int) list.size(); ++i) {
                    const auto& it = list[(size_t) i];
                    int t = juce::jlimit (0, 8, it.type);
                    juce::String desc;
                    if (t == 8)      desc = "SysEx   |   " + it.sysexHex;
                    else if (t == 7) desc = juce::String ("Transport   |   ") + (it.data1 == 1 ? "STOP" : (it.data1 == 2 ? "CONTINUE" : "START"));
                    else if (t == 4) desc = "Ch " + juce::String (it.channel).paddedLeft ('0', 2) + "   |   PitchBend = " + juce::String (it.data1);
                    else if (t == 0 || t == 5) desc = "Ch " + juce::String (it.channel).paddedLeft ('0', 2) + "   |   " + juce::String (tNames[t]) + "  #" + juce::String (it.data1);
                    else             desc = "Ch " + juce::String (it.channel).paddedLeft ('0', 2) + "   |   " + juce::String (tNames[t]) + "  #" + juce::String (it.data1) + "   (Val: " + juce::String (it.data2) + ")";

                    auto* lbl = new juce::Label ({}, desc);
                    lbl->setColour (juce::Label::backgroundColourId, juce::Colour (0xff1c2028));
                    lbl->setBounds (4, y, width - 92, 24);
                    container.addAndMakeVisible (lbl); rowComps.add (lbl);

                    auto* ed = new juce::TextButton ("Edit");
                    ed->setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
                    ed->setBounds (width - 84, y, 42, 24);
                    ed->onClick = [this, &list, i]() { editRowDialog (list, i); };
                    container.addAndMakeVisible (ed); rowComps.add (ed);

                    auto* del = new juce::TextButton ("X");
                    del->setColour (juce::TextButton::buttonColourId, juce::Colour (0xff6e2525));
                    del->setBounds (width - 38, y, 26, 24);
                    del->onClick = [this, &list, i]() {
                        if (i >= 0 && i < (int) list.size()) { list.erase (list.begin() + i); if (onModified) onModified(); rebuildRows(); }
                    };
                    container.addAndMakeVisible (del); rowComps.add (del);
                    y += 28;
                }
                container.setSize (width, std::max (110, y + 4));
            };
            buildList (proc.onMessages,  onContent,  508);
            buildList (proc.offMessages, offContent, 508);
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (14);
            auto rLink = r.removeFromTop (26);
            linkLbl.setBounds (rLink.removeFromLeft (165));
            linkBox.setBounds (rLink);
            r.removeFromTop (10);
            auto r1 = r.removeFromTop (26);
            onHeader.setBounds (r1.removeFromLeft (330)); addOnBtn.setBounds (r1.removeFromLeft (84)); r1.removeFromLeft (6); testOnBtn.setBounds (r1);
            r.removeFromTop (6);
            onView.setBounds (r.removeFromTop (140));
            r.removeFromTop (14);
            auto r2 = r.removeFromTop (26);
            offHeader.setBounds (r2.removeFromLeft (330)); addOffBtn.setBounds (r2.removeFromLeft (84)); r2.removeFromLeft (6); testOffBtn.setBounds (r2);
            r.removeFromTop (6);
            offView.setBounds (r);
        }
    };
    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new MidiMsgModal (*this, *midiProc, midiMerger, node, [this]() { markDirty(); }));
    o.dialogTitle = title + juce::String (juce::CharPointer_UTF8 (" \xe2\x80\x94 ON / OFF Lists")); o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}
void MainComponent::openPluginModifierLearn (juce::AudioProcessorGraph::Node::Ptr node)
{
    auto& params = node->getProcessor()->getParameters();
    int pIdx = (lastTouchedNodeUID == node->nodeID.uid && lastTouchedParamIdx >= 0 && lastTouchedParamIdx < params.size()) ? lastTouchedParamIdx : -1;

    auto* mmxNode = dynamic_cast<MatrixMixerProcessor*> (node->getProcessor());
    auto getParamDisplayName = [mmxNode, &params](int paramIdx) -> juce::String {
        if (paramIdx < 0) return "[BYPASS / AUTO-ENGAGE (Block Active)]";
        if (mmxNode != nullptr) {
            auto custom = mmxNode->getDisplayLabelForParam (paramIdx);
            if (custom.isNotEmpty()) return custom;
        }
        if (paramIdx < params.size())
            return juce::String (paramIdx) + ": " + params[paramIdx]->getName (32);
        return "Param " + juce::String (paramIdx);
    };

    auto getRangeStrings = [mmxNode](int paramIdx, juce::AudioProcessorParameter* p) -> std::pair<juce::String, juce::String> {
        if (paramIdx < 0) return { "OFF (0)", "ON (1..127)" };
        if (mmxNode != nullptr && paramIdx >= MatrixMixerProcessor::sendGainBaseIdx) {
            return { MatrixMixerProcessor::getVirtualParamText (paramIdx, 0.0f),
                     MatrixMixerProcessor::getVirtualParamText (paramIdx, 1.0f) };
        }
        if (p == nullptr) return { "0.0", "1.0" };
        juce::String s0 = p->getText (0.0f, 24).trim();
        juce::String s1 = p->getText (1.0f, 24).trim();
        return { s0.isEmpty() ? "0.0" : s0, s1.isEmpty() ? "1.0" : s1 };
    };

    auto initRange = getRangeStrings (pIdx, (pIdx >= 0 && pIdx < params.size()) ? params[pIdx] : nullptr);
    auto* aw = new juce::AlertWindow (juce::String (juce::CharPointer_UTF8 ("MIDI Modifier \xe2\x80\x94 ")) + node->getProcessor()->getName(),
                                      (pIdx >= 0 ? ("Range for [" + getParamDisplayName (pIdx) + "] : " + initRange.first + "  to  " + initRange.second)
                                                 : "Auto-Engage: CC >= 1 activates block, CC = 0 bypasses after Off Delay")
                                      + "\n(System Channel " + juce::String (midiBridge.systemChannel) + " is reserved)",
                                      juce::MessageBoxIconType::NoIcon);
    auto getParamBadge = [this, &node](int paramIdx) -> juce::String {
        bool hasMidi = false, hasLfo = false;
        for (const auto& m : matrixStore.activePreset().modifiers) {
            if (m.nodeUID == node->nodeID.uid && m.paramIndex == paramIdx) {
                if ((m.midiChannel > 0 && m.ccNumber >= 0) || m.famcBlockId > 0) hasMidi = true;
                if (m.lfoEnabled) hasLfo = true;
            }
        }
        if (hasMidi && hasLfo) return "  [MIDI+LFO]";
        if (hasLfo)            return "  [LFO]";
        if (hasMidi)           return "  [MIDI]";
        return "";
    };
    std::vector<int> paramIdList;
    juce::StringArray pNames;
    auto addParamItem = [&](int actualIdx) {
        paramIdList.push_back (actualIdx);
        pNames.add (getParamDisplayName (actualIdx) + getParamBadge (actualIdx));
    };
    addParamItem (-1);
    if (mmxNode != nullptr) {
        const int nIn  = juce::jlimit (1, MatrixMixerProcessor::maxStrips, mmxNode->activeInputs.load (std::memory_order_relaxed));
        const int nOut = juce::jlimit (1, MatrixMixerProcessor::maxStrips, mmxNode->activeOutputs.load (std::memory_order_relaxed));
        const int nStrips = mmxNode->isReverse ? nOut : nIn;
        const int nSwitch = mmxNode->isReverse ? nIn  : nOut;
        std::set<int> addedSet { -1 };
        auto addUnique = [&](int actualIdx) {
            if (addedSet.insert (actualIdx).second)
                addParamItem (actualIdx);
        };
        for (int s = 0; s < nStrips; ++s) {
            const int base = s * MatrixMixerProcessor::paramsPerStrip;
            addUnique (base + 0); // Level
            addUnique (base + 1); // Byp
            if (mmxNode->isStereo) addUnique (base + 2); // Pan
            for (int k = 0; k < nSwitch; ++k) {
                const int inIdx  = mmxNode->isReverse ? k : s;
                const int outIdx = mmxNode->isReverse ? s : k;
                addUnique (inIdx * MatrixMixerProcessor::paramsPerStrip + 3 + outIdx); // Send Byp
                addUnique (MatrixMixerProcessor::makeSendGainIdx (inIdx, outIdx));     // Send Level
                if (mmxNode->isStereo)
                    addUnique (MatrixMixerProcessor::makeSendPanIdx (inIdx, outIdx));  // Send Pan
            }
        }
        // Keep any previously assigned modifier visible even if channel counts were reduced.
        for (const auto& m : matrixStore.activePreset().modifiers)
            if (m.nodeUID == node->nodeID.uid)
                addUnique (m.paramIndex);
    } else {
        for (int i = 0; i < params.size(); ++i)
            addParamItem (i);
    }
    aw->addComboBox ("param", pNames, "Parameter:");
    struct ParamComboLookAndFeel : public juce::LookAndFeel_V4
    {
        ParamComboLookAndFeel()
        {
            setColour (juce::ComboBox::backgroundColourId,          juce::Colour (0xff1f242d));
            setColour (juce::ComboBox::textColourId,                juce::Colours::white);
            setColour (juce::PopupMenu::backgroundColourId,         juce::Colour (0xff1a1e26));
            setColour (juce::PopupMenu::textColourId,               juce::Colours::white);
            setColour (juce::PopupMenu::highlightedBackgroundColourId, juce::Colour (0xff2c5282));
        }

        static std::pair<juce::String, juce::String> splitBadge (const juce::String& full)
        {
            for (const char* tag : { "  [MIDI+LFO]", "  [MIDI]", "  [LFO]" }) {
                if (full.endsWith (tag)) {
                    auto t = juce::String (tag).trim();
                    return { full.dropLastCharacters ((int) std::strlen (tag)), t };
                }
            }
            return { full, {} };
        }

        void positionComboBoxText (juce::ComboBox&, juce::Label& label) override
        {
            // Hide default single-colour label so drawComboBox can render left name + right orange badge.
            label.setAlpha (0.0f);
            label.setBounds (0, 0, 0, 0);
        }

        void drawComboBox (juce::Graphics& g, int width, int height, bool isButtonDown,
                           int buttonX, int buttonY, int buttonW, int buttonH, juce::ComboBox& box) override
        {
            juce::LookAndFeel_V4::drawComboBox (g, width, height, isButtonDown, buttonX, buttonY, buttonW, buttonH, box);
            auto parts = splitBadge (box.getText());
            // In JUCE LookAndFeel_V4, buttonX is 0 (full box) and the arrow sits at width - 30.
            auto textArea = juce::Rectangle<int> (8, 0, std::max (0, width - 36), height);
            auto baseFont = getComboBoxFont (box);
            auto alpha = box.isEnabled() ? 1.0f : 0.45f;

            if (parts.second.isNotEmpty()) {
                auto tagFont = baseFont.boldened().withPointHeight (std::max (10.0f, baseFont.getHeightInPoints() - 1.5f));
                int tagW = (int) std::ceil (juce::GlyphArrangement::getStringWidth (tagFont, parts.second)) + 4;
                auto tagArea = textArea.removeFromRight (std::min (tagW, textArea.getWidth()));
                g.setFont (tagFont);
                g.setColour (juce::Colour (0xffff9f1c).withAlpha (alpha));
                g.drawText (parts.second, tagArea, juce::Justification::centredRight, false);
                textArea.removeFromRight (6);
            }
            g.setFont (baseFont);
            g.setColour (findColour (juce::ComboBox::textColourId).withAlpha (alpha));
            g.drawFittedText (parts.first, textArea, juce::Justification::centredLeft, 1);
        }

        void drawPopupMenuItem (juce::Graphics& g, const juce::Rectangle<int>& area,
                                bool isSeparator, bool isActive, bool isHighlighted, bool isTicked,
                                bool hasSubMenu, const juce::String& text, const juce::String& shortcutKeyText,
                                const juce::Drawable* icon, const juce::Colour* textColourToUse) override
        {
            if (isSeparator || hasSubMenu || icon != nullptr || shortcutKeyText.isNotEmpty()) {
                juce::LookAndFeel_V4::drawPopupMenuItem (g, area, isSeparator, isActive, isHighlighted, isTicked,
                                                         hasSubMenu, text, shortcutKeyText, icon, textColourToUse);
                return;
            }
            auto r = area.reduced (1, 0);
            if (isHighlighted && isActive) {
                g.setColour (findColour (juce::PopupMenu::highlightedBackgroundColourId));
                g.fillRect (r);
            }
            auto textColour = (textColourToUse != nullptr) ? *textColourToUse : findColour (juce::PopupMenu::textColourId);
            if (!isActive) textColour = textColour.withMultipliedAlpha (0.4f);

            r.reduce (6, 0);
            auto tickArea = r.removeFromLeft (18);
            if (isTicked) {
                auto tick = getTickShape (1.0f);
                g.setColour (isHighlighted ? juce::Colours::white : textColour);
                g.fillPath (tick, tick.getTransformToScaleToFit (tickArea.reduced (3, 5).toFloat(), true));
            }

            auto parts = splitBadge (text);
            auto baseFont = getPopupMenuFont();
            if (parts.second.isNotEmpty()) {
                auto tagFont = baseFont.boldened().withPointHeight (std::max (10.0f, baseFont.getHeightInPoints() - 1.5f));
                int tagW = (int) std::ceil (juce::GlyphArrangement::getStringWidth (tagFont, parts.second)) + 4;
                auto tagArea = r.removeFromRight (std::min (tagW, r.getWidth()));
                g.setFont (tagFont);
                g.setColour (juce::Colour (0xffff9f1c).withAlpha (isActive ? 1.0f : 0.45f));
                g.drawText (parts.second, tagArea, juce::Justification::centredRight, false);
                r.removeFromRight (8);
            }
            g.setFont (baseFont);
            g.setColour (isHighlighted && isActive ? juce::Colours::white : textColour);
            g.drawFittedText (parts.first, r, juce::Justification::centredLeft, 1);
        }
    };
    auto paramLf = std::make_shared<ParamComboLookAndFeel>();
    auto* paramBox = aw->getComboBoxComponent ("param");
    paramBox->setLookAndFeel (paramLf.get());
    int initComboId = 1;
    for (int i = 0; i < (int) paramIdList.size(); ++i)
        if (paramIdList[(size_t) i] == pIdx) { initComboId = i + 1; break; }
    paramBox->setSelectedId (initComboId, juce::dontSendNotification);

    juce::StringArray chNames { "None (Unassigned)" };
    std::vector<int> validChannels { 0 };
    for (int c = 1; c <= 16; ++c) if (c != midiBridge.systemChannel) { chNames.add ("Channel " + juce::String (c)); validChannels.push_back (c); }
    bool isFamc = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC);
    std::map<int, juce::StringArray> linkedBlkNames;
    for (const auto& n : mainGraph.getNodes()) {
        int fId = (int) n->properties.getWithDefault ("famcBlockId", 0);
        int fXY = (int) n->properties.getWithDefault ("famcXY", 0);
        if (fId > 0) linkedBlkNames[fId * 2 + fXY].addIfNotAlreadyThere (n->getProcessor()->getName());
    }
    for (const auto& m : matrixStore.activePreset().modifiers)
        if (m.famcBlockId > 0)
            if (auto* linkedNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (m.nodeUID)))
                linkedBlkNames[m.famcBlockId * 2 + m.famcXY].addIfNotAlreadyThere (linkedNode->getProcessor()->getName());

    juce::StringArray blkNames { isFamc ? "None (Use Standard MIDI Channel / CC)" : "Unavailable (Enable Axe-Fx II Sync Mode)" };
    std::vector<std::pair<int, int>> modBlkEntries;
    for (const auto& def : MidiSyncBridge::getFamcBlocks()) {
        juce::String suffixX = linkedBlkNames.count (def.blockId * 2) ? ("  [Link: " + linkedBlkNames[def.blockId * 2].joinIntoString (", ") + "]") : "";
        blkNames.add (juce::String (def.code).paddedRight (' ', 10) + " - " + def.label + suffixX);
        modBlkEntries.push_back ({ def.blockId, 0 });
        if (def.defaultXYCC >= 0) {
            juce::String suffixY = linkedBlkNames.count (def.blockId * 2 + 1) ? ("  [Link: " + linkedBlkNames[def.blockId * 2 + 1].joinIntoString (", ") + "]") : "";
            blkNames.add ((juce::String (def.code) + "-X/Y").paddedRight (' ', 10) + " - " + def.label + " X/Y" + suffixY);
            modBlkEntries.push_back ({ def.blockId, 1 });
        }
    }
    aw->addComboBox ("famcBlk", blkNames, isFamc ? "Axe-Fx II Block Sync (FAMC / MFC / RJM):" : "Axe-Fx II Block Sync (Axe-Fx II Mode Only):");
    if (auto* blkBox = aw->getComboBoxComponent ("famcBlk"))
        blkBox->setEnabled (isFamc);
    aw->addComboBox ("ch", chNames, "MIDI Channel (Free channels):");
    aw->addTextEditor ("cc", "", "CC Number (0-127, empty = Unassigned):");
    aw->addComboBox ("mode", { "Expression Pedal (Continuous Min -> Max)", "Instant Access / Stompbox (0..63 Min, 64..127 Max)" }, "Mode:");

    struct CurveRow : public juce::Component
    {
        juce::TextButton curveBtn { "Edit Curve..." };
        juce::Label hintLbl { {}, "Expression Pedal response curve (per assignment)" };
        CurveRow()
        {
            curveBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff232a36));
            hintLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f)));
            hintLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey.withAlpha (0.75f));
            addAndMakeVisible (curveBtn);
            addAndMakeVisible (hintLbl);
            setSize (420, 28);
        }
        void resized() override
        {
            auto r = getLocalBounds();
            curveBtn.setBounds (r.removeFromLeft (120));
            r.removeFromLeft (8);
            hintLbl.setBounds (r);
        }
    };
    auto curveRow = std::make_shared<CurveRow>();
    aw->addCustomComponent (curveRow.get());

    aw->addTextEditor ("offDelay", "250", "Auto-Engage Off Delay (ms, used for Bypass):");
    aw->addTextEditor ("min", initRange.first,  "Min Value:");
    aw->addTextEditor ("max", initRange.second, "Max Value:");
    aw->addComboBox ("minChoice", { "0" }, "Min Choice:");
    aw->addComboBox ("maxChoice", { "1" }, "Max Choice:");

    // Shared editable curve / LFO state synchronized with the currently selected parameter
    auto editState = std::make_shared<MidiModifierBinding>();
    auto curveDialogPtr = std::make_shared<juce::Component::SafePointer<juce::DialogWindow>>();
    auto lfoDialogPtr   = std::make_shared<juce::Component::SafePointer<juce::DialogWindow>>();

    struct CurveEditorPanel : public juce::Component
    {
        struct SlotThumb : public juce::Component
        {
            RigMatrixStore* store = nullptr;
            int idx = 0;
            std::function<void()> onRecall;
            bool hovered = false;

            SlotThumb (RigMatrixStore* s, int i, std::function<void()> cb)
                : store (s), idx (i), onRecall (std::move (cb))
            {
                setMouseCursor (juce::MouseCursor::PointingHandCursor);
            }

            void mouseEnter (const juce::MouseEvent&) override { hovered = true; repaint(); }
            void mouseExit  (const juce::MouseEvent&) override { hovered = false; repaint(); }
            void mouseDown  (const juce::MouseEvent&) override
            {
                if (store != nullptr && store->curveMemorySlots[(size_t) idx].used && onRecall)
                    onRecall();
            }

            void paint (juce::Graphics& g) override
            {
                auto r = getLocalBounds().toFloat().reduced (0.5f);
                g.setColour (juce::Colour (0xff0d1015));
                g.fillRoundedRectangle (r, 4.0f);
                const bool used = (store != nullptr && store->curveMemorySlots[(size_t) idx].used);
                g.setColour ((hovered && used) ? juce::Colour (0xff2ec4b6)
                                               : juce::Colours::white.withAlpha (used ? 0.28f : 0.14f));
                g.drawRoundedRectangle (r, 4.0f, (hovered && used) ? 1.5f : 1.0f);
                if (!used) {
                    g.setColour (juce::Colours::white.withAlpha (0.28f));
                    g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.0f)));
                    g.drawText ("Empty", getLocalBounds(), juce::Justification::centred);
                    return;
                }
                const auto& sl = store->curveMemorySlots[(size_t) idx];
                auto p = r.reduced (4.0f);
                g.setColour (juce::Colours::white.withAlpha (0.08f));
                g.drawHorizontalLine ((int) p.getCentreY(), p.getX(), p.getRight());
                g.drawVerticalLine ((int) p.getCentreX(), p.getY(), p.getBottom());

                juce::Path path;
                constexpr int segs = 32;
                for (int i = 0; i <= segs; ++i) {
                    float u = (float) i / (float) segs;
                    float px = p.getX() + p.getWidth() * u;
                    float py = p.getBottom() - p.getHeight() * sl.evaluate (u);
                    if (i == 0) path.startNewSubPath (px, py);
                    else        path.lineTo (px, py);
                }
                g.setColour (sl.curveBezier ? juce::Colour (0xff2ec4b6) : juce::Colour (0xff4ea8de));
                g.strokePath (path, juce::PathStrokeType (1.8f));

                g.setColour (juce::Colours::white.withAlpha (0.55f));
                g.setFont (juce::Font (juce::FontOptions().withPointHeight (8.5f).withStyle ("Bold")));
                g.drawText (sl.curveBezier ? "BZ" : "EX", getLocalBounds().reduced (3, 2),
                            juce::Justification::topLeft);
            }
        };

        std::shared_ptr<MidiModifierBinding> state;
        RigMatrixStore* rigStore = nullptr;
        std::function<void()> onRigModified;
        juce::TextButton presetLin { "Linear" }, presetLog { "Log" }, presetExp { "Exp" },
                         presetS { "S-Curve" }, presetRev { "Reverse" },
                         modeBezierBtn { "Bezier" }, modeExactBtn { "Exact" },
                         doneBtn { "Done" };
        juce::Label memLabel { {}, "Rig Curve Memory (click thumbnail to recall)" };
        std::array<std::unique_ptr<SlotThumb>, 4> slotThumbs;
        std::array<juce::TextButton, 4> slotSaveBtns;
        int draggingIdx = -1;

        CurveEditorPanel (std::shared_ptr<MidiModifierBinding> st,
                          RigMatrixStore* store,
                          std::function<void()> onModified)
            : state (std::move (st)), rigStore (store), onRigModified (std::move (onModified))
        {
            auto bindPreset = [this](juce::TextButton& b,
                                     std::array<float, 5> exactPts,
                                     std::array<float, 5> bezierPts) {
                b.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff232a36));
                b.onClick = [this, exactPts, bezierPts]() {
                    state->curveX = { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };
                    state->curvePoints = state->curveBezier ? bezierPts : exactPts;
                    repaint();
                };
                addAndMakeVisible (b);
            };
            bindPreset (presetLin, { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f }, { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f });
            bindPreset (presetLog, { 0.0f, 0.50f, 0.74f, 0.90f, 1.0f }, { 0.0f, 0.65f, 0.90f, 0.98f, 1.0f });
            bindPreset (presetExp, { 0.0f, 0.06f, 0.22f, 0.52f, 1.0f }, { 0.0f, 0.02f, 0.10f, 0.35f, 1.0f });
            bindPreset (presetS,   { 0.0f, 0.10f, 0.50f, 0.90f, 1.0f }, { 0.0f, 0.00f, 0.50f, 1.00f, 1.0f });
            bindPreset (presetRev, { 1.0f, 0.75f, 0.50f, 0.25f, 0.0f }, { 1.0f, 0.75f, 0.50f, 0.25f, 0.0f });

            modeBezierBtn.onClick = [this]() { state->curveBezier = true;  refreshModeButtons(); repaint(); };
            modeExactBtn.onClick  = [this]() { state->curveBezier = false; refreshModeButtons(); repaint(); };
            addAndMakeVisible (modeBezierBtn);
            addAndMakeVisible (modeExactBtn);
            refreshModeButtons();

            memLabel.setColour (juce::Label::textColourId, juce::Colours::white.withAlpha (0.60f));
            memLabel.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f)));
            memLabel.setJustificationType (juce::Justification::centredLeft);
            addAndMakeVisible (memLabel);

            for (int i = 0; i < 4; ++i) {
                slotThumbs[(size_t) i] = std::make_unique<SlotThumb> (rigStore, i, [this, i]() {
                    if (rigStore == nullptr) return;
                    const auto& sl = rigStore->curveMemorySlots[(size_t) i];
                    if (!sl.used) return;
                    state->curveX      = sl.curveX;
                    state->curvePoints = sl.curvePoints;
                    state->curveBezier = sl.curveBezier;
                    refreshModeButtons();
                    repaint();
                });
                addAndMakeVisible (*slotThumbs[(size_t) i]);

                auto& sb = slotSaveBtns[(size_t) i];
                sb.setButtonText ("Save Slot");
                sb.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff232a36));
                sb.onClick = [this, i]() {
                    if (rigStore == nullptr) return;
                    auto& sl = rigStore->curveMemorySlots[(size_t) i];
                    sl.used        = true;
                    sl.curveX      = state->curveX;
                    sl.curvePoints = state->curvePoints;
                    sl.curveBezier = state->curveBezier;
                    if (onRigModified) onRigModified();
                    if (slotThumbs[(size_t) i] != nullptr) slotThumbs[(size_t) i]->repaint();
                };
                addAndMakeVisible (sb);
            }

            doneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
            doneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
            doneBtn.onClick = [this]() {
                if (auto* dw = findParentComponentOfClass<juce::DialogWindow>())
                    dw->exitModalState (0);
            };
            addAndMakeVisible (doneBtn);
            setSize (376, 378);
        }

        void refreshModeButtons()
        {
            const bool bz = state->curveBezier;
            modeBezierBtn.setColour (juce::TextButton::buttonColourId, bz ? juce::Colour (0xff2ec4b6) : juce::Colour (0xff232a36));
            modeBezierBtn.setColour (juce::TextButton::textColourOffId, bz ? juce::Colours::black : juce::Colours::white);
            modeExactBtn.setColour  (juce::TextButton::buttonColourId, !bz ? juce::Colour (0xff4ea8de) : juce::Colour (0xff232a36));
            modeExactBtn.setColour  (juce::TextButton::textColourOffId, !bz ? juce::Colours::black : juce::Colours::white);
        }

        juce::Rectangle<float> plotArea() const { return { 16.0f, 66.0f, (float) getWidth() - 32.0f, 166.0f }; }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff161920));
            auto p = plotArea();
            g.setColour (juce::Colour (0xff0d1015));
            g.fillRoundedRectangle (p, 6.0f);
            g.setColour (juce::Colours::white.withAlpha (0.10f));
            for (int i = 1; i < 4; ++i) {
                float gx = p.getX() + p.getWidth() * (0.25f * (float) i);
                float gy = p.getY() + p.getHeight() * (0.25f * (float) i);
                g.drawVerticalLine ((int) gx, p.getY(), p.getBottom());
                g.drawHorizontalLine ((int) gy, p.getX(), p.getRight());
            }
            g.setColour (juce::Colours::white.withAlpha (0.25f));
            g.drawRoundedRectangle (p, 6.0f, 1.0f);

            // In Bezier mode, show subtle dashed control polygon so handle attraction is visually clear
            if (state->curveBezier) {
                juce::Path hull;
                for (int i = 0; i < 5; ++i) {
                    float hx = p.getX() + p.getWidth() * juce::jlimit (0.0f, 1.0f, state->curveX[(size_t) i]);
                    float hy = p.getBottom() - p.getHeight() * juce::jlimit (0.0f, 1.0f, state->curvePoints[(size_t) i]);
                    if (i == 0) hull.startNewSubPath (hx, hy);
                    else        hull.lineTo (hx, hy);
                }
                juce::Path dashed;
                const float dashes[] = { 4.0f, 3.0f };
                juce::PathStrokeType (1.0f).createDashedStroke (dashed, hull, dashes, 2);
                g.setColour (juce::Colours::white.withAlpha (0.22f));
                g.fillPath (dashed);
            }

            juce::Path path;
            constexpr int numPlotSegs = 80;
            for (int i = 0; i <= numPlotSegs; ++i) {
                float u = (float) i / (float) numPlotSegs;
                float px = p.getX() + p.getWidth() * u;
                float py = p.getBottom() - p.getHeight() * state->evaluateCurve (u);
                if (i == 0) path.startNewSubPath (px, py);
                else        path.lineTo (px, py);
            }
            g.setColour (state->curveBezier ? juce::Colour (0xff2ec4b6) : juce::Colour (0xff4ea8de));
            g.strokePath (path, juce::PathStrokeType (2.4f));

            for (int i = 0; i < 5; ++i) {
                float px = p.getX() + p.getWidth() * juce::jlimit (0.0f, 1.0f, state->curveX[(size_t) i]);
                float py = p.getBottom() - p.getHeight() * juce::jlimit (0.0f, 1.0f, state->curvePoints[(size_t) i]);
                bool mid = (i >= 1 && i <= 3);
                bool active = (draggingIdx == i);
                g.setColour (active ? juce::Colour (0xffff9f1c) : (mid ? juce::Colour (0xff2ec4b6) : juce::Colour (0xff4ea8de)));
                float r = mid ? 6.0f : 5.5f;
                g.fillEllipse (px - r, py - r, r * 2.0f, r * 2.0f);
                g.setColour (juce::Colours::white);
                g.drawEllipse (px - r, py - r, r * 2.0f, r * 2.0f, 1.2f);
            }
            if (draggingIdx >= 0 && draggingIdx <= 4) {
                juce::String readout = "X " + juce::String (juce::roundToInt (state->curveX[(size_t) draggingIdx] * 100.0f))
                                     + "%  Y " + juce::String (juce::roundToInt (state->curvePoints[(size_t) draggingIdx] * 100.0f)) + "%";
                g.setColour (juce::Colour (0xffff9f1c));
                g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.0f).withStyle ("Bold")));
                g.drawText (readout, (int) p.getX() + 4, (int) p.getY() + 4, 110, 16, juce::Justification::centredLeft);
            }
        }

        void mouseDown (const juce::MouseEvent& e) override
        {
            auto p = plotArea();
            draggingIdx = -1;
            float bestD = 22.0f;
            for (int i = 0; i < 5; ++i) {
                float px = p.getX() + p.getWidth() * state->curveX[(size_t) i];
                float py = p.getBottom() - p.getHeight() * state->curvePoints[(size_t) i];
                float d = e.position.getDistanceFrom ({ px, py });
                if (d < bestD) { bestD = d; draggingIdx = i; }
            }
            if (draggingIdx >= 0 && draggingIdx <= 4)
                updatePoint (e.position);
        }

        void mouseDrag (const juce::MouseEvent& e) override
        {
            if (draggingIdx >= 0 && draggingIdx <= 4)
                updatePoint (e.position);
        }

        void mouseUp (const juce::MouseEvent&) override { draggingIdx = -1; repaint(); }

        void updatePoint (juce::Point<float> pos)
        {
            auto p = plotArea();
            constexpr float minGap = 0.03f;
            float rawX = juce::jlimit (0.0f, 1.0f, (pos.x - p.getX()) / std::max (1.0f, p.getWidth()));
            float rawY = juce::jlimit (0.0f, 1.0f, (p.getBottom() - pos.y) / std::max (1.0f, p.getHeight()));

            if (draggingIdx == 0) {
                // Endpoint P0 snaps to nearest allowed outer border: Left (x=0), Bottom (y=0), or Top (y=1)
                const float maxX = std::max (0.0f, state->curveX[1] - minGap);
                const float cx = juce::jlimit (0.0f, maxX, rawX);
                const float dLeft   = rawX;
                const float dBottom = rawY;
                const float dTop    = 1.0f - rawY;
                if (dLeft <= dBottom && dLeft <= dTop) {
                    state->curveX[0] = 0.0f;
                    state->curvePoints[0] = rawY;
                } else if (dBottom <= dTop) {
                    state->curveX[0] = cx;
                    state->curvePoints[0] = 0.0f;
                } else {
                    state->curveX[0] = cx;
                    state->curvePoints[0] = 1.0f;
                }
            } else if (draggingIdx == 4) {
                // Endpoint P4 snaps to nearest allowed outer border: Right (x=1), Top (y=1), or Bottom (y=0)
                const float minX = std::min (1.0f, state->curveX[3] + minGap);
                const float cx = juce::jlimit (minX, 1.0f, rawX);
                const float dRight  = 1.0f - rawX;
                const float dTop    = 1.0f - rawY;
                const float dBottom = rawY;
                if (dRight <= dTop && dRight <= dBottom) {
                    state->curveX[4] = 1.0f;
                    state->curvePoints[4] = rawY;
                } else if (dTop <= dBottom) {
                    state->curveX[4] = cx;
                    state->curvePoints[4] = 1.0f;
                } else {
                    state->curveX[4] = cx;
                    state->curvePoints[4] = 0.0f;
                }
            } else {
                const float minX = state->curveX[(size_t) (draggingIdx - 1)] + minGap;
                const float maxX = state->curveX[(size_t) (draggingIdx + 1)] - minGap;
                state->curveX[(size_t) draggingIdx]      = juce::jlimit (minX, maxX, rawX);
                state->curvePoints[(size_t) draggingIdx] = rawY;
            }
            repaint();
        }

        void resized() override
        {
            auto row = juce::Rectangle<int> (16, 8, getWidth() - 32, 24);
            int bw = (row.getWidth() - 16) / 5;
            presetLin.setBounds (row.removeFromLeft (bw)); row.removeFromLeft (4);
            presetLog.setBounds (row.removeFromLeft (bw)); row.removeFromLeft (4);
            presetExp.setBounds (row.removeFromLeft (bw)); row.removeFromLeft (4);
            presetS.setBounds   (row.removeFromLeft (bw)); row.removeFromLeft (4);
            presetRev.setBounds (row);

            int halfW = (getWidth() - 38) / 2;
            modeBezierBtn.setBounds (16, 38, halfW, 22);
            modeExactBtn.setBounds  (16 + halfW + 6, 38, getWidth() - 32 - halfW - 6, 22);

            memLabel.setBounds (16, 240, getWidth() - 32, 16);
            int slotGap = 8;
            int slotW = (getWidth() - 32 - 3 * slotGap) / 4;
            for (int i = 0; i < 4; ++i) {
                int sx = 16 + i * (slotW + slotGap);
                if (slotThumbs[(size_t) i] != nullptr)
                    slotThumbs[(size_t) i]->setBounds (sx, 260, slotW, 46);
                slotSaveBtns[(size_t) i].setBounds (sx, 310, slotW, 22);
            }
            doneBtn.setBounds (getWidth() / 2 - 44, getHeight() - 36, 88, 26);
        }
    };

    struct LfoSettingsPanel : public juce::Component, private juce::Timer
    {
        std::shared_ptr<MidiModifierBinding> state;
        MasterTempoEngine* tempo = nullptr;
        juce::ComboBox waveBox;
        juce::TextButton syncBtn { "Sync" }, manualBtn { "Manual" }, doneBtn { "Done" };
        juce::Slider rateSlider;
        juce::Label valueLbl;

        LfoSettingsPanel (std::shared_ptr<MidiModifierBinding> st, MasterTempoEngine* t)
            : state (std::move (st)), tempo (t)
        {
            waveBox.addItem ("Sine", 1);
            waveBox.addItem ("Triangle", 2);
            waveBox.addItem ("Square", 3);
            waveBox.setSelectedId (juce::jlimit (1, 3, state->lfoWaveform + 1), juce::dontSendNotification);
            waveBox.onChange = [this]() {
                state->lfoWaveform = juce::jlimit (0, 2, waveBox.getSelectedId() - 1);
                repaint();
            };
            addAndMakeVisible (waveBox);

            auto styleMode = [](juce::TextButton& b) {
                b.setClickingTogglesState (true);
                b.setRadioGroupId (924);
                b.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff232a36));
                b.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
                b.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
            };
            styleMode (syncBtn);
            styleMode (manualBtn);
            syncBtn.setToggleState (state->lfoTempoSync, juce::dontSendNotification);
            manualBtn.setToggleState (!state->lfoTempoSync, juce::dontSendNotification);
            syncBtn.onClick = [this]() { state->lfoTempoSync = true; configureSlider(); };
            manualBtn.onClick = [this]() { state->lfoTempoSync = false; configureSlider(); };
            addAndMakeVisible (syncBtn);
            addAndMakeVisible (manualBtn);

            rateSlider.setSliderStyle (juce::Slider::LinearHorizontal);
            rateSlider.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
            rateSlider.onValueChange = [this]() {
                if (state->lfoTempoSync)
                    state->lfoSyncDivIdx = juce::jlimit (0, 12, juce::roundToInt (rateSlider.getValue()));
                else
                    state->lfoPeriodMs = juce::jlimit (20.0f, 10000.0f, (float) rateSlider.getValue());
                updateValueLabel();
            };
            addAndMakeVisible (rateSlider);

            valueLbl.setJustificationType (juce::Justification::centredRight);
            valueLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
            valueLbl.setColour (juce::Label::textColourId, juce::Colour (0xffff9f1c));
            addAndMakeVisible (valueLbl);

            doneBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
            doneBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
            doneBtn.onClick = [this]() {
                if (auto* dw = findParentComponentOfClass<juce::DialogWindow>())
                    dw->exitModalState (0);
            };
            addAndMakeVisible (doneBtn);

            configureSlider();
            setSize (340, 210);
            startTimerHz (30);
        }
        ~LfoSettingsPanel() override { stopTimer(); }

        void configureSlider()
        {
            if (state->lfoTempoSync) {
                rateSlider.setRange (0.0, 12.0, 1.0);
                rateSlider.setSkewFactor (1.0);
                rateSlider.setValue ((double) juce::jlimit (0, 12, state->lfoSyncDivIdx), juce::dontSendNotification);
            } else {
                rateSlider.setRange (20.0, 10000.0, 1.0);
                rateSlider.setSkewFactorFromMidPoint (500.0);
                rateSlider.setValue ((double) juce::jlimit (20.0f, 10000.0f, state->lfoPeriodMs), juce::dontSendNotification);
            }
            updateValueLabel();
            repaint();
        }

        void updateValueLabel()
        {
            if (state->lfoTempoSync)
                valueLbl.setText (MidiModifierBinding::getLfoSyncLabel (state->lfoSyncDivIdx), juce::dontSendNotification);
            else
                valueLbl.setText (juce::String (juce::roundToInt (state->lfoPeriodMs)) + " ms", juce::dontSendNotification);
        }

        double currentPhase01() const noexcept
        {
            if (state->lfoTempoSync && tempo != nullptr) {
                const double ppq = tempo->ppqPosition.load (std::memory_order_relaxed);
                const double q = MidiModifierBinding::getLfoSyncQuarters (state->lfoSyncDivIdx);
                double ph = std::fmod (std::max (0.0, ppq), q) / q;
                return ph < 0.0 ? ph + 1.0 : ph;
            }
            const double period = std::max (20.0, (double) state->lfoPeriodMs);
            return std::fmod (juce::Time::getMillisecondCounterHiRes(), period) / period;
        }

        void timerCallback() override { repaint (14, 48, getWidth() - 28, 72); }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff161920));
            auto preview = juce::Rectangle<float> (14.0f, 48.0f, (float) getWidth() - 28.0f, 70.0f);
            g.setColour (juce::Colour (0xff0d1015));
            g.fillRoundedRectangle (preview, 6.0f);
            g.setColour (juce::Colours::white.withAlpha (0.18f));
            g.drawRoundedRectangle (preview, 6.0f, 1.0f);

            juce::Path wave;
            const int steps = 120;
            for (int i = 0; i <= steps; ++i) {
                double ph = (double) i / (double) steps;
                float val = state->evaluateLfoRaw01 (ph);
                float px = preview.getX() + 4.0f + (preview.getWidth() - 8.0f) * (float) ph;
                float py = preview.getBottom() - 6.0f - (preview.getHeight() - 12.0f) * val;
                if (i == 0) wave.startNewSubPath (px, py);
                else        wave.lineTo (px, py);
            }
            g.setColour (juce::Colour (0xff2ec4b6));
            g.strokePath (wave, juce::PathStrokeType (2.0f));

            const double curPh = currentPhase01();
            const float curVal = state->evaluateLfoRaw01 (curPh);
            const float cx = preview.getX() + 4.0f + (preview.getWidth() - 8.0f) * (float) curPh;
            const float cy = preview.getBottom() - 6.0f - (preview.getHeight() - 12.0f) * curVal;
            g.setColour (juce::Colour (0xffff9f1c).withAlpha (0.65f));
            g.drawVerticalLine ((int) cx, preview.getY() + 2.0f, preview.getBottom() - 2.0f);
            g.setColour (juce::Colour (0xffff9f1c));
            g.fillEllipse (cx - 4.5f, cy - 4.5f, 9.0f, 9.0f);
        }

        void resized() override
        {
            waveBox.setBounds (14, 12, 132, 26);
            syncBtn.setBounds (getWidth() - 154, 12, 66, 26);
            manualBtn.setBounds (getWidth() - 84, 12, 70, 26);
            rateSlider.setBounds (14, 130, getWidth() - 96, 24);
            valueLbl.setBounds (getWidth() - 78, 130, 64, 24);
            doneBtn.setBounds (getWidth() / 2 - 44, getHeight() - 38, 88, 26);
        }
    };

    struct ModifierExtrasRow : public juce::Component
    {
        juce::ToggleButton lfoBtn { "Internal LFO" };
        juce::TextButton lfoBtnCfg { "LFO Settings..." };

        ModifierExtrasRow()
        {
            lfoBtnCfg.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff232a36));
            addAndMakeVisible (lfoBtn);
            addAndMakeVisible (lfoBtnCfg);
            setSize (420, 28);
        }

        void resized() override
        {
            auto r = getLocalBounds();
            lfoBtn.setBounds (r.removeFromLeft (120));
            r.removeFromLeft (8);
            lfoBtnCfg.setBounds (r.removeFromLeft (130));
        }
    };

    auto extrasRow = std::make_shared<ModifierExtrasRow>();
    extrasRow->lfoBtn.onClick = [extrasRow, editState]() {
        editState->lfoEnabled = extrasRow->lfoBtn.getToggleState();
        extrasRow->lfoBtnCfg.setEnabled (editState->lfoEnabled);
    };
    curveRow->curveBtn.onClick = [this, editState, curveDialogPtr]() {
        if (*curveDialogPtr != nullptr) { (*curveDialogPtr)->toFront (true); return; }
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::DialogWindow::LaunchOptions o;
        o.content.setOwned (new CurveEditorPanel (editState, &matrixStore, [safeThis]() {
            if (safeThis != nullptr) safeThis->markDirty();
        }));
        o.dialogTitle = "Expression Pedal Response Curve";
        o.useNativeTitleBar = true;
        o.dialogBackgroundColour = juce::Colour (0xff161920);
        *curveDialogPtr = o.launchAsync();
    };
    extrasRow->lfoBtnCfg.onClick = [this, editState, lfoDialogPtr]() {
        if (*lfoDialogPtr != nullptr) { (*lfoDialogPtr)->toFront (true); return; }
        juce::DialogWindow::LaunchOptions o;
        o.content.setOwned (new LfoSettingsPanel (editState, &waveEngine.tempoEngine));
        o.dialogTitle = "Internal LFO Settings";
        o.useNativeTitleBar = true;
        o.dialogBackgroundColour = juce::Colour (0xff161920);
        *lfoDialogPtr = o.launchAsync();
    };
    aw->addCustomComponent (extrasRow.get());

    auto getDiscreteChoices = [](juce::AudioProcessorParameter* p) -> std::vector<std::pair<juce::String, float>> {
        std::vector<std::pair<juce::String, float>> choices;
        if (p == nullptr) return choices;
        auto allStrings = p->getAllValueStrings();
        if (allStrings.size() >= 2 && allStrings.size() <= 64) {
            for (int i = 0; i < allStrings.size(); ++i)
                choices.push_back ({ allStrings[i], (float) i / (float) (allStrings.size() - 1) });
            return choices;
        }
        int steps = p->getNumSteps();
        if (p->isDiscrete() && steps >= 2 && steps <= 64) {
            bool hasAlpha = false;
            for (int i = 0; i < steps; ++i) {
                float norm = (float) i / (float) (steps - 1);
                juce::String lbl = p->getText (norm, 28).trim();
                if (lbl.isEmpty()) lbl = juce::String (i);
                if (lbl.containsAnyOf ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ")) hasAlpha = true;
                choices.push_back ({ lbl, norm });
            }
            if (hasAlpha) return choices;
            choices.clear();
        }
        return choices;
    };

    auto updateCurveRowState = [aw, curveRow](bool isAutoEngage) {
        bool isExprPedal = !isAutoEngage;
        if (auto* mdBox = aw->getComboBoxComponent ("mode"))
            isExprPedal = (!isAutoEngage && mdBox->getSelectedId() == 1);
        curveRow->setVisible (isExprPedal);
        curveRow->curveBtn.setEnabled (isExprPedal);
    };

    // Session-scoped draft cache so editing multiple parameters keeps unsaved changes
    // until OK validates all of them (Cancel/close discards the entire draft cleanly).
    auto draftBindings   = std::make_shared<std::map<int, MidiModifierBinding>>();
    auto currentParamIdx = std::make_shared<int> (pIdx);
    auto loadedSnapshot  = std::make_shared<MidiModifierBinding>();

    auto parseRealToNorm = [](juce::AudioProcessorParameter* p, const juce::String& txt, float fallback) -> float {
        if (p == nullptr) return fallback;
        auto clean = txt.trim();
        juce::String txt0 = p->getText (0.0f, 24).trim();
        juce::String txt1 = p->getText (1.0f, 24).trim();
        if (clean.equalsIgnoreCase (txt0)) return 0.0f;
        if (clean.equalsIgnoreCase (txt1)) return 1.0f;

        auto numClean = clean.replaceCharacter (',', '.');
        juce::String digitsOnly = numClean.retainCharacters ("-0123456789.");
        if (digitsOnly.isEmpty()) {
            float textNorm = p->getValueForText (clean);
            if (textNorm > 0.001f || clean.equalsIgnoreCase ("ON") || clean.equalsIgnoreCase ("TRUE") || clean.equalsIgnoreCase ("YES"))
                return (textNorm > 0.001f) ? juce::jlimit (0.0f, 1.0f, textNorm) : 1.0f;
            return 0.0f;
        }

        float targetNum = digitsOnly.getFloatValue();
        float v0 = txt0.replaceCharacter (',', '.').retainCharacters ("-0123456789.").getFloatValue();
        float v1 = txt1.replaceCharacter (',', '.').retainCharacters ("-0123456789.").getFloatValue();
        if (std::abs (v1 - v0) > 1e-5f) {
            float linearNorm = juce::jlimit (0.0f, 1.0f, (targetNum - v0) / (v1 - v0));
            float textNorm   = p->getValueForText (numClean);
            if (textNorm > 0.001f && textNorm < 0.999f)
                return textNorm;
            return linearNorm;
        }
        return juce::jlimit (0.0f, 1.0f, targetNum);
    };

    auto buildBindingFromUi = [aw, node, mmxNode, validChannels, isFamc, modBlkEntries, getDiscreteChoices, editState, parseRealToNorm](int targetIdx) -> MidiModifierBinding {
        auto& pList = node->getProcessor()->getParameters();
        const bool isVirtual = (mmxNode != nullptr && targetIdx >= MatrixMixerProcessor::sendGainBaseIdx);
        auto* targetParam = (!isVirtual && targetIdx >= 0 && targetIdx < pList.size()) ? pList[targetIdx] : nullptr;
        auto ccText = aw->getTextEditorContents ("cc").trim();
        MidiModifierBinding b;
        b.nodeUID = node->nodeID.uid;
        b.paramIndex = targetIdx;
        b.midiChannel = validChannels[(size_t) juce::jlimit (0, (int) validChannels.size() - 1, aw->getComboBoxComponent ("ch")->getSelectedId() - 1)];
        b.ccNumber = ccText.isEmpty() ? -1 : juce::jlimit (0, 127, ccText.getIntValue());
        b.isMomentarySwitch = (aw->getComboBoxComponent ("mode")->getSelectedId() == 2);
        b.autoEngageOffDelayMs = juce::jlimit (0, 5000, aw->getTextEditorContents ("offDelay").getIntValue());
        b.curveBezier   = editState->curveBezier;
        b.curveX        = editState->curveX;
        b.curvePoints   = editState->curvePoints;
        b.lfoEnabled    = (targetIdx >= 0) && editState->lfoEnabled;
        b.lfoWaveform   = juce::jlimit (0, 2, editState->lfoWaveform);
        b.lfoTempoSync  = editState->lfoTempoSync;
        b.lfoSyncDivIdx = juce::jlimit (0, 12, editState->lfoSyncDivIdx);
        b.lfoPeriodMs   = juce::jlimit (20.0f, 10000.0f, editState->lfoPeriodMs);
        if (isFamc && targetIdx >= 0) {
            int blkIdx = aw->getComboBoxComponent ("famcBlk")->getSelectedId() - 2;
            if (juce::isPositiveAndBelow (blkIdx, (int) modBlkEntries.size())) {
                b.famcBlockId = modBlkEntries[(size_t) blkIdx].first;
                b.famcXY      = modBlkEntries[(size_t) blkIdx].second;
                b.isMomentarySwitch = true;
            }
        }
        auto choices = isVirtual ? std::vector<std::pair<juce::String, float>>{} : getDiscreteChoices (targetParam);
        if (!choices.empty() && aw->getComboBoxComponent ("minChoice") != nullptr && aw->getComboBoxComponent ("maxChoice") != nullptr) {
            int minIdx = juce::jlimit (0, (int) choices.size() - 1, aw->getComboBoxComponent ("minChoice")->getSelectedId() - 1);
            int maxIdx = juce::jlimit (0, (int) choices.size() - 1, aw->getComboBoxComponent ("maxChoice")->getSelectedId() - 1);
            b.minVal = choices[(size_t) minIdx].second;
            b.maxVal = choices[(size_t) maxIdx].second;
        } else if (isVirtual) {
            b.minVal = MatrixMixerProcessor::parseVirtualParamText (targetIdx, aw->getTextEditorContents ("min"), 0.0f);
            b.maxVal = MatrixMixerProcessor::parseVirtualParamText (targetIdx, aw->getTextEditorContents ("max"), 1.0f);
        } else {
            b.minVal = parseRealToNorm (targetParam, aw->getTextEditorContents ("min"), 0.0f);
            b.maxVal = parseRealToNorm (targetParam, aw->getTextEditorContents ("max"), 1.0f);
        }
        return b;
    };

    auto bindingsEqual = [](const MidiModifierBinding& a, const MidiModifierBinding& b) -> bool {
        if (a.midiChannel != b.midiChannel || a.ccNumber != b.ccNumber
            || a.famcBlockId != b.famcBlockId || a.famcXY != b.famcXY
            || a.isMomentarySwitch != b.isMomentarySwitch
            || a.autoEngageOffDelayMs != b.autoEngageOffDelayMs
            || std::abs (a.minVal - b.minVal) > 1e-4f
            || std::abs (a.maxVal - b.maxVal) > 1e-4f
            || a.curveBezier != b.curveBezier
            || a.lfoEnabled != b.lfoEnabled
            || a.lfoWaveform != b.lfoWaveform
            || a.lfoTempoSync != b.lfoTempoSync
            || a.lfoSyncDivIdx != b.lfoSyncDivIdx
            || std::abs (a.lfoPeriodMs - b.lfoPeriodMs) > 1e-3f)
            return false;
        for (int i = 0; i < 5; ++i)
            if (std::abs (a.curveX[(size_t) i] - b.curveX[(size_t) i]) > 1e-4f
                || std::abs (a.curvePoints[(size_t) i] - b.curvePoints[(size_t) i]) > 1e-4f)
                return false;
        return true;
    };

    auto stashCurrentDraft = [draftBindings, currentParamIdx, loadedSnapshot, buildBindingFromUi, bindingsEqual]() {
        auto cur = buildBindingFromUi (*currentParamIdx);
        if (!bindingsEqual (cur, *loadedSnapshot) || draftBindings->count (*currentParamIdx) > 0)
            (*draftBindings)[*currentParamIdx] = cur;
    };

    auto populateForParam = [this, aw, node, mmxNode, getParamDisplayName, validChannels, isFamc, getRangeStrings, modBlkEntries, getDiscreteChoices, editState, extrasRow, curveRow, updateCurveRowState, draftBindings, currentParamIdx, loadedSnapshot, buildBindingFromUi](int idx) {
        auto& pList = node->getProcessor()->getParameters();
        bool isAutoEngage = (idx < 0);
        bool isVirtual = (mmxNode != nullptr && idx >= MatrixMixerProcessor::sendGainBaseIdx);
        if (!isAutoEngage && !isVirtual && idx >= pList.size()) return;
        *currentParamIdx = idx;
        auto rng = getRangeStrings (idx, (isAutoEngage || isVirtual) ? nullptr : pList[idx]);
        aw->setMessage ((isAutoEngage ? "Auto-Engage: CC >= 1 activates block immediately, CC = 0 bypasses after Off Delay"
                                      : ("Range for [" + getParamDisplayName (idx) + "] : " + rng.first + "  to  " + rng.second))
                        + "\n(System Channel " + juce::String (midiBridge.systemChannel) + " is reserved)");

        const MidiModifierBinding* existing = nullptr;
        auto dIt = draftBindings->find (idx);
        if (dIt != draftBindings->end()) {
            existing = &dIt->second;
        } else {
            for (const auto& m : matrixStore.activePreset().modifiers)
                if (m.nodeUID == node->nodeID.uid && m.paramIndex == idx) { existing = &m; break; }
        }

        if (existing != nullptr) {
            *editState = *existing;
        } else {
            editState->curveBezier   = false;
            editState->curveX        = { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };
            editState->curvePoints   = { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };
            editState->lfoEnabled    = false;
            editState->lfoWaveform   = 0;
            editState->lfoTempoSync  = true;
            editState->lfoSyncDivIdx = 6;
            editState->lfoPeriodMs   = 500.0f;
        }
        extrasRow->setVisible (!isAutoEngage);
        extrasRow->lfoBtn.setToggleState (editState->lfoEnabled, juce::dontSendNotification);
        extrasRow->lfoBtnCfg.setEnabled (!isAutoEngage && editState->lfoEnabled);
        updateCurveRowState (isAutoEngage);

        if (auto* delayEd = aw->getTextEditor ("offDelay")) {
            delayEd->setVisible (isAutoEngage);
            delayEd->setEnabled (isAutoEngage);
            delayEd->setText (juce::String (existing != nullptr ? existing->autoEngageOffDelayMs : 250), false);
        }
        auto choices = (isAutoEngage || isVirtual) ? std::vector<std::pair<juce::String, float>>{} : getDiscreteChoices (pList[idx]);
        bool useChoiceBoxes = (!isAutoEngage && !choices.empty());

        if (auto* minEd = aw->getTextEditor ("min")) {
            minEd->setVisible (!isAutoEngage && !useChoiceBoxes);
            minEd->setEnabled (!isAutoEngage && !useChoiceBoxes);
        }
        if (auto* maxEd = aw->getTextEditor ("max")) {
            maxEd->setVisible (!isAutoEngage && !useChoiceBoxes);
            maxEd->setEnabled (!isAutoEngage && !useChoiceBoxes);
        }
        if (auto* minCb = aw->getComboBoxComponent ("minChoice")) {
            minCb->clear (juce::dontSendNotification);
            for (int i = 0; i < (int) choices.size(); ++i) minCb->addItem (choices[(size_t) i].first, i + 1);
            minCb->setVisible (useChoiceBoxes);
            minCb->setEnabled (useChoiceBoxes);
        }
        if (auto* maxCb = aw->getComboBoxComponent ("maxChoice")) {
            maxCb->clear (juce::dontSendNotification);
            for (int i = 0; i < (int) choices.size(); ++i) maxCb->addItem (choices[(size_t) i].first, i + 1);
            maxCb->setVisible (useChoiceBoxes);
            maxCb->setEnabled (useChoiceBoxes);
        }
        if (auto* mdBox = aw->getComboBoxComponent ("mode")) {
            mdBox->setVisible (!isAutoEngage);
            mdBox->setEnabled (!isAutoEngage);
        }
        static int fixedTargetH = 0;
        static const juce::AlertWindow* lastAwPtr = nullptr;
        if (lastAwPtr != aw) {
            lastAwPtr = aw;
            aw->resized();
            fixedTargetH = aw->getHeight() + 60;
        }
        int targetW = std::max (460, aw->getWidth());
        if (aw->getWidth() != targetW || aw->getHeight() != fixedTargetH)
            aw->setSize (targetW, fixedTargetH);
        if (auto* bOk = aw->getButton ("OK")) {
            int btnY = fixedTargetH - 42;
            bOk->setTopLeftPosition (bOk->getX(), btnY);
            if (auto* bLrn = aw->getButton ("Auto Learn CC")) bLrn->setTopLeftPosition (bLrn->getX(), btnY);
            if (auto* bCnc = aw->getButton ("Cancel"))        bCnc->setTopLeftPosition (bCnc->getX(), btnY);
        }
        aw->repaint();


        if (existing != nullptr) {
            int chItem = 1;
            for (int i = 0; i < (int) validChannels.size(); ++i)
                if (validChannels[(size_t) i] == existing->midiChannel) { chItem = i + 1; break; }
            if (auto* chBox = aw->getComboBoxComponent ("ch")) chBox->setSelectedId (chItem, juce::dontSendNotification);
            if (auto* ccEd  = aw->getTextEditor ("cc"))         ccEd->setText ((existing->midiChannel > 0 && existing->ccNumber >= 0) ? juce::String (existing->ccNumber) : "", false);
            if (auto* mdBox = aw->getComboBoxComponent ("mode")) mdBox->setSelectedId (existing->isMomentarySwitch ? 2 : 1, juce::dontSendNotification);
            if (auto* blkBox = aw->getComboBoxComponent ("famcBlk")) {
                int blkItem = 1;
                if (isFamc && !isAutoEngage && existing->famcBlockId > 0) {
                    for (int i = 0; i < (int) modBlkEntries.size(); ++i)
                        if (modBlkEntries[(size_t) i].first == existing->famcBlockId && modBlkEntries[(size_t) i].second == existing->famcXY)
                            { blkItem = i + 2; break; }
                }
                blkBox->setSelectedId (blkItem, juce::dontSendNotification);
            }
            if (!isAutoEngage) {
                bool validRange = std::abs (existing->maxVal - existing->minVal) > 1e-4f;
                if (isVirtual) {
                    if (auto* minEd = aw->getTextEditor ("min")) minEd->setText (validRange ? MatrixMixerProcessor::getVirtualParamText (idx, existing->minVal) : rng.first, false);
                    if (auto* maxEd = aw->getTextEditor ("max")) maxEd->setText (validRange ? MatrixMixerProcessor::getVirtualParamText (idx, existing->maxVal) : rng.second, false);
                } else {
                    if (auto* minEd = aw->getTextEditor ("min")) minEd->setText (validRange ? pList[idx]->getText (existing->minVal, 24).trim() : rng.first, false);
                    if (auto* maxEd = aw->getTextEditor ("max")) maxEd->setText (validRange ? pList[idx]->getText (existing->maxVal, 24).trim() : rng.second, false);
                }
            } else {
                if (auto* minEd = aw->getTextEditor ("min")) minEd->setText ("OFF (0)", false);
                if (auto* maxEd = aw->getTextEditor ("max")) maxEd->setText ("ON (1..127)", false);
            }
        } else {
            if (auto* chBox  = aw->getComboBoxComponent ("ch"))      chBox->setSelectedId (1, juce::dontSendNotification);
            if (auto* ccEd   = aw->getTextEditor ("cc"))             ccEd->setText ("", false);
            if (auto* mdBox  = aw->getComboBoxComponent ("mode"))    mdBox->setSelectedId (1, juce::dontSendNotification);
            if (auto* blkBox = aw->getComboBoxComponent ("famcBlk")) blkBox->setSelectedId (1, juce::dontSendNotification);
            if (auto* minEd  = aw->getTextEditor ("min"))            minEd->setText (rng.first, false);
            if (auto* maxEd  = aw->getTextEditor ("max"))            maxEd->setText (rng.second, false);
        }

        if (useChoiceBoxes) {
            auto findClosestChoiceId = [&choices](float targetNorm, int defaultId) -> int {
                int bestId = defaultId; float bestDist = 999.0f;
                for (int i = 0; i < (int) choices.size(); ++i) {
                    float d = std::abs (choices[(size_t) i].second - targetNorm);
                    if (d < bestDist) { bestDist = d; bestId = i + 1; }
                }
                return bestId;
            };
            bool validRange = (existing != nullptr && std::abs (existing->maxVal - existing->minVal) > 1e-4f);
            if (auto* minCb = aw->getComboBoxComponent ("minChoice"))
                minCb->setSelectedId (validRange ? findClosestChoiceId (existing->minVal, 1) : 1, juce::dontSendNotification);
            if (auto* maxCb = aw->getComboBoxComponent ("maxChoice"))
                maxCb->setSelectedId (validRange ? findClosestChoiceId (existing->maxVal, (int) choices.size()) : (int) choices.size(), juce::dontSendNotification);
        }
        updateCurveRowState (isAutoEngage);
        *loadedSnapshot = buildBindingFromUi (idx);
    };

    auto resolveComboParamIdx = [paramBox, paramIdList]() -> int {
        int sel = paramBox->getSelectedId() - 1;
        if (sel >= 0 && sel < (int) paramIdList.size())
            return paramIdList[(size_t) sel];
        return -1;
    };
    populateForParam (pIdx);
    paramBox->onChange = [resolveComboParamIdx, populateForParam, stashCurrentDraft, curveDialogPtr, lfoDialogPtr]() {
        if (*curveDialogPtr != nullptr) (*curveDialogPtr)->exitModalState (0);
        if (*lfoDialogPtr != nullptr)   (*lfoDialogPtr)->exitModalState (0);
        stashCurrentDraft();
        populateForParam (resolveComboParamIdx());
    };
    if (auto* mdBox = aw->getComboBoxComponent ("mode"))
        mdBox->onChange = [resolveComboParamIdx, updateCurveRowState]() { updateCurveRowState (resolveComboParamIdx() < 0); };

    aw->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
    aw->addButton ("Auto Learn CC", 2);
    aw->addButton ("Cancel", 0);

    if (auto* learnBtn = aw->getButton ("Auto Learn CC")) {
        juce::Component::SafePointer<juce::AlertWindow> safeAw (aw);
        learnBtn->onClick = [this, safeAw, validChannels]() {
            if (safeAw == nullptr) return;
            if (auto* b = safeAw->getButton ("Auto Learn CC")) {
                b->setButtonText ("Listening... (Move CC)");
                b->setColour (juce::TextButton::buttonColourId, juce::Colour (0xffff9f1c));
                b->setColour (juce::TextButton::textColourOffId, juce::Colours::black);
            }
            pendingModifierLearnCallback = [safeAw, validChannels](int learnedCh, int learnedCC) {
                if (safeAw == nullptr) return;
                int chItem = 1;
                for (int i = 0; i < (int) validChannels.size(); ++i)
                    if (validChannels[(size_t) i] == learnedCh) { chItem = i + 1; break; }
                if (auto* chBox = safeAw->getComboBoxComponent ("ch"))
                    chBox->setSelectedId (chItem, juce::dontSendNotification);
                if (auto* ccEd = safeAw->getTextEditor ("cc"))
                    ccEd->setText (juce::String (learnedCC), false);
                if (auto* b = safeAw->getButton ("Auto Learn CC")) {
                    b->setButtonText ("Learned: Ch" + juce::String (learnedCh) + " CC#" + juce::String (learnedCC));
                    b->setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
                    b->setColour (juce::TextButton::textColourOffId, juce::Colours::black);
                }
            };
        };
    }

    aw->enterModalState (true, juce::ModalCallbackFunction::create ([this, aw, node, paramBox, paramLf, draftBindings, stashCurrentDraft, curveRow, extrasRow, curveDialogPtr, lfoDialogPtr](int res) {
        pendingModifierLearnCallback = nullptr;
        if (*curveDialogPtr != nullptr) (*curveDialogPtr)->exitModalState (0);
        if (*lfoDialogPtr != nullptr)   (*lfoDialogPtr)->exitModalState (0);
        if (paramBox != nullptr)        paramBox->setLookAndFeel (nullptr);
        if (res == 1) {
            stashCurrentDraft();

            auto storeBinding = [this, node](const MidiModifierBinding& entry) {
                bool hasStandardBinding = (entry.midiChannel > 0 && entry.ccNumber >= 0);
                bool hasFamcBinding     = (entry.famcBlockId > 0);
                bool shouldKeep         = (hasStandardBinding || hasFamcBinding || entry.lfoEnabled);
                int gId = (node != nullptr) ? (int) node->properties.getWithDefault ("globalSpilloverId", 0) : 0;
                if (gId > 0) {
                    for (int p = 0; p < 128; ++p) {
                        auto& pr = matrixStore.presets[(size_t) p];
                        juce::uint32 targetUidInPreset = (p == matrixStore.currentPreset) ? entry.nodeUID : 0;
                        if (targetUidInPreset == 0 && pr.graphStateXml != nullptr)
                            for (auto* nx : pr.graphStateXml->getChildIterator())
                                if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == gId)
                                    { targetUidInPreset = (juce::uint32) nx->getIntAttribute ("uid"); break; }
                        if (targetUidInPreset != 0) {
                            pr.modifiers.erase (std::remove_if (pr.modifiers.begin(), pr.modifiers.end(), [&](const MidiModifierBinding& existing) {
                                return existing.nodeUID == targetUidInPreset && existing.paramIndex == entry.paramIndex;
                            }), pr.modifiers.end());
                            if (shouldKeep) {
                                auto copyEntry = entry;
                                copyEntry.nodeUID = targetUidInPreset;
                                pr.modifiers.push_back (copyEntry);
                            }
                        }
                    }
                } else {
                    auto& mods = matrixStore.activePreset().modifiers;
                    mods.erase (std::remove_if (mods.begin(), mods.end(), [&](const MidiModifierBinding& existing) {
                        return existing.nodeUID == entry.nodeUID && existing.paramIndex == entry.paramIndex;
                    }), mods.end());
                    if (shouldKeep)
                        mods.push_back (entry);
                }
            };

            if (!draftBindings->empty()) {
                for (const auto& kv : *draftBindings)
                    storeBinding (kv.second);
                pushFullFamcSyncNow();
                markDirty();
            }
        }
        delete aw;
    }));
}

void MainComponent::applyModifierCC (int ch, int cc, int val)
{
    for (const auto& mod : matrixStore.activePreset().modifiers)
        if (mod.midiChannel == ch && mod.ccNumber == cc)
            if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID))) {
                if (mod.paramIndex < 0) {
                    auto uid = n->nodeID.uid;
                    if (val >= 1) {
                        ++autoEngageTimers[uid];
                        if (RigBlockComponent::isNodeBypassedOrSpilling (n))
                            setNodeBypassedWithGroups (n, false);
                    } else {
                        uint32_t gen = ++autoEngageTimers[uid];
                        int delayMs = juce::jlimit (0, 5000, mod.autoEngageOffDelayMs);
                        auto nodeId = n->nodeID;
                        if (delayMs <= 0) {
                            if (!RigBlockComponent::isNodeBypassedOrSpilling (n))
                                setNodeBypassedWithGroups (n, true);
                        } else {
                            juce::Timer::callAfterDelay (delayMs, [this, nodeId, uid, gen]() {
                                if (autoEngageTimers[uid] != gen) return;
                                if (auto* liveNode = mainGraph.getNodeForId (nodeId))
                                    if (!RigBlockComponent::isNodeBypassedOrSpilling (liveNode))
                                        setNodeBypassedWithGroups (liveNode, true);
                            });
                        }
                    }
                    continue;
                }
                if (auto* mmx = dynamic_cast<MatrixMixerProcessor*> (n->getProcessor())) {
                    if (mod.paramIndex >= MatrixMixerProcessor::sendGainBaseIdx) {
                        float t = mod.isMomentarySwitch ? (val >= 64 ? 1.0f : 0.0f) : mod.evaluateCurve (val / 127.0f);
                        mmx->setVirtualParamNormalized (mod.paramIndex, mod.minVal + t * (mod.maxVal - mod.minVal));
                        continue;
                    }
                }
                auto& params = n->getProcessor()->getParameters();
                if (mod.paramIndex >= 0 && mod.paramIndex < params.size()) {
                    float t = mod.isMomentarySwitch ? (val >= 64 ? 1.0f : 0.0f) : mod.evaluateCurve (val / 127.0f);
                    params[mod.paramIndex]->setValueNotifyingHost (mod.minVal + t * (mod.maxVal - mod.minVal));
                }
            }
}

void MainComponent::setTunerEngaged (bool engaged)
{
    tunerBtn.setToggleState (engaged, juce::dontSendNotification);
    waveEngine.tunerMuteActive.store (engaged, std::memory_order_relaxed);
    liveView.updateTunerData (canvasTunerOverlay.noteName, canvasTunerOverlay.cents, canvasTunerOverlay.hz, engaged);
    midiBridge.sendTunerStateToController (midiMerger, engaged);

    bool showFloating = (engaged && !liveView.isVisible());
    if (showFloating) {
        if (tunerWindow == nullptr) {
            struct FloatingTunerWin : public juce::DocumentWindow
            {
                MainComponent& owner;
                explicit FloatingTunerWin (MainComponent& o)
                    : DocumentWindow ("RigMatrix Tuner", juce::Colour (0xff101318), DocumentWindow::closeButton), owner (o)
                {
                    setUsingNativeTitleBar (true);
                    setAlwaysOnTop (true);
                    owner.canvasTunerOverlay.isCompact = false;
                    owner.canvasTunerOverlay.setSize (520, 290);
                    owner.canvasTunerOverlay.setVisible (true);
                    setContentNonOwned (&owner.canvasTunerOverlay, true);
                }
                ~FloatingTunerWin() override
                {
                    clearContentComponent();
                }
                bool keyPressed (const juce::KeyPress& k) override
                {
                    return owner.keyPressed (k);
                }
                void closeButtonPressed() override
                {
                    juce::MessageManager::callAsync ([this]() { owner.setTunerEngaged (false); });
                }
            };
            auto* win = new FloatingTunerWin (*this);
            win->centreAroundComponent (this, win->getWidth(), win->getHeight());
            win->setVisible (true);
            tunerWindow.reset (win);
        } else {
            canvasTunerOverlay.setVisible (true);
            tunerWindow->toFront (false);
        }
    } else {
        tunerWindow.reset();
        canvasTunerOverlay.setVisible (false);
    }
    resized();
}
void MainComponent::savePluginPresetToFile (juce::AudioProcessorGraph::Node::Ptr node)
{
    if (node == nullptr) return;
    auto* proc = node->getProcessor();
    auto* inst = dynamic_cast<juce::AudioPluginInstance*> (proc);
    auto targetId = node->nodeID;
    bool isAU = (inst != nullptr && inst->getPluginDescription().pluginFormatName == "AudioUnit");
    juce::String dotExt = (inst == nullptr) ? ".rgmpreset" : (isAU ? ".aupreset" : ".vstpreset");
    fileChooser = std::make_unique<juce::FileChooser> ("Save Module Preset", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*" + dotExt);
    fileChooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles, [this, targetId, dotExt](const juce::FileChooser& fc) {
        auto* liveNode = mainGraph.getNodeForId (targetId);
        if (liveNode == nullptr) return;
        auto* liveProc = liveNode->getProcessor();
        auto f = fc.getResult().withFileExtension (dotExt);
        if (f == juce::File()) return;
        juce::MemoryBlock mb;
        liveProc->getStateInformation (mb);
        f.replaceWithData (mb.getData(), mb.getSize());

    });
}

void MainComponent::loadPluginPresetFromFile (juce::AudioProcessorGraph::Node::Ptr node)
{
    if (node == nullptr) return;
    auto targetId = node->nodeID;
    fileChooser = std::make_unique<juce::FileChooser> ("Load Module Preset (.rgmpreset / .aupreset / .vstpreset)",
                                                      juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.rgmpreset;*.aupreset;*.vstpreset");
    fileChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this, targetId](const juce::FileChooser& fc) {
        auto* liveNode = mainGraph.getNodeForId (targetId);
        if (liveNode == nullptr) return;
        auto* liveProc = liveNode->getProcessor();
        auto f = fc.getResult();
        if (!f.existsAsFile()) return;
        pushUndoSnapshot();
        if (f.hasFileExtension (".aupreset")) {
            juce::MemoryBlock mb;
            if (f.loadFileAsData (mb) && mb.getSize() > 0) {
               #if JUCE_MAC
                if (mb.getSize() >= 6 && std::memcmp (mb.getData(), "bplist", 6) == 0) {
                    juce::ChildProcess plutil;
                    if (plutil.start (juce::StringArray { "/usr/bin/plutil", "-convert", "xml1", "-o", "-", f.getFullPathName() })) {
                        auto xmlText = plutil.readAllProcessOutput();
                        plutil.waitForProcessToFinish (2000);
                        if (xmlText.isNotEmpty())
                            mb.replaceAll (xmlText.toRawUTF8(), xmlText.getNumBytesAsUTF8());
                    }
                }
               #endif
                applyPluginStateSmoothly (liveProc, mb);
            }
        } else {
            juce::MemoryBlock mb;
            if (f.loadFileAsData (mb) && mb.getSize() > 0)
                liveProc->setStateInformation (mb.getData(), (int) mb.getSize());
        }
    });
}

/**
 * @brief Surgically updates only lastPreset and lastScene attributes inside the <MATRIX_CORE>
 *        opening tag on disk (64 KB streaming, atomic TemporaryFile) without saving unsaved Rig edits.
 */
/**
 * @brief Surgical header-only patcher updating lastPreset / lastScene inside <MATRIX_CORE ...>
 *        (streams the remainder of the file untouched) so "Start on Last Preset / Scene" never
 *        saves unsaved rig edits on exit. Replaces the file atomically via TemporaryFile.
 */
void MainComponent::patchLastPresetSceneInRigFile (const juce::File& file, int presetIdx, int sceneIdx) const
{
    if (!startOnLastPreset || !file.existsAsFile() || !file.hasWriteAccess())
        return;

    const int safePreset = juce::jlimit (0, 127, presetIdx);
    const int safeScene  = juce::jlimit (0, 127, sceneIdx);

    auto in = file.createInputStream();
    if (in == nullptr || !in->openedOk())
        return;

    constexpr int64_t chunkBytes = 65536;
    constexpr int64_t maxHeaderScanBytes = 1048576; // 1 MB safety cap for header search
    std::string header;
    header.reserve ((size_t) chunkBytes);

    const char needle[] = "<MATRIX_CORE";
    constexpr size_t needleLen = 12;
    size_t tagStart = std::string::npos;
    size_t tagEnd   = std::string::npos;

    auto tryLocateTag = [&]() -> bool {
        size_t pos = 0;
        while ((pos = header.find (needle, pos)) != std::string::npos) {
            const size_t after = pos + needleLen;
            if (after >= header.size())
                return false; // need more bytes
            const char next = header[after];
            if (next == ' ' || next == '\t' || next == '\r' || next == '\n' || next == '>' || next == '/') {
                char quote = 0;
                for (size_t i = after; i < header.size(); ++i) {
                    const char ch = header[i];
                    if (quote != 0) {
                        if (ch == quote) quote = 0;
                    } else if (ch == '"' || ch == '\'') {
                        quote = ch;
                    } else if (ch == '>') {
                        tagStart = pos;
                        tagEnd   = i + 1;
                        return true;
                    }
                }
                return false; // closing '>' not yet read
            }
            pos = after;
        }
        return false;
    };

    char buf[chunkBytes];
    while (!in->isExhausted() && (int64_t) header.size() < maxHeaderScanBytes) {
        const int n = in->read (buf, (int) chunkBytes);
        if (n <= 0) break;
        header.append (buf, (size_t) n);
        if (tryLocateTag())
            break;
    }

    if (tagStart == std::string::npos || tagEnd == std::string::npos || tagEnd <= tagStart)
        return;

    std::string tag = header.substr (tagStart, tagEnd - tagStart);
    bool changed = false;

    auto replaceOrInsertIntAttr = [&changed, needleLen] (std::string& t, const char* name, int val) {
        const std::string valStr = std::to_string (val);
        const size_t nameLen = std::strlen (name);
        size_t i = needleLen; // start right after "<MATRIX_CORE"
        while (i < t.size()) {
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n'))
                ++i;
            if (i >= t.size() || t[i] == '>' || t[i] == '/')
                break;

            const size_t attrStart = i;
            while (i < t.size() && t[i] != '=' && t[i] != ' ' && t[i] != '\t' && t[i] != '\r' && t[i] != '\n' && t[i] != '>' && t[i] != '/')
                ++i;
            const size_t attrLen = i - attrStart;

            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n'))
                ++i;
            if (i >= t.size() || t[i] != '=')
                continue;
            ++i; // skip '='
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n'))
                ++i;
            if (i >= t.size() || (t[i] != '"' && t[i] != '\''))
                continue;
            const char q = t[i++];
            const size_t valStart = i;
            while (i < t.size() && t[i] != q)
                ++i;
            if (i >= t.size())
                return; // malformed tag
            const size_t valEnd = i++;

            if (attrLen == nameLen && t.compare (attrStart, attrLen, name) == 0) {
                if (t.compare (valStart, valEnd - valStart, valStr) != 0) {
                    t.replace (valStart, valEnd - valStart, valStr);
                    changed = true;
                }
                return;
            }
        }

        // Attribute not present: insert right before "/>" or ">"
        size_t insertPos = t.rfind ('>');
        if (insertPos == std::string::npos)
            return;
        if (insertPos > 0 && t[insertPos - 1] == '/')
            --insertPos;
        const std::string insertion = std::string (" ") + name + "=\"" + valStr + "\"";
        t.insert (insertPos, insertion);
        changed = true;
    };

    replaceOrInsertIntAttr (tag, "lastPreset", safePreset);
    replaceOrInsertIntAttr (tag, "lastScene",  safeScene);
    if (!changed)
        return;

    bool writeOk = false;
    {
        juce::TemporaryFile temp (file);
        {
            juce::FileOutputStream out (temp.getFile());
            if (out.openedOk()) {
                out.write (header.data(), tagStart);
                out.write (tag.data(), tag.size());
                if (tagEnd < header.size())
                    out.write (header.data() + tagEnd, header.size() - tagEnd);
                while (!in->isExhausted()) {
                    const int n = in->read (buf, (int) chunkBytes);
                    if (n <= 0) break;
                    out.write (buf, (size_t) n);
                }
                out.flush();
                writeOk = !out.getStatus().failed();
            }
        }
        in.reset(); // close source handle before atomic replace (Windows safety)
        if (writeOk)
            writeOk = temp.overwriteTargetFileWithTemporary();
    }

   #if JUCE_MAC
    if (writeOk) {
        juce::ChildProcess hideExtProc;
        if (hideExtProc.start (juce::StringArray { "/usr/bin/xattr", "-wx", "com.apple.FinderInfo",
                                                   "0000000000000000001000000000000000000000000000000000000000000000",
                                                   file.getFullPathName() }))
            hideExtProc.waitForProcessToFinish (1000);
    }
   #endif
}

/// @brief Serializes Concert settings, <RIG_GLOBAL>, 128 Presets/Scenes, views, and lastPreset/lastScene to XML.
/**
 * @brief Serializes the entire Concert (<MATRIX_CORE>) into XML:
 *        - Global blocks (globalSpilloverId > 0) are written ONCE inside <RIG_GLOBAL>.
 *        - <PRESET_DATA> strips Base64 states from globals to prevent 15-23 MB file inflation.
 *        - <MODIFIER>/<SMODIFIER> entries are strictly deduplicated and exclude globals.
 */
std::unique_ptr<juce::XmlElement> MainComponent::saveModuleState() const
{
    auto root = std::make_unique<juce::XmlElement> ("MATRIX_CORE");
    root->setAttribute ("appVersion", ProjectInfo::versionString);
    root->setAttribute ("schemaVersion", 3);
    root->setAttribute ("mainViewMode", liveView.isVisible() ? 2 : (pedalboardView.isVisible() ? 1 : 0));
    root->setAttribute ("liveViewLooperTab", liveView.looperTabActive);
    root->setAttribute ("liveViewTab", liveView.activeTab);
    root->setAttribute ("lastPreset", juce::jlimit (0, 127, matrixStore.currentPreset));
    root->setAttribute ("lastScene", juce::jlimit (0, 127, matrixStore.currentScene));
    root->setAttribute ("multiCpu", multiCpuBtn.getToggleState());
    root->setAttribute ("syncMode", midiBridge.syncMode);
    root->setAttribute ("systemChannel", midiBridge.systemChannel);
    root->setAttribute ("tunerCC", midiBridge.tunerToggleCC);
    root->setAttribute ("tapCC", midiBridge.tapTempoCC);
    root->setAttribute ("saveSceneCC", midiBridge.saveSceneCC);
    root->setAttribute ("savePresetCC", midiBridge.savePresetCC);
    root->setAttribute ("revertAllCC", midiBridge.revertAllCC);
    root->setAttribute ("tapTargetTaps", waveEngine.tempoEngine.targetTaps.load());
    root->setAttribute ("presetOffset", presetDisplayOffset);
    root->setAttribute ("sceneRevert", matrixStore.sceneRevert);
    root->setAttribute ("softThru", midiMerger.softThruEnabled);
    root->setAttribute ("midiClockOut", waveEngine.tempoEngine.sendMidiClockOut.load());
    root->setAttribute ("useCustomPcMap", midiBridge.useCustomPcMap);
    root->setAttribute ("midiOutId", deviceManager.getDefaultMidiOutputIdentifier());
    root->setAttribute ("tunerRefA4", (double) waveEngine.tunerEngine.referenceA4Hz.load());
    root->setAttribute ("rigNetWasMaster", stageNet.isMasterRole.load());
    root->setAttribute ("rigSlaveRetCh", stageNet.slaveReservedReturnChannels.load (std::memory_order_relaxed));
    for (int s = 0; s < StageNetworkSyncEngine::maxReturnSlaves; ++s) {
        const auto& slot = stageNet.masterReturnSlots[(size_t) s];
        if (slot.reservedForSession && slot.slaveName.isNotEmpty()) {
            auto* rs = root->createNewChildElement ("NET_RETURN_SLOT");
            rs->setAttribute ("name", slot.slaveName);
            rs->setAttribute ("ch", slot.numChannels);
        }
    }
    if (auto* dev = deviceManager.getCurrentAudioDevice()) {
        root->setAttribute ("concertSampleRate", dev->getCurrentSampleRate());
        root->setAttribute ("concertBufferSize", dev->getCurrentBufferSizeSamples());
    }
    for (const auto& kv : midiBridge.famcBlockToCC) {
        auto* fm = root->createNewChildElement ("FAMC_CC");
        fm->setAttribute ("id", kv.first); fm->setAttribute ("cc", kv.second);
        int xy = midiBridge.famcBlockToXYCC.count (kv.first) ? midiBridge.famcBlockToXYCC.at (kv.first) : -1;
        fm->setAttribute ("xycc", xy);
    }
    if (auto devXml = deviceManager.createStateXml()) root->addChildElement (devXml.release());

    for (int i = 0; i < 128; ++i) {
        if (midiBridge.pcMap[(size_t) i].targetPreset != i || midiBridge.pcMap[(size_t) i].targetScene != 0) {
            auto* pm = root->createNewChildElement ("PCMAP");
            pm->setAttribute ("pc", i); pm->setAttribute ("pr", midiBridge.pcMap[(size_t) i].targetPreset); pm->setAttribute ("sc", midiBridge.pcMap[(size_t) i].targetScene);
        }
    }
    for (const auto& rg : matrixStore.rigGroups) {
        auto* rgx = root->createNewChildElement ("RIG_GROUP");
        rgx->setAttribute ("name", rg.name);
        for (int gId : rg.globalSpilloverIds)
            rgx->createNewChildElement ("MEMBER")->setAttribute ("gid", gId);
    }
    for (int i = 0; i < 4; ++i) {
        const auto& sl = matrixStore.curveMemorySlots[(size_t) i];
        if (!sl.used) continue;
        MidiModifierBinding tmp;
        tmp.curveX = sl.curveX;
        tmp.curvePoints = sl.curvePoints;
        auto* cx = root->createNewChildElement ("CURVE_SLOT");
        cx->setAttribute ("idx", i);
        cx->setAttribute ("bezier", sl.curveBezier ? 1 : 0);
        cx->setAttribute ("curve", tmp.serializeCurve());
        cx->setAttribute ("curveX", tmp.serializeCurveX());
    }

    // 1. Serialize each Global block (S/O & GLB) ONCE at the root of the Rig
    std::set<int> savedGlobalIds;
    auto writeGlobalXml = [&](const juce::XmlElement* srcNx) {
        int gId = srcNx->getIntAttribute ("globalSpilloverId", 0);
        if (gId <= 0 || savedGlobalIds.count (gId) > 0) return;
        savedGlobalIds.insert (gId);
        auto* gx = new juce::XmlElement (*srcNx);
        gx->setTagName ("RIG_GLOBAL");
        auto syncGlobalMidiFollow = [&](juce::AudioProcessorGraph::Node* srcNode) {
            if (srcNode == nullptr) return;
            int gfGId = (int) srcNode->properties.getWithDefault ("midiFollowGlobalId", 0);
            int gfUid = (int) srcNode->properties.getWithDefault ("midiFollowLocalUid", 0);
            if (gfGId > 0) gx->setAttribute ("midiFollowGlobalId", gfGId); else gx->removeAttribute ("midiFollowGlobalId");
            if (gfUid > 0) gx->setAttribute ("midiFollowLocalUid", gfUid); else gx->removeAttribute ("midiFollowLocalUid");
        };
        if (auto* liveNode = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID ((juce::uint32) srcNx->getIntAttribute ("uid", 0)))) {
            juce::MemoryBlock mb;
            liveNode->getProcessor()->getStateInformation (mb);
            if (mb.getSize() > 0) gx->setAttribute ("state", mb.toBase64Encoding());
            gx->setAttribute ("color", liveNode->properties.getWithDefault ("color", "ff4ea8de").toString());
            syncGlobalMidiFollow (liveNode);
        } else {
            for (auto* n : mainGraph.getNodes())
                if ((int) n->properties.getWithDefault ("globalSpilloverId", 0) == gId) {
                    juce::MemoryBlock mb;
                    n->getProcessor()->getStateInformation (mb);
                    if (mb.getSize() > 0) gx->setAttribute ("state", mb.toBase64Encoding());
                    gx->setAttribute ("color", n->properties.getWithDefault ("color", "ff4ea8de").toString());
                    syncGlobalMidiFollow (n);
                    break;
                }
        }
        root->addChildElement (gx);
    };
    for (int p = 0; p < 128; ++p) {
        const auto& pr = matrixStore.presets[(size_t) p];
        if (!pr.isConfigured || pr.graphStateXml == nullptr) continue;
        for (auto* nx : pr.graphStateXml->getChildIterator())
            if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) > 0)
                writeGlobalXml (nx);
    }

    for (int p = 0; p < 128; ++p) {
        const auto& pr = matrixStore.presets[(size_t) p]; if (!pr.isConfigured || pr.graphStateXml == nullptr) continue;
        auto* px = root->createNewChildElement ("PRESET"); px->setAttribute ("idx", p); px->setAttribute ("name", pr.name);
        px->setAttribute ("treeExpanded", presetTreePanel.expandedPresets.count (p) > 0);

        // Copy <PRESET_DATA> while stripping global Base64 blobs (avoids duplicating ~30 KB each)
        auto* lightGraph = new juce::XmlElement (*pr.graphStateXml);
        std::set<int> globalUidsInPreset;
        for (auto* nx : lightGraph->getChildIterator()) {
            if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) > 0) {
                globalUidsInPreset.insert (nx->getIntAttribute ("uid", 0));
                nx->removeAttribute ("state");
                while (nx->getNumChildElements() > 0)
                    nx->removeChildElement (nx->getFirstChildElement(), true);
            }
        }
        px->addChildElement (lightGraph);
        auto toXmlUid = [this](juce::uint32 rawUid) -> int {
            if (auto* node = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (rawUid))) {
                int pUid = (int) node->properties.getWithDefault ("pooledUid", (int) rawUid);
                if (pUid > 0 && (juce::uint32) pUid < 0x40000000u) return pUid;
            }
            return (int) rawUid;
        };
        for (const auto& grp : pr.groups) {
            auto* gx = px->createNewChildElement ("GROUP"); gx->setAttribute ("name", grp.name);
            for (auto uid : grp.memberUIDs) gx->createNewChildElement ("MEMBER")->setAttribute ("uid", toXmlUid (uid));
        }
        std::set<juce::String> seenPresetMods;
        for (const auto& mod : pr.modifiers) {
            int xUid = toXmlUid (mod.nodeUID);
            juce::String key = juce::String (xUid) + ":" + juce::String (mod.paramIndex) + ":" + juce::String (mod.midiChannel) + ":" + juce::String (mod.ccNumber) + ":" + juce::String (mod.famcBlockId) + ":" + juce::String (mod.famcXY);
            if (!seenPresetMods.insert (key).second) continue;
            auto* mx = px->createNewChildElement ("MODIFIER");
            mx->setAttribute ("uid", xUid); mx->setAttribute ("param", mod.paramIndex);
            mx->setAttribute ("ch", mod.midiChannel); mx->setAttribute ("cc", mod.ccNumber); mx->setAttribute ("famcBlk", mod.famcBlockId); mx->setAttribute ("famcXY", mod.famcXY);
            mx->setAttribute ("sw", mod.isMomentarySwitch); mx->setAttribute ("offDelay", mod.autoEngageOffDelayMs); mx->setAttribute ("min", mod.minVal); mx->setAttribute ("max", mod.maxVal);
            mx->setAttribute ("curve", mod.serializeCurve());
            mx->setAttribute ("curveX", mod.serializeCurveX());
            mx->setAttribute ("curveBezier", mod.curveBezier ? 1 : 0);
            mx->setAttribute ("lfo", mod.lfoEnabled ? 1 : 0);
            mx->setAttribute ("lfoWave", mod.lfoWaveform);
            mx->setAttribute ("lfoSync", mod.lfoTempoSync);
            mx->setAttribute ("lfoDiv", mod.lfoSyncDivIdx);
            mx->setAttribute ("lfoMs", (double) mod.lfoPeriodMs);
        }
        if (!pr.pedalboardItems.empty()) {
            auto* pbx = px->createNewChildElement ("PEDALBOARD");
            for (const auto& item : pr.pedalboardItems) {
                auto* ix = pbx->createNewChildElement ("PB_ITEM");
                ix->setAttribute ("global", item.isGlobal);
                if (item.isGlobal) ix->setAttribute ("gid", item.globalId);
                else               ix->setAttribute ("uid", toXmlUid (item.localNodeUID));
            }
        }
        for (int s = 0; s < 128; ++s) {
            const auto& sc = pr.scenes[(size_t) s]; if (!sc.isConfigured && !sc.isUsedInSidebar) continue;
            auto* sx = px->createNewChildElement ("SCENE");
            sx->setAttribute ("idx", s); sx->setAttribute ("name", sc.name);
            sx->setAttribute ("usedInSidebar", sc.isUsedInSidebar);
            sx->setAttribute ("inGainDb", (double) sc.inputGainDb);
            sx->setAttribute ("outGainDb", (double) sc.outputGainDb);
            sx->setAttribute ("defaultBpm", (double) sc.defaultBpm);
        for (const auto& st : sc.nodeStates) {
            auto* ns = sx->createNewChildElement ("NSTATE");
            ns->setAttribute ("uid", toXmlUid (st.nodeUID));
            ns->setAttribute ("byp", st.bypassed);
            ns->setAttribute ("bypassCC", st.bypassCC);
            ns->setAttribute ("famcBlockId", st.famcBlockId);
            ns->setAttribute ("famcXY", st.famcXY);
            if (st.hasPos) { ns->setAttribute ("x", st.x); ns->setAttribute ("y", st.y); }
            ns->setAttribute ("mix", st.mixValue);
            bool isGlobalNode = (globalUidsInPreset.count ((int) st.nodeUID) > 0 || globalUidsInPreset.count (toXmlUid (st.nodeUID)) > 0);
            if (!isGlobalNode) {
                if (auto* nPtr = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (st.nodeUID)))
                    if (RigBlockComponent::isNodeGlobalRig (nPtr)
                        || dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (nPtr->getProcessor()) != nullptr)
                        isGlobalNode = true;
            }
            if (!isGlobalNode && st.pluginState.getSize() > 0) {
                ns->setAttribute ("state", st.pluginState.toBase64Encoding());
                if (!st.paramValues.empty()) {
                    juce::StringArray vals;
                    for (float v : st.paramValues) vals.add (juce::String (v, 6));
                    ns->setAttribute ("params", vals.joinIntoString (","));
                }
            }
        }
            for (const auto& cn : sc.connections) { auto* nc = sx->createNewChildElement ("SCONN"); nc->setAttribute ("src", toXmlUid (cn.srcUID)); nc->setAttribute ("srcCh", cn.srcCh); nc->setAttribute ("dst", toXmlUid (cn.dstUID)); nc->setAttribute ("dstCh", cn.dstCh); }
            std::set<juce::String> seenSceneMods;
            for (const auto& mod : sc.modifiers) {
                int xUid = toXmlUid (mod.nodeUID);
                if (globalUidsInPreset.count ((int) mod.nodeUID) > 0 || globalUidsInPreset.count (xUid) > 0) continue;
                juce::String key = juce::String (xUid) + ":" + juce::String (mod.paramIndex) + ":" + juce::String (mod.midiChannel) + ":" + juce::String (mod.ccNumber) + ":" + juce::String (mod.famcBlockId) + ":" + juce::String (mod.famcXY);
                if (!seenSceneMods.insert (key).second) continue;
                auto* mx = sx->createNewChildElement ("SMODIFIER");
                mx->setAttribute ("uid", xUid); mx->setAttribute ("param", mod.paramIndex);
                mx->setAttribute ("ch", mod.midiChannel); mx->setAttribute ("cc", mod.ccNumber); mx->setAttribute ("famcBlk", mod.famcBlockId); mx->setAttribute ("famcXY", mod.famcXY);
                mx->setAttribute ("sw", mod.isMomentarySwitch); mx->setAttribute ("offDelay", mod.autoEngageOffDelayMs); mx->setAttribute ("min", mod.minVal); mx->setAttribute ("max", mod.maxVal);
                mx->setAttribute ("curve", mod.serializeCurve());
                mx->setAttribute ("curveX", mod.serializeCurveX());
                mx->setAttribute ("curveBezier", mod.curveBezier ? 1 : 0);
                mx->setAttribute ("lfo", mod.lfoEnabled ? 1 : 0);
                mx->setAttribute ("lfoWave", mod.lfoWaveform);
                mx->setAttribute ("lfoSync", mod.lfoTempoSync);
                mx->setAttribute ("lfoDiv", mod.lfoSyncDivIdx);
                mx->setAttribute ("lfoMs", (double) mod.lfoPeriodMs);
            }
        }
    }
    return root;
}

/**
 * @brief Deserializes <MATRIX_CORE> preserving full backward compatibility with v1..v3 rigs:
 *        re-injects <RIG_GLOBAL> states, clears conflicts with reserved system CCs, checks
 *        LOOPER6 MIDI channel conflicts, restores mainViewMode, and triggers preset pre-warming.
 */
void MainComponent::loadModuleState (const juce::XmlElement& root)
{
    int fileSchemaVersion = root.getIntAttribute ("schemaVersion", 1);
    juce::String fileAppVersion = root.getStringAttribute ("appVersion", "legacy");
    juce::ignoreUnused (fileSchemaVersion, fileAppVersion);

    stageNet.resetSessionReturnSlots (true);
    stageNet.slaveReservedReturnChannels.store (0, std::memory_order_relaxed);
    liveView.clearEmbeddedLooper();
    for (auto* w : openWindows) w->setVisible (false);
    openWindows.clear();
    {
        const juce::ScopedLock sl (mainGraph.getCallbackLock());
        std::vector<juce::AudioProcessorGraph::NodeID> toRemove;
        for (auto* n : mainGraph.getNodes())
            if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) == nullptr)
                toRemove.push_back (n->nodeID);
        for (const auto& c : mainGraph.getConnections()) mainGraph.removeConnection (c);
        for (auto id : toRemove) mainGraph.removeNode (id);
        ensurePermanentRigIoNodes();
    }
    if (root.hasAttribute ("multiCpu")) {
        bool mc = root.getBoolAttribute ("multiCpu", true); multiCpuBtn.setToggleState (mc, juce::dontSendNotification); waveEngine.multiCoreEnabled.store (mc); }
    if (root.hasAttribute ("syncMode")) midiBridge.syncMode = juce::jlimit (0, 2, root.getIntAttribute ("syncMode", 0));
    midiBridge.systemChannel   = juce::jlimit (1, 16, root.getIntAttribute ("systemChannel", 1));
    midiBridge.tunerToggleCC   = juce::jlimit (0, 127, root.getIntAttribute ("tunerCC", 15));
    midiBridge.tapTempoCC      = juce::jlimit (0, 127, root.getIntAttribute ("tapCC", 36));
    midiBridge.saveSceneCC     = juce::jlimit (0, 127, root.getIntAttribute ("saveSceneCC", 16));
    midiBridge.savePresetCC    = juce::jlimit (0, 127, root.getIntAttribute ("savePresetCC", 17));
    midiBridge.revertAllCC     = juce::jlimit (0, 127, root.getIntAttribute ("revertAllCC", 18));
    if (root.hasAttribute ("tapTargetTaps")) waveEngine.tempoEngine.targetTaps.store (juce::jlimit (2, 5, root.getIntAttribute ("tapTargetTaps", 4)));
    presetDisplayOffset        = root.getIntAttribute ("presetOffset", 0);
    matrixStore.sceneRevert    = root.getBoolAttribute ("sceneRevert", true);
    midiMerger.softThruEnabled = root.getBoolAttribute ("softThru", true);
    if (root.hasAttribute ("liveViewTab"))
        liveView.setActiveTab (root.getIntAttribute ("liveViewTab", LiveStageView::TabScenes));
    else
        liveView.setLooperTabActive (root.getBoolAttribute ("liveViewLooperTab", false));
    const int loadedMainViewMode = juce::jlimit (0, 2, root.getIntAttribute ("mainViewMode", 0));
    const int loadedLastPreset   = juce::jlimit (0, 127, root.getIntAttribute ("lastPreset", 0));
    const int loadedLastScene    = juce::jlimit (0, 127, root.getIntAttribute ("lastScene", 0));
    waveEngine.tempoEngine.sendMidiClockOut.store (root.getBoolAttribute ("midiClockOut", false));
    midiBridge.useCustomPcMap  = root.getBoolAttribute ("useCustomPcMap", false);
    for (auto* fm : root.getChildIterator()) if (fm->hasTagName ("FAMC_CC")) {
        int bId = fm->getIntAttribute ("id");
        midiBridge.famcBlockToCC[bId] = juce::jlimit (0, 127, fm->getIntAttribute ("cc"));
        if (fm->hasAttribute ("xycc"))
            midiBridge.famcBlockToXYCC[bId] = fm->getIntAttribute ("xycc", -1);
    }
    if (auto* devXml = root.getChildByName ("DEVICESETUP")) deviceManager.initialise (256, 256, devXml, true);
    if (root.hasAttribute ("concertSampleRate")) {
        auto setup = deviceManager.getAudioDeviceSetup();
        double targetSr = root.getDoubleAttribute ("concertSampleRate", setup.sampleRate);
        int targetBs    = root.getIntAttribute ("concertBufferSize", setup.bufferSize);
        if (std::abs (setup.sampleRate - targetSr) > 1.0 || setup.bufferSize != targetBs) {
            setup.sampleRate = targetSr;
            setup.bufferSize = targetBs;
            deviceManager.setAudioDeviceSetup (setup, true);
        }
    }
    if (root.hasAttribute ("midiOutId")) deviceManager.setDefaultMidiOutputDevice (root.getStringAttribute ("midiOutId"));
    if (root.hasAttribute ("tunerRefA4")) waveEngine.tunerEngine.referenceA4Hz.store (juce::jlimit (415.0f, 466.0f, (float) root.getDoubleAttribute ("tunerRefA4", 440.0)));
    std::vector<std::pair<juce::String, int>> savedRetSlots;
    for (auto* rs : root.getChildIterator())
        if (rs->hasTagName ("NET_RETURN_SLOT"))
            savedRetSlots.push_back ({ rs->getStringAttribute ("name"), rs->getIntAttribute ("ch", 0) });
    stageNet.configurePersistentReturnSlots (savedRetSlots);
    stageNet.slaveReservedReturnChannels.store (juce::jlimit (0, 8, root.getIntAttribute ("rigSlaveRetCh", 0)), std::memory_order_relaxed);
    if (root.getBoolAttribute ("rigNetWasMaster", false) && stageNet.networkEnabled && !stageNet.isFohMultiBandMode())
        stageNet.promoteToMaster();
    syncAudioChannelsFromDevice();

    for (int i = 0; i < 128; ++i) { midiBridge.pcMap[(size_t) i].targetPreset = i; midiBridge.pcMap[(size_t) i].targetScene = 0; }
    for (auto* pm : root.getChildIterator()) if (pm->hasTagName ("PCMAP")) {
        int pc = juce::jlimit (0, 127, pm->getIntAttribute ("pc"));
        midiBridge.pcMap[(size_t) pc].targetPreset = juce::jlimit (0, 127, pm->getIntAttribute ("pr"));
        midiBridge.pcMap[(size_t) pc].targetScene  = juce::jlimit (0, 127, pm->getIntAttribute ("sc"));
    }

    presetTreePanel.expandedPresets.clear();
    matrixStore.rigGroups.clear();
    for (auto* rgx : root.getChildIterator()) if (rgx->hasTagName ("RIG_GROUP")) {
        RigGlobalGroup rg; rg.name = rgx->getStringAttribute ("name", "Rig Group");
        for (auto* mb : rgx->getChildIterator()) if (mb->hasTagName ("MEMBER")) rg.globalSpilloverIds.push_back (mb->getIntAttribute ("gid"));
        matrixStore.rigGroups.push_back (std::move (rg));
    }
    for (auto& sl : matrixStore.curveMemorySlots) sl = CurveMemorySlot {};
    for (auto* cx : root.getChildIterator()) if (cx->hasTagName ("CURVE_SLOT")) {
        int idx = cx->getIntAttribute ("idx", -1);
        if (idx >= 0 && idx < 4) {
            MidiModifierBinding tmp;
            tmp.deserializeCurve (cx->getStringAttribute ("curve"));
            tmp.deserializeCurveX (cx->getStringAttribute ("curveX"));
            auto& sl = matrixStore.curveMemorySlots[(size_t) idx];
            sl.used        = true;
            sl.curveBezier = cx->getBoolAttribute ("bezier", false);
            sl.curveX      = tmp.curveX;
            sl.curvePoints = tmp.curvePoints;
        }
    }
    for (int i = 0; i < 128; ++i) {
        auto& pr = matrixStore.presets[(size_t) i];
        pr.name = "Preset " + juce::String (i).paddedLeft ('0', 3);
        pr.isConfigured = false; pr.graphStateXml.reset(); pr.groups.clear(); pr.modifiers.clear(); pr.pedalboardItems.clear();
        for (int s = 0; s < 128; ++s) {
            auto& sc = pr.scenes[(size_t) s];
            sc.name = "Scene " + juce::String (s + 1);
            sc.isConfigured = false; sc.isUsedInSidebar = false; sc.inputGainDb = 0.0f; sc.outputGainDb = 0.0f; sc.defaultBpm = 0.0f; sc.nodeStates.clear(); sc.connections.clear();
        }
    }

    for (auto* px : root.getChildIterator()) if (px->hasTagName ("PRESET")) {
        int pIdx = juce::jlimit (0, 127, px->getIntAttribute ("idx")); auto& pr = matrixStore.presets[(size_t) pIdx]; pr.isConfigured = true; pr.name = px->getStringAttribute ("name", pr.name);
        if (px->getBoolAttribute ("treeExpanded", pIdx == 0)) presetTreePanel.expandedPresets.insert (pIdx);
        if (auto* gXml = px->getChildByName ("PRESET_DATA")) pr.graphStateXml = std::make_unique<juce::XmlElement> (*gXml);
        if (auto* pbx = px->getChildByName ("PEDALBOARD"))
            for (auto* ix : pbx->getChildIterator())
                if (ix->hasTagName ("PB_ITEM")) {
                    PedalboardItemRef ref;
                    ref.isGlobal = ix->getBoolAttribute ("global", false);
                    ref.globalId = ix->getIntAttribute ("gid", 0);
                    ref.localNodeUID = (juce::uint32) ix->getIntAttribute ("uid", 0);
                    pr.pedalboardItems.push_back (ref);
                }
        for (auto* gx : px->getChildIterator()) if (gx->hasTagName ("GROUP")) {
            ExclusiveGroup eg; eg.name = gx->getStringAttribute ("name", "Group");
            for (auto* mb : gx->getChildIterator()) if (mb->hasTagName ("MEMBER")) eg.memberUIDs.push_back ((juce::uint32) mb->getIntAttribute ("uid"));
            pr.groups.push_back (std::move (eg));
        }
        for (auto* mx : px->getChildIterator()) if (mx->hasTagName ("MODIFIER")) {
            MidiModifierBinding mod;
            mod.nodeUID = (juce::uint32) mx->getIntAttribute ("uid"); mod.paramIndex = mx->getIntAttribute ("param");
            mod.midiChannel = mx->getIntAttribute ("ch", 2); mod.ccNumber = mx->getIntAttribute ("cc", 1); mod.famcBlockId = mx->getIntAttribute ("famcBlk", 0); mod.famcXY = mx->getIntAttribute ("famcXY", 0);
            mod.isMomentarySwitch = mx->getBoolAttribute ("sw", false);
            mod.autoEngageOffDelayMs = mx->getIntAttribute ("offDelay", 250);
            mod.minVal = (float) mx->getDoubleAttribute ("min", 0.0); mod.maxVal = (float) mx->getDoubleAttribute ("max", 1.0);
            mod.deserializeCurve (mx->getStringAttribute ("curve"));
            mod.deserializeCurveX (mx->getStringAttribute ("curveX"));
            mod.curveBezier   = mx->getBoolAttribute ("curveBezier", false);
            mod.lfoEnabled    = mx->getBoolAttribute ("lfo", false);
            mod.lfoWaveform   = juce::jlimit (0, 2, mx->getIntAttribute ("lfoWave", 0));
            mod.lfoTempoSync  = mx->getBoolAttribute ("lfoSync", true);
            mod.lfoSyncDivIdx = juce::jlimit (0, 12, mx->getIntAttribute ("lfoDiv", 6));
            mod.lfoPeriodMs   = juce::jlimit (20.0f, 10000.0f, (float) mx->getDoubleAttribute ("lfoMs", 500.0));
            pr.modifiers.push_back (mod);
        }
        for (auto* sx : px->getChildIterator()) if (sx->hasTagName ("SCENE")) {
            int sIdx = juce::jlimit (0, 127, sx->getIntAttribute ("idx"));
            auto& sc = pr.scenes[(size_t) sIdx];
            sc.isConfigured = true; sc.name = sx->getStringAttribute ("name", sc.name);
            sc.isUsedInSidebar = sx->getBoolAttribute ("usedInSidebar", sIdx == 0);
            sc.inputGainDb  = (float) sx->getDoubleAttribute ("inGainDb", 0.0);
            sc.outputGainDb = (float) sx->getDoubleAttribute ("outGainDb", 0.0);
            sc.defaultBpm   = (float) sx->getDoubleAttribute ("defaultBpm", 0.0);
        for (auto* ns : sx->getChildIterator()) if (ns->hasTagName ("NSTATE")) {
            NodeSnapshotState st;
            st.nodeUID     = (juce::uint32) ns->getIntAttribute ("uid");
            st.bypassed    = ns->getBoolAttribute ("byp");
            st.bypassCC    = ns->getIntAttribute ("bypassCC", -1);
            st.famcBlockId = ns->getIntAttribute ("famcBlockId", 0);
            st.famcXY      = ns->getIntAttribute ("famcXY", 0);
            if (ns->hasAttribute ("x") && ns->hasAttribute ("y")) {
                st.x = ns->getIntAttribute ("x", 120);
                st.y = ns->getIntAttribute ("y", 120);
                st.hasPos = true;
            }
            if (!ns->hasAttribute ("bypassCC") && !ns->hasAttribute ("famcBlockId") && pr.graphStateXml != nullptr) {
                for (auto* gNode : pr.graphStateXml->getChildIterator())
                    if (gNode->hasTagName ("NODE") && (juce::uint32) gNode->getIntAttribute ("uid") == st.nodeUID) {
                        st.bypassCC    = gNode->getIntAttribute ("bypassCC", -1);
                        st.famcBlockId = gNode->getIntAttribute ("famcBlockId", 0);
                        st.famcXY      = gNode->getIntAttribute ("famcXY", 0);
                        break;
                    }
            }
            st.mixValue = (float) ns->getDoubleAttribute ("mix", 0.5);
            st.pluginState.fromBase64Encoding (ns->getStringAttribute ("state"));
            auto paramStr = ns->getStringAttribute ("params");
            if (paramStr.isNotEmpty()) {
                auto tokens = juce::StringArray::fromTokens (paramStr, ",", "");
                st.paramValues.reserve ((size_t) tokens.size());
                for (const auto& tok : tokens)
                    st.paramValues.push_back (tok.getFloatValue());
            }
            sc.nodeStates.push_back (std::move (st));
        }
            for (auto* nc : sx->getChildIterator()) if (nc->hasTagName ("SCONN")) sc.connections.push_back ({ (juce::uint32) nc->getIntAttribute ("src"), nc->getIntAttribute ("srcCh"), (juce::uint32) nc->getIntAttribute ("dst"), nc->getIntAttribute ("dstCh") });
            for (auto* mx : sx->getChildIterator()) if (mx->hasTagName ("SMODIFIER")) {
                MidiModifierBinding mod;
                mod.nodeUID = (juce::uint32) mx->getIntAttribute ("uid"); mod.paramIndex = mx->getIntAttribute ("param");
                mod.midiChannel = mx->getIntAttribute ("ch", 2); mod.ccNumber = mx->getIntAttribute ("cc", 1); mod.famcBlockId = mx->getIntAttribute ("famcBlk", 0); mod.famcXY = mx->getIntAttribute ("famcXY", 0);
                mod.isMomentarySwitch = mx->getBoolAttribute ("sw", false);
                mod.autoEngageOffDelayMs = mx->getIntAttribute ("offDelay", 250);
                mod.minVal = (float) mx->getDoubleAttribute ("min", 0.0); mod.maxVal = (float) mx->getDoubleAttribute ("max", 1.0);
                mod.deserializeCurve (mx->getStringAttribute ("curve"));
                mod.deserializeCurveX (mx->getStringAttribute ("curveX"));
                mod.curveBezier   = mx->getBoolAttribute ("curveBezier", false);
                mod.lfoEnabled    = mx->getBoolAttribute ("lfo", false);
                mod.lfoWaveform   = juce::jlimit (0, 2, mx->getIntAttribute ("lfoWave", 0));
                mod.lfoTempoSync  = mx->getBoolAttribute ("lfoSync", true);
                mod.lfoSyncDivIdx = juce::jlimit (0, 12, mx->getIntAttribute ("lfoDiv", 6));
                mod.lfoPeriodMs   = juce::jlimit (20.0f, 10000.0f, (float) mx->getDoubleAttribute ("lfoMs", 500.0));
                sc.modifiers.push_back (mod);
            }
        }
    }
    // Automatically clear any module bypassCC colliding with a reserved system CC (e.g. CC 18 Revert All)
    auto isReservedSysCC = [&](int cc) -> bool {
        return cc >= 0 && (cc == midiBridge.sceneSelectCC || cc == midiBridge.tunerToggleCC
                        || cc == midiBridge.tapTempoCC    || cc == midiBridge.saveSceneCC
                        || cc == midiBridge.savePresetCC  || cc == midiBridge.revertAllCC);
    };
    juce::StringArray clearedReservedWarnings;
    for (auto& pr : matrixStore.presets) {
        if (pr.graphStateXml != nullptr)
            for (auto* nx : pr.graphStateXml->getChildIterator()) {
                int oldCC = nx->getIntAttribute ("bypassCC", -1);
                if (nx->hasTagName ("NODE") && isReservedSysCC (oldCC)) {
                    nx->setAttribute ("bypassCC", -1);
                    juce::String modName = nx->getStringAttribute ("type", "Module");
                    if (auto* dXml = nx->getFirstChildElement())
                        if (dXml->getStringAttribute ("name").isNotEmpty()) modName = dXml->getStringAttribute ("name");
                    clearedReservedWarnings.addIfNotAlreadyThere (pr.name + " -> " + modName + " (CC " + juce::String (oldCC) + ")");
                }
            }
        for (auto& sc : pr.scenes)
            for (auto& st : sc.nodeStates)
                if (isReservedSysCC (st.bypassCC))
                    st.bypassCC = -1;
    }
    if (!clearedReservedWarnings.isEmpty()) {
        juce::String listTxt = clearedReservedWarnings.joinIntoString (juce::String (juce::CharPointer_UTF8 ("\n\xe2\x80\xa2 ")));
        juce::MessageManager::callAsync ([listTxt]() {
            juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::InfoIcon,
                "Reserved System MIDI CC Cleared",
                juce::String (juce::CharPointer_UTF8 ("The following block bypass CC assignments conflicted with reserved System CCs (such as CC 18 Revert All) and were automatically cleared:\n\n\xe2\x80\xa2 ")) + listTxt);
        });
    }

    // Purge any duplicate <MODIFIER> / <SMODIFIER> entries accumulated in the file
    auto dedupModList = [](std::vector<MidiModifierBinding>& list, const std::set<juce::uint32>& excludedUids) {
        std::set<juce::String> seen;
        list.erase (std::remove_if (list.begin(), list.end(), [&](const MidiModifierBinding& m) {
            if (excludedUids.count (m.nodeUID) > 0) return true;
            juce::String k = juce::String (m.nodeUID) + ":" + juce::String (m.paramIndex) + ":" + juce::String (m.midiChannel) + ":" + juce::String (m.ccNumber) + ":" + juce::String (m.famcBlockId) + ":" + juce::String (m.famcXY);
            return !seen.insert (k).second;
        }), list.end());
    };
    for (auto& pr : matrixStore.presets) {
        std::set<juce::uint32> globalUids;
        if (pr.graphStateXml != nullptr)
            for (auto* nx : pr.graphStateXml->getChildIterator())
                if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) > 0)
                    globalUids.insert ((juce::uint32) nx->getIntAttribute ("uid", 0));
        dedupModList (pr.modifiers, {});
        for (auto& sc : pr.scenes)
            dedupModList (sc.modifiers, globalUids);
    }

    // Deduplicate any repeated global blocks (S/O / GLB) found in loaded files
    for (auto& pr : matrixStore.presets) {
       if (!pr.isConfigured || pr.graphStateXml == nullptr) continue;
        std::map<int, int> canonicalUidForGlobal;
        for (int i = 0; i < pr.graphStateXml->getNumChildElements(); ++i) {
            auto* ch = pr.graphStateXml->getChildElement (i);
            if (!ch->hasTagName ("NODE")) continue;
            bool isXmlSp = ch->getBoolAttribute ("spillover", false) || ch->getBoolAttribute ("globalOnly", false);
            int g = ch->getIntAttribute ("globalSpilloverId", isXmlSp ? ch->getIntAttribute ("uid") : 0);
            if (g > 0) {
                ch->setAttribute ("globalSpilloverId", g);
                int u = ch->getIntAttribute ("uid");
                if (canonicalUidForGlobal.count (g) == 0) {
                    canonicalUidForGlobal[g] = u;
                } else {
                    int keepUid = canonicalUidForGlobal[g];
                    for (auto* cx : pr.graphStateXml->getChildIterator())
                        if (cx->hasTagName ("CONN")) {
                            if (cx->getIntAttribute ("src") == u) cx->setAttribute ("src", keepUid);
                            if (cx->getIntAttribute ("dst") == u) cx->setAttribute ("dst", keepUid);
                        }
                    for (auto& sc : pr.scenes) {
                        for (auto& cn : sc.connections) {
                            if ((int) cn.srcUID == u) cn.srcUID = (juce::uint32) keepUid;
                            if ((int) cn.dstUID == u) cn.dstUID = (juce::uint32) keepUid;
                        }
                        sc.nodeStates.erase (std::remove_if (sc.nodeStates.begin(), sc.nodeStates.end(),
                            [u](const NodeSnapshotState& s) { return (int) s.nodeUID == u; }), sc.nodeStates.end());
                    }
                    pr.graphStateXml->removeChildElement (ch, true);
                    --i;
                }
            }
        }
    }

    // Restore full global block definitions from <RIG_GLOBAL> (keeping legacy file compatibility)
    std::map<int, const juce::XmlElement*> rigGlobalXmls;
    for (auto* rgx : root.getChildIterator())
        if (rgx->hasTagName ("RIG_GLOBAL")) {
            int g = rgx->getIntAttribute ("globalSpilloverId", 0);
            if (g > 0) rigGlobalXmls[g] = rgx;
        }
    for (const auto& pr : matrixStore.presets)
        if (pr.isConfigured && pr.graphStateXml != nullptr)
            for (auto* nx : pr.graphStateXml->getChildIterator()) {
                int g = nx->getIntAttribute ("globalSpilloverId", 0);
                if (nx->hasTagName ("NODE") && g > 0 && nx->getStringAttribute ("state").isNotEmpty())
                    if (rigGlobalXmls.count (g) == 0 || rigGlobalXmls[g]->getStringAttribute ("state").isEmpty())
                        rigGlobalXmls[g] = nx;
            }
    for (auto& pr : matrixStore.presets)
        if (pr.isConfigured && pr.graphStateXml != nullptr)
            for (auto* nx : pr.graphStateXml->getChildIterator()) {
                int g = nx->getIntAttribute ("globalSpilloverId", 0);
                if (nx->hasTagName ("NODE") && g > 0 && rigGlobalXmls.count (g) > 0) {
                    const auto* srcGlobal = rigGlobalXmls[g];
                    if (nx->getStringAttribute ("state").isEmpty() && srcGlobal->getStringAttribute ("state").isNotEmpty())
                        nx->setAttribute ("state", srcGlobal->getStringAttribute ("state"));
                    if (!nx->hasAttribute ("midiFollowGlobalId") && srcGlobal->hasAttribute ("midiFollowGlobalId"))
                        nx->setAttribute ("midiFollowGlobalId", srcGlobal->getIntAttribute ("midiFollowGlobalId", 0));
                    if (nx->getNumChildElements() == 0 && srcGlobal->getNumChildElements() > 0)
                        for (auto* c : srcGlobal->getChildIterator())
                            nx->addChildElement (new juce::XmlElement (*c));
                }
            }

    for (int p = 0; p < 128; ++p) {
        auto& pr = matrixStore.presets[(size_t) p];
        if (!pr.isConfigured || pr.graphStateXml == nullptr) {
            pr.isConfigured = true;
            auto gx = std::make_unique<juce::XmlElement> ("PRESET_DATA");
            auto* inX = gx->createNewChildElement ("NODE");
            inX->setAttribute ("uid", 100); inX->setAttribute ("io", 0); inX->setAttribute ("x", 40); inX->setAttribute ("y", 240);
            auto* outX = gx->createNewChildElement ("NODE");
            outX->setAttribute ("uid", 101); outX->setAttribute ("io", 1); outX->setAttribute ("x", 940); outX->setAttribute ("y", 240);
            auto* cx = gx->createNewChildElement ("CONN");
            cx->setAttribute ("src", 100); cx->setAttribute ("srcCh", 0);
            cx->setAttribute ("dst", 101); cx->setAttribute ("dstCh", 0);
            pr.graphStateXml = std::move (gx);
        }
        int slot = 0;
        for (const auto& kv : rigGlobalXmls) {
            bool hasThisGlobal = false;
            for (auto* nx : pr.graphStateXml->getChildIterator())
                if (nx->hasTagName ("NODE") && nx->getIntAttribute ("globalSpilloverId", 0) == kv.first)
                    { hasThisGlobal = true; break; }
            if (!hasThisGlobal) {
                auto* copyNx = new juce::XmlElement (*kv.second);
                copyNx->setAttribute ("uid", 200 + p * 16 + slot);
                copyNx->setAttribute ("byp", true);
                copyNx->setAttribute ("spillover", kv.second->getBoolAttribute ("spillover", false));
                copyNx->setAttribute ("globalOnly", kv.second->getBoolAttribute ("globalOnly", false));
                copyNx->setAttribute ("globalSpilloverId", kv.first);
                copyNx->setAttribute ("bypassCC", kv.second->getIntAttribute ("bypassCC", -1));
                copyNx->setAttribute ("famcBlockId", kv.second->getIntAttribute ("famcBlockId", 0));
                copyNx->setAttribute ("famcXY", kv.second->getIntAttribute ("famcXY", 0));
                copyNx->setAttribute ("x", 480 + slot * 195);
                copyNx->setAttribute ("y", 60);
                pr.graphStateXml->addChildElement (copyNx);
            }
            ++slot;
        }
    }

    int targetPreset = startOnLastPreset ? loadedLastPreset : 0;
    int targetScene  = startOnLastPreset ? loadedLastScene  : 0;
    if (!matrixStore.presets[(size_t) targetPreset].isConfigured
        || matrixStore.presets[(size_t) targetPreset].graphStateXml == nullptr) {
        targetPreset = 0;
        targetScene  = 0;
    }
    const int maxAllowedScene = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC) ? 7 : 127;
    targetScene = juce::jlimit (0, maxAllowedScene, targetScene);

    matrixStore.currentPreset = targetPreset;
    matrixStore.currentScene  = targetScene;
    presetMenu.setSelectedId (targetPreset + 1, juce::dontSendNotification);
    refreshPresetMenuLabels(); applySyncModeConstraints();
    prewarmAllConfiguredPresets ([this, loadedMainViewMode, targetPreset, targetScene]() {
        loadingPresetPoolIdx = targetPreset;
        auto& startPr = matrixStore.presets[(size_t) targetPreset];
        if (startPr.isConfigured && startPr.graphStateXml != nullptr) loadGraphFromXml (*startPr.graphStateXml);
        else initDefaultGraph();
        loadingPresetPoolIdx = -1;
        syncAudioChannelsFromDevice();
        for (auto& pMap : tempLiveScenesByPreset) pMap.clear();
        recallScene (targetScene);

        if (loadedMainViewMode == 1 && pedalboardBtn.onClick)
            pedalboardBtn.onClick();
        else if (loadedMainViewMode == 2 && liveModeBtn.onClick)
            liveModeBtn.onClick();
        else if (graphModeBtn.onClick)
            graphModeBtn.onClick();

        // Detect MIDI channel conflicts for any LOOPER6 module (default Ch 16)
        std::set<int> looperChannels;
        for (auto* n : mainGraph.getNodes())
            if (auto* lp = dynamic_cast<Looper6Processor*> (n->getProcessor())) {
                int ch = lp->midiChannel.load (std::memory_order_relaxed);
                if (ch >= 1 && ch <= 16) looperChannels.insert (ch);
            }
        if (!looperChannels.empty()) {
            juce::StringArray conflictDetails;
            for (int lch : looperChannels) {
                int modHits = 0;
                int bypHits = 0;
                bool pcMapHit = (midiBridge.useCustomPcMap && lch == midiBridge.systemChannel);
                for (const auto& pr : matrixStore.presets) {
                    if (!pr.isConfigured) continue;
                    for (const auto& md : pr.modifiers)
                        if (md.midiChannel == lch) ++modHits;
                    for (const auto& sc : pr.scenes) {
                        for (const auto& md : sc.modifiers)
                            if (md.midiChannel == lch) ++modHits;
                        if (lch == midiBridge.systemChannel)
                            for (const auto& st : sc.nodeStates)
                                if (st.bypassCC >= 0) ++bypHits;
                    }
                }
                if (modHits > 0 || bypHits > 0 || pcMapHit) {
                    juce::String line = "Channel " + juce::String (lch) + ": ";
                    juce::StringArray parts;
                    if (modHits > 0) parts.add (juce::String (modHits) + " modifier binding(s)");
                    if (bypHits > 0) parts.add (juce::String (bypHits) + " block bypass CC(s)");
                    if (pcMapHit) parts.add ("PCMAP on System Channel");
                    conflictDetails.add (line + parts.joinIntoString (", "));
                }
            }
            if (!conflictDetails.isEmpty()) {
                juce::String msg = juce::String (juce::CharPointer_UTF8 ("One or more LOOPER6 modules share a MIDI channel with existing Rig assignments:\n\n\xe2\x80\xa2 "))
                                 + conflictDetails.joinIntoString (juce::String (juce::CharPointer_UTF8 ("\n\xe2\x80\xa2 ")))
                                 + "\n\nRecommendation: change the MIDI channel in the LOOPER6 header (e.g., to an unused channel) to avoid accidental triggers.";
                juce::MessageManager::callAsync ([msg]() {
                    juce::NativeMessageBox::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                        juce::String (juce::CharPointer_UTF8 ("LOOPER6 \xe2\x80\x94 MIDI Channel Conflict Detected")), msg);
                });
            }
        }
    });
}
void MainComponent::markDirty() { hasUnsavedChanges = true; sceneDirtyFlag = true; }

void MainComponent::pushUndoSnapshot()
{
    if (auto snap = serializeCurrentGraphToXml()) {
        if (undoStack.size() >= 30) undoStack.erase (undoStack.begin());
        undoStack.push_back (std::move (snap));
        redoStack.clear();
    }
    markDirty();
}

void MainComponent::performUndo()
{
    if (undoStack.empty()) return;
    if (auto cur = serializeCurrentGraphToXml()) redoStack.push_back (std::move (cur));
    auto prev = std::move (undoStack.back()); undoStack.pop_back();
    loadGraphFromXml (*prev); markDirty();
}

void MainComponent::performRedo()
{
    if (redoStack.empty()) return;
    if (auto cur = serializeCurrentGraphToXml()) undoStack.push_back (std::move (cur));
    auto next = std::move (redoStack.back()); redoStack.pop_back();
    loadGraphFromXml (*next); markDirty();
}

void MainComponent::runWithSaveCheck (std::function<void()> proceedAction)
{
    if (!hasUnsavedChanges) { if (proceedAction) proceedAction(); return; }
    juce::AlertWindow::showYesNoCancelBox (juce::MessageBoxIconType::QuestionIcon,
        "Unsaved Changes", "Do you want to save changes to your Rig before continuing?",
        "Save", "Don't Save", "Cancel", this,
        juce::ModalCallbackFunction::create ([this, proceedAction](int res) {
            if (res == 1) {
                if (currentConcertFile.existsAsFile()) {
                    if (saveConcertToFile (currentConcertFile) && proceedAction) proceedAction();
                } else {
                    fileChooser = std::make_unique<juce::FileChooser> ("Save RigMatrix Rig", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.rigmatrix");
                    fileChooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles, [this, proceedAction](const juce::FileChooser& fc) {
                        auto f = fc.getResult().withFileExtension (".rigmatrix");
                        if (f != juce::File() && saveConcertToFile (f) && proceedAction) proceedAction();
                    });
                }
            } else if (res == 2) { hasUnsavedChanges = false; if (proceedAction) proceedAction(); }
        }));
}

void MainComponent::requestQuitWithSaveCheck()
{
    if (isCurrentSceneModified())
        hasUnsavedChanges = true;
    runWithSaveCheck ([]() { juce::JUCEApplication::getInstance()->quit(); });
}

void MainComponent::triggerNewRig()
{
    runWithSaveCheck ([this]() {
        stageNet.resetSessionReturnSlots (true);
        for (auto* w : openWindows) w->setVisible (false);
        liveView.setActiveTab (LiveStageView::TabScenes);
        liveView.clearEmbeddedLooper();
        if (graphModeBtn.onClick) graphModeBtn.onClick();
        openWindows.clear();
        clearPresetPluginPool();
        {
            const juce::ScopedLock sl (mainGraph.getCallbackLock());
            std::vector<juce::AudioProcessorGraph::NodeID> toRemove;
            for (auto* n : mainGraph.getNodes())
                if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (n->getProcessor()) == nullptr)
                    toRemove.push_back (n->nodeID);
            for (const auto& c : mainGraph.getConnections()) mainGraph.removeConnection (c);
            for (auto id : toRemove) mainGraph.removeNode (id);
            ensurePermanentRigIoNodes();
        }
        matrixStore.rigGroups.clear();
        for (int p = 0; p < 128; ++p) {
            auto& pr = matrixStore.presets[(size_t) p];
            pr.name = "Preset " + juce::String (p).paddedLeft ('0', 3);
            pr.isConfigured = true;
            pr.groups.clear(); pr.modifiers.clear(); pr.pedalboardItems.clear();
            for (int s = 0; s < 128; ++s) { pr.scenes[(size_t) s] = SceneSnapshot(); pr.scenes[(size_t) s].name = "Scene " + juce::String (s + 1); }
            auto gx = std::make_unique<juce::XmlElement> ("PRESET_DATA");
            auto* inX = gx->createNewChildElement ("NODE");
            inX->setAttribute ("uid", 100); inX->setAttribute ("io", 0); inX->setAttribute ("x", 40); inX->setAttribute ("y", 240);
            auto* outX = gx->createNewChildElement ("NODE");
            outX->setAttribute ("uid", 101); outX->setAttribute ("io", 1); outX->setAttribute ("x", 940); outX->setAttribute ("y", 240);
            auto* cx = gx->createNewChildElement ("CONN");
            cx->setAttribute ("src", 100); cx->setAttribute ("srcCh", 0);
            cx->setAttribute ("dst", 101); cx->setAttribute ("dstCh", 0);
            pr.graphStateXml = std::move (gx);
        }
        for (auto& pMap : tempLiveScenesByPreset) pMap.clear();
        presetTreePanel.expandedPresets.clear();
        presetTreePanel.expandedPresets.insert (0);
        matrixStore.currentPreset = 0;
        presetMenu.setSelectedId (1, juce::dontSendNotification);
        refreshPresetMenuLabels();
        loadGraphFromXml (*matrixStore.presets[0].graphStateXml);
        recallScene (0);
        if (startOnLastPreset && currentConcertFile.existsAsFile())
            patchLastPresetSceneInRigFile (currentConcertFile, matrixStore.currentPreset, matrixStore.currentScene);
        currentConcertFile = juce::File();
        hasUnsavedChanges = false;
        sceneDirtyFlag = false;
        undoStack.clear();
        redoStack.clear();
        saveHardwarePrefs();
    });
}


void MainComponent::openExternalRigFile (const juce::File& file, bool isInitialStartup)
{
    if (!file.existsAsFile() || !file.hasFileExtension (".rigmatrix")) return;
    if (isInitialStartup) {
        loadConcertFromFile (file);
        return;
    }
    runWithSaveCheck ([this, file]() { loadConcertFromFile (file); });
}

void MainComponent::triggerOpenConcert()
{
    runWithSaveCheck ([this]() {
        fileChooser = std::make_unique<juce::FileChooser> ("Open RigMatrix Rig", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.rigmatrix");
        fileChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this](const juce::FileChooser& fc) {
            auto f = fc.getResult(); if (f.existsAsFile()) loadConcertFromFile (f);
        });
    });
}

void MainComponent::triggerSaveConcert() { if (currentConcertFile.existsAsFile()) saveConcertToFile (currentConcertFile); else triggerSaveConcertAs(); }
void MainComponent::triggerSaveConcertAs() { fileChooser = std::make_unique<juce::FileChooser> ("Save RigMatrix Rig", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.rigmatrix"); fileChooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles, [this](const juce::FileChooser& fc) { auto f = fc.getResult().withFileExtension (".rigmatrix"); if (f != juce::File()) saveConcertToFile (f); }); }


bool MainComponent::keyPressed (const juce::KeyPress& key)
{
    const auto cmd = juce::ModifierKeys::commandModifier;
    const auto cmdShift = cmd | juce::ModifierKeys::shiftModifier;
    if (key == juce::KeyPress ('z', cmdShift, 0)) { performRedo(); return true; }
    if (key == juce::KeyPress ('z', cmd, 0))      { performUndo(); return true; }
    if (key == juce::KeyPress ('n', cmd, 0))      { triggerNewRig(); return true; }
    if (key == juce::KeyPress ('o', cmd, 0))      { triggerOpenConcert(); return true; }
    if (key == juce::KeyPress ('s', cmdShift, 0)) { triggerSaveConcertAs(); return true; }
    if (key == juce::KeyPress ('s', cmd, 0))      { triggerSaveConcert(); return true; }
    if (key == juce::KeyPress ('r', cmdShift, 0)) { renameCurrentScene(); return true; }
    if (key == juce::KeyPress ('r', cmd, 0))      { renameCurrentPreset(); return true; }
    if (key == juce::KeyPress ('f', cmd, 0))      { toggleFullScreenMode(); return true; }
    if (key == juce::KeyPress ('l', cmd, 0))      { liveModeBtn.triggerClick(); return true; }
    if (key == juce::KeyPress ('q', cmd, 0))      { requestQuitWithSaveCheck(); return true; }
    if (key == juce::KeyPress (juce::KeyPress::escapeKey)) {
        if (tunerBtn.getToggleState()) { setTunerEngaged (false); return true; }
        if (isFullScreenMode())        { toggleFullScreenMode();  return true; }
    }
    return false;
}
/// @brief Atomically writes the full .rigmatrix concert XML (and reapplies macOS Finder extension hiding).
bool MainComponent::saveConcertToFile (const juce::File& file)
{
    for (int p = 0; p < 128; ++p) {
        if (tempLivePresetGraphs[(size_t) p] != nullptr) {
            matrixStore.presets[(size_t) p].graphStateXml = std::move (tempLivePresetGraphs[(size_t) p]);
            matrixStore.presets[(size_t) p].isConfigured = true;
        }
        for (auto& kv : tempLiveScenesByPreset[(size_t) p])
            if (juce::isPositiveAndBelow (kv.first, 128)) {
                bool wasInSidebar = matrixStore.presets[(size_t) p].scenes[(size_t) kv.first].isUsedInSidebar;
                matrixStore.presets[(size_t) p].scenes[(size_t) kv.first] = kv.second;
                matrixStore.presets[(size_t) p].scenes[(size_t) kv.first].isUsedInSidebar = (wasInSidebar || kv.second.isUsedInSidebar);
            }
        tempLiveScenesByPreset[(size_t) p].clear();
    }
    captureCurrentScene(); savePresetToMemory (matrixStore.currentPreset);
    bool writeOk = false;
    if (auto root = stateRegistry.saveAllToXml ("RIGMATRIX_CONCERT")) {
        juce::TemporaryFile temp (file);
        if (root->writeTo (temp.getFile()) && temp.overwriteTargetFileWithTemporary())
            writeOk = true;
    }
    if (!writeOk) {
        juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
            "Save Failed",
            "Could not write Rig file to:\n" + file.getFullPathName() + "\n\nCheck disk space or folder write permissions.");
        return false;
    }
   #if JUCE_MAC
    {
        juce::ChildProcess hideExtProc;
        if (hideExtProc.start (juce::StringArray { "/usr/bin/xattr", "-wx", "com.apple.FinderInfo",
                                                   "0000000000000000001000000000000000000000000000000000000000000000",
                                                   file.getFullPathName() }))
            hideExtProc.waitForProcessToFinish (1000);
    }
   #endif
    currentConcertFile = file; hasUnsavedChanges = false; saveHardwarePrefs();
    return true;
}


/// @brief Parses and loads a .rigmatrix file, surgically preserving the outgoing Rig's lastPreset/lastScene if enabled.
void MainComponent::loadConcertFromFile (const juce::File& file)
{
    if (auto root = juce::XmlDocument::parse (file)) {
        if (startOnLastPreset && currentConcertFile.existsAsFile() && currentConcertFile != file)
            patchLastPresetSceneInRigFile (currentConcertFile, matrixStore.currentPreset, matrixStore.currentScene);
        if (root->getChildByName ("MATRIX_CORE") != nullptr) stateRegistry.loadAllFromXml (*root); else loadModuleState (*root);
        currentConcertFile = file; hasUnsavedChanges = false; sceneDirtyFlag = false;
        ignoreParamDirtyUntilMs = juce::Time::currentTimeMillis() + 400;
        undoStack.clear(); redoStack.clear(); saveHardwarePrefs();
    }
}

void MainComponent::scanPlugins()
{
    struct CleanPluginBrowser : public juce::Component, public juce::TableListBoxModel, public juce::DragAndDropContainer, private juce::ChangeListener
    {
        struct BrowserRow
        {
            bool isHeader = false;
            juce::String manufacturer;
            int childCount = 0;
            juce::PluginDescription desc;
        };

        MainComponent& owner;
        juce::TableListBox table { {}, this };
        std::vector<BrowserRow> rows;
        int sortCol = 1;
        bool sortAsc = true;
        juce::TextButton scanNewBtn { "Scan New / Updated" }, fullRescanBtn { "Full Rescan" }, pathsBtn { "Paths..." };
        juce::Label countLbl;

        explicit CleanPluginBrowser (MainComponent& o) : owner (o)
        {
            owner.knownPlugins.addChangeListener (this);
            table.getHeader().addColumn ("Manufacturer", 1, 185);
            table.getHeader().addColumn ("Plugin Name", 2, 245);
            table.getHeader().addColumn ("Format", 3, 85);
            table.getHeader().addColumn ("Category", 4, 145);
            table.getHeader().setSortColumnId (1, true);
            table.setMultipleSelectionEnabled (true);
            table.setColour (juce::TableListBox::backgroundColourId, juce::Colour (0xff121419));
            addAndMakeVisible (table);
            scanNewBtn.onClick = [this]() { owner.startBackgroundPluginScan(); };
            fullRescanBtn.onClick = [this]() { owner.knownPlugins.clear(); owner.startBackgroundPluginScan(); };
            pathsBtn.onClick = [this]() { owner.openPluginPathsModal(); };
            addAndMakeVisible (scanNewBtn); addAndMakeVisible (fullRescanBtn); addAndMakeVisible (pathsBtn);
            countLbl.setJustificationType (juce::Justification::centredRight); addAndMakeVisible (countLbl);
            refresh(); setSize (700, 460);
        }
        ~CleanPluginBrowser() override { owner.knownPlugins.removeChangeListener (this); }
        void changeListenerCallback (juce::ChangeBroadcaster*) override { refresh(); }

        void sortOrderChanged (int newSortColumnId, bool isForwards) override
        {
            sortCol = newSortColumnId;
            sortAsc = isForwards;
            rebuildRows();
        }

        void rebuildRows()
        {
            auto all = owner.knownPlugins.getTypes();
            std::map<juce::String, std::vector<juce::PluginDescription>> grouped;
            for (const auto& d : all) {
                juce::String mfg = d.manufacturerName.isNotEmpty() ? d.manufacturerName : "Other";
                grouped[mfg].push_back (d);
            }

            int builtInCount = 0;
            auto addBuiltIn = [&](const juce::String& name, const juce::String& id, const juce::String& cat) {
                ++builtInCount;
                juce::PluginDescription d;
                d.manufacturerName = "Doud";
                d.name = name;
                d.fileOrIdentifier = id;
                d.pluginFormatName = "RigMatrix";
                d.category = cat;
                grouped["Doud"].push_back (d);
            };
            addBuiltIn ("Mono Parallel Mixer",       "BUILTIN:MIXER_MONO",   "Utility / Routing");
            addBuiltIn ("Stereo Parallel Mixer",     "BUILTIN:MIXER_STEREO", "Utility / Routing");
            addBuiltIn ("Mono Feedback Loop",          "BUILTIN:FB_MONO",      "Utility / Routing");
            addBuiltIn ("Stereo Feedback Loop",        "BUILTIN:FB_STEREO",    "Utility / Routing");
            addBuiltIn ("Mono UltraFeedback Loop",     "BUILTIN:UFB_MONO",     "Utility / Routing");
            addBuiltIn ("Stereo UltraFeedback Loop",   "BUILTIN:UFB_STEREO",   "Utility / Routing");
            addBuiltIn ("Mono Noise Gate (Sidechain)",   "BUILTIN:GATE_MONO",   "Dynamics");
            addBuiltIn ("Stereo Noise Gate (Sidechain)", "BUILTIN:GATE_STEREO", "Dynamics");
            addBuiltIn ("Mono 9-Band Parametric EQ",     "BUILTIN:EQ9_MONO",    "EQ / Utility");
            addBuiltIn ("Stereo 9-Band Parametric EQ",   "BUILTIN:EQ9_STEREO",  "EQ / Utility");
            addBuiltIn ("Mono A/B Box (Router)",         "BUILTIN:AB_MONO",     "Utility / Routing");
            addBuiltIn ("Stereo A/B Box (Router)",       "BUILTIN:AB_STEREO",   "Utility / Routing");
            addBuiltIn ("PanBox (Mono -> Stereo)",       "BUILTIN:PANBOX",      "Utility / Routing");
            addBuiltIn ("Mono Matrix Mixer",           "BUILTIN:MATRIXMIXER_MONO",   "Utility / Routing");
            addBuiltIn ("Stereo Matrix Mixer",         "BUILTIN:MATRIXMIXER_STEREO", "Utility / Routing");
            addBuiltIn ("Mono FX Loop (Hardware)",   "BUILTIN:FX_MONO",      "Hardware I/O");
            addBuiltIn ("Stereo FX Loop (Hardware)", "BUILTIN:FX_STEREO",    "Hardware I/O");
            addBuiltIn ("MIDI Message Block",        "BUILTIN:MIDIMSG",      "MIDI Control");
            addBuiltIn ("Click (Metronome Mono)",    "BUILTIN:CLICK",        "Timing / Utility");
            addBuiltIn ("Backing Track (Stereo)",    "BUILTIN:BACKINGTRACK", "Playback / Backing");
            addBuiltIn ("LOOPER6 (6-Track A/B/C/D Looper)", "BUILTIN:LOOPER6", "Looping / Live");


            std::vector<juce::String> mfgs;
            for (const auto& kv : grouped) mfgs.push_back (kv.first);
            std::sort (mfgs.begin(), mfgs.end(), [this](const juce::String& a, const juce::String& b) {
                bool aDoud = a.equalsIgnoreCase ("Doud");
                bool bDoud = b.equalsIgnoreCase ("Doud");
                if (aDoud != bDoud) return aDoud;
                int c = a.compareIgnoreCase (b);
                return (sortCol == 1 && !sortAsc) ? (c > 0) : (c < 0);
            });

            rows.clear();
            for (const auto& mfg : mfgs) {
                auto& list = grouped[mfg];
                std::sort (list.begin(), list.end(), [this](const juce::PluginDescription& a, const juce::PluginDescription& b) {
                    bool aInternal = (a.pluginFormatName == "RigMatrix");
                    bool bInternal = (b.pluginFormatName == "RigMatrix");
                    if (aInternal != bInternal) return aInternal;

                    auto field = [this](const juce::PluginDescription& d) -> juce::String {
                        if (sortCol == 3) return d.pluginFormatName;
                        if (sortCol == 4) return d.category;
                        return d.name;
                    };
                    int c = field (a).compareIgnoreCase (field (b));
                    if (c == 0) c = a.name.compareIgnoreCase (b.name);
                    return (sortCol >= 2 && !sortAsc) ? (c > 0) : (c < 0);
                });

                BrowserRow hdr;
                hdr.isHeader = true;
                hdr.manufacturer = mfg;
                hdr.childCount = (int) list.size();
                rows.push_back (hdr);

                if (!owner.collapsedPluginManufacturers.contains (mfg)) {
                    for (const auto& d : list) {
                        BrowserRow item;
                        item.isHeader = false;
                        item.manufacturer = mfg;
                        item.desc = d;
                        rows.push_back (item);
                    }
                }
            }
            table.updateContent();
            table.repaint();
            countLbl.setText (juce::String (all.size()) + " plugins + " + juce::String (builtInCount) + " RigMatrix modules  (Drag to Canvas)", juce::dontSendNotification);
        }

        void refresh() { rebuildRows(); }
        int getNumRows() override { return (int) rows.size(); }

        void cellClicked (int row, int col, const juce::MouseEvent&) override
        {
            if (juce::isPositiveAndBelow (row, (int) rows.size()) && rows[(size_t) row].isHeader && col == 1) {
                const auto& mfg = rows[(size_t) row].manufacturer;
                if (owner.collapsedPluginManufacturers.contains (mfg)) owner.collapsedPluginManufacturers.removeString (mfg);
                else owner.collapsedPluginManufacturers.add (mfg);
                owner.saveHardwarePrefs();
                rebuildRows();
            }
        }

        juce::var getDragSourceDescription (const juce::SparseSet<int>& selectedRows) override
        {
            juce::StringArray ids;
            for (int i = 0; i < selectedRows.size(); ++i) {
                int r = selectedRows[i];
                if (juce::isPositiveAndBelow (r, (int) rows.size()) && !rows[(size_t) r].isHeader)
                    ids.add (rows[(size_t) r].desc.fileOrIdentifier);
            }
            if (!ids.isEmpty())
                return "RIGMATRIX_PLUGIN:" + ids.joinIntoString ("\n");
            return {};
        }

        void paintRowBackground (juce::Graphics& g, int row, int, int, bool isSelected) override
        {
            if (!juce::isPositiveAndBelow (row, (int) rows.size())) return;
            if (rows[(size_t) row].isHeader)
                g.fillAll (juce::Colour (0xff1f2530));
            else if (isSelected)
                g.fillAll (juce::Colour (0xff234561));
            else
                g.fillAll (row % 2 == 0 ? juce::Colour (0xff161920) : juce::Colour (0xff1b1f27));
        }

        void paintCell (juce::Graphics& g, int row, int col, int w, int h, bool) override
        {
            if (!juce::isPositiveAndBelow (row, (int) rows.size())) return;
            const auto& r = rows[(size_t) row];
            if (r.isHeader) {
                if (col == 1) {
                    bool isCollapsed = (owner.collapsedPluginManufacturers.contains (r.manufacturer));
                    g.setColour (juce::Colour (0xff4ea8de));
                    g.setFont (juce::Font (juce::FontOptions().withPointHeight (13.0f).withStyle ("Bold")));
                    g.drawText (r.manufacturer + " (" + juce::String (r.childCount) + ")", 8, 0, w - 28, h, juce::Justification::centredLeft, true);

                    juce::Path arrow;
                    float cx = (float) w - 13.0f, cy = (float) h * 0.5f;
                    if (isCollapsed) {
                        arrow.addTriangle (cx - 3.0f, cy - 4.5f, cx + 4.0f, cy, cx - 3.0f, cy + 4.5f);
                    } else {
                        arrow.addTriangle (cx - 4.5f, cy - 3.0f, cx + 4.5f, cy - 3.0f, cx, cy + 4.0f);
                    }
                    g.fillPath (arrow);
                }
                return;
            }

            g.setColour (col == 1 ? juce::Colours::grey : juce::Colours::white);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (13.0f)));
            juce::String txt = (col == 1) ? ("    " + r.manufacturer)
                             : (col == 2) ? r.desc.name
                             : (col == 3) ? r.desc.pluginFormatName
                                          : r.desc.category;
            g.drawText (txt, 8, 0, w - 16, h, juce::Justification::centredLeft, true);
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (10);
            auto bot = r.removeFromBottom (30);
            scanNewBtn.setBounds (bot.removeFromLeft (145)); bot.removeFromLeft (6);
            fullRescanBtn.setBounds (bot.removeFromLeft (105)); bot.removeFromLeft (6);
            pathsBtn.setBounds (bot.removeFromLeft (84)); countLbl.setBounds (bot);
            r.removeFromBottom (8); table.setBounds (r);
        }
    };
    if (pluginBrowserWindow != nullptr) { pluginBrowserWindow->toFront (true); return; }
    struct FloatingPluginWindow : public juce::DocumentWindow
    {
        std::function<void()> onClose;
        FloatingPluginWindow (const juce::String& title, std::function<void()> cb)
            : DocumentWindow (title, juce::Colour (0xff161920), DocumentWindow::closeButton), onClose (std::move (cb))
        {
            setUsingNativeTitleBar (true);
            setAlwaysOnTop (true);
        }
        void closeButtonPressed() override { if (onClose) onClose(); }
    };
    auto* win = new FloatingPluginWindow ("Installed VST3 / AU Plugins", [this]() {
        juce::MessageManager::callAsync ([this]() { pluginBrowserWindow.reset(); });
    });
    win->setResizable (true, false);
    win->setResizeLimits (480, 280, 1600, 1200);
    win->setContentOwned (new CleanPluginBrowser (*this), true);
    win->centreAroundComponent (this, win->getWidth(), win->getHeight());
    win->setVisible (true);
    pluginBrowserWindow.reset (win);
}

void MainComponent::openPluginPathsModal()
{
    struct PathsModal : public juce::Component
    {
        MainComponent& owner;
        juce::Label defLbl { {}, "System Default Paths (Read-Only):" }, custLbl { {}, "Custom User Paths:" };
        juce::Viewport defView, custView;
        juce::Component defComp, custComp;
        juce::OwnedArray<juce::Label> defRows;
        juce::OwnedArray<juce::TextButton> custSelBtns;
        juce::TextButton addBtn { "+ Add Folder" }, editBtn { "Edit" }, remBtn { "Remove" };
        int selectedCustomIdx = -1;
        std::unique_ptr<juce::FileChooser> fc;

        explicit PathsModal (MainComponent& o) : owner (o)
        {
            defLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
            custLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
            addAndMakeVisible (defLbl); addAndMakeVisible (custLbl);

            defView.setViewedComponent (&defComp, false); defView.setScrollBarsShown (true, false); addAndMakeVisible (defView);
            custView.setViewedComponent (&custComp, false); custView.setScrollBarsShown (true, false); addAndMakeVisible (custView);

            addBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            addBtn.onClick = [this]() {
                juce::Component::SafePointer<PathsModal> safeThis (this);
                fc = std::make_unique<juce::FileChooser> ("Select Custom Plugin Folder", juce::File::getSpecialLocation (juce::File::userHomeDirectory));
                fc->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories, [safeThis](const juce::FileChooser& chooser) {
                    if (safeThis == nullptr) return;
                    auto f = chooser.getResult();
                    if (f.isDirectory()) {
                        safeThis->owner.customPluginPaths.addIfNotAlreadyThere (f.getFullPathName());
                        safeThis->owner.saveHardwarePrefs();
                        safeThis->selectedCustomIdx = safeThis->owner.customPluginPaths.size() - 1;
                        safeThis->rebuildLists();
                    }
                });
            };

            editBtn.onClick = [this]() {
                if (!juce::isPositiveAndBelow (selectedCustomIdx, owner.customPluginPaths.size())) return;
                juce::Component::SafePointer<PathsModal> safeThis (this);
                juce::File initDir (owner.customPluginPaths[selectedCustomIdx]);
                fc = std::make_unique<juce::FileChooser> ("Change Custom Plugin Folder", initDir.exists() ? initDir : juce::File::getSpecialLocation (juce::File::userHomeDirectory));
                fc->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories, [safeThis](const juce::FileChooser& chooser) {
                    if (safeThis == nullptr) return;
                    auto f = chooser.getResult();
                    if (f.isDirectory() && juce::isPositiveAndBelow (safeThis->selectedCustomIdx, safeThis->owner.customPluginPaths.size())) {
                        safeThis->owner.customPluginPaths.set (safeThis->selectedCustomIdx, f.getFullPathName());
                        safeThis->owner.saveHardwarePrefs();
                        safeThis->rebuildLists();
                    }
                });
            };

            remBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff6e2525));
            remBtn.onClick = [this]() {
                if (!juce::isPositiveAndBelow (selectedCustomIdx, owner.customPluginPaths.size())) return;
                owner.customPluginPaths.remove (selectedCustomIdx);
                selectedCustomIdx = std::min (selectedCustomIdx, owner.customPluginPaths.size() - 1);
                owner.saveHardwarePrefs();
                rebuildLists();
            };

            addAndMakeVisible (addBtn); addAndMakeVisible (editBtn); addAndMakeVisible (remBtn);
            rebuildLists();
            setSize (540, 390);
        }

        void rebuildLists()
        {
            defRows.clear();
            int yDef = 4;
            for (int i = 0; i < owner.formatManager.getNumFormats(); ++i) {
                auto* fmt = owner.formatManager.getFormat (i);
                auto searchPaths = fmt->getDefaultLocationsToSearch();
                for (int p = 0; p < searchPaths.getNumPaths(); ++p) {
                    auto* l = defRows.add (new juce::Label ({}, "[" + fmt->getName() + "]  " + searchPaths[p].getFullPathName()));
                    l->setColour (juce::Label::textColourId, juce::Colours::grey);
                    l->setColour (juce::Label::backgroundColourId, juce::Colour (0xff121419));
                    l->setBounds (4, yDef, 502, 22);
                    defComp.addAndMakeVisible (l);
                    yDef += 24;
                }
            }
            defComp.setSize (510, std::max (90, yDef + 4));

            custSelBtns.clear();
            int yCust = 4;
            for (int i = 0; i < owner.customPluginPaths.size(); ++i) {
                auto* b = custSelBtns.add (new juce::TextButton (owner.customPluginPaths[i]));
                bool isSel = (i == selectedCustomIdx);
                b->setColour (juce::TextButton::buttonColourId, isSel ? juce::Colour (0xff234561) : juce::Colour (0xff1c2028));
                b->setColour (juce::TextButton::textColourOffId, juce::Colours::white);
                b->onClick = [this, i]() { selectedCustomIdx = i; rebuildLists(); };
                b->setBounds (4, yCust, 502, 24);
                custComp.addAndMakeVisible (b);
                yCust += 26;
            }
            custComp.setSize (510, std::max (110, yCust + 4));
            editBtn.setEnabled (juce::isPositiveAndBelow (selectedCustomIdx, owner.customPluginPaths.size()));
            remBtn.setEnabled  (juce::isPositiveAndBelow (selectedCustomIdx, owner.customPluginPaths.size()));
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (12);
            defLbl.setBounds (r.removeFromTop (20)); r.removeFromTop (4);
            defView.setBounds (r.removeFromTop (115)); r.removeFromTop (10);
            custLbl.setBounds (r.removeFromTop (20)); r.removeFromTop (4);
            auto bot = r.removeFromBottom (28);
            addBtn.setBounds  (bot.removeFromLeft (120)); bot.removeFromLeft (8);
            editBtn.setBounds (bot.removeFromLeft (90));  bot.removeFromLeft (8);
            remBtn.setBounds  (bot.removeFromLeft (90));
            r.removeFromBottom (8);
            custView.setBounds (r);
        }
    };

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new PathsModal (*this));
    o.dialogTitle = "Plugin Search Paths";
    o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}

struct MainComponent::ResilientScannerCoordinator : public juce::ChildProcessCoordinator
{
    MainComponent& owner;
    int formatIdx = 0;
    juce::StringArray pendingFiles;
    int fileCursor = 0;
    bool waitingForReply = false;
    bool workerAlive = false;
    juce::int64 requestStartMs = 0;
    juce::String currentFormatName, currentPluginFile;

    explicit ResilientScannerCoordinator (MainComponent& o) : owner (o) { advanceFormat (0); }

    void advanceFormat (int nextFmtIdx)
    {
        formatIdx = nextFmtIdx; pendingFiles.clear(); fileCursor = 0; waitingForReply = false;
        if (formatIdx >= owner.formatManager.getNumFormats()) return;
        auto* fmt = owner.formatManager.getFormat (formatIdx);
        currentFormatName = fmt->getName();
        auto searchPaths = fmt->getDefaultLocationsToSearch();
        for (const auto& customDir : owner.customPluginPaths)
            if (juce::File (customDir).isDirectory())
                searchPaths.add (juce::File (customDir));
        auto all = fmt->searchPathsForPlugins (searchPaths, true, false);
        for (const auto& f : all)
            if (!owner.knownPlugins.getBlacklistedFiles().contains (f) && owner.knownPlugins.getTypeForFile (f) == nullptr)
                pendingFiles.add (f);
    }

    bool ensureWorkerRunning()
    {
        if (workerAlive) return true;
        workerAlive = launchWorkerProcess (juce::File::getSpecialLocation (juce::File::currentExecutableFile), "RigMatrixScanPipe", 4000);
        return workerAlive;
    }

    void handleMessageFromWorker (const juce::MemoryBlock& mb) override
    {
        juce::MemoryInputStream in (mb, false);
        if (auto xml = juce::XmlDocument::parse (in.readString()))
            for (auto* child : xml->getChildIterator()) {
                juce::PluginDescription desc;
                if (desc.loadFromXml (*child)) owner.knownPlugins.addType (desc);
            }
        if (auto x = owner.knownPlugins.createXml()) x->writeTo (owner.getPluginCacheFile());
        waitingForReply = false;
        ++fileCursor;
    }

    void handleConnectionLost() override
    {
        workerAlive = false;
        if (waitingForReply && currentPluginFile.isNotEmpty()) {
            owner.knownPlugins.addToBlacklist (currentPluginFile);
            if (auto x = owner.knownPlugins.createXml()) x->writeTo (owner.getPluginCacheFile());
            waitingForReply = false;
            ++fileCursor;
        }
    }

    bool step()
    {
        if (formatIdx >= owner.formatManager.getNumFormats()) return false;
        if (fileCursor >= pendingFiles.size()) { advanceFormat (formatIdx + 1); return formatIdx < owner.formatManager.getNumFormats(); }

        if (waitingForReply) {
            if (juce::Time::currentTimeMillis() - requestStartMs > 12000) { killWorkerProcess(); handleConnectionLost(); }
            return true;
        }

        if (!ensureWorkerRunning()) { ++fileCursor; return true; }

        currentPluginFile = pendingFiles[fileCursor];
        owner.scanBtn.setButtonText ("Scan: " + juce::File (currentPluginFile).getFileNameWithoutExtension().substring (0, 12));
        juce::MemoryBlock mb;
        juce::MemoryOutputStream out (mb, false);
        out.writeString (currentFormatName);
        out.writeString (currentPluginFile);
        waitingForReply = true;
        requestStartMs = juce::Time::currentTimeMillis();
        sendMessageToWorker (mb);
        return true;
    }
};

void MainComponent::startBackgroundPluginScan() { bgScanner = std::make_unique<ResilientScannerCoordinator> (*this); scanBtn.setButtonText ("Scanning..."); }
void MainComponent::stepBackgroundPluginScan() { if (bgScanner != nullptr && !bgScanner->step()) { bgScanner.reset(); scanBtn.setButtonText ("Scan VST3/AU"); } }
void MainComponent::logMidiTraffic (const juce::String& dir, const juce::MidiMessage& msg)
{
    if (msg.isMidiClock() || msg.isActiveSense()) return;
    if (msg.isSysEx() && msg.getSysExDataSize() >= 5) {
        const auto* d = msg.getSysExData();
        if (d[0] == 0x00 && d[1] == 0x01 && d[2] == 0x74 && d[4] == 0x10) return; // ignore Heartbeat
    }
    auto t = juce::Time::getCurrentTime();
    juce::String ts = juce::String (t.getMinutes()).paddedLeft ('0', 2) + ":"
                    + juce::String (t.getSeconds()).paddedLeft ('0', 2) + "."
                    + juce::String (t.getMilliseconds()).paddedLeft ('0', 3);
    juce::String desc;
    if (msg.isController())        desc = "CC Ch" + juce::String (msg.getChannel()) + " #" + juce::String (msg.getControllerNumber()) + " = " + juce::String (msg.getControllerValue());
    else if (msg.isProgramChange()) desc = "PC Ch" + juce::String (msg.getChannel()) + " #" + juce::String (msg.getProgramChangeNumber());
    else if (msg.isSysEx())        desc = "SysEx (" + juce::String (msg.getSysExDataSize() + 2) + "B): " + juce::String::toHexString (msg.getRawData(), msg.getRawDataSize());
    else                           desc = msg.getDescription();

    const juce::SpinLock::ScopedLockType sl (midiLogLock);
    midiLogLines.add ("[" + ts + "] " + dir.paddedRight (' ', 10) + " | " + desc);
    if (midiLogLines.size() > 150)
        midiLogLines.removeRange (0, midiLogLines.size() - 150);
}

void MainComponent::openMidiMonitorModal()
{
    if (midiMonitorWindow != nullptr) { midiMonitorWindow->toFront (true); return; }
    struct MonitorComp : public juce::Component, private juce::Timer
    {
        MainComponent& owner;
        juce::TextEditor logBox;
        juce::TextButton clearBtn { "Clear" }, copyBtn { "Copy Log" };
        int lastCount = -1;

        explicit MonitorComp (MainComponent& o) : owner (o)
        {
            logBox.setMultiLine (true); logBox.setReadOnly (true);
            logBox.setFont (juce::Font (juce::FontOptions().withName (juce::Font::getDefaultMonospacedFontName()).withPointHeight (12.0f)));
            addAndMakeVisible (logBox);
            clearBtn.onClick = [this]() { const juce::SpinLock::ScopedLockType sl (owner.midiLogLock); owner.midiLogLines.clear(); lastCount = -1; logBox.clear(); };
            copyBtn.onClick  = [this]() { juce::SystemClipboard::copyTextToClipboard (logBox.getText()); };
            addAndMakeVisible (clearBtn); addAndMakeVisible (copyBtn);
            setSize (620, 380);
            startTimerHz (10);
        }
        void timerCallback() override
        {
            juce::String full;
            {
                const juce::SpinLock::ScopedLockType sl (owner.midiLogLock);
                if (owner.midiLogLines.size() == lastCount && lastCount > 0) return;
                lastCount = owner.midiLogLines.size();
                full = owner.midiLogLines.joinIntoString ("\n");
            }
            logBox.setText (full, false);
            logBox.moveCaretToEnd();
        }
        void resized() override
        {
            auto r = getLocalBounds().reduced (10);
            auto bot = r.removeFromBottom (28);
            clearBtn.setBounds (bot.removeFromLeft (90)); bot.removeFromLeft (8);
            copyBtn.setBounds  (bot.removeFromLeft (100));
            r.removeFromBottom (6); logBox.setBounds (r);
        }
    };
    struct FloatingMonWin : public juce::DocumentWindow
    {
        MainComponent& owner;
        explicit FloatingMonWin (MainComponent& o) : DocumentWindow ("MIDI Monitor (RX / TX)", juce::Colour (0xff12151c), DocumentWindow::closeButton), owner (o)
        { setUsingNativeTitleBar (true); setAlwaysOnTop (true); setContentOwned (new MonitorComp (owner), true); }
        void closeButtonPressed() override { juce::MessageManager::callAsync ([this]() { owner.midiMonitorWindow.reset(); }); }
    };
    auto* w = new FloatingMonWin (*this);
    w->setResizable (true, false);
    w->centreAroundComponent (this, w->getWidth(), w->getHeight());
    w->setVisible (true);
    midiMonitorWindow.reset (w);
}

void MainComponent::openFamcMidiPortsModal()
{
    struct FamcPortsModal : public juce::Component
    {
        juce::Label inLbl { {}, "Axe-Fx II Pedalboard MIDI IN:" }, outLbl { {}, "Axe-Fx II Pedalboard MIDI OUT:" }, infoLbl;
        juce::ComboBox inBox, outBox;
        juce::Array<juce::MidiDeviceInfo> inDevs, outDevs;

        FamcPortsModal (juce::String& inIdRef, juce::String& outIdRef, std::function<void()> onChanged)
        {
            inDevs  = juce::MidiInput::getAvailableDevices();
            outDevs = juce::MidiOutput::getAvailableDevices();
            inBox.addItem ("None (Unassigned)", 1);
            int selIn = 1;
            for (int i = 0; i < inDevs.size(); ++i) {
                inBox.addItem (inDevs[i].name, i + 2);
                if (inDevs[i].identifier == inIdRef) selIn = i + 2;
            }
            inBox.setSelectedId (selIn, juce::dontSendNotification);
            inBox.onChange = [this, &inIdRef, onChanged]() {
                int idx = inBox.getSelectedId() - 2;
                inIdRef = juce::isPositiveAndBelow (idx, inDevs.size()) ? inDevs[idx].identifier : juce::String();
                if (onChanged) onChanged();
            };
            outBox.addItem ("None (Unassigned)", 1);
            int selOut = 1;
            for (int i = 0; i < outDevs.size(); ++i) {
                outBox.addItem (outDevs[i].name, i + 2);
                if (outDevs[i].identifier == outIdRef) selOut = i + 2;
            }
            outBox.setSelectedId (selOut, juce::dontSendNotification);
            outBox.onChange = [this, &outIdRef, onChanged]() {
                int idx = outBox.getSelectedId() - 2;
                outIdRef = juce::isPositiveAndBelow (idx, outDevs.size()) ? outDevs[idx].identifier : juce::String();
                if (onChanged) onChanged();
            };
            infoLbl.setText ("Selected Axe-Fx II ports (FAMC / MFC-101 / RJM) are excluded from Soft-Thru and greyed out in Audio/MIDI Setup.", juce::dontSendNotification);
            infoLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
            infoLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f)));
            addAndMakeVisible (inLbl); addAndMakeVisible (inBox);
            addAndMakeVisible (outLbl); addAndMakeVisible (outBox);
            addAndMakeVisible (infoLbl);
            setSize (480, 155);
        }
        void resized() override
        {
            auto r = getLocalBounds().reduced (14);
            auto r1 = r.removeFromTop (26); inLbl.setBounds  (r1.removeFromLeft (195)); inBox.setBounds  (r1); r.removeFromTop (8);
            auto r2 = r.removeFromTop (26); outLbl.setBounds (r2.removeFromLeft (195)); outBox.setBounds (r2); r.removeFromTop (10);
            infoLbl.setBounds (r);
        }
    };
    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new FamcPortsModal (famcMidiInId, famcMidiOutId, [this]() { syncAudioChannelsFromDevice(); saveHardwarePrefs(); }));
    o.dialogTitle = "Axe-Fx II Dedicated MIDI Ports (FAMC / MFC-101 / RJM)"; o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}

void MainComponent::openAudioMidiSettings()
{
    struct AudioMidiModal : public juce::Component
    {
        juce::AudioDeviceManager& dm;
        MidiSyncBridge& bridge;
        juce::String& famcInRef;
        juce::String& famcOutRef;
        juce::StringArray& enabledOutsRef;
        std::function<void()> onChangeCb;

        juce::Label modeLbl { {}, "Controller Sync Mode:" }, chLbl { {}, "System MIDI Channel (Reserved):" }, tunLbl { {}, "Tuner Toggle CC (on System Ch):" },
                    tapCcLbl { {}, "Tap Tempo CC (on System Ch):" }, savScLbl { {}, "Save Scene CC (on System Ch):" }, savPrLbl { {}, "Save Preset + Rig CC (on System Ch):" },
                    revAllLbl { {}, "Revert All Scenes CC (on System Ch):" }, tapCntLbl { {}, "Tap Tempo Contract (Taps):" },
                    a4Lbl { {}, "Tuner A4 Calibration (Hz):" }, offLbl { {}, "PC Display Offset:" }, revLbl { {}, "Scene Recall Mode:" },
                    midiInHeader { {}, "Active MIDI Inputs (General):" }, midiOutHeader { {}, "Active MIDI Outputs (Multi-Out):" };
        juce::ComboBox modeBox, chBox, tunBox, tapCcBox, savScBox, savPrBox, revAllBox, tapCntBox, offBox, revBox;
        juce::Slider a4Slider;
        struct BoxedViewport : public juce::Viewport
        {
            void paint (juce::Graphics& g) override
            {
                g.fillAll (juce::Colour (0xff101318));
                g.setColour (juce::Colours::grey.withAlpha (0.4f));
                g.drawRect (getLocalBounds(), 1);
            }
        };

        juce::ToggleButton thruBtn { "MIDI Soft-Thru (Forward incoming MIDI to Output)" };
        juce::ToggleButton clkOutBtn { "Send MIDI Clock Out (24 PPQN to General MIDI Outs)" };
        juce::AudioDeviceSelectorComponent selector;
        BoxedViewport midiInView, midiOutView;
        juce::Viewport mainViewport;
        juce::Component contentComp, midiInListComp, midiOutListComp;
        juce::OwnedArray<juce::ToggleButton> midiInToggles, midiOutToggles;

        AudioMidiModal (juce::AudioDeviceManager& devMgr, MidiSyncBridge& br, RigMatrixStore& store, MidiOutputMerger& merger,
                        ChromaticTunerEngine& tuner, MasterTempoEngine& tempo, int& offsetRef,
                        juce::String& fIn, juce::String& fOut, juce::StringArray& enOuts, std::function<void()> cb)
            : dm (devMgr), bridge (br), famcInRef (fIn), famcOutRef (fOut), enabledOutsRef (enOuts), onChangeCb (std::move (cb)),
              selector (devMgr, 1, 256, 1, 256, false, false, false, false)
        {
            mainViewport.setViewedComponent (&contentComp, false);
            mainViewport.setScrollBarsShown (true, false);
            addAndMakeVisible (mainViewport);

            contentComp.addAndMakeVisible (modeLbl);
            modeBox.addItem ("Standard MIDI (Generic Pedalboard - 128 CC / 128 Sc)", 1);
            modeBox.addItem ("RigMatrix Native (RGMX SysEx - Hardware Coming Soon)", 2);
            modeBox.setItemEnabled (2, false);
            modeBox.addItem ("Axe-Fx II Sync (FAMC / MFC-101 / RJM - 82 Blk / 8 Sc)", 3);
            if (bridge.syncMode == MidiSyncBridge::SyncRigMatrix) bridge.syncMode = MidiSyncBridge::SyncStandard;
            modeBox.setSelectedId (juce::jlimit (1, 3, bridge.syncMode + 1), juce::dontSendNotification);
            modeBox.onChange = [this]() { bridge.syncMode = modeBox.getSelectedId() - 1; rebuildMidiLists(); if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (modeBox);

            contentComp.addAndMakeVisible (chLbl);
            for (int c = 1; c <= 16; ++c) chBox.addItem ("Channel " + juce::String (c), c);
            chBox.setSelectedId (bridge.systemChannel, juce::dontSendNotification);
            chBox.onChange = [this]() { bridge.systemChannel = chBox.getSelectedId(); if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (chBox);

            contentComp.addAndMakeVisible (tunLbl);
            for (int cc = 0; cc < 128; ++cc) if (cc != bridge.sceneSelectCC) tunBox.addItem ("CC " + juce::String (cc), cc + 1);
            tunBox.setSelectedId (bridge.tunerToggleCC + 1, juce::dontSendNotification);
            tunBox.onChange = [this]() { bridge.tunerToggleCC = tunBox.getSelectedId() - 1; if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (tunBox);

            contentComp.addAndMakeVisible (tapCcLbl);
            for (int cc = 0; cc < 128; ++cc) if (cc != bridge.sceneSelectCC) tapCcBox.addItem ("CC " + juce::String (cc), cc + 1);
            tapCcBox.setSelectedId (bridge.tapTempoCC + 1, juce::dontSendNotification);
            tapCcBox.onChange = [this]() { bridge.tapTempoCC = tapCcBox.getSelectedId() - 1; if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (tapCcBox);

            contentComp.addAndMakeVisible (savScLbl);
            for (int cc = 0; cc < 128; ++cc) if (cc != bridge.sceneSelectCC) savScBox.addItem ("CC " + juce::String (cc), cc + 1);
            savScBox.setSelectedId (bridge.saveSceneCC + 1, juce::dontSendNotification);
            savScBox.onChange = [this]() { bridge.saveSceneCC = savScBox.getSelectedId() - 1; if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (savScBox);

            contentComp.addAndMakeVisible (savPrLbl);
            for (int cc = 0; cc < 128; ++cc) if (cc != bridge.sceneSelectCC) savPrBox.addItem ("CC " + juce::String (cc), cc + 1);
            savPrBox.setSelectedId (bridge.savePresetCC + 1, juce::dontSendNotification);
            savPrBox.onChange = [this]() { bridge.savePresetCC = savPrBox.getSelectedId() - 1; if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (savPrBox);

            contentComp.addAndMakeVisible (revAllLbl);
            for (int cc = 0; cc < 128; ++cc) if (cc != bridge.sceneSelectCC) revAllBox.addItem ("CC " + juce::String (cc), cc + 1);
            revAllBox.setSelectedId (bridge.revertAllCC + 1, juce::dontSendNotification);
            revAllBox.onChange = [this]() { bridge.revertAllCC = revAllBox.getSelectedId() - 1; if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (revAllBox);

            contentComp.addAndMakeVisible (tapCntLbl);
            tapCntBox.addItem ("2 Taps (Instant)", 2);
            tapCntBox.addItem ("3 Taps", 3);
            tapCntBox.addItem ("4 Taps (Standard)", 4);
            tapCntBox.addItem ("5 Taps (Smooth)", 5);
            tapCntBox.setSelectedId (juce::jlimit (2, 5, tempo.targetTaps.load()), juce::dontSendNotification);
            tapCntBox.onChange = [this, &tempo]() { tempo.targetTaps.store (tapCntBox.getSelectedId()); if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (tapCntBox);

            contentComp.addAndMakeVisible (a4Lbl);
            a4Slider.setSliderStyle (juce::Slider::IncDecButtons);
            a4Slider.setTextBoxStyle (juce::Slider::TextBoxLeft, false, 80, 22);
            a4Slider.setRange (415.0, 466.0, 0.5);
            a4Slider.setTextValueSuffix (" Hz");
            a4Slider.setValue (tuner.referenceA4Hz.load(), juce::dontSendNotification);
            a4Slider.onValueChange = [this, &tuner]() { tuner.referenceA4Hz.store ((float) a4Slider.getValue()); if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (a4Slider);

            contentComp.addAndMakeVisible (offLbl);
            offBox.addItem ("0 - 127 (Standard)", 1); offBox.addItem ("1 - 128 (+1 Pedalboard Offset)", 2);
            offBox.setSelectedId (offsetRef + 1, juce::dontSendNotification);
            offBox.onChange = [this, &offsetRef]() { offsetRef = offBox.getSelectedId() - 1; if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (offBox);

            contentComp.addAndMakeVisible (revLbl);
            revBox.addItem ("Scene Revert: ON (Reload saved scene)", 1);
            revBox.addItem ("Scene Revert: OFF (Keep live edits)", 2);
            revBox.setSelectedId (store.sceneRevert ? 1 : 2, juce::dontSendNotification);
            revBox.onChange = [this, &store]() { store.sceneRevert = (revBox.getSelectedId() == 1); if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (revBox);

            thruBtn.setToggleState (merger.softThruEnabled, juce::dontSendNotification);
            thruBtn.onClick = [this, &merger]() { merger.softThruEnabled = thruBtn.getToggleState(); if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (thruBtn);

            clkOutBtn.setToggleState (tempo.sendMidiClockOut.load(), juce::dontSendNotification);
            clkOutBtn.onClick = [this, &tempo]() { tempo.sendMidiClockOut.store (clkOutBtn.getToggleState()); if (onChangeCb) onChangeCb(); };
            contentComp.addAndMakeVisible (clkOutBtn);

            contentComp.addAndMakeVisible (selector);
            midiInHeader.setJustificationType  (juce::Justification::centredRight);
            midiOutHeader.setJustificationType (juce::Justification::centredRight);
            contentComp.addAndMakeVisible (midiInHeader); contentComp.addAndMakeVisible (midiOutHeader);
            midiInView.setViewedComponent (&midiInListComp, false);   midiInView.setScrollBarsShown (true, false);  contentComp.addAndMakeVisible (midiInView);
            midiOutView.setViewedComponent (&midiOutListComp, false); midiOutView.setScrollBarsShown (true, false); contentComp.addAndMakeVisible (midiOutView);
            rebuildMidiLists();
            setSize (630, 620);
        }

        void rebuildMidiLists()
        {
            midiInToggles.clear(); midiOutToggles.clear();
            bool isFamc = (bridge.syncMode == MidiSyncBridge::SyncFAMC);
            int yIn = 2;
            for (const auto& d : juce::MidiInput::getAvailableDevices()) {
                bool reserved = (isFamc && famcInRef.isNotEmpty() && d.identifier == famcInRef);
                auto* tb = midiInToggles.add (new juce::ToggleButton (d.name + (reserved ? "  [FAMC]" : "")));
                tb->setToggleState (reserved ? false : dm.isMidiInputDeviceEnabled (d.identifier), juce::dontSendNotification);
                tb->setEnabled (!reserved);
                auto id = d.identifier;
                tb->onClick = [this, tb, id]() { dm.setMidiInputDeviceEnabled (id, tb->getToggleState()); if (onChangeCb) onChangeCb(); };
                tb->setBounds (6, yIn, 310, 22); midiInListComp.addAndMakeVisible (tb); yIn += 24;
            }
            midiInListComp.setSize (320, std::max (105, yIn + 4));

            int yOut = 2;
            for (const auto& d : juce::MidiOutput::getAvailableDevices()) {
                bool reserved = (isFamc && famcOutRef.isNotEmpty() && d.identifier == famcOutRef);
                auto* tb = midiOutToggles.add (new juce::ToggleButton (d.name + (reserved ? "  [FAMC]" : "")));
                tb->setToggleState (reserved ? false : enabledOutsRef.contains (d.identifier), juce::dontSendNotification);
                tb->setEnabled (!reserved);
                auto id = d.identifier;
                tb->onClick = [this, tb, id]() {
                    if (tb->getToggleState()) enabledOutsRef.addIfNotAlreadyThere (id); else enabledOutsRef.removeString (id);
                    if (onChangeCb) onChangeCb();
                };
                tb->setBounds (6, yOut, 310, 22); midiOutListComp.addAndMakeVisible (tb); yOut += 24;
            }
            midiOutListComp.setSize (320, std::max (105, yOut + 4));
        }

        void resized() override
        {
            mainViewport.setBounds (getLocalBounds());
            int contentW = std::max (560, getWidth() - 18);
            int y = 10;
            auto row = [&](juce::Label& l, juce::Component& c) {
                l.setBounds (12, y, 230, 24);
                c.setBounds (245, y, contentW - 257, 24);
                y += 28;
            };

            row (modeLbl,   modeBox);
            row (chLbl,     chBox);
            row (tunLbl,    tunBox);
            row (tapCcLbl,  tapCcBox);
            row (savScLbl,  savScBox);
            row (savPrLbl,  savPrBox);
            row (revAllLbl, revAllBox);
            row (tapCntLbl, tapCntBox);
            row (a4Lbl,     a4Slider);
            row (offLbl,    offBox);
            row (revLbl,    revBox);
            thruBtn.setBounds   (12, y, contentW - 24, 24); y += 28;
            clkOutBtn.setBounds (12, y, contentW - 24, 24); y += 32;

            selector.setBounds (12, y, contentW - 24, 380); y += 388;

            int labelColW = 230;
            int boxColX   = 245;
            int boxColW   = contentW - 257;

            midiInHeader.setBounds (12, y, labelColW, 24);
            midiInView.setBounds   (boxColX, y, boxColW, 115);
            y += 123;

            midiOutHeader.setBounds (12, y, labelColW, 24);
            midiOutView.setBounds   (boxColX, y, boxColW, 115);
            y += 127;

            contentComp.setSize (contentW, y);
        }
    };
    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new AudioMidiModal (deviceManager, midiBridge, matrixStore, midiMerger, waveEngine.tunerEngine, waveEngine.tempoEngine, presetDisplayOffset,
                                            famcMidiInId, famcMidiOutId, enabledMidiOutIds,
                                            [this]() { refreshPresetMenuLabels(); applySyncModeConstraints(); syncAudioChannelsFromDevice(); saveHardwarePrefs(); }));
    o.dialogTitle = "Audio & MIDI Setup"; o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}
void MainComponent::handleIncomingMidiMessage (juce::MidiInput* source, const juce::MidiMessage& msg)
{

    bool isFamcMode = (midiBridge.syncMode == MidiSyncBridge::SyncFAMC);
    bool fromFamcPort = (isFamcMode && source != nullptr && famcMidiInId.isNotEmpty() && source->getIdentifier() == famcMidiInId);

    // Route MIDI CCs to any LOOPER6 module (lock-free command queue; never touches MidiSyncBridge)
    if (msg.isController() && !fromFamcPort) {
        for (auto* n : mainGraph.getNodes())
            if (auto* lp = dynamic_cast<Looper6Processor*> (n->getProcessor()))
                lp->handleIncomingMidi (msg);
    }

    midiMerger.forwardIncomingThru (msg, fromFamcPort);

    if (isFamcMode && famcMidiInId.isNotEmpty() && !fromFamcPort)
        return;
    logMidiTraffic (fromFamcPort ? "RX [FAMC]" : "RX", msg);
    midiBridge.handleIncomingMidi (msg);
}

void MainComponent::timerCallback()
{
    bool isFg = juce::Process::isForegroundProcess();
    if (juce::Desktop::getInstance().isScreenSaverEnabled() == isFg)
        juce::Desktop::getInstance().setScreenSaverEnabled (!isFg);

    if (pendingAudioSyncTicks > 0) {
        if (graphCanvas.isMouseButtonDownAnywhere()) {
            pendingAudioSyncTicks = 1;
        } else if (--pendingAudioSyncTicks == 0) {
            syncAudioChannelsFromDevice();
            saveHardwarePrefs();
        }
    }
    midiMerger.flushPendingAudioMidi();
    stepBackgroundPluginScan();
    if (!liveView.isVisible()) graphCanvas.repaintIoMeters();

    // Evaluate internal LFO modifiers at 60 Hz (guarded by isApplyingMidiModifier so scenes stay clean)
    {
        const double curPpq = waveEngine.tempoEngine.ppqPosition.load (std::memory_order_relaxed);
        const double nowMs  = juce::Time::getMillisecondCounterHiRes();
        const bool prevApplying = isApplyingMidiModifier;
        isApplyingMidiModifier = true;
        for (const auto& mod : matrixStore.activePreset().modifiers) {
            if (!mod.lfoEnabled || mod.paramIndex < 0) continue;
            if (auto* n = mainGraph.getNodeForId (juce::AudioProcessorGraph::NodeID (mod.nodeUID))) {
                if ((int) n->properties.getWithDefault ("ownerPreset", -1) == -999) continue;
                auto* mmxLfo = dynamic_cast<MatrixMixerProcessor*> (n->getProcessor());
                const bool isVirtualLfo = (mmxLfo != nullptr && mod.paramIndex >= MatrixMixerProcessor::sendGainBaseIdx);
                auto& params = n->getProcessor()->getParameters();
                if (!isVirtualLfo && mod.paramIndex >= params.size()) continue;
                double phase01 = 0.0;
                if (mod.lfoTempoSync) {
                    const double q = MidiModifierBinding::getLfoSyncQuarters (mod.lfoSyncDivIdx);
                    phase01 = std::fmod (std::max (0.0, curPpq), q) / q;
                } else {
                    const double periodMs = std::max (20.0, (double) mod.lfoPeriodMs);
                    phase01 = std::fmod (nowMs, periodMs) / periodMs;
                }
                const float raw01 = mod.evaluateLfoRaw01 (phase01);
                const float targetNorm = mod.minVal + raw01 * (mod.maxVal - mod.minVal);
                if (isVirtualLfo) mmxLfo->setVirtualParamNormalized (mod.paramIndex, targetNorm);
                else              params[mod.paramIndex]->setValueNotifyingHost (targetNorm);
            }
        }
        isApplyingMidiModifier = prevApplying;
    }

    bool tunerEngaged = tunerBtn.getToggleState();
    bool hasInputSig  = (waveEngine.inputPeakLevel.load (std::memory_order_relaxed) > 0.0015f);
    if (tunerEngaged || (liveView.isVisible() && hasInputSig)) {
        waveEngine.tunerEngine.analyze();
        float hz    = waveEngine.tunerEngine.detectedHz.load();
        float cents = waveEngine.tunerEngine.centsOffset.load();
        int note    = waveEngine.tunerEngine.midiNote.load();
        auto nStr   = ChromaticTunerEngine::getNoteName (note);

        float refA4 = waveEngine.tunerEngine.referenceA4Hz.load();
        canvasTunerOverlay.noteName = nStr; canvasTunerOverlay.cents = cents; canvasTunerOverlay.hz = hz; canvasTunerOverlay.refA4 = refA4;
        if (canvasTunerOverlay.isVisible()) canvasTunerOverlay.repaint();
        liveView.tunerMeter.refA4 = refA4;
        liveView.updateTunerData (nStr, cents, hz, tunerEngaged);
        if (tunerEngaged) midiBridge.sendTunerDataToController (midiMerger, nStr, cents, hz);
    } else if (liveView.isVisible() && liveView.tunerMeter.noteName != "--") {
        liveView.updateTunerData ("--", 0.0f, 0.0f, false);
    }

    ClickProcessor* rigClick = nullptr;
    BackingTrackProcessor* rigBacking = nullptr;
    bool rigClickActive = false;
    for (auto* n : mainGraph.getNodes()) {
        if (auto* ck = dynamic_cast<ClickProcessor*> (n->getProcessor())) {
            rigClick = ck;
            rigClickActive = !RigBlockComponent::isNodeBypassedOrSpilling (n);
        } else if (auto* bt = dynamic_cast<BackingTrackProcessor*> (n->getProcessor())) {
            rigBacking = bt;
            bt->sectionSyncPtr = &waveEngine.sectionSyncBus;
        } else if (auto* lp = dynamic_cast<Looper6Processor*> (n->getProcessor())) {
            lp->tempoPtr = &waveEngine.tempoEngine;
            lp->sectionSyncPtr = &waveEngine.sectionSyncBus;
            lp->setReservedSystemChannel (midiBridge.systemChannel);
        }
    }
    if (rigBacking != nullptr)
        rigBacking->clickPtr = rigClick;

    if (stageNet.networkEnabled && stageNet.isMasterRole.load()) {
        bool btDriving = (rigBacking != nullptr && rigBacking->isPlaying.load (std::memory_order_relaxed));
        int cNum = btDriving ? rigBacking->activeSigNum.load (std::memory_order_relaxed) : ((rigClick != nullptr) ? rigClick->numParam->get() : 4);
        int cDen = btDriving ? rigBacking->activeSigDen.load (std::memory_order_relaxed) : ((rigClick != nullptr) ? rigClick->denParam->get() : 2);
        bool clkOn = rigClickActive;
        uint32_t bSer = (rigClick != nullptr) ? rigClick->emittedBeatSerial.load (std::memory_order_relaxed) : 0;
        uint32_t bIdx = (rigClick != nullptr) ? (uint32_t) rigClick->emittedBeatIndex.load (std::memory_order_relaxed) : 0;
        double sr = (mainGraph.getSampleRate() > 8000.0) ? mainGraph.getSampleRate() : 48000.0;
        double mBpm = waveEngine.tempoEngine.bpm.load (std::memory_order_relaxed);
        double mPpq = waveEngine.tempoEngine.ppqPosition.load (std::memory_order_relaxed);
        if (rigClick != nullptr) rigClick->externalClockLocked.store (false, std::memory_order_relaxed);
        stageNet.broadcastMasterClock (mBpm, cNum, cDen, sr, clkOn, mPpq - std::floor (mPpq), bIdx, bSer);
    } else if (stageNet.networkEnabled && stageNet.isSyncedToMaster.load()) {
        double mBpm = stageNet.netBpm.load (std::memory_order_relaxed);
        waveEngine.tempoEngine.bpm.store (mBpm, std::memory_order_relaxed);
        if (rigClick != nullptr) {
            bool masterClkOn = stageNet.netClickActive.load (std::memory_order_relaxed);
            rigClick->externalClockLocked.store (true, std::memory_order_relaxed);
            rigClick->externalMasterActive.store (masterClkOn, std::memory_order_relaxed);
            rigClick->externalBpm.store (mBpm, std::memory_order_relaxed);
            rigClick->externalNum.store (stageNet.netNum.load (std::memory_order_relaxed), std::memory_order_relaxed);
            rigClick->externalDen.store (stageNet.netDen.load (std::memory_order_relaxed), std::memory_order_relaxed);
            rigClick->externalBeatIndex.store (stageNet.netBeatIndex.load (std::memory_order_relaxed), std::memory_order_relaxed);
            rigClick->externalBeatSerial.store (stageNet.netBeatSerial.load (std::memory_order_relaxed), std::memory_order_relaxed);
        }
    } else if (rigClick != nullptr) {
        rigClick->externalClockLocked.store (false, std::memory_order_relaxed);
    }

    if (rightSidebar.fohContextBox.isVisible()) {
        for (int idx : stageNet.getEnabledBandIndices()) {
            auto st = stageNet.getStatusForBand (idx);
            juce::String tag = st.masterOnline ? (" [" + juce::String (st.masterSampleRate / 1000.0, 1) + juce::String (juce::CharPointer_UTF8 ("k \xe2\x97\x8f]"))) : " [Offline]";
            rightSidebar.fohContextBox.changeItemText (idx + 1, stageNet.bands[(size_t) idx].bandName + tag);
        }
    }
    auto activeBandSt = stageNet.getStatusForBand (stageNet.activeBandIndex);
    bool blockedByHigherPrioMaster = (!stageNet.isMasterRole.load() && activeBandSt.masterOnline && activeBandSt.masterPriority < stageNet.masterPriority);
    bool showQuickNetBtn = stageNet.networkEnabled && !stageNet.isFohMultiBandMode()
                           && (stageNet.isMasterRole.load() || (!stageNet.isSyncedToMaster.load() && !blockedByHigherPrioMaster));
    rightSidebar.quickNetRoleBtn.setVisible (showQuickNetBtn);
    if (showQuickNetBtn) {
        bool isM = stageNet.isMasterRole.load();
        rightSidebar.quickNetRoleBtn.setButtonText (isM ? "MASTER (Step Down)" : "Promote Master");
        rightSidebar.quickNetRoleBtn.setColour (juce::TextButton::buttonColourId, isM ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6));
        rightSidebar.quickNetRoleBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
    }

    if (rightSidebar.isVisible()) {
        rightSidebar.globalCpuLoad = (float) deviceManager.getCpuUsage();
        rightSidebar.cpuOverloaded = waveEngine.overloadWarning.load (std::memory_order_relaxed);

        static int telemetrySlowTick = 0;
        if (++telemetrySlowTick >= 15) { // ~4 Hz (250 ms)
            telemetrySlowTick = 0;
            rightSidebar.totalRamMb = (double) juce::SystemStats::getMemorySizeInMegabytes();
           #if JUCE_MAC
            mach_task_basic_info_data_t info {};
            mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
            if (task_info (mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t) &info, &count) == KERN_SUCCESS)
                rightSidebar.usedRamMb = (double) info.resident_size / (1024.0 * 1024.0);

            natural_t numCpus = 0;
            processor_info_array_t cpuInfo = nullptr;
            mach_msg_type_number_t numCpuInfo = 0;
            if (host_processor_info (mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &numCpus, &cpuInfo, &numCpuInfo) == KERN_SUCCESS && numCpus > 0) {
                static std::vector<uint64_t> prevActive, prevTotal;
                static int cachedECoreCount = -1;
                if (cachedECoreCount < 0) {
                    int eCores = 0;
                    size_t sz = sizeof (eCores);
                    if (sysctlbyname ("hw.perflevel1.physicalcpu", &eCores, &sz, nullptr, 0) == 0 && eCores > 0)
                        cachedECoreCount = eCores;
                    else
                        cachedECoreCount = 0;
                }

                int nC = std::min ((int) numCpus, 16);
                bool resizedCores = ((int) rightSidebar.physicalCoreLoads.size() != nC);
                rightSidebar.physicalCoreLoads.resize ((size_t) nC, 0.0f);
                if (cachedECoreCount > 0) {
                    rightSidebar.isEfficiencyCore.resize ((size_t) nC, false);
                    for (int idx = 0; idx < nC; ++idx)
                        rightSidebar.isEfficiencyCore[(size_t) idx] = (idx < cachedECoreCount);
                }
                prevActive.resize ((size_t) nC, 0);
                prevTotal.resize  ((size_t) nC, 0);
                for (int c = 0; c < nC; ++c) {
                    uint64_t u = (uint64_t) cpuInfo[c * CPU_STATE_MAX + CPU_STATE_USER];
                    uint64_t s = (uint64_t) cpuInfo[c * CPU_STATE_MAX + CPU_STATE_SYSTEM];
                    uint64_t n = (uint64_t) cpuInfo[c * CPU_STATE_MAX + CPU_STATE_NICE];
                    uint64_t idl = (uint64_t) cpuInfo[c * CPU_STATE_MAX + CPU_STATE_IDLE];
                    uint64_t act = u + s + n;
                    uint64_t tot = act + idl;
                    if (prevTotal[(size_t) c] > 0 && tot > prevTotal[(size_t) c]) {
                        float load = (float) (act - prevActive[(size_t) c]) / (float) (tot - prevTotal[(size_t) c]);
                        rightSidebar.physicalCoreLoads[(size_t) c] = juce::jlimit (0.0f, 1.0f, load);
                    }
                    prevActive[(size_t) c] = act;
                    prevTotal[(size_t) c]  = tot;
                }
                vm_deallocate (mach_task_self(), (vm_address_t) cpuInfo, (vm_size_t) (numCpuInfo * sizeof (integer_t)));
                if (resizedCores) rightSidebar.resized();
            }
           #elif JUCE_WINDOWS
            PROCESS_MEMORY_COUNTERS pmc {};
            if (GetProcessMemoryInfo (GetCurrentProcess(), &pmc, sizeof (pmc)))
                rightSidebar.usedRamMb = (double) pmc.WorkingSetSize / (1024.0 * 1024.0);

            int nC = std::min (16, std::max (1, juce::SystemStats::getNumCpus()));
            if ((int) rightSidebar.physicalCoreLoads.size() != nC) {
                rightSidebar.physicalCoreLoads.resize ((size_t) nC, 0.0f);
                rightSidebar.resized();
            }
            struct SysProcPerfInfo { LARGE_INTEGER IdleTime; LARGE_INTEGER KernelTime; LARGE_INTEGER UserTime; LARGE_INTEGER Reserved1[2]; ULONG Reserved2; };
            static auto pNtQuerySysInfo = (NTSTATUS (WINAPI*)(ULONG, PVOID, ULONG, PULONG)) GetProcAddress (GetModuleHandleW (L"ntdll.dll"), "NtQuerySystemInformation");
            if (pNtQuerySysInfo != nullptr) {
                std::vector<SysProcPerfInfo> perf ((size_t) nC);
                ULONG retLen = 0;
                if (pNtQuerySysInfo (8 /*SystemProcessorPerformanceInformation*/, perf.data(), (ULONG) (perf.size() * sizeof (SysProcPerfInfo)), &retLen) == 0) {
                    static std::vector<int64_t> prevIdle, prevTot;
                    prevIdle.resize ((size_t) nC, 0);
                    prevTot.resize  ((size_t) nC, 0);
                    for (int c = 0; c < nC; ++c) {
                        int64_t idl = perf[(size_t) c].IdleTime.QuadPart;
                        int64_t tot = perf[(size_t) c].KernelTime.QuadPart + perf[(size_t) c].UserTime.QuadPart;
                        if (prevTot[(size_t) c] > 0 && tot > prevTot[(size_t) c]) {
                            float load = 1.0f - (float) (idl - prevIdle[(size_t) c]) / (float) (tot - prevTot[(size_t) c]);
                            rightSidebar.physicalCoreLoads[(size_t) c] = juce::jlimit (0.0f, 1.0f, load);
                        }
                        prevIdle[(size_t) c] = idl;
                        prevTot[(size_t) c]  = tot;
                    }
                }
            }
           #endif
            uint64_t txB = stageNet.txBytesAccum.exchange (0, std::memory_order_relaxed);
            uint64_t rxB = stageNet.rxBytesAccum.exchange (0, std::memory_order_relaxed);
            rightSidebar.pushNetworkRates ((float) (txB * 8.0 * 4.0 / 1000.0), (float) (rxB * 8.0 * 4.0 / 1000.0));
        }

        rightSidebar.networkEnabled    = stageNet.networkEnabled;
        rightSidebar.isMaster          = stageNet.isMasterRole.load();
        rightSidebar.isSynced          = stageNet.isSyncedToMaster.load();
        rightSidebar.isFohMode         = stageNet.isFohMultiBandMode();
        rightSidebar.isMulticast       = (stageNet.activeTransportMode.load() == StageNetworkSyncEngine::TransportMulticast);
        rightSidebar.isSlaveSrMismatch = stageNet.localSlaveSrMismatch.load();
        rightSidebar.slaveGrantedRetCh = stageNet.slaveGrantedReturnChannels.load();
        rightSidebar.activeBandName    = juce::isPositiveAndBelow (stageNet.activeBandIndex, (int) stageNet.bands.size())
                                             ? stageNet.bands[(size_t) stageNet.activeBandIndex].bandName : "Rig-01";
        rightSidebar.masterDisplayName = activeBandSt.masterName;
        rightSidebar.masterIp          = activeBandSt.masterIp;
        if (rightSidebar.isMaster) {
            rightSidebar.slaves = stageNet.getSlaveDisplayEntries();
            bool anyRed = false;
            for (const auto& s : rightSidebar.slaves) if (s.state != 0) { anyRed = true; break; }
            rightSidebar.clearOfflineBtn.setVisible (anyRed);
            graphCanvas.hasSlaveReturnSlots = false;
        } else {
            rightSidebar.slaves.clear();
            rightSidebar.clearOfflineBtn.setVisible (false);
            graphCanvas.hasSlaveReturnSlots = stageNet.hasInactiveSlaveReturnReservation();
        }
        graphCanvas.updateInputHelperButtons();
        rightSidebar.syncSlaveReturnCombos();
        static int sidebarRepaintTick = 0;
        if (++sidebarRepaintTick >= 15) { // 4 Hz (250 ms): smooth readout with zero GPU overhead
            sidebarRepaintTick = 0;
            rightSidebar.repaint();
        }
    }

    double curBpm = waveEngine.tempoEngine.bpm.load (std::memory_order_relaxed);
    double ppq    = waveEngine.tempoEngine.ppqPosition.load (std::memory_order_relaxed);
    bool ledFlash = ((ppq - std::floor (ppq)) < 0.28);
    tapBtn.setButtonText ("  TAP");
    if (tapBtn.ledOn != ledFlash) { tapBtn.ledOn = ledFlash; tapBtn.repaint(); }
    bool hasSceneBpm = (matrixStore.activeScene().defaultBpm >= 40.0f);
    bpmBtn.setButtonText (juce::String (juce::roundToInt (curBpm)) + " BPM");
    bpmBtn.setColour (juce::TextButton::buttonColourId, hasSceneBpm ? juce::Colour (0xff234561) : juce::Colour (0xff1c2028));

    static int dirtyCheckTick = 0;
    if (++dirtyCheckTick >= 5 && storeSceneBtn.getButtonText().startsWith ("Save Scene")) {
        dirtyCheckTick = 0;
        bool scDirty = isCurrentSceneModified();
        storeSceneBtn.setButtonText (scDirty ? "Save Scene *" : "Save Scene");
        storeSceneBtn.setColour (juce::TextButton::buttonColourId, scDirty ? juce::Colour (0xffff9f1c) : juce::Colour (0xff1c2028));
        storeSceneBtn.setColour (juce::TextButton::textColourOffId, scDirty ? juce::Colours::black : juce::Colours::white);
    }

    waveEngine.pauseFamcClock.store (false, std::memory_order_relaxed);
    static int famcHeartbeatTick = 0;
    if (++famcHeartbeatTick >= 7) {
        famcHeartbeatTick = 0;
        midiBridge.sendFamcHeartbeat (midiMerger);
    }

    float cpu = (float) deviceManager.getCpuUsage();
    bool ovl = waveEngine.overloadWarning.load (std::memory_order_relaxed);
    pedalboardView.currentCpuLoad = cpu;
    pedalboardView.cpuOverloaded  = ovl;
    if (std::abs (cpuMeter.load - cpu) > 0.002f || cpuMeter.overloaded != ovl) {
        cpuMeter.load = cpu;
        cpuMeter.overloaded = ovl;
        cpuMeter.repaint();
    }
    liveView.presetNum = matrixStore.currentPreset; liveView.presetOffset = presetDisplayOffset;
    liveView.presetName = matrixStore.activePreset().name; liveView.sceneNum = matrixStore.currentScene;
    liveView.sceneName = matrixStore.activeScene().name; liveView.cpuLoad = cpu;
    if (liveView.isVisible()) liveView.repaint();
}

void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff121419));
    auto body = getLocalBounds().withTrimmedTop (44).toFloat();
    g.setColour (juce::Colour (0xff15181e));
    g.fillRect (body);

    if (graphCanvas.watermarkDrawable != nullptr) {
        float wmSize = std::min (body.getWidth(), body.getHeight()) * 0.52f;
        auto wmBounds = juce::Rectangle<float> (wmSize, wmSize).withCentre (body.getCentre());
        graphCanvas.watermarkDrawable->drawWithin (g, wmBounds, juce::RectanglePlacement::centred, 0.028f);
    }
}

void MainComponent::showAboutModal()
{
    struct AboutSplashModal : public juce::Component
    {
        std::unique_ptr<juce::Drawable> logo;
        juce::HyperlinkButton paypalBtn { "https://paypal.me/edouardbray", juce::URL ("https://paypal.me/edouardbray") };
        juce::HyperlinkButton gplBtn { "Licensed under the GNU General Public License v3.0 (GPLv3)", juce::URL ("https://www.gnu.org/licenses/gpl-3.0.html") };
        juce::TextButton closeBtn { "Rock On!" };

        AboutSplashModal()
        {
            logo = juce::Drawable::createFromImageData (BinaryData::RigMatrixIcon_svg, BinaryData::RigMatrixIcon_svgSize);

            paypalBtn.setFont (juce::Font (juce::FontOptions().withPointHeight (15.0f).withStyle ("Bold")), false);
            paypalBtn.setColour (juce::HyperlinkButton::textColourId, juce::Colour (0xff4ea8de));
            addAndMakeVisible (paypalBtn);

            gplBtn.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f)), false);
            gplBtn.setColour (juce::HyperlinkButton::textColourId, juce::Colour (0xff8ecae6));
            addAndMakeVisible (gplBtn);

            closeBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
            closeBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
            closeBtn.onClick = [this]() {
                if (auto* dw = findParentComponentOfClass<juce::DialogWindow>())
                    dw->exitModalState (0);
            };
            addAndMakeVisible (closeBtn);

            setSize (520, 392);
        }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff12151c));
            auto b = getLocalBounds().toFloat().reduced (6.0f);
            g.setColour (juce::Colour (0xff4ea8de).withAlpha (0.65f));
            g.drawRoundedRectangle (b, 12.0f, 1.8f);

            if (logo != nullptr)
                logo->drawWithin (g, juce::Rectangle<float> ((float) getWidth() * 0.5f - 36.0f, 18.0f, 72.0f, 72.0f), juce::RectanglePlacement::centred, 1.0f);

            g.setColour (juce::Colours::white);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (20.0f).withStyle ("Bold")));
            g.drawText ("RigMatrix  v" + juce::String (ProjectInfo::versionString), 20, 96, getWidth() - 40, 26, juce::Justification::centred);

            g.setColour (juce::Colour (0xffff9f1c));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (14.5f).withStyle ("Bold")));
            g.drawFittedText ("DoudMusic presents RigMatrix:\nan app for guitarists, designed by a guitarist.", 24, 126, getWidth() - 48, 44, juce::Justification::centred, 2);

            g.setColour (juce::Colours::lightgrey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (13.5f)));
            g.drawText ("You can support this project by buying me a beer via PayPal at:", 24, 178, getWidth() - 48, 22, juce::Justification::centred);

            g.setColour (juce::Colours::white);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (14.0f).withStyle ("Bold")));
            g.drawText ("Thank you for using my app, and above all: have fun!", 24, 240, getWidth() - 48, 24, juce::Justification::centred);

            g.setColour (juce::Colour (0xff2a3242));
            g.drawHorizontalLine (276, 60.0f, (float) getWidth() - 60.0f);

            g.setColour (juce::Colours::lightgrey.withAlpha (0.85f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f)));
            g.drawText ("Author: Edouard Bray  |  Manufacturer: DoudMusic", 24, 284, getWidth() - 48, 20, juce::Justification::centred);
        }

        void resized() override
        {
            paypalBtn.setBounds (40, 204, getWidth() - 80, 26);
            gplBtn.setBounds (40, 306, getWidth() - 80, 22);
            closeBtn.setBounds (getWidth() / 2 - 65, getHeight() - 52, 130, 32);
        }
    };

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new AboutSplashModal());
    o.dialogTitle = "About RigMatrix";
    o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff12151c);
    o.launchAsync();
}
/**
 * @brief Displays the illustrated FR/EN HTML user manual embedded in BinaryData via
 *        juce::WebBrowserComponent (ResourceProvider), with an external-browser export fallback.
 */
void MainComponent::showUserManualModal()
{
    if (manualWindow != nullptr) { manualWindow->toFront (true); return; }

    auto exportManualToDir = [] (const juce::File& docsDir) -> juce::File {
        docsDir.createDirectory();
        auto assetsDir = docsDir.getChildFile ("assets");
        assetsDir.createDirectory();
        auto writeRes = [] (const juce::File& dst, const char* data, int size) {
            if (data != nullptr && size > 0)
                dst.replaceWithData (data, (size_t) size);
        };
        writeRes (docsDir.getChildFile ("MANUAL_FR.html"), BinaryData::MANUAL_FR_html, BinaryData::MANUAL_FR_htmlSize);
        writeRes (docsDir.getChildFile ("MANUAL_EN.html"), BinaryData::MANUAL_EN_html, BinaryData::MANUAL_EN_htmlSize);
        writeRes (assetsDir.getChildFile ("quickstart_first_rig.svg"), BinaryData::quickstart_first_rig_svg, BinaryData::quickstart_first_rig_svgSize);
        writeRes (assetsDir.getChildFile ("arch_hierarchy.svg"), BinaryData::arch_hierarchy_svg, BinaryData::arch_hierarchy_svgSize);
        writeRes (assetsDir.getChildFile ("bpm_hierarchy.svg"), BinaryData::bpm_hierarchy_svg, BinaryData::bpm_hierarchy_svgSize);
        writeRes (assetsDir.getChildFile ("looper6_studio.svg"), BinaryData::looper6_studio_svg, BinaryData::looper6_studio_svgSize);
        writeRes (assetsDir.getChildFile ("network_audio_routing.svg"), BinaryData::network_audio_routing_svg, BinaryData::network_audio_routing_svgSize);
        writeRes (assetsDir.getChildFile ("fractal_famc_wiring.svg"), BinaryData::fractal_famc_wiring_svg, BinaryData::fractal_famc_wiring_svgSize);
        return docsDir;
    };

    const juce::File docsDir = getAppDataDir().getChildFile ("docs");

    struct ManualComp : public juce::Component
    {
        juce::File exportedDocsDir;
        std::function<juce::File (const juce::File&)> exportFn;
        juce::TextButton frBtn { juce::String (juce::CharPointer_UTF8 ("Fran\xc3\xa7" "ais")) };
        juce::TextButton enBtn { "English" };
        juce::TextButton browserBtn { "Open in Browser" };
        bool currentFrench = true;

       #if JUCE_WEB_BROWSER_RESOURCE_PROVIDER_AVAILABLE
        static juce::WebBrowserComponent::Resource makeRes (const char* data, int size, const juce::String& mime)
        {
            juce::WebBrowserComponent::Resource r;
            if (data != nullptr && size > 0) {
                r.data.resize ((size_t) size);
                std::memcpy (r.data.data(), data, (size_t) size);
            }
            r.mimeType = mime;
            return r;
        }

        static std::optional<juce::WebBrowserComponent::Resource> serveResource (const juce::String& urlPath)
        {
            if (urlPath == "/" || urlPath == "/MANUAL_FR.html")
                return makeRes (BinaryData::MANUAL_FR_html, BinaryData::MANUAL_FR_htmlSize, "text/html; charset=utf-8");
            if (urlPath == "/MANUAL_EN.html")
                return makeRes (BinaryData::MANUAL_EN_html, BinaryData::MANUAL_EN_htmlSize, "text/html; charset=utf-8");
            if (urlPath == "/assets/quickstart_first_rig.svg")
                return makeRes (BinaryData::quickstart_first_rig_svg, BinaryData::quickstart_first_rig_svgSize, "image/svg+xml");
            if (urlPath == "/assets/arch_hierarchy.svg")
                return makeRes (BinaryData::arch_hierarchy_svg, BinaryData::arch_hierarchy_svgSize, "image/svg+xml");
            if (urlPath == "/assets/bpm_hierarchy.svg")
                return makeRes (BinaryData::bpm_hierarchy_svg, BinaryData::bpm_hierarchy_svgSize, "image/svg+xml");
            if (urlPath == "/assets/looper6_studio.svg")
                return makeRes (BinaryData::looper6_studio_svg, BinaryData::looper6_studio_svgSize, "image/svg+xml");
            if (urlPath == "/assets/network_audio_routing.svg")
                return makeRes (BinaryData::network_audio_routing_svg, BinaryData::network_audio_routing_svgSize, "image/svg+xml");
            if (urlPath == "/assets/fractal_famc_wiring.svg")
                return makeRes (BinaryData::fractal_famc_wiring_svg, BinaryData::fractal_famc_wiring_svgSize, "image/svg+xml");
            return std::nullopt;
        }

        juce::WebBrowserComponent webView {
            juce::WebBrowserComponent::Options{}
                .withResourceProvider ([] (const juce::String& urlPath) { return serveResource (urlPath); })
        };
       #else
        juce::Label fallbackLbl;
       #endif

        ManualComp (const juce::File& d, std::function<juce::File (const juce::File&)> exp)
            : exportedDocsDir (d), exportFn (std::move (exp))
        {
            frBtn.setClickingTogglesState (true);
            enBtn.setClickingTogglesState (true);
            frBtn.setRadioGroupId (901);
            enBtn.setRadioGroupId (901);
            frBtn.setToggleState (true, juce::dontSendNotification);
            frBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
            frBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
            enBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
            enBtn.setColour (juce::TextButton::textColourOnId, juce::Colours::black);
            browserBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff222938));

            frBtn.onClick = [this]() {
                currentFrench = true;
               #if JUCE_WEB_BROWSER_RESOURCE_PROVIDER_AVAILABLE
                webView.goToURL (juce::WebBrowserComponent::getResourceProviderRoot() + "MANUAL_FR.html");
               #endif
            };
            enBtn.onClick = [this]() {
                currentFrench = false;
               #if JUCE_WEB_BROWSER_RESOURCE_PROVIDER_AVAILABLE
                webView.goToURL (juce::WebBrowserComponent::getResourceProviderRoot() + "MANUAL_EN.html");
               #endif
            };
            browserBtn.onClick = [this]() {
                auto dir = exportFn (exportedDocsDir);
                auto f = dir.getChildFile (currentFrench ? "MANUAL_FR.html" : "MANUAL_EN.html");
                if (f.existsAsFile())
                    juce::URL (f).launchInDefaultBrowser();
            };

            addAndMakeVisible (frBtn);
            addAndMakeVisible (enBtn);
            addAndMakeVisible (browserBtn);

           #if JUCE_WEB_BROWSER_RESOURCE_PROVIDER_AVAILABLE
            addAndMakeVisible (webView);
            webView.goToURL (juce::WebBrowserComponent::getResourceProviderRoot() + "MANUAL_FR.html");
            setSize (1140, 760);
           #else
            fallbackLbl.setText ("WebView2 is not enabled in this build. Click 'Open in Browser' to view the illustrated HTML manual (FR / EN).", juce::dontSendNotification);
            fallbackLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
            fallbackLbl.setJustificationType (juce::Justification::centred);
            addAndMakeVisible (fallbackLbl);
            setSize (620, 220);
           #endif
        }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff161920));
            g.setColour (juce::Colour (0xff11141a));
            g.fillRect (0, 0, getWidth(), 38);
            g.setColour (juce::Colour (0xff2c3547));
            g.drawHorizontalLine (37, 0.0f, (float) getWidth());
        }

        void resized() override
        {
            auto r = getLocalBounds();
            auto bar = r.removeFromTop (38).reduced (10, 5);
            frBtn.setBounds (bar.removeFromLeft (92));
            bar.removeFromLeft (6);
            enBtn.setBounds (bar.removeFromLeft (92));
            browserBtn.setBounds (bar.removeFromRight (138));
           #if JUCE_WEB_BROWSER_RESOURCE_PROVIDER_AVAILABLE
            webView.setBounds (r);
           #else
            fallbackLbl.setBounds (r.reduced (24));
           #endif
        }
    };

    struct FloatingManualWin : public juce::DocumentWindow
    {
        MainComponent& owner;
        FloatingManualWin (MainComponent& o, const juce::File& d, std::function<juce::File (const juce::File&)> exp)
            : DocumentWindow (juce::String (juce::CharPointer_UTF8 ("RigMatrix \xe2\x80\x94 User Manual (FR / EN)")), juce::Colour (0xff161920), DocumentWindow::allButtons), owner (o)
        {
            setUsingNativeTitleBar (true);
            setContentOwned (new ManualComp (d, std::move (exp)), true);
        }
        void closeButtonPressed() override { juce::MessageManager::callAsync ([this]() { owner.manualWindow.reset(); }); }
    };

    auto* w = new FloatingManualWin (*this, docsDir, exportManualToDir);
    w->setResizable (true, false);
    w->centreAroundComponent (this, w->getWidth(), w->getHeight());
    w->setVisible (true);
    manualWindow.reset (w);
}

bool MainComponent::isFullScreenMode() const
{
    return isFullScreenActive ? isFullScreenActive() : false;
}

void MainComponent::toggleFullScreenMode()
{
    if (!isFullScreenMode() && getWindowBoundsString)
        savedWindowBoundsString = getWindowBoundsString();
    if (onToggleFullScreen)
        onToggleFullScreen();
    resized();
}

juce::StringArray MainComponent::getMenuBarNames()
{
    return { "File", "Edit", "Preferences", "Canvas", "About" };
}

void MainComponent::getAllCommands (juce::Array<juce::CommandID>& commands)
{
    commands.addArray ({ 1, 2, 3, 4, 99, 10, 11, 12, 13, 43, 45 });
}

void MainComponent::getCommandInfo (juce::CommandID commandID, juce::ApplicationCommandInfo& result)
{
    const auto cmd = juce::ModifierKeys::commandModifier;
    const auto cmdShift = cmd | juce::ModifierKeys::shiftModifier;
    switch (commandID) {
        case 1:  result.setInfo ("New Rig", "New Rig", "File", 0);                       result.addDefaultKeypress ('n', cmd);      break;
        case 2:  result.setInfo ("Open Rig...", "Open Rig", "File", 0);                  result.addDefaultKeypress ('o', cmd);      break;
        case 3:  result.setInfo ("Save Rig", "Save Rig", "File", 0);                     result.addDefaultKeypress ('s', cmd);      break;
        case 4:  result.setInfo ("Save Rig As...", "Save Rig As", "File", 0);            result.addDefaultKeypress ('s', cmdShift); break;
        case 99: result.setInfo ("Quit", "Quit", "File", 0);                             result.addDefaultKeypress ('q', cmd);      break;
        case 10: result.setInfo ("Undo", "Undo", "Edit", 0);                             result.addDefaultKeypress ('z', cmd);      result.setActive (!undoStack.empty()); break;
        case 11: result.setInfo ("Redo", "Redo", "Edit", 0);                             result.addDefaultKeypress ('z', cmdShift); result.setActive (!redoStack.empty()); break;
        case 12: result.setInfo ("Rename Current Preset", "Rename Preset", "Edit", 0);   result.addDefaultKeypress ('r', cmd);      break;
        case 13: result.setInfo ("Rename Current Scene", "Rename Scene", "Edit", 0);     result.addDefaultKeypress ('r', cmdShift); break;
        case 43: result.setInfo ("Fullscreen", "Fullscreen", "Canvas", 0);               result.addDefaultKeypress ('f', cmd);      result.setTicked (isFullScreenMode()); break;
        case 45: result.setInfo ("Live View", "Live View", "Canvas", 0);                 result.addDefaultKeypress ('l', cmd);      result.setTicked (liveView.isVisible()); break;
        default: break;
    }
}

bool MainComponent::perform (const InvocationInfo& info)
{
    menuItemSelected (info.commandID, 0);
    return true;
}

juce::PopupMenu MainComponent::getMenuForIndex (int idx, const juce::String&)
{
    juce::PopupMenu m;
    if (idx == 0) {
        m.addCommandItem (&commandManager, 1);
        m.addCommandItem (&commandManager, 2);
        m.addCommandItem (&commandManager, 3);
        m.addCommandItem (&commandManager, 4);
        m.addSeparator();
        m.addItem (5, "Organize Presets (Copy / Swap / Move)...");
        m.addItem (6, "Rig MIDI PC Mapping...");
        m.addItem (9, "Axe-Fx II (FAMC / MFC-101 / RJM) Block -> CC Table...");
        m.addSeparator();
        m.addCommandItem (&commandManager, 99);
    } else if (idx == 1) {
        m.addCommandItem (&commandManager, 10);
        m.addCommandItem (&commandManager, 11);
        m.addSeparator();
        m.addCommandItem (&commandManager, 12);
        m.addCommandItem (&commandManager, 13);
        m.addItem (14, "Save Current Scene");
    } else if (idx == 2) {
        m.addItem (20, "Audio / MIDI Setup...");
        m.addItem (24, "Stage Network & FOH Sync (Multi-Band / Click / Audio IP)...");
        m.addItem (22, "Axe-Fx II Dedicated MIDI Ports (FAMC / MFC-101 / RJM)...", midiBridge.syncMode == MidiSyncBridge::SyncFAMC);
        m.addItem (23, "MIDI Monitor (RX / TX Log)...");
        m.addSeparator();
        m.addItem (21, "Multi-CPU Parallel Engine", true, multiCpuBtn.getToggleState());
        m.addItem (25, "Low-Latency Mode (PDC Off)", true, !waveEngine.pdcEnabled.load());
    } else if (idx == 3) {
        m.addItem (40, "Presets / Scenes Sidebar", true, showPresetSidebar);
        m.addItem (44, "Telemetry & Network Sidebar", true, showRightSidebar);
        m.addSeparator();
        m.addItem (41, "Hide Unwired Audio Modules", true, hideUnwiredModules);
        m.addItem (42, "Hide MIDI Modules", true, hideMidiModules);
        m.addItem (46, "Auto-Fit I/O Block Width", true, autoFitIoWidth);
        m.addItem (47, "Start on Last Preset / Scene", true, startOnLastPreset);
        m.addSeparator();
        m.addCommandItem (&commandManager, 45);
        m.addCommandItem (&commandManager, 43);
    } else if (idx == 4) {
        m.addItem (31, "User Manual (FR / EN)...");
        m.addSeparator();
        m.addItem (30, "About RigMatrix...");
    }
    return m;
}

void MainComponent::menuItemSelected (int id, int)
{
    if (id == 1) triggerNewRig();
    else if (id == 2) triggerOpenConcert();
    else if (id == 3) triggerSaveConcert();
    else if (id == 4) triggerSaveConcertAs();
    else if (id == 5) showPresetOrganizer();
    else if (id == 6) showPcMappingModal();
    else if (id == 9) showFamcBlockMapModal();
    else if (id == 99) requestQuitWithSaveCheck();
    else if (id == 10) performUndo();
    else if (id == 11) performRedo();
    else if (id == 12) renameCurrentPreset();
    else if (id == 13) renameCurrentScene();
    else if (id == 14) captureCurrentScene();
    else if (id == 20) openAudioMidiSettings();
    else if (id == 24) openStageNetworkModal();
    else if (id == 22) openFamcMidiPortsModal();
    else if (id == 23) openMidiMonitorModal();
    else if (id == 40) {
        showPresetSidebar = !showPresetSidebar;
        presetTreePanel.setVisible (showPresetSidebar && !liveView.isVisible());
        saveHardwarePrefs();
        resized();
    }
    else if (id == 44) {
        showRightSidebar = !showRightSidebar;
        saveHardwarePrefs();
        resized();
    }
    else if (id == 41) {
        hideUnwiredModules = !hideUnwiredModules;
        graphCanvas.hideUnwiredModules = hideUnwiredModules;
        if (hideUnwiredModules) graphCanvas.newlyAddedUnwiredUIDs.clear();
        graphCanvas.updateBlockVisibility();
        saveHardwarePrefs();
    }
    else if (id == 42) {
        hideMidiModules = !hideMidiModules;
        graphCanvas.hideMidiModules = hideMidiModules;
        if (hideMidiModules) graphCanvas.newlyAddedUnwiredUIDs.clear();
        graphCanvas.updateBlockVisibility();
        saveHardwarePrefs();
    }
    else if (id == 46) {
        autoFitIoWidth = !autoFitIoWidth;
        graphCanvas.autoFitIoBlockWidth = autoFitIoWidth;
        graphCanvas.syncBlockStates();
        graphCanvas.repaint();
        saveHardwarePrefs();
    }
    else if (id == 47) {
        startOnLastPreset = !startOnLastPreset;
        saveHardwarePrefs();
    }
    else if (id == 43) {
        toggleFullScreenMode();
    }
    else if (id == 45) { liveModeBtn.triggerClick(); }
    else if (id == 30) showAboutModal();
    else if (id == 31) showUserManualModal();
    else if (id == 21) {
        bool next = !multiCpuBtn.getToggleState();
        multiCpuBtn.setToggleState (next, juce::dontSendNotification);
        waveEngine.multiCoreEnabled.store (next);
        saveHardwarePrefs();
    }
    else if (id == 25) {
        bool nextPdc = !waveEngine.pdcEnabled.load();
        waveEngine.pdcEnabled.store (nextPdc);
        waveEngine.rebuildSchedule();
        saveHardwarePrefs();
    }
}
void MainComponent::applyNetworkSampleRateAndBuffer (double targetSr, int targetBuf)
{
    auto setup = deviceManager.getAudioDeviceSetup();
    auto* dev  = deviceManager.getCurrentAudioDevice();
    bool needChange = false;

    if (targetSr > 8000.0 && std::abs (setup.sampleRate - targetSr) > 1.0) {
        bool supported = false;
        if (dev != nullptr)
            for (double sr : dev->getAvailableSampleRates())
                if (std::abs (sr - targetSr) < 1.0) { supported = true; break; }
        if (supported) {
            setup.sampleRate = targetSr;
            needChange = true;
        } else {
            juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                "Sample Rate Mismatch",
                "The active Master requires " + juce::String (targetSr / 1000.0, 1) + " kHz, which is not supported by your current audio interface.");
        }
    }

    if (targetBuf > 0 && setup.bufferSize != targetBuf) {
        if (preHomeBufferSize == 0) preHomeBufferSize = setup.bufferSize;
        setup.bufferSize = targetBuf;
        needChange = true;
    } else if (targetBuf == 0 && preHomeBufferSize > 0 && setup.bufferSize != preHomeBufferSize) {
        setup.bufferSize = preHomeBufferSize;
        preHomeBufferSize = 0;
        needChange = true;
    }

    if (needChange) {
        deviceManager.setAudioDeviceSetup (setup, true);
        pendingAudioSyncTicks = 2;
    }
}

void MainComponent::refreshFohBandContextSelector()
{
    auto enabledIndices = stageNet.getEnabledBandIndices();
    if (enabledIndices.size() == 1)
        stageNet.activeBandIndex = enabledIndices[0];
    else if (!enabledIndices.empty() && std::find (enabledIndices.begin(), enabledIndices.end(), stageNet.activeBandIndex) == enabledIndices.end())
        stageNet.activeBandIndex = enabledIndices[0];

    bool showMulti = (stageNet.networkEnabled && enabledIndices.size() > 1);
    rightSidebar.isFohMode = showMulti;
    rightSidebar.fohContextLbl.setVisible (showMulti);
    rightSidebar.fohContextBox.setVisible (showMulti);
    rightSidebar.fohContextBox.clear (juce::dontSendNotification);
    for (int idx : enabledIndices) {
        auto st = stageNet.getStatusForBand (idx);
        juce::String tag = st.masterOnline ? (" [" + juce::String (st.masterSampleRate / 1000.0, 1) + juce::String (juce::CharPointer_UTF8 ("k \xe2\x97\x8f]"))) : " [Offline]";
        rightSidebar.fohContextBox.addItem (stageNet.bands[(size_t) idx].bandName + tag, idx + 1);
    }
    if (showMulti)
        rightSidebar.fohContextBox.setSelectedId (stageNet.activeBandIndex + 1, juce::dontSendNotification);
    rightSidebar.resized();
    resized();
}
void MainComponent::openStageNetworkModal()
{
    struct StageNetModal : public juce::Component, private juce::Timer
    {
        MainComponent& owner;
        StageNetworkSyncEngine& net;
        juce::ToggleButton enableBtn { "Enable Stage / Multiroom Network Sync" };
        juce::ToggleButton wifiBtn   { "Allow Wi-Fi / Wireless Interfaces (Disables Multicast)" };
        juce::ToggleButton fohBtn    { "FOH / Regie Mode (Strict Slave, blocks MIDI by default)" };
        juce::ToggleButton fohMidiBtn { "Allow MIDI Automation in FOH Mode" };
        juce::Label nameLbl { {}, "Machine / Node Name:" }, ifaceLbl { {}, "Network Interface:" }, profLbl { {}, "Latency / Jitter Profile:" },
                    homeBufLbl { {}, "Home Jitter Buffer (ms):" },
                    transLbl { {}, "Audio Transport Mode:" }, resLbl { {}, "Audio Resolution:" },
                    chLbl { {}, "Network Audio Bus Width:" }, prioLbl { {}, "Master Priority (1 = highest):" }, roleStatusLbl;
        juce::TextEditor nameEd;
        juce::ComboBox ifaceBox, profBox, transBox, resBox, chBox;
        juce::Slider homeBufSlider, prioSlider;
        juce::int64 homeBufLockUntilMs = 0;
        juce::TextButton roleActionBtn { "Promote / Take Over as Master" };
        juce::TextButton addBandBtn { "+ Add Band SSID" }, editBandBtn { "Edit" }, delBandBtn { "Remove" };
        juce::Viewport bandsView;
        juce::Component bandsComp;
        juce::OwnedArray<juce::ToggleButton> bandCheckBtns;
        juce::OwnedArray<juce::TextButton> bandRowBtns;
        juce::OwnedArray<juce::ComboBox> slaveReturnBoxes;
        juce::OwnedArray<juce::Label> slaveReturnLabels;
        int selectedBandRow = 0;

        explicit StageNetModal (MainComponent& o) : owner (o), net (o.stageNet)
        {
            selectedBandRow = juce::jlimit (0, std::max (0, (int) net.bands.size() - 1), net.activeBandIndex);

            enableBtn.setToggleState (net.networkEnabled, juce::dontSendNotification);
            enableBtn.onClick = [this]() {
                net.networkEnabled = enableBtn.getToggleState();
                if (net.networkEnabled) net.startNetwork(); else net.stopNetwork();
                owner.applyNetworkSampleRateAndBuffer (0.0, net.networkEnabled ? net.getRequiredHardwareBufferSize() : 0);
                owner.syncAudioChannelsFromDevice();
                owner.refreshFohBandContextSelector();
                owner.saveHardwarePrefs();
                syncUiState();
            };
            addAndMakeVisible (enableBtn);

            wifiBtn.setToggleState (net.allowWifiInterfaces, juce::dontSendNotification);
            wifiBtn.onClick = [this]() {
                bool wantWifi = wifiBtn.getToggleState();
                if (wantWifi) {
                    if (net.transportMode == StageNetworkSyncEngine::TransportMulticast) {
                        net.transportMode = StageNetworkSyncEngine::TransportUnicast;
                        net.activeTransportMode.store (StageNetworkSyncEngine::TransportUnicast, std::memory_order_relaxed);
                        net.preferredMasterChannels = net.sanitizeChannelsForTransport (net.preferredMasterChannels, StageNetworkSyncEngine::TransportUnicast);
                        net.activeNetChannels.store (net.preferredMasterChannels, std::memory_order_relaxed);
                    }
                    juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                        "Wireless Security & Multicast Restriction",
                        "Over Wi-Fi, Multicast is automatically disabled (Unicast only) and wireless jitter may occur.\n"
                        "Use wired Ethernet (RJ45) for Live Stage Multicast.");
                }
                net.allowWifiInterfaces = wantWifi;
                rebuildInterfaceList();
                rebuildChannelOptions();
                owner.syncAudioChannelsFromDevice();
                owner.saveHardwarePrefs();
                syncUiState();
            };
            addAndMakeVisible (wifiBtn);

            nameEd.setText (net.getLocalNodeName(), juce::dontSendNotification);
            nameEd.setInputRestrictions (22);
            nameEd.onTextChange = [this]() { net.setLocalNodeName (nameEd.getText()); };
            nameEd.onReturnKey  = [this]() { owner.saveHardwarePrefs(); };
            nameEd.onFocusLost  = [this]() { owner.saveHardwarePrefs(); };
            addAndMakeVisible (nameLbl); addAndMakeVisible (nameEd);

            fohBtn.setToggleState (net.fohModeForced, juce::dontSendNotification);
            fohBtn.onClick = [this]() {
                net.fohModeForced = fohBtn.getToggleState();
                if (net.isFohMultiBandMode() && net.isMasterRole.load()) net.demoteToSlave();
                owner.refreshFohBandContextSelector();
                owner.saveHardwarePrefs();
                syncUiState();
            };
            addAndMakeVisible (fohBtn);

            fohMidiBtn.setToggleState (net.allowMidiInFoh, juce::dontSendNotification);
            fohMidiBtn.onClick = [this]() { net.allowMidiInFoh = fohMidiBtn.getToggleState(); owner.saveHardwarePrefs(); };
            addAndMakeVisible (fohMidiBtn);

            ifaceBox.onChange = [this]() {
                auto ifaces = StageNetworkSyncEngine::enumerateNetworkInterfaces (net.allowWifiInterfaces);
                int idx = ifaceBox.getSelectedId() - 2;
                net.selectedInterfaceIp = juce::isPositiveAndBelow (idx, (int) ifaces.size()) ? ifaces[(size_t) idx].ip : juce::String();
                if (net.networkEnabled) net.startNetwork();
                owner.saveHardwarePrefs();
            };
            addAndMakeVisible (ifaceLbl); addAndMakeVisible (ifaceBox);
            profBox.addItem ("Live Stage (Low Latency ~4 ms - Playing)", 1);
            profBox.addItem ("TV / Video Sync (~45 ms, Buf 512 - No Multicast)", 2);
            profBox.addItem ("Home Audio / CPL (~350 ms, Buf 1024 - No Multicast)", 3);
            profBox.setSelectedId (net.latencyProfile + 1, juce::dontSendNotification);
            profBox.onChange = [this]() {
                net.latencyProfile = profBox.getSelectedId() - 1;
                if (!net.isMulticastAllowedNow() && net.transportMode == StageNetworkSyncEngine::TransportMulticast) {
                    net.transportMode = StageNetworkSyncEngine::TransportUnicast;
                    net.activeTransportMode.store (StageNetworkSyncEngine::TransportUnicast, std::memory_order_relaxed);
                    net.preferredMasterChannels = net.sanitizeChannelsForTransport (net.preferredMasterChannels, StageNetworkSyncEngine::TransportUnicast);
                    net.activeNetChannels.store (net.preferredMasterChannels, std::memory_order_relaxed);
                }
                bool isHome = (net.latencyProfile == StageNetworkSyncEngine::ProfileHomeCpl);
                homeBufLbl.setVisible (isHome);
                homeBufSlider.setVisible (isHome);
                rebuildChannelOptions();
                resized();
                if (net.networkEnabled)
                    owner.applyNetworkSampleRateAndBuffer (0.0, net.getRequiredHardwareBufferSize());
                owner.syncAudioChannelsFromDevice();
                owner.saveHardwarePrefs();
                syncUiState();
            };
            addAndMakeVisible (profLbl); addAndMakeVisible (profBox);

            homeBufSlider.setSliderStyle (juce::Slider::LinearHorizontal);
            homeBufSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 72, 22);
            homeBufSlider.setRange (350.0, 1000.0, 10.0);
            homeBufSlider.setTextValueSuffix (" ms");
            homeBufSlider.setValue (net.homeBufferMs.load(), juce::dontSendNotification);
            homeBufSlider.onDragEnd = [this]() {
                int newMs = juce::roundToInt (homeBufSlider.getValue());
                net.homeBufferMs.store (newMs, std::memory_order_relaxed);
                net.audioRing.reset();
                homeBufLockUntilMs = juce::Time::currentTimeMillis() + 5000;
                homeBufSlider.setEnabled (false);
                owner.saveHardwarePrefs();
            };
            addChildComponent (homeBufLbl); addChildComponent (homeBufSlider);
            bool isHome = (net.latencyProfile == StageNetworkSyncEngine::ProfileHomeCpl);
            homeBufLbl.setVisible (isHome); homeBufSlider.setVisible (isHome);

            transBox.addItem ("Unicast (Default - Plug & Play, Max 8 Audio Slaves)", 1);
            transBox.addItem ("Multicast (Live Stage LAN Only - IGMP Switch, Unlimited Slaves, up to 32 Ch)", 2);
            transBox.setSelectedId (net.transportMode + 1, juce::dontSendNotification);
            transBox.onChange = [this]() {
                int chosen = transBox.getSelectedId() - 1;
                if (chosen == StageNetworkSyncEngine::TransportMulticast && !net.isMulticastAllowedNow()) {
                    transBox.setSelectedId (1, juce::dontSendNotification);
                    return;
                }
                if (chosen == StageNetworkSyncEngine::TransportMulticast && net.transportMode != StageNetworkSyncEngine::TransportMulticast) {
                    juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::InfoIcon,
                        "Multicast Mode (IGMP Switch Required)",
                        "Multicast uses group IP 239.255.x.y and requires a managed Gigabit switch with IGMP Snooping + IGMP Querier enabled.\n"
                        "Without IGMP Snooping, unmanaged switches may flood all ports.");
                }
                net.transportMode = chosen;
                net.activeTransportMode.store (chosen, std::memory_order_relaxed);
                net.preferredMasterChannels = net.sanitizeChannelsForTransport (net.preferredMasterChannels, chosen);
                net.activeNetChannels.store (net.preferredMasterChannels, std::memory_order_relaxed);
                rebuildChannelOptions();
                owner.syncAudioChannelsFromDevice();
                owner.saveHardwarePrefs();
                syncUiState();
            };
            addAndMakeVisible (transLbl); addAndMakeVisible (transBox);

            resBox.addItem ("16-bit PCM (Standard - Lowest Bandwidth)", 16);
            resBox.addItem ("24-bit PCM (Studio High-Dynamic)", 24);
            resBox.addItem ("32-bit Float (Zero-Clipping Mastering)", 32);
            resBox.setSelectedId (net.preferredBitDepth, juce::dontSendNotification);
            resBox.onChange = [this]() {
                net.preferredBitDepth = resBox.getSelectedId();
                net.activeBitDepth.store (net.preferredBitDepth, std::memory_order_relaxed);
                owner.saveHardwarePrefs();
            };
            addAndMakeVisible (resLbl); addAndMakeVisible (resBox);
            chBox.onChange = [this]() {
                if (net.isMasterRole.load()) return;
                net.preferredMasterChannels = net.sanitizeChannelsForTransport (chBox.getSelectedId(), net.transportMode);
                net.activeNetChannels.store (net.preferredMasterChannels, std::memory_order_relaxed);
                owner.syncAudioChannelsFromDevice();
                owner.saveHardwarePrefs();
            };
            addAndMakeVisible (chLbl); addAndMakeVisible (chBox);
            rebuildChannelOptions();

            prioSlider.setSliderStyle (juce::Slider::IncDecButtons);
            prioSlider.setTextBoxStyle (juce::Slider::TextBoxLeft, false, 64, 22);
            prioSlider.setRange (1, 999, 1);
            prioSlider.setValue (net.masterPriority, juce::dontSendNotification);
            prioSlider.onValueChange = [this]() { net.masterPriority = (uint16_t) prioSlider.getValue(); owner.saveHardwarePrefs(); };
            addAndMakeVisible (prioLbl); addAndMakeVisible (prioSlider);

            roleStatusLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.5f).withStyle ("Bold")));
            addAndMakeVisible (roleStatusLbl);

            roleActionBtn.onClick = [this]() {
                if (net.isMasterRole.load()) net.demoteToSlave();
                else if (!net.isFohMultiBandMode()) {
                    net.promoteToMaster();
                    owner.applyNetworkSampleRateAndBuffer (0.0, 0);
                }
                owner.syncAudioChannelsFromDevice();
                owner.saveHardwarePrefs();
                rebuildBandsList();
                syncUiState();
            };
            addAndMakeVisible (roleActionBtn);

            addBandBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            addBandBtn.onClick = [this]() { promptEditBand (-1); };
            editBandBtn.onClick = [this]() { if (juce::isPositiveAndBelow (selectedBandRow, (int) net.bands.size())) promptEditBand (selectedBandRow); };
            delBandBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff6e2525));
            delBandBtn.onClick = [this]() {
                if (net.bands.size() > 1 && juce::isPositiveAndBelow (selectedBandRow, (int) net.bands.size())) {
                    net.bands.erase (net.bands.begin() + selectedBandRow);
                    selectedBandRow = std::min (selectedBandRow, (int) net.bands.size() - 1);
                    net.activeBandIndex = selectedBandRow;
                    if (net.networkEnabled) net.startNetwork();
                    owner.refreshFohBandContextSelector();
                    owner.saveHardwarePrefs();
                    rebuildBandsList(); syncUiState();
                }
            };
            bandsView.setViewedComponent (&bandsComp, false);
            bandsView.setScrollBarsShown (true, false);
            addAndMakeVisible (bandsView);
            addAndMakeVisible (addBandBtn); addAndMakeVisible (editBandBtn); addAndMakeVisible (delBandBtn);

            rebuildInterfaceList();
            rebuildBandsList();
            syncUiState();
            setSize (610, 625);
            startTimerHz (4);
        }

        void rebuildChannelOptions()
        {
            bool mcast = (net.transportMode == StageNetworkSyncEngine::TransportMulticast && net.isMulticastAllowedNow());
            chBox.clear (juce::dontSendNotification);
            chBox.addItem ("2 Channels (Stereo)", 2);
            chBox.addItem ("4 Channels (2x Stereo)", 4);
            chBox.addItem ("6 Channels (3x Stereo)", 6);
            chBox.addItem ("8 Channels (4x Stereo)", 8);
            if (mcast) {
                chBox.addItem ("16 Channels (Multicast - 2 Blocks)", 16);
                chBox.addItem ("24 Channels (Multicast - 3 Blocks)", 24);
                chBox.addItem ("32 Channels (Multicast - 4 Blocks)", 32);
            }
            int cur = net.sanitizeChannelsForTransport (net.preferredMasterChannels, mcast ? StageNetworkSyncEngine::TransportMulticast : StageNetworkSyncEngine::TransportUnicast);
            chBox.setSelectedId (cur, juce::dontSendNotification);
        }

        void timerCallback() override
        {
            if (homeBufLockUntilMs > 0 && juce::Time::currentTimeMillis() >= homeBufLockUntilMs) {
                homeBufLockUntilMs = 0;
                homeBufSlider.setEnabled (true);
            }
            static int lastSlaveCount = -1;
            auto curSlaves = net.getSlaveDisplayEntries();
            if (net.isMasterRole.load() && (int) curSlaves.size() != lastSlaveCount) {
                lastSlaveCount = (int) curSlaves.size();
                rebuildBandsList();
            }
            updateBandsVisualsOnly();
            syncUiState();
        }

        void rebuildInterfaceList()
        {
            ifaceBox.clear (juce::dontSendNotification);
            ifaceBox.addItem ("All Allowed Interfaces (0.0.0.0)", 1);
            int sel = 1;
            auto list = StageNetworkSyncEngine::enumerateNetworkInterfaces (net.allowWifiInterfaces);
            for (int i = 0; i < (int) list.size(); ++i) {
                ifaceBox.addItem (list[(size_t) i].name, i + 2);
                if (list[(size_t) i].ip == net.selectedInterfaceIp) sel = i + 2;
            }
            ifaceBox.setSelectedId (sel, juce::dontSendNotification);
        }
        void updateBandsVisualsOnly()
        {
            int cnt = std::min ({ (int) net.bands.size(), bandCheckBtns.size(), bandRowBtns.size() });
            for (int i = 0; i < cnt; ++i) {
                bool isEnabled = net.bands[(size_t) i].enabled;
                auto* cb = bandCheckBtns[i];
                cb->setToggleState (isEnabled, juce::dontSendNotification);
                cb->setButtonText (isEnabled ? "ON" : "OFF");
                cb->setColour (juce::ToggleButton::textColourId, isEnabled ? juce::Colour (0xff2ec4b6) : juce::Colours::grey);

                auto st = net.getStatusForBand (i);
                juce::String modeTag = st.masterMulticast ? (" [Mcast " + juce::String (st.masterChannels) + "ch/" + juce::String (st.masterBitDepth) + "b]")
                                                          : (" [Ucast " + juce::String (st.masterChannels) + "ch/" + juce::String (st.masterBitDepth) + "b]");
                juce::String srTxt = !isEnabled ? "  |  [Disabled]"
                                   : (st.masterOnline ? ("  |  " + juce::String (st.masterSampleRate / 1000.0, 1) + " kHz" + modeTag) : "  |  No Master Online");
                auto* b = bandRowBtns[i];
                b->setButtonText (net.bands[(size_t) i].bandName + srTxt);
                bool isSel = (i == selectedBandRow);
                b->setColour (juce::TextButton::buttonColourId, isSel ? juce::Colour (0xff234561) : juce::Colour (0xff1c2028));
                b->setColour (juce::TextButton::textColourOffId, !isEnabled ? juce::Colours::grey : (st.masterOnline ? juce::Colour (0xff2ec4b6) : juce::Colours::white));
            }
            delBandBtn.setEnabled (net.bands.size() > 1);
        }

        void rebuildBandsList()
        {
            bandCheckBtns.clear();
            bandRowBtns.clear();
            slaveReturnLabels.clear();
            slaveReturnBoxes.clear();
            int y = 4;
            for (int i = 0; i < (int) net.bands.size(); ++i) {
                bool isEnabled = net.bands[(size_t) i].enabled;
                auto* cb = bandCheckBtns.add (new juce::ToggleButton (isEnabled ? "ON" : "OFF"));
                cb->setToggleState (isEnabled, juce::dontSendNotification);
                cb->setColour (juce::ToggleButton::tickColourId, juce::Colour (0xff2ec4b6));
                cb->setColour (juce::ToggleButton::textColourId, isEnabled ? juce::Colour (0xff2ec4b6) : juce::Colours::grey);
                cb->onClick = [this, i, cb]() {
                    bool nextState = cb->getToggleState();
                    juce::MessageManager::callAsync ([this, i, nextState]() {
                        if (!juce::isPositiveAndBelow (i, (int) net.bands.size())) return;
                        net.bands[(size_t) i].enabled = nextState;
                        if (net.isMasterRole.load() && (net.isFohMultiBandMode() || net.getSingleEnabledBandIndex() != net.activeBandIndex))
                            net.demoteToSlave();
                        owner.refreshFohBandContextSelector();
                        owner.pendingAudioSyncTicks = 1;
                        owner.saveHardwarePrefs();
                        rebuildBandsList();
                        syncUiState();
                    });
                };
                cb->setBounds (4, y + 1, 56, 24);
                bandsComp.addAndMakeVisible (cb);

                auto* b = bandRowBtns.add (new juce::TextButton());
                b->onClick = [this, i]() {
                    selectedBandRow = i;
                    if (juce::isPositiveAndBelow (i, (int) net.bands.size()) && net.bands[(size_t) i].enabled) {
                        net.activeBandIndex = i;
                        owner.refreshFohBandContextSelector();
                        owner.saveHardwarePrefs();
                    }
                    updateBandsVisualsOnly();
                };
                b->setBounds (64, y, 500, 26);
                bandsComp.addAndMakeVisible (b);
                y += 28;
            }

            if (net.isMasterRole.load()) {
                auto slaves = net.getSlaveDisplayEntries();
                if (!slaves.empty()) {
                    y += 6;
                    auto* hdr = slaveReturnLabels.add (new juce::Label ({}, juce::String (juce::CharPointer_UTF8 ("Connected Slaves \xe2\x80\x94 Master-Controlled Audio Return (Slave -> Master, max 8 Slaves x 8 Ch):"))));
                    hdr->setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f).withStyle ("Bold")));
                    hdr->setColour (juce::Label::textColourId, juce::Colour (0xffff9f1c));
                    hdr->setBounds (4, y, 560, 20);
                    bandsComp.addAndMakeVisible (hdr);
                    y += 24;

                    int activeRetSlaves = 0;
                    for (const auto& s : slaves) if (s.returnChannels > 0) ++activeRetSlaves;

                    for (const auto& s : slaves) {
                        juce::String statusSuffix = (s.state == 3) ? ("  [SR Mismatch " + juce::String (s.sampleRate / 1000.0, 1) + "k - Clock/MIDI Only]")
                                                  : (s.state == 4 ? "  [Audio Full - Clock/MIDI Only]" : ("  (" + s.ip + ")"));
                        auto* lbl = slaveReturnLabels.add (new juce::Label ({}, s.name + statusSuffix));
                        lbl->setColour (juce::Label::textColourId, s.state == 0 ? juce::Colours::white : juce::Colour (0xffff8585));
                        lbl->setBounds (8, y, 365, 24);
                        bandsComp.addAndMakeVisible (lbl);

                        auto* box = slaveReturnBoxes.add (new juce::ComboBox());
                        box->addItem ("Return: OFF", 1);
                        box->addItem ("Return: 2 Ch", 2);
                        box->addItem ("Return: 4 Ch", 4);
                        box->addItem ("Return: 6 Ch", 6);
                        box->addItem ("Return: 8 Ch", 8);
                        box->setSelectedId (s.returnChannels > 0 ? s.returnChannels : 1, juce::dontSendNotification);
                        bool canGrant = (s.state == 0 && (s.returnChannels > 0 || activeRetSlaves < StageNetworkSyncEngine::maxReturnSlaves));
                        box->setEnabled (canGrant);
                        uint64_t suid = s.uuid;
                        box->onChange = [this, box, suid]() {
                            int sel = box->getSelectedId();
                            net.setSlaveReturnGrant (suid, sel >= 2 ? sel : 0);
                            rebuildBandsList();
                        };
                        box->setBounds (378, y, 184, 24);
                        bandsComp.addAndMakeVisible (box);
                        y += 27;
                    }
                }
            }

            bandsComp.setSize (570, std::max (110, y + 4));
            updateBandsVisualsOnly();
        }
        void promptEditBand (int idx)
        {
            bool isEdit = juce::isPositiveAndBelow (idx, (int) net.bands.size());
            BandCredential cur = isEdit ? net.bands[(size_t) idx] : BandCredential { "Band-" + juce::String ((int) net.bands.size() + 1), "" };
            juce::Component::SafePointer<StageNetModal> safeThis (this);
            auto* aw = new juce::AlertWindow (isEdit ? "Edit Band Credentials" : "Add Band SSID & Passphrase",
                                              "Both Band Name (SSID) and Passphrase are hashed together to isolate groups.",
                                              juce::MessageBoxIconType::NoIcon);
            aw->addTextEditor ("ssid", cur.bandName, "Band Name (SSID):");
            aw->addTextEditor ("pass", cur.passphrase, "Passphrase (PSK):", true);
            aw->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
            aw->addButton ("Cancel", 0);
            aw->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, aw, isEdit, idx](int res) {
                if (res == 1 && safeThis != nullptr) {
                    juce::String s = aw->getTextEditorContents ("ssid").trim();
                    juce::String p = aw->getTextEditorContents ("pass");
                    if (s.isNotEmpty()) {
                        if (isEdit) safeThis->net.bands[(size_t) idx] = { s, p, safeThis->net.bands[(size_t) idx].enabled };
                        else { safeThis->net.bands.push_back ({ s, p, true }); safeThis->selectedBandRow = (int) safeThis->net.bands.size() - 1; }
                        if (safeThis->net.isFohMultiBandMode() && safeThis->net.isMasterRole.load()) safeThis->net.demoteToSlave();
                        if (safeThis->net.networkEnabled) safeThis->net.startNetwork();
                        safeThis->owner.refreshFohBandContextSelector();
                        safeThis->owner.saveHardwarePrefs();
                        safeThis->rebuildBandsList(); safeThis->syncUiState();
                    }
                }
                delete aw;
            }));
        }

        void syncUiState()
        {
            int enabledCnt = (int) net.getEnabledBandIndices().size();
            bool multiFoh = net.isFohMultiBandMode();
            fohBtn.setToggleState (multiFoh, juce::dontSendNotification);
            fohBtn.setEnabled (enabledCnt == 1);
            fohMidiBtn.setEnabled (multiFoh);

            bool isM = net.isMasterRole.load();
            bool isS = net.isSyncedToMaster.load();
            bool mcastAllowed = net.isMulticastAllowedNow();

            transBox.setItemEnabled (2, mcastAllowed);
            transBox.setEnabled (!isM && !multiFoh && enabledCnt == 1);
            resBox.setEnabled (!isM && !multiFoh && enabledCnt == 1);
            chBox.setEnabled (!isM && !multiFoh && enabledCnt == 1);
            if (!isM) {
                int effMode = net.activeTransportMode.load();
                transBox.setSelectedId (effMode + 1, juce::dontSendNotification);
                resBox.setSelectedId (net.activeBitDepth.load(), juce::dontSendNotification);
                int curCh = net.sanitizeChannelsForTransport (net.activeNetChannels.load(), effMode);
                if (chBox.getItemId (chBox.getNumItems() - 1) < curCh) rebuildChannelOptions();
                chBox.setSelectedId (curCh, juce::dontSendNotification);
            }

            roleActionBtn.setEnabled (net.networkEnabled && !multiFoh && enabledCnt == 1);
            roleActionBtn.setButtonText (multiFoh ? "Master Locked (FOH Mode)" : (isM ? "Step Down to Slave" : "Promote / Take Over as Master"));
            roleActionBtn.setColour (juce::TextButton::buttonColourId, isM ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6));
            roleActionBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);

            roleStatusLbl.setText (!net.networkEnabled ? "Status: Network Disabled"
                                 : (isM ? ("Role: MASTER (" + juce::String (net.activeTransportMode.load() == 1 ? "Multicast" : "Unicast") + " " + juce::String (net.activeNetChannels.load()) + "ch / " + juce::String (net.activeBitDepth.load()) + "-bit)")
                                        : (multiFoh ? "Role: FOH / REGIE SLAVE (Multi-Band Monitor)"
                                                    : (isS ? (net.localSlaveSrMismatch.load() ? "Role: SLAVE (SR Mismatch - Clock/MIDI Only)" : "Role: SLAVE (Locked to Master)")
                                                           : "Role: SLAVE (Autonomous - Waiting for Master)"))),
                                   juce::dontSendNotification);
            roleStatusLbl.setColour (juce::Label::textColourId, isM ? juce::Colour (0xffff9f1c) : (isS ? (net.localSlaveSrMismatch.load() ? juce::Colour (0xffe04f3e) : juce::Colour (0xff2ec4b6)) : juce::Colours::lightgrey));
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (14);
            enableBtn.setBounds  (r.removeFromTop (24)); r.removeFromTop (4);
            wifiBtn.setBounds    (r.removeFromTop (24)); r.removeFromTop (6);
            auto rName = r.removeFromTop (24); nameLbl.setBounds  (rName.removeFromLeft (185)); nameEd.setBounds   (rName); r.removeFromTop (6);
            auto r1    = r.removeFromTop (24); ifaceLbl.setBounds (r1.removeFromLeft (185));    ifaceBox.setBounds (r1);    r.removeFromTop (6);
            auto r2    = r.removeFromTop (24); profLbl.setBounds  (r2.removeFromLeft (185));    profBox.setBounds  (r2);    r.removeFromTop (6);
            if (homeBufSlider.isVisible()) {
                auto rHb = r.removeFromTop (24); homeBufLbl.setBounds (rHb.removeFromLeft (185)); homeBufSlider.setBounds (rHb); r.removeFromTop (6);
            }
            auto rTr   = r.removeFromTop (24); transLbl.setBounds (rTr.removeFromLeft (185));   transBox.setBounds (rTr);   r.removeFromTop (6);
            auto rRes  = r.removeFromTop (24); resLbl.setBounds   (rRes.removeFromLeft (185));  resBox.setBounds   (rRes);  r.removeFromTop (6);
            auto rCh   = r.removeFromTop (24); chLbl.setBounds    (rCh.removeFromLeft (185));   chBox.setBounds    (rCh);   r.removeFromTop (6);
            auto r3    = r.removeFromTop (24); prioLbl.setBounds  (r3.removeFromLeft (185));    prioSlider.setBounds (r3.removeFromLeft (110)); r.removeFromTop (8);
            fohBtn.setBounds     (r.removeFromTop (24)); r.removeFromTop (2);
            fohMidiBtn.setBounds (r.removeFromTop (24).withTrimmedLeft (22)); r.removeFromTop (8);
            auto rRole = r.removeFromTop (28);
            roleActionBtn.setBounds (rRole.removeFromRight (225));
            roleStatusLbl.setBounds (rRole);
            r.removeFromTop (10);
            auto bot = r.removeFromBottom (28);
            addBandBtn.setBounds  (bot.removeFromLeft (145)); bot.removeFromLeft (8);
            editBandBtn.setBounds (bot.removeFromLeft (80));  bot.removeFromLeft (8);
            delBandBtn.setBounds  (bot.removeFromLeft (80));
            r.removeFromBottom (8);
            bandsView.setBounds (r);
        }
    };

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new StageNetModal (*this));
    o.dialogTitle = "Stage Network & FOH Sync (Unicast / Multicast / Slave Return)";
    o.useNativeTitleBar = true;
    o.dialogBackgroundColour = juce::Colour (0xff161920);
    o.launchAsync();
}

void MainComponent::resized()
{
    auto top = getLocalBounds().removeFromTop (44).reduced (10, 6);
    scanBtn.setBounds       (top.removeFromLeft (106)); top.removeFromLeft (6);
    groupsBtn.setBounds     (top.removeFromLeft (68));  top.removeFromLeft (10);
    presetLbl.setBounds     (top.removeFromLeft (52));
    presetMenu.setBounds    (top.removeFromLeft (138)); top.removeFromLeft (4);
    renPresetBtn.setBounds  (top.removeFromLeft (64));  top.removeFromLeft (10);
    sceneLbl.setBounds      (top.removeFromLeft (46));
    sceneMenu.setBounds     (top.removeFromLeft (138)); top.removeFromLeft (4);
    renSceneBtn.setBounds   (top.removeFromLeft (64));  top.removeFromLeft (6);
    storeSceneBtn.setBounds (top.removeFromLeft (88));  top.removeFromLeft (10);
    tunerBtn.setBounds      (top.removeFromLeft (60));  top.removeFromLeft (5);
    tapBtn.setBounds        (top.removeFromLeft (52));  top.removeFromLeft (4);
    bpmBtn.setBounds        (top.removeFromLeft (68));  top.removeFromLeft (6);
    graphModeBtn.setBounds  (top.removeFromLeft (62));  top.removeFromLeft (3);
    pedalboardBtn.setBounds (top.removeFromLeft (90));  top.removeFromLeft (3);
    liveModeBtn.setBounds   (top.removeFromLeft (82));  top.removeFromLeft (6);
    cpuMeter.setBounds      (top.removeFromRight (std::min (105, top.getWidth())));

    if (splashOverlay != nullptr)
        splashOverlay->setBounds (getLocalBounds());

    auto body = getLocalBounds().withTrimmedTop (44);
    liveView.setBounds (body);
    auto canvasArea = body;
    bool inGraph = !liveView.isVisible() && !pedalboardView.isVisible();
    if (showPresetSidebar && inGraph) {
        presetTreePanel.setVisible (true);
        presetTreePanel.setBounds (canvasArea.removeFromLeft (230));
    } else {
        presetTreePanel.setVisible (false);
    }
    if (showRightSidebar && inGraph) {
        rightSidebar.setVisible (true);
        rightSidebar.setBounds (canvasArea.removeFromRight (178));
    } else {
        rightSidebar.setVisible (false);
    }
    pedalboardView.setBounds (canvasArea);
    graphViewport.setBounds (canvasArea);

    graphCanvas.updateDynamicSize (canvasArea.getWidth(), canvasArea.getHeight());
}
