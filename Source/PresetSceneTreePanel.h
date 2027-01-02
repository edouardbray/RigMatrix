/**
 * @file PresetSceneTreePanel.h
 * @brief Message-Thread left sidebar displaying the 128 Presets and their configured Scenes.
 *        Supports drag-and-drop preset reordering (re-indexing setlists safely), quick scene jumps,
 *        and inline rename triggers forwarded to MainComponent.
 */

#pragma once
#include <JuceHeader.h>
#include "RigMatrixEngine.h"

/// @brief Collapsible tree/table browser for navigating and reordering Presets and Scenes.
class PresetSceneTreePanel : public juce::Component,
                             public juce::TableListBoxModel,
                             public juce::DragAndDropContainer,
                             public juce::DragAndDropTarget
{
public:
    struct TreeRow
    {
        bool isPreset = true;
        int presetIdx = 0;
        int sceneIdx = -1;
        bool hasChildren = false;
    };

    RigMatrixStore& store;
    int& presetOffset;
    int maxScenesPerPreset = 128;
    std::set<int> expandedPresets;
    std::vector<TreeRow> rows;
    int dropInsertPreset = -1;
    int dropInsertRow = -1;

    std::function<void (int presetIdx)> onSelectPreset;
    std::function<void (int presetIdx, int sceneIdx)> onSelectScene;
    std::function<void (int presetIdx)> onRenamePreset;
    std::function<void (int presetIdx, int sceneIdx)> onRenameScene;
    std::function<void()> onPresetsReordered;
    std::function<void()> onSceneVisibilityChanged;
    std::function<void()> onExpandedChanged;

    PresetSceneTreePanel (RigMatrixStore& st, int& offsetRef)
        : store (st), presetOffset (offsetRef)
    {
        expandedPresets.insert (store.currentPreset);
        table.getHeader().addColumn ("Presets / Scenes", 1, 214, 140, 400, juce::TableHeaderComponent::notSortable);
        table.setHeaderHeight (24);
        table.setRowHeight (24);
        table.setColour (juce::TableListBox::backgroundColourId, juce::Colour (0xff0e1015));
        addAndMakeVisible (table);
        rebuildRows();
    }
    void rebuildRows (bool ensureActiveVisible = false)
    {
        if (ensureActiveVisible)
            expandedPresets.insert (store.currentPreset);

        rows.clear();
        int activeRow = -1;
        for (int p = 0; p < 128; ++p) {
            const auto& pr = store.presets[(size_t) p];
            std::vector<int> visibleScenes;
            for (int s = 0; s < maxScenesPerPreset; ++s) {
                bool isCur = (p == store.currentPreset && s == store.currentScene);
                if (pr.scenes[(size_t) s].isUsedInSidebar || (isCur && pr.scenes[(size_t) s].isConfigured))
                    visibleScenes.push_back (s);
            }
            if (p == store.currentPreset && store.activeScene().isConfigured && std::find (visibleScenes.begin(), visibleScenes.end(), store.currentScene) == visibleScenes.end())
                visibleScenes.push_back (store.currentScene);
            std::sort (visibleScenes.begin(), visibleScenes.end());

            if (p == store.currentPreset) activeRow = (int) rows.size();
            rows.push_back ({ true, p, -1, !visibleScenes.empty() });

            if (expandedPresets.count (p) > 0) {
                for (int s : visibleScenes) {
                    if (p == store.currentPreset && s == store.currentScene) activeRow = (int) rows.size();
                    rows.push_back ({ false, p, s, false });
                }
            }
        }
        table.updateContent();
        if (ensureActiveVisible && activeRow >= 0) {
            if (store.currentPreset == 0)
                table.getViewport()->setViewPosition (0, 0);
            else
                table.scrollToEnsureRowIsOnscreen (std::max (0, activeRow - 1));
        }
        table.repaint();
    }

    int getNumRows() override { return (int) rows.size(); }
    void resized() override
    {
        table.setBounds (getLocalBounds());
        table.getHeader().setColumnWidth (1, std::max (140, getWidth() - 16));
    }
    void cellClicked (int row, int, const juce::MouseEvent& e) override
    {
        if (!juce::isPositiveAndBelow (row, (int) rows.size())) return;
        const auto& r = rows[(size_t) row];
        int colW = table.getHeader().getColumnWidth (1);
        int clickX = e.getEventRelativeTo (&table).x;
        if (r.isPreset) {
            if (clickX < 22) {
                if (expandedPresets.count (r.presetIdx)) expandedPresets.erase (r.presetIdx);
                else expandedPresets.insert (r.presetIdx);
                if (onExpandedChanged) onExpandedChanged();
                rebuildRows(); return;
            }
            if (clickX >= colW - 28) { showAddSceneMenu (r.presetIdx); return; }
            if (expandedPresets.insert (r.presetIdx).second && onExpandedChanged) onExpandedChanged();
            if (onSelectPreset) onSelectPreset (r.presetIdx);
        } else {
            if (clickX >= colW - 26) {
                store.presets[(size_t) r.presetIdx].scenes[(size_t) r.sceneIdx].isUsedInSidebar = false;
                if (onSceneVisibilityChanged) onSceneVisibilityChanged();
                rebuildRows(); return;
            }
            if (onSelectScene) onSelectScene (r.presetIdx, r.sceneIdx);
        }
    }

    void cellDoubleClicked (int row, int, const juce::MouseEvent&) override
    {
        if (!juce::isPositiveAndBelow (row, (int) rows.size())) return;
        const auto& r = rows[(size_t) row];
        if (r.isPreset && onRenamePreset) onRenamePreset (r.presetIdx);
        else if (!r.isPreset && onRenameScene) onRenameScene (r.presetIdx, r.sceneIdx);
    }

    void showAddSceneMenu (int pIdx)
    {
        juce::PopupMenu m;
        const auto& pr = store.presets[(size_t) pIdx];
        for (int s = 0; s < maxScenesPerPreset; ++s)
            if (!pr.scenes[(size_t) s].isUsedInSidebar)
                m.addItem (s + 1, juce::String (s + 1).paddedLeft ('0', 3) + " - " + pr.scenes[(size_t) s].name);
        m.showMenuAsync (juce::PopupMenu::Options(), [this, pIdx](int res) {
            if (res >= 1 && res <= maxScenesPerPreset) {
                store.presets[(size_t) pIdx].scenes[(size_t) (res - 1)].isUsedInSidebar = true;
                expandedPresets.insert (pIdx);
                if (onSceneVisibilityChanged) onSceneVisibilityChanged();
                rebuildRows();
            }
        });
    }

    juce::var getDragSourceDescription (const juce::SparseSet<int>& sel) override
    {
        if (sel.size() > 0 && juce::isPositiveAndBelow (sel[0], (int) rows.size()) && rows[(size_t) sel[0]].isPreset)
            return "TREE_PRESET:" + juce::String (rows[(size_t) sel[0]].presetIdx);
        return {};
    }
    bool isInterestedInDragSource (const SourceDetails& d) override { return d.description.toString().startsWith ("TREE_PRESET:"); }
    void itemDragExit (const SourceDetails&) override { dropInsertPreset = -1; dropInsertRow = -1; repaint(); }
    void itemDragMove (const SourceDetails& d) override
    {
        auto posInTable = table.getLocalPoint (this, d.localPosition);
        int y = posInTable.y - table.getHeaderHeight() + table.getViewport()->getViewPositionY();
        int rawRow = juce::jlimit (0, (int) rows.size(), juce::roundToInt ((float) y / 24.0f));
        while (rawRow < (int) rows.size() && !rows[(size_t) rawRow].isPreset)
            ++rawRow;
        dropInsertRow = rawRow;
        dropInsertPreset = (rawRow < (int) rows.size()) ? rows[(size_t) rawRow].presetIdx : 128;
        repaint();
    }
    void itemDropped (const SourceDetails& d) override
    {
        int ins = dropInsertPreset; dropInsertPreset = -1; dropInsertRow = -1; repaint();
        int src = d.description.toString().fromFirstOccurrenceOf ("TREE_PRESET:", false, false).getIntValue();
        if (!juce::isPositiveAndBelow (src, 128) || ins < 0 || ins > 128) return;
        int dst = (ins > src) ? (ins - 1) : ins;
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
        rebuildRows (true);
        if (onPresetsReordered) onPresetsReordered();
    }

    void paintRowBackground (juce::Graphics& g, int row, int, int, bool) override
    {
        if (!juce::isPositiveAndBelow (row, (int) rows.size())) return;
        const auto& r = rows[(size_t) row];
        bool isCur = (r.isPreset && r.presetIdx == store.currentPreset) || (!r.isPreset && r.presetIdx == store.currentPreset && r.sceneIdx == store.currentScene);
        g.fillAll (isCur ? juce::Colour (0xff234561) : (r.isPreset ? juce::Colour (0xff151820) : juce::Colour (0xff101319)));
    }

    void paintCell (juce::Graphics& g, int row, int, int w, int h, bool) override
    {
        if (!juce::isPositiveAndBelow (row, (int) rows.size())) return;
        const auto& r = rows[(size_t) row];
        if (r.isPreset) {
            bool exp = expandedPresets.count (r.presetIdx) > 0;
            g.setColour (r.hasChildren ? juce::Colour (0xff4ea8de) : juce::Colours::grey.withAlpha (0.4f));
            juce::Path arrow;
            float cx = 11.0f, cy = (float) h * 0.5f;
            if (exp) arrow.addTriangle (cx - 4.5f, cy - 3.0f, cx + 4.5f, cy - 3.0f, cx, cy + 4.0f);
            else     arrow.addTriangle (cx - 3.0f, cy - 4.5f, cx + 4.0f, cy, cx - 3.0f, cy + 4.5f);
            g.fillPath (arrow);
            g.setColour (r.presetIdx == store.currentPreset ? juce::Colour (0xffff9f1c) : juce::Colours::white);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle (r.presetIdx == store.currentPreset ? "Bold" : "Plain")));
            g.drawText (store.presets[(size_t) r.presetIdx].name, 20, 0, w - 44, h, juce::Justification::centredLeft, true);
            g.setColour (juce::Colour (0xff2ec4b6));
            g.drawText ("+", w - 22, 0, 18, h, juce::Justification::centred, false);
        } else {
            bool isCur = (r.presetIdx == store.currentPreset && r.sceneIdx == store.currentScene);
            g.setColour (isCur ? juce::Colours::white : juce::Colours::lightgrey);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.5f).withStyle (isCur ? "Bold" : "Plain")));
            g.drawText (store.presets[(size_t) r.presetIdx].scenes[(size_t) r.sceneIdx].name, 26, 0, w - 48, h, juce::Justification::centredLeft, true);
            g.setColour (juce::Colour (0xffe04f3e).withAlpha (0.85f));
            g.drawText ("x", w - 20, 0, 16, h, juce::Justification::centred, false);
        }
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (dropInsertRow >= 0 && dropInsertRow <= (int) rows.size()) {
            int lineY = table.getY() + table.getHeaderHeight() + (dropInsertRow * 24) - table.getViewport()->getViewPositionY();
            int minY = table.getY() + table.getHeaderHeight();
            int maxY = table.getBottom();
            if (lineY >= minY && lineY <= maxY) {
                g.setColour (juce::Colour (0xff4ea8de));
                g.fillRect (4, lineY - 1, getWidth() - 8, 3);
                juce::Path tri;
                tri.addTriangle (4.0f, (float) lineY - 5.0f,
                                 12.0f, (float) lineY,
                                 4.0f, (float) lineY + 5.0f);
                g.fillPath (tri);
            }
        }
    }

private:
    juce::TableListBox table { {}, this };
};
