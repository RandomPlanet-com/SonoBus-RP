// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2020 Jesse Chappell



#include "ChatView.h"
#include "GenericItemChooser.h"
#include "SonoLookAndFeel.h"
#include "ScreenReaderAnnouncer.h"
#include "SbTextFit.h"

void FocusTextEditor::focusGained (FocusChangeType gtype)
{
    TextEditor::focusGained(gtype);

    if (onFocusGained != nullptr) {
        onFocusGained(gtype);
    }
}

void FocusTextEditor::paintOverChildren (Graphics& g)
{
    const String hint = getTextToShowWhenEmpty();
    if (hint.isEmpty() || hasKeyboardFocus(false) || getTotalNumChars() > 0) {
        TextEditor::paintOverChildren(g);
        return;
    }

    // Same place and colour as the stock hint, wrapped to the lines the editor has room for
    const auto font = getFont();
    const Rectangle<int> area (getLeftIndent(), getTopIndent(),
                               getWidth() - 2 * getLeftIndent() - hintRightInset, getHeight() - getTopIndent());
    if (! area.isEmpty()) {
        g.setColour(hintColour);
        g.setFont(font);
        SonoLookAndFeel::drawTextNoSqueeze(g, hint, area, Justification::topLeft,
                                           isMultiLine() ? jmax(1, (int) ((float) area.getHeight() / font.getHeight())) : 1);
    }
    getLookAndFeel().drawTextEditorOutline(g, getWidth(), getHeight(), *this);
}

bool FocusTextEditor::keyPressed (const KeyPress & key)
{
#if !JUCE_MAC
    // Let Alt shortcuts (e.g. Alt-1..9 to read recent chat messages) reach the
    // app's commands instead of typing the character. Ctrl+Alt is AltGr on many
    // keyboard layouts and is still used for typing, so leave that alone.
    auto mods = key.getModifiers();
    if (mods.isAltDown() && !mods.isCtrlDown() && !mods.isCommandDown()) {
        return false;
    }
#endif
    return TextEditor::keyPressed(key);
}

class SonobusChatTabbedButtonBar : public TabbedButtonBar
{
public:
    SonobusChatTabbedButtonBar(TabbedButtonBar::Orientation orientation, ChatView & editor_) : TabbedButtonBar(orientation), editor(editor_) {

    }

    void currentTabChanged (int newCurrentTabIndex, const String& newCurrentTabName) override {

        editor.chatTabChanged(newCurrentTabIndex);
    }
    
    void popupMenuClickOnTab (int index, const String&) override {
        DBG("right clicked on tab: " << index);
        editor.chatTabRightClicked(index);
    }

protected:
    ChatView & editor;

};


//==============================================================================
// AccessibleChatList

AccessibleChatList::AccessibleChatList(ChatView & owner_, std::vector<AccessibleChatEntry> & entries_)
: ListBox("chatmessages", nullptr), owner(owner_), entries(entries_)
{
    setModel(this);
    setTitle(TRANS("Chat Messages"));
    setDescription(TRANS("Use up and down arrows to read messages. Enter opens a link. Control C copies the message. Escape goes to the message input."));
    setRowHeight(20);
    setOutlineThickness(0);
    setColour(ListBox::backgroundColourId, Colours::transparentBlack);
    setColour(ListBox::outlineColourId, Colours::transparentBlack);
    setOpaque(false);
    getViewport()->setScrollBarsShown(false, false);
    setMultipleSelectionEnabled(false);
    setWantsKeyboardFocus(true);
    // mouse users interact with the visual transcript underneath
    setInterceptsMouseClicks(false, false);
}

int AccessibleChatList::getNumRows()
{
    return (int) entries.size();
}

String AccessibleChatList::getNameForRow (int rowNumber)
{
    if (rowNumber >= 0 && rowNumber < (int) entries.size()) {
        return entries[(size_t) rowNumber].text;
    }
    return {};
}

void AccessibleChatList::selectedRowsChanged (int lastRowSelected)
{
    // only speak when the user is moving through the list themselves
    if (hasKeyboardFocus(true) && lastRowSelected >= 0) {
        ScreenReaderAnnouncer::announceSelectedItem(getNameForRow(lastRowSelected));
    }
}

void AccessibleChatList::returnKeyPressed (int lastRowSelected)
{
    if (lastRowSelected >= 0 && lastRowSelected < (int) entries.size()) {
        auto & url = entries[(size_t) lastRowSelected].url;
        if (url.isNotEmpty()) {
            URL(url).launchInDefaultBrowser();
            owner.announce(TRANS("Opening link"), true);
        }
        else {
            owner.announce(TRANS("No link in this message"), true);
        }
    }
}

bool AccessibleChatList::keyPressed (const KeyPress & key)
{
    if (key == KeyPress('c', ModifierKeys::commandModifier, 0)) {
        int row = getSelectedRow();
        if (row >= 0 && row < (int) entries.size()) {
            SystemClipboard::copyTextToClipboard(entries[(size_t) row].text);
            owner.announce(TRANS("Copied"), true);
        }
        return true;
    }
    if (key.isKeyCode(KeyPress::escapeKey)) {
        owner.setFocusToChat();
        return true;
    }
    return ListBox::keyPressed(key);
}

void AccessibleChatList::paintOverChildren (Graphics& g)
{
    // show sighted keyboard users that the message area has focus
    if (hasKeyboardFocus(true)) {
        g.setColour(Colour::fromFloatRGBA(0.5, 0.9, 1.0, 0.7));
        g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1.0f), 4.0f, 2.0f);
    }
}

void AccessibleChatList::focusGained (FocusChangeType)
{
    if (getSelectedRow() < 0 && getNumRows() > 0) {
        selectRow(getNumRows() - 1); // speaks via selectedRowsChanged
    }
    else if (getSelectedRow() >= 0) {
        // let JAWS finish saying the list name, then read where we are
        ScreenReaderAnnouncer::announceSelectedItem(getNameForRow(getSelectedRow()), false);
    }
    else if (getNumRows() == 0) {
        owner.announce(TRANS("No chat messages"), false);
    }
    repaint();
}

void AccessibleChatList::entriesChanged(bool wasAtEnd)
{
    updateContent();

    int num = getNumRows();
    if (num == 0) {
        deselectAllRows();
    }
    else if (wasAtEnd && !hasKeyboardFocus(true)) {
        // keep the selection on the newest message while the list is not being read,
        // so Control-Y always lands on the latest message.
        // While the user is reading the list we leave their position alone.
        selectRow(num - 1, true, true);
    }
    repaint();
}

//==============================================================================

ChatView::ChatView(SonobusAudioProcessor& proc, AooServerConnectionInfo & connectinfo) : processor(proc), currConnectionInfo(connectinfo)
{
    updateFontSizes();

    setOpaque(true);

    int menubuttw = 36;
    int minitemheight = 36;
    int titleheight = 32;
    int minButtonWidth = 90;
    int tabheight = 30;
#if JUCE_IOS || JUCE_ANDROID
    // make the button heights a bit more for touchscreen purposes
    minitemheight = 44;
    menubuttw = 40;
    titleheight = 34;
    tabheight = 36;
#endif
    int chatsendh = minitemheight + 16;
    
    mTitleLabel = std::make_unique<Label>("title", TRANS("Chat"));
    mTitleLabel->setJustificationType(Justification::centred);
    mTitleLabel->setFont(Font(18, Font::bold));
    mTitleLabel->setColour(Label::textColourId, Colour(0xeeffffff));

    mChatTabs = std::make_unique<SonobusChatTabbedButtonBar>(TabbedButtonBar::Orientation::TabsAtBottom, *this);
    mChatTabs->setMinimumTabScaleFactor(0.2f);
    //mChatTabs->setColour(TabbedButtonBar::frontTextColourId, Colour::fromFloatRGBA(0.4, 0.8, 1.0, 1.0));
    mChatTabs->setColour(TabbedButtonBar::frontOutlineColourId, Colour::fromFloatRGBA(0.5, 0.9, 1.0, 0.7));
    
    mChatTextEditor = std::make_unique<TextEditor>();
    mChatTextEditor->setReadOnly(true);
    mChatTextEditor->setMultiLine(true);
    mChatTextEditor->setScrollbarsShown(true);
    mChatTextEditor->setScrollToShowCursor(false);
    mChatTextEditor->addMouseListener(this, false);
    mChatTextEditor->setTitle(TRANS("Chat Text"));
    // The visual transcript is one big text block that screen readers handle poorly.
    // Keyboard and screen reader users get the per-message list below instead.
    mChatTextEditor->setWantsKeyboardFocus(false);
    mChatTextEditor->setAccessible(false);

    mAccessibleList = std::make_unique<AccessibleChatList>(*this, mAccessibleEntries);

    mChatSendTextEditor = std::make_unique<FocusTextEditor>();
    mChatSendTextEditor->setMultiLine(true);
    mChatSendTextEditor->setScrollbarsShown(true);
    mChatSendTextEditor->setHint(TRANS("Enter message here..."), Colour(0x88bbbbbb));
    mChatSendTextEditor->hintRightInset = 26;   // the send button sits in the bottom right corner
    mChatSendTextEditor->setTitle(TRANS("Message Text"));
    mChatSendTextEditor->onReturnKey = [this]() {
        commitChatMessage();
    };
    mChatSendTextEditor->onFocusGained = [this](FocusChangeType gtype) {
        chatTextGainedFocus(gtype);
    };
    mChatSendTextEditor->onFocusLost = [this]() {
        chatTextLostFocus();
    };


    mChatSendTextEditor->setFont(processor.getChatUseFixedWidthFont() ? mChatEditFixedFont : mChatEditFont);

    mCloseButton = std::make_unique<SonoDrawableButton>("x", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> ximg(Drawable::createFromImageData(BinaryData::x_icon_svg, BinaryData::x_icon_svgSize));
    mCloseButton->setImages(ximg.get());
    mCloseButton->setTitle(TRANS("Close Chat"));
    mCloseButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mCloseButton->onClick = [this]() {
        setVisible(false);
    };

    mSendButton = std::make_unique<SonoDrawableButton>("x", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> simg(Drawable::createFromImageData(BinaryData::send_svg, BinaryData::send_svgSize));
    mSendButton->setImages(simg.get());
    mSendButton->setTitle(TRANS("Send Message"));
    mSendButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mSendButton->setAlpha(0.6f);
    mSendButton->setWantsKeyboardFocus(true);   // Tab reaches it after the message box (Enter in the box sends too)
    mSendButton->onClick = [this]() {
        commitChatMessage();
        mChatSendTextEditor->grabKeyboardFocus();   // ready for the next message
    };

    mMenuButton = std::make_unique<SonoDrawableButton>("menu", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> dotsimg(Drawable::createFromImageData(BinaryData::dots_svg, BinaryData::dots_svgSize));
    mMenuButton->setTitle(TRANS("Chat Menu"));
    mMenuButton->setImages(dotsimg.get());
    mMenuButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mMenuButton->onClick = [this]() {
        showMenu(true);
    };
        
    mChatTabMenuButton = std::make_unique<SonoDrawableButton>("menu", DrawableButton::ButtonStyle::ImageFitted);
    //std::unique_ptr<Drawable> dotsimg(Drawable::createFromImageData(BinaryData::dots_svg, BinaryData::dots_svgSize));
    mChatTabMenuButton->setTitle(TRANS("Chat Menu"));
    mChatTabMenuButton->setImages(dotsimg.get());
    mChatTabMenuButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mChatTabMenuButton->onClick = [this]() {
        showTabMenu(true);
    };

    
    //mChatSendButton = std::make_unique<TextButton>();
    //mChatSendButton->setButtonText(TRANS("Send"));
    //mChatSendButton->onClick = [this]() { commitChatMessage(); };

    mChatTabs->addTab(TRANS("ALL"), Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0), 0);
    
    addAndMakeVisible(mChatTabs.get());
    addAndMakeVisible(mChatTextEditor.get());
    addAndMakeVisible(mAccessibleList.get()); // on top of the transcript, same bounds
    addAndMakeVisible(mChatSendTextEditor.get());
    addAndMakeVisible(mCloseButton.get());
    addAndMakeVisible(mTitleLabel.get());
    addAndMakeVisible(mMenuButton.get());
    addAndMakeVisible(mChatTabMenuButton.get());
    addAndMakeVisible(mSendButton.get());


    titleBox.items.clear();
    titleBox.flexDirection = FlexBox::Direction::row;
    titleBox.items.add(FlexItem(4, 4).withMargin(0).withFlex(0));
    titleBox.items.add(FlexItem(menubuttw, 4, *mCloseButton).withMargin(0).withFlex(0));
    titleBox.items.add(FlexItem(minButtonWidth, 4, *mTitleLabel).withMargin(0).withFlex(1));
    titleBox.items.add(FlexItem(menubuttw, 4, *mMenuButton).withMargin(0).withFlex(0));
    titleBox.items.add(FlexItem(4, 4).withMargin(0).withFlex(0));

    chatTextBox.items.clear();
    chatTextBox.flexDirection = FlexBox::Direction::row;
    chatTextBox.items.add(FlexItem(4, 4).withMargin(0));
    chatTextBox.items.add(FlexItem(minButtonWidth, minitemheight, *mChatTextEditor).withMargin(0).withFlex(1));
    chatTextBox.items.add(FlexItem(4, 4).withMargin(0));

    chatSendBox.items.clear();
    chatSendBox.flexDirection = FlexBox::Direction::row;
    chatSendBox.items.add(FlexItem(4, 4).withMargin(0));
    chatSendBox.items.add(FlexItem(minButtonWidth, minitemheight, *mChatSendTextEditor).withMargin(0).withFlex(1));
    //chatSendBox.items.add(FlexItem(4, 4).withMargin(0));
    //chatSendBox.items.add(FlexItem(minKnobWidth, minitemheight, *mChatSendButton).withMargin(0));
    chatSendBox.items.add(FlexItem(4, 4).withMargin(0));

    chatTabsBox.items.clear();
    chatTabsBox.flexDirection = FlexBox::Direction::row;
    chatTabsBox.items.add(FlexItem(4, 4).withMargin(0));
    chatTabsBox.items.add(FlexItem(minButtonWidth, tabheight, *mChatTabs).withMargin(0).withFlex(1));
    chatTabsBox.items.add(FlexItem(4, 4).withMargin(0));
    chatTabsBox.items.add(FlexItem(menubuttw, tabheight, *mChatTabMenuButton).withMargin(2).withFlex(0));
    chatTabsBox.items.add(FlexItem(2, 4).withMargin(0));

    chatContainerBox.items.clear();
    chatContainerBox.flexDirection = FlexBox::Direction::column;
    chatContainerBox.items.add(FlexItem(minButtonWidth, titleheight, titleBox).withMargin(0).withFlex(0));
    chatContainerBox.items.add(FlexItem(2, 4).withMargin(0));
    chatContainerBox.items.add(FlexItem(minButtonWidth, minitemheight, chatTextBox).withMargin(0).withFlex(1));
    //chatContainerBox.items.add(FlexItem(2, 1).withMargin(0));
    chatContainerBox.items.add(FlexItem(minButtonWidth, tabheight, chatTabsBox).withMargin(0).withFlex(0));
    chatContainerBox.items.add(FlexItem(2, 4).withMargin(0));
    chatContainerBox.items.add(FlexItem(minButtonWidth, chatsendh, chatSendBox).withMargin(0).withFlex(0));
    chatContainerBox.items.add(FlexItem(2, 4).withMargin(0));

    mainBox.items.clear();
    mainBox.flexDirection = FlexBox::Direction::row;
    mainBox.items.add(FlexItem(minButtonWidth, 4, chatContainerBox).withMargin(0).withFlex(1));

    //setFocusContainerType(FocusContainerType::keyboardFocusContainer);

    refreshAllMessages();
    updateTitles();
}

ChatView::~ChatView()
{
}

void ChatView::paint (Graphics& g)
{
    g.fillAll (Colour(0xff272727));
}

void ChatView::resized()
{
    if (mKeyboardVisible) {
        int keybh = 0;
#if JUCE_IOS
        auto * display = Desktop::getInstance().getDisplays().getPrimaryDisplay();
        //int maxheight = display ? display->userArea.getHeight() : 500;
        //int maxwidth = display ? display->userArea.getWidth() : 300;
        keybh = display ? display->keyboardInsets.getBottom() : 0;
        //keybh = maxwidth > 700 ? (maxwidth / 1.8f) : (maxwidth / 1.5f);
        //keybh = jmin(maxheight > 700 ?  350 : 174, keybh);

        if (keybh > 0) {
            keybh -= display ? display->totalArea.getBottom() - getScreenBounds().getBottom() : 0;
        }
        else if (Time::getApproximateMillisecondCounter() < mKeyboardShownStamp + 3000){
            // call resized again shortly for some time until the keyboard height is something
            DBG("Calling delayed resize:" << display->keyboardInsets.getTop() << " " << display->keyboardInsets.getBottom() << " " << display->keyboardInsets.getLeft() << " " <<
                display->keyboardInsets.getRight());
            Timer::callAfterDelay(200, [this]() {
                resized();
            });
        }
#elif JUCE_ANDROID
        auto * display = Desktop::getInstance().getDisplays().getPrimaryDisplay();
        int maxheight = display ? display->userArea.getHeight() : 500;
        int maxwidth = display ? display->userArea.getWidth() : 300;
        //keybh = display ? display->keyboardInsets.getBottom() : 0;
        keybh = maxwidth > 700 ? (maxheight * 0.35f) : (maxheight * 0.45f);
        //keybh = jmin(maxheight > 700 ?  400 : 190, keybh);
        DBG("Width: " << maxwidth << " height: " << maxheight << " keybh : " << keybh);
#endif
        mainBox.performLayout(getLocalBounds().withTrimmedBottom(keybh).reduced(2));
    }
    else {
        mainBox.performLayout(getLocalBounds().reduced(2));
    }
    

    int bh = 24;
    int bw = 24;
    auto edbounds = mChatSendTextEditor->getBounds();
    mSendButton->setBounds(edbounds.getRight() - bw - 2, edbounds.getBottom() - bh - 2, bw, bh);

    mAccessibleList->setBounds(mChatTextEditor->getBounds());

    fitTitle();
    updateTabTips();
    
}

void ChatView::chatTextGainedFocus(FocusChangeType ctype)
{
#if JUCE_IOS || JUCE_ANDROID
    mKeyboardVisible = true;
    mKeyboardShownStamp = Time::getApproximateMillisecondCounter();
    resized();
#endif
}

void ChatView::chatTextLostFocus()
{
#if JUCE_IOS || JUCE_ANDROID
    mKeyboardVisible = false;
    resized();
#endif
}


void ChatView::setUseFixedWidthFont(bool flag) {
    processor.setChatUseFixedWidthFont(flag);
    mChatSendTextEditor->setFont(flag ? mChatEditFixedFont : mChatEditFont);
}

void ChatView::updateFontSizes()
{
    auto offset = processor.getChatFontSizeOffset();

    mChatNameFont = Font((13 + offset) * SonoLookAndFeel::getFontScale());
    mChatMesgFont = Font((16 + offset) * SonoLookAndFeel::getFontScale());
    mChatRosterFont = Font((15 + offset) * SonoLookAndFeel::getFontScale());
    mChatMesgFixedFont = Font(Font::getDefaultMonospacedFontName(), 15+offset, Font::plain);
    mChatEditFont = Font((14 + offset) * SonoLookAndFeel::getFontScale());
    mChatEditFixedFont = Font(Font::getDefaultMonospacedFontName(), 15+offset, Font::plain);
    mChatSpacerFont = Font(6+offset);

    if (mChatSendTextEditor) {
        mChatSendTextEditor->setFont(processor.getChatUseFixedWidthFont() ? mChatEditFixedFont : mChatEditFont);
    }

}


void ChatView::setFocusToChat()
{
    mChatSendTextEditor->grabKeyboardFocus();
}


void ChatView::setFocusToMessageDisplay()
{
    int num = mAccessibleList->getNumRows();
    if (num > 0) {
        mAccessibleList->selectRow(num - 1);
    }
    mAccessibleList->grabKeyboardFocus();
}

void ChatView::announce(const String & text, bool interrupt)
{
    ScreenReaderAnnouncer::announce(this, text, interrupt);
}

void ChatView::setAnnounceMessages(bool flag)
{
    processor.setChatAnnounceMessages(flag);
}

bool ChatView::getAnnounceMessages() const
{
    return processor.getChatAnnounceMessages();
}

String ChatView::formatTimeForSpeech() const
{
    return Time::getCurrentTime().toString(false, true, false);
}

void ChatView::readRecentMessage(int nth)
{
    int num = (int) mAccessibleEntries.size();
    if (num == 0) {
        announce(TRANS("No chat messages"), true);
        return;
    }
    if (nth < 1 || nth > num) {
        announce(TRANS("No message") + " " + String(nth), true);
        return;
    }
    announce(mAccessibleEntries[(size_t)(num - nth)].text, true);
}

void ChatView::announceNewChatMessages(int index, int count)
{
    if (!processor.getChatAnnounceMessages()) return;

    auto & allChatEvents = processor.getAllChatEvents();
    auto ourName = currConnectionInfo.userName;

    for (int i=index; i < index+count && i < allChatEvents.size(); ++i) {
        auto & event = allChatEvents.getReference(i);

        if (event.type == SBChatEvent::SelfType) continue;

        String text;
        if (event.type == SBChatEvent::SystemType) {
            text = event.message;
        }
        else if (event.targets.isNotEmpty()) {
            auto targetnames = StringArray::fromTokens(event.targets, "|", "");
            if (!targetnames.contains(ourName)) continue; // not for us
            text = TRANS("Private from") + " " + event.from + ": " + event.message;
        }
        else {
            text = event.from + ": " + event.message;
        }

        announce(text, false);
    }
}

void ChatView::updateTitles()
{
    int selindex = mChatTabs->getCurrentTabIndex();
    auto name = selindex >= 0 ? mChatTabs->getTabNames().getReference(selindex) : "";
    bool enabled = selindex > 0 ? processor.isRemotePeerUserInGroup(name) : true;

    String mesg;
    
    mChatSendTextEditor->setEnabled(enabled);
    if (enabled) {
        mesg = TRANS("Enter message here...") + String(" -> ") + name + "\n" + TRANS("*bold*   _italic_   __underline__");
    }
    else {
        mesg = name + TRANS(" is not connected");
        mChatSendTextEditor->clear();
    }
    mChatSendTextEditor->setHint(mesg, Colour(0x88bbbbbb));
    mChatSendTextEditor->repaint();
    mTitleName = name;
    mFullTitle = TRANS("Chat") + String(" : ") + name;
    fitTitle();
}

// The title is one line. When "Chat : <name>" does not fit, the name alone shows and the full title is in the hover.
void ChatView::fitTitle()
{
    if (mTitleLabel == nullptr) return;
    String shown = mFullTitle;
    if (mTitleLabel->getWidth() > 0 && SbTextFit::labelWidth(*mTitleLabel, mFullTitle) > mTitleLabel->getWidth()
        && mTitleName.isNotEmpty())
        shown = mTitleName;
    mTitleLabel->setText(shown, dontSendNotification);
    SbTextFit::tooltipIfCut(*mTitleLabel, mFullTitle, SbTextFit::labelWidth(*mTitleLabel, mFullTitle));
}

void ChatView::updateTabTips()
{
    if (mChatTabs == nullptr) return;
    // Tab captions draw at half the depth of their text area
    const Font tabFont (jmin((float) mChatTabs->getHeight() - 2.0f, 32.0f) * 0.5f * SonoLookAndFeel::getFontScale());
    for (int i = 0; i < mChatTabs->getNumTabs(); ++i) {
        if (auto * tb = mChatTabs->getTabButton(i)) {
            const String name = tb->getButtonText().trim();
            const int room = tb->getTextArea().getWidth() - 2;
            tb->setTooltip(SbTextFit::textWidth(tabFont, name) > room ? name : String());
        }
    }
}


void ChatView::chatTabChanged (int newCurrentTabIndex)
{
    if (newCurrentTabIndex >= 0) {
        setMesgUnreadForTab(newCurrentTabIndex, false);
    }

    updateTitles();
    refreshAllMessages();
}

void ChatView::chatTabRightClicked (int tabindex)
{
    if (tabindex == 0) return;
    
    Array<GenericItemChooserItem> citems;
    auto name = tabindex >= 0 ? mChatTabs->getTabNames().getReference(tabindex) : "";
    auto mesg = TRANS("Delete Chat with: ") + name;
    citems.add(GenericItemChooserItem(mesg));

    Component* dw = mChatTabs->findParentComponentOfClass<AudioProcessorEditor>();
    if (!dw) dw = mChatTabs->findParentComponentOfClass<Component>();
    Rectangle<int> bounds =  dw->getLocalArea(nullptr, mChatTabs->getTabButton(tabindex)->getScreenBounds());

    auto callback = [this, tabindex](GenericItemChooser* chooser,int index) mutable {
        if (index == 0)
            deletePrivateChatTab(tabindex);
    };

    GenericItemChooser::launchPopupChooser(citems, bounds, dw, callback, -1, dw ? dw->getHeight()-30 : 0);
}


void ChatView::updatePrivateChatMap()
{
    mPrivateChatMap.clear();
    
    auto names = mChatTabs->getTabNames();
    
    for (int i=1; i < names.size(); ++i) {
        mPrivateChatMap.insert(PrivateChatMap::value_type(names[i], i));
    }
}


void ChatView::showTabMenu(bool show)
{
    Array<GenericItemChooserItem> items;

    items.add(GenericItemChooserItem(TRANS("Delete Selected Tab"), {}, nullptr, false, mChatTabs->getCurrentTabIndex() == 0));

    items.add(GenericItemChooserItem(TRANS("Private Chat with:"), {}, nullptr, true, true));

    // The hub's bookkeeping peer carries no user, so never offer it as a private-chat target. Resolve the chosen name
    // from this captured list, not by live peer index, so the menu can't desync if the peer list changes while it is
    // open.
    StringArray peernames;
    for (int i=0; i < processor.getNumberRemotePeers(); ++i) {
        auto username = processor.getRemotePeerUserName(i);
        if (processor.isHubPeer(username)) continue;
        peernames.add(username);
    }
    for (auto & username : peernames) {
        items.add(GenericItemChooserItem(username, {}, nullptr, false, false));
    }

    Component* dw = mChatTabMenuButton->findParentComponentOfClass<AudioProcessorEditor>();
    if (!dw) dw = mChatTabMenuButton->findParentComponentOfClass<Component>();
    Rectangle<int> bounds =  dw->getLocalArea(nullptr, mChatTabMenuButton->getScreenBounds());

    SafePointer<ChatView> safeThis(this);

    auto callback = [safeThis,dw,bounds,peernames](GenericItemChooser* chooser,int index) mutable {
        if (!safeThis) return;

        if (index == 0) {
            // delete selected
            Array<GenericItemChooserItem> citems;
            auto mesg = TRANS("Confirm Delete Chat with: ") + safeThis->mChatTabs->getCurrentTabName();
            citems.add(GenericItemChooserItem(mesg));

            auto callback = [safeThis](GenericItemChooser* chooser,int index) mutable {
                if (!safeThis) return;

                safeThis->deletePrivateChatTab(safeThis->mChatTabs->getCurrentTabIndex());
            };

            GenericItemChooser::launchPopupChooser(citems, bounds, dw, callback, -1, dw ? dw->getHeight()-30 : 0);
        } else if (index >= 1) {
            int adjindex = index - 2;
            if (adjindex < 0 || adjindex >= peernames.size()) return;

            auto name = peernames[adjindex];
            auto found = safeThis->mPrivateChatMap.find(name);
            if (found != safeThis->mPrivateChatMap.end()) {
                safeThis->mChatTabs->setCurrentTabIndex(found->second);
            } else {
                safeThis->appendPrivateChatTab(name, true);
            }
        }
    };

    GenericItemChooser::launchPopupChooser(items, bounds, dw, callback, -1, dw ? dw->getHeight()-30 : 0);
}



void ChatView::mouseDown (const MouseEvent& event)
{

}


bool ChatView::findUrlAtPos(Point<int> pos, String & retstr)
{
    // check for URL at this position
    auto index = mChatTextEditor->getTextIndexAt(pos.x, pos.y);
    DBG("Looking for URL at: index " << index);

    auto foundnext = mUrlRanges.upper_bound(Range<int>(index,index));

    if (!mUrlRanges.empty() && foundnext != mUrlRanges.begin()) {
        // check the one prior
        --foundnext;

        if (foundnext->first.contains(index)) {
            retstr = foundnext->second;
            return true;
        }
    }
    return false;
}


void ChatView::mouseUp (const MouseEvent& event)
{
    if (event.eventComponent == mChatTextEditor.get()) {
        if (event.getDistanceFromDragStart() < 4) {
            auto pos = event.getPosition();

            // check for URL at this position
            String urlstr;
            if (findUrlAtPos(pos, urlstr)) {
                URL url(urlstr);
                if (url.isWellFormed()) {
                    url.launchInDefaultBrowser();
                }
            }
        }
    }
}

void ChatView::mouseMove (const MouseEvent& event)
{
    if (event.eventComponent == mChatTextEditor.get()) {
        auto nowtimems = Time::getApproximateMillisecondCounter();
        if (nowtimems > mLastUrlCheckStampMs + 200) {
            auto pos = event.getPosition();
            String urlstr;

            auto over = findUrlAtPos(pos, urlstr);
            if (over != mOverUrl) {
                // set cursor
                if (over) {
                    mChatTextEditor->setMouseCursor(mHandCursor);
                } else {
                    mChatTextEditor->setMouseCursor(mTextCursor);
                }
                mOverUrl = over;
            }

            mLastUrlCheckStampMs = nowtimems;
        }

    }
}

void ChatView::mouseDrag (const MouseEvent& event)
{

}


void ChatView::addNewChatMessage(const SBChatEvent & mesg, bool refresh)
{
    if (processor.sbChatSyncToStage()) showStageChat();
    SBChatEvent ev(mesg);
    ev.stage = processor.sbChatStageKey();
    processor.getAllChatEvents().add(ev);

    if (refresh) {
        refreshMessages();
    }
}

void ChatView::addNewChatMessages(const Array<SBChatEvent> & mesgs, bool refresh)
{
    if (processor.sbChatSyncToStage()) showStageChat();
    const String stage = processor.sbChatStageKey();
    for (auto ev : mesgs) { ev.stage = stage; processor.getAllChatEvents().add(ev); }

    if (refresh) {
        refreshMessages();
    }
}

void ChatView::checkStage()
{
    if (processor.sbChatSyncToStage()) showStageChat();
}

void ChatView::showStageChat()
{
    resetView();
    refreshAllMessages();
    mLastChatViewStamp = mLastChatUserMessageStamp;   // lines brought back are not news
}

void ChatView::refreshMessages()
{
    if (processor.sbChatSyncToStage()) { showStageChat(); return; }
    // only new ones since last refresh
    int count = jmin(processor.getAllChatEvents().size(), jmax(0, processor.getAllChatEvents().size() - lastShownCount));

    if (count > 0) {
        int start = processor.getAllChatEvents().size() - count;
        processNewChatMessages(start, count);

        // Speak new messages through the screen reader, without moving keyboard focus,
        // so the user can keep typing or keep reading the message list.
        announceNewChatMessages(start, count);
    }
}

void ChatView::refreshAllMessages()
{
    if (processor.sbChatSyncToStage()) { showStageChat(); return; }
    // re-render all messages
    lastShownCount = 0;
    mLastChatMessageStamp = 0;
    mLastChatViewStamp = 0;
    mLastShownEventSec = 0;

    mChatTextEditor->clear();
    mAccessibleEntries.clear();
    processNewChatMessages(0, processor.getAllChatEvents().size());
}

struct FontSizeItemData : public GenericItemChooserItem::UserData
{
public:
    FontSizeItemData(const FontSizeItemData & other) : offset(other.offset) {}
    FontSizeItemData(int offs) : offset(offs) {}

    int offset;
};

void ChatView::showMenu(bool show)
{
    Array<GenericItemChooserItem> items;

    items.add(GenericItemChooserItem(TRANS("Save Chat..."), {}, nullptr, false));
    items.add(GenericItemChooserItem(TRANS("Clear Chat"), {}, nullptr, false));

    if (processor.getChatUseFixedWidthFont()) {
        items.add(GenericItemChooserItem(TRANS("Use Variable Width Font"), {}, nullptr, true));
    } else {
        items.add(GenericItemChooserItem(TRANS("Use Fixed Width Font"), {}, nullptr, true));
    }
    items.add(GenericItemChooserItem(TRANS("Font Size..."), {}, nullptr, false));
    if (processor.getChatAnnounceMessages()) {
        items.add(GenericItemChooserItem(TRANS("Turn Off Screen Reader Announcements"), {}, nullptr, false));
    } else {
        items.add(GenericItemChooserItem(TRANS("Turn On Screen Reader Announcements"), {}, nullptr, false));
    }

    Component* dw = mMenuButton->findParentComponentOfClass<AudioProcessorEditor>();
    if (!dw) dw = mMenuButton->findParentComponentOfClass<Component>();
    Rectangle<int> bounds =  dw->getLocalArea(nullptr, mMenuButton->getScreenBounds());

    SafePointer<ChatView> safeThis(this);

    auto callback = [safeThis,dw,bounds](GenericItemChooser* chooser,int index) mutable {
        if (!safeThis) return;

        if (index == 0) {
            // save
            safeThis->showSaveChat();
        } else if (index == 1) {

            Array<GenericItemChooserItem> citems;
            citems.add(GenericItemChooserItem(TRANS("Confirm Clear Chat")));

            auto callback = [safeThis](GenericItemChooser* chooser,int index) mutable {
                if (!safeThis) return;

                safeThis->clearAll();
            };

            GenericItemChooser::launchPopupChooser(citems, bounds, dw, callback, -1, dw ? dw->getHeight()-30 : 0);
        }
        else if (index == 2) {
            // fixed/variable width
            safeThis->setUseFixedWidthFont(!safeThis->processor.getChatUseFixedWidthFont());
            safeThis->refreshAllMessages();
        } else if (index == 3) {
            // font size popup
            Array<GenericItemChooserItem> citems;
            citems.add(GenericItemChooserItem(TRANS("Tiny"), {}, std::make_shared<FontSizeItemData>(-3)));
            citems.add(GenericItemChooserItem(TRANS("Small"), {}, std::make_shared<FontSizeItemData>(-1)));
            citems.add(GenericItemChooserItem(TRANS("Normal"), {}, std::make_shared<FontSizeItemData>(0)));
            citems.add(GenericItemChooserItem(TRANS("Large"), {}, std::make_shared<FontSizeItemData>(2)));
            citems.add(GenericItemChooserItem(TRANS("Huge"), {}, std::make_shared<FontSizeItemData>(4)));

            int selindex = safeThis->processor.getChatFontSizeOffset() + 2;

            auto callback = [safeThis](GenericItemChooser* chooser,int index) mutable {
                if (!safeThis) return;
                auto & selitem = chooser->getItems().getReference(index);
                int offset = 0;
                auto dclitem = std::dynamic_pointer_cast<FontSizeItemData>(selitem.userdata);
                if (dclitem) {
                    offset = dclitem->offset;
                }
                safeThis->processor.setChatFontSizeOffset(offset);
                safeThis->updateFontSizes();
                safeThis->refreshAllMessages();
            };

            //Rectangle<int> bounds =  dw->getLocalArea(nullptr, chooser->getScreenBounds());

            GenericItemChooser::launchPopupChooser(citems, bounds, dw, callback, selindex, dw ? dw->getHeight()-30 : 0, true);
        }
        else if (index == 4) {
            bool newval = !safeThis->processor.getChatAnnounceMessages();
            safeThis->processor.setChatAnnounceMessages(newval);
            safeThis->announce(newval ? TRANS("Chat announcements on") : TRANS("Chat announcements off"), true);
        }
    };

    GenericItemChooser::launchPopupChooser(items, bounds, dw, callback, -1, dw ? dw->getHeight()-30 : 0);
}

void ChatView::clearAll()
{
    processor.getAllChatEvents().clearQuick();
    mAccessibleEntries.clear();
    mAccessibleList->entriesChanged(true);
    resetView();
}

void ChatView::resetView()
{
    mChatTextEditor->clear();
    mLastShownEventSec = 0;
    mLastChatMessageStamp = 0;
    mLastChatViewStamp = 0;
    mLastChatUserMessageStamp = 0;
    mLastChatEventFrom.clear();
    lastShownCount = 0;
    mLastGlobalViewEventIndex = 0;
    mLastPrivateChatViewEventIndex.clear();
    
    mChatTabs->setCurrentTabIndex(0);
    for (int i = mChatTabs->getNumTabs() - 1; i > 0; --i) {
        mChatTabs->removeTab(i);
    }
    
    mUrlRanges.clear();
}


void ChatView::showSaveChat()
{
    SafePointer<ChatView> safeThis (this);

    File recdir; // = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("SonoBus Setups");

    // TODO - on iOS we need to give it a name first
//#if (JUCE_IOS || JUCE_ANDROID)
    String filename = String("SonoBusChat_") + Time::getCurrentTime().formatted("%Y-%m-%d_%H.%M.%S");
    recdir = File::getSpecialLocation(File::userDocumentsDirectory).getNonexistentChildFile (filename, ".txt");
//#endif

    mFileChooser.reset(new FileChooser(TRANS("Choose a location and name to store the setup"),
                                       recdir,
                                       "*.txt",
                                       true, false, getTopLevelComponent()));



    mFileChooser->launchAsync (FileBrowserComponent::saveMode | FileBrowserComponent::doNotClearFileNameOnRootChange,
                               [safeThis] (const FileChooser& chooser) mutable
                               {
        auto results = chooser.getURLResults();
        if (safeThis != nullptr && results.size() > 0)
        {
            auto url = results.getReference (0);

            DBG("Chose file to save chat: " <<  url.toString(false));

            if (url.isLocalFile()) {
                File lfile = url.getLocalFile();

                lfile.replaceWithText(safeThis->mChatTextEditor->getText());
            }
        }

        if (safeThis) {
            safeThis->mFileChooser.reset();
        }

    }, nullptr);

}



bool ChatView::keyPressed (const KeyPress & key)
{
    DBG("Chat: Got key: " << key.getTextCharacter() << "  isdown: " << (key.isCurrentlyDown() ? 1 : 0) << " keycode: " << key.getKeyCode() << " pcode: " << (int)'p');

    if (mChatSendTextEditor->hasKeyboardFocus(true)) {
        if (key.isKeyCode(KeyPress::returnKey) && (ModifierKeys::currentModifiers.isCtrlDown() || ModifierKeys::currentModifiers.isShiftDown())) {
            // insert line break
            mChatSendTextEditor->insertTextAtCaret("\n");
            return true;
        }
    }
    return false;
}

Colour ChatView::getOrGenerateUserColor(const String & nameAsShown)
{
    const String name = processor.getJoinNameForShown(nameAsShown);   // a player keeps one colour through a rename
    static const uint32 kStagePalette[] = { 0xff7ee08a, 0xffb49cf0, 0xfff0a04b, 0xffe3c141, 0xff6fb7ff,
                                            0xffc9d46a, 0xff8fa0ff, 0xffd9c39a, 0xfff4b183, 0xff8ee3ef };
    const int hubIdx = processor.getHubColorIndex(name);   // the hub's choice: the same colour on every screen
    if (hubIdx >= 0) return Colour (kStagePalette[hubIdx % 10]);
    // One colour per player from a palette that suits the dark theme. A name starts at the colour its spelling points
    // to (so it is mostly the same on every screen) and takes the next free one when another player has it here.
    auto found = mChatUserColors.find(name);
    if (found != mChatUserColors.end()) return found->second;
    static const uint32 kPalette[] = { 0xff7ee08a, 0xffb49cf0, 0xfff0a04b, 0xffe3c141, 0xff6fb7ff,
                                       0xffc9d46a, 0xff8fa0ff, 0xffd9c39a, 0xfff4b183, 0xff8ee3ef };
    const int n = (int) (sizeof (kPalette) / sizeof (kPalette[0]));
    uint32 h = 2166136261u;
    for (auto p = name.toRawUTF8(); *p != 0; ++p) { h ^= (uint8) *p; h *= 16777619u; }
    const int start = (int) (h % (uint32) n);
    Colour usecolor (kPalette[start]);
    for (int k = 0; k < n; ++k) {
        const Colour c (kPalette[(start + k) % n]);
        bool taken = false;
        for (auto & kv : mChatUserColors) if (kv.second == c) { taken = true; break; }
        if (! taken) { usecolor = c; break; }
    }
    mChatUserColors[name] = usecolor;
    return usecolor;
}

void ChatView::setMesgUnreadForTab(int index, bool flag)
{
    if (auto button = mChatTabs->getTabButton(index)) {
        // the unread icon can't be seen by everyone, so the tab's spoken name says it
        button->setTitle(flag ? button->getButtonText() + ", " + TRANS("unread messages") : String());
        if (flag && button->getExtraComponent() == nullptr) {
            std::unique_ptr<Drawable> unreadimg(Drawable::createFromImageData(BinaryData::mesgunread_svg, BinaryData::mesgunread_svgSize));
            auto imgb = std::make_unique<SonoDrawableButton>("", SonoDrawableButton::ImageFitted);
            imgb->setSize(20, 20);
            imgb->setImages(unreadimg.get());
            imgb->setInterceptsMouseClicks(false, false);
            imgb->setAccessible(false);   // the tab says "unread" in its name instead
            button->setExtraComponent(imgb.release(), TabBarButton::ExtraComponentPlacement::afterText);
        }
        else if (!flag && button->getExtraComponent() != nullptr) {
            button->setExtraComponent(nullptr, TabBarButton::ExtraComponentPlacement::afterText);
        }
    }
}

void ChatView::setMesgUnreadForTab(const String & name, bool flag)
{
    auto found = mPrivateChatMap.find(name);
    if (found != mPrivateChatMap.end()) {
        setMesgUnreadForTab(found->second, flag);
    }
}



void ChatView::appendPrivateChatTab(const String & name, bool setcurrent)
{
    auto usecolor = getOrGenerateUserColor(name);
    mChatTabs->addTab(name, Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0), mChatTabs->getNumTabs());
    if (auto button = mChatTabs->getTabButton(mChatTabs->getNumTabs()-1)) {
        button->setColour(TabbedButtonBar::tabTextColourId, usecolor);
        button->setColour(TabbedButtonBar::frontTextColourId, usecolor);
    }
    
    updatePrivateChatMap();
    if (setcurrent) {
        mChatTabs->setCurrentTabIndex(mChatTabs->getNumTabs()-1);
    }
    updateTabTips();
}

// Chat goes by the name the stage was joined with, also after a change of the shown name
String ChatView::ourChatName() const
{
    return processor.isConnectedToServer() ? processor.getCurrentUsername() : currConnectionInfo.userName;
}

void ChatView::deletePrivateChatTab(int index)
{
    if (index > 0 && index < mChatTabs->getNumTabs()) {
        auto othername = mChatTabs->getTabNames().getReference(index);
        auto ourname = ourChatName();
        mChatTabs->removeTab(index);
        
        // also remove all private events to/from them
        auto & allChatEvents = processor.getAllChatEvents();
        
        for (int i=allChatEvents.size()-1; i >= 0; --i) {
            auto & event = allChatEvents.getReference(i);
            if (event.targets.isNotEmpty()) {
                // jlc
                auto targetnames = StringArray::fromTokens(event.targets, "|", "");
                if ((event.from == othername && targetnames.contains(ourname))
                    || (event.from == ourname && event.targets == othername)) // delete if ONLY to them
                {
                    allChatEvents.remove(i);
                    continue;
                }
            }
        }

        updatePrivateChatMap();

        mChatTabs->setCurrentTabIndex(0);
    }
}


void ChatView::processNewChatMessages(int index, int count)
{
    if (index < 0) return;

    // for now just add their text to the big texteditor showing all chats
    const Colour selfNameColour(0xaaeeeeff);
    const Colour selfBgColour(0x88203a38);   // Teal-tinted
    const Colour otherNameColour(0xaaffffaa);
    const Colour selfTextColour(0xffeeeeee);
    const Colour otherTextColour(0xffffffaa);
    const Colour sysTextColour(0xff9a9a9a);       // joins, leaves, the stage roster: dim, out of the way
    const Colour sysAlertColour(0xffe3c141);      // a failed join or leave
    const Colour adminColour(0xff3fb8af);         // the stage admin (messages from the hub)
    const Colour urlTextColour(0xff44aaff);
    const Colour welcomeHeadColour(0xff3fb8af);

    mChatTextEditor->moveCaretToEnd();

    const bool listWasAtEnd = mAccessibleList->getSelectedRow() < 0
                              || mAccessibleList->getSelectedRow() >= (int) mAccessibleEntries.size() - 1;

    double nowtime = Time::getMillisecondCounterHiRes() * 1e-3;
    bool gotuser = false;
    Array<Range<int> >  urlranges;

    // calculate if we should auto-scroll
    auto startCaretInd = mChatTextEditor->getCaretPosition();
    auto botind =  getWidth() > 0 ? mChatTextEditor->getTextIndexAt(mChatTextEditor->getLocalBounds().getRight(), mChatTextEditor->getLocalBounds().getBottom()) : 0;
    bool doscroll = abs(botind - startCaretInd) < 10;
    //DBG("index: " << startCaretInd << "  botind: " << botind  << "  locbounds: " << mChatTextEditor->getLocalBounds().toString() << "  doscroll: " << (int)doscroll);

    bool fixedwidth = processor.getChatUseFixedWidthFont();

    mChatTextEditor->setScrollToShowCursor(doscroll);

    
    auto & allChatEvents = processor.getAllChatEvents();
    auto privateChat = mChatTabs->getCurrentTabIndex() > 0;
    auto privateUser = privateChat ? mChatTabs->getCurrentTabName() : "";
    auto ourName = ourChatName();
    
    for (int i=index; i < index+count && i < allChatEvents.size(); ++i) {
        auto & event = allChatEvents.getReference(i);

        if (event.targets.isNotEmpty()) {
            // targeted message
            auto targetnames = StringArray::fromTokens(event.targets, "|", "");

            // append a private tab for them if necessary
            if (targetnames.contains(ourName) && event.from != ourName && mPrivateChatMap.find(event.from) == mPrivateChatMap.end()) {
                appendPrivateChatTab(event.from, false);
            }

            if (privateChat) {

                if (event.type == SBChatEvent::SelfType && !targetnames.contains(privateUser)) {
                    continue;
                } else if  (event.type == SBChatEvent::UserType && event.from != privateUser) {
                    // but mark unread on the chat tab from this person
                    auto lastindex = mLastPrivateChatViewEventIndex.find(event.from);
                    if (lastindex == mLastPrivateChatViewEventIndex.end() || i > lastindex->second) {
                        setMesgUnreadForTab(event.from, true);
                    }
                    
                    mLastChatUserMessageStamp = nowtime;

                    continue; // skip it
                }
                // TODO mark that it might be sent to others as well
                
                mLastPrivateChatViewEventIndex[event.from] = i;
            }
            else {
                // we are showing global, so skip any targeted things
                
                if (event.type == SBChatEvent::UserType) {
                    // but mark unread on the chat tab from this person
                    auto lastindex = mLastPrivateChatViewEventIndex.find(event.from);
                    if (lastindex == mLastPrivateChatViewEventIndex.end() || i > lastindex->second) {
                        setMesgUnreadForTab(event.from, true);
                    }
                    mLastChatUserMessageStamp = nowtime;
                }
                
                continue;
            }
        }
        else {
            // untargeted message (global, etc)
            if (event.type == SBChatEvent::UserType && privateChat) {
                // but mark unread on the chat tab for ALL
                if (i > mLastGlobalViewEventIndex) {
                    setMesgUnreadForTab(0, true);
                }
                mLastChatUserMessageStamp = nowtime;

                continue; // skip it
            }

            if (event.type == SBChatEvent::SelfType && privateChat) continue; // skip it

            if (!privateChat) {
                mLastGlobalViewEventIndex = i;
            }
        }

        // Each line carries its own time, so lines brought back show when they were written.
        const double evsec = event.stamp.toMilliseconds() * 1e-3;
        bool showtime = nowtime > mLastChatMessageStamp + 60.0 || nowtime > mLastChatShowTimeStamp + 60.0 || evsec > mLastShownEventSec + 60.0;
        
        Colour usecolor;

        if (event.type == SBChatEvent::SelfType) {
            usecolor = getOrGenerateUserColor(ourName);   // our own lines in our own colour, as the others see them
            doscroll = true;
            mChatTextEditor->setScrollToShowCursor(doscroll);
        }
        else if (event.type == SBChatEvent::SystemType) {
            usecolor = sysTextColour;
        }
        else if (event.from == "Hub") {
            usecolor = adminColour;
            gotuser = true;
        }
        else {
            usecolor = getOrGenerateUserColor(event.from);
            gotuser = true;
        }

        Colour namecolor = usecolor;   // a player's name and text share their colour

        mChatTextEditor->setFont(mChatSpacerFont);
        mChatTextEditor->insertTextAtCaret("\n");

        //mChatTextEditor->moveCaretDown(false);
        //mChatTextEditor->moveCaretToStartOfLine(false);

        if (event.type == SBChatEvent::SystemType) {
            if (event.tags == "roster") {
                // "Players on Stage as of <time> :", then one name per line in the player's chat colour
                mChatTextEditor->setFont(mChatRosterFont);
                mChatTextEditor->setColour(TextEditor::textColourId, sysTextColour);
                mChatTextEditor->insertTextAtCaret(TRANS("Players on Stage as of") + " " + event.stamp.toString(false, true, false) + " :\n");
                StringArray names = StringArray::fromLines(event.message);
                for (auto & name : names) {
                    if (name.isEmpty()) continue;
                    mChatTextEditor->insertTextAtCaret("\n");
                    mChatTextEditor->setColour(TextEditor::textColourId, getOrGenerateUserColor(name));
                    mChatTextEditor->insertTextAtCaret(processor.getShownNameForUser(name));   // the name they have now
                }
            }
            else {
                // One dim line: the player's name in their colour, what happened, the time
                const bool failed = event.message.startsWith(TRANS("Failed"));
                mChatTextEditor->setFont(mChatNameFont);
                String rest = event.message;
                const bool rename = event.tags == "rename";   // "<old> is now <new>": all in that player's colour
                if (rename) {
                    // its sender is the name the player joined with, so the colour is the player's; the old name in bold
                    const int at = rest.indexOf(" " + TRANS("is now") + " ");
                    mChatTextEditor->setColour(TextEditor::textColourId, getOrGenerateUserColor(event.from));
                    mChatTextEditor->setFont(mChatNameFont.boldened());
                    mChatTextEditor->insertTextAtCaret(at > 0 ? rest.substring(0, at) : String());
                    mChatTextEditor->setFont(mChatNameFont);
                    if (at > 0) rest = rest.substring(at);
                }
                else if (event.from.isNotEmpty() && rest.startsWith(event.from)) {
                    mChatTextEditor->setColour(TextEditor::textColourId, getOrGenerateUserColor(event.from));
                    mChatTextEditor->setFont(mChatNameFont.boldened());
                    mChatTextEditor->insertTextAtCaret(processor.getShownNameForUser(event.from));   // as the player is called now
                    mChatTextEditor->setFont(mChatNameFont);
                    rest = " " + rest.substring(event.from.length()).trimCharactersAtStart(" -");
                }
                mChatTextEditor->setColour(TextEditor::textColourId, failed ? sysAlertColour
                                                                    : rename ? getOrGenerateUserColor(event.from) : sysTextColour);
                mChatTextEditor->insertTextAtCaret(rest);
                mChatTextEditor->setColour(TextEditor::textColourId, sysTextColour);
                mChatTextEditor->insertTextAtCaret(String(CharPointer_UTF8("   \xc2\xb7   ")) + event.stamp.toString(false, true, false));
            }
            mLastChatShowTimeStamp = nowtime;
            mLastShownEventSec = evsec;
            mLastChatEventFrom = String();   // after a notice the next message names its sender again

            mChatTextEditor->insertTextAtCaret("\n");

            mAccessibleEntries.push_back({ event.message + ", " + formatTimeForSpeech(), {} });
        }
        else {
            // The stage's welcome message from the hub: a heading with the stage name, then the text as written.
            const bool welcome = event.type == SBChatEvent::UserType && event.from == "Hub" && event.tags == "welcome";
            if (welcome) {
                usecolor = selfTextColour;
                mChatTextEditor->setColour(TextEditor::textColourId, welcomeHeadColour);
                mChatTextEditor->setFont(mChatMesgFont.withHeight(mChatMesgFont.getHeight() * 1.15f).boldened());
                mChatTextEditor->insertTextAtCaret(event.group.isNotEmpty() ? TRANS("Welcome to") + " " + event.group : TRANS("Welcome"));
                mChatTextEditor->insertTextAtCaret("\n");
                mLastChatShowTimeStamp = nowtime;
                mLastShownEventSec = evsec;
            }
            else if (event.from != mLastChatEventFrom || showtime) {
                mChatTextEditor->setColour(TextEditor::textColourId, namecolor);
                mChatTextEditor->setFont(mChatNameFont.boldened());
                mChatTextEditor->insertTextAtCaret(event.from == "Hub" ? TRANS("Stage Admin (host)") : processor.getShownNameForUser(event.from));
                mChatTextEditor->setFont(mChatNameFont);

                mChatTextEditor->insertTextAtCaret("      ");
                mChatTextEditor->insertTextAtCaret(event.stamp.toString(false, true, false));

                mChatTextEditor->insertTextAtCaret("\n");
                mLastChatShowTimeStamp = nowtime;
                mLastShownEventSec = evsec;
            }

            mChatTextEditor->setColour(TextEditor::textColourId, usecolor);
            const Font mesgFont = fixedwidth ? mChatMesgFixedFont : mChatMesgFont;
            mChatTextEditor->setFont(mesgFont);

            if (parseStringForUrl(event.message, urlranges)) {
                // found URLS, write them out in blue
                String mesg = event.message;
                int pos = 0;
                for (auto & rng : urlranges) {
                    int urlstart = rng.getStart();
                    int urllen = rng.getLength();

                    // write the text before the next url
                    insertMarkedText(event.message.substring(pos, urlstart), mesgFont);

                    // write the URL
                    auto urlstr = event.message.substring(urlstart, urlstart+urllen);
                    auto posInChat = mChatTextEditor->getCaretPosition();
                    mChatTextEditor->setColour(TextEditor::textColourId, urlTextColour);
                    mChatTextEditor->setFont(mesgFont);
                    mChatTextEditor->insertTextAtCaret(urlstr);
                    mChatTextEditor->setColour(TextEditor::textColourId, usecolor);

                    // store the range
                    mUrlRanges[Range<int>(posInChat, posInChat+urllen)] = urlstr;
                    //mUrlRanges.add();

                    pos = urlstart + urllen;
                }
            {
                AccessibleChatEntry entry;
                String who = event.type == SBChatEvent::SelfType ? TRANS("You") : event.from;
                if (event.targets.isNotEmpty()) {
                    who = (event.type == SBChatEvent::SelfType ? TRANS("You, private") : TRANS("Private from") + " " + event.from);
                }
                entry.text = who + ": " + event.message + ", " + formatTimeForSpeech();
                if (!urlranges.isEmpty()) {
                    entry.url = event.message.substring(urlranges.getReference(0).getStart(), urlranges.getReference(0).getEnd());
                }
                mAccessibleEntries.push_back(entry);
            }


                // write what's left
                if (pos < event.message.length()) {
                    insertMarkedText(event.message.substring(pos), mesgFont);
                }
            }
            else {
                insertMarkedText(event.message, mesgFont);
            }
            mChatTextEditor->insertTextAtCaret("\n");
            if (welcome) mChatTextEditor->insertTextAtCaret("\n");   // a blank line between the welcome and what follows

            mLastChatEventFrom = welcome ? String() : event.from;   // the next line names its sender again
            mLastChatUserMessageStamp = nowtime;
        }

        mLastChatMessageStamp = nowtime;
    }

    // reset to default
    mChatTextEditor->setScrollToShowCursor(false);

    mAccessibleList->entriesChanged(listWasAtEnd);

    if (isVisible()) {
        mLastChatViewStamp = mLastChatUserMessageStamp;
    }

    lastShownCount = index + count;
}

void ChatView::visibilityChanged()
{
    if (isVisible()) {
        mLastChatViewStamp = Time::getMillisecondCounterHiRes() * 1e-3;
    }
}


// A marker opens at the start of a word and closes at the end of one, on the same line, so names such as
// my_file_name or 2*3*4 stay as typed. Styles can be nested.
static bool sbMarkOpens (const String& s, int i, int len)
{
    if (i > 0) {
        const juce_wchar p = s[i - 1];
        if (! (CharacterFunctions::isWhitespace (p) || String ("([{\"'*_").containsChar (p))) return false;
    }
    return i + len < s.length() && ! CharacterFunctions::isWhitespace (s[i + len]);
}

static bool sbMarkCloses (const String& s, int i, int len)
{
    if (i == 0 || CharacterFunctions::isWhitespace (s[i - 1])) return false;
    return i + len >= s.length() || ! CharacterFunctions::isLetterOrDigit (s[i + len]);
}

void ChatView::insertMarkedText (const String & text, const Font & base, int styleFlags)
{
    auto plain = [&](const String& t) {
        if (t.isEmpty()) return;
        mChatTextEditor->setFont (base.withStyle (base.getStyleFlags() | styleFlags));
        mChatTextEditor->insertTextAtCaret (t);
    };

    int i = 0, start = 0;
    const int n = text.length();
    while (i < n) {
        int mlen = 0, style = 0;
        if (text[i] == '_' && i + 1 < n && text[i + 1] == '_') { mlen = 2; style = Font::underlined; }
        else if (text[i] == '*') { mlen = 1; style = Font::bold; }
        else if (text[i] == '_') { mlen = 1; style = Font::italic; }

        if (mlen > 0 && sbMarkOpens (text, i, mlen)) {
            const String marker = text.substring (i, i + mlen);
            int lineEnd = text.indexOfChar (i, '\n');
            if (lineEnd < 0) lineEnd = n;
            int close = -1;
            for (int j = text.indexOf (i + mlen, marker); j >= 0 && j < lineEnd; j = text.indexOf (j + 1, marker)) {
                if (mlen == 1 && marker == "_" && ((j + 1 < n && text[j + 1] == '_') || text[j - 1] == '_')) continue;   // part of __
                if (sbMarkCloses (text, j, mlen)) { close = j; break; }
            }
            if (close > i + mlen) {
                plain (text.substring (start, i));
                insertMarkedText (text.substring (i + mlen, close), base, styleFlags | style);
                i = close + mlen;
                start = i;
                continue;
            }
        }
        i += jmax (1, mlen);
    }
    plain (text.substring (start));
}

bool ChatView::parseStringForUrl(const String & str, Array<Range<int> > & retranges)
{
    retranges.clearQuick();

    int pos = 0;

    while (pos >= 0 && pos < str.length()) {
        // super basic
        auto found = str.indexOfIgnoreCase(pos, "https://");
        if (found < 0) found = str.indexOfIgnoreCase(pos, "http://");
        if (found < 0) break;

        auto endpos = str.indexOfIgnoreCase(found, " ");
        if (endpos < 0) endpos = str.indexOfIgnoreCase(found, "\n");
        if (endpos < 0) endpos = str.length();

        auto urlstr = str.substring(found, endpos);
        DBG("Found URL: '" << urlstr << "'  at " << found << "," << endpos << "  len: " << endpos - found);
        retranges.add(Range<int>(found, endpos));

        pos = endpos;
    }

    return !retranges.isEmpty();
}


void ChatView::commitChatMessage()
{
    // send it
    auto text = mChatSendTextEditor->getText();
    if (text.isEmpty()) return;

    checkStage();
    SBChatEvent event;
    auto privateChat = mChatTabs->getCurrentTabIndex() > 0;
    
    event.from = ourChatName();
    event.group = currConnectionInfo.groupName;
    event.message = text;
    // TODO tags
    
    if (privateChat) {
        event.targets = mChatTabs->getCurrentTabName();
    }
        
    
    processor.sendChatEvent(event);

    event.type = SBChatEvent::SelfType;
    event.stage = processor.sbChatStageKey();

    // process self

    processor.getAllChatEvents().add(event);
    processNewChatMessages(processor.getAllChatEvents().size()-1, 1);

    mChatSendTextEditor->clear();
    mChatSendTextEditor->repaint();
}




bool ChatView::haveNewSinceLastView() const
{
    return mLastChatUserMessageStamp > mLastChatViewStamp;
}
