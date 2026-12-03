// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2021 Jesse Chappell


#pragma once

#include "SonoAccessibility.h"
#include "JuceHeader.h"

#include "SonobusPluginProcessor.h"
#include "SonoLookAndFeel.h"
#include "SonoChoiceButton.h"
#include "SonoDrawableButton.h"
#include "GenericItemChooser.h"

class StagesView;
class SbConnectBar;
class SbFocusRing;
class SbFocusMouseClear;


class ConnectView :
public Component,
public Button::Listener,
public SonoChoiceButton::Listener,
public GenericItemChooser::Listener,
public TextEditor::Listener,
public MultiTimer
{
public:
    ConnectView(SonobusAudioProcessor& proc, AooServerConnectionInfo & info);
    virtual ~ConnectView();


    class Listener {
    public:
        virtual ~Listener() {}
        virtual void connectionsChanged(ConnectView *comp) {}
        virtual void peersRemoved(ConnectView *comp) {}   // every peer was dropped on the message thread
    };

    void addListener(Listener * listener) { listeners.add(listener); }
    void removeListener(Listener * listener) { listeners.remove(listener); }

    void timerCallback(int timerid) override;

    void buttonClicked (Button* buttonThatWasClicked) override;

    void textEditorReturnKeyPressed (TextEditor&) override;
    void textEditorEscapeKeyPressed (TextEditor&) override;
    void textEditorTextChanged (TextEditor&) override;
    void textEditorFocusLost (TextEditor&) override;

    void visibilityChanged () override;
    
    juce::Rectangle<int> getMinimumContentBounds() const;

    void grabInitialFocus();
    bool connectKeyPressed(const juce::KeyPress & key);   // tab-switch keys; true = handled
    bool keyPressed(const juce::KeyPress & key) override;
    void focusFirstInTab();

    // Scrolls each control into view before it gets keyboard focus, so screen readers
    // don't treat fields below the visible part of a tab as offscreen.
    std::unique_ptr<ComponentTraverser> createKeyboardFocusTraverser() override;
    void escapePressed();

    void updateState();
    void updateLayout();

    // Instrument: one stored value (the processor), shown here and in the main window
    static StringArray instrumentChoices();
    void refreshInstrument();                       // show the stored value unless the field is being edited
    void refreshName();                             // the same for the name, in every tab
    std::function<void()> onInstrumentChanged;      // called after this panel stored a new value
    std::function<void()> onStageNameChanged;       // the name was changed while on a stage
    std::function<void(const String&)> onStageNameRefused;   // the hub kept the old name; the text says why
    void nameCommitted(const String & name);        // on a stage: rename at once, without leaving

    void paint(Graphics & g) override;
    void resized() override;

    void showPopTip(const String & message, int timeoutMs, Component * target, int maxwidth=100);

    void connectTabChanged (int newCurrentTabIndex);

    void connectWithInfo(const AooServerConnectionInfo & info, bool allowEmptyGroup = false);

    bool handleSonobusURL(const URL & url);

    bool attemptToPasteConnectionFromClipboard();
    bool copyInfoToClipboard(bool singleURL=false, String * retmessage = nullptr);

    void showActiveGroupTab();
    void showPrivateGroupTab();
    void showPublicGroupTab();
    void showStagesTab();
    void showTabForTest(int index) { mConnectTab->setCurrentTabIndex(index); }   // test aid (SB_UI_CMD)
    void setBrowseOnly(bool browse);   // in a stage: the stage list alone, no connect forms

    StagesView * getStagesView() const { return mStagesView.get(); }

    String getServerHostText() const { return mServerHostEditor->getText(); }

    bool getServerGroupAndPasswordText(String & retgroup, String & retpass) const;

    void updateRecents();

    void updateServerStatusLabel(const String & mesg, bool mainonly);
    void updateServerFieldsFromConnectionInfo();
    void populateFromRecent(const AooServerConnectionInfo & info);   

    void updatePublicGroups();
    void runUiShots(const File & dir);   // test aid: saves pictures of every tab at several window sizes
    void runFocusWalk(const File & out);   // test aid: writes the Tab order of every tab
    void resetPrivateGroupLabels();
    void groupJoinFailed();

protected:

    void configEditor(TextEditor *editor, bool passwd = false);
    void configServerLabel(Label *label);
    int serverLabelColumnNeed();
    void sizeServerLabelColumn(int formWidth);
    void layoutServerForm();   // the Private Stage form in its viewport, as wide and tall as its fields need
    int serverTopTextWidth() const;   // the two-line text at the top of the form with its buttons
    void placeServerInfo();
    void layoutRecents();
    void showServerInfo(bool show);
    bool hubServerMissing();   // shows the message and marks the field when the Hub Server field is empty

    void publicGroupLogin();
    void showAdvancedMenu();
    void updateNetworkModeUI();
    void updateHostedDiagnosticsStatusChipFromResult(const String & resultText);

    SonobusAudioProcessor& processor;

    ListenerList<Listener> listeners;

    AooServerConnectionInfo & currConnectionInfo;
    bool currConnected = false;
    String mHostedDiagnosticsStatusChip { "Self-check: n/a" };

    bool firstTimeConnectShow = true;


    std::unique_ptr<Label> mLocalAddressStaticLabel;
    std::unique_ptr<TextEditor> mLocalAddressLabel;

    std::unique_ptr<TextButton> mDirectConnectButton;

    std::unique_ptr<Label> mRemoteAddressStaticLabel;
    std::unique_ptr<TextEditor> mAddRemoteHostEditor;
    std::unique_ptr<Label> mDirectConnectDescriptionLabel;
    std::unique_ptr<TextButton> mServerConnectButton;
    std::unique_ptr<Label> mServerHostStaticLabel;
    std::unique_ptr<TextEditor> mServerHostEditor;
    std::unique_ptr<Label> mNetworkModeStaticLabel;
    std::unique_ptr<ComboBox> mNetworkModeCombo;

    std::unique_ptr<Label> mPublicServerHostStaticLabel;
    std::unique_ptr<TextEditor> mPublicServerHostEditor;
    std::unique_ptr<TextEditor> mPublicServerUsernameEditor;
    std::unique_ptr<Label> mPublicServerStatusInfoLabel;
    std::unique_ptr<Label> mPublicServerUserStaticLabel;
    std::unique_ptr<GroupComponent> mPublicGroupComponent;
    std::unique_ptr<Label> mPublicServerInfoStaticLabel;
    std::unique_ptr<TextButton> mPublicServerAddGroupButton;
    std::unique_ptr<TextEditor> mPublicServerGroupEditor;


    std::unique_ptr<Label> mServerUserStaticLabel;
    std::unique_ptr<TextEditor> mServerUsernameEditor;
    std::unique_ptr<Label> mServerInstrumentStaticLabel;
    std::unique_ptr<ComboBox> mServerInstrumentCombo;
    std::unique_ptr<Label> mServerInstrumentHelpLabel;
    std::unique_ptr<Label> mServerUserPassStaticLabel;
    std::unique_ptr<TextEditor> mServerUserPasswordEditor;

    std::unique_ptr<Label> mServerGroupStaticLabel;
    std::unique_ptr<TextEditor> mServerGroupEditor;
    std::unique_ptr<Label> mServerGroupPassStaticLabel;
    std::unique_ptr<TextEditor> mServerGroupPasswordEditor;
    std::unique_ptr<SonoDrawableButton> mServerGroupPasswordShowButton;

    std::unique_ptr<SonoDrawableButton> mServerPasteButton;
    std::unique_ptr<SonoDrawableButton> mServerCopyButton;
    std::unique_ptr<SonoDrawableButton> mServerShareButton;
    std::unique_ptr<Label> mServerAudioInfoLabel;


    std::unique_ptr<Label> mServerStatusLabel;
    std::unique_ptr<Label> mServerInfoLabel;
    std::unique_ptr<Label> mServerInfoSubLabel;
    std::unique_ptr<Label> mMainStatusLabel;

    // Name and instrument are one setting each, shown on every tab
    void wireConnectBar(SbConnectBar & bar);
    void nameTyped(const String & name);
    void putNameBack(const String & name);
    void instrumentPicked(const String & text);
    void recentSelectionChanged();
    void connectRecent(int row);   // joins that recent stage under the name in the field
    std::unique_ptr<SbConnectBar> mRecentsBar;
    std::unique_ptr<SbConnectBar> mPrivateBar;        // the same name, instrument and Connect row on the Private Stage tab
    std::unique_ptr<Component> mRecentsHeader;        // column titles over the recents list
    std::unique_ptr<Label> mRecentsHintLabel;

    bool recentsIsTab() const;
    int tabIndexOf(const Component * content) const;
    bool stagesTabShowing() const;
    void updateStagesActive();
    bool mTabsReady = false;
    bool mBrowseOnly = false;
    std::unique_ptr<StagesView> mStagesView;
    std::unique_ptr<SbFocusRing> mFocusRing;
    std::unique_ptr<SbFocusMouseClear> mFocusMouseClear;
    std::unique_ptr<TabbedComponent> mConnectTab;
    std::unique_ptr<Component> mDirectConnectContainer;
    std::unique_ptr<Viewport> mServerConnectViewport;
    std::unique_ptr<Component> mServerConnectContainer;
    std::unique_ptr<Viewport> mPublicServerConnectViewport;
    std::unique_ptr<Component> mPublicServerConnectContainer;
    std::unique_ptr<Component> mRecentsContainer;
    std::unique_ptr<GroupComponent> mRecentsGroup;

    std::unique_ptr<DrawableRectangle> mConnectComponentBg;
    std::unique_ptr<Label> mConnectTitle;
    std::unique_ptr<SonoDrawableButton> mConnectCloseButton;
    std::unique_ptr<SonoDrawableButton> mConnectMenuButton;

    std::unique_ptr<TabbedComponent> mSettingsTab;

    WeakReference<Component> directConnectCalloutBox;


    class RecentsListModel : public ListBoxModel
    {
    public:
        RecentsListModel(ConnectView * parent_);
        int getNumRows() override;
        String getNameForRow (int rowNumber) override;
        void deleteKeyPressed (int) override;
        void returnKeyPressed (int) override;

        void     paintListBoxItem (int rowNumber, Graphics &g, int width, int height, bool rowIsSelected) override;
        void listBoxItemClicked (int rowNumber, const MouseEvent& e) override;
        void listBoxItemDoubleClicked (int rowNumber, const MouseEvent& e) override;
        void selectedRowsChanged(int lastRowSelected) override;
        String getTooltipForRow (int rowNumber) override;

        void updateState();
        const AooServerConnectionInfo * recentAt(int row) const { return row >= 0 && row < recents.size() ? &recents.getReference(row) : nullptr; }

    protected:
        ConnectView * parent;

        Image groupImage;
        Image personImage;
        std::unique_ptr<Drawable> removeImage;

        int cachedWidth = 0;
        int removeButtonX = 0;

        Array<AooServerConnectionInfo> recents;
    };
    RecentsListModel recentsListModel;
    Font recentsGroupFont;
    Font recentsNameFont;
    Font recentsInfoFont;

    std::unique_ptr<ListBox> mRecentsListBox;
    std::unique_ptr<SonoTextButton> mClearRecentsButton;

    // public groups stuff
    class PublicGroupsListModel : public ListBoxModel
    {
    public:
        PublicGroupsListModel(ConnectView * parent_);
        int getNumRows() override;
        void paintListBoxItem (int rowNumber, Graphics &g, int width, int height, bool rowIsSelected) override;
        void listBoxItemClicked (int rowNumber, const MouseEvent& e) override;
        void selectedRowsChanged(int lastRowSelected) override;
        String getNameForRow (int rowNumber) override;
        void returnKeyPressed (int) override;

        void updateState();

    protected:
        ConnectView * parent;

        void groupSelected(int rowsel);

        Image groupImage;
        Image personImage;

        int cachedWidth = 0;

        Array<AooPublicGroupInfo> groups;
    };
    PublicGroupsListModel publicGroupsListModel;

    std::unique_ptr<ListBox> mPublicGroupsListBox;


    // layout boxes
    FlexBox mainBox;

    FlexBox serverBox;
    FlexBox servStatusBox;
    FlexBox servGroupBox;
    FlexBox servGroupPassBox;
    FlexBox servUserBox;
    FlexBox servInstrumentBox;
    FlexBox servInstrumentHelpBox;
    FlexBox servUserPassBox;
    //FlexBox inputBox;
    FlexBox servAddressBox;
    FlexBox servModeBox;
    FlexBox servButtonBox;
    FlexBox localAddressBox;
    FlexBox addressBox;
    FlexBox remoteBox;

    FlexBox publicGroupsBox;
    FlexBox publicServAddressBox;
    FlexBox publicServUserBox;
    FlexBox publicAddGroupBox;

    FlexBox connectMainBox;
    FlexBox connectHorizBox;
    FlexBox connectTitleBox;

    FlexBox connectBox;

    FlexBox recentsBox;
    FlexBox clearRecentsBox;

    int minHeight;
    

    // keep this down here, so it gets destroyed early
    std::unique_ptr<BubbleMessageComponent> popTip;

    ScopedMessageBox mScopedShareBox;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ConnectView)

};
