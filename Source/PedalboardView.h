/**
 * @file PedalboardView.h
 * @brief Per-preset HD Pedalboard view displaying captured plugin UI cards (S/M/L/XL sizes).
 *
 * Threading & Safety:
 * - Message Thread triggers transient window capture (via PedalboardCaptureMac.mm on macOS).
 * - Background worker scales and compresses thumbnails so live view switching stays instantaneous.
 * - Resource guard caps total thumbnail memory across large 128-preset concerts.
 */

#pragma once
#include <JuceHeader.h>
#include "GraphCanvas.h"

#if JUCE_MAC
 #include <mach/mach.h>
 extern void sendMacWindowBehindMain (juce::ComponentPeer* tempPeer, juce::ComponentPeer* mainPeer);
 extern juce::Image captureNativeMacWindowSnapshot (juce::ComponentPeer* peer, int w, int h);
#elif JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
 #ifndef PW_RENDERFULLCONTENT
  #define PW_RENDERFULLCONTENT 0x00000002
 #endif

 inline void sendWinWindowBehindMain (juce::ComponentPeer* tempPeer, juce::ComponentPeer* mainPeer)
 {
     if (tempPeer == nullptr) return;
     HWND tmpHwnd = (HWND) tempPeer->getNativeHandle();
     if (tmpHwnd == nullptr) return;
     HWND mainHwnd = (mainPeer != nullptr) ? (HWND) mainPeer->getNativeHandle() : HWND_BOTTOM;
     SetWindowPos (tmpHwnd, mainHwnd != nullptr ? mainHwnd : HWND_BOTTOM, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
 }

 inline juce::Image captureNativeWinWindowSnapshot (juce::ComponentPeer* peer, int w, int h)
 {
     if (peer == nullptr || w <= 0 || h <= 0) return {};
     HWND hwnd = (HWND) peer->getNativeHandle();
     if (hwnd == nullptr) return {};

     RECT rc {};
     GetWindowRect (hwnd, &rc);
     int winW = std::max (w, (int) (rc.right - rc.left));
     int winH = std::max (h, (int) (rc.bottom - rc.top));

     HDC screenDC = GetDC (nullptr);
     if (screenDC == nullptr) return {};
     HDC memDC = CreateCompatibleDC (screenDC);

     BITMAPINFO bmi {};
     bmi.bmiHeader.biSize        = sizeof (BITMAPINFOHEADER);
     bmi.bmiHeader.biWidth       = winW;
     bmi.bmiHeader.biHeight      = -winH; // Top-down DIB
     bmi.bmiHeader.biPlanes      = 1;
     bmi.bmiHeader.biBitCount    = 32;
     bmi.bmiHeader.biCompression = BI_RGB;

     void* bits = nullptr;
     HBITMAP hBmp = CreateDIBSection (screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
     juce::Image result;
     if (hBmp != nullptr && bits != nullptr) {
         HGDIOBJ oldObj = SelectObject (memDC, hBmp);
         BOOL ok = PrintWindow (hwnd, memDC, PW_RENDERFULLCONTENT);
         if (!ok) ok = PrintWindow (hwnd, memDC, 0);
         if (ok) {
             result = juce::Image (juce::Image::ARGB, winW, winH, true);
             juce::Image::BitmapData dest (result, juce::Image::BitmapData::writeOnly);
             const auto* srcBytes = static_cast<const uint8_t*> (bits);
             for (int y = 0; y < winH; ++y) {
                 auto* dstRow = dest.getLinePointer (y);
                 const auto* srcRow = srcBytes + (size_t) y * (size_t) winW * 4;
                 for (int x = 0; x < winW; ++x) {
                     dstRow[x * 4 + 0] = srcRow[x * 4 + 0]; // B
                     dstRow[x * 4 + 1] = srcRow[x * 4 + 1]; // G
                     dstRow[x * 4 + 2] = srcRow[x * 4 + 2]; // R
                     dstRow[x * 4 + 3] = 255;               // A opaque
                 }
             }
         }
         SelectObject (memDC, oldObj);
         DeleteObject (hBmp);
     }
     DeleteDC (memDC);
     ReleaseDC (nullptr, screenDC);
     return result;
 }
#endif

/// @brief Guards against excessive GPU/RAM usage during off-screen plugin snapshot captures.
struct PedalboardResourceGuard
{
    static juce::uint64 getAvailableRamMB()
    {
       #if JUCE_MAC
        mach_port_t host = mach_host_self();
        vm_size_t pageSize = 4096;
        host_page_size (host, &pageSize);
        vm_statistics64_data_t vmStat;
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        if (host_statistics64 (host, HOST_VM_INFO64, (host_info64_t) &vmStat, &count) == KERN_SUCCESS)
            return ((juce::uint64) (vmStat.free_count + vmStat.inactive_count) * (juce::uint64) pageSize) / (1024ULL * 1024ULL);
       #elif JUCE_WINDOWS
        MEMORYSTATUSEX st; st.dwLength = sizeof (st);
        if (GlobalMemoryStatusEx (&st))
            return (juce::uint64) (st.ullAvailPhys / (1024ULL * 1024ULL));
       #elif JUCE_LINUX
        juce::File memInfo ("/proc/meminfo");
        if (memInfo.existsAsFile()) {
            for (const auto& line : juce::StringArray::fromLines (memInfo.loadFileAsString()))
                if (line.startsWith ("MemAvailable:"))
                    return (juce::uint64) line.fromFirstOccurrenceOf (":", false, false).trim().getLargeIntValue() / 1024ULL;
        }
       #endif
        return 2048ULL;
    }

    static bool hasEnoughRamForSnapshots (int numCards, juce::uint64& outAvailMB, juce::uint64& outReqMB)
    {
        outAvailMB = getAvailableRamMB();
        outReqMB   = 280ULL + (juce::uint64) std::max (0, numCards) * 35ULL;
        return outAvailMB >= outReqMB;
    }
};
/// @brief Background thread rescaling captured plugin snapshots without stalling the UI thread.
class PedalboardScaleWorker : public juce::Thread
{
public:
    struct Job
    {
        uint32_t generation = 0;
        juce::uint32 nodeUID = 0;
        juce::Image rawImage;
        int targetHeight = 220;
        std::function<void (uint32_t gen, juce::uint32 uid, juce::Image scaled)> onDone;
    };

    PedalboardScaleWorker() : Thread ("RigMatrix_PedalboardWorker") { startThread (Priority::background); }
    ~PedalboardScaleWorker() override { signalThreadShouldExit(); wake.signal(); stopThread (1500); }

    void enqueue (Job j)
    {
        {
            const juce::SpinLock::ScopedLockType sl (lock);
            if (queue.size() > 16) queue.erase (queue.begin());
            queue.push_back (std::move (j));
        }
        wake.signal();
    }

    void clearQueue() { const juce::SpinLock::ScopedLockType sl (lock); queue.clear(); }

    void run() override
    {
        while (!threadShouldExit()) {
            wake.wait (100);
            while (!threadShouldExit()) {
                Job job;
                {
                    const juce::SpinLock::ScopedLockType sl (lock);
                    if (queue.empty()) break;
                    job = std::move (queue.front());
                    queue.erase (queue.begin());
                }
                if (!job.rawImage.isValid() || job.targetHeight <= 0) continue;
                double ratio = (double) job.rawImage.getWidth() / std::max (1, job.rawImage.getHeight());
                int dstH = job.targetHeight;
                int dstW = juce::jlimit (90, 1400, juce::roundToInt (dstH * ratio));
                juce::Image scaled (juce::Image::ARGB, dstW, dstH, true);
                {
                    juce::Graphics g (scaled);
                    g.setImageResamplingQuality (juce::Graphics::highResamplingQuality);
                    g.drawImage (job.rawImage, 0, 0, dstW, dstH, 0, 0, job.rawImage.getWidth(), job.rawImage.getHeight());
                }
                auto cb = std::move (job.onDone);
                auto gen = job.generation;
                auto uid = job.nodeUID;
                juce::MessageManager::callAsync ([cb, gen, uid, scaled]() { if (cb) cb (gen, uid, scaled); });
            }
        }
    }

private:
    juce::SpinLock lock;
    juce::WaitableEvent wake { false };
    std::vector<Job> queue;
};
class FullSizePluginPopup : public juce::DocumentWindow
{
public:
    juce::AudioProcessorGraph::NodeID ownerNodeID;

    FullSizePluginPopup (const juce::String& title, juce::AudioProcessorEditor* editor,
                         std::function<void()> onDismissCb)
        : DocumentWindow (title, juce::Colour (0xff12151c), DocumentWindow::closeButton),
          onDismiss (std::move (onDismissCb))
    {
        setUsingNativeTitleBar (true);
        setAlwaysOnTop (true);
        setWantsKeyboardFocus (true);
        if (editor != nullptr) {
            int w = std::max (260, editor->getWidth());
            int h = std::max (140, editor->getHeight());
            editor->setSize (w, h);
            setContentOwned (editor, true);
        } else {
            setSize (360, 200);
        }
        centreAroundComponent (nullptr, getWidth(), getHeight());
        setVisible (true);
        toFront (true);
    }

    void triggerDismissOnce()
    {
        if (!dismissQueued && onDismiss) {
            dismissQueued = true;
            auto cb = std::move (onDismiss);
            juce::MessageManager::callAsync ([cb]() { if (cb) cb(); });
        }
    }

    void activeWindowStatusChanged() override
    {
        if (!isActiveWindow() && isVisible())
            triggerDismissOnce();
    }

    bool keyPressed (const juce::KeyPress& k) override
    {
        if (k == juce::KeyPress::escapeKey) { triggerDismissOnce(); return true; }
        return false;
    }

    void closeButtonPressed() override { triggerDismissOnce(); }

private:
    std::function<void()> onDismiss;
    bool dismissQueued = false;
};
class PedalboardCardComponent : public juce::Component
{
public:
    juce::AudioProcessorGraph::Node::Ptr node;
    int itemIndex = 0;
    int syncMode = 0;
    juce::Image snapshotImg;
    bool isEditingFullSize = false;
    float pulseScale = 0.0f;

    std::function<void (juce::AudioProcessorGraph::Node::Ptr)> onToggleBypass, onOpenFullSize, onRemoveFromBoard;

    PedalboardCardComponent (juce::AudioProcessorGraph::Node::Ptr n, int idx, int sMode)
        : node (std::move (n)), itemIndex (idx), syncMode (sMode)
    {
        bypBtn.setButtonText ("BYP");
        bypBtn.setClickingTogglesState (true);
        bypBtn.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffe04f3e));
        bypBtn.onClick = [this]() { if (onToggleBypass && node != nullptr) onToggleBypass (node); };
        addAndMakeVisible (bypBtn);

        remBtn.setButtonText ("x");
        remBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff4a1c1c));
        remBtn.onClick = [this]() { if (onRemoveFromBoard && node != nullptr) onRemoveFromBoard (node); };
        addAndMakeVisible (remBtn);

        syncState();
    }

    void syncState()
    {
        if (node == nullptr) return;
        bypBtn.setToggleState (RigBlockComponent::isNodeBypassedOrSpilling (node), juce::dontSendNotification);
        repaint();
    }

    int getPreferredWidth (int bodyHeight) const
    {
        if (snapshotImg.isValid() && snapshotImg.getHeight() > 0) {
            double r = (double) snapshotImg.getWidth() / (double) snapshotImg.getHeight();
            return juce::jlimit (150, 1400, juce::roundToInt (bodyHeight * r) + 12);
        }
        return juce::jlimit (160, 320, juce::roundToInt (bodyHeight * 0.85f));
    }
    void paint (juce::Graphics& g) override
    {
        if (node == nullptr) return;
        auto b = getLocalBounds().toFloat().reduced (2.0f);
        auto accent = RigBlockComponent::getBlockAccentColour (node);
        bool isByp = RigBlockComponent::isNodeBypassedOrSpilling (node);

        g.setColour (juce::Colour (0xff151820));
        g.fillRoundedRectangle (b, 9.0f);
        g.setColour (isByp ? accent.withAlpha (0.38f) : accent);
        g.drawRoundedRectangle (b, 9.0f, 1.8f);

        auto hdr = b.removeFromTop (28.0f);
        g.setColour (isByp ? accent.darker (0.82f) : accent.darker (0.62f));
        g.fillRoundedRectangle (hdr.reduced (1.5f), 7.5f);

        juce::String tagTxt;
        if (syncMode == MidiSyncBridge::SyncFAMC) {
            int fId = (int) node->properties.getWithDefault ("famcBlockId", 0);
            int fXY = (int) node->properties.getWithDefault ("famcXY", 0);
            if (fId > 0) tagTxt = MidiSyncBridge::getFamcCodeForId (fId, fXY);
        } else {
            int cc = (int) node->properties.getWithDefault ("bypassCC", -1);
            if (cc >= 0) tagTxt = "CC:" + juce::String (cc);
        }

        int leftMargin = 46;
        int rightMargin = tagTxt.isNotEmpty() ? 78 : 28;
        g.setColour (juce::Colours::white);
        g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
        g.drawText (node->getProcessor()->getName(), leftMargin, 2, std::max (40, getWidth() - leftMargin - rightMargin), 26, juce::Justification::centredLeft, true);

        if (tagTxt.isNotEmpty()) {
            g.setColour (juce::Colour (0xffff9f1c));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (10.5f).withStyle ("Bold")));
            g.drawText (tagTxt, getWidth() - 76, 2, 48, 26, juce::Justification::centredRight, false);
        }

        auto body = b.reduced (5.0f);
        if (isEditingFullSize) {
            g.setColour (juce::Colour (0xff2ec4b6).withAlpha (0.14f));
            g.fillRoundedRectangle (body, 6.0f);
            if (pulseScale > 0.01f) {
                auto animBox = body.reduced (body.getWidth() * 0.25f * (1.0f - pulseScale), body.getHeight() * 0.25f * (1.0f - pulseScale));
                g.setColour (juce::Colour (0xff2ec4b6).withAlpha (0.45f * pulseScale));
                g.drawRoundedRectangle (animBox, 6.0f, 2.0f);
            }
            g.setColour (juce::Colour (0xff2ec4b6));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (13.0f).withStyle ("Bold")));
            g.drawText ("Editing in Full View...", body.toNearestInt(), juce::Justification::centred);
        } else if (snapshotImg.isValid()) {
            g.setOpacity (isByp ? 0.58f : 1.0f);
            g.drawImageWithin (snapshotImg, (int) body.getX(), (int) body.getY(), (int) body.getWidth(), (int) body.getHeight(), juce::RectanglePlacement::centred);
            g.setOpacity (1.0f);
        } else {
            g.setColour (juce::Colours::grey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f)));
            g.drawText ("Click to Open Plugin...", body.toNearestInt(), juce::Justification::centred);
        }
    }

    void resized() override { bypBtn.setBounds (6, 5, 36, 20); remBtn.setBounds (getWidth() - 25, 5, 19, 20); }
    void mouseDown (const juce::MouseEvent& e) override { if (e.y > 30 && onOpenFullSize && node != nullptr) onOpenFullSize (node); }
    void mouseDoubleClick (const juce::MouseEvent& e) override { if (e.y <= 30 && onOpenFullSize && node != nullptr) onOpenFullSize (node); }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (e.mouseDownPosition.y <= 30 && e.getDistanceFromDragStart() > 8)
            if (auto* container = juce::DragAndDropContainer::findParentDragContainerFor (this))
                container->startDragging ("PB_CARD:" + juce::String (itemIndex), this);
    }

private:
    juce::TextButton bypBtn, remBtn;
};
/// @brief Scrollable per-preset pedalboard displaying pinned VST3/AU and built-in module cards.
class PedalboardView : public juce::Component,
                       public juce::DragAndDropContainer,
                       public juce::DragAndDropTarget,
                       private juce::Timer
{
public:
    juce::AudioProcessorGraph& graph;
    RigMatrixStore& store;
    int controllerSyncMode = 0;
    int cardSizePreset = 1; // 0=S (160), 1=M (220), 2=L (290), 3=XL (370)
    float currentCpuLoad = 0.0f;
    bool cpuOverloaded = false;

    std::function<void (juce::AudioProcessorGraph::Node::Ptr)> onToggleBypass, onRequestOpenPluginWindow;
    std::function<bool (juce::uint32 nodeUID)> isExternalEditorOpenForNode;
    std::function<void()> onBoardLayoutModified, onSizePresetChanged;

    PedalboardView (juce::AudioProcessorGraph& g, RigMatrixStore& st)
        : graph (g), store (st)
    {
        addPedalBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
        addPedalBtn.onClick = [this]() { showAddPedalMenu(); };
        addAndMakeVisible (addPedalBtn);

        const char* szLabels[4] = { "S", "M", "L", "XL" };
        for (int i = 0; i < 4; ++i) {
            auto* b = sizeBtns.add (new juce::TextButton (szLabels[i]));
            b->setClickingTogglesState (true);
            b->setRadioGroupId (774);
            b->setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2ec4b6));
            b->setColour (juce::TextButton::textColourOnId, juce::Colours::black);
            b->onClick = [this, i]() {
                cardSizePreset = i;
                snapshotCache.clear();
                rebuildCards();
                if (onSizePresetChanged) onSizePresetChanged();
            };
            addAndMakeVisible (b);
        }

        statusLbl.setJustificationType (juce::Justification::centredRight);
        statusLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
        addAndMakeVisible (statusLbl);

        viewport.setViewedComponent (&boardContent, false);
        viewport.setScrollBarsShown (true, false);
        addAndMakeVisible (viewport);
    }

    ~PedalboardView() override
    {
        stopTimer();
        closeFullSizePopup();
        scaleWorker.clearQueue();
    }

    int getTargetBodyHeight() const
    {
        static const int heights[4] = { 160, 220, 290, 370 };
        return heights[juce::jlimit (0, 3, cardSizePreset)];
    }

    void setBoardActive (bool active)
    {
        if (active) {
            if (juce::isPositiveAndBelow (cardSizePreset, sizeBtns.size()))
                sizeBtns[cardSizePreset]->setToggleState (true, juce::dontSendNotification);
            rebuildCards();
            startTimer (500);
        } else {
            stopTimer();
            closeFullSizePopup();
            scaleWorker.clearQueue();
            cards.clear();
        }
    }

    void notifySceneOrPresetChanged (bool presetChanged)
    {
        if (presetChanged) {
            ++boardGeneration;
            scaleWorker.clearQueue();
            closeFullSizePopup();
            snapshotCache.clear();
            rebuildCards();
        } else {
            for (auto* c : cards) c->syncState();
            queueAllCardsForRefresh();
        }
    }

    void syncCardStates() { for (auto* c : cards) c->syncState(); }

    void setCardEditingState (juce::uint32 uid, bool editing)
    {
        for (auto* c : cards)
            if (c->node != nullptr && c->node->nodeID.uid == uid) {
                c->isEditingFullSize = editing;
                c->pulseScale = editing ? 0.15f : 1.0f;
                c->repaint();
            }
        if (!editing && uid != 0)
            captureSingleNodeSnapshot (uid);
    }

static bool isPinnablePedalNode (juce::AudioProcessorGraph::Node* n)
{
    if (n == nullptr) return false;
    if ((int) n->properties.getWithDefault ("ownerPreset", -1) == -999) return false;
    auto* proc = n->getProcessor();
    if (proc == nullptr) return false;
    if (dynamic_cast<juce::AudioProcessorGraph::AudioGraphIOProcessor*> (proc) != nullptr) return false;
    auto pName = proc->getName();
    if (pName == "Audio Input" || pName == "Audio Output") return false;
    return (dynamic_cast<juce::AudioPluginInstance*> (proc) != nullptr) || proc->hasEditor();
}

juce::AudioProcessorGraph::Node::Ptr resolveItemNode (const PedalboardItemRef& ref) const
{
    for (auto* n : graph.getNodes()) {
        if (!isPinnablePedalNode (n)) continue;
        int gId = (int) n->properties.getWithDefault ("globalSpilloverId", 0);
        if (ref.isGlobal) {
            if (gId > 0 && gId == ref.globalId) return n;
        } else {
            int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
            if (gId <= 0 && (ownerP < 0 || ownerP == store.currentPreset) && n->nodeID.uid == ref.localNodeUID)
                return n;
        }
    }
    return nullptr;
}

    void rebuildCards()
    {
        ++boardGeneration;
        scaleWorker.clearQueue();
        cards.clear();

        auto& items = store.activePreset().pedalboardItems;
        for (int i = 0; i < (int) items.size(); ++i) {
            auto node = resolveItemNode (items[(size_t) i]);
            if (node == nullptr) continue;
            auto* card = cards.add (new PedalboardCardComponent (node, i, controllerSyncMode));
            card->isEditingFullSize = (fullSizeWin != nullptr && fullSizeWin->ownerNodeID == node->nodeID);
            if (snapshotCache.count (node->nodeID.uid) > 0)
                card->snapshotImg = snapshotCache[node->nodeID.uid];
            card->onToggleBypass = [this](juce::AudioProcessorGraph::Node::Ptr n) {
                if (onToggleBypass) onToggleBypass (n);
                syncCardStates();
            };
            card->onOpenFullSize = [this](juce::AudioProcessorGraph::Node::Ptr n) { openFullSizeForNode (n); };
            card->onRemoveFromBoard = [this, i](juce::AudioProcessorGraph::Node::Ptr) {
                auto& list = store.activePreset().pedalboardItems;
                if (juce::isPositiveAndBelow (i, (int) list.size())) {
                    list.erase (list.begin() + i);
                    if (onBoardLayoutModified) onBoardLayoutModified();
                    rebuildCards();
                }
            };
            boardContent.addAndMakeVisible (card);
        }
        layoutFlowCards();
        queueAllCardsForRefresh();
    }

    void layoutFlowCards (bool animateMove = false)
    {
        int areaW = std::max (260, viewport.getWidth() - 16);
        int bodyH = getTargetBodyHeight();
        int cardH = bodyH + 34;
        int gap = 12, y = gap;
        int insertSplitExtra = (dragInsertSlot >= 0) ? 44 : 0;

        struct RowItem { PedalboardCardComponent* card; int prefW; int listIdx; };
        std::vector<std::vector<RowItem>> rows;
        std::vector<RowItem> curRow;
        int curW = gap;

        for (int idx = 0; idx < cards.size(); ++idx) {
            auto* c = cards[idx];
            int cw = std::min (areaW - gap * 2 - insertSplitExtra, c->getPreferredWidth (bodyH));
            int slotExtra = (dragInsertSlot == idx) ? insertSplitExtra : 0;
            if (!curRow.empty() && (curW + cw + slotExtra + gap) > areaW) {
                rows.push_back (std::move (curRow));
                curRow.clear();
                curW = gap;
            }
            curRow.push_back ({ c, cw, idx });
            curW += cw + slotExtra + gap;
        }
        if (!curRow.empty())
            rows.push_back (std::move (curRow));

        auto& animator = juce::Desktop::getInstance().getAnimator();
        for (size_t r = 0; r < rows.size(); ++r) {
            auto& row = rows[r];
            bool isLastRow = (r + 1 == rows.size());
            int totalPrefW = 0, rowInsertExtra = 0;
            for (const auto& it : row) {
                totalPrefW += it.prefW;
                if (dragInsertSlot == it.listIdx) rowInsertExtra += insertSplitExtra;
            }
            if (isLastRow && dragInsertSlot == cards.size()) rowInsertExtra += insertSplitExtra;
            int totalGaps = gap * ((int) row.size() + 1) + rowInsertExtra;
            int extraSpace = (!isLastRow && row.size() > 1) ? std::max (0, areaW - totalGaps - totalPrefW) : 0;

            int x = gap;
            for (size_t i = 0; i < row.size(); ++i) {
                if (dragInsertSlot == row[i].listIdx) {
                    dragInsertMarkerRect = { x + 16, y + 6, 4, cardH - 12 };
                    x += insertSplitExtra;
                }
                int bonus = (extraSpace > 0) ? (int) std::round ((double) extraSpace * ((double) row[i].prefW / (double) std::max (1, totalPrefW))) : 0;
                if (!isLastRow && i + 1 == row.size() && extraSpace > 0)
                    bonus = std::max (0, areaW - x - gap - row[i].prefW);
                int finalW = row[i].prefW + bonus;
                juce::Rectangle<int> targetBounds (x, y, finalW, cardH);
                if (animateMove && row[i].card->getWidth() > 0)
                    animator.animateComponent (row[i].card, targetBounds, 1.0f, 130, false, 1.0, 1.0);
                else
                    row[i].card->setBounds (targetBounds);
                x += finalW + gap;
            }
            if (isLastRow && dragInsertSlot == cards.size())
                dragInsertMarkerRect = { x + 10, y + 6, 4, cardH - 12 };
            y += cardH + gap;
        }

        int totalH = rows.empty() ? std::max (220, viewport.getHeight()) : y;
        boardContent.setSize (areaW, totalH);
        boardContent.repaint();
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff0f1117));
        if (cards.isEmpty()) {
            g.setColour (juce::Colours::white.withAlpha (0.28f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (17.0f).withStyle ("Bold")));
        g.drawText ("Click \"+ Pedals...\" to pin VST3 / AU plugins or editable RigMatrix modules to this Preset's Pedalboard", getLocalBounds().withTrimmedTop (42), juce::Justification::centred);
        }
    }

    void resized() override
    {
        auto top = getLocalBounds().removeFromTop (40).reduced (12, 6);
        addPedalBtn.setBounds (top.removeFromLeft (115)); top.removeFromLeft (12);
        for (auto* b : sizeBtns) { b->setBounds (top.removeFromLeft (32)); top.removeFromLeft (4); }
        statusLbl.setBounds (top);
        viewport.setBounds (getLocalBounds().withTrimmedTop (40));
        layoutFlowCards();
    }

    bool isInterestedInDragSource (const SourceDetails& d) override { return d.description.toString().startsWith ("PB_CARD:"); }
    void itemDragMove (const SourceDetails& d) override
    {
        int fromIdx = d.description.toString().fromFirstOccurrenceOf ("PB_CARD:", false, false).getIntValue();
        auto pt = boardContent.getLocalPoint (this, d.localPosition);
        int newSlot = cards.size();
        for (int i = 0; i < cards.size(); ++i) {
            auto b = cards[i]->getBounds();
            if (pt.y < b.getBottom() && pt.x < b.getCentreX()) { newSlot = i; break; }
            if (pt.y < b.getY()) { newSlot = i; break; }
        }
        if (newSlot == fromIdx || newSlot == fromIdx + 1) newSlot = -1;
        if (dragInsertSlot != newSlot) {
            dragInsertSlot = newSlot;
            dragInsertMarkerRect = {};
            layoutFlowCards (true);
        }
    }
    void itemDragExit (const SourceDetails&) override
    {
        if (dragInsertSlot != -1) { dragInsertSlot = -1; dragInsertMarkerRect = {}; layoutFlowCards (true); }
    }
    void itemDropped (const SourceDetails& d) override
    {
        int fromIdx = d.description.toString().fromFirstOccurrenceOf ("PB_CARD:", false, false).getIntValue();
        int slot = dragInsertSlot;
        dragInsertSlot = -1; dragInsertMarkerRect = {};
        auto& list = store.activePreset().pedalboardItems;
        if (slot >= 0 && juce::isPositiveAndBelow (fromIdx, (int) list.size())) {
            int toIdx = (slot > fromIdx) ? (slot - 1) : slot;
            if (juce::isPositiveAndBelow (toIdx, (int) list.size()) && fromIdx != toIdx) {
                auto moved = list[(size_t) fromIdx];
                list.erase (list.begin() + fromIdx);
                list.insert (list.begin() + toIdx, moved);
                if (onBoardLayoutModified) onBoardLayoutModified();
            }
        }
        rebuildCards();
    }

private:
    void showAddPedalMenu()
    {
        juce::PopupMenu m;
        auto& items = store.activePreset().pedalboardItems;
        std::vector<PedalboardItemRef> candidates;
        std::vector<bool> pinnedStates;

    for (auto* n : graph.getNodes()) {
        if (!isPinnablePedalNode (n)) continue;

        int gId = (int) n->properties.getWithDefault ("globalSpilloverId", 0);
        int ownerP = (int) n->properties.getWithDefault ("ownerPreset", -1);
        if (gId <= 0 && ownerP >= 0 && ownerP != store.currentPreset) continue;

            PedalboardItemRef ref { gId > 0, gId, n->nodeID.uid };
            bool pinned = false;
            for (const auto& ex : items)
                if ((ref.isGlobal && ex.isGlobal && ex.globalId == ref.globalId)
                    || (!ref.isGlobal && !ex.isGlobal && ex.localNodeUID == ref.localNodeUID))
                    { pinned = true; break; }

            candidates.push_back (ref);
            pinnedStates.push_back (pinned);
        }

        if (candidates.empty()) {
            m.addItem (999, "No VST3 / AU plugins in this preset", false);
        } else {
            bool allPinned = std::all_of (pinnedStates.begin(), pinnedStates.end(), [](bool b) { return b; });
            m.addItem (1000, allPinned ? "Unselect All" : "Select All");
            m.addSeparator();
            for (int i = 0; i < (int) candidates.size(); ++i) {
                auto* n = graph.getNodeForId (juce::AudioProcessorGraph::NodeID (candidates[(size_t) i].localNodeUID));
                juce::String lbl = (n != nullptr ? n->getProcessor()->getName() : "Plugin") + (candidates[(size_t) i].isGlobal ? "  [Global]" : "");
                m.addItem (i + 1, lbl, true, pinnedStates[(size_t) i]);
            }
        }

        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&addPedalBtn), [this, candidates](int res) {
            if (candidates.empty() || res <= 0 || res == 999) return;
            auto& list = store.activePreset().pedalboardItems;
            if (res == 1000) {
                bool allAlreadyPinned = true;
                for (const auto& c : candidates) {
                    bool found = std::any_of (list.begin(), list.end(), [&](const PedalboardItemRef& ex) {
                        return (c.isGlobal && ex.isGlobal && ex.globalId == c.globalId)
                            || (!c.isGlobal && !ex.isGlobal && ex.localNodeUID == c.localNodeUID);
                    });
                    if (!found) { allAlreadyPinned = false; break; }
                }
                if (allAlreadyPinned) {
                    list.clear();
                } else {
                    for (const auto& c : candidates) {
                        bool found = std::any_of (list.begin(), list.end(), [&](const PedalboardItemRef& ex) {
                            return (c.isGlobal && ex.isGlobal && ex.globalId == c.globalId)
                                || (!c.isGlobal && !ex.isGlobal && ex.localNodeUID == c.localNodeUID);
                        });
                        if (!found) list.push_back (c);
                    }
                }
                if (onBoardLayoutModified) onBoardLayoutModified();
                rebuildCards();
                return;
            }
            int idx = res - 1;
            if (!juce::isPositiveAndBelow (idx, (int) candidates.size())) return;
            const auto& chosen = candidates[(size_t) idx];
            auto it = std::find_if (list.begin(), list.end(), [&](const PedalboardItemRef& ex) {
                return (chosen.isGlobal && ex.isGlobal && ex.globalId == chosen.globalId)
                    || (!chosen.isGlobal && !ex.isGlobal && ex.localNodeUID == chosen.localNodeUID);
            });
            if (it != list.end()) list.erase (it); else list.push_back (chosen);
            if (onBoardLayoutModified) onBoardLayoutModified();
            rebuildCards();
        });
    }

    void queueAllCardsForRefresh()
    {
        pendingRefreshUIDs.clear();
        for (auto* c : cards) if (c->node != nullptr) pendingRefreshUIDs.push_back (c->node->nodeID.uid);
        lastFullCycleMs = juce::Time::currentTimeMillis();
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (dragInsertSlot >= 0 && !dragInsertMarkerRect.isEmpty()) {
            auto r = dragInsertMarkerRect.translated (viewport.getX() - viewport.getViewPositionX(),
                                                       viewport.getY() - viewport.getViewPositionY());
            if (r.intersects (viewport.getBounds())) {
                g.setColour (juce::Colour (0xff2ec4b6));
                g.fillRoundedRectangle (r.toFloat(), 2.0f);
            }
        }
    }

    void timerCallback() override
    {
        if (!isVisible()) return;
        for (auto* c : cards) {
            float target = c->isEditingFullSize ? 1.0f : 0.0f;
            if (std::abs (c->pulseScale - target) > 0.02f) {
                c->pulseScale += (target - c->pulseScale) * 0.45f;
                c->repaint();
            }
        }
        juce::uint64 availMB = 0, reqMB = 0;
        bool ramOk = PedalboardResourceGuard::hasEnoughRamForSnapshots (cards.size(), availMB, reqMB);
        bool cpuBusy = (cpuOverloaded || currentCpuLoad > 0.72f);
        if (!ramOk) {
            statusLbl.setColour (juce::Label::textColourId, juce::Colour (0xffe04f3e));
            statusLbl.setText ("Not enough free space (" + juce::String ((int) availMB) + " MB free / " + juce::String ((int) reqMB) + " MB req) - Snapshots paused", juce::dontSendNotification);
            return;
        }
        if (cpuBusy) {
            statusLbl.setColour (juce::Label::textColourId, juce::Colour (0xffff9f1c));
            statusLbl.setText ("High DSP CPU (" + juce::String (currentCpuLoad * 100.0f, 0) + "%) - Snapshots frozen", juce::dontSendNotification);
            return;
        }
        bool isFullScr = (getTopLevelComponent() != nullptr && getTopLevelComponent()->getPeer() != nullptr && getTopLevelComponent()->getPeer()->isFullScreen());
        if (isFullScr) {
            statusLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey.withAlpha (0.65f));
            statusLbl.setText ("Fullscreen mode - Auto-snapshots paused", juce::dontSendNotification);
            return;
        }
        statusLbl.setColour (juce::Label::textColourId, juce::Colours::lightgrey.withAlpha (0.75f));
        statusLbl.setText ("Pedalboard Ready  |  Free RAM: " + juce::String ((int) availMB) + " MB", juce::dontSendNotification);
        if (!pendingRefreshUIDs.empty() && juce::ModalComponentManager::getInstance()->getNumModalComponents() == 0) {
            auto uid = pendingRefreshUIDs.front();
            pendingRefreshUIDs.erase (pendingRefreshUIDs.begin());
            captureSingleNodeSnapshot (uid);
        }
    }

    void captureSingleNodeSnapshot (juce::uint32 uid)
    {
        if (isCapturingSnapshot || (isExternalEditorOpenForNode && isExternalEditorOpenForNode (uid)) || (fullSizeWin != nullptr && fullSizeWin->ownerNodeID.uid == uid)) return;
        auto* node = graph.getNodeForId (juce::AudioProcessorGraph::NodeID (uid));
        auto* proc = (node != nullptr) ? node->getProcessor() : nullptr;
        if (proc == nullptr || !proc->hasEditor() || proc->getActiveEditor() != nullptr) return;

        juce::AudioProcessorEditor* ed = nullptr;
        bool isCustomOwnedEd = false;
        if (auto* eqProc = dynamic_cast<ParametricEq9Processor*> (proc)) {
            ed = new ParametricEq9Editor (eqProc->eqCore, eqProc, eqProc->gainParam);
            isCustomOwnedEd = true;
        } else {
            ed = proc->createEditorAndMakeActive();
        }
        if (ed != nullptr) {
            isCapturingSnapshot = true;
            int w = std::max (120, ed->getWidth()), h = std::max (80, ed->getHeight());
            ed->setSize (w, h);
            ed->setOpaque (true);
            ed->addToDesktop (juce::ComponentPeer::windowIgnoresMouseClicks);
            auto mainBounds = (getTopLevelComponent() != nullptr) ? getTopLevelComponent()->getScreenBounds() : juce::Rectangle<int> (100, 100, 800, 600);
            ed->setTopLeftPosition (mainBounds.getCentreX() - w / 2, mainBounds.getCentreY() - h / 2);
            ed->setAlpha (1.0f);
            ed->setVisible (true);
           #if JUCE_MAC
            sendMacWindowBehindMain (ed->getPeer(), getTopLevelComponent() ? getTopLevelComponent()->getPeer() : nullptr);
           #elif JUCE_WINDOWS
            sendWinWindowBehindMain (ed->getPeer(), getTopLevelComponent() ? getTopLevelComponent()->getPeer() : nullptr);
           #endif
            if (auto* peer = ed->getPeer()) peer->performAnyPendingRepaintsNow();

            uint32_t gen = boardGeneration;
            juce::Component::SafePointer<PedalboardView> safeSelf (this);
            juce::Component::SafePointer<juce::AudioProcessorEditor> safeEd (ed);
            juce::Timer::callAfterDelay (380, [safeSelf, safeEd, uid, gen, isCustomOwnedEd]() {
                if (safeSelf != nullptr) safeSelf->isCapturingSnapshot = false;
                if (safeEd == nullptr) return;
                juce::Image rawSnap;
                if (safeSelf != nullptr && gen == safeSelf->boardGeneration) {
                    int realW = std::max (120, safeEd->getWidth());
                    int realH = std::max (80,  safeEd->getHeight());
                   #if JUCE_MAC
                    rawSnap = captureNativeMacWindowSnapshot (safeEd->getPeer(), realW, realH);
                   #elif JUCE_WINDOWS
                    rawSnap = captureNativeWinWindowSnapshot (safeEd->getPeer(), realW, realH);
                   #endif
                    if (!rawSnap.isValid())
                        rawSnap = safeEd->createComponentSnapshot ({ 0, 0, realW, realH }, true, 1.0f);
                }
                safeEd->removeFromDesktop();
                if (safeSelf != nullptr && !isCustomOwnedEd)
                    if (auto* liveNode = safeSelf->graph.getNodeForId (juce::AudioProcessorGraph::NodeID (uid)))
                        if (auto* liveProc = liveNode->getProcessor())
                            liveProc->editorBeingDeleted (safeEd.getComponent());
                delete safeEd.getComponent();


                auto isBlankOrUniform = [](const juce::Image& img) -> bool {
                    if (!img.isValid() || img.getWidth() < 16 || img.getHeight() < 16) return true;
                    auto c0 = img.getPixelAt (img.getWidth() / 4, img.getHeight() / 4);
                    int diffCount = 0;
                    for (int y = 10; y < img.getHeight() - 10; y += std::max (4, img.getHeight() / 16))
                        for (int x = 10; x < img.getWidth() - 10; x += std::max (4, img.getWidth() / 16)) {
                            auto c = img.getPixelAt (x, y);
                            if (std::abs ((int) c.getRed() - (int) c0.getRed())
                              + std::abs ((int) c.getGreen() - (int) c0.getGreen())
                              + std::abs ((int) c.getBlue() - (int) c0.getBlue()) > 18)
                                ++diffCount;
                        }
                    return diffCount < 4;
                };

                if (safeSelf != nullptr && gen == safeSelf->boardGeneration && rawSnap.isValid() && !isBlankOrUniform (rawSnap)) {
                    safeSelf->scaleWorker.enqueue ({ gen, uid, rawSnap, safeSelf->getTargetBodyHeight(), [safeSelf](uint32_t g, juce::uint32 u, juce::Image scaled) {
                        if (safeSelf == nullptr || g != safeSelf->boardGeneration || !scaled.isValid()) return;
                        safeSelf->snapshotCache[u] = scaled; bool sizeChanged = false;
                        for (auto* c : safeSelf->cards) if (c->node != nullptr && c->node->nodeID.uid == u) { if (!c->snapshotImg.isValid()) sizeChanged = true; c->snapshotImg = scaled; c->repaint(); }
                        if (sizeChanged) safeSelf->layoutFlowCards();
                    }});
                }
            });
        }
    }

    void openFullSizeForNode (juce::AudioProcessorGraph::Node::Ptr node)
    {
        if (node != nullptr && onRequestOpenPluginWindow)
            onRequestOpenPluginWindow (node);
    }

    void closeFullSizePopup() {}

    PedalboardScaleWorker scaleWorker;
    uint32_t boardGeneration = 1; bool isCapturingSnapshot = false; juce::int64 lastFullCycleMs = 0;
    int dragInsertSlot = -1; juce::Rectangle<int> dragInsertMarkerRect;
    std::vector<juce::uint32> pendingRefreshUIDs; std::map<juce::uint32, juce::Image> snapshotCache;
    std::unique_ptr<FullSizePluginPopup> fullSizeWin;
    juce::TextButton addPedalBtn { "+ Pedals..." }; juce::OwnedArray<juce::TextButton> sizeBtns;
    juce::Label statusLbl; juce::Viewport viewport; juce::Component boardContent; juce::OwnedArray<PedalboardCardComponent> cards;
};
