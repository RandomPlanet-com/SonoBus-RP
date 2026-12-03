// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2021 Jesse Chappell
// Modifications Copyright (C) 2026 Jason Buecker (Random Planet)

#include "SonoAccessibility.h"
#include "ScreenReaderAnnouncer.h"
#include "SbChooserCombo.h"
#include "ConnectView.h"
#include "StagesView.h"
#include "SonobusPlusVersion.h"

#include "SbTextFit.h"

using namespace SonoAudio;

// The recents list is a table: one place for the column positions, for the header and for the rows
namespace {
struct RecentsColumns { int stageX = 0, stageW = 0, nameX = 0, nameW = 0, addrX = 0, addrW = 0, whenX = 0, whenW = 0, removeX = 0; };
RecentsColumns recentsColumns(int width)
{
    const int removeW = 36, avail = jmax(0, width - removeW);
    RecentsColumns c;
    c.stageW = roundToInt((float) avail * 0.31f);
    c.nameX = c.stageW;           c.nameW = roundToInt((float) avail * 0.27f);
    c.addrX = c.nameX + c.nameW;  c.addrW = roundToInt((float) avail * 0.24f);
    c.whenX = c.addrX + c.addrW;  c.whenW = avail - c.whenX;
    c.removeX = avail;
    return c;
}
const int kRecentsCellPad = 8;

void drawRecentsLock(Graphics & g, Rectangle<int> cell, Colour c)
{
    const auto r = cell.toFloat().withSizeKeepingCentre(10.0f, 12.0f);
    g.setColour(c);
    g.fillRoundedRectangle(r.withTrimmedTop(5.0f), 1.5f);
    Path shackle;
    shackle.addCentredArc(r.getCentreX(), r.getY() + 5.0f, 3.0f, 3.5f, 0.0f, -MathConstants<float>::halfPi, MathConstants<float>::halfPi, true);
    g.strokePath(shackle, PathStrokeType(1.6f));
}

class RecentsHeader : public Component
{
public:
    void paint(Graphics & g) override
    {
        g.fillAll(Colour(0xff141414));
        g.setColour(Colour(0xff8f8f8f));
        g.setFont(Font(13.0f * SonoLookAndFeel::getFontScale(), Font::bold));
        const auto c = recentsColumns(getWidth());
        const int h = getHeight(), p = kRecentsCellPad;
        g.drawText(TRANS("Stage"), c.stageX + p, 0, c.stageW - 2 * p, h, Justification::centredLeft, true);
        g.drawText(TRANS("Your name"), c.nameX + p, 0, c.nameW - 2 * p, h, Justification::centredLeft, true);
        g.drawText(TRANS("Address"), c.addrX + p, 0, c.addrW - 2 * p, h, Justification::centredLeft, true);
        g.drawText(TRANS("When"), c.whenX + p, 0, c.whenW - 2 * p, h, Justification::centredLeft, true);
    }
};
}

// A ring around the focused control while the keyboard is in use (hidden again on a mouse click).
class SbFocusRing : public Component, private FocusChangeListener, private Timer
{
public:
    SbFocusRing()
    {
        setInterceptsMouseClicks(false, false);
        setAlwaysOnTop(true);
        Desktop::getInstance().addFocusChangeListener(this);
    }
    ~SbFocusRing() override { Desktop::getInstance().removeFocusChangeListener(this); }

    void setActive(bool on) { if (mActive == on) return; mActive = on; refresh(); }

    void paint(Graphics & g) override
    {
        if (mRing.isEmpty()) return;
        g.setColour(Colour(0xff4fd1c5));
        g.drawRoundedRectangle(mRing.toFloat().reduced(1.0f), 4.0f, 2.0f);
    }

private:
    void globalFocusChanged(Component *) override
    {
        refresh();
    }
    void timerCallback() override { refresh(); }   // follows scrolling and layout changes

    void refresh()
    {
        juce::Rectangle<int> r;
        auto * top = getParentComponent();
        auto * f = Component::getCurrentlyFocusedComponent();
        // No ring around a whole list (the stages and recent lists are Tab stops for screen readers)
        const bool isList = f != nullptr && (dynamic_cast<TreeView*>(f) != nullptr || dynamic_cast<ListBox*>(f) != nullptr
                                             || f->findParentComponentOfClass<TreeView>() != nullptr || f->findParentComponentOfClass<ListBox>() != nullptr);
        if (mActive && ! isList && top != nullptr && f != nullptr && top->isParentOf(f) && f->isShowing()) {
            r = top->getLocalArea(f, f->getLocalBounds()).expanded(3);
            for (auto * p = f->getParentComponent(); p != nullptr && p != top && ! r.isEmpty(); p = p->getParentComponent())
                r = r.getIntersection(top->getLocalArea(p, p->getLocalBounds()).expanded(3));
        }
        if (r != mRing) { repaint(mRing.expanded(2)); mRing = r; repaint(mRing.expanded(2)); }
        if (mRing.isEmpty()) stopTimer();
        else if (! isTimerRunning()) startTimerHz(10);
    }

    bool mActive = false;
    juce::Rectangle<int> mRing;
};

class SbFocusMouseClear : public MouseListener
{
public:
    std::function<void()> onMouseDown;
    void mouseDown(const MouseEvent &) override { if (onMouseDown) onMouseDown(); }
};

class SonobusConnectTabbedComponent : public TabbedComponent
{
public:
    SonobusConnectTabbedComponent(TabbedButtonBar::Orientation orientation, ConnectView & editor_) : TabbedComponent(orientation), editor(editor_) {

    }

    void currentTabChanged (int newCurrentTabIndex, const String& newCurrentTabName) override {

        editor.connectTabChanged(newCurrentTabIndex);
    }

    bool keyPressed (const KeyPress& key) override {
        if (editor.connectKeyPressed(key)) return true;
        return TabbedComponent::keyPressed(key);
    }

protected:
    ConnectView & editor;

};


enum {
    nameTextColourId = 0x1002830,
    selectedColourId = 0x1002840,
    separatorColourId = 0x1002850,
};

static String hostedControlTransportLabel(SonobusAudioProcessor::HostedControlTransportMode mode)
{
    switch (mode) {
        case SonobusAudioProcessor::HostedControlTransportWebSocket:
            return TRANS("websocket (scaffold)");
        case SonobusAudioProcessor::HostedControlTransportHttp:
            return TRANS("http (planned)");
        case SonobusAudioProcessor::HostedControlTransportStub:
        default:
            return TRANS("stub");
    }
}

static SonobusAudioProcessor::HostedControlTransportMode nextHostedControlTransportMode(SonobusAudioProcessor::HostedControlTransportMode mode)
{
    switch (mode) {
        case SonobusAudioProcessor::HostedControlTransportStub:
            return SonobusAudioProcessor::HostedControlTransportWebSocket;
        case SonobusAudioProcessor::HostedControlTransportWebSocket:
            return SonobusAudioProcessor::HostedControlTransportHttp;
        case SonobusAudioProcessor::HostedControlTransportHttp:
        default:
            return SonobusAudioProcessor::HostedControlTransportStub;
    }
}


ConnectView::ConnectView(SonobusAudioProcessor& proc, AooServerConnectionInfo & info)
: Component(), processor(proc), currConnectionInfo(info),
recentsListModel(this),
recentsGroupFont (17.0 * SonoLookAndFeel::getFontScale(), Font::bold), recentsNameFont(15 * SonoLookAndFeel::getFontScale(), Font::plain), recentsInfoFont(13 * SonoLookAndFeel::getFontScale(), Font::plain),
publicGroupsListModel(this)
{
    setColour (nameTextColourId, Colour::fromFloatRGBA(1.0f, 1.0f, 1.0f, 0.9f));
    setColour (selectedColourId, Colour::fromFloatRGBA(0.0f, 0.4f, 0.8f, 0.5f));
    setColour (separatorColourId, Colour::fromFloatRGBA(0.3f, 0.3f, 0.3f, 0.3f));

    mConnectTab = std::make_unique<SonobusConnectTabbedComponent>(TabbedButtonBar::Orientation::TabsAtTop, *this);
    mConnectTab->setOutline(0);
    mConnectTab->setTabBarDepth(36);
    mConnectTab->getTabbedButtonBar().setMinimumTabScaleFactor(0.1f);
    mConnectTab->getTabbedButtonBar().getProperties().set("sbFillTabs", true);   // the tabs span the column evenly
    mConnectTab->getTabbedButtonBar().setColour(TabbedButtonBar::frontTextColourId, Colour::fromFloatRGBA(0.4, 0.8, 1.0, 1.0));
    mConnectTab->getTabbedButtonBar().setColour(TabbedButtonBar::frontOutlineColourId, Colour::fromFloatRGBA(0.4, 0.8, 1.0, 0.5));

    mDirectConnectContainer = std::make_unique<Component>();
    mServerConnectContainer = std::make_unique<Component>();
    mPublicServerConnectContainer = std::make_unique<Component>();
    {
        // The tab bar can change the viewport's size without a resize of this view: the form follows it
        struct FormViewport : public Viewport {
            std::function<void()> onResize;
            void resized() override { Viewport::resized(); if (onResize) onResize(); }
        };
        auto vp = std::make_unique<FormViewport>();
        vp->onResize = [this] { if (mServerConnectContainer) layoutServerForm(); };
        vp->setWantsKeyboardFocus(false);   // the form scrolls; its fields take the focus, not the scroll area
        mServerConnectViewport = std::move(vp);
        mServerConnectViewport->setTitle(TRANS("Private stage"));
        mServerConnectViewport->setWantsKeyboardFocus(false);   // Tab goes to the fields inside
    }
    mPublicServerConnectViewport = std::make_unique<Viewport>();
    {
        // Same for the Recents list: the Clear All button stays inside the tab
        struct RecentsPanel : public Component {
            std::function<void()> onResize;
            void resized() override { if (onResize) onResize(); }
        };
        auto rp = std::make_unique<RecentsPanel>();
        rp->onResize = [this] { layoutRecents(); };
        mRecentsContainer = std::move(rp);
    }

    mServerConnectViewport->setViewedComponent(mServerConnectContainer.get());



    mRecentsGroup = std::make_unique<GroupComponent>("", TRANS("RECENTS"));
    mRecentsGroup->setColour(GroupComponent::textColourId, Colour::fromFloatRGBA(0.8, 0.8, 0.8, 0.8));
    mRecentsGroup->setColour(GroupComponent::outlineColourId, Colour::fromFloatRGBA(0.8, 0.8, 0.8, 0.1));
    mRecentsGroup->setTextLabelPosition(Justification::centred);

    // The public stage list. A join from it goes the same way as a recent connection.
    mStagesView = std::make_unique<StagesView>();
    mStagesView->currentStage = [this] { return processor.isConnectedToServer() ? processor.getCurrentJoinedGroup() : String(); };
    mStagesView->currentPort = [this] { return processor.getServerPortAsTyped(); };
    mStagesView->stageUserName = [this] { return processor.getShownUsername(); };
    mStagesView->channelLimitRefusal = [this](int limit) {
        const int sending = processor.sbSendChannelsWanted();
        return limit > 0 && sending > limit ? SonobusAudioProcessor::sbChannelLimitText(limit, sending) : String();
    };
    mStagesView->setDirectoryMemory(processor.getSupportDir().getChildFile("stage-directory.txt"));
    // Real stages only; the directory's made-up test stages only with the run-scoped switch SB_TEST_STAGES=1
    mStagesView->setWantTestStages(SonobusAudioProcessor::sbTapOn("SB_TEST_STAGES"));
    mStagesView->savedPassword = [this](const StagesView::JoinRequest& req) { return processor.getSavedStagePassword(req.host, req.port, req.name); };
    mStagesView->forgetPassword = [this](const StagesView::JoinRequest& req) { processor.setSavedStagePassword(req.host, req.port, req.name, {}); };
    mStagesView->showMe = [this] { showStagesTab(); };
    mStagesView->onJoin = [this](const StagesView::JoinRequest& req) {
        AooServerConnectionInfo info;
        info.userName = mServerUsernameEditor->getText().trim();
        info.groupName = req.name;
        info.groupPassword = req.password;
        info.groupIsPublic = false;
        info.serverHost = req.host;
        info.serverPort = req.port;
        connectWithInfo(info);
        updateServerFieldsFromConnectionInfo();
        listeners.call(&ConnectView::Listener::connectionsChanged, this);
    };

    mConnectTab->addTab(TRANS("STAGES"), Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0), mStagesView.get(), false);
    mConnectTab->addTab(TRANS("RECENTS"), Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0), mRecentsContainer.get(), false);
    mConnectTab->addTab(TRANS("PRIVATE STAGE"), Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0), mServerConnectViewport.get(), false);
    // No PUBLIC GROUPS tab: SonoBus RP runs private hub groups only (container kept, never shown)
    //mConnectTab->addTab(TRANS("PUBLIC STAGES"), Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0), mPublicServerConnectContainer.get(), false);
    //mConnectTab->addTab(TRANS("DIRECT"), Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0), mDirectConnectContainer.get(), false);




    mLocalAddressLabel = std::make_unique<TextEditor>("localaddr");
    mLocalAddressLabel->setColour(TextEditor::backgroundColourId, Colours::transparentBlack);
    mLocalAddressLabel->setTitle(TRANS("Local Address:Port"));
    mLocalAddressLabel->setReadOnly(true);
    mLocalAddressLabel->setWantsKeyboardFocus(true);
    //mLocalAddressLabel->setJustificationType(Justification::centredLeft);
    mLocalAddressStaticLabel = std::make_unique<Label>("localaddrst", TRANS("Local Address:"));
    mLocalAddressStaticLabel->setJustificationType(Justification::centredRight);


    mRemoteAddressStaticLabel = std::make_unique<Label>("remaddrst", TRANS("Host: "));
    mRemoteAddressStaticLabel->setJustificationType(Justification::centredRight);

    mDirectConnectDescriptionLabel = std::make_unique<Label>("dirconndesc", TRANS("Connect directly to other instances of SonoBus on your local network with the local address that they advertise. This is experimental, using a private stage is recommended instead, and works fine on local networks."));
    mDirectConnectDescriptionLabel->setJustificationType(Justification::topLeft);

    mAddRemoteHostEditor = std::make_unique<TextEditor>("remaddredit");
    mAddRemoteHostEditor->setTitle(TRANS("Remote Host:Port"));
    mAddRemoteHostEditor->setFont(Font(16 * SonoLookAndFeel::getFontScale()));
    mAddRemoteHostEditor->setText("", false); // 192.0.2.111:11000
    mAddRemoteHostEditor->setTextToShowWhenEmpty(TRANS("IPaddress:port"), Colour(0x44ffffff));


    mConnectTitle = std::make_unique<Label>("conntime", TRANS("Connect"));
    mConnectTitle->setJustificationType(Justification::centred);
    mConnectTitle->setFont(Font(20, Font::bold));
    mConnectTitle->setColour(Label::textColourId, Colour(0x66ffffff));

    mConnectComponentBg = std::make_unique<DrawableRectangle>();
    mConnectComponentBg->setFill (Colour::fromFloatRGBA(0.1, 0.1, 0.1, 1.0));

    mConnectCloseButton = std::make_unique<SonoDrawableButton>("x", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> ximg(Drawable::createFromImageData(BinaryData::x_icon_svg, BinaryData::x_icon_svgSize));
    mConnectCloseButton->setTitle(TRANS("Close"));
    mConnectCloseButton->setImages(ximg.get());
    mConnectCloseButton->addListener(this);
    mConnectCloseButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);

    mConnectMenuButton = std::make_unique<SonoDrawableButton>("menu", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> dotimg(Drawable::createFromImageData(BinaryData::dots_icon_png, BinaryData::dots_icon_pngSize));
    mConnectMenuButton->setTitle(TRANS("Menu"));
    mConnectMenuButton->setImages(dotimg.get());
    mConnectMenuButton->addListener(this);
    mConnectMenuButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mConnectMenuButton->setAlpha(0.7f);

    mDirectConnectButton = std::make_unique<TextButton>("directconnect");
    mDirectConnectButton->setButtonText(TRANS("Direct Connect"));
    mDirectConnectButton->addListener(this);
    mDirectConnectButton->setColour(TextButton::buttonColourId, Colour::fromFloatRGBA(0.1, 0.4, 0.6, 0.6));
    mDirectConnectButton->setWantsKeyboardFocus(true);


    mServerConnectButton = std::make_unique<TextButton>("serverconnect");
    mServerConnectButton->setButtonText(TRANS("Connect to Stage"));
    mServerConnectButton->addListener(this);
    mServerConnectButton->setColour(TextButton::buttonColourId, Colour::fromFloatRGBA(0.1, 0.4, 0.6, 0.6));
    mServerConnectButton->setWantsKeyboardFocus(true);

    mServerHostEditor = std::make_unique<TextEditor>("srvaddredit");
    mServerHostEditor->setTitle(TRANS("Hub Server"));
    mServerHostEditor->setFont(Font(14 * SonoLookAndFeel::getFontScale()));
    configEditor(mServerHostEditor.get());
    mServerHostEditor->setTextToShowWhenEmpty("stage.example.com:12999", Colour(0x44ffffff));

    mServerUsernameEditor = std::make_unique<TextEditor>("srvaddredit");
    mServerUsernameEditor->setTitle(TRANS("Your Displayed Name"));
    mServerUsernameEditor->setFont(Font(16 * SonoLookAndFeel::getFontScale()));
    mServerUsernameEditor->setText(processor.getShownUsername(), false);
    configEditor(mServerUsernameEditor.get());
    mServerUsernameEditor->setInputRestrictions(SonobusAudioProcessor::kMaxUserNameLength);

    mServerInstrumentStaticLabel = std::make_unique<Label>("serverinstst", TRANS("Instrument:"));
    configServerLabel(mServerInstrumentStaticLabel.get());
    mServerInstrumentStaticLabel->setAccessible(false); // the chooser next to it carries this name
    mServerInstrumentStaticLabel->setMinimumHorizontalScale(1.0f);
    mServerInstrumentCombo = std::make_unique<SbChooserCombo>("instrument");
    mServerInstrumentCombo->setTitle(TRANS("Instrument"));
    mServerInstrumentCombo->setEditableText(true);   // the list is a help; anything can be typed
    mServerInstrumentCombo->addItemList(instrumentChoices(), 1);
    mServerInstrumentCombo->setTextWhenNothingSelected(TRANS("choose or type"));
    mServerInstrumentCombo->setTooltip(TRANS("Shown to other players, for example in the stage list"));
    mServerInstrumentHelpLabel = std::make_unique<Label>("instrumenthelp", TRANS("Pick one from the list, or type your own."));
    mServerInstrumentHelpLabel->setFont(13);
    mServerInstrumentHelpLabel->setColour(Label::textColourId, Colour(0x99aaaaaa));
    mServerInstrumentHelpLabel->setJustificationType(Justification::centredLeft);
    mServerInstrumentHelpLabel->setBorderSize(BorderSize<int>(0, 2, 0, 2));
    mServerInstrumentHelpLabel->setMinimumHorizontalScale(1.0f);
    mServerInstrumentCombo->setText(processor.getCurrentInstrument(), dontSendNotification);
    mServerInstrumentCombo->onChange = [this] { instrumentPicked(mServerInstrumentCombo->getText()); };
    wireConnectBar(mStagesView->connectBar());
    mRecentsBar = std::make_unique<SbConnectBar>(TRANS("Double-click a recent stage to connect"));
    wireConnectBar(*mRecentsBar);
    mRecentsBar->onConnect = [this] { connectRecent(mRecentsListBox->getSelectedRow()); };
    mRecentsBar->onHeightChanged = [this] { layoutRecents(); };
    mPrivateBar = std::make_unique<SbConnectBar>(TRANS("Connect to the stage entered below"));
    wireConnectBar(*mPrivateBar);
    mPrivateBar->setCanConnect(true);
    mPrivateBar->onConnect = [this] { buttonClicked(mServerConnectButton.get()); };
    mPrivateBar->onHeightChanged = [this] { layoutServerForm(); };
    mRecentsHeader = std::make_unique<RecentsHeader>();
    mRecentsHintLabel = std::make_unique<Label>("recentshint", TRANS("Double-click a stage to join it again."));
    mRecentsHintLabel->setFont(Font(14.0f * SonoLookAndFeel::getFontScale()));
    mRecentsHintLabel->setColour(Label::textColourId, Colour(0xff8f8f8f));
    mRecentsHintLabel->setJustificationType(Justification::centredLeft);

    mServerUserPasswordEditor = std::make_unique<TextEditor>("userpass"); // 0x25cf
    mServerUserPasswordEditor->setFont(Font(14 * SonoLookAndFeel::getFontScale()));
    mServerUserPasswordEditor->setTitle(TRANS("Password"));
    mServerUserPasswordEditor->setTextToShowWhenEmpty(TRANS("optional"), Colour(0x44ffffff));
    configEditor(mServerUserPasswordEditor.get());


    mServerUserStaticLabel = std::make_unique<Label>("serveruserst", TRANS("Your Displayed Name:"));
    mServerUserStaticLabel->setAccessible(false); // the text field next to it carries this name
    configServerLabel(mServerUserStaticLabel.get());
    mServerUserStaticLabel->setMinimumHorizontalScale(1.0f);

    mServerUserPassStaticLabel = std::make_unique<Label>("serveruserpassst", TRANS("Password:"));
    configServerLabel(mServerUserPassStaticLabel.get());

    mServerGroupStaticLabel = std::make_unique<Label>("servergroupst", TRANS("Stage Name:"));
    configServerLabel(mServerGroupStaticLabel.get());
    mServerGroupStaticLabel->setAccessible(false); // the text field next to it carries this name
    mServerGroupStaticLabel->setMinimumHorizontalScale(1.0f);

    mServerGroupPassStaticLabel = std::make_unique<Label>("servergrouppassst", TRANS("Password:"));
    configServerLabel(mServerGroupPassStaticLabel.get());
    mServerGroupPassStaticLabel->setAccessible(false); // the text field next to it carries this name

    mServerHostStaticLabel = std::make_unique<Label>("serverhostst", TRANS("Hub Server:"));
    configServerLabel(mServerHostStaticLabel.get());
    mServerHostStaticLabel->setAccessible(false); // the text field next to it carries this name

    mNetworkModeStaticLabel = std::make_unique<Label>("netmodest", TRANS("Audio Routing:"));
    configServerLabel(mNetworkModeStaticLabel.get());
    mNetworkModeStaticLabel->setAccessible(false); // the choice next to it carries this name

    mNetworkModeCombo = std::make_unique<ComboBox>("netmodecombo");
    mNetworkModeCombo->addItem(TRANS("Peer-to-peer (classic SonoBus)"), 1);
    mNetworkModeCombo->addItem(TRANS("Hosted Mix (SonoBus RP)"), 2);
    mNetworkModeCombo->setTooltip(TRANS("Choose networking model. Hosted Mix is beta scaffolding for centralized server mixing."));
    mNetworkModeCombo->setWantsKeyboardFocus(true);
    mNetworkModeCombo->setTitle(TRANS("Audio Routing"));
    mNetworkModeCombo->onChange = [this]() {
        const auto mode = (mNetworkModeCombo->getSelectedId() == 2)
            ? SonobusAudioProcessor::NetworkTopologyHostedMix
            : SonobusAudioProcessor::NetworkTopologyP2P;
        processor.setNetworkTopologyMode(mode);
        updateNetworkModeUI();
    };

    mServerGroupEditor = std::make_unique<TextEditor>("groupedit");
    mServerGroupEditor->setTitle(TRANS("Stage Name"));
    mServerGroupEditor->setDescription(TRANS("Name of the stage to create or join. Everyone who uses the same stage name and hub server plays together."));
    mServerGroupEditor->setFont(Font(16 * SonoLookAndFeel::getFontScale()));
    mServerGroupEditor->setText(!currConnectionInfo.groupIsPublic ? currConnectionInfo.groupName : "", false);
    configEditor(mServerGroupEditor.get());

    mServerGroupPasswordEditor = std::make_unique<TextEditor>("grouppass"); // 0x25cf
    mServerGroupPasswordEditor->setTitle(TRANS("Optional Stage Password"));
    mServerGroupPasswordEditor->setFont(Font(14 * SonoLookAndFeel::getFontScale()));
    mServerGroupPasswordEditor->setTextToShowWhenEmpty(TRANS("optional"), Colour(0x44ffffff));
    mServerGroupPasswordEditor->setText(currConnectionInfo.groupPassword, false);
    configEditor(mServerGroupPasswordEditor.get());

    mServerGroupPasswordShowButton = std::make_unique<SonoDrawableButton>("passshow", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> eyeimg(Drawable::createFromImageData(BinaryData::eye_svg, BinaryData::eye_svgSize));
    std::unique_ptr<Drawable> eyeoffimg(Drawable::createFromImageData(BinaryData::eyeoff_svg, BinaryData::eyeoff_svgSize));
    mServerGroupPasswordShowButton->setTitle(TRANS("Show Password"));
    mServerGroupPasswordShowButton->setImages(eyeoffimg.get(), {}, {}, {}, eyeimg.get());
    mServerGroupPasswordShowButton->addListener(this);
    mServerGroupPasswordShowButton->setTooltip(TRANS("Show password"));
    mServerGroupPasswordShowButton->setColour(SonoDrawableButton::backgroundOnColourId, Colours::transparentBlack);


    mServerCopyButton = std::make_unique<SonoDrawableButton>("copy", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> copyimg(Drawable::createFromImageData(BinaryData::copy_icon_svg, BinaryData::copy_icon_svgSize));
    mServerCopyButton->setTitle(TRANS("Copy Share Link"));
    mServerCopyButton->setImages(copyimg.get());
    mServerCopyButton->addListener(this);
    mServerCopyButton->setTooltip(TRANS("Copy connection information to the clipboard to share"));

    mServerPasteButton = std::make_unique<SonoDrawableButton>("paste", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> pasteimg(Drawable::createFromImageData(BinaryData::paste_icon_svg, BinaryData::paste_icon_svgSize));
    mServerPasteButton->setTitle(TRANS("Paste Share Link"));
    mServerPasteButton->setImages(pasteimg.get());
    mServerPasteButton->addListener(this);
    mServerPasteButton->setTooltip(TRANS("Paste connection information from the clipboard"));

    mServerShareButton = std::make_unique<SonoDrawableButton>("share", DrawableButton::ButtonStyle::ImageFitted);
    mServerShareButton->setTitle(TRANS("Copy connection information"));
    std::unique_ptr<Drawable> shareimg(Drawable::createFromImageData(BinaryData::copy_icon_svg, BinaryData::copy_icon_svgSize));
    mServerShareButton->setImages(shareimg.get());
    mServerShareButton->addListener(this);


    mServerStatusLabel = std::make_unique<Label>("servstat", "");
    mServerStatusLabel->setJustificationType(Justification::centred);
    mServerStatusLabel->setFont(16);
    mServerStatusLabel->setColour(Label::textColourId, Colour(0x99ffaaaa));
    mServerStatusLabel->setMinimumHorizontalScale(1.0f);

    mServerInfoLabel = std::make_unique<Label>("servinfo", "");
    mServerInfoLabel->setJustificationType(Justification::centred);
    mServerInfoLabel->setFont(16);
    mServerInfoLabel->setColour(Label::textColourId, Colour(0x99dddddd));
    mServerInfoLabel->setMinimumHorizontalScale(1.0f);
    mServerInfoLabel->setColour(Label::textColourId, Colour(0xccdddddd));

    mServerInfoSubLabel = std::make_unique<Label>("servinfosub", "");
    mServerInfoSubLabel->setJustificationType(Justification::centred);
    mServerInfoSubLabel->setFont(14);
    mServerInfoSubLabel->setColour(Label::textColourId, Colour(0x99aaaaaa));
    mServerInfoSubLabel->setMinimumHorizontalScale(1.0f);

    String servaudioinfo = TRANS("The connection server is only used to help users find each other, no audio passes through it. All audio is sent directly between users (peer to peer).");
    mServerAudioInfoLabel = std::make_unique<Label>("servaudioinfo", servaudioinfo);
    mServerAudioInfoLabel->setJustificationType(Justification::centredTop);
    mServerAudioInfoLabel->setFont(14);
    mServerAudioInfoLabel->setColour(Label::textColourId, Colour(0x99aaaaaa));
    mServerAudioInfoLabel->setMinimumHorizontalScale(1.0f);

    mMainStatusLabel = std::make_unique<Label>("mainstat", "");
    mMainStatusLabel->setJustificationType(Justification::centredRight);
    mMainStatusLabel->setFont(13);
    mMainStatusLabel->setColour(Label::textColourId, Colour(0x66ffffff));


    mClearRecentsButton = std::make_unique<SonoTextButton>("clearrecent");
    mClearRecentsButton->setButtonText(TRANS("Clear All"));
    mClearRecentsButton->addListener(this);
    mClearRecentsButton->setTextJustification(Justification::centred);

    mRecentsListBox = std::make_unique<SonoAccessibility::SpeakingListBox>("recentslist", TRANS("No recent groups"));
    mRecentsListBox->setColour (ListBox::outlineColourId, Colour::fromFloatRGBA(0.7, 0.7, 0.7, 0.0));
    mRecentsListBox->setColour (ListBox::backgroundColourId, Colour::fromFloatRGBA(0.1, 0.12, 0.1, 0.0f));
    mRecentsListBox->setColour (ListBox::textColourId, Colours::whitesmoke.withAlpha(0.8f));
    mRecentsListBox->setTitle(TRANS("Recent stages"));
    mRecentsListBox->setDescription(TRANS("Use the arrow keys to move through the stages, Enter to connect, and Delete to remove one"));
    mRecentsListBox->setOutlineThickness (1);
#if JUCE_IOS || JUCE_ANDROID
    mRecentsListBox->getViewport()->setScrollOnDragEnabled(true);
#endif
    mRecentsListBox->getViewport()->setScrollBarsShown(true, false);
    mRecentsListBox->setMultipleSelectionEnabled (false);
    mRecentsListBox->setRowHeight(30);   // one line per recent
    mRecentsListBox->setModel (&recentsListModel);
    mRecentsListBox->setRowSelectedOnMouseDown(true);
    mRecentsListBox->setRowClickedOnMouseDown(false);


    mPublicGroupsListBox = std::make_unique<SonoAccessibility::SpeakingListBox>("publicgroupslist", TRANS("No active public groups right now. Use Create Group to start one."));
    mPublicGroupsListBox->setColour (ListBox::outlineColourId, Colour::fromFloatRGBA(0.7, 0.7, 0.7, 0.0));
    mPublicGroupsListBox->setColour (ListBox::backgroundColourId, Colour::fromFloatRGBA(0.1, 0.12, 0.1, 0.0f));
    mPublicGroupsListBox->setColour (ListBox::textColourId, Colours::whitesmoke.withAlpha(0.8f));
    mPublicGroupsListBox->setTitle(TRANS("Active Public Groups"));
    mPublicGroupsListBox->setDescription(TRANS("Use the arrow keys to move through the groups, and Enter to join one"));
    mPublicGroupsListBox->setOutlineThickness (1);
#if JUCE_IOS || JUCE_ANDROID
    mPublicGroupsListBox->getViewport()->setScrollOnDragEnabled(true);
#endif
    mPublicGroupsListBox->getViewport()->setScrollBarsShown(true, false);
    mPublicGroupsListBox->setMultipleSelectionEnabled (false);
    mPublicGroupsListBox->setRowHeight(38);
    mPublicGroupsListBox->setModel (&publicGroupsListModel);
    mPublicGroupsListBox->setRowSelectedOnMouseDown(true);
    mPublicGroupsListBox->setRowClickedOnMouseDown(false);


    mPublicServerHostEditor = std::make_unique<TextEditor>("pubsrvaddredit");
    mPublicServerHostEditor->setTitle(TRANS("Connection Server"));
    mPublicServerHostEditor->setFont(Font(14 * SonoLookAndFeel::getFontScale()));
    configEditor(mPublicServerHostEditor.get());
    mPublicServerHostEditor->setTooltip(servaudioinfo);

    mPublicServerHostStaticLabel = std::make_unique<Label>("pubaddrst", TRANS("Connection Server:"));
    configServerLabel(mPublicServerHostStaticLabel.get());
    mPublicServerHostStaticLabel->setAccessible(false); // the text field next to it carries this name

    mPublicServerUserStaticLabel = std::make_unique<Label>("pubuserst", TRANS("Your Displayed Name:"));
    configServerLabel(mPublicServerUserStaticLabel.get());
    mPublicServerUserStaticLabel->setAccessible(false); // the text field next to it carries this name
    mPublicServerUserStaticLabel->setMinimumHorizontalScale(1.0f);

    mPublicServerStatusInfoLabel = std::make_unique<Label>("pubsrvinfo", "");
    configServerLabel(mPublicServerStatusInfoLabel.get());
    mPublicServerStatusInfoLabel->setJustificationType(Justification::centredLeft);

    mPublicServerUsernameEditor = std::make_unique<TextEditor>("pubsrvaddredit");
    mPublicServerUsernameEditor->setTitle(TRANS("Your Displayed Name"));
    mPublicServerUsernameEditor->setFont(Font(16 * SonoLookAndFeel::getFontScale()));
    mPublicServerUsernameEditor->setText(processor.getCurrentUsername(), false);
    configEditor(mPublicServerUsernameEditor.get());

    mPublicGroupComponent = std::make_unique<GroupComponent>("", TRANS("Active Public Groups"));
    mPublicGroupComponent->setColour(GroupComponent::textColourId, Colour::fromFloatRGBA(0.8, 0.8, 0.8, 0.8));
    mPublicGroupComponent->setColour(GroupComponent::outlineColourId, Colour::fromFloatRGBA(0.8, 0.8, 0.8, 0.1));
    mPublicGroupComponent->setTextLabelPosition(Justification::centred);

    mPublicServerInfoStaticLabel = std::make_unique<Label>("pubinfost", TRANS("Select existing stage below OR "));
    configServerLabel(mPublicServerInfoStaticLabel.get());
    mPublicServerInfoStaticLabel->setFont(14);
    mPublicServerInfoStaticLabel->setMinimumHorizontalScale(1.0f);

    mPublicServerAddGroupButton = std::make_unique<TextButton>("addgroup");
    mPublicServerAddGroupButton->setButtonText(TRANS("Create Stage..."));
    mPublicServerAddGroupButton->addListener(this);
    mPublicServerAddGroupButton->setColour(TextButton::buttonColourId, Colour::fromFloatRGBA(0.1, 0.4, 0.6, 0.6));
    mPublicServerAddGroupButton->setWantsKeyboardFocus(true);

    mPublicServerGroupEditor = std::make_unique<TextEditor>("pubgroupedit");
    mPublicServerGroupEditor->setTitle(TRANS("Public Group Name"));
    mPublicServerGroupEditor->setFont(Font(16 * SonoLookAndFeel::getFontScale()));
    mPublicServerGroupEditor->setText(currConnectionInfo.groupIsPublic ? currConnectionInfo.groupName : "", false);
    configEditor(mPublicServerGroupEditor.get());
    mPublicServerGroupEditor->setTextToShowWhenEmpty(TRANS("enter stage name"), Colour(0x44ffffff));
    mPublicServerGroupEditor->setTooltip(TRANS("Choose a descriptive stage name that includes geographic information and genre"));


    // parenting
    mDirectConnectContainer->addAndMakeVisible(mDirectConnectButton.get());
    mDirectConnectContainer->addAndMakeVisible(mAddRemoteHostEditor.get());
    mDirectConnectContainer->addAndMakeVisible(mRemoteAddressStaticLabel.get());
    mDirectConnectContainer->addAndMakeVisible(mDirectConnectDescriptionLabel.get());
    mDirectConnectContainer->addAndMakeVisible(mLocalAddressLabel.get());
    mDirectConnectContainer->addAndMakeVisible(mLocalAddressStaticLabel.get());

    mServerConnectContainer->addAndMakeVisible(mServerConnectButton.get());
    mServerConnectContainer->addAndMakeVisible(mServerHostEditor.get());
    // Hub-only build — the routing-mode chooser is gone (hosted is the only mode).
    mNetworkModeStaticLabel->setVisible(false);
    mNetworkModeCombo->setVisible(false);
    mServerConnectContainer->addAndMakeVisible(mServerUsernameEditor.get());
    mServerConnectContainer->addAndMakeVisible(mServerUserStaticLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerInstrumentStaticLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerInstrumentCombo.get());
    mServerConnectContainer->addAndMakeVisible(mServerInstrumentHelpLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerGroupEditor.get());
    mServerConnectContainer->addAndMakeVisible(mServerGroupPasswordShowButton.get());
#if ! (JUCE_IOS || JUCE_ANDROID)
    mServerConnectContainer->addAndMakeVisible(mServerPasteButton.get());
    mServerConnectContainer->addAndMakeVisible(mServerCopyButton.get());
#else
    mServerConnectContainer->addAndMakeVisible(mServerShareButton.get());
#endif
    mServerConnectContainer->addAndMakeVisible(mServerGroupStaticLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerHostStaticLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerGroupPassStaticLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerGroupPasswordEditor.get());
    mServerConnectContainer->addAndMakeVisible(mServerStatusLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerInfoLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerInfoSubLabel.get());
    mServerConnectContainer->addAndMakeVisible(mServerAudioInfoLabel.get());

    mRecentsContainer->addAndMakeVisible(mRecentsBar.get());
    mRecentsContainer->addAndMakeVisible(mRecentsHeader.get());
    mRecentsContainer->addAndMakeVisible(mRecentsHintLabel.get());
    mServerConnectContainer->addAndMakeVisible(mPrivateBar.get());
    // The name, the instrument and Connect are in the bar at the top of the tab; these keep the values
    for (Component * c : { (Component*) mServerUserStaticLabel.get(), (Component*) mServerUsernameEditor.get(), (Component*) mServerInstrumentStaticLabel.get(),
                           (Component*) mServerInstrumentCombo.get(), (Component*) mServerInstrumentHelpLabel.get(), (Component*) mServerConnectButton.get() })
        c->setVisible(false);
    mRecentsContainer->addAndMakeVisible(mRecentsListBox.get());
    mRecentsContainer->addAndMakeVisible(mClearRecentsButton.get());

    mPublicServerConnectContainer->addAndMakeVisible(mPublicGroupComponent.get());
    mPublicGroupComponent->addAndMakeVisible(mPublicGroupsListBox.get());

    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerHostEditor.get());
    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerHostStaticLabel.get());
    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerUserStaticLabel.get());
    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerUsernameEditor.get());
    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerAddGroupButton.get());
    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerInfoStaticLabel.get());
    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerStatusInfoLabel.get());
    mPublicServerConnectContainer->addAndMakeVisible(mPublicServerGroupEditor.get());


    addAndMakeVisible(mConnectComponentBg.get());
    addAndMakeVisible(mConnectTab.get());
    addAndMakeVisible(mConnectTitle.get());
    addAndMakeVisible(mConnectCloseButton.get());
    addChildComponent(mConnectMenuButton.get());   // Hidden: the menu behind it is hosted-control debug tooling only

    setFocusContainerType(FocusContainerType::keyboardFocusContainer);
    mConnectTab->setFocusContainerType(FocusContainerType::none);
    mConnectTab->getTabbedButtonBar().setFocusContainerType(FocusContainerType::none);
    // Tab and Shift+Tab move through the controls of the open tab only; the tabs themselves switch with
    // Ctrl+Tab / Ctrl+Shift+Tab and Cmd (Ctrl) + 1, 2, 3. The tab area and its bar take no focus of their own.
    mConnectTab->getTabbedButtonBar().setWantsKeyboardFocus(false);
    mConnectTab->setWantsKeyboardFocus(false);
    mStagesView->setFocusContainerType(FocusContainerType::keyboardFocusContainer);
    mRecentsContainer->setFocusContainerType(FocusContainerType::keyboardFocusContainer);
    mServerConnectViewport->setFocusContainerType(FocusContainerType::keyboardFocusContainer);
    // Each tab starts where one types first; the name / instrument / Connect row comes last.
    {
        // Recents: the list is a Tab stop for screen readers (the focus ring skips it); Clear All is not
        // (never one key press away); then Tab moves through the name / instrument / Connect row.
        mRecentsListBox->setWantsKeyboardFocus(true);
        mRecentsListBox->setExplicitFocusOrder(1);
        mRecentsBar->setExplicitFocusOrder(2);
        mClearRecentsButton->setWantsKeyboardFocus(false);
        // Private Stage: five stops, hub, stage name, password, your name, instrument; Enter connects.
        for (Component * c : { (Component *) mServerGroupPasswordShowButton.get(), (Component *) mServerPasteButton.get(),
                               (Component *) mServerCopyButton.get(), (Component *) mServerShareButton.get() })
            c->setWantsKeyboardFocus(false);
        mPrivateBar->setConnectIsTabStop(false);
        int order = 1;
        for (Component * c : { (Component *) mServerHostEditor.get(), (Component *) mServerGroupEditor.get(),
                               (Component *) mServerGroupPasswordEditor.get() })
            c->setExplicitFocusOrder(order++);
        mPrivateBar->setExplicitFocusOrder(order);
    }
#if JUCE_MAC
    const String tabKeyPrefix = String(CharPointer_UTF8("\xe2\x8c\x98"));
#else
    const String tabKeyPrefix = "Ctrl+";
#endif
    for (int i=0; i < mConnectTab->getTabbedButtonBar().getNumTabs(); ++i) {
        if (auto tabbut = mConnectTab->getTabbedButtonBar().getTabButton(i)) {
            tabbut->setWantsKeyboardFocus(false);
            tabbut->setRadioGroupId(2);
            // say plainly what each tab is: the public list is labelled just "STAGES"
            auto * content = mConnectTab->getTabContentComponent(i);
            if (content == mStagesView.get()) tabbut->setTitle(TRANS("Public stages"));
            else if (content == mRecentsContainer.get()) tabbut->setTitle(TRANS("Recent stages"));
            else if (content == mServerConnectViewport.get()) tabbut->setTitle(TRANS("Private stage"));
            tabbut->setTooltip(TRANS("Keys: KEY, or Ctrl+Tab for the next tab").replace("KEY", tabKeyPrefix + String(i + 1)));
        }
    }

    mFocusRing = std::make_unique<SbFocusRing>();
    addAndMakeVisible(mFocusRing.get());
    mFocusMouseClear = std::make_unique<SbFocusMouseClear>();
    mFocusMouseClear->onMouseDown = [this] { if (mFocusRing) mFocusRing->setActive(false); };
    addMouseListener(mFocusMouseClear.get(), true);


    mTabsReady = true;
    showPrivateGroupTab();

    updateNetworkModeUI();
    updateLayout();

    // Test aid: SB_UI_SHOTS=<folder> saves pictures of the Connect view at several sizes, shortly after launch.
    const String shots = SystemStats::getEnvironmentVariable("SB_UI_SHOTS", {});
    if (shots.isNotEmpty()) {
        Component::SafePointer<ConnectView> safe(this);
        Timer::callAfterDelay(15000, [safe, shots] { if (safe != nullptr) safe->runUiShots(File(shots)); });
    }
    // Test aid: SB_UI_FOCUSWALK=<file> writes the Tab order of every tab, shortly after launch.
    const String walk = SystemStats::getEnvironmentVariable("SB_UI_FOCUSWALK", {});
    if (walk.isNotEmpty()) {
        Component::SafePointer<ConnectView> safe(this);
        Timer::callAfterDelay(15000, [safe, walk] { if (safe != nullptr) safe->runFocusWalk(File(walk)); });
    }
}

ConnectView::~ConnectView() { if (mFocusMouseClear) removeMouseListener(mFocusMouseClear.get()); }

std::unique_ptr<ComponentTraverser> ConnectView::createKeyboardFocusTraverser()
{
    return std::make_unique<SonoAccessibility::ScrollingKeyboardFocusTraverser>();
}

juce::Rectangle<int> ConnectView::getMinimumContentBounds() const {
    int defWidth = 200;
    int defHeight = 100;
    return Rectangle<int>(0,0,defWidth,defHeight);
}

void ConnectView::grabInitialFocus()
{
    focusFirstInTab();
}

// The first control of the open tab takes the focus (where one types first). Phones and tablets keep the
// focus off the text fields so the on-screen keyboard does not pop up.
void ConnectView::focusFirstInTab()
{
#if ! (JUCE_IOS || JUCE_ANDROID)
    if (auto * page = mConnectTab->getCurrentContentComponent()) {
        if (page->isShowing()) {
            if (auto * first = KeyboardFocusTraverser().getDefaultComponent(page)) {
                first->grabKeyboardFocus();
                return;
            }
        }
    }
#endif
    if (auto * page = mConnectTab->getCurrentContentComponent())
        if (page->isShowing()) page->grabKeyboardFocus();
}

// Keyboard shortcuts on: Ctrl+Tab / Ctrl+Shift+Tab = next / previous tab, Cmd (Ctrl) + 1, 2, 3 = that tab,
// left / right on a focused tab button = the tab beside it. A plain Tab moves through the open tab's controls.
bool ConnectView::connectKeyPressed(const KeyPress & key)
{
    const auto mods = key.getModifiers();
    // Plain Tab between fields is not a shortcut: it always works and always shows the ring.
    if (key.isKeyCode(KeyPress::tabKey) && ! mods.isCtrlDown() && ! mods.isCommandDown() && ! mods.isAltDown()) {
        if (mFocusRing) mFocusRing->setActive(true);
        return false;
    }
    if (processor.getDisableKeyboardShortcuts()) return false;
    auto & bar = mConnectTab->getTabbedButtonBar();
    const int n = bar.getNumTabs();
    if (n < 1) return false;
    const int cur = jmax(0, mConnectTab->getCurrentTabIndex());
    int to = -1;
    if (key.isKeyCode(KeyPress::tabKey) && mods.isCtrlDown() && ! mods.isAltDown())
        to = (cur + (mods.isShiftDown() ? n - 1 : 1)) % n;
    else if (key.isKeyCode(KeyPress::tabKey) && ! mods.isAltDown()) {
        if (mFocusRing) mFocusRing->setActive(true);   // the focus moves on as usual; show where it lands
        return false;
    }
    else if (mods.isCommandDown() && ! mods.isAltDown() && ! mods.isShiftDown()
             && key.getKeyCode() >= '1' && key.getKeyCode() < '1' + n)
        to = key.getKeyCode() - '1';
    else if (dynamic_cast<TabBarButton*>(Component::getCurrentlyFocusedComponent()) != nullptr && mods.withoutMouseButtons() == ModifierKeys()
             && (key.isKeyCode(KeyPress::leftKey) || key.isKeyCode(KeyPress::rightKey)))
        to = (cur + (key.isKeyCode(KeyPress::leftKey) ? n - 1 : 1)) % n;
    if (to < 0) return false;
    mConnectTab->setCurrentTabIndex(to);
    focusFirstInTab();
    if (mFocusRing) mFocusRing->setActive(true);
    // Screen readers: the focus lands on the tab's first field, so also say which tab opened.
    if (auto * tabbut = bar.getTabButton(to))
        ScreenReaderAnnouncer::announce(this, tabbut->getTitle().isNotEmpty() ? tabbut->getTitle() : tabbut->getButtonText(), false);
    return true;
}

bool ConnectView::keyPressed(const KeyPress & key)
{
    return connectKeyPressed(key);
}

void ConnectView::runFocusWalk(const File & out)
{
    updateState();
    setVisible(true);
    toFront(false);
    auto text = std::make_shared<String>();
    Component::SafePointer<ConnectView> safe(this);
    auto step = std::make_shared<std::function<void(int)>>();
    *step = [safe, text, out, step](int t) {
        if (safe == nullptr) return;
        auto * tabs = safe->mConnectTab.get();
        if (t >= tabs->getNumTabs()) { out.replaceWithText(*text); return; }
        tabs->setCurrentTabIndex(t);
        Timer::callAfterDelay(1500, [safe, text, out, step, t] {
            if (safe == nullptr) return;
            auto * tabs = safe->mConnectTab.get();
            *text << "== " << tabs->getTabNames()[t] << "\n";
            if (auto * page = tabs->getCurrentContentComponent()) {
                int k = 0;
                for (auto * c : KeyboardFocusTraverser().getAllComponents(page)) {
                    String what;
                    if (auto * ed = dynamic_cast<TextEditor*>(c)) what = "text field '" + (ed->getTitle().isNotEmpty() ? ed->getTitle() : ed->getTextToShowWhenEmpty()) + "'";
                    else if (auto * b = dynamic_cast<Button*>(c)) what = "button '" + (b->getButtonText().isNotEmpty() ? b->getButtonText() : (b->getTitle().isNotEmpty() ? b->getTitle() : b->getName())) + "'";
                    else if (auto * cb = dynamic_cast<ComboBox*>(c)) what = "chooser '" + (cb->getTitle().isNotEmpty() ? cb->getTitle() : cb->getName()) + "'";
                    else what = String(typeid(*c).name()) + " '" + c->getName() + "'";
                    String tip;
                    if (auto * tc = dynamic_cast<SettableTooltipClient*>(c)) tip = tc->getTooltip();
                    const auto r = safe->getLocalArea(c, c->getLocalBounds());
                    *text << ++k << ". " << what << "  at " << r.toString() << (r.isEmpty() ? "  (EMPTY: dead stop)" : "")
                          << (tip.isNotEmpty() ? "  hover: " + tip.substring(0, 60) : String()) << "\n";
                }
                if (auto * first = KeyboardFocusTraverser().getDefaultComponent(page))
                    *text << "first: " << first->getName() << " " << String(typeid(*first).name()) << "\n";
                // Real key presses through the window: where does each Tab land?
                safe->focusFirstInTab();
                auto here = [] {
                    auto * f = Component::getCurrentlyFocusedComponent();
                    if (f == nullptr) return String("(nothing focused)");
                    return String(typeid(*f).name()) + " '" + f->getName() + "' " + f->getTitle();
                };
                *text << "keys: start on " << here() << "\n";
                if (auto * peer = safe->getPeer()) {
                    for (int i = 0; i < 12; ++i) {
                        const bool used = peer->handleKeyPress(KeyPress(KeyPress::tabKey, ModifierKeys(), '\t'));
                        *text << "  Tab " << (i + 1) << (used ? "" : " (not used)") << " -> " << here() << "\n";
                    }
                    const bool used = peer->handleKeyPress(KeyPress(KeyPress::tabKey, ModifierKeys::ctrlModifier, '\t'));
                    *text << "  Ctrl+Tab" << (used ? "" : " (not used)") << " -> tab " << tabs->getCurrentTabIndex() << ", " << here() << "\n";
                }
                else *text << "keys: no window peer\n";
            }
            (*step)(t + 1);
        });
    };
    (*step)(0);
}

void ConnectView::escapePressed()
{
    if (!mServerGroupEditor->hasKeyboardFocus(false)
        && !mServerHostEditor->hasKeyboardFocus(false)
        && !mServerUsernameEditor->hasKeyboardFocus(false)
        && !mServerUserPasswordEditor->hasKeyboardFocus(false)
        && !mServerGroupPasswordEditor->hasKeyboardFocus(false)
        && !mPublicServerHostEditor->hasKeyboardFocus(false)
        && !mPublicServerGroupEditor->hasKeyboardFocus(false)
        && !mPublicServerUsernameEditor->hasKeyboardFocus(false)
        )
    {
        // close us down
        setVisible(false);
    }
}



void ConnectView::timerCallback(int timerid)
{

}

void ConnectView::configServerLabel(Label *label)
{
    label->setFont(14);
    label->setColour(Label::textColourId, Colour(0x90eeeeee));
    label->setJustificationType(Justification::centredRight);
}

// The form's field captions share one column, as wide as the widest caption, so every field starts at the same x.
// In a form too narrow for that the Stage Name field keeps a flexible width and the captions wrap.
int ConnectView::serverLabelColumnNeed()
{
    return jmax(SbTextFit::labelWidth(*mServerGroupStaticLabel), SbTextFit::labelWidth(*mServerGroupPassStaticLabel),
                SbTextFit::labelWidth(*mServerHostStaticLabel));
}

// Height of a label's text wrapped to <width>
static int wrappedLabelHeight(Label & l, int width)
{
    const Font f = l.getLookAndFeel().getLabelFont(l);
    const auto border = l.getLookAndFeel().getLabelBorderSize(l);
    AttributedString as;
    as.append(l.getText(), f);
    as.setWordWrap(AttributedString::byWord);
    TextLayout tl;
    tl.createLayout(as, (float) jmax(20, width - border.getLeftAndRight()));
    return (int) std::ceil(f.getHeight() * (float) jmax(1, tl.getNumLines())) + border.getTopAndBottom() + 1;
}

void ConnectView::sizeServerLabelColumn(int formWidth)
{
    const int fieldFloor = 120 + (jmax(0, jmin(400, formWidth) - 258) * 4 + 4) / 5;
    const int col = jmax(40, jmin(serverLabelColumnNeed(), formWidth - 4 - 2 * 4 - fieldFloor));

    for (auto * row : { &servGroupBox, &servGroupPassBox, &servUserBox, &servInstrumentBox, &servInstrumentHelpBox, &servAddressBox }) {
        if (row->items.isEmpty()) continue;
        auto & item = row->items.getReference(0);
        item.width = (float) col;
        item.minWidth = (float) col;
        item.flexGrow = 0.0f;
        item.flexShrink = 0.0f;
    }
}

void ConnectView::layoutServerForm()
{
    auto * vp = mServerConnectViewport.get();
    if (serverBox.items.isEmpty() || vp->getWidth() <= 0) return;

    // Wide enough for the whole caption column and a Stage Name field as wide as the name in it (237 px at least)
    const int groupNeed = jmax(237, SbTextFit::textWidth(mServerGroupEditor->getFont(), mServerGroupEditor->getText())
                                    + mServerGroupEditor->getLeftIndent() + 8 + 2);
    const int formWant = jmax(400, serverLabelColumnNeed() + groupNeed + 2 * 4 + 4);

    // Rows at their least height; the hint under the form gets every line it wraps to
    auto & info = *mServerAudioInfoLabel;
    const Font infoFont = info.getLookAndFeel().getLabelFont(info);
    int formW = 0, need = 0, topW = 0;
    auto lay = [&](int width) {
        formW = jmin(formWant, width);
        sizeServerLabelColumn(formW);
        // The text at the top may be wider than the form, up to the panel's width
        topW = jmin(width, jmax(formW, serverTopTextWidth()));
        const int textW = topW - 4 - 2 * 44 - 4;
        const int topH = jmax(36, wrappedLabelHeight(*mServerInfoLabel, textW) + wrappedLabelHeight(*mServerInfoSubLabel, textW) + 2);
        AttributedString as;
        as.append(info.getText(), infoFont);
        as.setWordWrap(AttributedString::byWord);
        TextLayout tl;
        tl.createLayout(as, (float) jmax(40, formW - 4 - info.getBorderSize().getLeftAndRight()));
        const int infoH = jmax(30, (int) std::ceil(infoFont.getHeight() * (float) jmax(1, tl.getNumLines()))
                                   + info.getBorderSize().getTopAndBottom() + 2);
        need = 0;
        for (auto & item : serverBox.items) {
            if (item.maxWidth != (float) FlexItem::notAssigned) item.maxWidth = (float) formW;
            if (item.associatedComponent == &info) {
                item.minHeight = item.height = (float) infoH;
                item.maxHeight = (float) jmax(60, infoH);
            }
            if (item.associatedFlexBox == &servStatusBox) {
                item.minHeight = item.height = (float) topH;
                item.maxHeight = (float) jmax(60, topH);
            }
            if (item.associatedFlexBox == &servInstrumentHelpBox) {   // a narrow form wraps the help line
                const int helpW = formW - 4 - (int) servInstrumentHelpBox.items.getReference(0).width - 2 * 4;
                item.minHeight = item.height = item.maxHeight = (float) jmax(16, wrappedLabelHeight(*mServerInstrumentHelpLabel, helpW));
            }
            need += (int) std::ceil(item.minHeight + item.margin.top + item.margin.bottom);
        }
    };

    int width = vp->getWidth();
    lay(width);
    if (vp->getHeight() < need) {   // the vertical scroll bar takes its width
        width -= vp->getScrollBarThickness();
        lay(width);
    }
    const int barH = mPrivateBar->heightFor(width);
    minHeight = need + barH;
    mServerConnectContainer->setBounds(0, 0, width, jmax(need + barH, vp->getHeight()));
    mPrivateBar->setBounds(0, 0, width, barH);
    serverBox.performLayout(mServerConnectContainer->getLocalBounds().withTrimmedTop(barH).withSizeKeepingCentre(formW, mServerConnectContainer->getHeight() - barH));

    // The top row again at its own width, centred over the form
    for (auto & item : serverBox.items)
        if (item.associatedFlexBox == &servStatusBox) {
            auto r = item.currentBounds;
            servStatusBox.performLayout(r.withX((float) (mServerConnectContainer->getWidth() - (topW - 4)) * 0.5f).withWidth((float) (topW - 4)));
        }
    placeServerInfo();
}

// Paste and copy buttons beside the top text, the text on its widest line
int ConnectView::serverTopTextWidth() const
{
    return jmax(SbTextFit::labelWidth(*mServerInfoLabel), SbTextFit::labelWidth(*mServerInfoSubLabel)) + 4 + 2 * 44 + 4;
}

// The top text: a line in the status font, a smaller grey line under it, both centred in the status slot
void ConnectView::placeServerInfo()
{
    const auto r = mServerStatusLabel->getBounds();
    const int h1 = wrappedLabelHeight(*mServerInfoLabel, r.getWidth());
    const int h2 = mServerInfoSubLabel->getText().isEmpty() ? 0 : wrappedLabelHeight(*mServerInfoSubLabel, r.getWidth());
    const int y = r.getY() + jmax(0, (r.getHeight() - h1 - h2) / 2);
    mServerInfoLabel->setBounds(r.getX(), y, r.getWidth(), jmin(h1, r.getHeight()));
    mServerInfoSubLabel->setBounds(r.getX(), y + h1, r.getWidth(), jmax(0, jmin(h2, r.getBottom() - y - h1)));
}

void ConnectView::showServerInfo(bool show)
{
    mServerInfoLabel->setVisible(show);
    mServerInfoSubLabel->setVisible(show);
}

// Connect to Stage with an empty Hub Server field: no attempt, a message that points at the field
bool ConnectView::hubServerMissing()
{
    if (mServerHostEditor->getText().upToFirstOccurrenceOf(":", false, false).trim().isNotEmpty()) return false;
    updateServerStatusLabel(TRANS("Type the stage's hub server into the Hub Server field below."), false);
    mServerHostEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
    mServerHostEditor->repaint();
    return true;
}

void ConnectView::configEditor(TextEditor *editor, bool passwd)
{
    editor->addListener(this);
    if (passwd)  {
        editor->setIndents(8, 6);
    } else {
        editor->setIndents(8, 8);
    }
}

void ConnectView::updateHostedDiagnosticsStatusChipFromResult(const String & resultText)
{
    if (resultText.containsIgnoreCase("FAILED")) {
        mHostedDiagnosticsStatusChip = "Self-check: FAIL";
    } else if (resultText.containsIgnoreCase("OK")) {
        mHostedDiagnosticsStatusChip = "Self-check: PASS";
    } else {
        mHostedDiagnosticsStatusChip = "Self-check: n/a";
    }
    processor.setHostedDiagnosticsStatusChipText(mHostedDiagnosticsStatusChip);
}

void ConnectView::updateNetworkModeUI()
{
    const auto mode = processor.getNetworkTopologyMode();
    const bool hosted = (mode == SonobusAudioProcessor::NetworkTopologyHostedMix);
    mNetworkModeCombo->setSelectedId(hosted ? 2 : 1, dontSendNotification);

    if (hosted) {
        mHostedDiagnosticsStatusChip = processor.getHostedDiagnosticsStatusChipText();
        const auto transportLabel = hostedControlTransportLabel(processor.getHostedControlTransportMode());

        // Plain statement of what the app does.
        String hostedInfo = TRANS("The hub server this stage runs on, e.g. stage.example.com:12999 or 203.0.113.10:12999.");
        mServerAudioInfoLabel->setText(hostedInfo, dontSendNotification);

        mServerAudioInfoLabel->setTooltip(TRANS("All audio is relayed through the hub as individual per-player streams."));
    } else {
        mHostedDiagnosticsStatusChip = "Self-check: n/a";
        processor.setHostedDiagnosticsStatusChipText(mHostedDiagnosticsStatusChip);
        mServerAudioInfoLabel->setText(TRANS("The connection server is only used to help users find each other, no audio passes through it. All audio is sent directly between users (peer to peer)."), dontSendNotification);
        mServerAudioInfoLabel->setTooltip({});
    }

    // Public Groups are disabled in all modes.
    mPublicServerStatusInfoLabel->setText(TRANS("Public Groups are not available in hub mode."), dontSendNotification);
    mPublicServerAddGroupButton->setEnabled(false);
    mPublicServerGroupEditor->setEnabled(false);
    mPublicGroupsListBox->setEnabled(false);

    layoutServerForm();   // the hint under the form may need another line
}

// Three tabs in every width: STAGES, RECENTS, PRIVATE STAGE. Tabs are found by their content, never by position.
int ConnectView::tabIndexOf(const Component * content) const
{
    for (int i = 0; i < mConnectTab->getNumTabs(); ++i)
        if (mConnectTab->getTabContentComponent(i) == content) return i;
    return -1;
}

bool ConnectView::recentsIsTab() const
{
    return tabIndexOf(mRecentsContainer.get()) >= 0;
}

bool ConnectView::stagesTabShowing() const
{
    return mConnectTab->getCurrentContentComponent() == mStagesView.get();
}

// The stage list fetches and pings only while it is on screen.
void ConnectView::updateStagesActive()
{
    if (mStagesView != nullptr) mStagesView->setActive(mTabsReady && isShowing() && stagesTabShowing());
}

static_assert(SbConnectBar::kMaxNameLength == SonobusAudioProcessor::kMaxUserNameLength, "one name length everywhere");

StringArray ConnectView::instrumentChoices()
{
    return SbConnectBar::instrumentChoices();
}

void ConnectView::refreshInstrument()
{
    const String stored = processor.getCurrentInstrument();
    if (! mServerInstrumentCombo->hasKeyboardFocus(true))
        mServerInstrumentCombo->setText(stored, dontSendNotification);
    mStagesView->connectBar().setInstrument(stored);
    mRecentsBar->setInstrument(stored);
    mPrivateBar->setInstrument(stored);
}

void ConnectView::refreshName()
{
    const String name = mServerUsernameEditor->getText().trim();
    mStagesView->connectBar().setPlayerName(name);
    mRecentsBar->setPlayerName(name);
    mPrivateBar->setPlayerName(name);
}

void ConnectView::wireConnectBar(SbConnectBar & bar)
{
    bar.setPlayerName(mServerUsernameEditor->getText().trim());
    bar.setInstrument(processor.getCurrentInstrument());
    bar.onNameChanged = [this](const String & name) { nameTyped(name); };
    bar.onNameCommitted = [this](const String & name) { nameCommitted(name); };
    bar.onInstrumentChanged = [this](const String & text) { instrumentPicked(text); };
}

// Typed in one tab, shown in all of them
void ConnectView::nameTyped(const String & name)
{
    if (! mServerUsernameEditor->hasKeyboardFocus(true) && mServerUsernameEditor->getText().trim() != name)
        mServerUsernameEditor->setText(name, false);
    refreshName();
    if (name.isNotEmpty()) mRecentsBar->setNotice({});
    processor.setCurrentUsername(name);   // not taken while connected
}

void ConnectView::putNameBack(const String & name)
{
    mServerUsernameEditor->setText(name, false);
    mStagesView->connectBar().resetPlayerName(name);
    mRecentsBar->resetPlayerName(name);
    mPrivateBar->resetPlayerName(name);
}

// On a hub stage a finished edit of the name is sent to the hub; everyone there sees it, nobody leaves.
void ConnectView::nameCommitted(const String & name)
{
    if (! processor.isConnectedToServer() || processor.getCurrentJoinedGroup().isEmpty()) return;
    const String shown = processor.getShownUsername();
    if (name == shown) return;
    if (name.isEmpty() || ! processor.renameOnStage(name)) { putNameBack(shown); return; }

    currConnectionInfo.userName = name;
    putNameBack(name);   // every name field shows it, wherever it was typed: the next join uses the same name
    mStagesView->showNotice({});
    if (onStageNameChanged) onStageNameChanged();

    // The hub answers at once. Another name back: the hub kept that one.
    Component::SafePointer<ConnectView> safe(this);
    Timer::callAfterDelay(2500, [safe, name] {
        if (safe == nullptr || ! safe->processor.isConnectedToServer()) return;
        const int state = safe->processor.getStageRenameState();
        const String now = safe->processor.getShownUsername();
        if (state == SonobusAudioProcessor::StageRenameRefused && now != name) {
            safe->currConnectionInfo.userName = now;
            safe->putNameBack(now);
            const String why = TRANS("That name is in use on this stage. You are still") + " " + now + ".";
            safe->mStagesView->showNotice(why);
            if (safe->onStageNameChanged) safe->onStageNameChanged();
            if (safe->onStageNameRefused) safe->onStageNameRefused(why);
        }
    });
}

void ConnectView::instrumentPicked(const String & text)
{
    processor.setCurrentInstrument(text);
    const String stored = processor.getCurrentInstrument();
    mServerInstrumentCombo->setText(stored, dontSendNotification);
    mStagesView->connectBar().setInstrument(stored, true);
    mRecentsBar->setInstrument(stored, true);
    mPrivateBar->setInstrument(stored, true);
    if (onInstrumentChanged) onInstrumentChanged();
}

void ConnectView::updateState()
{
    String locstr;
    locstr << processor.getLocalIPAddress().toString() << ":" << processor.getUdpLocalPort();
    mLocalAddressLabel->setText(locstr, dontSendNotification);

    resetPrivateGroupLabels();
    updateServerFieldsFromConnectionInfo();
    updateNetworkModeUI();

    updateRecents();

    refreshInstrument();

    if (firstTimeConnectShow) {
        if (recentsIsTab() && recentsListModel.getNumRows() > 0) {
            // show recents tab first
            mConnectTab->setCurrentTabIndex(tabIndexOf(mRecentsContainer.get()));
        } else {
            showPrivateGroupTab();
        }
        firstTimeConnectShow = false;
    }

    if (mConnectTab->getCurrentContentComponent() == mPublicServerConnectContainer.get()) {
        publicGroupLogin();
    }
}


void ConnectView::updateLayout()
{
    int minKnobWidth = 50;
    int minSliderWidth = 50;
    int minPannerWidth = 40;
    int maxPannerWidth = 100;
    int minitemheight = 36;
    int knobitemheight = 80;
    int minpassheight = 30;
    int setitemheight = 36;
    int minButtonWidth = 90;
    int sliderheight = 44;
    int inmeterwidth = 22 ;
    int outmeterwidth = 22 ;
    int servLabelWidth = 82;
    int iconheight = 24;
    int iconwidth = iconheight;
    int knoblabelheight = 18;
    int panbuttwidth = 26;

#if JUCE_IOS || JUCE_ANDROID
    // make the button heights a bit more for touchscreen purposes
    minitemheight = 44;
    knobitemheight = 90;
    minpassheight = 38;
    panbuttwidth = 32;
#endif

    localAddressBox.items.clear();
    localAddressBox.flexDirection = FlexBox::Direction::row;
    localAddressBox.items.add(FlexItem(60, 18, *mLocalAddressStaticLabel).withMargin(2).withFlex(1).withMaxWidth(110));
    localAddressBox.items.add(FlexItem(100, minitemheight, *mLocalAddressLabel).withMargin(2).withFlex(1).withMaxWidth(160));


    addressBox.items.clear();
    addressBox.flexDirection = FlexBox::Direction::row;
    addressBox.items.add(FlexItem(servLabelWidth, 18, *mRemoteAddressStaticLabel).withMargin(2).withFlex(0.25));
    addressBox.items.add(FlexItem(172, minitemheight, *mAddRemoteHostEditor).withMargin(2).withFlex(1));


    remoteBox.items.clear();
    remoteBox.flexDirection = FlexBox::Direction::column;
    remoteBox.items.add(FlexItem(5, 8).withFlex(0));
    remoteBox.items.add(FlexItem(180, minitemheight, addressBox).withMargin(2).withFlex(0));
    remoteBox.items.add(FlexItem(minButtonWidth, minitemheight, *mDirectConnectButton).withMargin(8).withFlex(0).withMinWidth(100));
    remoteBox.items.add(FlexItem(180, 2*minitemheight, *mDirectConnectDescriptionLabel).withMargin(2).withFlex(1).withMaxHeight(150));
    remoteBox.items.add(FlexItem(60, minitemheight, localAddressBox).withMargin(2).withFlex(0));
    remoteBox.items.add(FlexItem(10, 0).withFlex(1));

    servAddressBox.items.clear();
    servAddressBox.flexDirection = FlexBox::Direction::row;
    servAddressBox.items.add(FlexItem(servLabelWidth, minpassheight, *mServerHostStaticLabel).withMargin(2).withFlex(1));
    servAddressBox.items.add(FlexItem(172, minpassheight, *mServerHostEditor).withMargin(2).withFlex(1));
    servAddressBox.items.add(FlexItem(minPannerWidth, 4).withMargin(2).withFlex(0));   // the password row's eye: all three fields the same width

    servModeBox.items.clear();
    servModeBox.flexDirection = FlexBox::Direction::row;

    servUserBox.items.clear();
    servUserBox.flexDirection = FlexBox::Direction::row;
    servUserBox.items.add(FlexItem(servLabelWidth, minitemheight, *mServerUserStaticLabel).withMargin(2).withFlex(0.25));
    servUserBox.items.add(FlexItem(120, minitemheight, *mServerUsernameEditor).withMargin(2).withFlex(1));

    servInstrumentBox.items.clear();
    servInstrumentBox.flexDirection = FlexBox::Direction::row;
    servInstrumentBox.items.add(FlexItem(servLabelWidth, minitemheight, *mServerInstrumentStaticLabel).withMargin(2).withFlex(0.25));
    servInstrumentBox.items.add(FlexItem(120, minitemheight, *mServerInstrumentCombo).withMargin(2).withFlex(1));

    servInstrumentHelpBox.items.clear();
    servInstrumentHelpBox.flexDirection = FlexBox::Direction::row;
    servInstrumentHelpBox.items.add(FlexItem(servLabelWidth, 16).withMargin(FlexItem::Margin(0, 2, 0, 2)).withFlex(0.25));
    servInstrumentHelpBox.items.add(FlexItem(120, 16, *mServerInstrumentHelpLabel).withMargin(FlexItem::Margin(0, 2, 0, 2)).withFlex(1));

    servUserPassBox.items.clear();
    servUserPassBox.flexDirection = FlexBox::Direction::row;
    servUserPassBox.items.add(FlexItem(servLabelWidth, minpassheight, *mServerUserPassStaticLabel).withMargin(2).withFlex(1));
    servUserPassBox.items.add(FlexItem(90, minpassheight, *mServerUserPasswordEditor).withMargin(2).withFlex(1));

    servGroupBox.items.clear();
    servGroupBox.flexDirection = FlexBox::Direction::row;
    servGroupBox.items.add(FlexItem(servLabelWidth, minpassheight, *mServerGroupStaticLabel).withMargin(2).withFlex(0.25));
    servGroupBox.items.add(FlexItem(120, minpassheight, *mServerGroupEditor).withMargin(2).withFlex(1));
    servGroupBox.items.add(FlexItem(minPannerWidth, 4).withMargin(2).withFlex(0));

    servGroupPassBox.items.clear();
    servGroupPassBox.flexDirection = FlexBox::Direction::row;
    servGroupPassBox.items.add(FlexItem(servLabelWidth, minpassheight, *mServerGroupPassStaticLabel).withMargin(2).withFlex(1));
    servGroupPassBox.items.add(FlexItem(90, minpassheight, *mServerGroupPasswordEditor).withMargin(2).withFlex(1));
    servGroupPassBox.items.add(FlexItem(minPannerWidth, minitemheight, *mServerGroupPasswordShowButton).withMargin(2).withFlex(0));

    servStatusBox.items.clear();
    servStatusBox.flexDirection = FlexBox::Direction::row;
#if !(JUCE_IOS || JUCE_ANDROID)
    servStatusBox.items.add(FlexItem(minPannerWidth, minitemheight, *mServerPasteButton).withMargin(2).withFlex(0).withMaxHeight(minitemheight));
#endif
    servStatusBox.items.add(FlexItem(servLabelWidth, minpassheight, *mServerStatusLabel).withMargin(2).withFlex(1));
#if !(JUCE_IOS || JUCE_ANDROID)
    servStatusBox.items.add(FlexItem(minPannerWidth, minitemheight, *mServerCopyButton).withMargin(2).withFlex(0).withMaxHeight(minitemheight));
#else
    servStatusBox.items.add(FlexItem(minPannerWidth, minitemheight, *mServerShareButton).withMargin(2).withFlex(0).withMaxHeight(minitemheight));
#endif

    servButtonBox.items.clear();
    servButtonBox.flexDirection = FlexBox::Direction::row;
    servButtonBox.items.add(FlexItem(5, 3).withFlex(0.1));
    servButtonBox.items.add(FlexItem(minButtonWidth, minitemheight, *mServerConnectButton).withMargin(2).withFlex(1).withMaxWidth(300));
    servButtonBox.items.add(FlexItem(5, 3).withFlex(0.1));



    int maxservboxwidth = 400;

    // The name, the instrument and Connect are in the bar above; here: the text, the hub, the stage and its password
    serverBox.items.clear();
    serverBox.flexDirection = FlexBox::Direction::column;
    serverBox.items.add(FlexItem(5, 3).withFlex(0));
    // Status line: room for two lines of its text even in a short window
    serverBox.items.add(FlexItem(80, minitemheight, servStatusBox).withMargin(2).withFlex(0).withMaxWidth(maxservboxwidth).withMaxHeight(60));
    serverBox.items.add(FlexItem(5, 8).withFlex(0));
    serverBox.items.add(FlexItem(100, minpassheight, servAddressBox).withMargin(2).withFlex(0).withMaxWidth(maxservboxwidth));
    serverBox.items.add(FlexItem(80, minpassheight, *mServerAudioInfoLabel).withMargin(2).withFlex(0).withMaxWidth(maxservboxwidth).withMaxHeight(60));
    serverBox.items.add(FlexItem(5, 4).withFlex(0));
    serverBox.items.add(FlexItem(180, minpassheight, servGroupBox).withMargin(2).withFlex(0).withMaxWidth(maxservboxwidth));
    serverBox.items.add(FlexItem(180, minpassheight, servGroupPassBox).withMargin(2).withFlex(0).withMaxWidth(maxservboxwidth));
    serverBox.items.add(FlexItem(5, 10).withFlex(1));

    minHeight = 7*minitemheight + 2*minpassheight + 62;

    // public groups stuff

    int staticlabelmaxw = 180;

    publicServAddressBox.items.clear();
    publicServAddressBox.flexDirection = FlexBox::Direction::row;
    publicServAddressBox.items.add(FlexItem(servLabelWidth, minitemheight, *mPublicServerHostStaticLabel).withMargin(2).withFlex(1).withMaxWidth(staticlabelmaxw));
    publicServAddressBox.items.add(FlexItem(150, minpassheight, *mPublicServerHostEditor).withMargin(2).withFlex(1).withMaxWidth(220));
    publicServAddressBox.items.add(FlexItem(servLabelWidth, minitemheight, *mPublicServerStatusInfoLabel).withMargin(2).withFlex(0.75));

    publicServUserBox.items.clear();
    publicServUserBox.flexDirection = FlexBox::Direction::row;
    publicServUserBox.items.add(FlexItem(servLabelWidth, minitemheight, *mPublicServerUserStaticLabel).withMargin(2).withFlex(1).withMaxWidth(staticlabelmaxw));
    publicServUserBox.items.add(FlexItem(172, minitemheight, *mPublicServerUsernameEditor).withMargin(2).withFlex(1));

    publicAddGroupBox.items.clear();
    publicAddGroupBox.flexDirection = FlexBox::Direction::row;
    publicAddGroupBox.items.add(FlexItem(100, minitemheight, *mPublicServerInfoStaticLabel).withMargin(2).withFlex(0.5));
    publicAddGroupBox.items.add(FlexItem(100, minitemheight, *mPublicServerAddGroupButton).withMargin(2).withFlex(1).withMaxWidth(180));
    //publicAddGroupBox.items.add(FlexItem(4, 8).withFlex(0.25));
    publicAddGroupBox.items.add(FlexItem(100, minitemheight, *mPublicServerGroupEditor).withMargin(2).withFlex(1));


    int maxpubservboxwidth = 600;

    publicGroupsBox.items.clear();
    publicGroupsBox.flexDirection = FlexBox::Direction::column;
    publicGroupsBox.items.add(FlexItem(5, 3).withFlex(0));
    publicGroupsBox.items.add(FlexItem(100, minitemheight, publicServAddressBox).withMargin(2).withFlex(0));
    publicGroupsBox.items.add(FlexItem(5, 4).withFlex(0));
    publicGroupsBox.items.add(FlexItem(180, minitemheight, publicServUserBox).withMargin(2).withFlex(0).withMaxWidth(maxpubservboxwidth));
    publicGroupsBox.items.add(FlexItem(5, 4).withFlex(0));
    publicGroupsBox.items.add(FlexItem(180, minitemheight, publicAddGroupBox).withMargin(2).withFlex(0).withMaxWidth(maxpubservboxwidth));
    publicGroupsBox.items.add(FlexItem(5, 7).withFlex(0));
    publicGroupsBox.items.add(FlexItem(100, minitemheight, *mPublicGroupComponent).withMargin(2).withFlex(1));

    // recents
    clearRecentsBox.items.clear();
    clearRecentsBox.flexDirection = FlexBox::Direction::row;
    clearRecentsBox.items.add(FlexItem(6, 5).withMargin(0).withFlex(0));
    clearRecentsBox.items.add(FlexItem(minButtonWidth, minitemheight, *mClearRecentsButton).withMargin(0).withFlex(0));
    clearRecentsBox.items.add(FlexItem(8, 5).withMargin(0).withFlex(0));
    clearRecentsBox.items.add(FlexItem(60, minitemheight, *mRecentsHintLabel).withMargin(0).withFlex(1));

    recentsBox.items.clear();
    recentsBox.flexDirection = FlexBox::Direction::column;
    recentsBox.items.add(FlexItem(minButtonWidth, minitemheight, *mRecentsListBox).withMargin(FlexItem::Margin(0, 6, 6, 6)).withFlex(1));
    recentsBox.items.add(FlexItem(minButtonWidth, minitemheight, clearRecentsBox).withMargin(1).withFlex(0));
    recentsBox.items.add(FlexItem(10, 5).withMargin(0).withFlex(0));

    // main layout
    connectTitleBox.items.clear();
    connectTitleBox.flexDirection = FlexBox::Direction::row;
    connectTitleBox.items.add(FlexItem(50, minitemheight, *mConnectCloseButton).withMargin(2));
    connectTitleBox.items.add(FlexItem(80, minitemheight, *mConnectTitle).withMargin(2).withFlex(1));
    connectTitleBox.items.add(FlexItem(50, minitemheight).withMargin(2));   // Spacer

    connectHorizBox.items.clear();
    connectHorizBox.flexDirection = FlexBox::Direction::row;
    connectHorizBox.items.add(FlexItem(100, 100, *mConnectTab).withMargin(3).withFlex(1));

    mainBox.items.clear();
    mainBox.flexDirection = FlexBox::Direction::column;
    mainBox.items.add(FlexItem(100, minitemheight, connectTitleBox).withMargin(3).withFlex(0));
    mainBox.items.add(FlexItem(100, 100, connectHorizBox).withMargin(3).withFlex(1));


}

void ConnectView::resized()  {



    mConnectComponentBg->setRectangle (getLocalBounds().toFloat());



    mainBox.performLayout(getLocalBounds().reduced(2, 2));
    {   // In a wide window the tabs and what they show share one centred column
        const auto b = mConnectTab->getBounds();
        const int maxW = roundToInt(1600.0f * SonoLookAndFeel::getFontScale());   // wide screens show more of each row
        if (b.getWidth() > maxW) mConnectTab->setBounds(b.withSizeKeepingCentre(maxW, b.getHeight()));
    }

    layoutServerForm();

    //mPublicServerConnectContainer->setBounds(0,0,
    //                                   mPublicServerConnectViewport->getWidth() - (mPublicServerConnectViewport->getHeight() < minServerConnectHeight ? mPublicServerConnectViewport->getScrollBarThickness() : 0 ),
    //                                   jmax(minServerConnectHeight, mPublicServerConnectViewport->getHeight()));



    publicGroupsBox.performLayout(mPublicServerConnectContainer->getLocalBounds());
    //publicGroupsBox.performLayout(mPublicServerConnectContainer->getLocalBounds().withSizeKeepingCentre(jmin(400, mPublicServerConnectContainer->getWidth()), mPublicServerConnectContainer->getHeight()));

    mPublicGroupsListBox->setBounds(mPublicGroupComponent->getLocalBounds().reduced(4).withTrimmedTop(10));


    layoutRecents();


    if (isVisible()) {
        mRecentsListBox->updateContent();
    }
    if (mFocusRing) mFocusRing->setBounds(getLocalBounds());
}

// Recents is a tab in every width; in a wide window the list keeps a readable width.
void ConnectView::layoutRecents()
{
    if (recentsBox.items.isEmpty() || mRecentsContainer == nullptr || mRecentsBar == nullptr) return;
    auto area = mRecentsContainer->getLocalBounds();
    mRecentsBar->setBounds(area.removeFromTop(mRecentsBar->heightFor(area.getWidth())));
    mRecentsHeader->setBounds(area.removeFromTop(26).reduced(6, 0));
    recentsBox.performLayout(area);
}

void ConnectView::recentSelectionChanged()
{
    const auto * info = recentsListModel.recentAt(mRecentsListBox->getSelectedRow());
    mRecentsBar->setSelected(info != nullptr ? TRANS("Selected:") + " " + info->groupName : String());
    mRecentsBar->setCanConnect(info != nullptr);
}

void ConnectView::connectRecent(int row)
{
    const auto * recent = recentsListModel.recentAt(row);
    if (recent == nullptr) return;
    AooServerConnectionInfo info = *recent;   // copy: the list may refresh while connecting
    const String name = mRecentsBar->getPlayerName();
    if (name.isEmpty()) {
        mRecentsBar->setNameMissing(true);
        mRecentsBar->setNotice(TRANS("Enter your name first."));
        return;
    }
    mRecentsBar->setNotice({});
    info.userName = name;
    connectWithInfo(info);
    updateServerFieldsFromConnectionInfo();
}

void ConnectView::groupJoinFailed()
{
    mServerGroupPasswordEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
    mServerGroupPasswordEditor->repaint();
}


void ConnectView::showActiveGroupTab()
{

    if (mConnectTab->getCurrentContentComponent() != mServerConnectViewport.get()) {
        showPrivateGroupTab();
    }
}

void ConnectView::showPrivateGroupTab()
{
    mConnectTab->setCurrentTabIndex(tabIndexOf(mServerConnectViewport.get()));
}

void ConnectView::showPublicGroupTab()
{
    showPrivateGroupTab();   // there is no public group tab
}

void ConnectView::showStagesTab()
{
    mConnectTab->setCurrentTabIndex(tabIndexOf(mStagesView.get()));
}

void ConnectView::setBrowseOnly(bool browse)
{
    if (mBrowseOnly == browse) return;
    mBrowseOnly = browse;
    mConnectTab->setTabBarDepth(browse ? 0 : 36);
    mConnectTitle->setText(browse ? TRANS("Stages") : TRANS("Connect"), dontSendNotification);
    if (browse) showStagesTab();
}

bool ConnectView::getServerGroupAndPasswordText(String & retgroup, String & retpass) const
{
    if (mConnectTab->getCurrentContentComponent() == mServerConnectViewport.get()) {
        retgroup = mServerGroupEditor->getText().trim();
        retpass = mServerGroupPasswordEditor->getText();
        return true;
    }
    return false;
}

void ConnectView::visibilityChanged ()
{
    if (mFocusRing) mFocusRing->setActive(false);
    if (!isVisible()) {
        // force password show to off here
        mServerGroupPasswordShowButton->setToggleState(false, dontSendNotification);
        currConnectionInfo.userName = processor.isConnectedToServer() ? processor.getShownUsername() : mServerUsernameEditor->getText().trim();
        currConnectionInfo.groupName = mServerGroupEditor->getText().trim();
        currConnectionInfo.groupPassword = mServerGroupPasswordEditor->getText();
        updateState();
    }
    updateStagesActive();
}


void ConnectView::connectTabChanged (int newCurrentTabIndex)
{
    if (! mTabsReady) return;   // tabs are still being built

    if (mConnectTab->getTabContentComponent(newCurrentTabIndex) == mServerConnectViewport.get()) {
        resetPrivateGroupLabels();
    }
    updateStagesActive();

    // A tab opened with the mouse: the keyboard continues in that tab, not on a control of the hidden one.
    if (isShowing()) {
        auto * f = Component::getCurrentlyFocusedComponent();
        if (f == nullptr || ! isParentOf(f) || ! f->isShowing()) focusFirstInTab();   // keep the keyboard inside this window
    }

}

void ConnectView::publicGroupLogin()
{
    // Public groups are disabled in SonoBus RP.
    return;

    String hostport = mPublicServerHostEditor->getText();
    DBG("Public host enter pressed");
    // parse it
    StringArray toks = StringArray::fromTokens(hostport, ":", "");
    String host = DEFAULT_SERVER_HOST;
    int port = processor.isHostedMixModeEnabled() ? DEFAULT_HUB_SERVER_PORT : DEFAULT_SERVER_PORT;   // Hub default when no port typed

    if (toks.size() >= 1) {
        host = toks[0].trim();
    }
    if (toks.size() >= 2) {
        port = toks[1].trim().getIntValue();
    }

    AooServerConnectionInfo info;
    info.userName = mPublicServerUsernameEditor->getText().trim();
    info.serverHost = host;
    info.serverPort = port;

    bool connchanged = (info.serverHost != currConnectionInfo.serverHost
                        || info.serverPort != currConnectionInfo.serverPort
                        || info.userName != currConnectionInfo.userName);

    if (connchanged
        || !processor.getWatchPublicGroups()
        || !processor.isConnectedToServer()
        ) {

        if (connchanged && processor.isConnectedToServer()) {
            processor.disconnectFromServer();
            listeners.call(&ConnectView::Listener::peersRemoved, this);
        }
        else if (!processor.getWatchPublicGroups() && processor.isConnectedToServer()) {
            processor.setWatchPublicGroups(true);
        }

        if (!processor.isConnectedToServer()) {

            Component::SafePointer<ConnectView> safe(this);
            Timer::callAfterDelay(100, [safe, info] {
                if (safe == nullptr) return;
                safe->connectWithInfo(info, true);
                safe->updatePublicGroups();
            });
        }
    }
}

bool ConnectView::copyInfoToClipboard(bool singleURL, String * retmessage)
{
    String message = TRANS("Share this link with others to connect with SonoBus RP:") + " \n";   

    String hostport = mServerHostEditor->getText().trim();

    // In hub mode the link carries the hub's shareable address (public host + server port, from the hub hello), not
    // the path this machine happened to dial.
    const bool hosted = processor.isHostedMixModeEnabled();
    if (hosted && processor.isConnectedToServer()) {
        const String lh = processor.getHubLinkHost();
        const int lp = processor.getHubLinkPort();
        if (lh.isNotEmpty() && lp > 0) hostport = lh + ":" + String(lp);
    }
    if (hostport.upToFirstOccurrenceOf(":", false, false).trim().isEmpty()) return false;   // no hub server typed yet

    String groupName;
    String groupPassword;

    if (!processor.isConnectedToServer()) {
        if (mConnectTab->getCurrentContentComponent() == mServerConnectViewport.get()) {
            groupName = mServerGroupEditor->getText().trim();
            groupPassword = mServerGroupPasswordEditor->getText();
        }
    } else {
        groupName = currConnectionInfo.groupName;
        groupPassword = currConnectionInfo.groupPassword;
    }

    // The invite is a web link, clickable everywhere; its page hands the stage to the app.
    // A password goes after '#', which browsers do not send to the web server.
    if (groupName.isNotEmpty()) {
        URL url = URL("https://stages.randomplanet.com/join").withParameter("s", hostport).withParameter("g", groupName);

        if (processor.isConnectedToServer() && currConnectionInfo.groupIsPublic) {
            url = url.withParameter("public", "1");
        }

        String link = url.toString(true);
        if (groupPassword.isNotEmpty()) {
            link << "#p=" << URL::addEscapeChars(groupPassword, true);
        }

        message += link;
        message += "\n";

        if (singleURL) {
            message = link;
        }
        SystemClipboard::copyTextToClipboard(message);

        if (retmessage) {
            *retmessage = message;
        }

        return true;
    }
    return false;
}


void ConnectView::textEditorReturnKeyPressed (TextEditor& ed)
{
    DBG("Return pressed");

    // Enter in a Private Stage field connects, the same as the Connect button.
    if (&ed == mServerHostEditor.get() || &ed == mServerGroupEditor.get() || &ed == mServerGroupPasswordEditor.get()
        || &ed == mServerUsernameEditor.get() || &ed == mServerUserPasswordEditor.get()) {
        if (isVisible()) {
            buttonClicked(mServerConnectButton.get());
            return;
        }
    }

    if (&ed == mPublicServerHostEditor.get() || &ed == mPublicServerUsernameEditor.get()) {
        publicGroupLogin();
    }
    else if (&ed == mPublicServerGroupEditor.get()) {
        buttonClicked(mPublicServerAddGroupButton.get());
    }


    if (isVisible() && mServerConnectButton->isShowing()) {
        //mServerConnectButton->setWantsKeyboardFocus(true);
        SonoAccessibility::scrollIntoView(mServerConnectButton.get());
        mServerConnectButton->grabKeyboardFocus();
        //mServerConnectButton->setWantsKeyboardFocus(false);
    }
    else if (isVisible() && mPublicServerAddGroupButton->isShowing()) {
        //mServerConnectButton->setWantsKeyboardFocus(true);
        SonoAccessibility::scrollIntoView(mPublicServerAddGroupButton.get());
        mPublicServerAddGroupButton->grabKeyboardFocus();
        //mServerConnectButton->setWantsKeyboardFocus(false);
    }
    //else if (isVisible() && mDirectConnectButton->isShowing()) {
        //mServerConnectButton->setWantsKeyboardFocus(true);
    //    mDirectConnectButton->grabKeyboardFocus();
        //mServerConnectButton->setWantsKeyboardFocus(false);
    //}
}

void ConnectView::textEditorEscapeKeyPressed (TextEditor& ed)
{
    DBG("escape pressed");
    if (isVisible()) {
        //mServerConnectButton->setWantsKeyboardFocus(true);
        SonoAccessibility::scrollIntoView(mServerConnectButton.get());
        mServerConnectButton->grabKeyboardFocus();
        //mServerConnectButton->setWantsKeyboardFocus(false);
    }
    //grabKeyboardFocus();
}

void ConnectView::textEditorTextChanged (TextEditor& ed)
{
    if (&ed == mServerGroupEditor.get()) layoutServerForm();   // a longer stage name widens the form
    if (&ed == mServerHostEditor.get()) {
        mServerHostEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
        mServerHostEditor->repaint();
        if (mServerStatusLabel->isVisible() && !processor.isConnectedToServer()) resetPrivateGroupLabels();   // the message is answered
    }

    if (&ed == mServerUsernameEditor.get()) {
        nameTyped(ed.getText().trim());
    }
    else if (&ed == mPublicServerUsernameEditor.get()) {
        // try to set the current username, it will fail if we are connected, no big deal
        processor.setCurrentUsername(ed.getText().trim());
    }
}


void ConnectView::textEditorFocusLost (TextEditor& ed)
{
    // only one we care about live is udp port
    if (&ed == mPublicServerHostEditor.get() || &ed == mPublicServerUsernameEditor.get()) {
        publicGroupLogin();
    }
    else if (&ed == mServerUsernameEditor.get()) {
        nameCommitted(ed.getText().trim());
    }

}

void ConnectView::buttonClicked (Button* buttonThatWasClicked)
{
    if (buttonThatWasClicked == mDirectConnectButton.get()) {
        if (processor.getNetworkTopologyMode() == SonobusAudioProcessor::NetworkTopologyHostedMix) {
            showPopTip(TRANS("Direct peer connect is disabled in Hosted Mix mode."), 2500, mDirectConnectButton.get(), 220);
            return;
        }

        String hostport = mAddRemoteHostEditor->getText();
        //String port = mAddRemotePortEditor->getText();
        // parse it
        StringArray toks = StringArray::fromTokens(hostport, ":/ ", "");
        String host;
        int port = 11000;

        if (toks.size() >= 1) {
            host = toks[0].trim();
        }
        if (toks.size() >= 2) {
            port = toks[1].trim().getIntValue();
        }

        if (host.isNotEmpty() && port != 0) {
            if (processor.connectRemotePeer(host, port, "", "", processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainRecvMute)->getValue() == 0)) {
                setVisible(false);
                if (auto * callout = dynamic_cast<CallOutBox*>(directConnectCalloutBox.get())) {
                    callout->dismiss();
                    directConnectCalloutBox = nullptr;
                }
            }
        }

    }
    else if (buttonThatWasClicked == mServerConnectButton.get()) {
        if (hubServerMissing()) return;
        bool wasconnected = false;
        if (processor.isConnectedToServer()) {

            //mConnectionTimeLabel->setText(TRANS("Total: ") + SonoUtility::durationToString(processor.getElapsedConnectedTime(), true), dontSendNotification);

            processor.disconnectFromServer();
            listeners.call(&ConnectView::Listener::peersRemoved, this);
            //updateState();
            wasconnected = true;

        }

        String hostport = mServerHostEditor->getText();

        // parse it
        StringArray toks = StringArray::fromTokens(hostport, ":", "");
        String host = DEFAULT_SERVER_HOST;
        int port = processor.isHostedMixModeEnabled() ? DEFAULT_HUB_SERVER_PORT : DEFAULT_SERVER_PORT;   // Hub default when no port typed

        if (toks.size() >= 1) {
            host = toks[0].trim();
        }
        if (toks.size() >= 2) {
            port = toks[1].trim().getIntValue();
        }

        AooServerConnectionInfo info;
        info.userName = mServerUsernameEditor->getText().trim();
        info.groupName = mServerGroupEditor->getText().trim();
        info.groupPassword = mServerGroupPasswordEditor->getText();
        info.groupIsPublic = false;
        info.serverHost = host;
        info.serverPort = port;

        connectWithInfo(info);

        listeners.call(&ConnectView::Listener::connectionsChanged, this);

        //mConnectionTimeLabel->setText("", dontSendNotification);

    }
    else if (buttonThatWasClicked == mPublicServerAddGroupButton.get()) {

        if (processor.getNetworkTopologyMode() == SonobusAudioProcessor::NetworkTopologyHostedMix) {
            mPublicServerStatusInfoLabel->setText(TRANS("Hosted Mix mode currently uses private-stage flow only."), dontSendNotification);
            return;
        }

        String hostport = mPublicServerHostEditor->getText();

        // parse it
        StringArray toks = StringArray::fromTokens(hostport, ":", "");
        String host = DEFAULT_SERVER_HOST;
        int port = processor.isHostedMixModeEnabled() ? DEFAULT_HUB_SERVER_PORT : DEFAULT_SERVER_PORT;   // Hub default when no port typed

        if (toks.size() >= 1) {
            host = toks[0].trim();
        }
        if (toks.size() >= 2) {
            port = toks[1].trim().getIntValue();
        }

        AooServerConnectionInfo info;
        info.userName = mPublicServerUsernameEditor->getText().trim();
        info.groupName = mPublicServerGroupEditor->getText().trim();
        info.groupPassword = "";
        info.groupIsPublic = true;
        info.serverHost = host;
        info.serverPort = port;

        connectWithInfo(info);

        listeners.call(&ConnectView::Listener::connectionsChanged, this);

        //mConnectionTimeLabel->setText("", dontSendNotification);

    }
    else if (buttonThatWasClicked == mServerGroupPasswordShowButton.get()) {
        mServerGroupPasswordShowButton->setToggleState(!mServerGroupPasswordShowButton->getToggleState(), dontSendNotification);
        currConnectionInfo.userName = mServerUsernameEditor->getText().trim();
        currConnectionInfo.groupName = mServerGroupEditor->getText().trim();
        currConnectionInfo.groupPassword = mServerGroupPasswordEditor->getText();
        updateState();
    }
    else if (buttonThatWasClicked == mServerPasteButton.get()) {
        if (attemptToPasteConnectionFromClipboard()) {
            updateServerFieldsFromConnectionInfo();
            updateServerStatusLabel(TRANS("Filled in Stage information from clipboard! Press 'Connect to Stage' to join..."), false);
        }
    }
    else if (buttonThatWasClicked == mServerCopyButton.get()) {
        if (copyInfoToClipboard()) {
            showPopTip(TRANS("Copied connection info to clipboard for you to share with others"), 3000, mServerCopyButton.get());
        }
        else if (mServerHostEditor->getText().trim().isEmpty() && !processor.isConnectedToServer()) {
            showPopTip(TRANS("Type the stage's hub server first."), 3000, mServerCopyButton.get());
        }
    }
    else if (buttonThatWasClicked == mServerShareButton.get()) {
        String message;
        bool singleurl = true;
#if JUCE_IOS || JUCE_ANDROID
        singleurl = true;
#endif
        if (copyInfoToClipboard(singleurl, &message)) {
            URL url(message);
            SafePointer<ConnectView> safeThis(this);
            if (url.isWellFormed()) {
                Array<URL> urlarray;
                urlarray.add(url);
                mScopedShareBox = ContentSharer::shareFilesScoped(urlarray, [safeThis](bool result, const String& msg){ DBG("url share returned " << (int)result << " : " <<  msg);
                    safeThis->mScopedShareBox = {};
                });
            } else {
                mScopedShareBox = ContentSharer::shareTextScoped(message, [safeThis](bool result, const String& msg){ DBG("share returned " << (int)result << " : " << msg);
                    safeThis->mScopedShareBox = {};
                });
            }
        }

        //copyInfoToClipboard();
        //showPopTip(TRANS("Copied connection info to clipboard for you to share with others"), 3000, mServerCopyButton.get());
    }
    else if (buttonThatWasClicked == mConnectCloseButton.get()) {
        setVisible(false);

        processor.setWatchPublicGroups(false);

        updateState();
    }
    else if (buttonThatWasClicked == mConnectMenuButton.get()) {

        showAdvancedMenu();
    }
    else if (buttonThatWasClicked == mClearRecentsButton.get()) {
        processor.clearRecentServerConnectionInfos();
        updateRecents();
    }

}

void ConnectView::showAdvancedMenu()
{
    // Everything below is hosted-control transport debug tooling (copy diagnostics JSON, self-checks, injected
    // lifecycle states). The button is hidden because building this menu stalls and can crash the app.
    return;
    // jlc
    Array<GenericItemChooserItem> items;
    const bool hosted = processor.getNetworkTopologyMode() == SonobusAudioProcessor::NetworkTopologyHostedMix;
    const int rawConnectIndex = 0;
    int transportToggleIndex = -1;
    int diagnosticsCopyIndex = -1;
    int diagnosticsPrettyCopyIndex = -1;
    int diagnosticsSummaryCopyIndex = -1;
    int diagnosticsWsGuardrailsCompactCopyIndex = -1;
    int diagnosticsTriageBundleCopyIndex = -1;
    int diagnosticsTimeoutCopyIndex = -1;
    int diagnosticsReconnectCopyIndex = -1;
    int diagnosticsTimingCompactCopyIndex = -1;
    int diagnosticsTimingReconnectBundleCopyIndex = -1;
    int diagnosticsTimingReconnectBundleJsonCopyIndex = -1;
    int diagnosticsSelfCheckIndex = -1;
    int diagnosticsCompositeSelfCheckIndex = -1;
    int diagnosticsCompositeSmokeIndex = -1;
    int diagnosticsMigrationSelfCheckIndex = -1;
    int diagnosticsValueTreeMigrationSelfCheckIndex = -1;
    int diagnosticsResetIndex = -1;
    int diagnosticsStatusChipResetIndex = -1;
    int diagnosticsCopyQueuedCommandsIndex = -1;
    int diagnosticsCopyQueuedPayloadsIndex = -1;
    int diagnosticsFlushQueueIndex = -1;
    int diagnosticsSimulateWsTimeoutIndex = -1;
    int diagnosticsInjectWsStateIndex = -1;
    String flushBlockedReason;
    String timeoutSimBlockedReason;
    bool canFlushWsQueue = false;
    bool canSimulateWsTimeout = false;
    String triageBundleBlockedReason;
    String compositeSmokeBlockedReason;
    String timingReconnectBundleBlockedReason;
    String wsTimingTelemetryBlockedReason;
    String wsQueuedSnapshotBlockedReason;
    bool canCopyTimingReconnectBundle = false;
    bool canCopyWsTimingTelemetry = false;
    bool canCopyWsCompositeSmokeBundle = false;
    bool canCopyWsQueuedSnapshots = false;
    bool canCopyWsGuardrailsCompactLine = false;

    items.add(GenericItemChooserItem(TRANS("Connect to Raw Address..."), {}, nullptr, false, hosted));
    String transportBlockReason;
    const bool canSwitchHostedTransport = !hosted || processor.canSwitchHostedControlTransport(&transportBlockReason);

    if (hosted) {
        const bool wsTransportActive = processor.getHostedControlTransportMode() == SonobusAudioProcessor::HostedControlTransportWebSocket;
        const auto transportLabel = hostedControlTransportLabel(processor.getHostedControlTransportMode());
        String toggleLabel = TRANS("Hosted Control Transport (debug):") + String(" ") + transportLabel;
        if (!canSwitchHostedTransport && transportBlockReason.isNotEmpty()) {
            toggleLabel << String(" [") << TRANS("blocked") << String(": ") << transportBlockReason << String("]");
        }

        transportToggleIndex = items.size();
        items.add(GenericItemChooserItem(toggleLabel, {}, nullptr, false, !canSwitchHostedTransport));

        diagnosticsCopyIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Copy Hosted Diagnostics JSON (debug)")));

        diagnosticsPrettyCopyIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Copy Hosted Diagnostics JSON (pretty, debug)")));

        diagnosticsSummaryCopyIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Copy Hosted Diagnostics Summary (debug)")));

        diagnosticsWsGuardrailsCompactCopyIndex = items.size();
        const auto wsGuardrailCompactLine = processor.getHostedWsDebugCopyGuardrailsCompactLineForDebugCopyAction();
        canCopyWsGuardrailsCompactLine = wsGuardrailCompactLine.isNotEmpty();
        String wsGuardrailsCopyLabel = TRANS("Copy Hosted WS Debug-Copy Guardrails (from JSON, debug)");
        if (!canCopyWsGuardrailsCompactLine) {
            wsGuardrailsCopyLabel << String(" [") << TRANS("blocked") << String(": unavailable, transport=") << transportLabel << String("]");
        }
        items.add(GenericItemChooserItem(wsGuardrailsCopyLabel, {}, nullptr, false, !canCopyWsGuardrailsCompactLine));

        diagnosticsTriageBundleCopyIndex = items.size();
        const bool canCopyTriageBundle = processor.canCopyHostedWsTriageBundleTelemetry(&triageBundleBlockedReason);
        String triageBundleLabel = TRANS("Copy Hosted Diagnostics Triage Bundle (debug)");
        if (triageBundleBlockedReason.isNotEmpty()) {
            triageBundleLabel << String(" [") << TRANS("blocked") << String(": ") << triageBundleBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(triageBundleLabel, {}, nullptr, false, !canCopyTriageBundle));

        canCopyWsTimingTelemetry = processor.canCopyHostedWsTimingReconnectTelemetry(&wsTimingTelemetryBlockedReason);

        diagnosticsTimeoutCopyIndex = items.size();
        String timeoutTelemetryLabel = TRANS("Copy Hosted WS Connect-Timeout Telemetry (debug)");
        if (wsTimingTelemetryBlockedReason.isNotEmpty()) {
            timeoutTelemetryLabel << String(" [") << TRANS("blocked") << String(": ") << wsTimingTelemetryBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(timeoutTelemetryLabel, {}, nullptr, false, !canCopyWsTimingTelemetry));

        diagnosticsReconnectCopyIndex = items.size();
        String reconnectTelemetryLabel = TRANS("Copy Hosted WS Reconnect Telemetry (debug)");
        if (wsTimingTelemetryBlockedReason.isNotEmpty()) {
            reconnectTelemetryLabel << String(" [") << TRANS("blocked") << String(": ") << wsTimingTelemetryBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(reconnectTelemetryLabel, {}, nullptr, false, !canCopyWsTimingTelemetry));

        diagnosticsTimingCompactCopyIndex = items.size();
        String timingCompactLabel = TRANS("Copy Hosted WS Timing Telemetry (compact, debug)");
        if (wsTimingTelemetryBlockedReason.isNotEmpty()) {
            timingCompactLabel << String(" [") << TRANS("blocked") << String(": ") << wsTimingTelemetryBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(timingCompactLabel, {}, nullptr, false, !canCopyWsTimingTelemetry));

        diagnosticsTimingReconnectBundleCopyIndex = items.size();
        canCopyTimingReconnectBundle = processor.canCopyHostedWsTimingReconnectTelemetry(&timingReconnectBundleBlockedReason);
        String timingReconnectBundleLabel = TRANS("Copy Hosted WS Timing + Reconnect Telemetry (debug)");
        if (timingReconnectBundleBlockedReason.isNotEmpty()) {
            timingReconnectBundleLabel << String(" [") << TRANS("blocked") << String(": ") << timingReconnectBundleBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(timingReconnectBundleLabel, {}, nullptr, false, !canCopyTimingReconnectBundle));

        diagnosticsTimingReconnectBundleJsonCopyIndex = items.size();
        String timingReconnectBundleJsonLabel = TRANS("Copy Hosted WS Timing + Reconnect Telemetry (from JSON, debug)");
        if (timingReconnectBundleBlockedReason.isNotEmpty()) {
            timingReconnectBundleJsonLabel << String(" [") << TRANS("blocked") << String(": ") << timingReconnectBundleBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(timingReconnectBundleJsonLabel, {}, nullptr, false, !canCopyTimingReconnectBundle));

        diagnosticsSelfCheckIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Run Hosted Diagnostics Self-Check (debug)")));

        diagnosticsCompositeSelfCheckIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Run Hosted Diagnostics Composite Self-Check (debug)")));

        diagnosticsCompositeSmokeIndex = items.size();
        canCopyWsCompositeSmokeBundle = processor.canCopyHostedWsCompositeSmokeBundleTelemetry(&compositeSmokeBlockedReason);
        String compositeSmokeLabel = TRANS("Run Hosted Diagnostics Composite Smoke (from JSON, debug log)");
        if (compositeSmokeBlockedReason.isNotEmpty()) {
            compositeSmokeLabel << String(" [") << TRANS("blocked") << String(": ") << compositeSmokeBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(compositeSmokeLabel, {}, nullptr, false, !canCopyWsCompositeSmokeBundle));

        diagnosticsMigrationSelfCheckIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Run Hosted Diagnostics Migration Round-Trip Self-Check (debug)")));

        diagnosticsValueTreeMigrationSelfCheckIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Run Hosted Diagnostics ValueTree Migration Self-Check (debug)")));

        diagnosticsResetIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Reset Hosted Diagnostics (debug)")));

        diagnosticsStatusChipResetIndex = items.size();
        items.add(GenericItemChooserItem(TRANS("Clear Hosted Self-Check Status Chip Only (debug)")));

       #if JUCE_DEBUG
        const bool showWsDebugActions = true;
       #else
        const bool showWsDebugActions = false;
       #endif

        canCopyWsQueuedSnapshots = processor.canCopyHostedWsQueuedSnapshotTelemetry(&wsQueuedSnapshotBlockedReason);

        diagnosticsCopyQueuedCommandsIndex = items.size();
        String queuedCommandsLabel = TRANS("Copy Hosted WS Queued Commands JSON (debug)");
        if (wsQueuedSnapshotBlockedReason.isNotEmpty()) {
            queuedCommandsLabel << String(" [") << TRANS("blocked") << String(": ") << wsQueuedSnapshotBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(queuedCommandsLabel, {}, nullptr, false, !canCopyWsQueuedSnapshots));

        diagnosticsCopyQueuedPayloadsIndex = items.size();
        String queuedPayloadsLabel = TRANS("Copy Hosted WS Queued Payloads JSON (debug)");
        if (wsQueuedSnapshotBlockedReason.isNotEmpty()) {
            queuedPayloadsLabel << String(" [") << TRANS("blocked") << String(": ") << wsQueuedSnapshotBlockedReason << String("]");
        }
        items.add(GenericItemChooserItem(queuedPayloadsLabel, {}, nullptr, false, !canCopyWsQueuedSnapshots));
        canFlushWsQueue = processor.canFlushHostedQueuedSendsScaffold(&flushBlockedReason);
        canSimulateWsTimeout = processor.canSimulateHostedWsConnectTimeout(&timeoutSimBlockedReason);
        if (showWsDebugActions) {
            diagnosticsFlushQueueIndex = items.size();
            String flushLabel = TRANS("Flush Hosted WS Queued Sends (debug)");
            if (!canFlushWsQueue && flushBlockedReason.isNotEmpty()) {
                flushLabel << String(" [") << TRANS("blocked") << String(": ") << flushBlockedReason << String("]");
            }
            items.add(GenericItemChooserItem(flushLabel, {}, nullptr, false, !wsTransportActive || !canFlushWsQueue));

            diagnosticsSimulateWsTimeoutIndex = items.size();
            String timeoutLabel = TRANS("Simulate Hosted WS Connect Timeout (debug)");
            if (!canSimulateWsTimeout && timeoutSimBlockedReason.isNotEmpty()) {
                timeoutLabel << String(" [") << TRANS("blocked") << String(": ") << timeoutSimBlockedReason << String("]");
            }
            items.add(GenericItemChooserItem(timeoutLabel, {}, nullptr, false, !wsTransportActive || !canSimulateWsTimeout));

            diagnosticsInjectWsStateIndex = items.size();
            items.add(GenericItemChooserItem(TRANS("Inject Hosted WS Lifecycle State (debug)"), {}, nullptr, false, !wsTransportActive));
        }
    }

    Component* dw = mConnectMenuButton->findParentComponentOfClass<AudioProcessorEditor>();
    if (!dw) dw = mConnectMenuButton->findParentComponentOfClass<Component>();
    Rectangle<int> bounds =  dw->getLocalArea(nullptr, mConnectMenuButton->getScreenBounds());

    SafePointer<ConnectView> safeThis(this);

    auto callback = [safeThis,dw,bounds,hosted,rawConnectIndex,transportToggleIndex,diagnosticsCopyIndex,diagnosticsPrettyCopyIndex,diagnosticsSummaryCopyIndex,diagnosticsWsGuardrailsCompactCopyIndex,diagnosticsTriageBundleCopyIndex,diagnosticsTimeoutCopyIndex,diagnosticsReconnectCopyIndex,diagnosticsTimingCompactCopyIndex,diagnosticsTimingReconnectBundleCopyIndex,diagnosticsTimingReconnectBundleJsonCopyIndex,diagnosticsSelfCheckIndex,diagnosticsCompositeSelfCheckIndex,diagnosticsCompositeSmokeIndex,diagnosticsMigrationSelfCheckIndex,diagnosticsValueTreeMigrationSelfCheckIndex,diagnosticsResetIndex,diagnosticsStatusChipResetIndex,diagnosticsCopyQueuedCommandsIndex,diagnosticsCopyQueuedPayloadsIndex,diagnosticsFlushQueueIndex,diagnosticsSimulateWsTimeoutIndex,diagnosticsInjectWsStateIndex,canSwitchHostedTransport,transportBlockReason,canFlushWsQueue,flushBlockedReason,canSimulateWsTimeout,timeoutSimBlockedReason,triageBundleBlockedReason,compositeSmokeBlockedReason,timingReconnectBundleBlockedReason,wsTimingTelemetryBlockedReason,wsQueuedSnapshotBlockedReason,canCopyWsGuardrailsCompactLine](GenericItemChooser* chooser,int index) mutable {
        if (!safeThis) return;

        if (hosted && index == transportToggleIndex) {
            const auto currentMode = safeThis->processor.getHostedControlTransportMode();
            const auto nextMode = nextHostedControlTransportMode(currentMode);
            if (!canSwitchHostedTransport || !safeThis->processor.setHostedControlTransportMode(nextMode)) {
                auto blockedText = TRANS("Hosted control transport change is currently blocked.");
                if (transportBlockReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << transportBlockReason;
                }
                safeThis->showPopTip(blockedText,
                                    2600,
                                    safeThis->mConnectMenuButton.get(),
                                    300);
                return;
            }

            bool reconnectSkippedForEndpoint = false;
            if (safeThis->processor.isHostedMixModeEnabled() && safeThis->processor.isHostedControlConnected()) {
                safeThis->processor.hostedControlDisconnect();
                if (safeThis->currConnectionInfo.serverHost.isNotEmpty() && safeThis->currConnectionInfo.serverPort > 0) {
                    safeThis->processor.hostedControlConnect(safeThis->currConnectionInfo.serverHost, safeThis->currConnectionInfo.serverPort);
                    safeThis->processor.hostedControlSendCommand("hello", "{\"role\":\"client\",\"channel\":\"control\"}");
                    safeThis->processor.hostedControlJoinRoom(safeThis->currConnectionInfo.groupName, safeThis->currConnectionInfo.userName);
                    safeThis->processor.hostedControlPublishUplinkStream(safeThis->currConnectionInfo.userName, 2, 48000);
                    safeThis->processor.hostedControlSubscribeRoomMix(safeThis->currConnectionInfo.groupName);
                    safeThis->processor.hostedControlSetParticipantMix(safeThis->currConnectionInfo.userName, 1.0f, 0.0f, false);
                } else {
                    reconnectSkippedForEndpoint = true;
                }
            }

            safeThis->mHostedDiagnosticsStatusChip = "Self-check: n/a";
            safeThis->processor.setHostedDiagnosticsStatusChipText(safeThis->mHostedDiagnosticsStatusChip);
            safeThis->updateNetworkModeUI();
            auto tip = TRANS("Hosted control transport set to") + String(" ")
                        + hostedControlTransportLabel(nextMode) + String(".");
            if (reconnectSkippedForEndpoint) {
                tip << String(" ") << TRANS("Control reconnect skipped: missing valid server endpoint.");
            }
            safeThis->showPopTip(tip,
                                reconnectSkippedForEndpoint ? 2800 : 2200,
                                safeThis->mConnectMenuButton.get(),
                                300);
            return;
        }

        if (hosted && index == diagnosticsCopyIndex) {
            const auto json = safeThis->processor.getHostedControlDiagnosticsStructuredJson();
            SystemClipboard::copyTextToClipboard(json);
            safeThis->showPopTip(TRANS("Hosted diagnostics JSON copied to clipboard."),
                                2200,
                                safeThis->mConnectMenuButton.get(),
                                260);
            return;
        }

        if (hosted && index == diagnosticsPrettyCopyIndex) {
            const auto json = safeThis->processor.getHostedControlDiagnosticsStructuredJsonPretty();
            SystemClipboard::copyTextToClipboard(json);
            safeThis->showPopTip(TRANS("Hosted diagnostics JSON (pretty) copied to clipboard."),
                                2300,
                                safeThis->mConnectMenuButton.get(),
                                290);
            return;
        }

        if (hosted && index == diagnosticsSummaryCopyIndex) {
            auto summaryWithJson = safeThis->processor.getHostedControlDiagnosticsSummaryAndWsGuardrailsDebugCopyText();
            SystemClipboard::copyTextToClipboard(summaryWithJson);
            safeThis->showPopTip(TRANS("Hosted diagnostics summary+JSON copied to clipboard."),
                                2300,
                                safeThis->mConnectMenuButton.get(),
                                260);
            return;
        }

        if (hosted && index == diagnosticsWsGuardrailsCompactCopyIndex) {
            if (!canCopyWsGuardrailsCompactLine) {
                const auto activeTransportLabel = hostedControlTransportLabel(safeThis->processor.getHostedControlTransportMode());
                auto blockedText = TRANS("Hosted WS debug-copy guardrails line is currently unavailable.");
                blockedText << String(" ") << TRANS("Active transport:") << String(" ") << activeTransportLabel << String(".");
                safeThis->processor.noteHostedWsGuardrailDebugCopyOutcome("guardrails-action-line-copy", false, "line unavailable");
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    360);
                return;
            }
            const auto wsGuardrailsFromJson = safeThis->processor.getHostedWsDebugCopyGuardrailsCompactLineForDebugCopyAction();
            SystemClipboard::copyTextToClipboard(wsGuardrailsFromJson);
            const auto activeTransportLabel = hostedControlTransportLabel(safeThis->processor.getHostedControlTransportMode());
            safeThis->processor.noteHostedWsGuardrailDebugCopyOutcome("guardrails-action-line-copy", true, "transport=" + activeTransportLabel);
            auto copiedText = TRANS("Hosted WS debug-copy guardrails line (from JSON) copied to clipboard.");
            copiedText << String(" ") << TRANS("Active transport:") << String(" ") << activeTransportLabel << String(".");
            safeThis->showPopTip(copiedText,
                                2500,
                                safeThis->mConnectMenuButton.get(),
                                360);
            return;
        }

        if (hosted && index == diagnosticsTriageBundleCopyIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsTriageBundleTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted diagnostics triage bundle is only available in websocket transport mode.");
                if (blockedReason.isEmpty()) {
                    blockedReason = triageBundleBlockedReason;
                }
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    340);
                return;
            }
            const auto triageBundle = safeThis->processor.getHostedControlDiagnosticsTriageBundleFromStructuredJsonDebug();
            SystemClipboard::copyTextToClipboard(triageBundle);
            safeThis->showPopTip(TRANS("Hosted diagnostics triage bundle (from JSON) copied to clipboard."),
                                2500,
                                safeThis->mConnectMenuButton.get(),
                                320);
            return;
        }

        if (hosted && index == diagnosticsTimeoutCopyIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsTimingReconnectTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted websocket connect-timeout telemetry is only available in websocket transport mode.");
                if (blockedReason.isEmpty()) {
                    blockedReason = wsTimingTelemetryBlockedReason;
                }
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    360);
                return;
            }
            const auto timeoutTelemetry = safeThis->processor.getHostedControlConnectTimeoutTelemetryText();
            SystemClipboard::copyTextToClipboard(timeoutTelemetry);
            safeThis->showPopTip(TRANS("Hosted websocket connect-timeout telemetry copied to clipboard."),
                                2400,
                                safeThis->mConnectMenuButton.get(),
                                300);
            return;
        }

        if (hosted && index == diagnosticsReconnectCopyIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsTimingReconnectTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted websocket reconnect telemetry is only available in websocket transport mode.");
                if (blockedReason.isEmpty()) {
                    blockedReason = wsTimingTelemetryBlockedReason;
                }
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    350);
                return;
            }
            const auto reconnectTelemetry = safeThis->processor.getHostedControlReconnectTelemetryText();
            SystemClipboard::copyTextToClipboard(reconnectTelemetry);
            safeThis->showPopTip(TRANS("Hosted websocket reconnect telemetry copied to clipboard."),
                                2400,
                                safeThis->mConnectMenuButton.get(),
                                300);
            return;
        }

        if (hosted && index == diagnosticsTimingCompactCopyIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsTimingReconnectTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted websocket timing telemetry is only available in websocket transport mode.");
                if (blockedReason.isEmpty()) {
                    blockedReason = wsTimingTelemetryBlockedReason;
                }
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    340);
                return;
            }
            const auto timingTelemetry = safeThis->processor.getHostedControlTimingTelemetryCompactLine();
            SystemClipboard::copyTextToClipboard(timingTelemetry);
            safeThis->showPopTip(TRANS("Hosted websocket timing telemetry copied to clipboard."),
                                2400,
                                safeThis->mConnectMenuButton.get(),
                                300);
            return;
        }

        if (hosted && index == diagnosticsTimingReconnectBundleCopyIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsTimingReconnectTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted websocket timing + reconnect telemetry is only available in websocket transport mode.");
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2900,
                                    safeThis->mConnectMenuButton.get(),
                                    360);
                return;
            }
            const auto telemetryBundle = safeThis->processor.getHostedControlTimingAndReconnectTelemetryBundleText();
            SystemClipboard::copyTextToClipboard(telemetryBundle);
            safeThis->showPopTip(TRANS("Hosted websocket timing + reconnect telemetry copied to clipboard."),
                                2500,
                                safeThis->mConnectMenuButton.get(),
                                320);
            return;
        }

        if (hosted && index == diagnosticsTimingReconnectBundleJsonCopyIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsTimingReconnectTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted websocket timing + reconnect telemetry JSON copy is only available in websocket transport mode.");
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2900,
                                    safeThis->mConnectMenuButton.get(),
                                    380);
                return;
            }
            const auto telemetryBundleJson = safeThis->processor.getHostedControlTimingAndReconnectTelemetryBundleFromStructuredJsonDebug();
            SystemClipboard::copyTextToClipboard(telemetryBundleJson);
            safeThis->showPopTip(TRANS("Hosted websocket timing + reconnect telemetry (from JSON) copied to clipboard."),
                                2600,
                                safeThis->mConnectMenuButton.get(),
                                350);
            return;
        }

        if (hosted && index == diagnosticsSelfCheckIndex) {
            const auto result = safeThis->processor.runHostedDiagnosticsSelfCheck();
            SystemClipboard::copyTextToClipboard(result);
            const bool ok = result.containsIgnoreCase("OK");
            safeThis->updateHostedDiagnosticsStatusChipFromResult(result);
            safeThis->updateNetworkModeUI();
            safeThis->showPopTip(ok ? TRANS("Hosted diagnostics self-check passed (copied to clipboard).")
                                    : TRANS("Hosted diagnostics self-check reported issues (copied to clipboard)."),
                                2600,
                                safeThis->mConnectMenuButton.get(),
                                260);
            return;
        }

        if (hosted && index == diagnosticsCompositeSelfCheckIndex) {
            const auto result = safeThis->processor.runHostedDiagnosticsCompositeSelfCheck();
            SystemClipboard::copyTextToClipboard(result);
            const bool ok = result.containsIgnoreCase("composite self-check: OK");
            safeThis->updateHostedDiagnosticsStatusChipFromResult(result);
            safeThis->updateNetworkModeUI();
            safeThis->showPopTip(ok ? TRANS("Hosted diagnostics composite self-check passed (copied to clipboard).")
                                    : TRANS("Hosted diagnostics composite self-check reported issues (copied to clipboard)."),
                                3000,
                                safeThis->mConnectMenuButton.get(),
                                350);
            return;
        }

        if (hosted && index == diagnosticsCompositeSmokeIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsCompositeSmokeBundleTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted diagnostics composite smoke bundle copy is only available in websocket transport mode.");
                if (blockedReason.isEmpty()) {
                    blockedReason = compositeSmokeBlockedReason;
                }
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    3000,
                                    safeThis->mConnectMenuButton.get(),
                                    390);
                return;
            }

            const auto smokeBundle = safeThis->processor.getHostedDiagnosticsCompositeSmokeBundleFromStructuredJsonDebug();
            SystemClipboard::copyTextToClipboard(smokeBundle);
            const bool ok = smokeBundle.containsIgnoreCase("smoke: OK");
            safeThis->updateHostedDiagnosticsStatusChipFromResult(smokeBundle);
            safeThis->updateNetworkModeUI();
            safeThis->showPopTip(ok ? TRANS("Hosted diagnostics composite smoke check passed (bundle from JSON copied).")
                                    : TRANS("Hosted diagnostics composite smoke check reported issues (bundle from JSON copied)."),
                                3000,
                                safeThis->mConnectMenuButton.get(),
                                390);
            return;
        }

        if (hosted && index == diagnosticsMigrationSelfCheckIndex) {
            const auto result = safeThis->processor.runHostedDiagnosticsMigrationRoundTripSelfCheck();
            SystemClipboard::copyTextToClipboard(result);
            const bool ok = result.containsIgnoreCase("OK");
            safeThis->updateHostedDiagnosticsStatusChipFromResult(result);
            safeThis->updateNetworkModeUI();
            safeThis->showPopTip(ok ? TRANS("Hosted diagnostics migration self-check passed (copied to clipboard).")
                                    : TRANS("Hosted diagnostics migration self-check reported issues (copied to clipboard)."),
                                2800,
                                safeThis->mConnectMenuButton.get(),
                                320);
            return;
        }

        if (hosted && index == diagnosticsValueTreeMigrationSelfCheckIndex) {
            const auto result = safeThis->processor.runHostedDiagnosticsValueTreeMigrationSelfCheck();
            SystemClipboard::copyTextToClipboard(result);
            const bool ok = result.containsIgnoreCase("OK");
            safeThis->updateHostedDiagnosticsStatusChipFromResult(result);
            safeThis->updateNetworkModeUI();
            safeThis->showPopTip(ok ? TRANS("Hosted diagnostics ValueTree migration self-check passed (copied to clipboard).")
                                    : TRANS("Hosted diagnostics ValueTree migration self-check reported issues (copied to clipboard)."),
                                2900,
                                safeThis->mConnectMenuButton.get(),
                                340);
            return;
        }

        if (hosted && index == diagnosticsResetIndex) {
            safeThis->processor.resetHostedControlDiagnosticsDebug();
            safeThis->mHostedDiagnosticsStatusChip = "Self-check: n/a";
            safeThis->processor.setHostedDiagnosticsStatusChipText(safeThis->mHostedDiagnosticsStatusChip);
            const auto summary = safeThis->processor.getHostedControlDiagnosticsSummary();
            SystemClipboard::copyTextToClipboard(summary);
            safeThis->showPopTip(TRANS("Hosted diagnostics reset (copied refreshed summary to clipboard)."),
                                2600,
                                safeThis->mConnectMenuButton.get(),
                                300);
            safeThis->updateNetworkModeUI();
            return;
        }

        if (hosted && index == diagnosticsStatusChipResetIndex) {
            safeThis->processor.resetHostedDiagnosticsStatusChipDebug();
            safeThis->mHostedDiagnosticsStatusChip = safeThis->processor.getHostedDiagnosticsStatusChipText();
            safeThis->updateNetworkModeUI();
            safeThis->showPopTip(TRANS("Hosted self-check status chip cleared to n/a."),
                                2200,
                                safeThis->mConnectMenuButton.get(),
                                260);
            return;
        }

        if (hosted && index == diagnosticsCopyQueuedCommandsIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsQueuedSnapshotTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted websocket queued-command snapshot copy is only available in websocket transport mode.");
                if (blockedReason.isEmpty()) {
                    blockedReason = wsQueuedSnapshotBlockedReason;
                }
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    360);
                return;
            }
            const auto queuedCommandsJson = safeThis->processor.getHostedControlQueuedCommandsJsonSnapshot();
            SystemClipboard::copyTextToClipboard(queuedCommandsJson);
            safeThis->showPopTip(TRANS("Hosted WS queued commands JSON copied to clipboard."),
                                2200,
                                safeThis->mConnectMenuButton.get(),
                                300);
            return;
        }

        if (hosted && index == diagnosticsCopyQueuedPayloadsIndex) {
            String blockedReason;
            if (!safeThis->processor.canCopyHostedWsQueuedSnapshotTelemetry(&blockedReason)) {
                auto blockedText = TRANS("Hosted websocket queued-payload snapshot copy is only available in websocket transport mode.");
                if (blockedReason.isEmpty()) {
                    blockedReason = wsQueuedSnapshotBlockedReason;
                }
                if (blockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << blockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    360);
                return;
            }
            const auto queuedPayloadsJson = safeThis->processor.getHostedControlQueuedPayloadsJsonSnapshot();
            SystemClipboard::copyTextToClipboard(queuedPayloadsJson);
            safeThis->showPopTip(TRANS("Hosted WS queued payloads JSON copied to clipboard."),
                                2200,
                                safeThis->mConnectMenuButton.get(),
                                300);
            return;
        }

        if (hosted && index == diagnosticsFlushQueueIndex) {
            if (!canFlushWsQueue) {
                auto blockedText = TRANS("Hosted websocket queued-send flush is currently blocked.");
                if (flushBlockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << flushBlockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    320);
                return;
            }
            const bool flushed = safeThis->processor.debugHostedControlFlushQueuedSendsScaffold();
            const auto summary = safeThis->processor.getHostedControlDiagnosticsSummary();
            SystemClipboard::copyTextToClipboard(summary);
            safeThis->showPopTip(flushed
                                    ? TRANS("Hosted websocket queued sends flushed (summary copied).")
                                    : TRANS("No hosted websocket queued sends were flushable right now."),
                                2600,
                                safeThis->mConnectMenuButton.get(),
                                300);
            safeThis->updateNetworkModeUI();
            return;
        }

        if (hosted && index == diagnosticsSimulateWsTimeoutIndex) {
            if (!canSimulateWsTimeout) {
                auto blockedText = TRANS("Hosted websocket connect-timeout simulation is currently blocked.");
                if (timeoutSimBlockedReason.isNotEmpty()) {
                    blockedText << String(" ") << TRANS("Reason:") << String(" ") << timeoutSimBlockedReason;
                }
                safeThis->showPopTip(blockedText,
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    320);
                return;
            }

            Array<GenericItemChooserItem> timeoutItems;
            timeoutItems.add(GenericItemChooserItem(TRANS("Simulate timeout with 1s elapsed")));
            timeoutItems.add(GenericItemChooserItem(TRANS("Simulate timeout with 4s elapsed")));
            timeoutItems.add(GenericItemChooserItem(TRANS("Simulate timeout with 6s elapsed")));

            auto timeoutCallback = [safeThis](GenericItemChooser*, int timeoutIndex) mutable {
                if (!safeThis || timeoutIndex < 0) return;
                const int elapsedMs = timeoutIndex == 0 ? 1000 : (timeoutIndex == 1 ? 4000 : 6000);
                const bool timedOut = safeThis->processor.debugHostedControlEvaluateWsConnectTimeoutScaffoldForElapsedMs(elapsedMs);
                const auto summary = safeThis->processor.getHostedControlDiagnosticsSummary();
                SystemClipboard::copyTextToClipboard(summary);
                safeThis->showPopTip(timedOut
                                        ? TRANS("Hosted websocket connect-timeout simulation triggered (summary copied).")
                                        : TRANS("Hosted websocket connect-timeout simulation did not timeout (summary copied)."),
                                    2800,
                                    safeThis->mConnectMenuButton.get(),
                                    320);
                safeThis->updateNetworkModeUI();
            };

            GenericItemChooser::launchPopupChooser(timeoutItems, bounds, dw, timeoutCallback, -1, dw ? dw->getHeight()-30 : 0);
            return;
        }

        if (hosted && index == diagnosticsInjectWsStateIndex) {
            Array<GenericItemChooserItem> wsStateItems;
            wsStateItems.add(GenericItemChooserItem(TRANS("Set WS state: idle")));
            wsStateItems.add(GenericItemChooserItem(TRANS("Set WS state: connecting")));
            wsStateItems.add(GenericItemChooserItem(TRANS("Set WS state: connected")));
            wsStateItems.add(GenericItemChooserItem(TRANS("Set WS state: error")));
            wsStateItems.add(GenericItemChooserItem(TRANS("Set WS state: closing")));

            auto stateCallback = [safeThis](GenericItemChooser*, int stateIndex) mutable {
                if (!safeThis || stateIndex < 0) return;
                const bool injectError = stateIndex == 3;
                const bool injected = safeThis->processor.debugHostedControlInjectWsLifecycleState(
                    stateIndex,
                    injectError ? String("debug injected error") : String());
                const auto summary = safeThis->processor.getHostedControlDiagnosticsSummary();
                SystemClipboard::copyTextToClipboard(summary);
                safeThis->showPopTip(injected
                                        ? TRANS("Hosted websocket lifecycle state injected (summary copied).")
                                        : TRANS("Hosted websocket lifecycle inject blocked."),
                                    2600,
                                    safeThis->mConnectMenuButton.get(),
                                    300);
                safeThis->updateNetworkModeUI();
            };

            GenericItemChooser::launchPopupChooser(wsStateItems, bounds, dw, stateCallback, -1, dw ? dw->getHeight()-30 : 0);
            return;
        }

        if (hosted && index == rawConnectIndex) {
            safeThis->showPopTip(TRANS("Connect to Raw Address is disabled while Hosted Mix is selected."), 2600, safeThis->mConnectMenuButton.get(), 260);
            return;
        }

        auto wrap = std::make_unique<Viewport>();

        int defWidth = 320;
#if JUCE_IOS || JUCE_ANDROID
        int defHeight = 300;
#else
        int defHeight = 250;
#endif

        int extrawidth = 0;
        if (defHeight > dw->getHeight() - 24) {
            extrawidth = wrap->getScrollBarThickness() + 1;
        }

        wrap->setSize(jmin(defWidth + extrawidth, dw->getWidth() - 10), jmin(defHeight, dw->getHeight() - 24));

        safeThis->mDirectConnectContainer->setBounds(Rectangle<int>(0,0,defWidth,defHeight));

        wrap->setViewedComponent(safeThis->mDirectConnectContainer.get(), false);
        safeThis->mDirectConnectContainer->setVisible(true);

        safeThis->remoteBox.performLayout(safeThis->mDirectConnectContainer->getLocalBounds().withSizeKeepingCentre(jmin(400, safeThis->mDirectConnectContainer->getWidth()), safeThis->mDirectConnectContainer->getHeight()));

        // show direct connect container
        safeThis->directConnectCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(safeThis->directConnectCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }

    };

    GenericItemChooser::launchPopupChooser(items, bounds, dw, callback, -1, dw ? dw->getHeight()-30 : 0);

}

void ConnectView::connectWithInfo(const AooServerConnectionInfo & info, bool allowEmptyGroup)
{
    const auto mode = (mNetworkModeCombo->getSelectedId() == 2)
        ? SonobusAudioProcessor::NetworkTopologyHostedMix
        : SonobusAudioProcessor::NetworkTopologyP2P;
    processor.setNetworkTopologyMode(mode);

    currConnectionInfo = info;
    currConnectionInfo.userName = currConnectionInfo.userName.substring(0, SonobusAudioProcessor::kMaxUserNameLength);

    if (mode != SonobusAudioProcessor::NetworkTopologyHostedMix) {
        processor.hostedControlDisconnect();
    }

    if (currConnectionInfo.groupName.isEmpty() && !allowEmptyGroup) {
        if (info.groupIsPublic) {
            mPublicServerStatusInfoLabel->setText(TRANS("You need to specify a stage name!"), dontSendNotification);
            mPublicServerGroupEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
            mPublicServerGroupEditor->repaint();
            mPublicServerStatusInfoLabel->setVisible(true);
        }
        else {
            mServerStatusLabel->setText(TRANS("You need to specify a stage name!"), dontSendNotification);
            mServerGroupEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
            mServerGroupEditor->repaint();
            showServerInfo(false);
            mServerStatusLabel->setVisible(true);
        }
        return;
    }
    else {
        mServerGroupEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
        mServerGroupEditor->repaint();
        mPublicServerGroupEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
        mPublicServerGroupEditor->repaint();
    }

    if (currConnectionInfo.userName.trim().isEmpty()) {
        String mesg = TRANS("You need to specify a user name!");

        mStagesView->connectBar().setNameMissing(true);
        mRecentsBar->setNameMissing(true);
        mPrivateBar->setNameMissing(true);
        if (info.groupIsPublic) {
            mPublicServerStatusInfoLabel->setText(mesg, dontSendNotification);
            mPublicServerUsernameEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
            mPublicServerUsernameEditor->repaint();
        } else {
            mServerStatusLabel->setText(mesg, dontSendNotification);
            mServerUsernameEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
            mServerUsernameEditor->repaint();
        }

        showServerInfo(false);
        mServerStatusLabel->setVisible(true);
        ScreenReaderAnnouncer::announce(this, TRANS("Type your name before you connect."), true);   // shown in red, so say it too
        return;
    }
    else {
        mStagesView->connectBar().setNameMissing(false);
        mRecentsBar->setNameMissing(false);
        mPrivateBar->setNameMissing(false);
        mServerUsernameEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
        mServerUsernameEditor->repaint();
        mPublicServerUsernameEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
        mPublicServerUsernameEditor->repaint();
    }

    //mServerGroupPasswordEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
    mServerGroupPasswordEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
    mServerGroupPasswordEditor->repaint();

    if (currConnectionInfo.serverHost.isNotEmpty() && currConnectionInfo.serverPort != 0)
    {
        processor.setLaunchConnectRequested(false);   // A user request ends the command-line launch's ownership
        processor.disconnectFromServer();
        listeners.call(&ConnectView::Listener::peersRemoved, this);

        if (mode == SonobusAudioProcessor::NetworkTopologyHostedMix) {
            // Hosted control-path scaffolding only (no audio-path behavior yet).
            processor.hostedControlConnect(currConnectionInfo.serverHost, currConnectionInfo.serverPort);
            processor.hostedControlSendCommand("hello", "{\"role\":\"client\",\"channel\":\"control\"}");
            processor.hostedControlJoinRoom(currConnectionInfo.groupName, currConnectionInfo.userName);
            processor.hostedControlPublishUplinkStream(currConnectionInfo.userName, 2, 48000);
            processor.hostedControlSubscribeRoomMix(currConnectionInfo.groupName);
            processor.hostedControlSetParticipantMix(currConnectionInfo.userName, 1.0f, 0.0f, false);
        }

        Component::SafePointer<ConnectView> safe(this);
        Timer::callAfterDelay(100, [this, safe] {
            if (safe == nullptr) return;
            processor.connectToServerUser(currConnectionInfo.serverHost, currConnectionInfo.serverPort, currConnectionInfo.userName, currConnectionInfo.userPassword);   // Retries while the library is busy
           // updateState();
            listeners.call(&ConnectView::Listener::connectionsChanged, this);

        });

        mServerHostEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
        mServerHostEditor->repaint();

        mPublicServerHostEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
        mPublicServerHostEditor->repaint();
    }
    else {
        String mesg = info.serverHost.trim().isEmpty() && !info.groupIsPublic
            ? TRANS("Type the stage's hub server into the Hub Server field below.") : TRANS("Server address is invalid!");
        if (info.groupIsPublic) {
            mPublicServerStatusInfoLabel->setText(mesg, dontSendNotification);
            mPublicServerHostEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
            mPublicServerHostEditor->repaint();
        } else {
            mServerStatusLabel->setText(mesg, dontSendNotification);
            mServerHostEditor->setColour(TextEditor::backgroundColourId, Colour(0xff880000));
            mServerHostEditor->repaint();
        }

        showServerInfo(false);
        mServerStatusLabel->setVisible(true);
    }
}

void ConnectView::runUiShots(const File & dir)
{
    dir.createDirectory();
    struct Step { int w, h; String tab; int waitMs; bool openRows; };
    auto steps = std::make_shared<std::vector<Step>>();
    const std::pair<int, int> sizes[] = { { 1320, 812 }, { 1000, 700 }, { 660, 640 } };
    for (const auto & size : sizes) {
        steps->push_back({ size.first, size.second, "STAGES", 4500, false });
        steps->push_back({ size.first, size.second, "STAGES", 600, true });
        steps->push_back({ size.first, size.second, "RECENTS", 600, false });
        steps->push_back({ size.first, size.second, "PRIVATE STAGE", 600, false });
    }
    updateState();
    setVisible(true);
    toFront(false);
    Component::SafePointer<ConnectView> safe(this);
    juce::Rectangle<int> before;
    if (auto * ed = findParentComponentOfClass<AudioProcessorEditor>()) before = ed->getLocalBounds();
    auto run = std::make_shared<std::function<void(size_t)>>();
    *run = [safe, steps, dir, run, before](size_t i) {
        if (safe == nullptr) return;
        if (i >= steps->size()) {   // back to the size the window had; in a stage, one more picture of the main window
            auto * ed = safe->findParentComponentOfClass<AudioProcessorEditor>();
            if (ed != nullptr && ! before.isEmpty()) ed->setSize(jmax(1100, before.getWidth()), before.getHeight());
            const bool inStage = safe->processor.isConnectedToServer() && safe->processor.getCurrentJoinedGroup().isNotEmpty();
            if (! inStage) { dir.getChildFile("done.txt").replaceWithText("done"); return; }
            safe->setVisible(false);
            Timer::callAfterDelay(14000, [safe, dir, before] {
                if (safe == nullptr) return;
                if (auto * ed2 = safe->findParentComponentOfClass<AudioProcessorEditor>()) {
                    const Image img = ed2->createComponentSnapshot(ed2->getLocalBounds(), true, 1.0f);
                    const File out = dir.getChildFile("90-main-in-stage.png");
                    out.deleteFile();
                    FileOutputStream os(out);
                    if (os.openedOk()) PNGImageFormat().writeImageToStream(img, os);
                    if (! before.isEmpty()) ed2->setSize(before.getWidth(), before.getHeight());
                }
                dir.getChildFile("done.txt").replaceWithText("done\nmonitor delay from stage: " + String(safe->processor.getMonitoringDelayTimeFromStage(), 2) + " ms\n");
            });
            return;
        }
        const Step s = (*steps)[i];
        auto * ed = safe->findParentComponentOfClass<AudioProcessorEditor>();
        if (ed != nullptr && (ed->getWidth() != s.w || ed->getHeight() != s.h)) ed->setSize(s.w, s.h);
        int index = -1;
        for (int t = 0; t < safe->mConnectTab->getNumTabs(); ++t)
            if (safe->mConnectTab->getTabNames()[t] == s.tab) index = t;
        if (index >= 0) safe->mConnectTab->setCurrentTabIndex(index);
        if (s.openRows)
            for (auto * c : safe->mStagesView->getChildren())
                if (auto * tree = dynamic_cast<TreeView*>(c))
                    if (auto * root = tree->getRootItem())
                        for (int r : { 0, 4 }) if (root->getNumSubItems() > r) root->getSubItem(r)->setOpen(true);
        Timer::callAfterDelay(s.waitMs, [safe, steps, dir, run, i, s, index] {
            if (safe == nullptr) return;
            Component * target = safe->findParentComponentOfClass<AudioProcessorEditor>();
            if (target == nullptr) target = safe.getComponent();
            const Image img = target->createComponentSnapshot(target->getLocalBounds(), true, 1.0f);
            const String name = String(i).paddedLeft('0', 2) + "-" + String(s.w) + "-" + (index >= 0 ? s.tab.replaceCharacter(' ', '_') : s.tab.replaceCharacter(' ', '_') + "-not-a-tab")
                              + (s.openRows ? "-open" : "") + ".png";
            const File out = dir.getChildFile(name);
            out.deleteFile();
            FileOutputStream os(out);
            if (os.openedOk()) PNGImageFormat().writeImageToStream(img, os);
            (*run)(i + 1);
        });
    };
    (*run)(0);
}

void ConnectView::updateRecents()
{
    recentsListModel.updateState();
    mRecentsListBox->updateContent();
    mRecentsListBox->deselectAllRows();
    recentSelectionChanged();
}

void ConnectView::updatePublicGroups()
{
    publicGroupsListModel.updateState();
    mPublicGroupsListBox->updateContent();
    mPublicGroupsListBox->repaint();
    mPublicGroupsListBox->deselectAllRows();
}

void ConnectView::resetPrivateGroupLabels()
{
    if (!mServerInfoLabel) return;

    mServerInfoLabel->setText(TRANS("Connect to a private stage that is not in the Stages Directory."), dontSendNotification);
    mServerInfoSubLabel->setText(TRANS("Ask its host for the stage name, password and hub address."), dontSendNotification);
    showServerInfo(true);
    mServerStatusLabel->setVisible(false);
    layoutServerForm();
}


bool ConnectView::attemptToPasteConnectionFromClipboard()
{
    auto clip = SystemClipboard::getTextFromClipboard();

    if (clip.isNotEmpty()) {
        // look for sonobus URL anywhere in it
        String urlpart = clip.fromFirstOccurrenceOf("sonobusrp://", true, true);   // Sonobusrp:// first; older sonobusplus:// and stock sonobus:// links still accepted
        if (urlpart.isEmpty()) urlpart = clip.fromFirstOccurrenceOf("sonobusplus://", true, true);
        if (urlpart.isEmpty()) urlpart = clip.fromFirstOccurrenceOf("sonobus://", true, true);
        if (urlpart.isNotEmpty()) {
            // find the end (whitespace) and strip it out
            urlpart = urlpart.upToFirstOccurrenceOf("\n", false, true).trim();
            urlpart = urlpart.upToFirstOccurrenceOf(" ", false, true).trim();
            URL url(urlpart);

            if (url.isWellFormed()) {
                DBG("Got good sonobus URL: " << urlpart);

                // clear clipboard
                SystemClipboard::copyTextToClipboard("");

                return handleSonobusURL(url);
            }
        }
        else {
            // a web invite link, ours first
            urlpart = clip.fromFirstOccurrenceOf("https://stages.randomplanet.com/join?", true, true);
            if (urlpart.isEmpty()) urlpart = clip.fromFirstOccurrenceOf("https://stages.randomplanet.com/join/?", true, true);
            if (urlpart.isEmpty()) urlpart = clip.fromFirstOccurrenceOf("http://go.sonobus.net/sblaunch?", true, false);
            if (urlpart.isEmpty()) urlpart = clip.fromFirstOccurrenceOf("https://go.sonobus.net/sblaunch?", true, false);

            if (urlpart.isNotEmpty()) {
                urlpart = urlpart.upToFirstOccurrenceOf("\n", false, true).trim();
                urlpart = urlpart.upToFirstOccurrenceOf(" ", false, true).trim();
                URL url(urlpart);

                if (url.isWellFormed()) {
                    DBG("Got good http sonobus URL: " << urlpart);

                    SystemClipboard::copyTextToClipboard("");

                    return handleSonobusURL(url);
                }
            }
        }
    }

    return false;
}

bool ConnectView::handleSonobusURL(const URL & url)
{
    // Either a web invite link (host:port in "s") or the scheme://host:port/? form

    auto & pnames = url.getParameterNames();
    auto & pvals = url.getParameterValues();

    int ind;
    // The stage name: "stage" in newer links, "g" in older ones.
    ind = pnames.indexOf("stage", true);
    if (ind < 0) ind = pnames.indexOf("g", true);
    if (ind >= 0) {
        currConnectionInfo.groupName = pvals[ind];

        if ((ind = pnames.indexOf("p", true)) >= 0) {
            currConnectionInfo.groupPassword = pvals[ind];
        } else if (URL::removeEscapeChars(url.getAnchorString()).startsWith("#p=")) {
            currConnectionInfo.groupPassword = URL::removeEscapeChars(url.getAnchorString()).substring(3);   // web invite: the password follows '#'
        } else {
            currConnectionInfo.groupPassword = "";
        }

        if ((ind = pnames.indexOf("public", true)) >= 0) {
            currConnectionInfo.groupIsPublic = pvals[ind].getIntValue() > 0;
        } else {
            currConnectionInfo.groupIsPublic = false;
        }

    }

    if (url.getScheme() == "sonobusrp" || url.getScheme() == "sonobusplus" || url.getScheme() == "sonobus") {   // Accept both, generate only ours
        // use domain part as host:port
        String hostpart = url.getDomain();
        currConnectionInfo.serverHost =  hostpart.upToFirstOccurrenceOf(":", false, true);
        int port = url.getPort();
        if (port > 0) {
            currConnectionInfo.serverPort = port;
        } else {
            currConnectionInfo.serverPort = DEFAULT_SERVER_PORT;
        }
    }
    else {
        if ((ind = pnames.indexOf("s", true)) >= 0) {
            String hostpart = pvals[ind];
            currConnectionInfo.serverHost =  hostpart.upToFirstOccurrenceOf(":", false, true);
            String portpart = hostpart.fromFirstOccurrenceOf(":", false, false);
            int port = portpart.getIntValue();
            if (port > 0) {
                currConnectionInfo.serverPort = port;
            } else {
                currConnectionInfo.serverPort = DEFAULT_SERVER_PORT;
            }
        }
    }

    // A link without a password (a shared stage link) uses the one remembered for that stage, as the Stages list does
    if (currConnectionInfo.groupPassword.isEmpty() && currConnectionInfo.groupName.isNotEmpty()) {
        const String saved = processor.getSavedStagePassword(currConnectionInfo.serverHost, currConnectionInfo.serverPort, currConnectionInfo.groupName);
        if (saved.isNotEmpty()) currConnectionInfo.groupPassword = saved;
    }

    return true;
}


void ConnectView::updateServerStatusLabel(const String & mesg, bool mainonly)
{
    const double fadeAfterSec = 5.0;
    //mMainStatusLabel->setText(mesg, dontSendNotification);
    //Desktop::getInstance().getAnimator().fadeIn(mMainStatusLabel.get(), 200);
    //serverStatusFadeTimestamp = Time::getMillisecondCounterHiRes() * 1e-3 + fadeAfterSec;

    if (!mainonly) {
        mServerStatusLabel->setText(mesg, dontSendNotification);
        mPublicServerStatusInfoLabel->setText(mesg, dontSendNotification);
        showServerInfo(false);
        mServerStatusLabel->setVisible(true);
        mPublicServerStatusInfoLabel->setVisible(true);
    }
}


// A selected recent also fills the Private Stage form (server:port, stage, password), for a join with changes.
// The name stays the one in the name field. The tab does not change.
void ConnectView::populateFromRecent(const AooServerConnectionInfo & info)
{
    const String name = mServerUsernameEditor->getText().trim();
    currConnectionInfo = info;
    if (name.isNotEmpty()) currConnectionInfo.userName = name;
    updateServerFieldsFromConnectionInfo();
    mServerStatusLabel->setText(TRANS("Press Connect to Stage to join"), dontSendNotification);
    mServerStatusLabel->setVisible(true);
    showServerInfo(false);
    mServerGroupPasswordEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
    mServerGroupEditor->setColour(TextEditor::backgroundColourId, Colour(0xff050505));
    mServerGroupPasswordEditor->repaint(); mServerGroupEditor->repaint();
}

void ConnectView::updateServerFieldsFromConnectionInfo()
{
    if (currConnectionInfo.serverHost.trim().isEmpty() || currConnectionInfo.serverHost == DEFAULT_SERVER_HOST) {
        // never typed (or the stock default server): the field stays empty and shows its example
        mServerHostEditor->setText({}, false);
        mPublicServerHostEditor->setText({}, false);
    } else if (currConnectionInfo.serverPort == DEFAULT_SERVER_PORT) {
        mServerHostEditor->setText( currConnectionInfo.serverHost, false);
        mPublicServerHostEditor->setText( currConnectionInfo.serverHost, false);
    } else {
        String hostport;
        hostport << currConnectionInfo.serverHost << ":" << currConnectionInfo.serverPort;
        mServerHostEditor->setText( hostport, false);
        mPublicServerHostEditor->setText( hostport, false);
    }
    mServerUsernameEditor->setText(currConnectionInfo.userName.substring(0, SonobusAudioProcessor::kMaxUserNameLength), false);
    refreshName();
    mPublicServerUsernameEditor->setText(currConnectionInfo.userName, false);
    if (currConnectionInfo.groupIsPublic) {
        mPublicServerGroupEditor->setText(currConnectionInfo.groupName, false);
    } else if (currConnectionInfo.groupName.isNotEmpty()){
        mServerGroupEditor->setText(currConnectionInfo.groupName, false);
        layoutServerForm();
    }

    mServerGroupPasswordEditor->setPasswordCharacter(mServerGroupPasswordShowButton->getToggleState() ? 0 : 0x2022); // bullet if not showing password
    
    mServerGroupPasswordEditor->setText(currConnectionInfo.groupPassword, false);

}

void ConnectView::showPopTip(const String & message, int timeoutMs, Component * target, int maxwidth)
{
    // pop tips are visual only; also speak them for screen reader users
    SonoAccessibility::announce(message);

    popTip.reset(new BubbleMessageComponent());
    popTip->setAllowedPlacement(BubbleComponent::above);
    
    if (target) {
        if (auto * parent = target->findParentComponentOfClass<AudioProcessorEditor>()) {
            parent->addChildComponent (popTip.get());
        } else {
            addChildComponent(popTip.get());            
        }
    }
    else {
        addChildComponent(popTip.get());
    }
    
    AttributedString text(message);
    text.setJustification (Justification::centred);
    text.setColour (findColour (TextButton::textColourOffId));
    text.setFont(Font(12 * SonoLookAndFeel::getFontScale()));
    if (target) {
        popTip->showAt(target, text, timeoutMs);
    }
    else {
        Rectangle<int> topbox(getWidth()/2 - maxwidth/2, 0, maxwidth, 2);
        popTip->showAt(topbox, text, timeoutMs);
    }
    popTip->toFront(false);
    //AccessibilityHandler::postAnnouncement(message, AccessibilityHandler::AnnouncementPriority::medium);
}

void ConnectView::paint(Graphics & g)
{
    /*
    //g.fillAll (Colours::black);
    Rectangle<int> bounds = getLocalBounds();

    bounds.reduce(1, 1);
    bounds.removeFromLeft(3);
    
    g.setColour(bgColor);
    g.fillRoundedRectangle(bounds.toFloat(), 6.0f);
    g.setColour(outlineColor);
    g.drawRoundedRectangle(bounds.toFloat(), 6.0f, 0.5f);
*/
}


#pragma RecentsListModel


ConnectView::RecentsListModel::RecentsListModel(ConnectView * parent_) : parent(parent_)
{
    groupImage = ImageCache::getFromMemory(BinaryData::people_png, BinaryData::people_pngSize);
    personImage = ImageCache::getFromMemory(BinaryData::person_png, BinaryData::person_pngSize);
    removeImage = Drawable::createFromImageData(BinaryData::x_icon_svg, BinaryData::x_icon_svgSize);
}


void ConnectView::RecentsListModel::updateState()
{
    parent->processor.getRecentServerConnectionInfos(recents);

}

int ConnectView::RecentsListModel::getNumRows()
{
    return recents.size();
}

String ConnectView::RecentsListModel::getNameForRow (int rowNumber)
{
    if (isPositiveAndBelow(rowNumber, recents.size())) {
        const auto & info = recents.getReference(rowNumber);
        String text = info.groupName;
        text << ", " << (info.groupIsPublic ? TRANS("public") : TRANS("private"));
        if (info.groupPassword.isNotEmpty()) {
            text << ", " << TRANS("password protected");
        }
        if (info.userName.isNotEmpty()) {
            text << ", " << TRANS("as") << " " << info.userName;
        }
        if (info.serverHost != DEFAULT_SERVER_HOST) {
            text << ", " << TRANS("on server") << " " << info.serverHost;
        }
        text << ", " << Time(info.timestamp).toString(true, true, false);
        return text;
    }
    return ListBoxModel::getNameForRow(rowNumber);
}


// The three texts of a recents row: stage, name used, and the line below them
static String recentGroupText(const AooServerConnectionInfo & info)
{
    String grouptext;
    grouptext << (info.groupIsPublic ? TRANS("[P] ") : "") << info.groupName;
    return grouptext;
}

static String recentInfoText(const AooServerConnectionInfo & info)
{
    String infostr;

    if (info.groupIsPublic) {
        infostr += TRANS("PUBLIC") + " ";
    }

    if (info.groupPassword.isNotEmpty()) {
        infostr += TRANS("password protected,") + " ";
    }

    infostr += TRANS("on") + " " + Time(info.timestamp).toString(true, true, false) + " " ;

    if (info.serverHost != DEFAULT_SERVER_HOST) {
        infostr += TRANS("to") + " " +  info.serverHost + ":" + String(info.serverPort);   // The port too, so entries that differ only by port can be told apart
    }
    return infostr;
}

static String recentAddressText(const AooServerConnectionInfo & info)
{
    return info.serverHost != DEFAULT_SERVER_HOST ? info.serverHost + ":" + String(info.serverPort) : String();
}

// The whole row in the hover when a column is too narrow for its text
String ConnectView::RecentsListModel::getTooltipForRow (int rowNumber)
{
    if (rowNumber < 0 || rowNumber >= recents.size() || cachedWidth <= 0) return {};

    const auto & info = recents.getReference(rowNumber);
    const auto c = recentsColumns(cachedWidth);
    const float sc = SonoLookAndFeel::getFontScale();
    const Font stageFont(15.0f * sc, Font::bold), cellFont(15.0f * sc);
    const String grouptext = recentGroupText(info), addr = recentAddressText(info);
    const bool cut = stageFont.getStringWidthFloat(grouptext) > (float) (c.stageW - 2 * kRecentsCellPad - (info.groupPassword.isNotEmpty() ? 18 : 0))
                  || cellFont.getStringWidthFloat(info.userName) > (float) (c.nameW - 2 * kRecentsCellPad)
                  || cellFont.getStringWidthFloat(addr) > (float) (c.addrW - 2 * kRecentsCellPad);
    if (! cut) return {};
    return grouptext + " - " + info.userName + "\n" + recentInfoText(info).trim();
}

void ConnectView::RecentsListModel::paintListBoxItem (int rowNumber, Graphics &g, int width, int height, bool rowIsSelected)
{
    if (rowNumber >= recents.size()) return;

    if (rowIsSelected) {
        g.setColour (Colour(0xff1f5c58));   // the stage list's selected row
        g.fillRect(Rectangle<int>(0,0,width,height));
    }

    g.setColour(parent->findColour(separatorColourId));
    g.drawLine(0, height-1, width, height);

    AooServerConnectionInfo & info = recents.getReference(rowNumber);
    const auto c = recentsColumns(width);
    const float sc = SonoLookAndFeel::getFontScale();
    const int p = kRecentsCellPad;
    const Colour text = parent->findColour(nameTextColourId);

    // Stage, with a padlock after the name when it had a password
    const Font stageFont(15.0f * sc, Font::bold);
    const String grouptext = recentGroupText(info);
    const bool locked = info.groupPassword.isNotEmpty();
    const int stageRoom = c.stageW - 2 * p - (locked ? 18 : 0);
    g.setColour (text);
    g.setFont (stageFont);
    g.drawText (grouptext, c.stageX + p, 0, stageRoom, height, Justification::centredLeft, true);
    if (locked) {
        const int textW = jmin(stageRoom, (int) std::ceil(stageFont.getStringWidthFloat(grouptext)));
        drawRecentsLock(g, Rectangle<int>(c.stageX + p + textW + 4, 0, 14, height), Colour(0xffd6b03e).withMultipliedAlpha(0.85f));
    }

    g.setFont (Font(15.0f * sc));
    g.setColour (text.withAlpha(0.9f));
    g.drawText (info.userName, c.nameX + p, 0, c.nameW - 2 * p, height, Justification::centredLeft, true);

    g.setColour (text.withAlpha(0.55f));
    g.drawText (recentAddressText(info), c.addrX + p, 0, c.addrW - 2 * p, height, Justification::centredLeft, true);

    g.setColour (text.withAlpha(0.8f));
    g.drawText (Time(info.timestamp).toString(true, true, false), c.whenX + p, 0, c.whenW - 2 * p, height, Justification::centredLeft, true);

    const float rm = 12.0f;
    removeImage->drawWithin(g, Rectangle<float>((float) c.removeX + (36.0f - rm) * 0.5f, ((float) height - rm) * 0.5f, rm, rm), RectanglePlacement::fillDestination, 0.9);

    removeButtonX = c.removeX;
    cachedWidth = width;
}

void ConnectView::RecentsListModel::listBoxItemClicked (int rowNumber, const MouseEvent& e)
{
    // use this
    DBG("Clicked " << rowNumber << "  x: " << e.getPosition().x << "  width: " << cachedWidth);

    if (e.getPosition().x > removeButtonX) {
        parent->processor.removeRecentServerConnectionInfo(rowNumber);
        parent->updateRecents();
    }
    else {
        parent->populateFromRecent(recents.getReference(rowNumber));
    }
}

void ConnectView::RecentsListModel::listBoxItemDoubleClicked (int rowNumber, const MouseEvent& e)
{
    // A double-click joins at once, except on the remove button
    if (rowNumber < 0 || rowNumber >= recents.size() || e.getPosition().x > removeButtonX) return;
    if (e.getNumberOfClicks() != 2) return;   // a triple click must not connect twice

    parent->connectRecent(rowNumber);
}

void ConnectView::RecentsListModel::selectedRowsChanged(int rowNumber)
{
    parent->recentSelectionChanged();
}

void ConnectView::RecentsListModel::deleteKeyPressed (int rowNumber)
{
    DBG("delete key pressed");
    if (rowNumber < recents.size()) {
        parent->processor.removeRecentServerConnectionInfo(rowNumber);
        parent->updateRecents();
    }
}

void ConnectView::RecentsListModel::returnKeyPressed (int rowNumber)
{
    DBG("return key pressed: " << rowNumber);

    parent->connectRecent(rowNumber);   // the same as the Connect button
}

#pragma PublicGroupsListModel

ConnectView::PublicGroupsListModel::PublicGroupsListModel(ConnectView * parent_) : parent(parent_)
{
    groupImage = ImageCache::getFromMemory(BinaryData::people_png, BinaryData::people_pngSize);
    personImage = ImageCache::getFromMemory(BinaryData::person_png, BinaryData::person_pngSize);
}


void ConnectView::PublicGroupsListModel::updateState()
{
    groups.clear();
    parent->processor.getPublicGroupInfos(groups);
}

int ConnectView::PublicGroupsListModel::getNumRows()
{
    return groups.size();
}

void ConnectView::PublicGroupsListModel::paintListBoxItem (int rowNumber, Graphics &g, int width, int height, bool rowIsSelected)
{
    if (rowNumber >= groups.size()) return;

    AooPublicGroupInfo & info = groups.getReference(rowNumber);

    bool iscurr = parent->processor.isConnectedToServer() && info.groupName == parent->processor.getCurrentJoinedGroup();

    if (rowIsSelected || iscurr) {
        g.setColour (parent->findColour(selectedColourId));
        g.fillRect(Rectangle<int>(0,0,width,height));
    }

    g.setColour(parent->findColour(separatorColourId));
    g.drawLine(0, height-1, width, height);


    g.setColour (parent->findColour(nameTextColourId));
    g.setFont (parent->recentsGroupFont);


    float xratio = 0.7;
    int removewidth = 0 ; // jmin(36, height - 6);
    float yratio = 1.0; // 0.6
    float adjwidth = width - removewidth;

    // DebugLogC("Paint %s", text.toRawUTF8());
    float iconsize = height*yratio;
    float groupheight = height*yratio;
    g.drawImageWithin(groupImage, 0, 0, iconsize, iconsize, RectanglePlacement::fillDestination);
    g.drawFittedText (info.groupName, iconsize + 4, 0, adjwidth*xratio - 8 - iconsize, groupheight, Justification::centredLeft, true, 1.0f);

    g.setFont (parent->recentsNameFont);
    g.setColour (parent->findColour(nameTextColourId).withAlpha(0.8f));
    g.drawImageWithin(personImage, adjwidth*xratio, 0, iconsize, iconsize, RectanglePlacement::fillDestination);
    String usertext;
    usertext << info.activeCount << (info.activeCount > 1 ? TRANS(" active users") : TRANS(" active user"));
    g.drawFittedText (usertext, adjwidth*xratio + iconsize, 0, adjwidth*(1.0f - xratio) - 4 - iconsize, groupheight, Justification::centredLeft, true, 1.0f);


    //g.setColour (parent->findColour(nameTextColourId).withAlpha(0.5f));
    //g.setFont (parent->recentsInfoFont);
    //g.drawFittedText (infostr, 14, height * yratio, adjwidth - 24, height * (1.0f - yratio), Justification::centredTop, true);

    cachedWidth = width;
}

String ConnectView::PublicGroupsListModel::getNameForRow (int rowNumber)
{
    if (isPositiveAndBelow(rowNumber, groups.size())) {
        const auto & info = groups.getReference(rowNumber);
        String text = info.groupName;
        text << ", " << info.activeCount << (info.activeCount == 1 ? TRANS(" active user") : TRANS(" active users"));
        if (parent->processor.isConnectedToServer() && info.groupName == parent->processor.getCurrentJoinedGroup()) {
            text << ", " << TRANS("joined");
        }
        return text;
    }
    return ListBoxModel::getNameForRow(rowNumber);
}

void ConnectView::PublicGroupsListModel::returnKeyPressed (int rowNumber)
{
    DBG("return key pressed: " << rowNumber);

    groupSelected(rowNumber);
}

void ConnectView::PublicGroupsListModel::listBoxItemClicked (int rowNumber, const MouseEvent& e)
{
    // use this
    DBG("Clicked " << rowNumber << "  x: " << e.getPosition().x << "  width: " << cachedWidth);

    groupSelected(rowNumber);

}

void ConnectView::PublicGroupsListModel::groupSelected(int rowNumber)
{
    if (rowNumber >= groups.size() || rowNumber < 0) {
        DBG("Clicked out of bounds row!");
        return;
    }

    auto & ginfo = groups.getReference(rowNumber);

    if (parent->processor.isConnectedToServer() && ginfo.groupName == parent->processor.getCurrentJoinedGroup()) {
        DBG("Already joined this group!");
        return;
    }

    if (parent->processor.isConnectedToServer()) {
        parent->currConnectionInfo.groupName = ginfo.groupName;
        parent->currConnectionInfo.groupPassword.clear();
        parent->currConnectionInfo.groupIsPublic = true;
        parent->currConnectionInfo.timestamp = Time::getCurrentTime().toMilliseconds();
        parent->processor.addRecentServerConnectionInfo(parent->currConnectionInfo);

        bool isPublic = true;

        parent->processor.leaveServerGroup(parent->processor.getCurrentJoinedGroup());

        parent->processor.joinServerGroup(parent->currConnectionInfo.groupName, parent->currConnectionInfo.groupPassword, isPublic);

        parent->processor.setWatchPublicGroups(false);
    }
    else {

        AooServerConnectionInfo cinfo;
        cinfo.userName = parent->mPublicServerUsernameEditor->getText().trim();
        cinfo.groupName = ginfo.groupName;
        cinfo.groupIsPublic = true;
        cinfo.serverHost = parent->currConnectionInfo.serverHost;
        cinfo.serverPort = parent->currConnectionInfo.serverPort;

        parent->connectWithInfo(cinfo);
    }
}


void ConnectView::PublicGroupsListModel::selectedRowsChanged(int rowNumber)
{

}
