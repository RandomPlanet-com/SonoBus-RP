// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// SonoBus RP Hub — screen reader access (JAWS, NVDA, Narrator, VoiceOver).
//
// The hub window draws its tables and its status block itself, so a screen reader finds nothing in them. HubRowList
// is an invisible list laid over such a drawing: Tab stops on it, the arrow keys move through its rows and the screen
// reader reads each one ("Ann, guitar, Vancouver, sending, ..."). Enter or Shift+F10 offers what a mouse click on that
// row would do (remove a player, copy a stage link, ...). The mouse still goes to the drawing underneath.

#pragma once

#include "JuceHeader.h"

#include <functional>
#include <vector>

namespace sb_hub_gui {

// Speak through the running screen reader (JAWS directly; NVDA and Narrator through UI Automation).
void hubSay(juce::Component* source, const juce::String& text, bool interrupt = true);

struct HubRowAction {
    juce::String name;
    std::function<void()> run;
};

class HubRowList : public juce::ListBox, private juce::ListBoxModel, private juce::ComponentListener, private juce::Timer {
public:
    explicit HubRowList(const juce::String& name);
    ~HubRowList() override;

    // Lays the list over `drawing` and keeps it the same size and visibility.
    void attachTo(juce::Component& drawing);

    std::function<int()> count;                                // rows now
    std::function<juce::String(int)> rowText;                  // what the screen reader says for a row
    std::function<std::vector<HubRowAction>(int)> actions;     // what can be done with a row (empty: nothing)
    std::function<juce::String()> heading;                     // the list's name, e.g. "Players, 3 connected"
    juce::String emptyText { "Empty" };
    bool enterRunsFirstAction = false;                         // Enter does the first action instead of offering them

    void refresh();

private:
    int getNumRows() override;
    void paintListBoxItem(int, juce::Graphics&, int, int, bool) override {}
    juce::String getNameForRow(int row) override;
    void selectedRowsChanged(int lastRowSelected) override;
    void returnKeyPressed(int lastRowSelected) override;
    bool keyPressed(const juce::KeyPress& key) override;
    void focusGained(FocusChangeType) override;
    void focusLost(FocusChangeType) override { repaint(); }
    void paint(juce::Graphics&) override {}
    void paintOverChildren(juce::Graphics& g) override;
    void componentMovedOrResized(juce::Component&, bool, bool) override;
    void componentVisibilityChanged(juce::Component&) override;
    void timerCallback() override { refresh(); }
    void offerActions(int row);
    void updateHeading();

    juce::Component::SafePointer<juce::Component> mDrawing;
    int mLastCount = -1;
};

// Space presses the focused button (JUCE buttons only take Enter), and Ctrl+Tab / Ctrl+Shift+Tab change tabs.
// Returns true when it used the key.
bool hubAccessKey(const juce::KeyPress& key, juce::TabbedComponent* tabs, juce::Component* speaker);

// Whatever gets keyboard focus is scrolled into view first (a control outside the visible part of a scrolling page is
// reported to screen readers as off screen, and its focus as focus on the page). Once per app.
void hubInstallFocusScroller();

// Lets Tab reach the tab buttons and names each one "Status tab", "Settings tab", ...
void hubAccessTabs(juce::TabbedComponent& tabs);

// Test aid (SB_HUB_FOCUSWALK=<file>): every Tab stop of every tab, with what a screen reader is told about it.
void hubFocusWalk(juce::Component& root, juce::TabbedComponent& tabs, const juce::File& out);

} // namespace sb_hub_gui
