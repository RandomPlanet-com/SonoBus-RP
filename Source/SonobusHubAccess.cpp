// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// SonoBus RP Hub — screen reader access. See SonobusHubAccess.h.

#include "SonobusHubAccess.h"
#include "ScreenReaderAnnouncer.h"

namespace sb_hub_gui {

void hubSay(juce::Component* source, const juce::String& text, bool interrupt) {
    ScreenReaderAnnouncer::announce(source, text, interrupt);
}

// ─── HubRowList ─────────────────────────────────────────────────────────────
HubRowList::HubRowList(const juce::String& name) : juce::ListBox(name, nullptr) {
    setModel(this);
    setTitle(name);
    setRowHeight(22);
    setOutlineThickness(0);
    setColour(juce::ListBox::backgroundColourId, juce::Colours::transparentBlack);
    setColour(juce::ListBox::outlineColourId, juce::Colours::transparentBlack);
    getViewport()->setScrollBarsShown(false, false);
    setInterceptsMouseClicks(false, false);   // the mouse goes to the drawing underneath
    setWantsKeyboardFocus(true);
    setHelpText("Up and Down Arrow move through the rows. Enter or Shift+F10 shows what you can do with a row.");
    startTimer(1000);
}

HubRowList::~HubRowList() {
    stopTimer();
    if (mDrawing != nullptr) mDrawing->removeComponentListener(this);
}

void HubRowList::attachTo(juce::Component& drawing) {
    mDrawing = &drawing;
    drawing.addAndMakeVisible(this);
    drawing.addComponentListener(this);
    setBounds(drawing.getLocalBounds());
    refresh();
}

void HubRowList::componentMovedOrResized(juce::Component& c, bool, bool wasResized) {
    if (wasResized) setBounds(c.getLocalBounds());
}

void HubRowList::componentVisibilityChanged(juce::Component&) { refresh(); }

void HubRowList::updateHeading() {
    if (!heading) return;
    const juce::String t = heading();
    // Not while the list has focus: a changed name would be read again in the middle of the rows
    if (t != getTitle() && !hasKeyboardFocus(true)) setTitle(t);
}

void HubRowList::refresh() {
    const int n = getNumRows();
    if (n != mLastCount) {
        mLastCount = n;
        updateContent();
        if (getSelectedRow() >= n) selectRow(n - 1, true, true);
    } else {
        repaint();
    }
    updateHeading();
}

int HubRowList::getNumRows() { return count ? juce::jmax(0, count()) : 0; }

juce::String HubRowList::getNameForRow(int row) {
    return (rowText && row >= 0 && row < getNumRows()) ? rowText(row) : juce::String();
}

void HubRowList::selectedRowsChanged(int lastRowSelected) {
    // Only while moving through the list: JAWS doesn't read a list's selection by itself; NVDA and Narrator do
    if (hasKeyboardFocus(true) && lastRowSelected >= 0)
        ScreenReaderAnnouncer::announceSelectedItem(getNameForRow(lastRowSelected));
    repaint();
}

void HubRowList::focusGained(FocusChangeType) {
    const int n = getNumRows();
    if (n == 0) {
        hubSay(this, emptyText, false);
    } else if (getSelectedRow() < 0) {
        selectRow(0);   // read by selectedRowsChanged
    } else {
        // let the screen reader finish saying the list's name, then where we are
        juce::Timer::callAfterDelay(150, [safe = juce::Component::SafePointer<HubRowList>(this)]() {
            if (safe != nullptr && safe->hasKeyboardFocus(true) && safe->getSelectedRow() >= 0)
                ScreenReaderAnnouncer::announceSelectedItem(safe->getNameForRow(safe->getSelectedRow()), false);
        });
    }
    repaint();
}

void HubRowList::returnKeyPressed(int row) {
    if (row < 0 || row >= getNumRows()) return;
    if (enterRunsFirstAction && actions) {
        auto list = actions(row);
        if (!list.empty() && list.front().run) { list.front().run(); return; }
    }
    offerActions(row);
}

bool HubRowList::keyPressed(const juce::KeyPress& key) {
    if (key == juce::KeyPress(juce::KeyPress::F10Key, juce::ModifierKeys::shiftModifier, 0)
        || (key.getKeyCode() == 0x5d && ! key.getModifiers().isAnyModifierKeyDown() && key.getTextCharacter() == 0)) {   // Shift+F10, Applications key
        offerActions(getSelectedRow());
        return true;
    }
    if (key == juce::KeyPress('c', juce::ModifierKeys::commandModifier, 0)) {   // Ctrl+C copies the row's text
        const auto t = getNameForRow(getSelectedRow());
        if (t.isNotEmpty()) { juce::SystemClipboard::copyTextToClipboard(t); hubSay(this, "Copied"); }
        return true;
    }
    if (key.isKeyCode(juce::KeyPress::tabKey)) return false;   // Tab leaves the list
    return juce::ListBox::keyPressed(key);
}

void HubRowList::offerActions(int row) {
    if (row < 0 || row >= getNumRows()) { hubSay(this, emptyText); return; }
    auto list = actions ? actions(row) : std::vector<HubRowAction>();
    if (list.empty()) { hubSay(this, "Nothing to do with this row"); return; }
    juce::PopupMenu menu;
    for (size_t i = 0; i < list.size(); ++i) menu.addItem((int) i + 1, list[i].name);
    // Shown at the list's top left: the row the keyboard is on isn't drawn where the list is
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this).withTargetScreenArea(getScreenBounds().withHeight(24)),
        [list](int result) {
            if (result >= 1 && result <= (int) list.size() && list[(size_t) result - 1].run) list[(size_t) result - 1].run();
        });
}

void HubRowList::paintOverChildren(juce::Graphics& g) {
    // Sighted helpers see where the keyboard is
    if (hasKeyboardFocus(true)) {
        g.setColour(juce::Colour::fromFloatRGBA(0.5f, 0.9f, 1.0f, 0.8f));
        g.drawRect(getLocalBounds(), 2);
    }
}

// ─── Keys ───────────────────────────────────────────────────────────────────
bool hubAccessKey(const juce::KeyPress& key, juce::TabbedComponent* tabs, juce::Component* speaker) {
    if (tabs != nullptr && key.isKeyCode(juce::KeyPress::tabKey) && key.getModifiers().isCtrlDown()) {
        const int n = tabs->getNumTabs();
        if (n < 2) return false;
        const int step = key.getModifiers().isShiftDown() ? n - 1 : 1;
        const int next = (tabs->getCurrentTabIndex() + step) % n;
        tabs->setCurrentTabIndex(next);
        hubSay(speaker, tabs->getTabNames()[next] + " tab");
        return true;
    }
    if (key.isKeyCode(juce::KeyPress::spaceKey) && !key.getModifiers().isAnyModifierKeyDown()) {
        if (auto* b = dynamic_cast<juce::Button*>(juce::Component::getCurrentlyFocusedComponent()); b != nullptr && b->isEnabled()) {
            b->triggerClick();
            return true;
        }
    }
    return false;
}

void hubAccessTabs(juce::TabbedComponent& tabs) {
    auto& bar = tabs.getTabbedButtonBar();
    bar.setFocusContainerType(juce::Component::FocusContainerType::none);   // its buttons join the window's Tab order
    for (int i = 0; i < bar.getNumTabs(); ++i)
        if (auto* b = bar.getTabButton(i)) {
            b->setWantsKeyboardFocus(true);
            b->setTitle(bar.getTabNames()[i] + " tab");
        }
}

// ─── Scrolling to what has focus ─────────────────────────────────────────────
static void hubScrollIntoView(juce::Component* comp) {
    if (comp == nullptr) return;
    for (auto* vp = comp->findParentComponentOfClass<juce::Viewport>(); vp != nullptr; vp = vp->findParentComponentOfClass<juce::Viewport>()) {
        auto* viewed = vp->getViewedComponent();
        if (viewed == nullptr || !(viewed == comp || viewed->isParentOf(comp))) continue;
        const auto target = viewed->getLocalArea(comp, comp->getLocalBounds());
        const auto view = vp->getViewArea();
        int x = view.getX(), y = view.getY();
        if (target.getRight() > view.getRight()) x = target.getRight() - view.getWidth();
        if (target.getX() < x) x = target.getX();
        if (target.getBottom() > view.getBottom()) y = target.getBottom() - view.getHeight();
        if (target.getY() < y) y = target.getY();
        if (x != view.getX() || y != view.getY()) vp->setViewPosition(x, y);
    }
}

void hubInstallFocusScroller() {
    struct Scroller : public juce::FocusChangeListener {
        void globalFocusChanged(juce::Component* focused) override { hubScrollIntoView(focused); }
    };
    static Scroller scroller;
    static bool installed = false;
    if (!installed) { juce::Desktop::getInstance().addFocusChangeListener(&scroller); installed = true; }
}

// ─── Test aid ───────────────────────────────────────────────────────────────
static juce::String roleName(juce::AccessibilityRole r) {
    using R = juce::AccessibilityRole;
    switch (r) {
        case R::button: return "button";           case R::toggleButton: return "check box";
        case R::radioButton: return "radio button"; case R::comboBox: return "combo box";
        case R::editableText: return "edit";        case R::staticText: return "text";
        case R::label: return "label";              case R::list: return "list";
        case R::listItem: return "list item";       case R::table: return "table";
        case R::slider: return "slider";            case R::hyperlink: return "link";
        case R::popupMenu: return "menu";           case R::menuItem: return "menu item";
        case R::tableHeader: return "header";       case R::group: return "group";
        case R::window: return "window";            case R::dialogWindow: return "dialog";
        case R::image: return "image";              case R::scrollBar: return "scroll bar";
        case R::unspecified: return "unknown";
        default: return "role " + juce::String((int) r);
    }
}

void hubFocusWalk(juce::Component& root, juce::TabbedComponent& tabs, const juce::File& out) {
    juce::String text;
    for (int t = 0; t < tabs.getNumTabs(); ++t) {
        tabs.setCurrentTabIndex(t, false);
        text << "=== " << tabs.getTabNames()[t] << " ===\n";
        juce::KeyboardFocusTraverser traverser;
        int n = 0;
        for (auto* c : traverser.getAllComponents(&root)) {
            if (!c->isShowing()) continue;
            hubScrollIntoView(c);
            auto* h = c->getAccessibilityHandler();
            juce::String line = juce::String(++n) + ". ";
            if (h == nullptr) { line << "(nothing for screen readers) " << c->getName(); }
            else {
                line << "[" << roleName(h->getRole()) << "] \"" << h->getTitle() << "\"";
                if (auto* v = h->getValueInterface()) line << " value \"" << v->getCurrentValueAsString().substring(0, 80) << "\"";
                if (h->isIgnored()) line << " (IGNORED)";
                if (h->getTitle().trim().isEmpty()) line << "  <-- NO NAME";
            }
            text << line << "\n";
            if (auto* lb = dynamic_cast<juce::ListBox*>(c); lb != nullptr && lb->getListBoxModel() != nullptr) {
                auto* m = lb->getListBoxModel();
                const int rows = m->getNumRows();
                for (int r = 0; r < juce::jmin(rows, 30); ++r) text << "      row: " << m->getNameForRow(r) << "\n";
                if (rows == 0) text << "      (no rows)\n";
            }
        }
    }
    out.replaceWithText(text);
}

} // namespace sb_hub_gui
