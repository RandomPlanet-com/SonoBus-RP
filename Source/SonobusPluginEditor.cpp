// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2020 Jesse Chappell
// Modifications Copyright (C) 2026 Jason Buecker (Random Planet)



#include "SbChooserCombo.h"
#include "SonobusPluginProcessor.h"
#include "SonoAccessibility.h"
#include "ScreenReaderAnnouncer.h"
#include "SonobusPluginEditor.h"
#include "SonobusPlusVersion.h"

#include "BeatToggleGrid.h"

#include "PeersContainerView.h"
#include "WaveformTransportComponent.h"
#include "SonoUtility.h"
#include "SonobusTypes.h"
#include "ChannelGroupsView.h"
#include "MonitorDelayView.h"
#include "ChatView.h"
#include "SoundboardView.h"
#include "AutoUpdater.h"
#include "LatencyMatchView.h"
#include "SuggestNewGroupView.h"
#include "SonoCallOutBox.h"
#include "StagesView.h"
#include "SbTextFit.h"
#include "SbDataPaths.h"
#include <sstream>
#include <sys/stat.h>

// In a host: one line per editor size (ui.log, 256 kB, rotated once), so a resize report can be read back.
static void sbUiLog(const String& msg)
{
    if (JUCEApplicationBase::isStandaloneApp()) return;
    const std::string lp = sbLogDir() + "/ui.log";
    struct stat st; if (stat(lp.c_str(), &st) == 0 && st.st_size > 256 * 1024) { std::rename(lp.c_str(), (lp + ".1").c_str()); }
    if (FILE* f = fopen(lp.c_str(), "a")) {
        fprintf(f, "%s %s\n", Time::getCurrentTime().formatted("%Y-%m-%d %H:%M:%S").toRawUTF8(), msg.toRawUTF8());
        fclose(f);
    }
}

// The editor asks for a size of its own (side panels): logged in a host, where it should not happen.
static void sbOwnSize(Component& ed, int w, int h, const char* why)
{
    sbUiLog("editor ASKS for " + String(w) + " x " + String(h) + " (" + why + ")");
    ed.setSize(w, h);
}

#if JUCE_ANDROID
#include "juce_core/native/juce_BasicNativeHeaders.h"
#include "juce_core/juce_core.h"
#include "juce_core/native/juce_JNIHelpers_android.h"
#endif


enum {
    PeriodicUpdateTimerId = 0,
    CheckForNewVersionTimerId
};


enum {
    nameTextColourId = 0x1002830,
    selectedColourId = 0x1002840,
    separatorColourId = 0x1002850,
};

enum {
    PeerLayoutRadioGroupId = 1
};

static constexpr float kMinUiScale = 0.75f, kMaxUiScale = 1.5f, kUiScaleStep = 0.125f;
#define SONOBUS_SCHEME "sonobusrp"   // Our own URL scheme

using namespace SonoAudio;


class SonobusAudioProcessorEditor::PatchMatrixView : public Component, public BeatToggleGridDelegate
{
public:
    PatchMatrixView(SonobusAudioProcessor& p) : Component(), processor(p) {
        
        grid = std::make_unique<BeatToggleGrid>();
        grid->setTitle(TRANS("Audio routing matrix"));
        grid->setDelegate(this);
        
        addAndMakeVisible(grid.get());
        
        updateGrid();
    }
    virtual ~PatchMatrixView() {
    }
    
    bool beatToggleGridPressed(BeatToggleGrid* grid, int index, const MouseEvent & event) override { 
        int count = processor.getNumberRemotePeers();
        if (count == 0) return false;
        
        int src = index/count;
        int dest = index % count;        
        bool currval = processor.getPatchMatrixValue(src, dest);
        valonpress = currval;
        
        processor.setPatchMatrixValue(src, dest, !currval);

        updateGrid();

        return true;
    }
    
    bool beatToggleGridMoved(BeatToggleGrid* grid, int fromIndex, int toIndex, const MouseEvent & event) override {
        int count = processor.getNumberRemotePeers();
        if (count == 0) return false;
        
        int tosrc = toIndex/count;
        int todest = toIndex % count;        
        bool currval = processor.getPatchMatrixValue(tosrc, todest);
        
        processor.setPatchMatrixValue(tosrc, todest, !valonpress);
        
        updateGrid();
        return true;
    }
    
    bool beatToggleGridReleased(BeatToggleGrid* grid, int index, const MouseEvent & event) override {
        return true;
    }
    
    void updateGrid()
    {
        int count = processor.getNumberRemotePeers();
        if ( count*count != grid->getItems()) {
            updateGridLayout();
        }
        
        for (int i=0; i < count; ++i) {
            for (int j=0; j < count; ++j) {
                int item = i*count + j;
                
                grid->setSelected(processor.getPatchMatrixValue(i, j), item);
                if (i == j) {
                    grid->setAccented(processor.getPatchMatrixValue(i, j), item);                    
                }
            }            
        }
        
        grid->refreshGrid(false);
        repaint();
    }
    
    // Number column wide enough for the highest player number
    int numberColumnWidth() const
    {
        return jmax(30, SbTextFit::textWidth(Font(15.0f), String(processor.getNumberRemotePeers())) + 10 + 4 + 2);
    }

    // Pad wide enough for its "n>n" label at the largest type the grid draws pads with (35 px at this height)
    int padWidth() const
    {
        const int count = processor.getNumberRemotePeers();
        const String widest = String(count) + ">" + String(count);
        return jmax(60, SbTextFit::textWidth(Font(35.0f), widest) + 10 + 11);
    }

    Rectangle<int> getPreferredBounds() const
    {
        int count = processor.getNumberRemotePeers();
        int labwidth = numberColumnWidth();
        int labheight= 18;
        int buttwidth = padWidth();
        int buttheight = 44;

        Rectangle<int> prefsize;
        prefsize.setX(0);
        prefsize.setY(0);
        prefsize.setWidth(count * buttwidth + labwidth);
        prefsize.setHeight(count * buttheight + labheight);

        return prefsize;
    }

    
    void updateGridLayout() {

        int count = processor.getNumberRemotePeers();
        
        
        topbox.items.clear();
        topbox.flexDirection = FlexBox::Direction::row;    
        leftbox.items.clear();
        leftbox.flexDirection = FlexBox::Direction::column;    

        while (leftLabels.size() < count) {
            Label * leftlab = new Label("lab", String::formatted("%d", leftLabels.size() + 1));
            leftlab->setJustificationType(Justification::centred);
            leftLabels.add(leftlab);

            Label * toplab = new Label("lab", String::formatted("%d", topLabels.size() + 1));
            toplab->setJustificationType(Justification::centred);
            topLabels.add(toplab);

            addAndMakeVisible( leftLabels.getUnchecked(leftLabels.size()-1));
            addAndMakeVisible( topLabels.getUnchecked(topLabels.size()-1));
        }
        
        for (int i=0; i < leftLabels.size(); ++i) {
            leftLabels.getUnchecked(i)->setVisible(i < count);
            topLabels.getUnchecked(i)->setVisible(i < count);
        }
        
        int labwidth = numberColumnWidth();
        int labheight= 18;
        int buttheight = 36;
        
        topbox.items.add(FlexItem(labwidth, labheight));

        grid->setItems(count * count);
        grid->setSegments(count);
        
        for (int i=0; i < count; ++i) {
            grid->setSegmentSize(count, i);
        }
        
        grid->refreshGrid(true);
        
        for (int i=0; i < count; ++i) {

            for (int j=0; j < count; ++j) {
                int item = i*count + j;
                grid->setLabel(String::formatted("%d>%d", i+1, j+1), item);                
            }
            
            topbox.items.add(FlexItem(20, labheight, *topLabels.getUnchecked(i)).withMargin(2).withFlex(1));
            leftbox.items.add(FlexItem(20, labheight, *leftLabels.getUnchecked(i)).withMargin(2).withFlex(1));            
        }
        

        middlebox.items.clear();
        middlebox.flexDirection = FlexBox::Direction::row;    
        middlebox.items.add(FlexItem(labwidth, labheight, leftbox).withMargin(2).withFlex(0));
        middlebox.items.add(FlexItem(labwidth, buttheight, *grid).withMargin(2).withFlex(1));
        

        
        mainbox.items.clear();
        mainbox.flexDirection = FlexBox::Direction::column;    
        mainbox.items.add(FlexItem(labwidth*2, labheight, topbox).withMargin(2).withFlex(0).withMaxHeight(30));
        mainbox.items.add(FlexItem(labwidth*2, buttheight, middlebox).withMargin(2).withFlex(1));
        
        resized();
    }
    
    void paint (Graphics& g) override
    {

    }

    void resized() override
    {
        Component::resized();
        
        mainbox.performLayout(getLocalBounds());    
    }
    
    std::unique_ptr<BeatToggleGrid> grid;
    OwnedArray<Label> leftLabels;
    OwnedArray<Label> topLabels;

    FlexBox mainbox;
    FlexBox middlebox;
    FlexBox leftbox;
    FlexBox topbox;

    
    bool valonpress = false;
    
    SonobusAudioProcessor & processor;
};



static void configLabel(Label *label, bool val)
{
    if (val) {
        label->setFont(12);
        label->setColour(Label::textColourId, Colour(0x90eeeeee));
        label->setJustificationType(Justification::centred);        
    }
    else {
        label->setFont(14);
        //label->setColour(Label::textColourId, Colour(0xaaeeeeee));
        label->setJustificationType(Justification::centredLeft);
    }
}

static void configServerLabel(Label *label)
{
    label->setFont(14);
    label->setColour(Label::textColourId, Colour(0x90eeeeee));
    label->setJustificationType(Justification::centredRight);        
}

void SonobusAudioProcessorEditor::configEditor(TextEditor *editor, bool passwd)
{
    editor->addListener(this);
    if (passwd)  {
        editor->setIndents(8, 6);        
    } else {
        editor->setIndents(8, 8);
    }
}


//==============================================================================
SonobusAudioProcessorEditor::SonobusAudioProcessorEditor (SonobusAudioProcessor& p)
    : AudioProcessorEditor (&p), processor (p),  sonoLookAndFeel(p.getUseUniversalFont()), sonoSliderLNF(13), smallLNF(14), teensyLNF(11), panSliderLNF(12)
{
    if (p.getUseUniversalFont()) {
#if JUCE_ANDROID
        SonoLookAndFeel::setFontScale(1.0f);
#elif JUCE_WINDOWS
        SonoLookAndFeel::setFontScale(1.35f);
#else
        SonoLookAndFeel::setFontScale(1.25f);
#endif
    }
    else {
        SonoLookAndFeel::setFontScale(1.0f);
    }

    LookAndFeel::setDefaultLookAndFeel(&sonoLookAndFeel);
    
    sonoLookAndFeel.setUsingNativeAlertWindows(true);

    // Test aid: SB_UI_CMD=<folder> runs one-line commands from <folder>/cmd.txt (see runUiCommand).
    const String uiCmd = SystemStats::getEnvironmentVariable("SB_UI_CMD", {});
    if (uiCmd.isNotEmpty()) {
        mUiCmdDir = File(uiCmd);
        mUiCmdDir.createDirectory();
        sonoLookAndFeel.setUsingNativeAlertWindows(false);   // dialogs the test can see and answer
    }

    mSettingsFolder = processor.getSupportDir();

    setupLocalisation(processor.getLanguageOverrideCode());

    sonoLookAndFeel.setLanguageCode(mActiveLanguageCode, processor.getUseUniversalFont());
    sonoSliderLNF.setLanguageCode(mActiveLanguageCode, processor.getUseUniversalFont());
    smallLNF.setLanguageCode(mActiveLanguageCode, processor.getUseUniversalFont());
    teensyLNF.setLanguageCode(mActiveLanguageCode, processor.getUseUniversalFont());
    panSliderLNF.setLanguageCode(mActiveLanguageCode, processor.getUseUniversalFont());

    setColour (nameTextColourId, Colour::fromFloatRGBA(1.0f, 1.0f, 1.0f, 0.9f));
    setColour (selectedColourId, Colour::fromFloatRGBA(0.0f, 0.4f, 0.8f, 0.5f));
    setColour (separatorColourId, Colour::fromFloatRGBA(0.3f, 0.3f, 0.3f, 0.3f));

    mWorkPool = std::make_unique<ThreadPool>(1);
    
    sonoSliderLNF.textJustification = Justification::centredRight;
    sonoSliderLNF.sliderTextJustification = Justification::centredRight;
    
    
    Array<AooServerConnectionInfo> recents;
    processor.getRecentServerConnectionInfos(recents);
    if (recents.size() > 0) {
        currConnectionInfo = recents.getReference(0);
    }
    else {
        // defaults
        currConnectionInfo.groupName = "";
        String username = processor.getCurrentUsername();

        if (username.isEmpty()) {
#if JUCE_IOS
            //String username = SystemStats::getFullUserName(); //SystemStats::getLogonName();
            username = SystemStats::getComputerName(); //SystemStats::getLogonName();
#else
            username = SystemStats::getFullUserName(); //SystemStats::getLogonName();
            //if (username.length() > 0) username = username.replaceSection(0, 1, username.substring(0, 1).toUpperCase());
#endif
        }
        if (username.isEmpty()) { // fallback
            username = SystemStats::getComputerName();
        }
        
        currConnectionInfo.userName = username.trim();

        currConnectionInfo.serverHost = {};   // no built-in hub: the Private Stage field starts empty
        currConnectionInfo.serverPort = DEFAULT_HUB_SERVER_PORT;
    }

    String lastusername = processor.getShownUsername().trim();
    if (lastusername.isNotEmpty()) {
        currConnectionInfo.userName = lastusername;
    }

    mTitleLabel = std::make_unique<Label>("title", TRANS("SonoBus RP"));
    mTitleLabel->setFont(20);
    mTitleLabel->setAccessible(false);
    mTitleLabel->setColour(Label::textColourId, Colour(0xff47b0f8));
    mTitleLabel->setInterceptsMouseClicks(true, false);
    mTitleLabel->addMouseListener(this, false);

    mTitleImage = std::make_unique<ImageComponent>("title");
    mTitleImage->setImage(ImageCache::getFromMemory(BinaryData::sonobus_logo_96_png, BinaryData::sonobus_logo_96_pngSize));
    mTitleImage->setInterceptsMouseClicks(true, false);
    mTitleImage->addMouseListener(this, false);

    
    mMainGroupLabel = std::make_unique<Label>("group", "");
    mMainGroupLabel->setJustificationType(Justification::centredLeft);
    mMainGroupLabel->setFont(Font(21.0f, Font::bold));   // Header more visible
    mMainGroupLabel->setEnabled(false);
    mMainGroupLabel->setTitle(TRANS("Stage Name"));


    mMainUserLabel = std::make_unique<Label>("user", "");
    mMainUserLabel->setJustificationType(Justification::centredLeft);
    mMainUserLabel->setTitle(TRANS("Your Name"));
    mMainUserLabel->setFont(17);
    mMainUserLabel->setEnabled(false);
    // A click edits the name in place (same box, same type); Enter or leaving the field renames live on the stage
    mMainUserLabel->setEditable(true, false, false);
    mMainUserLabel->setMouseCursor(MouseCursor::IBeamCursor);
    mMainUserLabel->onTextChange = [this] { mainNameEdited(); };
    // The stage name only shows; the stage menu opens from its arrow
    mMainGroupLabel->setInterceptsMouseClicks(true, false);

    // What this player plays, in reach at all times; same stored value as the Connect panel's field
    mMainInstrumentCombo = std::make_unique<SbChooserCombo>("maininstrument");
    mMainInstrumentCombo->setEditableText(true);   // the list is a help; anything can be typed
    mMainInstrumentCombo->addItemList(ConnectView::instrumentChoices(), 1);
    mMainInstrumentCombo->setTextWhenNothingSelected(TRANS("Your instrument"));
    mMainInstrumentCombo->setTitle(TRANS("Your instrument"));
    mMainInstrumentCombo->setTooltip(TRANS("What you play. Others see it in the player list and the Stages Directory."));
    mMainInstrumentCombo->getProperties().set("leadText", TRANS("Instrument"));   // small caption on top, value under it
    mMainInstrumentCombo->setText(processor.getCurrentInstrument(), dontSendNotification);
    mMainInstrumentCombo->onChange = [this] {
        processor.setCurrentInstrument(mMainInstrumentCombo->getText());
        mMainInstrumentCombo->setText(processor.getCurrentInstrument(), dontSendNotification);
        if (mConnectView) mConnectView->refreshInstrument();
        fitTopBandToText();
    };

    mMainPeerLabel = std::make_unique<Label>("peers", "");
    mMainPeerLabel->setTitle(TRANS("User Count"));
    mMainPeerLabel->setJustificationType(Justification::centred);
    mMainPeerLabel->setFont(Font(24.0f, Font::bold));   // Player count
    mMainPeerLabel->setEnabled(false);

    mMainMessageLabel = std::make_unique<Label>("mesg", "");
    mMainMessageLabel->setJustificationType(Justification::centred);
    mMainMessageLabel->setFont(20);

    mMainPersonImage = std::make_unique<ImageComponent>();
    mMainPersonImage->setImage(ImageCache::getFromMemory(BinaryData::person_png, BinaryData::person_pngSize));
    mMainGroupImage = std::make_unique<ImageComponent>();
    mMainGroupImage->setImage(ImageCache::getFromMemory(BinaryData::people_png, BinaryData::people_pngSize));
    mMainPersonImage->setInterceptsMouseClicks(true, false);   // not a way into the stage menu: its arrow is
    mMainGroupImage->setInterceptsMouseClicks(true, false);
    mMainPersonImage->setAccessible(false);
    mMainGroupImage->setAccessible(false);


    mPeerLayoutFullButton = std::make_unique<SonoDrawableButton>("peerfull", DrawableButton::ButtonStyle::ImageOnButtonBackground);
    std::unique_ptr<Drawable> fullimg(Drawable::createFromImageData(BinaryData::dispfull_svg, BinaryData::dispfull_svgSize));
    mPeerLayoutFullButton->setImages(fullimg.get());
    mPeerLayoutFullButton->addListener(this);
    mPeerLayoutFullButton->setClickingTogglesState(false);
    mPeerLayoutFullButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mPeerLayoutFullButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mPeerLayoutFullButton->setColour(SonoTextButton::outlineColourId, Colours::transparentBlack);
    mPeerLayoutFullButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mPeerLayoutFullButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mPeerLayoutFullButton->setTitle(TRANS("Detailed View"));
    mPeerLayoutFullButton->setTooltip(TRANS("Shows full information for connected users"));
    mPeerLayoutFullButton->setConnectedEdges(Button::ConnectedOnLeft);
    mPeerLayoutFullButton->setRadioGroupId(PeerLayoutRadioGroupId);

    mPeerLayoutMinimalButton = std::make_unique<SonoDrawableButton>("peermin", DrawableButton::ButtonStyle::ImageOnButtonBackground);
    std::unique_ptr<Drawable> minimg(Drawable::createFromImageData(BinaryData::dispminimal_svg, BinaryData::dispminimal_svgSize));
    mPeerLayoutMinimalButton->setImages(minimg.get());
    mPeerLayoutMinimalButton->addListener(this);
    mPeerLayoutMinimalButton->setClickingTogglesState(false);
    mPeerLayoutMinimalButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mPeerLayoutMinimalButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mPeerLayoutMinimalButton->setColour(SonoTextButton::outlineColourId, Colours::transparentBlack);
    mPeerLayoutMinimalButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mPeerLayoutMinimalButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mPeerLayoutMinimalButton->setTooltip(TRANS("Shows minimal information for connected users"));
    mPeerLayoutMinimalButton->setTitle(TRANS("Minimal View"));
    mPeerLayoutMinimalButton->setConnectedEdges(Button::ConnectedOnRight);
    mPeerLayoutMinimalButton->setRadioGroupId(PeerLayoutRadioGroupId);


    mInGainSlider     = std::make_unique<Slider>(Slider::LinearHorizontal,  Slider::TextBoxAbove);
    mInGainSlider->setName("ingain");
    mInGainSlider->setTitle(TRANS("In Level"));
    mInGainSlider->setSliderSnapsToMousePosition(processor.getSlidersSnapToMousePosition());
    mInGainSlider->setTextBoxIsEditable(true);
    mInGainSlider->setScrollWheelEnabled(false);


    mInMixerButton = std::make_unique<TextButton>("mix");
    mInMixerButton->setButtonText(TRANS("INPUT MIXER"));
    mInMixerButton->setLookAndFeel(&smallLNF);
    mInMixerButton->addListener(this);
    mInMixerButton->setClickingTogglesState(true);
    mInMixerButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.1, 0.3, 0.4, 1.0));
    mInMixerButton->setTooltip(TRANS("This button shows/hides the Input Mixer where you can organize your audio input levels, panning, and effects before your signal is sent out. You can also control how you monitor yourself."));

    mInMuteButton = std::make_unique<TextButton>("mute");
    mInMuteButton->setButtonText(TRANS("MUTE"));
    mInMuteButton->setLookAndFeel(&smallLNF);
    mInMuteButton->addListener(this);
    mInMuteButton->setClickingTogglesState(true);
    mInMuteButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.6, 0.3, 0.1, 1.0));
    mInMuteButton->setTooltip(TRANS("Mutes your input preventing everyone from hearing you, without any indicator"));
    mInMonMuteAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainInMute, *mInMuteButton);

    mInSoloButton = std::make_unique<TextButton>("solo");
    mInSoloButton->setButtonText(TRANS("SOLO"));
    mInSoloButton->setLookAndFeel(&smallLNF);
    mInSoloButton->addListener(this);
    mInSoloButton->setClickingTogglesState(true);
    mInSoloButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(1.0, 1.0, 0.6, 0.7f));
    mInSoloButton->setColour(TextButton::textColourOnId, Colours::darkblue);

    mInSoloButton->setTooltip(TRANS("Listen to only yourself, and other soloed users. Alt-click to exclusively solo yourself."));
    mInMonSoloAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainMonitorSolo, *mInSoloButton);


    mMonDelayButton = std::make_unique<TextButton>("mondel");
    mMonDelayButton->setButtonText(TRANS("MON DELAY"));
    mMonDelayButton->setLookAndFeel(&smallLNF);
    mMonDelayButton->addListener(this);
    mMonDelayButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.6, 1.0, 0.6, 0.7f));
    mMonDelayButton->setColour(TextButton::textColourOnId, Colours::darkblue);
    mMonDelayButton->setTooltip(TRANS("Control additional self-monitoring delay, which can help mitigate synchronization with others"));

    
    mMainMuteButton = std::make_unique<SonoDrawableButton>("sendmute", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> sendallowimg(Drawable::createFromImageData(BinaryData::mic_svg, BinaryData::mic_svgSize));
    std::unique_ptr<Drawable> senddisallowimg(Drawable::createFromImageData(BinaryData::mic_disabled_svg, BinaryData::mic_disabled_svgSize));
    mMainMuteButton->setTitle(TRANS("Send Mute"));
    mMainMuteButton->setImages(sendallowimg.get(), nullptr, nullptr, nullptr, senddisallowimg.get());
    mMainMuteButton->addListener(this);
    mMainMuteButton->setClickingTogglesState(true);
    mMainMuteButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mMainMuteButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mMainMuteButton->setColour(SonoTextButton::outlineColourId, Colours::transparentBlack);
    mMainMuteButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mMainMuteButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mMainMuteButton->setTooltip(TRANS("Silences your Input, none of your audio (including file playback) will be sent to users and they will see a muted indicator"));

    // Banner over the send controls so a muted send cannot be mistaken for a live one.
    mSendMutedLabel = std::make_unique<Label>("sendmuted", TRANS("SEND MUTED"));
    mSendMutedLabel->setFont(Font(17.0f, Font::bold));
    mSendMutedLabel->setJustificationType(Justification::centred);
    mSendMutedLabel->setMinimumHorizontalScale(1.0f);
    mSendMutedLabel->setColour(Label::textColourId, Colour(0xffff5040));
    mSendMutedLabel->setColour(Label::backgroundColourId, Colour::fromFloatRGBA(0.0, 0.0, 0.0, 0.85));
    mSendMutedLabel->setColour(Label::outlineColourId, Colour(0xffff5040));
    mSendMutedLabel->setInterceptsMouseClicks(false, false);

    mMainRecvMuteButton = std::make_unique<SonoDrawableButton>("recvmute", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> recvallowimg(Drawable::createFromImageData(BinaryData::hearothers_svg, BinaryData::hearothers_svgSize));
    std::unique_ptr<Drawable> recvdisallowimg(Drawable::createFromImageData(BinaryData::muteothers_svg, BinaryData::muteothers_svgSize));
    mMainRecvMuteButton->setImages(recvallowimg.get(), nullptr, nullptr, nullptr, recvdisallowimg.get());
    mMainRecvMuteButton->addListener(this);
    mMainRecvMuteButton->setClickingTogglesState(true);
    mMainRecvMuteButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mMainRecvMuteButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mMainRecvMuteButton->setColour(SonoTextButton::outlineColourId, Colours::transparentBlack);
    mMainRecvMuteButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mMainRecvMuteButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mMainRecvMuteButton->setTooltip(TRANS("Mutes/Unmutes all users, no audio data will be received when users are muted"));
    mMainRecvMuteButton->setTitle(TRANS("Mute All Others"));

    mMainPushToTalkButton = std::make_unique<SonoDrawableButton>("ptt", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> pttimg(Drawable::createFromImageData(BinaryData::mic_pointing_svg, BinaryData::mic_pointing_svgSize));
    std::unique_ptr<Drawable> pttonimg(Drawable::createFromImageData(BinaryData::speaker_disabled_svg, BinaryData::speaker_disabled_svgSize));
    mMainPushToTalkButton->setImages(pttimg.get()/*, nullptr, pttonimg.get()*/);
    mMainPushToTalkButton->addMouseListener(this, false);
    mMainPushToTalkButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mMainPushToTalkButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mMainPushToTalkButton->setColour(SonoTextButton::outlineColourId, Colours::transparentBlack);
    mMainPushToTalkButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mMainPushToTalkButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mMainPushToTalkButton->setTitle(TRANS("Push To Talk"));
    String pttmessage = TRANS("When pressed, mutes others and unmutes you momentarily (push to talk).");
#if !(JUCE_IOS || JUCE_ANDROID)
    pttmessage += TRANS(" Use the 'T' key as a shortcut.");
#endif
    mMainPushToTalkButton->setTooltip(pttmessage);
    
    mMetContainer = std::make_unique<Component>();
    mEffectsContainer = std::make_unique<Component>();

    
    
    mMetButtonBg = std::make_unique<DrawableRectangle>();
    mMetButtonBg->setCornerSize(Point<float>(8,8));
    mMetButtonBg->setFill (Colour::fromFloatRGBA(0.0, 0.0, 0.0, 1.0));
    mMetButtonBg->setStrokeFill (Colour::fromFloatRGBA(0.5, 0.5, 0.5, 0.25));
    mMetButtonBg->setStrokeThickness(0.5);

    mDragDropBg = std::make_unique<DrawableRectangle>();
    mDragDropBg->setFill (Colour::fromFloatRGBA(0.5, 0.5, 0.5, 0.2));

    mFileAreaBg = std::make_unique<DrawableRectangle>();
    mFileAreaBg->setCornerSize(Point<float>(8,8));
    mFileAreaBg->setFill (Colour::fromFloatRGBA(0.04, 0.04, 0.04, 1.0));
    mFileAreaBg->setStrokeFill (Colour::fromFloatRGBA(0.5, 0.5, 0.5, 0.25));
    mFileAreaBg->setStrokeThickness(0.5);
    
    
    mMetEnableButton = std::make_unique<SonoDrawableButton>("metenable", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> metimg(Drawable::createFromImageData(BinaryData::met_svg, BinaryData::met_svgSize));
    mMetEnableButton->setImages(metimg.get(), nullptr, nullptr, nullptr, nullptr);
    mMetEnableButton->addListener(this);
    mMetEnableButton->setClickingTogglesState(true);
    mMetEnableButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mMetEnableButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mMetEnableButton->setTooltip(TRANS("Metronome On/Off"));
    mMetEnableButton->setTitle(TRANS("Metronome"));

    
    mMetConfigButton = std::make_unique<SonoDrawableButton>("metconf", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> metcfgimg(Drawable::createFromImageData(BinaryData::dots_svg, BinaryData::dots_svgSize));
    mMetConfigButton->setImages(metcfgimg.get(), nullptr, nullptr, nullptr, nullptr);
    mMetConfigButton->addListener(this);
    mMetConfigButton->setColour(TextButton::buttonOnColourId, Colours::transparentBlack);
    mMetConfigButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    auto metoptstr = TRANS("Metronome Options");
    mMetConfigButton->setTooltip(metoptstr);
    mMetConfigButton->setTitle(metoptstr);

    mMetTempoSlider     = std::make_unique<Slider>(Slider::RotaryHorizontalVerticalDrag,  Slider::TextBoxAbove);
    mMetTempoSlider->setName("mettempo");
    mMetTempoSlider->setTitle(TRANS("Tempo"));
    mMetTempoSlider->setSliderSnapsToMousePosition(false);
    mMetTempoSlider->setScrollWheelEnabled(false);
    configKnobSlider(mMetTempoSlider.get());
    mMetTempoSlider->setTextBoxStyle(Slider::TextBoxAbove, true, 80, 18);
    mMetTempoSlider->setTextBoxIsEditable(true);
    mMetTempoSlider->setWantsKeyboardFocus(true);

    
    mMetLevelSlider     = std::make_unique<Slider>(Slider::RotaryHorizontalVerticalDrag,  Slider::NoTextBox);
    mMetLevelSlider->setName("metvol");
    mMetLevelSlider->setTitle(TRANS("Metronome Level"));
    mMetLevelSlider->setSliderSnapsToMousePosition(false);
    mMetLevelSlider->setScrollWheelEnabled(false);
    configKnobSlider(mMetLevelSlider.get());
    mMetLevelSlider->setTextBoxStyle(Slider::TextBoxAbove, true, 80, 18);
    mMetLevelSlider->setTextBoxIsEditable(true);
    mMetLevelSlider->setWantsKeyboardFocus(true);

    mMetLevelSliderLabel = std::make_unique<Label>(SonobusAudioProcessor::paramDry, TRANS("Level"));
    configLabel(mMetLevelSliderLabel.get(), false);
    mMetLevelSliderLabel->setJustificationType(Justification::centred);
    mMetLevelSliderLabel->setAccessible(false);


    mMetTempoSliderLabel = std::make_unique<Label>(SonobusAudioProcessor::paramDry, TRANS("Tempo"));
    configLabel(mMetTempoSliderLabel.get(), false);
    mMetTempoSliderLabel->setJustificationType(Justification::centred);
    mMetTempoSliderLabel->setAccessible(false);

    mMetSendButton = std::make_unique<SonoDrawableButton>("sendmute", DrawableButton::ButtonStyle::ImageOnButtonBackground);
    std::unique_ptr<Drawable> metsendimg(Drawable::createFromImageData(BinaryData::send_group_svg, BinaryData::send_group_svgSize));
    mMetSendButton->setImages(metsendimg.get(), nullptr, nullptr, nullptr, nullptr);
    mMetSendButton->addListener(this);
    mMetSendButton->setClickingTogglesState(true);
    mMetSendButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.5, 0.7, 0.65));
    mMetSendButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    auto sendmetstr = TRANS("Send Metronome to All");
    mMetSendButton->setTooltip(sendmetstr);
    mMetSendButton->setTitle(sendmetstr);

    mMetSyncButton = std::make_unique<TextButton>("metsync");
    mMetSyncButton->setButtonText(TRANS("Sync to Host"));
    mMetSyncButton->setLookAndFeel(&smallLNF);
    mMetSyncButton->setClickingTogglesState(true);
    //mMetSyncButton->addListener(this);
    mMetSyncButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.6, 1.0, 0.6, 0.7f));
    mMetSyncButton->setColour(TextButton::textColourOnId, Colours::darkblue);
    mMetSyncButton->setTooltip(TRANS("Synchronize metronome tempo with plugin host"));

    mMetSyncFileButton = std::make_unique<TextButton>("metsync");
    mMetSyncFileButton->setButtonText(TRANS("Sync with File"));
    mMetSyncFileButton->setLookAndFeel(&smallLNF);
    mMetSyncFileButton->setClickingTogglesState(true);
    //mMetSyncButton->addListener(this);
    mMetSyncFileButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.6, 1.0, 0.6, 0.7f));
    mMetSyncFileButton->setColour(TextButton::textColourOnId, Colours::darkblue);
    mMetSyncFileButton->setTooltip(TRANS("Synchronize metronome start with file playback"));

    
    mDrySlider     = std::make_unique<Slider>(Slider::LinearHorizontal,  Slider::TextBoxAbove);
    mDrySlider->setName("dry");
    mDrySlider->setTitle(TRANS("Monitor"));
    mDrySlider->setSliderSnapsToMousePosition(processor.getSlidersSnapToMousePosition());
    mDrySlider->setScrollWheelEnabled(false);

    mOutGainSlider     = std::make_unique<Slider>(Slider::LinearHorizontal,  Slider::TextBoxRight);
    mOutGainSlider->setName("wet");
    mOutGainSlider->setTitle(TRANS("Out Level"));
    mOutGainSlider->setSliderSnapsToMousePosition(processor.getSlidersSnapToMousePosition());
    mOutGainSlider->setScrollWheelEnabled(false);

    configLevelSlider(mInGainSlider.get());
    configLevelSlider(mDrySlider.get());
    configLevelSlider(mOutGainSlider.get());

    mOutGainSlider->setTextBoxIsEditable(true);
    mDrySlider->setTextBoxIsEditable(true);
    //mInGainSlider->setTextBoxIsEditable(true);

    mDrySlider->setWantsKeyboardFocus(true);
    mOutGainSlider->setWantsKeyboardFocus(true);



    mInGainLabel = std::make_unique<Label>(SonobusAudioProcessor::paramDry, TRANS("In Level"));
    configLabel(mInGainLabel.get(), false);
    mInGainLabel->setJustificationType(Justification::topLeft);
    mInGainLabel->setTooltip(TRANS("This reduces or boosts the level of your own audio input, and it will affect the level of your audio being sent to others and your own monitoring"));
    mInGainLabel->setInterceptsMouseClicks(true, false);
    mInGainLabel->setAccessible(false);

    mDryLabel = std::make_unique<Label>(SonobusAudioProcessor::paramDry, TRANS("Monitor"));
    configLabel(mDryLabel.get(), false);
    mDryLabel->setJustificationType(Justification::topLeft);
    mDryLabel->setTooltip(TRANS("This adjusts the level of the monitoring of your input, that only you hear"));
    mDryLabel->setInterceptsMouseClicks(true, false);
    mDryLabel->setAccessible(false);

    mOutGainLabel = std::make_unique<Label>("outgain", TRANS("Out Level"));
    configLabel(mOutGainLabel.get(), false);
    mOutGainLabel->setJustificationType(Justification::topLeft);
    mOutGainLabel->setTooltip(TRANS("This is the main volume control which affects everything you hear"));
    mOutGainLabel->setInterceptsMouseClicks(true, false);
    mOutGainLabel->setAccessible(false);

    
    int largeEditorFontsize = 16;
    int smallerEditorFontsize = 14;

#if JUCE_IOS || JUCE_ANDROID
    largeEditorFontsize = 18;
    smallerEditorFontsize = 16;
#endif
    
    mInGainAttachment     = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramInGain, *mInGainSlider);
    mDryAttachment     = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramDry, *mDrySlider);
    mWetAttachment     = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramWet, *mOutGainSlider);
    mMainSendMuteAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainSendMute, *mMainMuteButton);
    mMainRecvMuteAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainRecvMute, *mMainRecvMuteButton);

    mMetEnableAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMetEnabled, *mMetEnableButton);
    mMetLevelAttachment     = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMetGain, *mMetLevelSlider);
    mMetTempoAttachment     = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMetTempo, *mMetTempoSlider);
    mMetSendAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramSendMetAudio, *mMetSendButton);
    mMetSyncAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramSyncMetToHost, *mMetSyncButton);
    mMetSyncFileAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramSyncMetToFilePlayback, *mMetSyncFileButton);

    
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramMainSendMute, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramMetEnabled, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramMainRecvMute, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramSendMetAudio, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramSendFileAudio, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramSendSoundboardAudio, this);
    //processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramHearLatencyTest, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramMetIsRecorded, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramMainReverbModel, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramMainReverbEnabled, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramSendChannels, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramInMonitorMonoPan, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramInMonitorPan1, this);
    processor.getValueTreeState().addParameterListener (SonobusAudioProcessor::paramInMonitorPan2, this);


    mConnectButton = std::make_unique<SonoTextButton>("directconnect");
    mConnectButton->setButtonText(TRANS("Connect..."));
    mConnectButton->addListener(this);
    mConnectButton->setColour(TextButton::buttonColourId, Colour::fromFloatRGBA(0.1, 0.4, 0.6, 0.6));
    mConnectButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.18, 0.76, 0.70, 0.6));   // Icon teal
    mConnectButton->setColour(SonoTextButton::outlineColourId, Colour::fromFloatRGBA(0.5, 0.5, 0.5, 0.4));
    mConnectButton->setTextJustification(Justification::centred);


    mAltConnectButton = std::make_unique<SonoDrawableButton>("altconn", DrawableButton::ButtonStyle::ImageOnButtonBackground);
    std::unique_ptr<Drawable> dotsimg(Drawable::createFromImageData(BinaryData::network_svg, BinaryData::network_svgSize));
    mAltConnectButton->setImages(dotsimg.get(), nullptr, nullptr, nullptr, nullptr);
    mAltConnectButton->addListener(this);
    //mAltConnectButton->setColour(TextButton::buttonOnColourId, Colours::transparentBlack);
    //mAltConnectButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mAltConnectButton->setTooltip(TRANS("Show the connections page, while staying connected to current stage"));
    mAltConnectButton->setTitle(TRANS("Connect to Other"));

    mStagesButton = std::make_unique<SonoTextButton>("stages");
    mStagesButton->setButtonText(TRANS("Stages"));
    mStagesButton->addListener(this);
    mStagesButton->setColour(TextButton::buttonColourId, Colour::fromFloatRGBA(0.1, 0.4, 0.6, 0.6));
    mStagesButton->setColour(SonoTextButton::outlineColourId, Colour::fromFloatRGBA(0.5, 0.5, 0.5, 0.4));
    mStagesButton->setTextJustification(Justification::centred);
    mStagesButton->setTooltip(TRANS("See the other stages and who is playing, while you stay on this one"));
    mStagesButton->setTitle(TRANS("Stages"));


    mVideoButton = std::make_unique<SonoDrawableButton>("vid", DrawableButton::ButtonStyle::ImageOnButtonBackground);
    std::unique_ptr<Drawable> vidimg(Drawable::createFromImageData(BinaryData::videocamoutline_svg, BinaryData::videocamoutline_svgSize));
    mVideoButton->setImages(vidimg.get(), nullptr, nullptr, nullptr, nullptr);
    mVideoButton->addListener(this);
    mVideoButton->setTooltip(TRANS("Show the VDO.Ninja video chat link options"));
    mVideoButton->setTitle(TRANS("VDO.Ninja Link"));
    mVideoButton->onClick = [this] {
        showVDONinjaView(true);
    };

    mMainStatusLabel = std::make_unique<Label>("servstat", "");
    mMainStatusLabel->setJustificationType(Justification::centredRight);
    mMainStatusLabel->setFont(13);
    mMainStatusLabel->setColour(Label::textColourId, Colour(0x66ffffff));

    mTopologyModeLabel = std::make_unique<Label>("topomode", "P2P");
    mTopologyModeLabel->setJustificationType(Justification::centredRight);
    mTopologyModeLabel->setFont(12);
    mTopologyModeLabel->setColour(Label::textColourId, Colour(0xaa8ec5ff));
    mTopologyModeLabel->setInterceptsMouseClicks(true, false);
    mTopologyModeLabel->setTooltip(TRANS("SonoBus RP runs in hub mode: every player connects to the hub."));

    mConnectionTimeLabel = std::make_unique<Label>("conntime", "");
    mConnectionTimeLabel->setJustificationType(Justification::centredBottom);
    mConnectionTimeLabel->setFont(16);   // Larger, brighter connected/last-session time counter
    mConnectionTimeLabel->setColour(Label::textColourId, Colour(0xaaffffff));
    mConnectionTimeLabel->setEnabled(false);

    




    mPatchbayButton = std::make_unique<TextButton>("patch");
    mPatchbayButton->setButtonText(TRANS("Patchbay"));
    mPatchbayButton->addListener(this);

    mSetupAudioButton = std::make_unique<SonoTextButton>("directconnect");
    mSetupAudioButton->setButtonText(TRANS("Setup Audio"));
    mSetupAudioButton->addListener(this);
    mSetupAudioButton->setTextJustification(Justification::centred);

    
    auto flags = foleys::LevelMeter::Minimal; //|foleys::LevelMeter::MaxNumber;
    
    inputMeter = std::make_unique<SbChannelTipMeter>(flags);   // Hover names the bar under the mouse
    inputMeter->setLookAndFeel(&inMeterLnf);
    inputMeter->setUseBackgroundImage(true); // Cached static layers
    inputMeter->setRefreshRateHz(8);
    inputMeter->bindSource (&processor.getSendMeterSource());
    inputMeter->nameForChannel = [this](int ch, int n) { return inputMeterChannelName(ch, n); };
    inputMeter->addMouseListener(this, false);

    outputMeter = std::make_unique<SbChannelTipMeter>(flags);   // Hover names the bar under the mouse
    outputMeter->setLookAndFeel(&outMeterLnf);
    outputMeter->setUseBackgroundImage(true); // Cached static layers
    outputMeter->setRefreshRateHz(8);
    outputMeter->bindSource (&processor.getOutputMeterSource());
    outputMeter->nameForChannel = [this](int ch, int n) { return outputMeterChannelName(ch, n); };
    outputMeter->addMouseListener(this, false);

    
    mSettingsButton = std::make_unique<SonoDrawableButton>("settings",  DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> setimg(Drawable::createFromImageData(BinaryData::settings_icon_svg, BinaryData::settings_icon_svgSize));
    mSettingsButton->setImages(setimg.get());
    mSettingsButton->setTitle(TRANS("Settings"));
    mSettingsButton->addListener(this);
    mSettingsButton->setAlpha(0.7);
    mSettingsButton->addMouseListener(this, false);

    mMainLinkButton = std::make_unique<SonoDrawableButton>("link",  DrawableButton::ButtonStyle::ImageOnButtonBackground);
    mMainLinkButton->setTitle(TRANS("Stage Action Menu"));
    mMainLinkButton->addListener(this);
    mMainLinkButton->setTooltip(TRANS("Press for stage action menu"));

    mMainLinkArrow = Drawable::createFromImageData(BinaryData::triangle_disclosure_svg, BinaryData::triangle_disclosure_svgSize);
    mMainLinkArrow->setInterceptsMouseClicks(false, false);
    mMainLinkArrow->setAlpha(0.7f);


    mPeerContainer = std::make_unique<PeersContainerView>(processor);
    mPeerContainer->addListener(this);
    mPeerContainer->setFocusContainerType(FocusContainerType::focusContainer);


    mTopLevelContainer = std::make_unique<Component>();


    mMainContainer = std::make_unique<Component>();

    mMainViewport = std::make_unique<Viewport>();
    mMainViewport->setTitle(TRANS("Players"));
    mMainViewport->setWantsKeyboardFocus(false);   // Tab goes straight to the controls inside, not to an empty stop
    mMainViewport->setViewedComponent(mMainContainer.get(), false);

    mMainContainer->addAndMakeVisible(mPeerContainer.get());

    mInputChannelsContainer = std::make_unique<ChannelGroupsView>(processor, false);
    mMainContainer->addChildComponent(mInputChannelsContainer.get());
    mInputChannelsContainer->addListener(this);

    //mInputChannelsViewport = std::make_unique<Viewport>();
    //mInputChannelsViewport->setViewedComponent(mInputChannelsContainer.get(), false);
    //mMainContainer->addChildComponent(mInputChannelsViewport.get());

    mChatView = std::make_unique<ChatView>(processor, currConnectionInfo);
    mChatView->setVisible(false);
    mChatView->addComponentListener(this);
#if !(JUCE_IOS || JUCE_ANDROID)
    // The standalone app opens with the chat closed; joining a stage opens it. A plugin keeps its remembered state.
    if (JUCEApplicationBase::isStandaloneApp()) processor.setLastChatShown(false);
#endif

    mChatButton = std::make_unique<SonoDrawableButton>("chat", DrawableButton::ButtonStyle::ImageOnButtonBackground);
    mChatButton->setTitle(TRANS("Chat"));
    std::unique_ptr<Drawable> chatdotsimg(Drawable::createFromImageData(BinaryData::chat_dots_svg, BinaryData::chat_dots_svgSize));
    std::unique_ptr<Drawable> chatimg(Drawable::createFromImageData(BinaryData::chat_svg, BinaryData::chat_svgSize));
    mChatButton->setImages(chatimg.get(), nullptr, nullptr, nullptr, chatdotsimg.get());
    mChatButton->onClick = [this]() {
        bool newshown = !mChatView->isVisible();
        // hide soundboard if shown, if the window is already small
        if (newshown && mSoundboardView->isVisible() && getWidth() < 800) {
            this->showSoundboardPanel(false, false);
        }
        this->showChatPanel(newshown);
        resized();
    };
    //mChatButton->setClickingTogglesState(true);
    //mChatButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    //mChatButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    //mChatButton->setColour(SonoTextButton::outlineColourId, Colours::transparentBlack);
    mChatButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    //mChatButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mChatButton->setTooltip(TRANS("Show/Hide Chat"));



    mChatSizeConstrainer = std::make_unique<ComponentBoundsConstrainer>();
    mChatSizeConstrainer->setSizeLimits(180, 100, 1200, 10000);
    mChatEdgeResizer = std::make_unique<ResizableEdgeComponent>(mChatView.get(), mChatSizeConstrainer.get(), ResizableEdgeComponent::leftEdge);


    File supportDir = processor.getSupportDir();

    // Soundboard
    mSoundboardView = std::make_unique<SoundboardView>(processor, processor.getSoundboardProcessor(), supportDir);
    mSoundboardView->setVisible(false);
    mSoundboardView->addComponentListener(this);
    mSoundboardView->onOpenSample = [this](const SoundSample& sample) {
        if (!sample.getFileURL().isEmpty()) {
            URL audiourl = sample.getFileURL();
            loadAudioFromURL(audiourl);
            updateLayout();
            resized();
        }
    };

    mSoundboardButton = std::make_unique<SonoDrawableButton>("soundboard", DrawableButton::ButtonStyle::ImageOnButtonBackground);
    mSoundboardButton->setTitle(TRANS("Soundboard"));
    std::unique_ptr<Drawable> soundboardimg(Drawable::createFromImageData(BinaryData::soundboard_svg, BinaryData::soundboard_svgSize));
    mSoundboardButton->setImages(soundboardimg.get());
    mSoundboardButton->onClick = [this]() {
        bool newshown = !mSoundboardView->isVisible();
        // hide chat if shown, if the window is already small
        if (newshown && mChatView->isVisible() && getWidth() < 800) {
            this->showChatPanel(false, false);
        }
        this->showSoundboardPanel(newshown);
        resized();
    };
    mSoundboardButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.2, 0.2, 0.7));
    mSoundboardButton->setTooltip(TRANS("Show/Hide Soundboard"));

    mSoundboardSizeConstrainer = std::make_unique<ComponentBoundsConstrainer>();
    mSoundboardSizeConstrainer->setSizeLimits(180, 100, 1200, 10000);
    mSoundboardEdgeResizer = std::make_unique<ResizableEdgeComponent>(mSoundboardView.get(), mSoundboardSizeConstrainer.get(), ResizableEdgeComponent::leftEdge);


    mConnectView = std::make_unique<ConnectView>(processor, currConnectionInfo);
    mConnectView->setWantsKeyboardFocus(true);
    mConnectView->updateServerFieldsFromConnectionInfo();
    mConnectView->addComponentListener(this);
    mConnectView->onInstrumentChanged = [this] { refreshMainInstrument(); };
    mConnectView->onStageNameChanged = [this] {
        currConnectionInfo.userName = processor.getShownUsername();
        mMainUserLabel->setText(currConnectionInfo.userName, dontSendNotification);
        fitTopBandToText();
    };
    mConnectView->onStageNameRefused = [this] (const String & why) {
        showPopTip(why, 4000, mMainUserLabel.get(), 260);
    };

    // effects
    
    mEffectsButton = std::make_unique<TextButton>("mainfx");
    mEffectsButton->setButtonText(TRANS("FX"));
    mEffectsButton->setTitle(TRANS("Main Effects"));
    mEffectsButton->setLookAndFeel(&smallLNF);
    mEffectsButton->addListener(this);
    mEffectsButton->setColour(TextButton::buttonOnColourId, Colour::fromFloatRGBA(0.2, 0.5, 0.7, 0.5));

    std::unique_ptr<Drawable> backimg(Drawable::createFromImageData(BinaryData::reset_buffer_icon_svg, BinaryData::reset_buffer_icon_svgSize));

    mSendChannelsChoice = std::make_unique<SonoChoiceButton>();
    mSendChannelsChoice->setTitle(TRANS("Send Channels"));
    mSendChannelsChoice->addChoiceListener(this);
    mSendChannelsChoice->addItem(TRANS("Send Mono"), 1);
    mSendChannelsChoice->addItem(TRANS("Send Stereo"), 2);
    mSendChannelsChoice->addItem(TRANS("Send Multichannel"), 0);
    mSendChannelsChoice->setLookAndFeel(&smallLNF);

    mSendChannelsChoice->setTooltip(TRANS("This controls how many channels of audio you send out to other connected users. Mono and Stereo send 1 or 2 channels respectively mixed from all of your inputs that you set up in the Input Mixer. If you choose Send Multichannel, it will send all of the inputs you specify in the Input Mixer separately to everyone connected, where they can mix all the channels themselves."));


    mSendChannelsLabel = std::make_unique<Label>("sendch", TRANS("# Send Channels"));
    configLabel(mSendChannelsLabel.get(), true);
    mSendChannelsLabel->setJustificationType(Justification::centred);


    
    mReverbHeaderBg = std::make_unique<DrawableRectangle>();
    mReverbHeaderBg->setCornerSize(Point<float>(6,6));
    mReverbHeaderBg->setFill (Colour::fromFloatRGBA(0.07, 0.07, 0.07, 1.0));
    mReverbHeaderBg->setStrokeFill (Colour::fromFloatRGBA(0.5, 0.5, 0.5, 0.25));
    mReverbHeaderBg->setStrokeThickness(0.5);

    
    mReverbLevelLabel = std::make_unique<Label>(SonobusAudioProcessor::paramMainReverbLevel, TRANS("Level"));
    configLabel(mReverbLevelLabel.get(), false);
    mReverbLevelLabel->setJustificationType(Justification::centred);
    mReverbLevelLabel->setAccessible(false);

    mReverbSizeLabel = std::make_unique<Label>(SonobusAudioProcessor::paramMainReverbSize, TRANS("Size"));
    configLabel(mReverbSizeLabel.get(), false);
    mReverbSizeLabel->setJustificationType(Justification::centred);
    mReverbSizeLabel->setAccessible(false);

    mReverbDampingLabel = std::make_unique<Label>(SonobusAudioProcessor::paramMainReverbDamping, TRANS("Damping"));
    configLabel(mReverbDampingLabel.get(), false);
    mReverbDampingLabel->setJustificationType(Justification::centred);
    mReverbDampingLabel->setAccessible(false);

    mReverbPreDelayLabel = std::make_unique<Label>(SonobusAudioProcessor::paramMainReverbDamping, TRANS("Pre-Delay"));
    configLabel(mReverbPreDelayLabel.get(), false);
    mReverbPreDelayLabel->setJustificationType(Justification::centred);
    mReverbPreDelayLabel->setAccessible(false);


    mReverbTitleLabel = std::make_unique<Label>("revtitle", TRANS("Reverb"));
    mReverbTitleLabel->setJustificationType(Justification::centredLeft);
    mReverbTitleLabel->setInterceptsMouseClicks(true, false);
    mReverbTitleLabel->addMouseListener(this, false);
    mReverbTitleLabel->setAccessible(false);

    mReverbEnabledButton = std::make_unique<SonoDrawableButton>("reven", DrawableButton::ButtonStyle::ImageFitted);
    std::unique_ptr<Drawable> powerimg(Drawable::createFromImageData(BinaryData::power_svg, BinaryData::power_svgSize));
    std::unique_ptr<Drawable> powerselimg(Drawable::createFromImageData(BinaryData::power_sel_svg, BinaryData::power_sel_svgSize));
    mReverbEnabledButton->setImages(powerimg.get(), nullptr, nullptr, nullptr, powerselimg.get());
    mReverbEnabledButton->setClickingTogglesState(true);
    mReverbEnabledButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
    mReverbEnabledButton->setColour(TextButton::buttonOnColourId, Colours::transparentBlack);
    mReverbEnabledButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
    mReverbEnabledButton->setColour(DrawableButton::backgroundOnColourId, Colours::transparentBlack);    
    mReverbEnabledButton->addListener(this);
    mReverbEnabledButton->setTitle(TRANS("Reverb Enabled"));
    mReverbEnableAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainReverbEnabled, *mReverbEnabledButton);


    mReverbModelChoice = std::make_unique<SonoChoiceButton>();
    mReverbModelChoice->setTitle(TRANS("Reverb Style"));
    mReverbModelChoice->setColour(SonoTextButton::outlineColourId, Colour::fromFloatRGBA(0.6, 0.6, 0.6, 0.4));
    mReverbModelChoice->addChoiceListener(this);
    mReverbModelChoice->addItem(TRANS("Freeverb"), SonobusAudioProcessor::ReverbModelFreeverb);
    mReverbModelChoice->addItem(TRANS("MVerb"), SonobusAudioProcessor::ReverbModelMVerb);
    mReverbModelChoice->addItem(TRANS("Zita"), SonobusAudioProcessor::ReverbModelZita);

    
    mReverbSizeSlider     = std::make_unique<Slider>(Slider::RotaryHorizontalVerticalDrag,  Slider::NoTextBox);
    mReverbSizeSlider->setName("revsize");
    mReverbSizeSlider->setTitle(TRANS("Size"));
    mReverbSizeSlider->setSliderSnapsToMousePosition(false);
    mReverbSizeSlider->setScrollWheelEnabled(false);
    configKnobSlider(mReverbSizeSlider.get());
    mReverbSizeSlider->setTextBoxStyle(Slider::TextBoxAbove, true, 80, 18);
    mReverbSizeSlider->setTextBoxIsEditable(true);
    mReverbSizeSlider->setWantsKeyboardFocus(true);

    mReverbSizeAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainReverbSize, *mReverbSizeSlider);

    mReverbLevelSlider     = std::make_unique<Slider>(Slider::RotaryHorizontalVerticalDrag,  Slider::NoTextBox);
    mReverbLevelSlider->setName("revlevel");
    mReverbLevelSlider->setTitle(TRANS("Level"));
    mReverbLevelSlider->setSliderSnapsToMousePosition(false);
    mReverbLevelSlider->setScrollWheelEnabled(false);
    configKnobSlider(mReverbLevelSlider.get());
    mReverbLevelSlider->setTextBoxStyle(Slider::TextBoxAbove, true, 80, 18);
    mReverbLevelSlider->setTextBoxIsEditable(true);
    mReverbLevelSlider->setWantsKeyboardFocus(true);

    mReverbLevelAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainReverbLevel, *mReverbLevelSlider);

    mReverbDampingSlider     = std::make_unique<Slider>(Slider::RotaryHorizontalVerticalDrag,  Slider::NoTextBox);
    mReverbDampingSlider->setName("revdamp");
    mReverbDampingSlider->setTitle(TRANS("Damping"));
    mReverbDampingSlider->setSliderSnapsToMousePosition(false);
    mReverbDampingSlider->setScrollWheelEnabled(false);
    configKnobSlider(mReverbDampingSlider.get());
    mReverbDampingSlider->setTextBoxStyle(Slider::TextBoxAbove, true, 80, 18);
    mReverbDampingSlider->setTextBoxIsEditable(true);
    mReverbDampingSlider->setWantsKeyboardFocus(true);

    mReverbDampingAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainReverbDamping, *mReverbDampingSlider);

    mReverbPreDelaySlider     = std::make_unique<Slider>(Slider::RotaryHorizontalVerticalDrag,  Slider::NoTextBox);
    mReverbPreDelaySlider->setName("revpredel");
    mReverbPreDelaySlider->setTitle(TRANS("Pre-Delay"));
    mReverbPreDelaySlider->setSliderSnapsToMousePosition(false);
    mReverbPreDelaySlider->setScrollWheelEnabled(false);
    configKnobSlider(mReverbPreDelaySlider.get());
    mReverbPreDelaySlider->setTextBoxStyle(Slider::TextBoxAbove, true, 80, 18);
    mReverbPreDelaySlider->setTextBoxIsEditable(true);
    mReverbPreDelaySlider->setWantsKeyboardFocus(true);

    mReverbPreDelayAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramMainReverbPreDelay, *mReverbPreDelaySlider);

    
    mIAAHostButton = std::make_unique<SonoDrawableButton>("iaa", DrawableButton::ButtonStyle::ImageFitted);
    mIAAHostButton->setTitle(TRANS("Host app"));
    mIAAHostButton->addListener(this);

    
    mPeerRecImage = Drawable::createFromImageData(BinaryData::rectape_svg, BinaryData::rectape_svgSize);
    mPeerRecImage->setInterceptsMouseClicks(false, false);

    {
        mRecordingButton = std::make_unique<SonoDrawableButton>("record", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> recimg(Drawable::createFromImageData(BinaryData::record_svg, BinaryData::record_svgSize));
        std::unique_ptr<Drawable> recselimg(Drawable::createFromImageData(BinaryData::record_active_alt_svg, BinaryData::record_active_alt_svgSize));
        mRecordingButton->setImages(recimg.get(), nullptr, nullptr, nullptr, recselimg.get());
        mRecordingButton->addListener(this);
        mRecordingButton->setColour(DrawableButton::backgroundOnColourId, Colours::transparentBlack);
        mRecordingButton->setTooltip(TRANS("Start/Stop recording audio to file"));
        mRecordingButton->setTitle(TRANS("Record"));
        mRecordingButton->setClickingTogglesState(true);

        mFileRecordingLabel = std::make_unique<Label>("rectime", "");
        mFileRecordingLabel->setJustificationType(Justification::centredBottom);
        mFileRecordingLabel->setFont(12);
        mFileRecordingLabel->setColour(Label::textColourId, Colour(0x88ffbbbb));
        mFileRecordingLabel->setAccessible(false);

        mFileBrowseButton = std::make_unique<SonoDrawableButton>("browse", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> folderimg(Drawable::createFromImageData(BinaryData::folder_icon_svg, BinaryData::folder_icon_svgSize));
        mFileBrowseButton->setImages(folderimg.get());
        mFileBrowseButton->addListener(this);
        mFileBrowseButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
        mFileBrowseButton->setTooltip(TRANS("Load audio file for playback"));
        mFileBrowseButton->setTitle(TRANS("Load File"));

        mPlayButton = std::make_unique<SonoDrawableButton>("play", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> playimg(Drawable::createFromImageData(BinaryData::play_icon_svg, BinaryData::play_icon_svgSize));
        std::unique_ptr<Drawable> pauseimg(Drawable::createFromImageData(BinaryData::pause_icon_svg, BinaryData::pause_icon_svgSize));
        mPlayButton->setImages(playimg.get(), nullptr, nullptr, nullptr, pauseimg.get());
        mPlayButton->setClickingTogglesState(true);
        mPlayButton->addListener(this);
        mPlayButton->setColour(DrawableButton::backgroundOnColourId, Colours::transparentBlack);
        mPlayButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
        mPlayButton->setTitle(TRANS("Play"));

        mSkipBackButton = std::make_unique<SonoDrawableButton>("skipb", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> skipbimg(Drawable::createFromImageData(BinaryData::skipback_icon_svg, BinaryData::skipback_icon_svgSize));
        mSkipBackButton->setImages(skipbimg.get(), nullptr, nullptr, nullptr, nullptr);
        mSkipBackButton->addListener(this);
        mSkipBackButton->setColour(DrawableButton::backgroundOnColourId, Colours::transparentBlack);
        mSkipBackButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
        auto retstartstr = TRANS("Return to start of file");
        mSkipBackButton->setTooltip(retstartstr);
        mSkipBackButton->setTitle(retstartstr);

        mLoopButton = std::make_unique<SonoDrawableButton>("loop", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> loopimg(Drawable::createFromImageData(BinaryData::loop_icon_svg, BinaryData::loop_icon_svgSize));
        mLoopButton->setImages(loopimg.get(), nullptr, nullptr, nullptr, nullptr);
        mLoopButton->setClickingTogglesState(true);
        mLoopButton->addListener(this);
        mLoopButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.18, 0.76, 0.70, 0.5));
        mLoopButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
        mLoopButton->setTooltip(TRANS("Toggle loop range"));
        mLoopButton->setTitle(TRANS("Loop Toggle"));

        mDismissTransportButton = std::make_unique<SonoDrawableButton>("x", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> ximg(Drawable::createFromImageData(BinaryData::x_icon_svg, BinaryData::x_icon_svgSize));
        mDismissTransportButton->setImages(ximg.get());
        mDismissTransportButton->addListener(this);
        mDismissTransportButton->setColour(DrawableButton::backgroundColourId, Colours::transparentBlack);
        mDismissTransportButton->setTitle(TRANS("Dismiss File Playback"));

        mWaveformThumbnail.reset (new WaveformTransportComponent (processor.getFormatManager(), processor.getTransportSource(), commandManager));
        mWaveformThumbnail->addChangeListener (this);
        mWaveformThumbnail->setFollowsTransport(false);
        
        mPlaybackSlider     = std::make_unique<Slider>(Slider::RotaryHorizontalVerticalDrag,  Slider::TextBoxRight);
        mPlaybackSlider->setRange(0.0, 2.0, 0.0);
        mPlaybackSlider->setSkewFactor(0.5);
        mPlaybackSlider->setName("plevel");
        mPlaybackSlider->setTitle(TRANS("Playback Level"));
        mPlaybackSlider->setSliderSnapsToMousePosition(false);
        mPlaybackSlider->setDoubleClickReturnValue(true, 1.0);
        mPlaybackSlider->setTextBoxIsEditable(false);
        mPlaybackSlider->setScrollWheelEnabled(false);
        configKnobSlider(mPlaybackSlider.get());
        mPlaybackSlider->setMouseDragSensitivity(80);
        mPlaybackSlider->setTextBoxStyle(Slider::NoTextBox, true, 60, 14);
        mPlaybackSlider->setPopupDisplayEnabled(true, true, this);
        mPlaybackSlider->valueFromTextFunction = [](const String& s) -> float { return Decibels::decibelsToGain(s.getFloatValue()); };
        mPlaybackSlider->textFromValueFunction = [](float v) -> String { return Decibels::toString(Decibels::gainToDecibels(v), 1); };
        mPlaybackSlider->onValueChange = [this] { processor.setFilePlaybackGain(mPlaybackSlider->getValue()); };
        mPlaybackSlider->setWantsKeyboardFocus(true);

        mFileSendAudioButton = std::make_unique<SonoDrawableButton>("sendmute", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> filesendimg(Drawable::createFromImageData(BinaryData::send_group_small_svg, BinaryData::send_group_small_svgSize));
        mFileSendAudioButton->setImages(filesendimg.get(), nullptr, nullptr, nullptr, nullptr);
        mFileSendAudioButton->addListener(this);
        mFileSendAudioButton->setClickingTogglesState(true);
        mFileSendAudioButton->setColour(DrawableButton::backgroundOnColourId, Colour::fromFloatRGBA(0.2, 0.5, 0.7, 0.65));
        mFileSendAudioButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
        auto sendallstr = TRANS("Send File Playback to All");
        mFileSendAudioButton->setTooltip(sendallstr);
        mFileSendAudioButton->setTitle(sendallstr);

        mFileSendAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (p.getValueTreeState(), SonobusAudioProcessor::paramSendFileAudio, *mFileSendAudioButton);

        mFileMenuButton = std::make_unique<SonoDrawableButton>("filemen", DrawableButton::ButtonStyle::ImageFitted);
        std::unique_ptr<Drawable> fmenuimg(Drawable::createFromImageData(BinaryData::dots_svg, BinaryData::dots_svgSize));
        mFileMenuButton->setImages(fmenuimg.get(), nullptr, nullptr, nullptr, nullptr);
        mFileMenuButton->addListener(this);
        mFileMenuButton->setColour(TextButton::buttonOnColourId, Colours::transparentBlack);
        mFileMenuButton->setColour(TextButton::buttonColourId, Colours::transparentBlack);
        auto filemenstr = TRANS("Additional file commands");
        mFileMenuButton->setTooltip(filemenstr);
        mFileMenuButton->setTitle(filemenstr);


    }

    // Buffer the top-level static widgets (labels, buttons, sliders) to images. inputMeter/outputMeter repaint at 8
    // Hz and JUCE coalesces their dirty rects with whatever else is pending, so every unbuffered neighbour in the
    // region would re-rasterise its text and paths each tick. The cache is invalidated by the widget's own repaint()
    // (setText / setColour / setValue / toggle / enable / alpha), so no widget can show stale state. Not buffered:
    // the meters, the containers (buffering a parent freezes its child meters), mWaveformThumbnail (animated
    // transport), ImageComponents/Drawables, and the child views (PeersContainerView etc.).
    for (Component* c : std::initializer_list<Component*>{
            // labels
            mTitleLabel.get(), mMainGroupLabel.get(),
            mMainPeerLabel.get(), mMainMessageLabel.get(),
            mMetLevelSliderLabel.get(), mMetTempoSliderLabel.get(),
            mInGainLabel.get(), mDryLabel.get(), mOutGainLabel.get(),
            mMainStatusLabel.get(), mTopologyModeLabel.get(), mConnectionTimeLabel.get(),
            mSendChannelsLabel.get(), mReverbLevelLabel.get(), mReverbSizeLabel.get(),
            mReverbDampingLabel.get(), mReverbPreDelayLabel.get(), mReverbTitleLabel.get(),
            mFileRecordingLabel.get(), mSendMutedLabel.get(),
            // buttons
            mPeerLayoutFullButton.get(), mPeerLayoutMinimalButton.get(),
            mInMixerButton.get(), mInMuteButton.get(), mInSoloButton.get(), mMonDelayButton.get(),
            mMainMuteButton.get(), mMainRecvMuteButton.get(), mMainPushToTalkButton.get(),
            mMetEnableButton.get(), mMetConfigButton.get(), mMetSendButton.get(),
            mMetSyncButton.get(), mMetSyncFileButton.get(),
            mConnectButton.get(), mAltConnectButton.get(), mStagesButton.get(), mVideoButton.get(),
            mPatchbayButton.get(), mSetupAudioButton.get(), mSettingsButton.get(),
            mMainLinkButton.get(), mChatButton.get(), mSoundboardButton.get(),
            mEffectsButton.get(), mSendChannelsChoice.get(),
            mReverbEnabledButton.get(), mReverbModelChoice.get(), mIAAHostButton.get(),
            mRecordingButton.get(), mFileBrowseButton.get(), mPlayButton.get(),
            mSkipBackButton.get(), mLoopButton.get(), mDismissTransportButton.get(),
            mFileSendAudioButton.get(), mFileMenuButton.get(),
            // sliders
            mInGainSlider.get(), mMetTempoSlider.get(), mMetLevelSlider.get(),
            mDrySlider.get(), mOutGainSlider.get(),
            mReverbSizeSlider.get(), mReverbLevelSlider.get(),
            mReverbDampingSlider.get(), mReverbPreDelaySlider.get(),
            mPlaybackSlider.get() }) {
        if (c) c->setBufferedToImage(true);
    }

#if JUCE_IOS || JUCE_ANDROID
    mMainViewport->setScrollOnDragEnabled(true);
    //mInputChannelsViewport->setScrollOnDragEnabled(true);
#endif
    


    
    mTopLevelContainer->addAndMakeVisible(mMainViewport.get());
    mTopLevelContainer->addAndMakeVisible(mTitleLabel.get());
    //addAndMakeVisible(mTitleImage.get());

    mTopLevelContainer->addAndMakeVisible(mMainLinkButton.get());
    mTopLevelContainer->addChildComponent(mMainLinkArrow.get());
    mTopLevelContainer->addAndMakeVisible(mMainGroupLabel.get());
    mTopLevelContainer->addAndMakeVisible(mMainPeerLabel.get());
    mTopLevelContainer->addAndMakeVisible(mMainMessageLabel.get());
    mTopLevelContainer->addAndMakeVisible(mMainUserLabel.get());
    mTopLevelContainer->addAndMakeVisible(mMainInstrumentCombo.get());
    mTopLevelContainer->addAndMakeVisible(mMainPersonImage.get());
    mTopLevelContainer->addAndMakeVisible(mMainGroupImage.get());
    mTopLevelContainer->addChildComponent(mPeerRecImage.get());
    mTopLevelContainer->addAndMakeVisible(mPeerLayoutFullButton.get());
    mTopLevelContainer->addAndMakeVisible(mPeerLayoutMinimalButton.get());


    mTopLevelContainer->addAndMakeVisible(mDrySlider.get());
    mTopLevelContainer->addAndMakeVisible(mOutGainSlider.get());
    //mTopLevelContainer->addAndMakeVisible(mInGainSlider.get());
    mTopLevelContainer->addAndMakeVisible(mMainMuteButton.get());
    mTopLevelContainer->addAndMakeVisible(mMainRecvMuteButton.get());
    mTopLevelContainer->addAndMakeVisible(mMainPushToTalkButton.get());
    mTopLevelContainer->addAndMakeVisible(mInMuteButton.get());
    mTopLevelContainer->addAndMakeVisible(mInSoloButton.get());
    //addAndMakeVisible(mMonDelayButton.get());

    mTopLevelContainer->addAndMakeVisible(mPatchbayButton.get());
    mTopLevelContainer->addAndMakeVisible (mSettingsButton.get());
    mTopLevelContainer->addAndMakeVisible(mConnectButton.get());
    mTopLevelContainer->addChildComponent(mAltConnectButton.get());
    mTopLevelContainer->addChildComponent(mStagesButton.get());
    mTopLevelContainer->addChildComponent(mVideoButton.get());
    mTopLevelContainer->addAndMakeVisible(mMainStatusLabel.get());
    mTopLevelContainer->addAndMakeVisible(mTopologyModeLabel.get());
    mTopLevelContainer->addAndMakeVisible(mConnectionTimeLabel.get());

    mTopLevelContainer->addChildComponent(mSetupAudioButton.get());

    
    mTopLevelContainer->addAndMakeVisible(mMetButtonBg.get());
    mTopLevelContainer->addAndMakeVisible(mFileAreaBg.get());
    mTopLevelContainer->addAndMakeVisible(mMetEnableButton.get());
    mTopLevelContainer->addAndMakeVisible(mMetConfigButton.get());
    mTopLevelContainer->addAndMakeVisible(mEffectsButton.get());

    mMetContainer->addAndMakeVisible(mMetLevelSlider.get());
    mMetContainer->addAndMakeVisible(mMetTempoSlider.get());
    mMetContainer->addAndMakeVisible(mMetLevelSliderLabel.get());
    mMetContainer->addAndMakeVisible(mMetTempoSliderLabel.get());
    mMetContainer->addAndMakeVisible(mMetSendButton.get());
    mMetContainer->addAndMakeVisible(mMetSyncFileButton.get());

    if (!JUCEApplicationBase::isStandaloneApp()) {
        mMetContainer->addAndMakeVisible(mMetSyncButton.get());
    }

    mEffectsContainer->addAndMakeVisible(mReverbHeaderBg.get());
    mEffectsContainer->addAndMakeVisible(mReverbTitleLabel.get());
    mEffectsContainer->addAndMakeVisible(mReverbEnabledButton.get());
    mEffectsContainer->addAndMakeVisible(mReverbModelChoice.get());
    mEffectsContainer->addAndMakeVisible(mReverbLevelSlider.get());
    mEffectsContainer->addAndMakeVisible(mReverbSizeSlider.get());
    mEffectsContainer->addAndMakeVisible(mReverbLevelLabel.get());
    mEffectsContainer->addAndMakeVisible(mReverbSizeLabel.get());
    mEffectsContainer->addAndMakeVisible(mReverbDampingLabel.get());
    mEffectsContainer->addAndMakeVisible(mReverbDampingSlider.get());
    mEffectsContainer->addAndMakeVisible(mReverbPreDelayLabel.get());
    mEffectsContainer->addAndMakeVisible(mReverbPreDelaySlider.get());
    
    

    mTopLevelContainer->addAndMakeVisible(mChatButton.get());
    mTopLevelContainer->addAndMakeVisible(mSoundboardButton.get());

    

    mTopLevelContainer->addChildComponent(mIAAHostButton.get());


    if (mRecordingButton) {
        mTopLevelContainer->addAndMakeVisible(mRecordingButton.get());
        mTopLevelContainer->addAndMakeVisible(mFileBrowseButton.get());
        mTopLevelContainer->addAndMakeVisible(mFileRecordingLabel.get());
        mTopLevelContainer->addChildComponent(mPlayButton.get());
        mTopLevelContainer->addChildComponent(mSkipBackButton.get());
        mTopLevelContainer->addChildComponent(mLoopButton.get());
        mTopLevelContainer->addChildComponent(mDismissTransportButton.get());
        mTopLevelContainer->addChildComponent(mWaveformThumbnail.get());
        mTopLevelContainer->addChildComponent(mPlaybackSlider.get());
        mTopLevelContainer->addChildComponent(mFileSendAudioButton.get());
        mTopLevelContainer->addChildComponent(mFileMenuButton.get());
    }



    //mTopLevelContainer->addAndMakeVisible(mInGainLabel.get());
    mTopLevelContainer->addAndMakeVisible(mDryLabel.get());
    mTopLevelContainer->addAndMakeVisible(mOutGainLabel.get());
    mTopLevelContainer->addAndMakeVisible(inputMeter.get());
    mTopLevelContainer->addAndMakeVisible(outputMeter.get());
    mTopLevelContainer->addAndMakeVisible (mInMixerButton.get());


    mTopLevelContainer->addAndMakeVisible (mSendChannelsChoice.get());
    mTopLevelContainer->addChildComponent(mSendMutedLabel.get());   // above the send choice, below the side panels
    //addAndMakeVisible (mSendChannelsLabel.get());


    mTopLevelContainer->addChildComponent(mChatView.get());
    mChatView->addAndMakeVisible(mChatEdgeResizer.get());

    mTopLevelContainer->addChildComponent(mSoundboardView.get());
    mSoundboardView->addAndMakeVisible(mSoundboardEdgeResizer.get());


    addAndMakeVisible(mTopLevelContainer.get());

    addChildComponent(mConnectView.get());

    // over everything
    addChildComponent(mDragDropBg.get());


    //mSettingsButton->setExplicitFocusOrder(1);
    //mConnectButton->setExplicitFocusOrder(2);

    //mChatView->setFocusContainerType(FocusContainerType::keyboardFocusContainer);

    //setFocusContainerType(FocusContainerType::keyboardFocusContainer);

    //mPublicServerConnectViewport->setViewedComponent(mPublicServerConnectContainer.get());


    inChannels = processor.getTotalNumInputChannels(); // processor.getMainBusNumInputChannels();
    outChannels = processor.getMainBusNumOutputChannels();
    
    updateLayout();
    
    updateState();

    //updateServerFieldsFromConnectionInfo();

    // Make sure that before the constructor has finished, you've set the
    // editor's size to whatever you need it to be.

    auto defbounds = processor.getLastPluginBounds();

    setSize (defbounds.getWidth(), defbounds.getHeight());


    setResizeLimits(320, 340, 10000, 10000);

    commandManager.registerAllCommandsForTarget (this);

    if (JUCEApplicationBase::isStandaloneApp()) {
#if !(JUCE_IOS || JUCE_ANDROID)
        // The stock standalone always opens its own AOO signalling server on UDP 10999. In hosted mode that port
        // belongs to the hub: if a player launches before a co-located hub, the hub fails to bind (err 48) and every
        // client silently talks to this stub. Hosted mode never uses the local server, so don't open it there.
        // setNetworkTopologyMode() starts/stops it when the mode changes at runtime.
        if (!processor.isHostedMixModeEnabled()) {
            processor.startAooServer();
        }
#endif
        setResizable(true, false);


        commandManager.registerAllCommandsForTarget (JUCEApplication::getInstance());

        menuBarModel = std::make_unique<SonobusMenuBarModel>(*this);

        menuBarModel->setApplicationCommandManagerToWatch(&commandManager);

        
#if JUCE_MAC
        auto extraAppleMenuItems = PopupMenu();
        extraAppleMenuItems.addCommandItem(&commandManager, SonobusCommands::ShowAbout);
        extraAppleMenuItems.addSeparator();
        extraAppleMenuItems.addCommandItem(&commandManager, SonobusCommands::ShowOptions);
        
        MenuBarModel::setMacMainMenu(menuBarModel.get(), &extraAppleMenuItems);
#endif

#if (JUCE_WINDOWS || JUCE_LINUX)
        mMenuBar = std::make_unique<MenuBarComponent>(menuBarModel.get());
        mMenuBar->setTitle(TRANS("Menu bar"));
        //mMenuBar->setFocusContainerType(FocusContainerType::keyboardFocusContainer);
        mMenuBar->setWantsKeyboardFocus(true);
        addAndMakeVisible(mMenuBar.get());
#endif

        // look for link in clipboard        
        if (mConnectView->attemptToPasteConnectionFromClipboard()) {
            // show connect immediately
            showConnectPopup(true);
            // switch to group page
            mConnectView->showPrivateGroupTab();

            updateServerStatusLabel(TRANS("Filled in Stage information from clipboard! Press 'Connect to Stage' to join..."), false);
        }
        
        
        // check for update!
        // LatestVersionCheckerAndUpdater::getInstance()->checkForNewVersion (false);
        
    } else  {
        setResizable(true, true);    
    }
    
    processor.addClientListener(this);
    mRosterGroup = processor.getCurrentJoinedGroup();   // an editor opened while on a stage
    processor.getTransportSource().addChangeListener (this);

    // handles registering commands
    updateUseKeybindings();

    // Keep whatever has keyboard focus scrolled into view, so screen readers
    // never see the focused control as "offscreen".
    SonoAccessibility::installFocusScroller();
    setTitle(TRANS("SonoBus RP main window"));
        
    commandManager.commandStatusChanged();
    
    setWantsKeyboardFocus(true);
    
    startTimer(PeriodicUpdateTimerId, 1000);

#if (JUCE_WINDOWS || JUCE_MAC)
    if (JUCEApplicationBase::isStandaloneApp()) {
        startTimer(CheckForNewVersionTimerId, 5000);   // SonoBus RP the project's update server (option-gated below)
    }
#endif

   // Make sure that before the constructor has finished, you've set the
   // editor's size to whatever you need it to be.

    //auto defbounds = processor.getLastPluginBounds();

    //setSize (defbounds.getWidth(), defbounds.getHeight());


    // to make sure transport area is initialized with the current state
    if (updateTransportWithURL(processor.getCurrentLoadedTransportURL())) {
        processor.getTransportSource().sendChangeMessage();
    }

}

SonobusAudioProcessorEditor::~SonobusAudioProcessorEditor()
{
    if (menuBarModel) {
        menuBarModel->setApplicationCommandManagerToWatch(nullptr);
#if JUCE_MAC
        MenuBarModel::setMacMainMenu(nullptr);
#endif
    }
    
    if (tooltipWindow) {
        tooltipWindow->parent = nullptr;
    }
    
    popTip.reset();
    
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramMainSendMute, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramMetEnabled, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramMainRecvMute, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramSendMetAudio, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramSendFileAudio, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramSendSoundboardAudio, this);
    //processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramHearLatencyTest, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramMetIsRecorded, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramMainReverbModel, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramMainReverbEnabled, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramSendChannels, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramInMonitorMonoPan, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramInMonitorPan1, this);
    processor.getValueTreeState().removeParameterListener (SonobusAudioProcessor::paramInMonitorPan2, this);


    
    processor.removeClientListener(this);
    processor.getTransportSource().removeChangeListener(this);
    
    if (mWaveformThumbnail) {
        mWaveformThumbnail->removeChangeListener (this);
    }

}

static void doActuallyQuit (int result, SonobusAudioProcessorEditor* editor)
{
    if (result != 0) {
        JUCEApplicationBase::quit();
    }
}

#if SONOBUSPLUS_BUILD
std::atomic<bool> sbPlusQuitWithoutConfirm{false};
#endif

bool SonobusAudioProcessorEditor::requestedQuit()
{
    // allow quit if we are not connected
    if (currConnected && currGroup.isNotEmpty()) {
#if SONOBUSPLUS_BUILD
        if (sbPlusQuitWithoutConfirm.load()) return true;   // Graceful quit (SIGUSR1)
        if (!processor.getConfirmQuitDuringSession()) {
            // Standalone preference disables quit confirmation during an active session.
            return true;
        }
#endif
        // pop up confirmation
        AlertWindow::showOkCancelBox (AlertWindow::WarningIcon,
        TRANS("Quit Confirmation"),
        TRANS("You are connected, are you sure you want to quit?"),
        TRANS ("Quit"),
        String(),
        nullptr,
        ModalCallbackFunction::create (doActuallyQuit, this));

        return false;
    }
    return true;
}

void SonobusAudioProcessorEditor::updateUseKeybindings()
{
    commandManager.clearCommands();
    commandManager.registerAllCommandsForTarget (this);

    if (JUCEApplicationBase::isStandaloneApp()) {

        commandManager.registerAllCommandsForTarget (JUCEApplication::getInstance());
    }

    // this will use the command manager to initialise the KeyPressMappingSet with
    // the default keypresses that were specified when the targets added their commands
    // to the manager.
    commandManager.getKeyMappings()->resetToDefaultMappings();

    // having set up the default key-mappings, you might now want to load the last set
    // of mappings that the user configured.
    //myCommandManager->getKeyMappings()->restoreFromXml (lastSavedKeyMappingsXML);


    // is this even necessary? the registration thing above handles most of it with the menu commands
    if (processor.getDisableKeyboardShortcuts()) {
        removeKeyListener(commandManager.getKeyMappings());
    }
    else {
        // Now tell our top-level window to send any keypresses that arrive to the
        // KeyPressMappingSet, which will use them to invoke the appropriate commands.
        addKeyListener (commandManager.getKeyMappings());
    }

}

void SonobusAudioProcessorEditor::connectionsChanged(ConnectView *comp)
{
    updateState(false);
}

void SonobusAudioProcessorEditor::peersRemoved(ConnectView *comp)
{
    // Called right after the connect panel dropped every peer: rebuild the rows before anything paints.
    if (mPeerContainer) mPeerContainer->resetPendingUsers();
    updatePeerState(true);
}

void SonobusAudioProcessorEditor::channelLayoutChanged(ChannelGroupsView *comp)
{
    //updateState();

    int sendchval = (int) processor.getSendChannels();
    mSendChannelsChoice->setSelectedId(sendchval, dontSendNotification);
    if (sendchval > 0) {
        inputMeter->setFixedNumChannels(sendchval);
    } else {
        inputMeter->setFixedNumChannels(processor.getActiveSendChannelCount());
    }

    updateLayout();

    resized();
}

void SonobusAudioProcessorEditor::internalSizesChanged(PeersContainerView *comp)
{
    resized();
}


bool SonobusAudioProcessorEditor::isInterestedInFileDrag (const StringArray& /*files*/) 
{
    return true;
}

void SonobusAudioProcessorEditor::filesDropped (const StringArray& files, int /*x*/, int /*y*/) 
{
    mDragDropBg->setVisible(false);    

    URL fileDropped = URL (File (files[0]));
    loadAudioFromURL(fileDropped);
}

void  SonobusAudioProcessorEditor::fileDragEnter (const StringArray& files, int x, int y) 
{
    // todo check to see if it's an audio file and highlight something
    mDragDropBg->setVisible(true);
}

void SonobusAudioProcessorEditor::fileDragExit (const StringArray& files)
{
    mDragDropBg->setVisible(false);    
}


void SonobusAudioProcessorEditor::configKnobSlider(Slider * slider)
{
    //slider->setVelocityBasedMode(true);
    //slider->setVelocityModeParameters(2.5, 1, 0.05);
    //slider->setTextBoxStyle(Slider::NoTextBox, true, 40, 18);
    slider->setSliderStyle(Slider::SliderStyle::RotaryHorizontalVerticalDrag);
    slider->setTextBoxStyle(Slider::TextBoxAbove, true, 60, 14);
    slider->setMouseDragSensitivity(128);
    slider->setScrollWheelEnabled(false);
    //slider->setPopupDisplayEnabled(true, false, this);
    slider->setColour(Slider::textBoxBackgroundColourId, Colours::transparentBlack);
    slider->setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
    slider->setColour(Slider::textBoxTextColourId, Colour(0x90eeeeee));
    slider->setColour(TooltipWindow::textColourId, Colour(0xf0eeeeee));

    slider->setLookAndFeel(&sonoSliderLNF);
}

void SonobusAudioProcessorEditor::configLevelSlider(Slider * slider)
{
    //slider->setVelocityBasedMode(true);
    //slider->setVelocityModeParameters(2.5, 1, 0.05);
    //slider->setTextBoxStyle(Slider::NoTextBox, true, 40, 18);
    slider->setSliderStyle(Slider::SliderStyle::LinearHorizontal);
    // Room for the widest reading ("-60.0 dB", "-INF dB") with wider Windows fonts, so it never elides
    slider->setTextBoxStyle(Slider::TextBoxAbove, true, 70, 14);
    slider->setMouseDragSensitivity(128);
    slider->setScrollWheelEnabled(false);
    //slider->setPopupDisplayEnabled(true, false, this);
    slider->setColour(Slider::textBoxBackgroundColourId, Colours::transparentBlack);
    slider->setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
    slider->setColour(Slider::textBoxTextColourId, Colour(0x90eeeeee));
    slider->setColour(TooltipWindow::textColourId, Colour(0xf0eeeeee));

    slider->setLookAndFeel(&sonoSliderLNF);
}




//////////////////
// these client listener callbacks will be from a different thread

void SonobusAudioProcessorEditor::aooClientConnected(SonobusAudioProcessor *comp, bool success, const String & errmesg) 
{
    DBG("Client connect success: " <<  (int) success << "  mesg: " << errmesg);
    {
        const ScopedLock sl (clientStateLock);        
        ClientEvent ev(ClientEvent::ConnectEvent, success, errmesg);
        ev.connectKind = comp ? comp->sbConnectEventKind() : 0;
        clientEvents.add(ev);
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientDisconnected(SonobusAudioProcessor *comp, bool success, const String & errmesg) 
{
    DBG("Client disconnect success: " << (int) success <<  "  mesg: " << errmesg);
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::DisconnectEvent, success, errmesg));
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientLoginResult(SonobusAudioProcessor *comp, bool success, const String & errmesg)  
{
    DBG("Client login success: " << (int)success << "  mesg: " << errmesg);
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::LoginEvent, success, errmesg));
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientGroupJoined(SonobusAudioProcessor *comp, bool success, const String & group,  const String & errmesg) 
{
    DBG("Client join group " << group << " success: " << (int)success  << "  mesg: " << errmesg);
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::GroupJoinEvent, group, success, errmesg));
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientGroupLeft(SonobusAudioProcessor *comp, bool success, const String & group, const String & errmesg)  
{
    DBG("Client leave group " << group << " success: " << (int)success << "   mesg: " << errmesg);
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::GroupLeaveEvent, group, success, errmesg));
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientPublicGroupModified(SonobusAudioProcessor *comp, const String & group, int count, const String & errmesg)
{
    DBG("Public group add/modified " << group << " count: " << (int)count << "   mesg: " << errmesg);
    {
        const ScopedLock sl (clientStateLock);
        clientEvents.add(ClientEvent(ClientEvent::PublicGroupModifiedEvent, group, true, errmesg));
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientPublicGroupDeleted(SonobusAudioProcessor *comp, const String & group,  const String & errmesg)
{
    DBG("Public group delete " << group << "   mesg: " << errmesg);
    {
        const ScopedLock sl (clientStateLock);
        clientEvents.add(ClientEvent(ClientEvent::PublicGroupDeletedEvent, group, true, errmesg));
    }
    triggerAsyncUpdate();
}


void SonobusAudioProcessorEditor::aooClientPeerJoined(SonobusAudioProcessor *comp, const String & group, const String & user)  
{
    DBG("Client peer '" << user  << "' joined group '" <<  group << "'");
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::PeerJoinEvent, group, true, "", user));
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientPeerPendingJoin(SonobusAudioProcessor *comp, const String & group, const String & user) 
{
    DBG("Client peer '" << user  << "' pending join group '" <<  group << "'");
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::PeerPendingJoinEvent, group, true, "", user));
    }
    triggerAsyncUpdate();    
}

void SonobusAudioProcessorEditor::aooClientPeerJoinFailed(SonobusAudioProcessor *comp, const String & group, const String & user)
{
    DBG("Client peer '" << user  << "' FAILed to join group '" <<  group << "'");
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::PeerFailedJoinEvent, group, true, "", user));
    }
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientPeerJoinBlocked(SonobusAudioProcessor *comp, const String & group, const String & user, const String & address, int port)
{
    DBG("Client peer '" << user  << "' with address: " << address << " : " << port <<  " BLOCKED from joining group '" <<  group << "'");
    {
        const ScopedLock sl (clientStateLock);
        clientEvents.add(ClientEvent(ClientEvent::PeerBlockedJoinEvent, group, true, address, user, port));
    }
    triggerAsyncUpdate();
}


void SonobusAudioProcessorEditor::aooClientPeerLeft(SonobusAudioProcessor *comp, const String & group, const String & user)  
{
    DBG("Client peer '" << user  << "' left group '" <<  group << "'");
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::PeerLeaveEvent, group, true, "", user));
    }
    triggerAsyncUpdate();

}

void SonobusAudioProcessorEditor::aooClientError(SonobusAudioProcessor *comp, const String & errmesg)  
{
    DBG("Client error: " <<  errmesg);
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::Error, errmesg));
    }
    
    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::aooClientPeerChangedState(SonobusAudioProcessor *comp, const String & mesg)
{
    {
        const ScopedLock sl (clientStateLock);        
        clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, mesg));
    }
    
    triggerAsyncUpdate();    
}

void SonobusAudioProcessorEditor::sbRemovedFromStage(SonobusAudioProcessor *comp, const String & group, const String & reason)
{
    {
        const ScopedLock sl (clientStateLock);
        clientEvents.add(ClientEvent(ClientEvent::RemovedEvent, group, false, reason));
    }
    triggerAsyncUpdate();
}

// A refusal by the host is told in the main window, in the chat and in the Connect window if that is open.
void SonobusAudioProcessorEditor::showStageNotice(const String & group, const String & text)
{
    mStageNotice = text;
    mChatView->addNewChatMessage(SBChatEvent(SBChatEvent::SystemType, group, "", "", "", text));
    mConnectView->updateServerStatusLabel(text, false);
    if (auto * list = mConnectView->getStagesView()) list->showNotice(text);
}

void SonobusAudioProcessorEditor::sbChatEventReceived(SonobusAudioProcessor *comp, const SBChatEvent & mesg)
{
    haveNewChatEvents = true;
    if (mesg.from == "Hub" && mesg.tags == "welcome") mWelcomeArrived = true;

    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::peerRequestedLatencyMatch(SonobusAudioProcessor *comp, const String & username, float latency)
{
    {
        const ScopedLock sl (clientStateLock);
        clientEvents.add(ClientEvent(ClientEvent::PeerRequestedLatencyMatchEvent, username, latency));
    }

    triggerAsyncUpdate();
}

void SonobusAudioProcessorEditor::peerSuggestedNewGroup(SonobusAudioProcessor *comp, const String & username, const String & newgroup, const String & passwd, bool isPublic, const StringArray & others)
{
    {
        const ScopedLock sl (clientStateLock);
        clientEvents.add( ClientEvent::makeSuggestedNewGroupEvent(username, newgroup,  passwd, isPublic, others));
    }

    triggerAsyncUpdate();
}


void SonobusAudioProcessorEditor::peerBlockedInfoChanged(SonobusAudioProcessor *comp, const String & username, bool blocked)
{
    {
        const ScopedLock sl (clientStateLock);
        clientEvents.add(ClientEvent(ClientEvent::PeerBlockedInfoChangedEvent, username, blocked));
    }

    triggerAsyncUpdate();

}


//////////////////////////


void SonobusAudioProcessorEditor::choiceButtonSelected(SonoChoiceButton *comp, int index, int ident)
{
    if (comp == mReverbModelChoice.get()) {
        processor.setMainReverbModel((SonobusAudioProcessor::ReverbModel) ident);
    }
    else if (comp == mSendChannelsChoice.get()) {
        const String why = processor.sbChannelLimitRefusal(processor.sbSendChannelsWanted(ident));
        if (why.isNotEmpty()) {   // more channels than the stage takes: the choice stays as it was
            mSendChannelsChoice->setSelectedId(processor.getSendChannels(), dontSendNotification);
            showPopTip(why, 8000, mSendChannelsChoice.get(), 260);
            return;
        }
        float fval = processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramSendChannels)->convertTo0to1(ident);
        processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramSendChannels)->setValueNotifyingHost(fval);
        updateLayout();
    }
}


bool SonobusAudioProcessorEditor::updatePeerState(bool force)
{
    if (!mPeerContainer) return false;
    
    // Retired rows force a rebuild: the views may still point into them until the rows are rebound.
    const bool retired = processor.hasRetiredPeers();

    if (force || retired || mPeerContainer->getPeerViewCount() != processor.getNumberRemotePeers()) {
        const double rebuildStartMs = Time::getMillisecondCounterHiRes();
        mPeerContainer->rebuildPeerViews();
        mPeerContainer->updatePeerViews();   // The hub peer has no row view, so this branch can run on every pass
        updateLayout();
        resized();

        // Rows retired before this rebuild began are bound to nothing now: free them. A row that left
        // during the rebuild waits for the next one.
        processor.freeRetiredPeers(rebuildStartMs);
        
        if (patchbayCalloutBox) {
            mPatchMatrixView->updateGridLayout();
            mPatchMatrixView->updateGrid();
        }

        updateState(false);
        return true;
    }
    else {
        mPeerContainer->updatePeerViews();

        if (patchbayCalloutBox) {
            mPatchMatrixView->updateGrid();
        }
        return false;
    }        
}


void SonobusAudioProcessorEditor::updateChannelState(bool force)
{
    //if (force || inChannels != processor.getMainBusNumInputChannels() || outChannels != processor.getMainBusNumOutputChannels()) {
    if (force || inChannels != processor.getTotalNumInputChannels() || outChannels != processor.getMainBusNumOutputChannels()) {
        inChannels = processor.getTotalNumInputChannels(); // processor.getMainBusNumInputChannels();
        outChannels = processor.getMainBusNumOutputChannels();
        updateLayout();
        updateState();
        resized();
    }    
}

void SonobusAudioProcessorEditor::updateOptionsState(bool ignorecheck)
{
    if (mOptionsView != nullptr)  {
        mOptionsView->updateState();
    }
}


void SonobusAudioProcessorEditor::updateTransportState()
{
    if (mPlayButton) {
        if (!mCurrentAudioFile.isEmpty()) {

            mPlayButton->setVisible(true);
            mLoopButton->setVisible(true);
            mSkipBackButton->setVisible(true);
            mDismissTransportButton->setVisible(true);
            mWaveformThumbnail->setVisible(true);
            mPlaybackSlider->setVisible(true);
            mFileSendAudioButton->setVisible(true);
            mFileMenuButton->setVisible(true);
            mFileAreaBg->setVisible(true);
        } else {
            mPlayButton->setVisible(false);
            mLoopButton->setVisible(false);
            mSkipBackButton->setVisible(false);
            mDismissTransportButton->setVisible(false);
            mWaveformThumbnail->setVisible(false);
            mPlaybackSlider->setVisible(false);
            mFileSendAudioButton->setVisible(false);
            mFileMenuButton->setVisible(false);
            mFileAreaBg->setVisible(false);
        }

        mPlayButton->setToggleState(processor.getTransportSource().isPlaying(), dontSendNotification);

        mPlaybackSlider->setValue(processor.getFilePlaybackGain(), dontSendNotification);
        
    }
}




// Names for the bar under the mouse on the top input meter / the output meter.
String SonobusAudioProcessorEditor::outputMeterChannelName(int ch, int /*n*/)
{
    String name;
    if (JUCEApplicationBase::isStandaloneApp() && getAudioDeviceManager && getAudioDeviceManager()) {
        if (auto cad = getAudioDeviceManager()->getCurrentAudioDevice()) {
            auto actives = cad->getActiveOutputChannels(); auto all = cad->getOutputChannelNames();
            int ind = 0;
            for (int ni = 0; ni < all.size(); ++ni) if (actives[ni]) { if (ind == ch) { name = all[ni]; break; } ++ind; }
        }
    }
    String tip; tip << TRANS("Output") << " " << (ch + 1);
    if (name.isNotEmpty()) tip << String::fromUTF8("  \xe2\x80\xba  ") << name;
    return tip;
}

String SonobusAudioProcessorEditor::inputMeterChannelName(int ch, int n)
{
    // Mixed send (Send Mono/Stereo): the bars are the mix, not single inputs.
    const int sendchans = processor.getSendChannels();
    if (sendchans > 0) {
        String tip; tip << TRANS("Send") << " ";
        if (sendchans == 2) tip << (ch == 0 ? "L" : "R"); else tip << (ch + 1);
        tip << "  (" << TRANS("mix of your inputs") << ")";
        return tip;
    }
    // Multichannel send: bar ch = the ch-th input channel across the input groups, in order.
    StringArray activeNames;
    if (JUCEApplicationBase::isStandaloneApp() && getAudioDeviceManager && getAudioDeviceManager()) {
        if (auto cad = getAudioDeviceManager()->getCurrentAudioDevice()) {
            auto actives = cad->getActiveInputChannels(); auto all = cad->getInputChannelNames();
            for (int ni = 0; ni < all.size(); ++ni) if (actives[ni]) activeNames.add(all[ni]);
        }
    }
    int pos = 0;
    for (int g = 0; g < processor.getInputGroupCount(); ++g) {
        int start = 0, count = 0;
        if (!processor.getInputGroupChannelStartAndCount(g, start, count)) continue;
        if (ch >= pos && ch < pos + count) {
            String tip = processor.getInputGroupName(g);
            if (tip.isEmpty()) tip << TRANS("Input") << " " << (ch + 1);
            if (count > 1) tip << " " << (ch - pos + 1);
            const int devidx = start + (ch - pos);
            if (devidx >= 0 && devidx < activeNames.size()) tip << String::fromUTF8("  \xe2\x80\xba  ") << activeNames[devidx];
            return tip;
        }
        pos += count;
    }
    String tip; tip << TRANS("Send") << " " << (ch + 1);   // beyond the inputs: soundboard / file playback channels
    if (ch >= pos && n > pos) tip << "  (" << TRANS("playback / soundboard") << ")";
    return tip;
}

void SonobusAudioProcessorEditor::timerCallback(int timerid)
{
    if (timerid == PeriodicUpdateTimerId) {
        {   // the hub named a player's chat colour (or changed it): the chat is drawn again, so every line agrees
            const int gen = processor.getHubColorGen();
            if (gen != mSeenHubColorGen) { mSeenHubColorGen = gen; if (mChatView) mChatView->refreshAllMessages(); }
        }
        if (!JUCEApplicationBase::isStandaloneApp()) sbResizeStatsFlush(false);
        if (!JUCEApplicationBase::isStandaloneApp() && getLocalBounds() != mUiLogSize) {   // The size a resize ended at
            mUiLogMs = Time::getMillisecondCounter(); mUiLogSize = getLocalBounds();
            sbUiLog("editor size " + String(getWidth()) + " x " + String(getHeight()) + " (settled)");
        }
        if (mUiCmdDir != File()) runUiCommand();

        // Audio health (callbacks vs expected, CoreAudio overloads) every 10 s
        if (JUCEApplicationBase::isStandaloneApp() && getAudioDeviceManager()) {
            if (auto * ad = getAudioDeviceManager()->getCurrentAudioDevice()) {
                float inMs = 0.0f, outMs = 0.0f;
                const float ifaceMs = SonobusAudioProcessor::getAudioInterfaceMs(ad, inMs, outMs) ? inMs + outMs : -1.0f;
                processor.sbAudioHealthTick(ad->getXRunCount(), ad->getCurrentSampleRate(), ad->getCurrentBufferSizeSamples(), ifaceMs);
            }
        }

        // Meter refresh policy: when the top-level window is minimised or this editor is not showing on screen
        // (Component::isShowing() is false for both: it walks the parent chain and ends at !peer->isMinimised()),
        // every level meter drops to 0 Hz. Visible rate is 8 Hz. Checked on this 1 s cadence.
        {
            const bool suspend = !isShowing();
            if (suspend != mMetersSuspended) {
                mMetersSuspended = suspend;
                const int rate = suspend ? 0 : 8;
                if (inputMeter)  inputMeter->setRefreshRateHz(rate);
                if (outputMeter) outputMeter->setRefreshRateHz(rate);
                if (mInputChannelsContainer) mInputChannelsContainer->setMetersSuspended(suspend);
                if (mPeerContainer) mPeerContainer->setMetersSuspended(suspend);
            }
        }

        bool stateUpdated = updatePeerState();
        
        updateChannelState();
        
        if (!stateUpdated && (currGroup != processor.getCurrentJoinedGroup()
                              || currConnected != processor.isConnectedToServer()
                              )) {
            updateState();
        }
        
        double nowstamp = Time::getMillisecondCounterHiRes() * 1e-3;
        if (serverStatusFadeTimestamp > 0.0 && nowstamp >= serverStatusFadeTimestamp) {
            Desktop::getInstance().getAnimator().fadeOut(mMainStatusLabel.get(), 500);
            serverStatusFadeTimestamp = 0.0;
        }
        
        if (mTopologyModeLabel) {
            const bool hosted = processor.getNetworkTopologyMode() == SonobusAudioProcessor::NetworkTopologyHostedMix;
            if (hosted) {
                const bool ctrlConnected = processor.isHostedControlConnected();
                const auto endpoint = processor.getHostedControlEndpoint();
                // Plain label, no control-stub diagnostics in the top bar.
                juce::ignoreUnused(ctrlConnected, endpoint);
                mTopologyModeLabel->setText(TRANS("Hub mode"), dontSendNotification);
                mTopologyModeLabel->setTooltip(TRANS("SonoBus RP runs in hub mode: every player connects to the hub."));
                mTopologyModeLabel->setColour(Label::textColourId, Colour(0xff80f2ca));
            } else {
                mTopologyModeLabel->setText(TRANS("Mode: P2P"), dontSendNotification);
                mTopologyModeLabel->setTooltip(TRANS("SonoBus RP runs in hub mode: every player connects to the hub."));
                mTopologyModeLabel->setColour(Label::textColourId, Colour(0xaa8ec5ff));
            }
        }

        if (processor.isRecordingToFile() && mFileRecordingLabel) {
            mFileRecordingLabel->setText(SonoUtility::durationToString(processor.getElapsedRecordTime(), true), dontSendNotification);
        }

        if (processor.isConnectedToServer() && processor.getCurrentJoinedGroup().isNotEmpty()) {
            mConnectionTimeLabel->setText(SonoUtility::durationToString(processor.getElapsedConnectedTime(), true), dontSendNotification);
            mConnectionTimeLabel->setEnabled(true);
        }

        if (!tooltipWindow && getParentComponent()) {
            Component* dw = this; //this->findParentComponentOfClass<DocumentWindow>();
            if (!dw)
                dw = this->findParentComponentOfClass<AudioProcessorEditor>();
            if (!dw)
                dw = this->findParentComponentOfClass<Component>();
            //if (!dw)
            //    dw = this;

            if (dw) {
                tooltipWindow = std::make_unique<CustomTooltipWindow>(this, dw);
            }

            // first time thing
            mConnectButton->grabKeyboardFocus();
        }

        if (processor.getLastChatShown() != mChatView->isVisible()) {
            showChatPanel(processor.getLastChatShown(), false);
            resized();
        }
        else if (processor.getLastSoundboardShown() != mSoundboardView->isVisible()) {
            showSoundboardPanel(processor.getLastSoundboardShown(), false);
            resized();
        }

        mChatView->checkStage();   // chat follows the stage
        mChatButton->setToggleState(mChatView->haveNewSinceLastView(), dontSendNotification);

        auto anyrec = processor.isAnyRemotePeerRecording() || processor.isRecordingToFile();
        if (mPeerRecImage->isVisible() != anyrec) {
            mPeerRecImage->setVisible(anyrec);
            mPeerRecImage->repaint();
            resized();
        }

#if 0
        if (JUCEApplicationBase::isStandaloneApp() && getAudioDeviceManager())
        {
            if (auto * ad = getAudioDeviceManager()->getCurrentAudioDevice()) {
                int inlat = ad->getInputLatencyInSamples();
                int outlat = ad->getOutputLatencyInSamples();
                int bufsize = ad->getCurrentBufferSizeSamples();
                
                DBG("InLat: " << inlat << "  OutLat: " << outlat << "  bufsize: " << bufsize);
            }
        }
#endif
        
#if JUCE_IOS
        if (JUCEApplicationBase::isStandaloneApp()) {
            bool iaaconn = isInterAppAudioConnected();
            if (iaaconn != iaaConnected) {
                iaaConnected = iaaconn;
                DBG("Interapp audio state changed: " << (int) iaaConnected);
                if (iaaConnected) {
                    iaaHostIcon = getIAAHostIcon(78);
                    DrawableImage randimg;
                    randimg.setImage(iaaHostIcon);
                    mIAAHostButton->setImages(&randimg);
                }
                updateLayout();
                updateState();
            }
            
        }
#endif
    }
    else if (timerid == CheckForNewVersionTimerId) {
        if (getShouldCheckForNewVersionValue) {
            Value * val = getShouldCheckForNewVersionValue();
            if (val && (bool)val->getValue()) {
                DBG("Checking for new version");
                LatestVersionCheckerAndUpdater::getInstance()->checkForNewVersion (false);
            }
        }
        stopTimer(CheckForNewVersionTimerId);
    }
}


void SonobusAudioProcessorEditor::textEditorReturnKeyPressed (TextEditor& ed)
{
    DBG("Return pressed");

}

void SonobusAudioProcessorEditor::textEditorEscapeKeyPressed (TextEditor& ed)
{
}

void SonobusAudioProcessorEditor::textEditorTextChanged (TextEditor&)
{
}


void SonobusAudioProcessorEditor::textEditorFocusLost (TextEditor& ed)
{

}




void SonobusAudioProcessorEditor::buttonClicked (Button* buttonThatWasClicked)
{
    if (buttonThatWasClicked == mConnectButton.get() || buttonThatWasClicked == mAltConnectButton.get()) {
        
        if (processor.isConnectedToServer() && processor.getCurrentJoinedGroup().isNotEmpty() && buttonThatWasClicked != mAltConnectButton.get()) {
            mConnectionTimeLabel->setText(TRANS("Last Session: ") + SonoUtility::durationToString(processor.getElapsedConnectedTime(), true), dontSendNotification);
            mConnectButton->setTextJustification(Justification::centredTop);
            mConnectionTimeLabel->setEnabled(true);

            if (processor.getWatchPublicGroups()) {
                processor.leaveServerGroup(processor.getCurrentJoinedGroup());
            }
            else {
                processor.disconnectFromServer();
                // The rows are gone from the processor: take their views down now, in this same
                // callback, so no meter or row outlives the peer it was bound to.
                mPeerContainer->resetPendingUsers();
                updatePeerState(true);
            }
            updateState();
        }
        else {

            if (buttonThatWasClicked != mAltConnectButton.get()) {
                mConnectionTimeLabel->setText("", dontSendNotification);
                mConnectionTimeLabel->setEnabled(false);
                mConnectButton->setTextJustification(Justification::centred);
            }

            if (!mConnectView->isVisible()) {
                showConnectPopup(true);
            } else {
                showConnectPopup(false);
            }
        }
        
    }
    else if (buttonThatWasClicked == mStagesButton.get()) {
        showConnectPopup(!mConnectView->isVisible());   // browsing only: the stage stays connected
    }
    else if (buttonThatWasClicked == mSetupAudioButton.get()) {
        if (!settingsCalloutBox) {
            showSettings(true);
            if (mOptionsView) {
                mOptionsView->showAudioTab();
            }
        }
    }
    else if (buttonThatWasClicked == mPatchbayButton.get()) {
        if (!patchbayCalloutBox) {
            showPatchbay(true);
        } else {
            showPatchbay(false);
        }        
    }
    else if (buttonThatWasClicked == mInMixerButton.get()) {

        mInputChannelsContainer->setVisible(mInMixerButton->getToggleState());
        mInputChannelsContainer->rebuildChannelViews();
        resized();

    }
    else if (buttonThatWasClicked == mMetConfigButton.get()) {
        if (!metCalloutBox) {
            showMetConfig(true);
        } else {
            showMetConfig(false);
        }        
    }
    else if (buttonThatWasClicked == mEffectsButton.get()) {
        if (!effectsCalloutBox) {
            showEffectsConfig(true);
        } else {
            showEffectsConfig(false);
        }        
    }
    else if (buttonThatWasClicked == mMainMuteButton.get()) {
        // allow or disallow sending to all peers, handled by button attachment

        if (mMainMuteButton->getToggleState()) {
            showPopTip(TRANS("Not sending your audio anywhere"), 3000, mMainMuteButton.get());
        } else {
            showPopTip(TRANS("Sending your audio to others"), 3000, mMainMuteButton.get());
        }
    }
    else if (buttonThatWasClicked == mMonDelayButton.get()) {
        if (!monDelayCalloutBox) {
            showMonitorDelayView(true);
        } else {
            showMonitorDelayView(false);
        }
    }
    else if (buttonThatWasClicked == mInSoloButton.get()) {
        if (ModifierKeys::currentModifiers.isAltDown()) {
            // exclusive solo this one
            for (int j=0; j < processor.getNumberRemotePeers(); ++j) {
                processor.setRemotePeerSoloed(j, false);
            }
        }
        updatePeerState();
    }
    else if (buttonThatWasClicked == mMainRecvMuteButton.get()) {
        // allow or disallow sending to all peers, handled by button attachment

        if (processor.getNumberRemotePeers() > 0 && settingsCalloutBox == nullptr) {
            if (mMainRecvMuteButton->getToggleState()) {
                showPopTip(TRANS("Muted everyone"), 3000, mMainRecvMuteButton.get());
            } else {
                showPopTip(TRANS("Unmuted all who were not muted previously"), 3000, mMainRecvMuteButton.get());
            }
        }
    }
    else if (buttonThatWasClicked == mMetSendButton.get()) {
        // handled by button attachment
        if (mMetSendButton->isVisible()) {
            if (mMetSendButton->getToggleState()) {
                showPopTip(TRANS("Sending your metronome to all users"), 3000, mMetSendButton.get());
            } else {
                showPopTip(TRANS("Now only you will hear your metronome"), 3000, mMetSendButton.get());
            }
        }
    }
    else if (buttonThatWasClicked == mFileSendAudioButton.get()) {
        // handled by button attachment
        if (mFileSendAudioButton->isVisible()) {
            if (mFileSendAudioButton->getToggleState()) {
                showPopTip(TRANS("Sending file playback to all users"), 3000, mFileSendAudioButton.get());
            } else {
                showPopTip(TRANS("Now only you will hear the file playback"), 3000, mFileSendAudioButton.get());
            }
        }
    }
    else if (buttonThatWasClicked == mPeerLayoutMinimalButton.get()) {
        processor.setPeerDisplayMode( SonobusAudioProcessor::PeerDisplayModeMinimal);
        mPeerContainer->setPeerDisplayMode(SonobusAudioProcessor::PeerDisplayModeMinimal);
        updateState();
    }
    else if (buttonThatWasClicked == mPeerLayoutFullButton.get()) {
        processor.setPeerDisplayMode( SonobusAudioProcessor::PeerDisplayModeFull);
        mPeerContainer->setPeerDisplayMode(SonobusAudioProcessor::PeerDisplayModeFull);
        updateState();
    }

    else if (buttonThatWasClicked == mMainLinkButton.get()) {

        showGroupMenu(true);

    }

    else if (buttonThatWasClicked == mSettingsButton.get()) {
        if (!settingsWasShownOnDown) {
            showSettings(true);
        }
    }
    else if (buttonThatWasClicked == mIAAHostButton.get()) {
        if (iaaConnected) {
            switchToHostApplication();
        }
    }
    else if (buttonThatWasClicked == mRecordingButton.get()) {
        if (processor.isRecordingToFile()) {
            processor.stopRecordingToFile();

            mRecordingButton->setToggleState(false, dontSendNotification);
            //updateServerStatusLabel("Stopped Recording");

            String filepath;
#if (JUCE_IOS || JUCE_ANDROID)
            if (lastRecordedFile.isLocalFile()) {
                filepath = lastRecordedFile.getLocalFile().getRelativePathFrom(File::getSpecialLocation (File::userDocumentsDirectory));
                //showPopTip(TRANS("Finished recording to ") + filepath, 4000, mRecordingButton.get(), 130);
            }
            else {
                filepath = lastRecordedFile.getFileName();
            }
#elif (JUCE_ANDROID)
            filepath = lastRecordedFile.getFileName();
#else
            if (lastRecordedFile.isLocalFile()) {
                filepath = lastRecordedFile.getLocalFile().getRelativePathFrom(File::getSpecialLocation (File::userHomeDirectory));
            }
            else {
                filepath = lastRecordedFile.getFileName();
            }
#endif

            mRecordingButton->setTooltip(TRANS("Last recorded file: ") + filepath);

            //mFileRecordingLabel->setText("Total: " + SonoUtility::durationToString(processor.getElapsedRecordTime(), true), dontSendNotification);
            mFileRecordingLabel->setText("", dontSendNotification);

            Timer::callAfterDelay(200, []() {
                SonoAccessibility::announce(TRANS("Recording finished"), AccessibilityHandler::AnnouncementPriority::high);
            });


            if (processor.getRecordFinishOpens()) {
                // load up recording
                loadAudioFromURL(lastRecordedFile);
                if (lastRecordedFile.isLocalFile()) {
                    mCurrOpenDir = lastRecordedFile.getLocalFile().getParentDirectory();
                }
                updateLayout();
                resized();
            }
            
        } else {

            SafePointer<SonobusAudioProcessorEditor> safeThis (this);

#if JUCE_ANDROID
            if (getAndroidSDKVersion() < 29) {
                if (! RuntimePermissions::isGranted (RuntimePermissions::writeExternalStorage))
                {
                    RuntimePermissions::request (RuntimePermissions::writeExternalStorage,
                                                 [safeThis] (bool granted) mutable
                                                 {
                        if (granted)
                            safeThis->buttonClicked (safeThis->mRecordingButton.get());
                    });
                    return;
                }
            }
#endif
            
            // create new timestamped filename
            String filename = (currGroup.isEmpty() ? "SonoBusSession" : currGroup) + String("_") + Time::getCurrentTime().formatted("%Y-%m-%d_%H.%M.%S");

            filename = File::createLegalFileName(filename);

            auto parentDirUrl = processor.getDefaultRecordingDirectory();
            
            if (parentDirUrl.isEmpty()) {
                // only happens on android, ask for external location to store files
                
                auto alertcb = [safeThis] (int button) {
                    if (safeThis && button == 0) {
                        safeThis->requestRecordDir([safeThis] (URL recurl) mutable
                                                   {
                            //if (!recurl.isEmpty()) {
                            //    safeThis->buttonClicked (safeThis->mRecordingButton.get());
                            //}
                        });
                    }
                };
                
#if JUCE_ANDROID
                auto mbopts = MessageBoxOptions().withTitle(TRANS("Select Folder")).withMessage(TRANS("You need to first choose a folder on your device to save recordings to.")).withButton(TRANS("Choose Folder")).withButton(TRANS("Cancel")).withAssociatedComponent(this);

                AlertWindow::showAsync(mbopts, alertcb);
#else
                // just do it
                alertcb(0);
#endif
                return;
            }
            
            File parentDir;
            if (parentDirUrl.isLocalFile()) {
                parentDir = parentDirUrl.getLocalFile();
                parentDir.createDirectory();
            }

            filename += ".flac";
            
            //File file (parentDir.getNonexistentChildFile (filename, ".flac"));
            URL returl;
            
            if (processor.startRecordingToFile(parentDirUrl, filename, returl)) {
                //updateServerStatusLabel("Started recording...");
                lastRecordedFile = returl;
                String filepath;

#if (JUCE_IOS || JUCE_ANDROID)
                showPopTip(TRANS("Started recording output"), 2000, mRecordingButton.get());
#else
                //Timer::callAfterDelay(200, []() {
                //    AccessibilityHandler::postAnnouncement(TRANS("Started recording output"), AccessibilityHandler::AnnouncementPriority::high);
                //});
#endif



                if (processor.getDefaultRecordingOptions() == SonobusAudioProcessor::RecordMix) {

#if (JUCE_IOS)
                    if (lastRecordedFile.isLocalFile()) {
                        filepath = lastRecordedFile.getLocalFile().getRelativePathFrom(File::getSpecialLocation (File::userDocumentsDirectory));
                    } else {
                        filepath = lastRecordedFile.getFileName();
                    }
#elif JUCE_ANDROID
                    filepath = lastRecordedFile.getFileName();
#else
                    if (lastRecordedFile.isLocalFile()) {
                        filepath = lastRecordedFile.getLocalFile().getRelativePathFrom(File::getSpecialLocation (File::userHomeDirectory));
                    } else {
                        filepath = lastRecordedFile.getFileName();
                    }
#endif

                    mRecordingButton->setTooltip(TRANS("Recording audio to: ") + filepath);
                } else 
                {
#if (JUCE_IOS)
                    if (lastRecordedFile.isLocalFile()) {
                        filepath = lastRecordedFile.getLocalFile().getParentDirectory().getRelativePathFrom(File::getSpecialLocation (File::userDocumentsDirectory));
                    } else {
                        filepath = lastRecordedFile.getFileName();
                    }
#elif (JUCE_ANDROID)
                    filepath = lastRecordedFile.getFileName();
#else
                    if (lastRecordedFile.isLocalFile()) {
                        filepath = lastRecordedFile.getLocalFile().getParentDirectory().getRelativePathFrom(File::getSpecialLocation (File::userHomeDirectory));
                    } else {
                        filepath = lastRecordedFile.getFileName();
                    }
#endif
                    mRecordingButton->setTooltip(TRANS("Recording multi-track audio to: ") + filepath);
                }
            }
            else {
                // show error starting record
                String lasterr = processor.getLastErrorMessage();
                showPopTip(lasterr, 0, mRecordingButton.get());
            }
            
            mFileRecordingLabel->setText("", dontSendNotification);
            mRecordingButton->setToggleState(true, dontSendNotification);

        }
    }
    else if (buttonThatWasClicked == mFileBrowseButton.get()) {
        if (mFileChooser.get() == nullptr) {

            SafePointer<SonobusAudioProcessorEditor> safeThis (this);
#if JUCE_ANDROID
            if (getAndroidSDKVersion() < 29) {
                
                if (! RuntimePermissions::isGranted (RuntimePermissions::readExternalStorage))
                {
                    RuntimePermissions::request (RuntimePermissions::readExternalStorage,
                                                 [safeThis] (bool granted) mutable
                                                 {
                        if (granted)
                            safeThis->buttonClicked (safeThis->mFileBrowseButton.get());
                    });
                    return;
                }
            }
#endif
            
            if (ModifierKeys::currentModifiers.isCommandDown()) {
                // file file
                if (mCurrentAudioFile.getFileName().isNotEmpty()) {
                    mCurrentAudioFile.getLocalFile().revealToUser();
                }
                else {
                    if (mCurrOpenDir.getFullPathName().isEmpty()) {
                        mCurrOpenDir = processor.getDefaultRecordingDirectory().getLocalFile();
                        DBG("curr open dir is: " << mCurrOpenDir.getFullPathName());
                    }
                    mCurrOpenDir.revealToUser();
                }
                
            }   
            else {
                openFileBrowser();
            }
                      
        }
    }
    else if (buttonThatWasClicked == mDismissTransportButton.get()) {
        processor.getTransportSource().stop();
        loadAudioFromURL(URL());
        updateLayout();
        resized();
    }
    else if (buttonThatWasClicked == mPlayButton.get()) {
        if (mPlayButton->getToggleState()) {
            processor.getTransportSource().start();
        } else {
            processor.getTransportSource().stop();
        }
        
        commandManager.commandStatusChanged();
    }
    else if (buttonThatWasClicked == mSkipBackButton.get()) {
        processor.getTransportSource().setPosition(0.0);
        mWaveformThumbnail->updateState();
    }
    else if (buttonThatWasClicked == mLoopButton.get()) {

        if (mLoopButton->getToggleState()) {
            int64 lstart, llength;
            processor.getTransportSource().getLoopRange(lstart, llength);
            if (llength == 0 || llength == processor.getTransportSource().getTotalLength()) {
                processor.getTransportSource().setLoopRange(0, processor.getTransportSource().getTotalLength());
                mWaveformThumbnail->updateSelectionFromLoop();
            } else {
                mWaveformThumbnail->setLoopFromSelection();
            }
        }

        processor.getTransportSource().setLooping(mLoopButton->getToggleState());

        mWaveformThumbnail->updateState();
        commandManager.commandStatusChanged();
    }
    else if (buttonThatWasClicked == mFileMenuButton.get()) {
        // show file extra menu
        showFilePopupMenu(mFileMenuButton.get());
    }

    
    else {
        
       
    }
}

void SonobusAudioProcessorEditor::requestRecordDir(std::function<void (URL)> callback)
{
    SafePointer<SonobusAudioProcessorEditor> safeThis (this);

    DBG("Requesting recdir");
    
    File initopendir = mCurrOpenDir;
#if JUCE_ANDROID
    initopendir = File::getSpecialLocation(File::SpecialLocationType::userMusicDirectory);
    // doesn't work
#endif
    
    mFileChooser.reset(new FileChooser(TRANS("Choose a location to store recorded files."),
                                       initopendir,
                                       "",
                                       true, false, getTopLevelComponent()));
    
    
    
    mFileChooser->launchAsync (FileBrowserComponent::openMode | FileBrowserComponent::canSelectDirectories,
                               [safeThis,callback] (const FileChooser& chooser) mutable
                               {
        auto results = chooser.getURLResults();
        if (safeThis != nullptr && results.size() > 0)
        {
            auto url = results.getReference (0);
            
            DBG("Chosen recdir to save in: " <<  url.toString(false));
            
#if JUCE_ANDROID
            auto docdir = AndroidDocument::fromTree(url);
            if (!docdir.hasValue()) {
                docdir = AndroidDocument::fromFile(url.getLocalFile());
            }
            
            if (docdir.hasValue()) {
                AndroidDocumentPermission::takePersistentReadWriteAccess(url);
                if (docdir.getInfo().isDirectory()) {
                    safeThis->processor.setDefaultRecordingDirectory(url);
                }
            }
#else
            if (url.isLocalFile()) {
                File lfile = url.getLocalFile();
                if (lfile.isDirectory()) {
                    safeThis->processor.setDefaultRecordingDirectory(url);
                } else {
                    auto parurl = URL(lfile.getParentDirectory());
                    safeThis->processor.setDefaultRecordingDirectory(parurl);
                }

            }
#endif
            
            if (url.isLocalFile()) {
                safeThis->mCurrOpenDir = url.getLocalFile();
                safeThis->processor.setLastBrowseDirectory(safeThis->mCurrOpenDir.getFullPathName());
            }

            callback(url);
        }
        
        if (safeThis) {
            safeThis->mFileChooser.reset();
        }
                    
    }, nullptr);
}

void SonobusAudioProcessorEditor::openFileBrowser()
{
    SafePointer<SonobusAudioProcessorEditor> safeThis (this);

#if !(JUCE_IOS || JUCE_ANDROID)
    if (mCurrOpenDir.getFullPathName().isEmpty()) {
        mCurrOpenDir = File(processor.getLastBrowseDirectory());
        DBG("curr open dir is: " << mCurrOpenDir.getFullPathName());
        
    }
#endif
    
    mFileChooser.reset(new FileChooser(TRANS("Choose an audio file to open..."),
                                       mCurrOpenDir,
#if (JUCE_IOS || JUCE_MAC)
                                       "*.wav;*.flac;*.aif;*.ogg;*.mp3;*.m4a;*.caf",
#else
                                       "*.wav;*.flac;*.aif;*.ogg;*.mp3",
#endif
                                       true, false, getTopLevelComponent()));
    
    
    
    mFileChooser->launchAsync (FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
                               [safeThis] (const FileChooser& chooser) mutable
                               {
        auto results = chooser.getURLResults();
        if (safeThis != nullptr && results.size() > 0)
        {
            auto url = results.getReference (0);
            
            DBG("Attempting to load from: " <<  url.toString(false));
            
            if (url.isLocalFile()) {
                safeThis->mCurrOpenDir = url.getLocalFile().getParentDirectory();
                safeThis->processor.setLastBrowseDirectory(safeThis->mCurrOpenDir.getFullPathName());
            }

            safeThis->loadAudioFromURL(url);
        }
        
        if (safeThis) {
            safeThis->mFileChooser.reset();
        }
        
        safeThis->mDragDropBg->setVisible(false);    
        
    }, nullptr);
}


void SonobusAudioProcessorEditor::showSaveSettingsPreset()
{
    if (!JUCEApplicationBase::isStandaloneApp()) return;

    SafePointer<SonobusAudioProcessorEditor> safeThis (this);

    File recdir; // = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("SonoBus Setups");
    String * recentsfolder = nullptr;
    if (getLastRecentsFolder) {
        if ((recentsfolder = getLastRecentsFolder()) != nullptr) {
            recdir = File(*recentsfolder);
        }
    }
    // TODO - on iOS we need to give it a name first

    mFileChooser.reset(new FileChooser(TRANS("Choose a location and name to store the setup"),
                                       recdir,
                                       "*.sonobus",
                                       true, false, getTopLevelComponent()));



    mFileChooser->launchAsync (FileBrowserComponent::saveMode | FileBrowserComponent::doNotClearFileNameOnRootChange,
                               [safeThis] (const FileChooser& chooser) mutable
                               {
        auto results = chooser.getURLResults();
        if (safeThis != nullptr && results.size() > 0)
        {
            auto url = results.getReference (0);

            DBG("Chose directory: " <<  url.toString(false));

            if (url.isLocalFile()) {
                File lfile = url.getLocalFile();

                // save settings
                safeThis->saveSettingsToFile(lfile);
            }
        }

        if (safeThis) {
            safeThis->mFileChooser.reset();
        }

    }, nullptr);
}

void SonobusAudioProcessorEditor::showLoadSettingsPreset()
{
    if (!JUCEApplicationBase::isStandaloneApp()) return;

    SafePointer<SonobusAudioProcessorEditor> safeThis (this);

    File recdir; // = File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("SonoBus Setups");
    String * recentsfolder = nullptr;
    if (getLastRecentsFolder) {
        if ((recentsfolder = getLastRecentsFolder()) != nullptr) {
            recdir = File(*recentsfolder);
        }
    }

    mFileChooser.reset(new FileChooser(TRANS("Choose a setup file to load"),
                                       recdir,
                                       "*.sonobus",
                                       true, false, getTopLevelComponent()));



    mFileChooser->launchAsync (FileBrowserComponent::openMode|FileBrowserComponent::canSelectFiles,
                               [safeThis] (const FileChooser& chooser) mutable
                               {
        auto results = chooser.getURLResults();
        if (safeThis != nullptr && results.size() > 0)
        {
            auto url = results.getReference (0);

            DBG("Chose file: " <<  url.toString(false));

            if (url.isLocalFile()) {
                File lfile = url.getLocalFile();

                // load settings
                safeThis->loadSettingsFromFile(lfile);
            }
        }

        if (safeThis) {
            safeThis->mFileChooser.reset();
        }

    }, nullptr);
}

bool SonobusAudioProcessorEditor::loadSettingsFromFile(const File & file)
{
    if (!getAudioDeviceManager || !getAudioDeviceManager()) return false;
    bool retval = true;

    PropertiesFile::Options opts;
    PropertiesFile propfile = PropertiesFile(file, opts);

    if (!propfile.isValidFile()) {
        AlertWindow::showMessageBoxAsync (AlertWindow::WarningIcon,
                                          TRANS("Error while loading"),
                                          TRANS("Couldn't read from the specified file!"));

        return false;
    }

    MemoryBlock data;

    if (propfile.containsKey("filterStateXML")) {
        String filtxml = propfile.getValue ("filterStateXML");
        if (filtxml.isEmpty()) {   // SaveSettingsToFile stores this key as an XML CHILD; getValue on it is empty -> "Invalid setup!"
            if (auto fx = propfile.getXmlValue ("filterStateXML")) filtxml = fx->toString();
        }
        data.replaceWith(filtxml.toUTF8(), filtxml.getNumBytesAsUTF8());
        if (data.getSize() > 0) {
            processor.setStateInformationWithOptions (data.getData(), (int) data.getSize(), false, true, true);
        }
        else {
            DBG("Empty XML filterstate");
            retval = false;
        }
    }
    else {
        if (data.fromBase64Encoding (propfile.getValue ("filterState")) && data.getSize() > 0) {
            processor.setStateInformationWithOptions (data.getData(), (int) data.getSize(), false, true);
        } else {
            retval = false;
        }
    }

    auto deviceManager = getAudioDeviceManager();

    auto savedAudioState = propfile.getXmlValue ("audioSetup");

    if (savedAudioState.get()) {
        std::unique_ptr<AudioDeviceManager::AudioDeviceSetup> prefSetupOptions;
        String preferredDefaultDeviceName;

        // now remove samplerate from saved state if necessary
        // as well as preferredSetupOptions

        if (!((bool)getShouldOverrideSampleRateValue()->getValue())) {
            DBG("NOT OVERRIDING SAMPLERATE");
            if (savedAudioState && savedAudioState->hasAttribute("audioDeviceRate")) {
                savedAudioState->removeAttribute("audioDeviceRate");
            }
            if (prefSetupOptions) {
                prefSetupOptions->sampleRate = 0;
            }
        }



        auto totalInChannels  = processor.getMainBusNumInputChannels();
        auto totalOutChannels = processor.getMainBusNumOutputChannels();

        deviceManager->initialise (totalInChannels,
                                   totalOutChannels,
                                   savedAudioState.get(),
                                   true,
                                   preferredDefaultDeviceName,
                                   prefSetupOptions.get());
    }

    if (!retval) {
        AlertWindow::showMessageBoxAsync (AlertWindow::WarningIcon,
                                          TRANS("Error while loading"),
                                          TRANS("Invalid setup!"));
    }

    updateState();
    updateLayout();
    resized();

    addToRecentsSetups(file);

    return retval;
}

void SonobusAudioProcessorEditor::addToRecentsSetups(const File & file)
{
    if (getRecentSetupFiles && getRecentSetupFiles()) {
        auto recents = getRecentSetupFiles();
        auto fname = file.getFullPathName();
        if (auto index = recents->indexOf(fname) >= 0) {
            // move it to the end (most recent)
            recents->move(index, recents->size()-1);
        }
        else {
            recents->add(fname);

            // limit it to 12, remove from front (oldest)
            if (recents->size() > 12) {
                recents->remove(0);
            }
        }

        // force regen of file menu
        if (menuBarModel) {
            menuBarModel->menuItemsChanged();
        }
    }

    if (getLastRecentsFolder) {
        if (auto * recentsfolder = getLastRecentsFolder()) {
            *recentsfolder = file.getParentDirectory().getFullPathName();
        }
    }

}


bool SonobusAudioProcessorEditor::saveSettingsToFile(const File & file)
{
    if (!getAudioDeviceManager || !getAudioDeviceManager()) return false;

    bool usexmlstate = true;

    MemoryBlock data;
    processor.getStateInformationWithOptions(data, false, true, usexmlstate);

    PropertiesFile::Options opts;
    PropertiesFile propfile = PropertiesFile(file, opts);

    std::unique_ptr<XmlElement> xml (getAudioDeviceManager()->createStateXml());
    propfile.setValue ("audioSetup", xml.get());

    if (usexmlstate) {
        std::unique_ptr<XmlElement> filtxml = juce::parseXML(String::createStringFromData(data.getData(), (int)data.getSize()));
        if (filtxml) {
            propfile.setValue ("filterStateXML", filtxml.get());
        } else {
            // toXmlString can come out malformed (duplicate <SonoBusAoO> blocks), so the parse fails and the file
            // would hold no plugin state ("Invalid setup!" on load) while the audio setup still applies. Same
            // fallback as the main settings file: store the binary state instead.
            MemoryBlock bin;
            processor.getStateInformationWithOptions(bin, false, true, false);
            propfile.setValue ("filterState", bin.toBase64Encoding());
            propfile.removeValue ("filterStateXML");
        }
    } else {
        propfile.setValue ("filterState", data.toBase64Encoding());
    }

    if (!propfile.save()) {

        AlertWindow::showMessageBoxAsync (AlertWindow::WarningIcon,
                                          TRANS("Error while saving"),
                                          TRANS("Couldn't write to the specified file!"));

        return false;
    }

    addToRecentsSetups(file);

    return true;
}



void SonobusAudioProcessorEditor::updateSliderSnap()
{
    // set level slider snap to mouse property based on processor state and size of slider
    auto snap = processor.getSlidersSnapToMousePosition();

    int minsize = 60;

    std::function<void(Slider *)> snapset = [&](Slider * slider){
        slider->setSliderSnapsToMousePosition(slider->getWidth() > minsize && snap);
    };

    //snapset(mInGainSlider.get());
    snapset(mOutGainSlider.get());
    snapset(mDrySlider.get());
    //snapset(mOptionsDefaultLevelSlider.get());

    mPeerContainer->applyToAllSliders(snapset);
    mInputChannelsContainer->applyToAllSliders(snapset);
}


void SonobusAudioProcessorEditor::applyUiScale(float scale)
{
    processor.setLastUiScale(scale);
    if (JUCEApplicationBase::isStandaloneApp()) Desktop::getInstance().setGlobalScaleFactor(scale);
    commandManager.commandStatusChanged();
}

void SonobusAudioProcessorEditor::handleURL(const String & urlstr)
{
    URL url(urlstr);
    if (url.isWellFormed()) {
        if (currConnected && currGroup.isNotEmpty()) {
            AlertWindow::showMessageBoxAsync(AlertWindow::InfoIcon, TRANS("Already in a stage"),
                                             TRANS("Disconnect from this stage, then open the link again."));
            return;
        }
        if (!currConnected || currGroup.isEmpty()) {
            if (mConnectView->handleSonobusURL(url)) {

                // connect immediately
                connectWithInfo(currConnectionInfo);

                //showConnectPopup(true);
                // switch to group page
                //mConnectTab->setCurrentTabIndex(mConnectTab->getNumTabs() > 2 ? 1 : 0);
                //updateServerStatusLabel(TRANS("Filled in Stage from link! Press 'Connect to Stage' to join..."), false);
            }
        }
    }
}

bool SonobusAudioProcessorEditor::loadAudioFromURL(const URL & fileurl)
{
    bool ret = false;

    if (processor.loadURLIntoTransport (fileurl)) {
        processor.getTransportSource().setLooping(mLoopButton->getToggleState());
        ret = true;
    }

    updateTransportWithURL(fileurl);

    return ret;
}

bool SonobusAudioProcessorEditor::updateTransportWithURL(const URL & fileurl)
{
    bool ret = false;

    mCurrentAudioFile = URL(fileurl);

    if (!mCurrentAudioFile.isEmpty()) {
        updateLayout();
        resized();
        ret = true;
    }

    updateTransportState();

    //zoomSlider.setValue (0, dontSendNotification);

    mWaveformThumbnail->setURL (mCurrentAudioFile);
    commandManager.commandStatusChanged();
    return ret;
}


// XXX
void SonobusAudioProcessorEditor::connectWithInfo(const AooServerConnectionInfo & info, bool allowEmptyGroup, bool copyInfoOnly)
{
    currConnectionInfo = info;

    if (!copyInfoOnly) {
        mConnectView->connectWithInfo(currConnectionInfo, allowEmptyGroup);
    }
}




void SonobusAudioProcessorEditor::showMetConfig(bool flag)
{
    
    if (flag && metCalloutBox == nullptr) {
        
        auto wrap = std::make_unique<Viewport>();

        Component* dw = this; 
        
#if JUCE_IOS || JUCE_ANDROID
        int defWidth = 250;
        const int defHeight = 96;
#else
        int defWidth = 230; 
        const int defHeight = 86;
#endif
        // Wide enough for the knob captions and the sync buttons whole
        int metNeed = 0;
        for (auto & item : metBox.items) metNeed += (int) std::ceil(item.minWidth + item.margin.left + item.margin.right);
        defWidth = jmax(defWidth, metNeed);
        
        wrap->setSize(jmin(defWidth, dw->getWidth() - 20), jmin(defHeight, dw->getHeight() - 24));
        
        
        mMetContainer->setBounds(Rectangle<int>(0,0,defWidth,defHeight));
        
        wrap->setViewedComponent(mMetContainer.get(), false);
        mMetContainer->setVisible(true);
        
        metBox.performLayout(mMetContainer->getLocalBounds());
        
        
        Rectangle<int> bounds =  dw->getLocalArea(nullptr, mMetConfigButton->getScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        metCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(metCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }

        mMetTempoSlider->grabKeyboardFocus();

    }
    else {
        // dismiss it
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(metCalloutBox.get())) {
            box->dismiss();
            metCalloutBox = nullptr;
        }
    }
}

void SonobusAudioProcessorEditor::showEffectsConfig(bool flag)
{
    
    if (flag && effectsCalloutBox == nullptr) {
        
        auto wrap = std::make_unique<Viewport>();

        
        Component* dw = this; 
        
#if JUCE_IOS || JUCE_ANDROID
        int defWidth = 260; 
        const int defHeight = 154;
#else
        int defWidth = 260; 
        const int defHeight = 135;
#endif
        // Wide enough for every knob caption and the reverb style name whole
        int knobNeed = 0, headNeed = 0;
        for (auto & item : reverbKnobBox.items) knobNeed += (int) std::ceil(item.minWidth + item.margin.left + item.margin.right);
        for (auto & item : reverbCheckBox.items) headNeed += (int) std::ceil(item.minWidth + item.margin.left + item.margin.right);
        defWidth = jmax(defWidth, knobNeed, headNeed);
        
        wrap->setSize(jmin(defWidth, dw->getWidth() - 20), jmin(defHeight, dw->getHeight() - 24));
        
        
        mEffectsContainer->setBounds(Rectangle<int>(0,0,defWidth,defHeight));
        
        wrap->setViewedComponent(mEffectsContainer.get(), false);
        mEffectsContainer->setVisible(true);
        
        effectsBox.performLayout(mEffectsContainer->getLocalBounds());

        auto headbgbounds = mReverbEnabledButton->getBounds().withRight(mReverbModelChoice->getRight()).expanded(2);
        mReverbHeaderBg->setRectangle (headbgbounds.toFloat());

        
        Rectangle<int> bounds =  dw->getLocalArea(nullptr, mEffectsButton->getScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        effectsCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(effectsCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }

        mReverbEnabledButton->grabKeyboardFocus();
    }
    else {
        // dismiss it
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(effectsCalloutBox.get())) {
            box->dismiss();
            effectsCalloutBox = nullptr;
        }
    }
}


void SonobusAudioProcessorEditor::showPatchbay(bool flag)
{
    if (!mPatchMatrixView) {
        mPatchMatrixView = std::make_unique<PatchMatrixView>(processor);
    }
    
    if (flag && patchbayCalloutBox == nullptr) {
        
        auto wrap = std::make_unique<Viewport>();

        Component* dw = this;
        
        // calculate based on how many peers we have
        auto prefbounds = mPatchMatrixView->getPreferredBounds();
        const int defWidth = prefbounds.getWidth(); 
        const int defHeight = prefbounds.getHeight();
        
        wrap->setSize(jmin(defWidth + 8, dw->getWidth() - 20), jmin(defHeight + 8, dw->getHeight() - 24));
                
        mPatchMatrixView->setBounds(Rectangle<int>(0,0,defWidth,defHeight));
        
        wrap->setViewedComponent(mPatchMatrixView.get(), false);
        
        mPatchMatrixView->updateGridLayout();
        mPatchMatrixView->updateGrid();
        
        Rectangle<int> bounds =  dw->getLocalArea(nullptr, mPatchbayButton->getScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        patchbayCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(patchbayCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }
    }
    else {
        // dismiss it
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(patchbayCalloutBox.get())) {
            box->dismiss();
            patchbayCalloutBox = nullptr;
        }
    }
}

void SonobusAudioProcessorEditor::showLatencyMatchView(bool show)
{
    if (show && latmatchCalloutBox == nullptr) {

        auto wrap = std::make_unique<Viewport>();

        Component* dw = this;

#if JUCE_IOS || JUCE_ANDROID
        const int defWidth = 260;
        const int defHeight = 250;
#else
        const int defWidth = 260;
        const int defHeight = 300;
#endif

        if (!mLatMatchView) {
            mLatMatchView = std::make_unique<LatencyMatchView>(processor);
        }


        wrap->setSize(jmin(defWidth, dw->getWidth() - 20), jmin(defHeight, dw->getHeight() - 24));


        mLatMatchView->setBounds(Rectangle<int>(0,0,defWidth,defHeight));

        wrap->setViewedComponent(mLatMatchView.get(), false);
        mLatMatchView->setVisible(true);

        mLatMatchView->startLatMatchProcess();


        Rectangle<int> bounds =  dw->getLocalArea(nullptr, linkArrowScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        latmatchCalloutBox = & SonoCallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false, [this](const Component * comp) {
            if (comp == mMainLinkButton.get()) return false;
            return true;
        });
        if (auto * box = dynamic_cast<SonoCallOutBox*>(latmatchCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }
    }
    else {
        // dismiss it
        if (auto * box = dynamic_cast<SonoCallOutBox*>(latmatchCalloutBox.get())) {
            box->dismiss();
            latmatchCalloutBox = nullptr;
        }
    }
}

void SonobusAudioProcessorEditor::showVDONinjaView(bool show, bool fromVideoButton)
{
    if (show && vdoninjaViewCalloutBox == nullptr) {

        auto wrap = std::make_unique<Viewport>();

        Component* dw = this;

#if JUCE_IOS || JUCE_ANDROID
        const int defWidth = 320;
        const int defHeight = 350;
#else
        const int defWidth = 500;
        const int defHeight = 315;
#endif

        if (!mVDONinjaView) {
            mVDONinjaView = std::make_unique<VDONinjaView>(processor);
        }


        int prefwidth = jmin(defWidth, dw->getWidth() - 10);
        
        // size it once, then get min height out of it
        mVDONinjaView->setBounds(Rectangle<int>(0,0,prefwidth,defHeight));

        auto useheight = mVDONinjaView->getMinimumContentBounds().getHeight() + mVDONinjaView->getMinimumHeaderBounds().getHeight();
        auto usewidth = std::max(prefwidth, mVDONinjaView->getMinimumContentBounds().getWidth());

        mVDONinjaView->setBounds(Rectangle<int>(0,0, usewidth,useheight));

        wrap->setViewedComponent(mVDONinjaView.get(), false);
        mVDONinjaView->updateState();
        mVDONinjaView->setVisible(true);

        wrap->setSize(usewidth, jmin(useheight, dw->getHeight() - 24));

        Rectangle<int> bounds =  dw->getLocalArea(nullptr, fromVideoButton ? mVideoButton->getScreenBounds() : linkArrowScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        vdoninjaViewCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(vdoninjaViewCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }
    }
    else {
        // dismiss it
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(vdoninjaViewCalloutBox.get())) {
            box->dismiss();
            vdoninjaViewCalloutBox = nullptr;
        }
    }
}

void SonobusAudioProcessorEditor::showSuggestGroupView(bool show)
{
    if (show && suggestNewGroupViewCalloutBox == nullptr) {

        auto wrap = std::make_unique<Viewport>();

        Component* dw = this;

#if JUCE_IOS || JUCE_ANDROID
        const int defWidth = 280;
        const int defHeight = 360;
#else
        const int defWidth = 260;
        const int defHeight = 360;
#endif

        if (!mSuggestNewGroupView) {
            mSuggestNewGroupView = std::make_unique<SuggestNewGroupView>(processor);

            mSuggestNewGroupView->connectToGroup = [this] (const String & group, const String & groupPass, bool isPublic) {
                currConnectionInfo.groupName = group;
                currConnectionInfo.groupPassword = groupPass;
                currConnectionInfo.groupIsPublic = isPublic;
                connectWithInfo(currConnectionInfo);
            };
        }


        wrap->setSize(jmin(defWidth, dw->getWidth() - 20), jmin(defHeight, dw->getHeight() - 24));


        mSuggestNewGroupView->setBounds(Rectangle<int>(0,0,defWidth,defHeight));

        wrap->setViewedComponent(mSuggestNewGroupView.get(), false);
        mSuggestNewGroupView->setVisible(true);

        mSuggestNewGroupView->updatePeerRows(true);

        Rectangle<int> bounds =  dw->getLocalArea(nullptr, linkArrowScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        suggestNewGroupViewCalloutBox = & SonoCallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false, [this](const Component * comp) {
            if (comp == mMainLinkButton.get()) return false;
            return true;
        });
        if (SonoCallOutBox * box = dynamic_cast<SonoCallOutBox*>(suggestNewGroupViewCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }
    }
    else {
        // dismiss it
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(suggestNewGroupViewCalloutBox.get())) {
            box->dismiss();
            suggestNewGroupViewCalloutBox = nullptr;
        }
    }
}


// Test aid: stages | close | shot <name> | join <stage> | password <text> | answer <0|1> | touch | stat
void SonobusAudioProcessorEditor::runUiCommand()
{
    const File f = mUiCmdDir.getChildFile("cmd.txt");
    if (! f.existsAsFile()) return;
    const String line = f.loadFileAsString().trim();
    f.deleteFile();
    const String verb = line.upToFirstOccurrenceOf(" ", false, false), arg = line.fromFirstOccurrenceOf(" ", false, false).trim();
    auto save = [this](Component & c, const String & name) {
        const File out = mUiCmdDir.getChildFile(name + ".png");
        out.deleteFile();
        FileOutputStream os(out);
        if (os.openedOk()) PNGImageFormat().writeImageToStream(c.createComponentSnapshot(c.getLocalBounds(), true, 1.0f), os);
    };
    auto * modal = ModalComponentManager::getInstance()->getModalComponent(0);
    auto * list = mConnectView->getStagesView();
    String out = "ok";
    if (verb == "stages") buttonClicked(mStagesButton.get());
    else if (verb == "close") showConnectPopup(false);
    else if (verb == "shot") { save(*this, arg); if (modal != nullptr) save(*modal, arg + "-dialog"); }
    else if (verb == "join") out = list->joinByName(arg) ? "asked" : "no such stage";
    else if (verb == "password") { auto * aw = dynamic_cast<AlertWindow*>(modal); if (aw != nullptr && aw->getTextEditor("pw") != nullptr) aw->getTextEditor("pw")->setText(arg); else out = "no password dialog"; }
    else if (verb == "answer") { if (modal != nullptr) modal->exitModalState(arg.getIntValue()); else out = "no dialog"; }
    else if (verb == "touch") list->touched();
    else if (verb == "tab") { showConnectPopup(true); mConnectView->showTabForTest(arg.getIntValue()); }
    else if (verb == "size") { if (auto * top = getTopLevelComponent()) top->setSize(arg.upToFirstOccurrenceOf(" ", false, false).getIntValue(), arg.fromFirstOccurrenceOf(" ", false, false).getIntValue()); }
    else if (verb == "leave") { if (processor.isConnectedToServer()) buttonClicked(mConnectButton.get()); }
    else if (verb == "rename") { mMainUserLabel->setText(arg, dontSendNotification); mainNameEdited(); out = "now " + processor.getShownUsername(); }
    else if (verb == "say") { if (mChatView) mChatView->sendTextForTest(arg); }
    else if (verb == "chatshot") { if (mChatView) save(*mChatView, arg); }
    else if (verb != "stat") out = "unknown command";
    mUiCmdDir.getChildFile("log.txt").appendText(Time::getCurrentTime().toString(false, true) + " | " + line + " | " + out
        + " | stage '" + processor.getCurrentJoinedGroup() + "' port " + String(processor.getServerPortAsTyped())
        + " | button " + (mStagesButton->isVisible() ? "shown" : "hidden") + ", list " + (mConnectView->isVisible() ? "open" : "closed")
        + ", dialog " + (modal != nullptr ? "open" : "none") + " | " + list->counters() + "\n");
}

void SonobusAudioProcessorEditor::showConnectPopup(bool flag)
{
    if (flag) {
        mConnectView->toFront(true);

        mConnectView->updateState();

        const bool inStage = processor.isConnectedToServer() && processor.getCurrentJoinedGroup().isNotEmpty();
        mConnectView->setBrowseOnly(inStage);
        mConnectView->showStagesTab();   // the window always opens on Stages

        mConnectView->setVisible(true);

        mConnectView->grabInitialFocus();
    }
    else {
        mConnectView->setVisible(false);
        refreshMainInstrument();
    }
}

void SonobusAudioProcessorEditor::refreshMainInstrument()
{
    if (mMainInstrumentCombo && ! mMainInstrumentCombo->hasKeyboardFocus(true)) {
        mMainInstrumentCombo->setText(processor.getCurrentInstrument(), dontSendNotification);
        fitTopBandToText();
    }
}

// Your name under the stage name, typed in place like the instrument: on a stage it renames live, same as the
// Connect panel's name field; an empty or unchanged entry puts the shown name back.
void SonobusAudioProcessorEditor::mainNameEdited()
{
    const String typed = mMainUserLabel->getText().trim().substring(0, SonobusAudioProcessor::kMaxUserNameLength).trim();
    const String shown = processor.getShownUsername();
    if (typed.isEmpty() || typed == shown || mConnectView == nullptr || !processor.isConnectedToServer()) {
        mMainUserLabel->setText(shown, dontSendNotification);
        return;
    }
    mConnectView->nameCommitted(typed);
    currConnectionInfo.userName = processor.getShownUsername();
    mMainUserLabel->setText(currConnectionInfo.userName, dontSendNotification);
    fitTopBandToText();
}

void SonobusAudioProcessorEditor::fitTopBandToText()
{
    if (! mMainGroupLabel || ! mMainUserLabel || ! mMainInstrumentCombo || ! mMainPeerLabel) return;
    const String text = mMainGroupLabel->getText() + "\n" + mMainUserLabel->getText() + "\n" + mMainInstrumentCombo->getText()
                        + "\n" + String(mMainPeerLabel->getText().length());
    if (text == mTopBandText) return;
    updateLayout();   // stores the text
    resized();
}


void SonobusAudioProcessorEditor::sliderValueChanged (Slider* slider)
{
}

void SonobusAudioProcessorEditor::mouseDown (const MouseEvent& event) 
{
    
    if (event.eventComponent == mSettingsButton.get()) {
        settingsWasShownOnDown = settingsCalloutBox != nullptr || (Time::getMillisecondCounter() < settingsClosedTimestamp + 500);

        if (!settingsWasShownOnDown) {
          //  showOrHideSettings();
        }
    }
    else if (titleClickHit(event)) {
        settingsWasShownOnDown = settingsCalloutBox != nullptr;
        settingsClosedTimestamp = 0; // reset on a down
        if (settingsWasShownOnDown) {
            showSettings(false);
        }
    }
    else if (event.eventComponent == inputMeter.get()) {
        inputMeter->clearClipIndicator(-1);
        outputMeter->clearClipIndicator(-1);
        inputMeter->clearMaxLevelDisplay(-1);
        outputMeter->clearMaxLevelDisplay(-1);
        mPeerContainer->clearClipIndicators();
        if (mInputChannelsContainer) {
            mInputChannelsContainer->clearClipIndicators();
        }
    }
    else if (event.eventComponent == outputMeter.get()) {
        outputMeter->clearClipIndicator(-1);
        inputMeter->clearClipIndicator(-1);
        inputMeter->clearMaxLevelDisplay(-1);
        outputMeter->clearMaxLevelDisplay(-1);
        mPeerContainer->clearClipIndicators();
        if (mInputChannelsContainer) {
            mInputChannelsContainer->clearClipIndicators();
        }
    }
    else if (event.eventComponent == mMainPushToTalkButton.get()) {
        // mute others/recv, send self
        if (mMainPushToTalkButton->isEnabled()) {
            mPushToTalkWasMuted = processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainSendMute)->getValue() > 0;
            processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainRecvMute)->setValueNotifyingHost(1.0);            
            processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainSendMute)->setValueNotifyingHost(0.0);
        }
    }
}

// The title opens Settings from its words only, not from the empty space after them.
bool SonobusAudioProcessorEditor::titleClickHit (const MouseEvent& event)
{
    if (event.eventComponent == mTitleImage.get()) return true;
    if (event.eventComponent != mTitleLabel.get()) return false;
    return event.x <= SbTextFit::labelWidth(*mTitleLabel);
}

void SonobusAudioProcessorEditor::mouseUp (const MouseEvent& event)
{
    if (titleClickHit(event)) {
        if (Time::getMillisecondCounter() > settingsClosedTimestamp + 1000) {
            // only show if it wasn't just dismissed
            showSettings(true);
        }
    }
    else if (event.eventComponent == mMainPushToTalkButton.get()) {
        if (mMainPushToTalkButton->isEnabled()) {
            // back to mute self, hear others
            processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainSendMute)->setValueNotifyingHost(mPushToTalkWasMuted ? 1.0 : 0.0);            
            processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainRecvMute)->setValueNotifyingHost(0.0);
        }
    }
    else if (event.eventComponent == mTopologyModeLabel.get() && event.mods.isPopupMenu()) {
        if (processor.getNetworkTopologyMode() == SonobusAudioProcessor::NetworkTopologyHostedMix) {
            SystemClipboard::copyTextToClipboard(processor.getHostedControlDiagnosticsStructuredJson());
            showPopTip(TRANS("Hosted diagnostics JSON copied to clipboard."), 2200, mTopologyModeLabel.get(), 280);
        }
    }
    else if (event.eventComponent == mReverbTitleLabel.get()) {
        mReverbEnabledButton->setToggleState(!mReverbEnabledButton->getToggleState(), sendNotification);
    }
}

void SonobusAudioProcessorEditor::componentVisibilityChanged (Component& component)
{
    //if (&component == mSettingsTab.get()) {
    //    DebugLogC("setting vis changed: %d", component.isVisible());
    //}

    if (&component == mChatView.get()) {
        if (!mChatView->isVisible() && mChatWasVisible) {
            if (!mChatOverlay && mChatShowDidResize) {
                // reduce size
                int newwidth = getWidth() - mChatView->getWidth();
                sbOwnSize(*this, newwidth, getHeight(), "side panel closed");
                //mChatShowDidResize = false;
            } else {
                resized();
            }
        }

        mChatWasVisible = mChatView->isVisible();
        //mChatButton->setToggleState(mChatWasVisible, dontSendNotification);
        processor.setLastChatShown(mChatWasVisible);

        mAboutToShowChat = false;
    }
    else if (&component == mSoundboardView.get()) {
        if (!mSoundboardView->isVisible() && mSoundboardWasVisible) {
            if (mSoundboardShowDidResize) {
                // reduce size
                int newwidth = getWidth() - mSoundboardView->getWidth();
                sbOwnSize(*this, newwidth, getHeight(), "side panel closed");
            } else {
                resized();
            }
        }

        mSoundboardWasVisible = mSoundboardView->isVisible();
        processor.setLastSoundboardShown(mSoundboardWasVisible);
        mAboutToShowSoundboard = false;
    }
    else if (&component == mConnectView.get()) {
        mTopLevelContainer->setEnabled(!mConnectView->isVisible());
        if (!mConnectView->isVisible()) {
            // focus on main connect button
            mConnectButton->grabKeyboardFocus();
        }
    }

}

void SonobusAudioProcessorEditor::componentMovedOrResized (Component& component, bool wasmoved, bool wasresized)
{
    if (&component == mChatView.get()) {
        if (mChatView->isVisible()) {
            if (!mIgnoreResize) {
                processor.setLastChatWidth(mChatView->getWidth());   // set by the user, not by the layout
                resized();
            }
        }
    }
    else if (&component == mSoundboardView.get()) {
        if (mSoundboardView->isVisible()) {
            processor.setLastSoundboardWidth(mSoundboardView->getWidth());
            if (!mIgnoreResize) {
                resized();
            }
        }
    }
}


void SonobusAudioProcessorEditor::componentParentHierarchyChanged (Component& component)
{
    if (&component == mOptionsView.get()) {
        if (component.getParentComponent() == nullptr) {
            DBG("setting parent changed: " << (uint64) component.getParentComponent());
            settingsClosedTimestamp = Time::getMillisecondCounter();
        }
    }
}

std::unique_ptr<ComponentTraverser> SonobusAudioProcessorEditor::createKeyboardFocusTraverser()
{
    return std::make_unique<SonoAccessibility::ScrollingKeyboardFocusTraverser>();
}

bool SonobusAudioProcessorEditor::keyPressed (const KeyPress & key)
{
    DBG("Got key: " << key.getTextCharacter() << "  isdown: " << (key.isCurrentlyDown() ? 1 : 0) << " keycode: " << key.getKeyCode() << " pcode: " << (int)'p');

    mAltReleaseShouldAct = false; // reset alt check
    bool gotone = false;

    // Ctrl+Alt+Shift+P: speak ping and latency. Also handled here, in case the key reaches the window without
    // going through the command's key mapping.
    if (key == KeyPress('p', ModifierKeys(ModifierKeys::commandModifier | ModifierKeys::altModifier | ModifierKeys::shiftModifier), 0)
        && !processor.getDisableKeyboardShortcuts()) {
        commandManager.invokeDirectly(SonobusCommands::SpeakConnectionStatus, false);
        return true;
    }

    // Only plain T: don't trigger push-to-talk on Ctrl/Alt/Cmd + T, which screen readers
    // and other software use as their own shortcuts.
    const auto mods = ModifierKeys::getCurrentModifiers();
    const bool plainKey = !(mods.isCtrlDown() || mods.isAltDown() || mods.isCommandDown());

    if (plainKey && key.isKeyCurrentlyDown('T') && !processor.getDisableKeyboardShortcuts()) {
        if (!mPushToTalkKeyDown) {
            DBG("T press");
            // mute others, send self
            mPushToTalkWasMuted = processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainSendMute)->getValue() > 0;
            processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainRecvMute)->setValueNotifyingHost(1.0);
            processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainSendMute)->setValueNotifyingHost(0.0);
            mPushToTalkKeyDown = true;
        }
        gotone = true;
    }
    else if (key.isKeyCode(KeyPress::escapeKey)) {
        DBG("ESCAPE pressed");
        if (mConnectView->isVisible()) {
            mConnectView->escapePressed();
            gotone = true;
        }
    }
    else if (mConnectView->isVisible() && mConnectView->connectKeyPressed(key)) {
        gotone = true;   // tab-switch keys while the focus sits outside the Connect window
    }
    else if (mConnectView->isVisible() && key.isKeyCode(KeyPress::tabKey)
             && ! mConnectView->isParentOf(Component::getCurrentlyFocusedComponent())) {
        mConnectView->focusFirstInTab();   // the main window behind it takes no Tab stops
        gotone = true;
    }

    // Soundboard hotkeys.
    gotone = gotone || mSoundboardView->processKeystroke(key);

    return gotone;
}

bool SonobusAudioProcessorEditor::keyStateChanged (bool isKeyDown)
{
    bool pttdown = KeyPress::isKeyCurrentlyDown('T');
    
    if (!pttdown && mPushToTalkKeyDown) {
        // release
        DBG("T release");
        // mute self again, send to others
        processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainSendMute)->setValueNotifyingHost(mPushToTalkWasMuted ? 1.0 : 0.0);
        processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainRecvMute)->setValueNotifyingHost(0.0);            
        mPushToTalkKeyDown = false;
        return true;
    }

#if 0
    if (!mAltReleaseIsPending && ModifierKeys::currentModifiers.isAltDown()) {
        DBG("Alt down");
        mAltReleaseIsPending = true;
        mAltReleaseShouldAct = true;
    }
    else if (mAltReleaseIsPending && !ModifierKeys::currentModifiers.isAltDown()) {
        DBG("Alt release");
        mAltReleaseIsPending = false;
        // on windows focus menubar
#if (JUCE_WINDOWS || JUCE_LINUX)
        if (mAltReleaseShouldAct && mMenuBar) {
            if (mMenuBar->hasKeyboardFocus(true)) {
                PopupMenu::dismissAllActiveMenus();
            }
            else {
                mMenuBar->grabKeyboardFocus();
                mMenuBar->showMenu(0);
            }
        }
#endif
        mAltReleaseShouldAct = false;
    }
#endif

    return pttdown;
}


void SonobusAudioProcessorEditor::showSettings(bool flag)
{
    DBG("Got settings click");

    if (flag && settingsCalloutBox == nullptr) {
        
        //Viewport * wrap = new Viewport();
        
        Component* dw = this; 
        
#if JUCE_IOS || JUCE_ANDROID
        int defWidth = 320;
        int defHeight = 420;
#else
        int defWidth = 560;    // wide enough for whole device and channel names (capped to the window below)
        int defHeight = 400;
#endif
        

        bool firsttime = false;
        if (!mOptionsView) {
            mOptionsView = std::make_unique<OptionsView>(processor, getAudioDeviceManager);
            mOptionsView->getShouldOverrideSampleRateValue = getShouldOverrideSampleRateValue;
            mOptionsView->getShouldCheckForNewVersionValue = getShouldCheckForNewVersionValue;
            mOptionsView->getAllowBluetoothInputValue = getAllowBluetoothInputValue;
            mOptionsView->updateSliderSnap = [this]() {  updateSliderSnap();  };
            mOptionsView->setupLocalisation = [this](const String & lang) {  return setupLocalisation(lang);  };
            mOptionsView->saveSettingsIfNeeded = [this]() {  if (saveSettingsIfNeeded) saveSettingsIfNeeded();  };
            mOptionsView->updateKeybindings = [this]() {  updateUseKeybindings();  };

            mOptionsView->addComponentListener(this);
            firsttime = true;
        }


        auto prefbounds = mOptionsView->getPreferredContentBounds();

        defHeight = prefbounds.getHeight();

        defWidth = jmin(defWidth + 8, dw->getWidth() - 30);
        defHeight = jmin(defHeight + 8, dw->getHeight() - 90); // 24


        auto wrap = std::make_unique<Component>();

        wrap->addAndMakeVisible(mOptionsView.get());

        mOptionsView->setBounds(Rectangle<int>(0,0,defWidth,defHeight));

        wrap->setSize(defWidth,defHeight);

        updateOptionsState();
        
       
        Rectangle<int> bounds =  dw->getLocalArea(nullptr, mTitleLabel->getScreenBounds().reduced(10));
        DBG("callout bounds: " << bounds.toString());
        settingsCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(settingsCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
            box->setTitle(TRANS("Settings"));
            // When settings close, put keyboard focus back on the Settings button
            SonoAccessibility::returnFocusWhenClosed(*box, *mSettingsButton);
        }

        settingsClosedTimestamp = 0;


#if JUCE_WINDOWS
        if (firsttime && JUCEApplicationBase::isStandaloneApp() && getAudioDeviceManager())
        {
            mOptionsView->showWarnings();
        }
#endif


        mOptionsView->grabInitialFocus();

    }
    else {
        // dismiss it
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(settingsCalloutBox.get())) {
            box->dismiss();
            settingsCalloutBox = nullptr;
        }
    }
}

void SonobusAudioProcessorEditor::showMonitorDelayView(bool flag)
{
    if (flag && monDelayCalloutBox == nullptr) {

        auto wrap = std::make_unique<Viewport>();

        Component* dw = this;

#if JUCE_IOS || JUCE_ANDROID
        int defWidth = 230;
        int defHeight = 96;
#else
        int defWidth = 210;
        int defHeight = 86;
#endif

        if (!mMonitorDelayView) {
            mMonitorDelayView = std::make_unique<MonitorDelayView>(processor);
        }

        auto minbounds = mMonitorDelayView->getMinimumContentBounds();
        defWidth = minbounds.getWidth();
        defHeight = minbounds.getHeight();


        int extrawidth = 0;
        if (defHeight > dw->getHeight() - 24) {
            extrawidth = wrap->getScrollBarThickness() + 1;
        }

        wrap->setSize(jmin(defWidth + extrawidth, dw->getWidth() - 10), jmin(defHeight, dw->getHeight() - 24));


        mMonitorDelayView->setBounds(Rectangle<int>(0,0,defWidth,defHeight));

        //mMonitorDelayView->updateParams();

        wrap->setViewedComponent(mMonitorDelayView.get(), false);
        mMonitorDelayView->setVisible(true);

        Rectangle<int> bounds =  dw->getLocalArea(nullptr, mMonDelayButton->getScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        monDelayCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(monDelayCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }
    }
    else {
        // dismiss it
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(monDelayCalloutBox.get())) {
            box->dismiss();
            monDelayCalloutBox = nullptr;
        }
    }
}


void SonobusAudioProcessorEditor::updateState(bool rebuildInputChannels)
{

    currConnected = processor.isConnectedToServer();
    currGroup = processor.getCurrentJoinedGroup();

    if (currConnected && currGroup.isNotEmpty()) {
        mConnectButton->setButtonText(TRANS("Disconnect"));
        mConnectButton->setTextJustification(Justification::centredTop);
        mConnectButton->setToggleState(true, dontSendNotification);
    }
    else {
        mConnectButton->setButtonText(TRANS("Connect..."));
        mConnectButton->setToggleState(false, dontSendNotification);
        
        mPeerContainer->resetPendingUsers();
    }

    {
        const bool inStage = currConnected && currGroup.isNotEmpty();
        mConnectView->setBrowseOnly(inStage);
        if (mStagesButton->isVisible() != inStage) {
            mStagesButton->setVisible(inStage);
            updateLayout();
            resized();
        }
    }

    if (mRecordingButton) {
        mRecordingButton->setToggleState(processor.isRecordingToFile(), dontSendNotification);
    }

    mReverbModelChoice->setSelectedId(processor.getMainReverbModel(), dontSendNotification);
    mEffectsButton->setToggleState(processor.getMainReverbEnabled(), dontSendNotification);


    if (mReverbEnabledButton->getToggleState()) {
        mReverbHeaderBg->setFill(Colour::fromFloatRGBA(0.2f, 0.5f, 0.7f, 0.5f));                
    } else {
        mReverbHeaderBg->setFill(Colour(0xff2a2a2a));
    }

    mReverbEnabledButton->setAlpha(mReverbEnabledButton->getToggleState() ? 1.0 : 0.5);

    int sendchval = (int) processor.getSendChannels();
    mSendChannelsChoice->setSelectedId(sendchval, dontSendNotification);


    if (sendchval > 0) {
        inputMeter->setFixedNumChannels(sendchval);
    } else {
        //inputMeter->setFixedNumChannels(processor.getMainBusNumInputChannels());
        inputMeter->setFixedNumChannels(processor.getActiveSendChannelCount());
    }

    if (rebuildInputChannels) {
        mInputChannelsContainer->rebuildChannelViews();
    }
    
    bool sendmute = processor.getValueTreeState().getParameter(SonobusAudioProcessor::paramMainSendMute)->getValue();
    if (!mMainPushToTalkButton->isMouseButtonDown() && !mPushToTalkKeyDown) {
        mMainPushToTalkButton->setVisible(sendmute);
    }
    // Muted send: banner on, send and input row meters dimmed.
    mSendMutedLabel->setVisible(sendmute);
    inputMeter->setAlpha(sendmute ? 0.35f : 1.0f);
    mInputChannelsContainer->setSendMutedAppearance(sendmute);
    

    if (processor.getMainReverbModel() == SonobusAudioProcessor::ReverbModelFreeverb) {
        mReverbPreDelaySlider->setVisible(false);
        mReverbPreDelayLabel->setVisible(false);
    } else {
        mReverbPreDelaySlider->setVisible(true);
        mReverbPreDelayLabel->setVisible(true);        
    }

    mPeerLayoutMinimalButton->setToggleState(processor.getPeerDisplayMode() == SonobusAudioProcessor::PeerDisplayModeMinimal, dontSendNotification);
    mPeerLayoutFullButton->setToggleState(processor.getPeerDisplayMode() == SonobusAudioProcessor::PeerDisplayModeFull, dontSendNotification);

    if (!currGroup.isEmpty() && currConnected)
    {
        String grouptext;
        grouptext << (currConnectionInfo.groupIsPublic ? TRANS("[P] ") : "") << currGroup;
        mMainGroupLabel->setText(grouptext, dontSendNotification);
        String userstr;

        // The hub's bookkeeping peer is not a user, so don't count it. In P2P no hub peer exists, so this is identity
        // there.
        int userpeers = 0;
        for (int i = 0; i < processor.getNumberRemotePeers(); ++i) {
            if (!processor.isHubPeer(processor.getRemotePeerUserName(i))) {
                ++userpeers;
            }
        }
        if (userpeers > 0) {
            userstr = String::formatted("%d", userpeers + 1);
        } else {
            userstr = "1";
        }

        mMainPeerLabel->setText(userstr, dontSendNotification);
        if (! mMainUserLabel->isBeingEdited()) mMainUserLabel->setText(currConnectionInfo.userName, dontSendNotification);   // never under the user's typing
        fitTopBandToText();

        mMainUserLabel->setEnabled(true);
        mMainPeerLabel->setEnabled(true);
        mMainGroupLabel->setEnabled(true);

        mMainGroupImage->setVisible(true);
        mMainPersonImage->setVisible(true);
        mMainPeerLabel->setVisible(true);
        mMainLinkButton->setVisible(true);
        mMainLinkArrow->setVisible(true);

        if (processor.getNumberRemotePeers() == 0 && mPeerContainer->getPendingPeerCount() == 0) {
            String labstr;
            labstr << TRANS("Waiting for other users to join stage") << " \"" << currGroup << "\"...";
            mMainMessageLabel->setText(labstr, dontSendNotification);
            mMainMessageLabel->setVisible(true);
        } else {
            mMainMessageLabel->setText("", dontSendNotification);
            mMainMessageLabel->setVisible(false);
        }
        
        mSetupAudioButton->setVisible(false);
        mPatchbayButton->setVisible(false);
    }
    else {
        mMainGroupLabel->setText("", dontSendNotification);
        mMainUserLabel->setText("", dontSendNotification);
        fitTopBandToText();

        mMainUserLabel->setEnabled(false);
        mMainPeerLabel->setEnabled(false);
        mMainGroupLabel->setEnabled(false);

        mMainGroupImage->setVisible(false);
        mMainPersonImage->setVisible(false);
        mMainPeerLabel->setVisible(false);
        mMainLinkButton->setVisible(false);
        mMainLinkArrow->setVisible(false);

        mPeerRecImage->setVisible(false);

        mMainMessageLabel->setVisible(true);

        if (processor.getNumberRemotePeers() == 0 /* || !currConnected */ ) {
            String message;
            if (mStageNotice.isNotEmpty()) message += mStageNotice + "\n\n" + TRANS("Press Connect button to start.");   // The host's refusal stays until the next try
            else message += TRANS("Press Connect button to start.") + "\n\n" + TRANS("Please use headphones if you are using a microphone!");
            mMainMessageLabel->setText(message, dontSendNotification);
        } else {
            mMainMessageLabel->setText("", dontSendNotification);
        }

        
        
#if JUCE_IOS || JUCE_ANDROID
        mPatchbayButton->setVisible(false);
        mSetupAudioButton->setVisible(false);
#else


        if (JUCEApplication::isStandaloneApp()) {

            mSetupAudioButton->setVisible(processor.getNumberRemotePeers() == 0);

        } else {
            mSetupAudioButton->setVisible(false);            
        }

        
        if (processor.getNumberRemotePeers() > 1 && !currConnected) {
            mPatchbayButton->setVisible(true);
        } else {
            mPatchbayButton->setVisible(false);            
        }
#endif   
    }
    
#if JUCE_IOS
    mIAAHostButton->setVisible(iaaConnected);
#endif
    
    commandManager.commandStatusChanged();

}


void SonobusAudioProcessorEditor::parameterChanged (const String& pname, float newValue)
{
    
    if (pname == SonobusAudioProcessor::paramMainSendMute) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramMainRecvMute) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramMetEnabled) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramMetIsRecorded) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramSendFileAudio) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramSendSoundboardAudio) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramMainReverbModel) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramMainReverbEnabled) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramSendChannels) {
        {
            const ScopedLock sl (clientStateLock);
            clientEvents.add(ClientEvent(ClientEvent::PeerChangedState, ""));
        }
        triggerAsyncUpdate();
    }
    else if (pname == SonobusAudioProcessor::paramInMonitorPan1 
             || pname == SonobusAudioProcessor::paramInMonitorPan2
             || pname == SonobusAudioProcessor::paramInMonitorMonoPan
             ) 
    {
        mPanChanged = true;
        triggerAsyncUpdate();
    }
}

void SonobusAudioProcessorEditor::updateServerStatusLabel(const String & mesg, bool mainonly)
{
    const double fadeAfterSec = 5.0;
    //mMainStatusLabel->setText(mesg, dontSendNotification);
    //Desktop::getInstance().getAnimator().fadeIn(mMainStatusLabel.get(), 200);
    //serverStatusFadeTimestamp = Time::getMillisecondCounterHiRes() * 1e-3 + fadeAfterSec;
    
    if (!mainonly) {
        //mServerStatusLabel->setText(mesg, dontSendNotification);
        //mPublicServerStatusInfoLabel->setText(mesg, dontSendNotification);
        //mServerInfoLabel->setVisible(false);
        //mServerStatusLabel->setVisible(true);
        //mPublicServerStatusInfoLabel->setVisible(true);

        mConnectView->updateServerStatusLabel(mesg, mainonly);
    }
}


String SonobusAudioProcessorEditor::generateNewUsername(const AooServerConnectionInfo & info)
{
    String newname = info.userName;
    
    // look for number as last word
    int spacepos = newname.lastIndexOf(" ");
    if (spacepos >= 0) {
        String lastword = newname.substring(spacepos+1);
        int ival = lastword.getIntValue();
        if (ival > 0) {
            // found a number, increment it
            newname = newname.substring(0, spacepos) + String::formatted(" %d", ival+1);
        }
        else {
            // no number, add one
            newname += " 2";
        }
    } else {
        // nothing, append a number 2
        newname += " 2";
    }
    
    return newname.trim();
}


void SonobusAudioProcessorEditor::flushJoinHold(bool welcomeCame)
{
    ++mJoinHoldGen;   // a pending timer finds nothing to do
    if (mJoinHold.isEmpty()) return;
    Array<SBChatEvent> held;
    held.swapWith(mJoinHold);
    for (auto & e : held) {
        if (welcomeCame && e.tags == "joinedstage") continue;
        mChatView->addNewChatMessage(e);
    }
}

void SonobusAudioProcessorEditor::rosterPost(const String & group, const String & user, bool joined)
{
    if (currConnectionInfo.groupIsPublic) return;
    const String name = processor.getShownNameForUser(user);
    String mesg;
    mesg << name << (joined ? TRANS(" - joined stage") : TRANS(" - left stage"));
    mChatView->addNewChatMessage(SBChatEvent(SBChatEvent::SystemType, group, name, "", "", mesg));
}

void SonobusAudioProcessorEditor::handleAsyncUpdate()
{

    Array<ClientEvent> newevents;
    {
        const ScopedLock sl (clientStateLock);
        newevents = clientEvents;
        clientEvents.clearQuick();
    }
    
    for (auto & ev : newevents) {
        if (ev.type == ClientEvent::PeerChangedState) {
            peerStateUpdated = true;
            //mPeerContainer->updateLayout();
            //mPeerContainer->resized();
            //Timer::callAfterDelay(100, [this](){
            updatePeerState(true);
            updateState(false);
            //});
        }
        else if (ev.type == ClientEvent::ConnectEvent) {
            // A failed automatic attempt leaves the window alone: no tab change, no form. Only giving up is told.
            if (!ev.success && ev.connectKind != 0 && !String(ev.message).contains("access denied")) {
                if (ev.connectKind == 2) updateServerStatusLabel(ev.message, false);
                continue;
            }
            String statstr;
            mStageNotice.clear();   // A new try: the last refusal is no longer the news
            if (ev.success) {
                statstr = TRANS("Connected to server");                
            } else {
                if (String(ev.message).contains("access denied")) {
                    statstr = TRANS("Already connected with this user name");

                    // try again with different username (auto-incremented)
                    currConnectionInfo.userName = generateNewUsername(currConnectionInfo);

                    DBG("Trying again with name: " << currConnectionInfo.userName);
                    connectWithInfo(currConnectionInfo, true);
                    
                    return;
                    
                } else {
                    statstr = TRANS("Connect failed: ") + ev.message;
                }

            }
            
            // we might already have autojoined a group, only attempt if we haven't
            if (processor.getCurrentJoinedGroup().isEmpty()) {
                
                // now attempt to join group
                if (ev.success) {
                    
                    if (currConnectionInfo.groupName.isNotEmpty()) {
                        
                        currConnectionInfo.timestamp = Time::getCurrentTime().toMilliseconds();
                        processor.addRecentServerConnectionInfo(currConnectionInfo);
                        
                        processor.setWatchPublicGroups(false);
                        
                        processor.joinServerGroup(currConnectionInfo.groupName, currConnectionInfo.groupPassword, currConnectionInfo.groupIsPublic);
                    }
                    else {
                        // we've connected but have not specified group, assume we want to see public groups
                        processor.setWatchPublicGroups(true);
                        mConnectView->updatePublicGroups();
                    }
                    
                    mConnectView->updateServerFieldsFromConnectionInfo();
                    
                    //mChatView->addNewChatMessage(SBChatEvent(SBChatEvent::SystemType, "", "", "", "", statstr));
                    
                }
                else {
                    // switch to group page
                    mConnectView->showActiveGroupTab();
                }
            }
            else {
                DBG("Already joined a group, update currConnectionInfo");
                currConnectionInfo.groupName = processor.getCurrentJoinedGroup();
                currConnectionInfo.userName = processor.getShownUsername();
            }
            
            updateServerStatusLabel(statstr, false);
            updateState();
        }
        else if (ev.type == ClientEvent::DisconnectEvent) {
            String statstr;
            if (ev.success) {
                statstr = TRANS("Disconnected from server");
            } else {
                //statstr = TRANS("Disconnect failed: ") + ev.message;
            }

            //mChatView->addNewChatMessage(SBChatEvent(SBChatEvent::SystemType, "", "", "", "", statstr));

            if (statstr.isNotEmpty()) {
                SonoAccessibility::announce(statstr, AccessibilityHandler::AnnouncementPriority::high);
            }


            // A lost connection keeps the stage and its list; the next join compares against it.
            mRosterPending.clear();
            if (!ev.success && mRosterGroup.isNotEmpty() && mRosterGroup == processor.getCurrentJoinedGroup()) {
                mRosterKept = true;
            } else {
                mRosterGroup.clear();
                mRosterUsers.clear();
                mRosterKept = false;
            }

            mPeerContainer->resetPendingUsers();
            updateServerStatusLabel(statstr);
            updatePeerState(true);
            updateState();
        }
        else if (ev.type == ClientEvent::GroupJoinEvent) {
            String statstr;
            if (ev.success) {
                statstr = TRANS("Joined Stage: ") + ev.group;

                // A password the hub accepted is kept for this stage, so the Stages Directory does not ask again
                if (ev.group == currConnectionInfo.groupName && currConnectionInfo.groupPassword.isNotEmpty())
                    processor.setSavedStagePassword(currConnectionInfo.serverHost, currConnectionInfo.serverPort, ev.group, currConnectionInfo.groupPassword);

                //AccessibilityHandler::postAnnouncement(statstr, AccessibilityHandler::AnnouncementPriority::high);

                showConnectPopup(false);

                // A second confirmation of the stage we are already on (a double join at launch) adds nothing.
                const bool alreadyConfirmed = mRosterGroup == ev.group && !mRosterKept;
                // A new join opens the chat, where the stage's welcome and the players are told. Closed by the
                // user, it stays closed until the next join; a connection that came back does not open it.
                if (mRosterGroup != ev.group && !mChatView->isVisible()) {
                    showChatPanel(true, false);   // the window keeps its size
                    resized();
                    SonoAccessibility::announce(statstr, AccessibilityHandler::AnnouncementPriority::high);
                }
                if (!alreadyConfirmed) {
                    flushJoinHold(false);
                    mJoinHold.add(SBChatEvent(SBChatEvent::SystemType, ev.group, "", "", "joinedstage", statstr));
                    const uint32 gen = ++mJoinHoldGen;
                    Component::SafePointer<SonobusAudioProcessorEditor> safe(this);
                    Timer::callAfterDelay(4000, [safe, gen]() { if (safe && safe->mJoinHoldGen == gen) safe->flushJoinHold(false); });
                }

                // The players reported before this join was confirmed were already on the stage.
                StringArray present;
                for (auto & item : mRosterPending) {
                    if (item.upToFirstOccurrenceOf("\n", false, false) == ev.group)
                        present.addIfNotAlreadyThere(item.fromFirstOccurrenceOf("\n", false, false));
                }
                const bool resumed = mRosterKept && mRosterGroup == ev.group;
                const StringArray before = mRosterUsers;
                mRosterGroup = ev.group;
                if (!alreadyConfirmed) mRosterUsers = present;
                mRosterPending.clear();
                mRosterKept = false;

                if (alreadyConfirmed) {
                    // nothing more to tell
                } else if (!resumed) {
                    if (present.size() > 0 && !currConnectionInfo.groupIsPublic) {
                        mJoinHold.add(SBChatEvent(SBChatEvent::SystemType, ev.group, "", "", "roster", present.joinIntoString("\n")));
                    }
                } else {
                    for (auto & user : present) if (!before.contains(user)) rosterPost(ev.group, user, true);
                }

                if (JUCEApplicationBase::isStandaloneApp() && saveSettingsIfNeeded) {
                    DBG("Saving settings");
                    saveSettingsIfNeeded();
                }


                // need to update layout too
                updateLayout();
                resized();

                mMainMessageLabel->setWantsKeyboardFocus(true);
                if (mMainMessageLabel->isShowing()) {
                    mMainMessageLabel->grabKeyboardFocus();
                }
            } else {
                mRosterGroup.clear();
                mRosterUsers.clear();
                mRosterPending.clear();
                mRosterKept = false;

                if (processor.getCurrentJoinedGroup().isEmpty()) {
                    // Leave first, so the lines below stay in view and are not put aside with the stage's chat.
                    processor.disconnectFromServer();

                    if (ev.message.startsWithIgnoreCase("The host removed you")) {
                        // The host's own words, as they came. Not a password matter, so no red field and no panel.
                        statstr = ev.message;
                        showStageNotice(ev.group, statstr);
                    } else {
                        statstr = TRANS("Failed to join stage: ") + ev.message;

                        if (ev.message.containsIgnoreCase("password")) mConnectView->groupJoinFailed();   // Red field only for a password error
                       #if SONOBUSPLUS_BUILD
                        showConnectPopup(true);   // A refused rejoin opens the panel
                       #endif

                        mChatView->addNewChatMessage(SBChatEvent(SBChatEvent::SystemType, ev.group, "", "", "", statstr));
                        if (auto * list = mConnectView->getStagesView()) {
                            list->showNotice(statstr);   // The reason shows on the STAGES tab too
                            list->joinRefused(ev.group, ev.message);
                        }
                    }
                }
                
            }
            updateServerStatusLabel(statstr, false);
            updateState();
        }
        else if (ev.type == ClientEvent::RemovedEvent) {
            // Told by the hub at the moment of removal: say so and leave cleanly.
            processor.disconnectFromServer();   // first, so the notice stays in view
            mRosterGroup.clear(); mRosterUsers.clear(); mRosterPending.clear(); mRosterKept = false;
            showStageNotice(ev.group, ev.message.isNotEmpty() ? ev.message : TRANS("The host removed you from this stage."));
            mPeerContainer->resetPendingUsers();
            updatePeerState(true);
            updateState();
            updateLayout();
            resized();
        }
        else if (ev.type == ClientEvent::GroupLeaveEvent) {
            flushJoinHold(false);
            String statstr;
            if (ev.success) {
                statstr = TRANS("Left Stage: ") + ev.group;
            } else {
                statstr = TRANS("Failed to leave stage: ") + ev.message;
            }

            if (statstr.isNotEmpty()) {
                SonoAccessibility::announce(statstr, AccessibilityHandler::AnnouncementPriority::high);
            }

            mChatView->addNewChatMessage(SBChatEvent(SBChatEvent::SystemType, ev.group, "", "", "", statstr));

            if (ev.success) { mRosterGroup.clear(); mRosterUsers.clear(); mRosterPending.clear(); mRosterKept = false; }

            mPeerContainer->resetPendingUsers();
            updateServerStatusLabel(statstr);
            updatePeerState(true);
            updateState();
            // need to update layout too
            updateLayout();
            resized();
        }
        else if (ev.type == ClientEvent::PublicGroupModifiedEvent) {
            mConnectView->updatePublicGroups();
        }
        else if (ev.type == ClientEvent::PublicGroupDeletedEvent) {
            mConnectView->updatePublicGroups();
        }
        else if (ev.type == ClientEvent::PeerJoinEvent) {
            // A short spoken notice (not a chat message, which was too noisy for screen readers).
            // Skipped in public groups, where people come and go a lot.
            if (!currConnectionInfo.groupIsPublic) {
                SonoAccessibility::announce(ev.user + " " + TRANS("joined"), AccessibilityHandler::AnnouncementPriority::low);
            }

            DBG("Peer " << ev.user << "joined doing full update");

            if (ev.user != processor.getHubPeerUsername()) {   // The hub is not a person
                if (mRosterGroup.isEmpty() || mRosterKept || ev.group != mRosterGroup) {
                    // Before our own join is confirmed: already on the stage, told once with the join.
                    mRosterPending.addIfNotAlreadyThere(ev.group + "\n" + ev.user);
                } else if (!mRosterUsers.contains(ev.user)) {   // The same arrival can be reported more than once
                    mRosterUsers.add(ev.user);
                    rosterPost(ev.group, ev.user, true);
                }
            }

            // delay update
            Component::SafePointer<SonobusAudioProcessorEditor> safe(this);
            Timer::callAfterDelay(200, [safe] {
                if (safe == nullptr) return;
                safe->updatePeerState(true);
                safe->updateState(false);
            });
        }
        else if (ev.type == ClientEvent::PeerLeaveEvent) {
            if (ev.user != processor.getHubPeerUsername()) {
                mRosterPending.removeString(ev.group + "\n" + ev.user);
                if (ev.group == mRosterGroup && mRosterUsers.contains(ev.user)) {   // told once
                    mRosterUsers.removeString(ev.user);
                    rosterPost(ev.group, ev.user, false);
                }
            }

            mPeerContainer->peerLeftGroup(ev.group, ev.user);

            if (!currConnectionInfo.groupIsPublic) {
                SonoAccessibility::announce(ev.user + " " + TRANS("left"), AccessibilityHandler::AnnouncementPriority::low);
            }

            updatePeerState(true);
            updateState(false);
        }
        else if (ev.type == ClientEvent::PeerPendingJoinEvent) {
            mPeerContainer->peerPendingJoin(ev.group, ev.user);
        }
        else if (ev.type == ClientEvent::PeerFailedJoinEvent) {
            mPeerContainer->peerFailedJoin(ev.group, ev.user);
        }
        else if (ev.type == ClientEvent::PeerBlockedJoinEvent) {
            mPeerContainer->peerBlockedJoin(ev.group, ev.user, ev.message, (int) lrint(ev.floatVal));
        }
        else if (ev.type == ClientEvent::PeerRequestedLatencyMatchEvent) {
            showLatencyMatchPrompt(ev.message, ev.floatVal);
        }
        else if (ev.type == ClientEvent::PeerSuggestedNewGroupEvent) {
            showSuggestedGroupPrompt(ev.user, ev.group, ev.message, ev.success, ev.array);
        }
        else if (ev.type == ClientEvent::PeerBlockedInfoChangedEvent) {
            updatePeerState(true);
        }
    }

    if (haveNewChatEvents.compareAndSetBool(false, true))
    {
        mChatView->refreshMessages();
    }

    // At the hub's own site but its local address does not answer: on a Mac that is almost always the
    // Local Network permission of this app or of the DAW hosting the plugin.
    if (processor.takeLanBlockedHint() && !mLanHintShown) {
       #if JUCE_MAC
        mLanHintShown = true;
        const String app = JUCEApplicationBase::isStandaloneApp() ? String("SonoBus RP") : String(PluginHostType().getHostDescription());
        AlertWindow::showMessageBoxAsync(AlertWindow::InfoIcon, TRANS("Your hub is on this network"),
            TRANS("The hub is on your local network, but") + " " + app + " " + TRANS("cannot reach it there, so you are connected through the internet (more delay).")
            + "\n\n" + TRANS("On a Mac: System Settings > Privacy & Security > Local Network > turn on") + " " + app + ", " + TRANS("then restart") + " " + app + ".");
       #endif
    }

    // The stage's welcome message opens the chat panel, without a change of the window size.
    if (mWelcomeArrived.compareAndSetBool(false, true))
    {
        flushJoinHold(true);   // the welcome is in the chat already: the roster follows it
        if (!mChatView->isVisible()) {
            showChatPanel(true, false);
            resized();
        }
    }

    if (mReloadFile) {
        loadAudioFromURL(mCurrentAudioFile);
        mReloadFile = false;
    }
}

void SonobusAudioProcessorEditor::copyGroupLink()
{
#if JUCE_IOS || JUCE_ANDROID
    String message;
    const bool singleurl = true;

    if (mConnectView && mConnectView->copyInfoToClipboard(singleurl, &message)) {
        /*
         URL url(message);
         if (url.isWellFormed()) {
         Array<URL> urlarray;
         urlarray.add(url);
         safeThis->mScopedShareBox = ContentSharer::shareFilesScoped(urlarray, [safeThis](bool result, const String& msg){ DBG("url share returned " << (int)result << " : " <<  msg);
         safeThis->mScopedShareBox = {};
         });
         } else
         */
        // just share as text for now
        {
            SafePointer<SonobusAudioProcessorEditor> safeThis(this);
            mScopedShareBox = ContentSharer::shareTextScoped(message, [safeThis](bool result, const String& msg){ DBG("share returned " << (int)result << " : " << msg);
                safeThis->mScopedShareBox = {};
            });
        }
    }
#else
    const bool singleurl = true;
    if (mConnectView && mConnectView->copyInfoToClipboard(singleurl)) {
        auto msg = TRANS("Copied stage connection info to clipboard for you to share with others");
        showPopTip(msg, 3000, mMainLinkButton.get());
    }
#endif
}

// The stage menu and what it opens point at the menu's arrow, in its own column at the right of the names
juce::Rectangle<int> SonobusAudioProcessorEditor::linkArrowScreenBounds() const
{
    return mMainLinkButton->getScreenBounds().removeFromRight(26);
}

void SonobusAudioProcessorEditor::showGroupMenu(bool show)
{
    Array<GenericItemChooserItem> items;

#if JUCE_IOS || JUCE_ANDROID
    items.add(GenericItemChooserItem(TRANS("Share Stage Link"), {}, nullptr, false));
#else
    items.add(GenericItemChooserItem(TRANS("Copy Stage Link"), {}, nullptr, false));
#endif

    // The stock Group Latency Match relies on the per-peer latency
    // test that hosted mode hides (relayed rows measure via the hub instead), so the menu item is omitted
    // in hub mode. Actions are dispatched by index below, so the visible items carry their action id.
    const bool hostedMenu = processor.isHostedMixModeEnabled();
    enum { kActCopyLink = 0, kActLatencyMatch, kActVdoNinja, kActSuggestGroup };
    std::vector<int> menuActions;
    menuActions.push_back(kActCopyLink);
    if (!hostedMenu) {
        items.add(GenericItemChooserItem(TRANS("Stage Latency Match..."), {}, nullptr, true));
        menuActions.push_back(kActLatencyMatch);
    }

    items.add(GenericItemChooserItem(TRANS("VDO.Ninja Video Link..."), {}, nullptr, true));
    menuActions.push_back(kActVdoNinja);

    if (!hostedMenu) {   // A hub serves ONE group chosen by its operator — nothing to suggest
        items.add(GenericItemChooserItem(TRANS("Suggest New Stage..."), {}, nullptr, true));
        menuActions.push_back(kActSuggestGroup);
    }


    Component* dw = mMainLinkButton->findParentComponentOfClass<AudioProcessorEditor>();
    if (!dw) dw = mMainLinkButton->findParentComponentOfClass<Component>();
    Rectangle<int> bounds =  dw->getLocalArea(nullptr, linkArrowScreenBounds());

    SafePointer<SonobusAudioProcessorEditor> safeThis(this);

    auto callback = [safeThis,dw,bounds,menuActions](GenericItemChooser* chooser,int index) mutable {
        if (!safeThis) return;
        const int action = (index >= 0 && index < (int) menuActions.size()) ? menuActions[(size_t) index] : -1;
        if (action == kActCopyLink) {
            // copy group link
            safeThis->copyGroupLink();
        } else if (action == kActLatencyMatch) {
            // group latency
            safeThis->showLatencyMatchView(true);
        } else if (action == kActVdoNinja) {
            // vdo ninja
            safeThis->showVDONinjaView(true, false);
        }
        else if (action == kActSuggestGroup) {
            // suggest new group
            safeThis->showSuggestGroupView(true);
        }
    };

    GenericItemChooser::launchPopupChooser(items, bounds, dw, callback, -1, dw ? dw->getHeight()-30 : 0);
}

class SonobusAudioProcessorEditor::ApproveComponent : public Component
{
public:
    ApproveComponent(const String & buttonlabel, const String & button2Label="") {

        button.setButtonText(buttonlabel);

        button2.setButtonText(button2Label);

        addAndMakeVisible(label);
        addAndMakeVisible(button);

        if (button2Label.isNotEmpty()) {
            addAndMakeVisible(button2);
        }
    }

    void resized() override {
        FlexBox buttBox;
        buttBox.flexDirection = FlexBox::Direction::row;
        buttBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(1));
        buttBox.items.add(FlexItem(100, 38, button).withMargin(0).withFlex(4));
        if (button2.isVisible()) {
            buttBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(1));
            buttBox.items.add(FlexItem(70, 38, button2).withMargin(0).withFlex(2));
        }
        buttBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(1));

        FlexBox mainBox;
        mainBox.flexDirection = FlexBox::Direction::column;
        mainBox.items.add(FlexItem(4, 4).withMargin(0).withFlex(0));
        mainBox.items.add(FlexItem(200, 40, label).withMargin(0).withFlex(1));
        mainBox.items.add(FlexItem(100, 40, buttBox).withMargin(0).withFlex(0));
        mainBox.items.add(FlexItem(4, 4).withMargin(0).withFlex(0));


        mainBox.performLayout(getLocalBounds());
    }

    Label  label;
    TextButton button;
    TextButton button2;
};

void SonobusAudioProcessorEditor::showLatencyMatchPrompt(const String & name, float latencyms)
{
    if (!mLatMatchApproveComponent) {
        mLatMatchApproveComponent = std::make_unique<ApproveComponent>(TRANS("Match Latency"), TRANS("Ignore"));
    }


    // jlcc
    if (latmatchCalloutBox == nullptr) {
        auto wrap = std::make_unique<Viewport>();

        Component* dw = this;

#if JUCE_IOS || JUCE_ANDROID
        const int defWidth = 260;
        const int defHeight = 120;
#else
        const int defWidth = 260;
        const int defHeight = 115;
#endif


        wrap->setSize(jmin(defWidth, dw->getWidth() - 20), jmin(defHeight, dw->getHeight() - 24));

        mLatMatchApproveComponent->setBounds(Rectangle<int>(0,0,defWidth,defHeight));

        wrap->setViewedComponent(mLatMatchApproveComponent.get(), false);
        mLatMatchApproveComponent->setVisible(true);



        String mesg;
        mesg << name << " " << TRANS("requests to use a matched stage latency of:");
        mesg << " " << lrintf(latencyms) << " ms";
        
        mLatMatchApproveComponent->label.setText(mesg, dontSendNotification);

        mLatMatchApproveComponent->button.onClick = [this,latencyms]() {
            processor.commitLatencyMatch(latencyms);

            // dismiss it
            if (CallOutBox * box = dynamic_cast<CallOutBox*>(latmatchCalloutBox.get())) {
                box->dismiss();
                latmatchCalloutBox = nullptr;
            }
        };

        Rectangle<int> bounds =  dw->getLocalArea(nullptr, linkArrowScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        latmatchCalloutBox = & CallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false);
        if (CallOutBox * box = dynamic_cast<CallOutBox*>(latmatchCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }
    }

}

void SonobusAudioProcessorEditor::showSuggestedGroupPrompt(const String &name, const String &group, const String & grouppass, bool ispublic, const StringArray & others)
{
    if (!mSuggestedGroupComponent) {
        mSuggestedGroupComponent = std::make_unique<ApproveComponent>(TRANS("Connect To Stage"), TRANS("Ignore"));
    }


    if (suggestedGroupCalloutBox == nullptr) {
        auto wrap = std::make_unique<Viewport>();

        Component* dw = this;

#if JUCE_IOS || JUCE_ANDROID
        const int defWidth = 260;
        const int defHeight = 190;
#else
        const int defWidth = 260;
        const int defHeight = 170;
#endif


        wrap->setSize(jmin(defWidth, dw->getWidth() - 20), jmin(defHeight, dw->getHeight() - 24));

        mSuggestedGroupComponent->setBounds(Rectangle<int>(0,0,defWidth,defHeight));

        wrap->setViewedComponent(mSuggestedGroupComponent.get(), false);
        mSuggestedGroupComponent->setVisible(true);

        String mesg;
        if (ispublic) {
            mesg << TRANS("Requested to join a new public stage:");
        } else {
            mesg << TRANS("Requested to join a new private stage:");
        }

        mesg << "\n   " <<  TRANS("From: ") << name;
        mesg << "\n   " <<  TRANS("New Stage: ") << group;
        mesg << "\n   " <<  TRANS("With: ") << others.joinIntoString(", ");

        mSuggestedGroupComponent->label.setText(mesg, dontSendNotification);

        mSuggestedGroupComponent->button.onClick = [this,group, grouppass, ispublic]() {
            // join new group
            currConnectionInfo.groupName = group;
            currConnectionInfo.groupPassword = grouppass;
            currConnectionInfo.groupIsPublic = ispublic;
            connectWithInfo(currConnectionInfo);

            // dismiss it
            if (CallOutBox * box = dynamic_cast<CallOutBox*>(suggestedGroupCalloutBox.get())) {
                box->dismiss();
                suggestedGroupCalloutBox = nullptr;
            }
        };

        mSuggestedGroupComponent->button2.onClick = [this]() {
            // dismiss it
            if (CallOutBox * box = dynamic_cast<CallOutBox*>(suggestedGroupCalloutBox.get())) {
                box->dismiss();
                suggestedGroupCalloutBox = nullptr;
            }
        };

        Rectangle<int> bounds =  dw->getLocalArea(nullptr, linkArrowScreenBounds());
        DBG("callout bounds: " << bounds.toString());
        suggestedGroupCalloutBox = & SonoCallOutBox::launchAsynchronously (std::move(wrap), bounds , dw, false, [this](const Component * comp) {
            if (comp == mMainLinkButton.get()) return false;
            return true;
        });

        if (SonoCallOutBox * box = dynamic_cast<SonoCallOutBox*>(suggestedGroupCalloutBox.get())) {
            box->setDismissalMouseClicksAreAlwaysConsumed(true);
        }
    }

}


void SonobusAudioProcessorEditor::showChatPanel(bool show, bool allowresize)
{
    if (!JUCEApplicationBase::isStandaloneApp()) allowresize = false;   // In a host the window size is the user's

#if !(JUCE_IOS || JUCE_ANDROID)
    // attempt resize
    if (allowresize && show && !isNarrow) {
        auto * display = Desktop::getInstance().getDisplays().getPrimaryDisplay();
        int maxwidth = display ? display->userArea.getWidth() : 1600;
        int newwidth = jmin(maxwidth, getWidth() + mChatView->getWidth());
        mAboutToShowChat = true;
        if (abs(newwidth - getWidth()) > 10 ) {
            if (abs(newwidth - getWidth()) < mChatView->getWidth()) {
                mChatShowDidResize = false;
            } else {
                mChatShowDidResize = true;
            }
            sbOwnSize(*this, newwidth, getHeight(), "side panel opened");
        }
        else {
            mChatShowDidResize = false;
        }
    }
    else if (show) {
        mChatShowDidResize = false;
    }
#else
    mChatShowDidResize = false;
#endif

    mChatView->setVisible(show);

#if !(JUCE_IOS || JUCE_ANDROID)
    if (show && allowresize) {
        mChatView->setFocusToChat();
    }
#endif
}

void SonobusAudioProcessorEditor::showSoundboardPanel(bool show, bool allowresize)
{
    if (!JUCEApplicationBase::isStandaloneApp()) allowresize = false;   // In a host the window size is the user's
#if !(JUCE_IOS || JUCE_ANDROID)
    // attempt resize
    if (allowresize && show && !isNarrow) {
        auto * display = Desktop::getInstance().getDisplays().getPrimaryDisplay();
        int maxwidth = display ? display->userArea.getWidth() : 1600;
        int newwidth = jmin(maxwidth, getWidth() + mSoundboardView->getWidth());
        mAboutToShowSoundboard = true;
        if (abs(newwidth - getWidth()) > 10 ) {
            if (abs(newwidth - getWidth()) < mSoundboardView->getWidth()) {
                mSoundboardShowDidResize = false;
            } else {
               mSoundboardShowDidResize = true;
            }
            sbOwnSize(*this, newwidth, getHeight(), "side panel opened");
        }
        else {
           mSoundboardShowDidResize = false;
        }
    }
    else if (show) {
       mSoundboardShowDidResize = false;
    }
#else
   mSoundboardShowDidResize = false;
#endif

    mSoundboardView->setVisible(show);
    mSoundboardView->resized();
}


void SonobusAudioProcessorEditor::parentHierarchyChanged()
{
    // Restore the saved zoom once the window exists, outside any layout pass.
    if (JUCEApplicationBase::isStandaloneApp() && isShowing() && !mUiScaleRestored) {
        mUiScaleRestored = true;
        MessageManager::callAsync([this, safe = Component::SafePointer<SonobusAudioProcessorEditor>(this)]() {
            if (safe) applyUiScale(processor.getLastUiScale());
        });
    }    
    AudioProcessorEditor::parentHierarchyChanged();
}

//==============================================================================
void SonobusAudioProcessorEditor::paint (Graphics& g)
{
    // (Our component is opaque, so we must completely fill the background with a solid colour)
    g.fillAll (getLookAndFeel().findColour (ResizableWindow::backgroundColourId));
    mRs.paintStart = (mRs.pending && g.getClipBounds() == getLocalBounds()) ? Time::getMillisecondCounterHiRes() : 0.0;
}

void SonobusAudioProcessorEditor::paintOverChildren (Graphics&)
{
    if (mRs.paintStart <= 0.0) return;   // A full paint after a size change (in a host): its time, with all children
    const double ms = Time::getMillisecondCounterHiRes() - mRs.paintStart;
    const double wait = jmax(0.0, mRs.paintStart - mRs.lastMs);   // from the size to the start of its paint
    mRs.paintStart = 0.0; mRs.pending = false;
    ++mRs.paints; mRs.paintMs += ms; mRs.paintMax = jmax(mRs.paintMax, ms);
    mRs.waitMs += wait; mRs.waitMax = jmax(mRs.waitMax, wait);
    if (auto* holder = getParentComponent())   // drawn at once, presented with the host's resize (AU out of process)
        if ((bool) holder->getProperties().getWithDefault("juce_renderSyncNow", false)) ++mRs.syncPaints;
}

// One ui.log line per resize drag (in a host): how many sizes arrived, over what time, layout and full-paint cost per
// step, and how many sizes were replaced by the next one before they were painted.
void SonobusAudioProcessorEditor::sbResizeStatsFlush(bool force)
{
    if (mRs.sizes == 0 || (!force && Time::getMillisecondCounterHiRes() - mRs.lastMs < 500.0)) return;
    String line;
    line << "resize: " << mRs.sizes << " sizes in " << roundToInt(mRs.lastMs - mRs.firstMs) << " ms; layout avg "
         << String(mRs.layoutMs / mRs.sizes, 2) << " max " << String(mRs.layoutMax, 2) << " ms; full paints " << mRs.paints;
    if (mRs.paints > 0) line << " avg " << String(mRs.paintMs / mRs.paints, 2) << " max " << String(mRs.paintMax, 2) << " ms"
                             << ", size to paint avg " << String(mRs.waitMs / mRs.paints, 2) << " max " << String(mRs.waitMax, 2) << " ms"
                             << ", drawn with the host's resize " << mRs.syncPaints;
    line << "; sizes never painted " << mRs.unpainted << "; end " << getWidth() << " x " << getHeight();
    if (auto* holder = getParentComponent())   // AU: how the layers place content the host shows before it is drawn
        if (holder->getProperties().contains("juce_layerInfo")) line << "; layers " << holder->getProperties()["juce_layerInfo"].toString();
    sbUiLog(line);
    mRs = ResizeStats();
}

void SonobusAudioProcessorEditor::resized()
{
    // This is generally where you'll want to lay out the positions of any
    // subcomponents in your editor..

    const bool rsTiming = !JUCEApplicationBase::isStandaloneApp();
    const double rsStart = rsTiming ? Time::getMillisecondCounterHiRes() : 0.0;
    if (rsTiming) {
        if (mRs.sizes == 0) mRs.firstMs = rsStart;
        if (mRs.pending) ++mRs.unpainted;
        ++mRs.sizes; mRs.lastMs = rsStart;
    }

    Component::resized();
 
#if JUCE_IOS || JUCE_ANDROID
    int narrowthresh = 480; //520;
    int rnarrowthresh = 360; //520;
#else
    int narrowthresh = 690 ; // 644; // 588; //520;
    int rnarrowthresh = 380; // 588; //520;
#endif
    narrowthresh = jmax(narrowthresh, mWideMinWidth);   // the bottom row needs this much for its controls side by side
    // The top band sits beside the input controls only while its stage, name and instrument show whole
    int bandthresh = jmax(narrowthresh, mBandWholeWidth);

    int sidePanels = 0;
    if (mChatView->isVisible()) {
        sidePanels += mChatView->getWidth();
    }

    if (mSoundboardView->isVisible()) {
        sidePanels += mSoundboardView->getWidth();
    }
    narrowthresh += sidePanels;
    bandthresh += sidePanels;

    bool nownarrow = getWidth() < narrowthresh;
    if (nownarrow != isNarrow) {
        isNarrow = nownarrow;
        mPeerContainer->setNarrowMode(isNarrow);
        mInputChannelsContainer->setNarrowMode(isNarrow);
        updateLayout();
    }

    bool nowstacked = getWidth() < bandthresh;
    if (nowstacked != mBandStacked) {
        mBandStacked = nowstacked;
        updateLayout();
    }

    bool nowrnarrow = getWidth() < rnarrowthresh;
    if (nowrnarrow != isReallyNarrow) {
        isReallyNarrow = nowrnarrow;
        updateLayout();
    }

   
    
    DBG("RESIZED to " << getWidth() << " " << getHeight());
    if (!JUCEApplicationBase::isStandaloneApp() && getLocalBounds() != mUiLogSize && Time::getMillisecondCounter() - mUiLogMs >= 200) {
        mUiLogMs = Time::getMillisecondCounter(); mUiLogSize = getLocalBounds();
        sbUiLog("editor size " + String(getWidth()) + " x " + String(getHeight()));
    }
    
    auto mainBounds = getLocalBounds();
    const auto menuHeight = getLookAndFeel().getDefaultMenuBarHeight();

    processor.setLastPluginBounds(mainBounds); // just relative
    

    if (mMenuBar) {
        auto menuBounds = mainBounds.removeFromTop(menuHeight);
        mMenuBar->setBounds(menuBounds);
    }

    int chatwidth = processor.getLastChatWidth();

    mChatOverlay = mainBounds.getWidth() - chatwidth < 340;
    // Laid over a small window, the chat leaves a strip of the window in view (the remembered width is kept)
    if (mChatOverlay) chatwidth = jmin(chatwidth, jmax(180, getWidth() - 120));

    mIgnoreResize = true; // important!
 
    mChatView->setBounds(getLocalBounds().removeFromRight(chatwidth));

    if (mChatView->isVisible() || mAboutToShowChat) {
        if (!isNarrow || !mChatOverlay) {
            // take it off
            mChatView->setBounds(mainBounds.removeFromRight(chatwidth));
        }
    }

    // The soundboard panel is never narrower than its title and controls need
    const int soundboardMinW = jmax(180, mSoundboardView->getMinimumWidth());
    if (mSoundboardSizeConstrainer) mSoundboardSizeConstrainer->setMinimumWidth(soundboardMinW);
    int soundboardwidth = jmax(soundboardMinW, processor.getLastSoundboardWidth());
    mSoundboardView->setBounds(getLocalBounds().removeFromRight(soundboardwidth));

    if (mSoundboardView->isVisible() || mAboutToShowSoundboard) {
        if (!isNarrow) {
            mSoundboardView->setBounds(mainBounds.removeFromRight(soundboardwidth));
        }
    }

    mIgnoreResize = false;


    mTopLevelContainer->setBounds(getLocalBounds());

    mainBox.performLayout(mainBounds);

    mSendMutedLabel->setBounds(mSendChannelsChoice->getBounds());

    mChatEdgeResizer->setBounds(mChatView->getLocalBounds().withWidth(5));

    mSoundboardEdgeResizer->setBounds(mSoundboardView->getLocalBounds().withWidth(5));


    int inchantargwidth = mMainViewport->getWidth() - 10;

    if (mInputChannelsContainer->getEstimatedWidth() != inchantargwidth && mInputChannelsContainer->isVisible()) {
        mInputChannelsContainer->setEstimatedWidth(inchantargwidth);
        mInputChannelsContainer->updateLayout(false);
    }

    Rectangle<int> peersminbounds = mPeerContainer->getMinimumContentBounds();
    Rectangle<int> inmixminbounds = mInputChannelsContainer->getMinimumContentBounds();

    Rectangle<int> inmixactualbounds = Rectangle<int>(0,0,0,0);

    if (mInputChannelsContainer->isVisible()) {
        inmixactualbounds = Rectangle<int>(0, 0,
                                           std::max(inmixminbounds.getWidth(), inchantargwidth),
                                           inmixminbounds.getHeight() + 5);

        mInputChannelsContainer->setBounds(inmixactualbounds);
    }

    int vgap = inmixactualbounds.getHeight() > 0 ?  6 : 0;

    mPeerContainer->setBounds(Rectangle<int>(0, inmixactualbounds.getBottom() + vgap, std::max(peersminbounds.getWidth(), mMainViewport->getWidth() - 10), std::max(peersminbounds.getHeight() + 5, mMainViewport->getHeight() - inmixactualbounds.getHeight() - vgap)));

    Rectangle<int> totbounds = mPeerContainer->getBounds().getUnion(inmixactualbounds);
    //totbounds.setHeight(totbounds.getHeight());


    auto viewpos = mMainViewport->getViewPosition();

    mMainContainer->setBounds(totbounds);

    mMainViewport->setViewPosition(viewpos);


#if JUCE_IOS || JUCE_ANDROID
    mSetupAudioButton->setSize(150, 1);
#else
    mSetupAudioButton->setSize(150, 50);	
#endif
	
    mSetupAudioButton->setCentrePosition(mMainViewport->getX() + 0.5*mMainViewport->getWidth(), mMainViewport->getY() + inmixactualbounds.getHeight() + 45);
    
    mMainMessageLabel->setBounds(mMainViewport->getX() + 10, mSetupAudioButton->getBottom() + 10, mMainViewport->getRight() - mMainViewport->getX() - 20, jmin(120, mMainViewport->getBottom() - (mSetupAudioButton->getBottom() + 10)));
    
    auto metbgbounds = Rectangle<int>(mMetEnableButton->getX(), mMetEnableButton->getY(), mMetConfigButton->getRight() - mMetEnableButton->getX(),  mMetEnableButton->getHeight()).expanded(2, 2);
    mMetButtonBg->setRectangle (metbgbounds.toFloat());


    //auto grouptextbounds = Rectangle<int>(mMainPeerLabel->getX(), mMainGroupImage->getY(), mMainUserLabel->getRight() - mMainPeerLabel->getX(),  mMainGroupImage->getHeight()).expanded(2, 2);
    //auto grouptextbounds = Rectangle<int>(mMainPeerLabel->getX(), mMainGroupImage->getY(), mMainUserLabel->getRight() - mMainPeerLabel->getX(),  mMainUserLabel->getBottom() - mMainGroupImage->getY());
    const int linkArrowColW = 26;   // same as the layout's arrow column
    auto grouptextbounds = Rectangle<int>(mMainPeerLabel->getX(), mPeerLayoutFullButton->getY(), mMainUserLabel->getRight() + linkArrowColW - mMainPeerLabel->getX(),  mPeerLayoutFullButton->getHeight());
    mMainLinkButton->setBounds(grouptextbounds);

    auto triwidth = 12;
    auto triheight = 8;
    //auto linkarrowrect = Rectangle<int>(mMainLinkButton->getRight() - triwidth - 4, mMainLinkButton->getBottom() - mMainLinkButton->getHeight()/2 - triheight + 2, triwidth, triheight);
    auto linkarrowrect = Rectangle<int>(mMainLinkButton->getRight() - triwidth - 7, mMainLinkButton->getY() + (mMainLinkButton->getHeight() - triheight) / 2, triwidth, triheight);
    mMainLinkArrow->setTransformToFit(linkarrowrect.toFloat(), RectanglePlacement::stretchToFit);


    const auto precwidth = 20;
    auto peerrecbounds = Rectangle<int>(mMainLinkButton->getRight() - precwidth - 4, mMainLinkButton->getY() + mMainLinkButton->getHeight()/2 - precwidth/2, precwidth,  precwidth);
    mPeerRecImage->setTransformToFit(peerrecbounds.toFloat(), RectanglePlacement::fillDestination);


    mDragDropBg->setRectangle (getLocalBounds().toFloat());


    auto filebgbounds = Rectangle<int>(mPlayButton->getX(), mWaveformThumbnail->getY(), 
                                       mDismissTransportButton->getRight() - mPlayButton->getX(),  
                                       mDismissTransportButton->getBottom() - mWaveformThumbnail->getY()).expanded(4, 6);
    mFileAreaBg->setRectangle (filebgbounds.toFloat());
    
    // connect component stuff
    if (mConnectView) {
        mConnectView->setBounds(getLocalBounds());
    }

    mConnectionTimeLabel->setBounds(mConnectButton->getBounds().removeFromBottom(20));   // Taller for the 16-pt counter
    
    if (mRecordingButton) {
        // Centred under the record button, wider than it when an hour-long take needs the room
        const auto recTimeBounds = mRecordingButton->getBounds().removeFromBottom(14).translated(0, 1);
        mFileRecordingLabel->setBounds(recTimeBounds.withSizeKeepingCentre(jmax(recTimeBounds.getWidth(), SbTextFit::labelWidth(*mFileRecordingLabel, "0:00:00")),
                                                                           recTimeBounds.getHeight()));
    }

    // A stage or own name cut short: both whole in the hover of the stage menu button that lies under them
    {
        const String linkTip = TRANS("Press for stage action menu");
        const bool namesCut = mMainGroupLabel->isVisible() && (mMainGroupLabel->getWidth() < SbTextFit::labelWidth(*mMainGroupLabel)
                                                               || mMainUserLabel->getWidth() < SbTextFit::labelWidth(*mMainUserLabel));
        juce::ignoreUnused(namesCut);
        mMainLinkButton->setTooltip(linkTip);
        const bool groupCut = mMainGroupLabel->getWidth() < SbTextFit::labelWidth(*mMainGroupLabel);
        const bool userCut = mMainUserLabel->getWidth() < SbTextFit::labelWidth(*mMainUserLabel);
        mMainGroupLabel->setTooltip(groupCut ? mMainGroupLabel->getText() : String());
        mMainUserLabel->setTooltip((userCut ? mMainUserLabel->getText() + "\n\n" : String()) + TRANS("Click to change your name"));

        const String instrumentTip = TRANS("What you play. Others see it in the player list and the Stages Directory.");
        const String shown = mMainInstrumentCombo->getText().isNotEmpty() ? mMainInstrumentCombo->getText() : mMainInstrumentCombo->getTextWhenNothingSelected();
        SbTextFit::tooltipIfCut(*mMainInstrumentCombo, shown + "\n\n" + instrumentTip,
                                SbTextFit::textWidth(Font(15.0f * SonoLookAndFeel::getFontScale()), shown) + 22, instrumentTip);
    }

    mDrySlider->setMouseDragSensitivity(jmax(128, mDrySlider->getWidth()));
    mOutGainSlider->setMouseDragSensitivity(jmax(128, mOutGainSlider->getWidth()));
    //mInGainSlider->setMouseDragSensitivity(jmax(128, mInGainSlider->getWidth()));

    mDryLabel->setBounds(mDrySlider->getBounds().removeFromTop(17).removeFromLeft(mDrySlider->getWidth() - mDrySlider->getTextBoxWidth() + 3).translated(4, -2));
    //mInGainLabel->setBounds(mInGainSlider->getBounds().removeFromTop(14).removeFromLeft(mInGainSlider->getWidth() - mInGainSlider->getTextBoxWidth() + 3).translated(4, 0));
    mOutGainLabel->setBounds(mOutGainSlider->getBounds().removeFromTop(17).removeFromLeft(mOutGainSlider->getWidth() - mOutGainSlider->getTextBoxWidth() + 3).translated(4, -2));


    
    Component* dw = this; 
    
    if (auto * callout = dynamic_cast<CallOutBox*>(effectsCalloutBox.get())) {
        callout->updatePosition(dw->getLocalArea(nullptr, mEffectsButton->getScreenBounds()), dw->getLocalBounds());
    }


    updateSliderSnap();

    if (rsTiming) {
        const double ms = Time::getMillisecondCounterHiRes() - rsStart;
        mRs.layoutMs += ms; mRs.layoutMax = jmax(mRs.layoutMax, ms); mRs.pending = true;
    }
}


void SonobusAudioProcessorEditor::updateLayout()
{
    int minKnobWidth = 50;
    int minSliderWidth = 50;
    int minPannerWidth = 40;
    int minitemheight = 36;
    int knobitemheight = 80;
    int minpassheight = 30;
    int setitemheight = 36;
    int minButtonWidth = 90;
    // Fixed width per channel, meter grows with the channel count (see kSbMeterPxPerChannel)
    const int inch = processor.getSendChannels() > 0 ? processor.getSendChannels() : processor.getActiveSendChannelCount();
    int inmeterwidth = kSbMeterPxPerChannel * jmax(1, inch);
    int outmeterwidth = kSbMeterPxPerChannel * jmax(1, processor.getMainBusNumOutputChannels());
    int iconheight = 18; // 24;
    int iconwidth = iconheight;
    int knoblabelheight = 18;
    int toolwidth = 44;
    int mintoolwidth = 38;
#if JUCE_IOS || JUCE_ANDROID
    // make the button heights a bit more for touchscreen purposes
    iconheight = 22; // 24;
    minitemheight = 44;
    knobitemheight = 90;
    minpassheight = 38;
#endif


    int mutew = 52;
    int inmixw = 74;
    int choicew = inmixw + mutew + 3;

    // The Monitor and Out Level captions sit left of the value readout inside the slider's width:
    // each slider is at least as wide as its caption plus the readout box
    const int dryNeed = SbTextFit::labelWidth(*mDryLabel) + mDrySlider->getTextBoxWidth() - 3;
    const int outNeed = SbTextFit::labelWidth(*mOutGainLabel) + mOutGainSlider->getTextBoxWidth() - 3;
    const int inRightMin = jmax(minSliderWidth, 2*mutew + 16, 4 + dryNeed);
    const int outSliderMin = jmax(minSliderWidth, outNeed);

    inGainBox.items.clear();
    inGainBox.flexDirection = FlexBox::Direction::row;
    //inGainBox.items.add(FlexItem(minKnobWidth, minitemheight, *mInGainSlider).withMargin(0).withFlex(1));
    //inGainBox.items.add(FlexItem(choicew, minitemheight, *mSendChannelsLabel).withMargin(0).withFlex(0.5));
    inGainBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.1));
    inGainBox.items.add(FlexItem(choicew, minitemheight, *mSendChannelsChoice).withMargin(0).withFlex(1).withMaxWidth(160));
    inGainBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.1));

    dryBox.items.clear();
    dryBox.flexDirection = FlexBox::Direction::row;
    dryBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(0));
    dryBox.items.add(FlexItem(minKnobWidth, minitemheight, *mDrySlider).withMargin(0).withFlex(1));

    
    outBox.items.clear();
    outBox.flexDirection = FlexBox::Direction::column;
    outBox.items.add(FlexItem(minKnobWidth, minitemheight, *mOutGainSlider).withMargin(0).withFlex(1)); //.withAlignSelf(FlexItem::AlignSelf::center));

    inMeterBox.items.clear();
    inMeterBox.flexDirection = FlexBox::Direction::column;
    inMeterBox.items.add(FlexItem(inmeterwidth, minitemheight, *inputMeter).withMargin(0).withFlex(1).withMaxWidth(inmeterwidth).withAlignSelf(FlexItem::AlignSelf::center));

    mainMeterBox.items.clear();
    mainMeterBox.flexDirection = FlexBox::Direction::column;
    // The bottom row is taller to give the output VU more height
    const int bottomRowH = minitemheight * 2 + 4;
    mainMeterBox.items.add(FlexItem(outmeterwidth, bottomRowH - 4, *outputMeter).withMargin(0).withFlex(1).withMaxWidth(outmeterwidth).withAlignSelf(FlexItem::AlignSelf::center));
    
    inputPannerBox.items.clear();
    inputPannerBox.flexDirection = FlexBox::Direction::row;
    inputPannerBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.2));
    inputPannerBox.items.add(FlexItem(inmixw, minitemheight, *mInMixerButton).withMargin(0).withFlex(1).withMaxWidth(160 - mutew - 3));
    inputPannerBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0));
    inputPannerBox.items.add(FlexItem(mutew, minitemheight, *mInMuteButton).withMargin(0).withFlex(0.0));
    //inputPannerBox.items.add(FlexItem(mutew, minitemheight, *mInEffectsButton).withMargin(0).withFlex(0));
    inputPannerBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.2));

    inputLeftBox.items.clear();
    inputLeftBox.flexDirection = FlexBox::Direction::column;
    inputLeftBox.items.add(FlexItem(choicew + 4, minitemheight, inGainBox).withMargin(0).withFlex(1)); //.withMaxWidth(isNarrow ? 160 : 120));
    inputLeftBox.items.add(FlexItem(4, 4).withMargin(0).withFlex(0));
    inputLeftBox.items.add(FlexItem(mutew+inmixw + 10, minitemheight, inputPannerBox).withMargin(0).withFlex(1)); //.withMaxWidth(maxPannerWidth));

    inputButtonBox.items.clear();
    inputButtonBox.flexDirection = FlexBox::Direction::row;
    inputButtonBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(1.0));   // SOLO sits right next to the soundboard icon
    inputButtonBox.items.add(FlexItem(mutew, minitemheight, *mInSoloButton).withMargin(0).withFlex(0) ); //.withMaxWidth(maxPannerWidth));
    inputButtonBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(0));
    //inputButtonBox.items.add(FlexItem(mutew, minitemheight, *mMonDelayButton).withMargin(0).withFlex(0) ); //.withMaxWidth(maxPannerWidth));
    inputButtonBox.items.add(FlexItem(3, 4));
    inputButtonBox.items.add(FlexItem(toolwidth, minitemheight, *mSoundboardButton).withMargin(0).withFlex(0) ); //.withMaxWidth(maxPannerWidth));
    inputButtonBox.items.add(FlexItem(7, 6).withMargin(0).withFlex(0));
    inputButtonBox.items.add(FlexItem(toolwidth, minitemheight, *mChatButton).withMargin(0).withFlex(0) ); //.withMaxWidth(maxPannerWidth));
    inputButtonBox.items.add(FlexItem(7, 6).withMargin(0).withFlex(0));

    inputRightBox.items.clear();
    inputRightBox.flexDirection = FlexBox::Direction::column;
    inputRightBox.items.add(FlexItem(minSliderWidth, minitemheight, dryBox).withMargin(0).withFlex(1)); //.withMaxWidth(isNarrow ? 160 : 120));
    inputRightBox.items.add(FlexItem(4, 4).withMargin(0).withFlex(0));
    inputRightBox.items.add(FlexItem(2*mutew + 10, minitemheight, inputButtonBox).withMargin(0).withFlex(1)); //.withMaxWidth(maxPannerWidth));

    inputMainBox.items.clear();
    inputMainBox.flexDirection = FlexBox::Direction::row;
    inputMainBox.items.add(FlexItem(jmax(choicew + 4, 2*mutew + 16), minitemheight + minitemheight + 4, inputLeftBox).withMargin(0).withFlex(1)); //.withMaxWidth(isNarrow ? 160 : 120));
    inputMainBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(0));
    inputMainBox.items.add(FlexItem(inmeterwidth, minitemheight, inMeterBox).withMargin(0).withFlex(0));
    inputMainBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(0));
    inputMainBox.items.add(FlexItem(inRightMin, minitemheight + minitemheight +4, inputRightBox).withMargin(0).withFlex(1)) ; //.withMaxWidth(isNarrow ? 160 : 120));

    int minmainw = jmax(minPannerWidth, 2*mutew + 8) + inmeterwidth + jmax(minPannerWidth, 2*mutew + 8);
    
    outputMainBox.items.clear();
    outputMainBox.flexDirection = FlexBox::Direction::row;
    outputMainBox.alignItems = FlexBox::AlignItems::center;   // Controls stay centred in the taller row
    outputMainBox.items.add(FlexItem(7, 6).withMargin(0).withFlex(0));
    outputMainBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(0));
    outputMainBox.items.add(FlexItem(toolwidth, minitemheight, *mEffectsButton).withMargin(0).withFlex(0));
    outputMainBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(0));
    outputMainBox.items.add(FlexItem(outSliderMin, minitemheight, outBox).withMargin(0).withFlex(1)); //.withMaxWidth(isNarrow ? 160 : 120));
    outputMainBox.items.add(FlexItem(4, 6).withMargin(0).withFlex(0));
    outputMainBox.items.add(FlexItem(outmeterwidth, bottomRowH - 4, mainMeterBox).withMargin(0).withFlex(0));   // Tall output VU
    if (isNarrow) {
        outputMainBox.items.add(FlexItem(21, 6).withMargin(0).withFlex(0));
    } else {
        outputMainBox.items.add(FlexItem(16, 6).withMargin(0).withFlex(0));        
    }
    int outRowMin = 0;
    for (auto & item : outputMainBox.items) outRowMin += (int) std::ceil(item.minWidth);

    
    paramsBox.items.clear();
    paramsBox.flexDirection = FlexBox::Direction::column;
    paramsBox.items.add(FlexItem(minmainw, minitemheight + minitemheight + 4, inputMainBox).withMargin(2).withFlex(0));



    // Stage and name lines may elide down to a short stub (whole in the hover then)
    const int stageLabelMin = 40;
    const int stageBlockMin = iconwidth + 2 + stageLabelMin;
    // Placeholder and every listed instrument whole at the box's smallest, never just "..."
    int instrumentMinWidth = 110;
    {
        const Font valueFont (15.0f * SonoLookAndFeel::getFontScale());
        instrumentMinWidth = jmax(instrumentMinWidth, SbTextFit::textWidth(valueFont, mMainInstrumentCombo->getTextWhenNothingSelected()) + 24);
        for (const auto & choice : ConnectView::instrumentChoices())
            instrumentMinWidth = jmax(instrumentMinWidth, SbTextFit::textWidth(valueFont, choice) + 24);
    }
    // What the stage, the own name and the instrument need to show in full: the band's free space goes to them first
    mTopBandText = mMainGroupLabel->getText() + "\n" + mMainUserLabel->getText() + "\n" + mMainInstrumentCombo->getText()
                   + "\n" + String(mMainPeerLabel->getText().length());
    const auto labelNeed = [] (Label & l) { return (int) std::ceil (l.getFont().getStringWidthFloat (l.getText())) + 11; };
    const int linkArrowCol = 26;   // the stage menu arrow's own column, right of both names
    const int stageBlockNeed = jmax(stageBlockMin, iconwidth + 2 + jmax(labelNeed(*mMainGroupLabel), labelNeed(*mMainUserLabel)) + linkArrowCol);
    const String instrumentText = mMainInstrumentCombo->getText().isNotEmpty() ? mMainInstrumentCombo->getText()
                                                                               : mMainInstrumentCombo->getTextWhenNothingSelected();
    const int instrumentNeed = jmax(instrumentMinWidth, (int) std::ceil (Font (15.0f).getStringWidthFloat (instrumentText)) + 24);
    const int peerCountW = jmax(34, SbTextFit::labelWidth(*mMainPeerLabel));   // two-digit player counts whole

    mainGroupBox.items.clear();
    mainGroupBox.flexDirection = FlexBox::Direction::row;
    //mainGroupBox.items.add(FlexItem(24, minitemheight/2, *mMainPeerLabel).withMargin(0).withFlex(0));
    mainGroupBox.items.add(FlexItem(iconwidth, iconheight, *mMainGroupImage).withMargin(0).withFlex(0));
    mainGroupBox.items.add(FlexItem(2, 4));
    mainGroupBox.items.add(FlexItem(stageLabelMin, minitemheight/2 + 4, *mMainGroupLabel).withMargin(0).withFlex(1));   // Taller rows for the bigger type
    mainGroupBox.items.add(FlexItem(linkArrowCol, 4).withFlex(0));


    mainUserBox.items.clear();
    mainUserBox.flexDirection = FlexBox::Direction::row;
    //mainUserBox.items.add(FlexItem(24, 4));
    mainUserBox.items.add(FlexItem(iconwidth, iconheight, *mMainPersonImage).withMargin(0).withFlex(0));
    mainUserBox.items.add(FlexItem(2, 4));
    mainUserBox.items.add(FlexItem(stageLabelMin, minitemheight/2 + 2, *mMainUserLabel).withMargin(0).withFlex(1));
    mainUserBox.items.add(FlexItem(linkArrowCol, 4).withFlex(0));

    mainGroupUserBox.items.clear();
    mainGroupUserBox.flexDirection = FlexBox::Direction::column;
    //mainGroupUserBox.items.add(FlexItem(2, 2));
    mainGroupUserBox.items.add(FlexItem(stageBlockMin, minitemheight/2 + 4, mainGroupBox).withMargin(0).withFlex(0));
    mainGroupUserBox.items.add(FlexItem(2, 2));
    mainGroupUserBox.items.add(FlexItem(stageBlockMin, minitemheight/2 + 2, mainUserBox).withMargin(0).withFlex(0));
    mainGroupUserBox.items.add(FlexItem(2, 2));

    mainGroupLayoutBox.items.clear();
    mainGroupLayoutBox.flexDirection = FlexBox::Direction::row;
    mainGroupLayoutBox.items.add(FlexItem(1, 4));
    mainGroupLayoutBox.items.add(FlexItem(toolwidth, minitemheight, *mPeerLayoutMinimalButton).withMargin(0).withFlex(0));
    mainGroupLayoutBox.items.add(FlexItem(toolwidth, minitemheight, *mPeerLayoutFullButton).withMargin(0).withFlex(0));
    //mainGroupLayoutBox.items.add(FlexItem(3, 4));
    //mainGroupLayoutBox.items.add(FlexItem(toolwidth, minitemheight, *mChatButton).withMargin(0).withFlex(0) ); //.withMaxWidth(maxPannerWidth));
    mainGroupLayoutBox.items.add(FlexItem(4, 4));
    // The stage and name block is only there while on a stage; without it the instrument box follows the layout buttons
    const bool stageShown = mMainGroupLabel->getText().isNotEmpty();
    mMainGroupLabel->setVisible(stageShown);
    mMainUserLabel->setVisible(stageShown);
    if (stageShown) {
        mainGroupLayoutBox.items.add(FlexItem(peerCountW, minitemheight + 10, *mMainPeerLabel).withMargin(0).withFlex(0));
        mainGroupLayoutBox.items.add(FlexItem(stageBlockMin, minitemheight + 10, mainGroupUserBox).withMargin(0).withFlex(1, 1, (float) stageBlockNeed));   // +10 px band
        mainGroupLayoutBox.items.add(FlexItem(4, 4));
    }
    // Instrument box beside the stage and name, as tall as both lines. Both ask for what their text needs and give
    // way together, down to their minimums, only when the band has no more room
    mainGroupLayoutBox.items.add(FlexItem(instrumentMinWidth, minitemheight + 10, *mMainInstrumentCombo).withMargin(0).withFlex(0.35f, 1, (float) instrumentNeed).withMaxWidth((float) jmax(160, instrumentNeed)));
    const bool videoShown = processor.isConnectedToServer() && processor.getCurrentJoinedGroup().isNotEmpty() && !isReallyNarrow;
    const int connectNeed = 1 + 2 * toolwidth + 4 + (stageShown ? peerCountW + stageBlockNeed + 4 : 0) + instrumentNeed + (videoShown ? 5 + toolwidth : 0);
    const int bandMin = 1 + 2 * toolwidth + 4 + (stageShown ? peerCountW + stageBlockMin + 4 : 0) + instrumentMinWidth + (videoShown ? 5 + toolwidth : 0);
    if (videoShown) {
        mainGroupLayoutBox.items.add(FlexItem(3, 4).withMargin(1).withFlex(0.0));
        mainGroupLayoutBox.items.add(FlexItem(toolwidth, minitemheight, *mVideoButton).withMargin(0).withFlex(0));
        mVideoButton->setVisible(true);
    }
    else {
        mVideoButton->setVisible(false);
    }



    connectBox.items.clear();
    connectBox.flexDirection = FlexBox::Direction::column;
    connectBox.items.add(FlexItem(4, 2));
    connectBox.items.add(FlexItem(minButtonWidth, minitemheight, titleBox).withMargin(0).withFlex(1));
    connectBox.items.add(FlexItem(4, 4));
    connectBox.items.add(FlexItem(minButtonWidth, minitemheight + 10, mainGroupLayoutBox).withMargin(0).withFlex(1));   
    connectBox.items.add(FlexItem(4, 2));

    titleBox.items.clear();
    titleBox.flexDirection = FlexBox::Direction::row;
    titleBox.items.add(FlexItem(2, 20).withMargin(1).withFlex(0));
    titleBox.items.add(FlexItem(minitemheight - 8, minitemheight - 12, *mSettingsButton).withMargin(1).withMaxWidth(44).withFlex(0));
    const int titleW = jmax(132, SbTextFit::labelWidth(*mTitleLabel));
    titleBox.items.add(FlexItem(titleW, 20, *mTitleLabel).withMargin(1).withFlex(0));
    if (iaaConnected) {
        titleBox.items.add(FlexItem(4, 4).withMargin(1).withFlex(0.0));
        titleBox.items.add(FlexItem(minitemheight, minitemheight, *mIAAHostButton).withMargin(0).withFlex(0));
    }
    titleBox.items.add(FlexItem(4, 4).withMargin(1).withFlex(0.0));
    // Both captions of the Connect button and the Stages caption whole
    const int connectButtonW = jmax(minButtonWidth, SbTextFit::buttonWidth(*mConnectButton, minitemheight, TRANS("Connect...")),
                                    SbTextFit::buttonWidth(*mConnectButton, minitemheight, TRANS("Disconnect")));
    titleBox.items.add(FlexItem(connectButtonW, minitemheight, *mConnectButton).withMargin(0).withFlex(1));
    if (mStagesButton->isVisible()) {
        titleBox.items.add(FlexItem(4, 4).withMargin(1).withFlex(0.0));
        titleBox.items.add(FlexItem(jmax(72, SbTextFit::buttonWidth(*mStagesButton, minitemheight)), minitemheight, *mStagesButton).withMargin(0).withFlex(0));
    }
    int titleRowMin = 0;
    for (auto & item : titleBox.items) titleRowMin += (int) std::ceil(item.minWidth + item.margin.left + item.margin.right);
    // Narrowest the connect side can be before its title row or its band runs into the input controls
    const int connectMin = jmax(280, titleRowMin, bandMin);
    // The globe "Connect to Other" button (stock SonoBus public-rooms browser) has no
    // meaning on a private hub; never shown.
    mAltConnectButton->setVisible(false);

    
    // The input controls keep exactly what their own row needs (its items plus the 2-px margin)
    const int paramsNeed = jmax(choicew + 4, 2*mutew + 16) + 4 + inmeterwidth + 4 + inRightMin + 4;
    // Side by side only while the connect side shows its text whole beside the input controls (mainBox and item
    // margins included); below that the two stack and each gets the full width
    mBandWholeWidth = 6 + jmax(connectMin, connectNeed) + 4 + 1 + paramsNeed + 4;

    middleBox.items.clear();
    int midboxminheight =  minitemheight * 2 + 18;   // as tall as the connect side (title row and the taller band)
    int midboxminwidth = 296;
    
    if (isNarrow || mBandStacked) {
        middleBox.flexDirection = FlexBox::Direction::column;
        middleBox.items.add(FlexItem(150, minitemheight*2 + 18, connectBox).withMargin(2).withFlex(0));   // +10 for the bigger group/user band
        middleBox.items.add(FlexItem(5, 2));
        middleBox.items.add(FlexItem(100, minitemheight + minitemheight + 6, paramsBox).withMargin(2).withFlex(0));
        middleBox.items.add(FlexItem(6, 2));

        //midboxminheight = (minitemheight*1.5 + minitemheight * 2 + 20);
        midboxminwidth = 190;

        midboxminheight = 0;
        for (auto & item : middleBox.items) {
            midboxminheight += item.minHeight;
        }

    } else {
        middleBox.flexDirection = FlexBox::Direction::row;        
        // The connect side asks for room for the stage, name and instrument box and takes only the input controls'
        // spare room
        middleBox.items.add(FlexItem(connectMin, minitemheight*2+18 , connectBox).withMargin(2).withFlex(1.5, 1, (float) jmax(420, connectNeed, connectMin)).withMaxWidth((float) jmax(470, connectNeed, connectMin)));
        middleBox.items.add(FlexItem(1, 1).withMaxWidth(3).withFlex(0.5));
        middleBox.items.add(FlexItem(paramsNeed, minitemheight + minitemheight, paramsBox).withMargin(2).withFlex(4));

        midboxminwidth = 0;
        for (auto & item : middleBox.items) {
            midboxminwidth += item.minWidth;
        }

    }



    toolbarTextBox.items.clear();
    toolbarTextBox.flexDirection = FlexBox::Direction::column;
    toolbarTextBox.items.add(FlexItem(40, minitemheight/2, *mTopologyModeLabel).withMargin(0).withFlex(0));
    toolbarTextBox.items.add(FlexItem(40, minitemheight/2, *mMainStatusLabel).withMargin(0).withFlex(1));


    // Metronome pop-up: knob captions and sync buttons whole (the pop-up is sized from these minimums)
    const int metKnobW = jmax(minKnobWidth, SbTextFit::labelWidth(*mMetLevelSliderLabel), SbTextFit::labelWidth(*mMetTempoSliderLabel));
    const int metSyncHostW = SbTextFit::buttonWidth(*mMetSyncButton, minitemheight);
    const int metSyncFileW = SbTextFit::buttonWidth(*mMetSyncFileButton, minitemheight);
    const int metSyncW = jmax(80, JUCEApplicationBase::isStandaloneApp() ? metSyncFileW : metSyncHostW + 2 + metSyncFileW);

    metVolBox.items.clear();
    metVolBox.flexDirection = FlexBox::Direction::column;
    metVolBox.items.add(FlexItem(metKnobW, knoblabelheight, *mMetLevelSliderLabel).withMargin(0).withFlex(0));
    metVolBox.items.add(FlexItem(minKnobWidth, minitemheight, *mMetLevelSlider).withMargin(0).withFlex(1));

    metTempoBox.items.clear();
    metTempoBox.flexDirection = FlexBox::Direction::column;
    metTempoBox.items.add(FlexItem(metKnobW, knoblabelheight, *mMetTempoSliderLabel).withMargin(0).withFlex(0));
    metTempoBox.items.add(FlexItem(minKnobWidth, minitemheight, *mMetTempoSlider).withMargin(0).withFlex(1));

    metSendSyncBox.items.clear();
    metSendSyncBox.flexDirection = FlexBox::Direction::row;
    if (!JUCEApplicationBase::isStandaloneApp()) {
        metSendSyncBox.items.add(FlexItem(metSyncHostW, minitemheight, *mMetSyncButton).withMargin(0).withFlex(1));
        metSendSyncBox.items.add(FlexItem(2, 5).withMargin(0).withFlex(0));
    }
    metSendSyncBox.items.add(FlexItem(metSyncFileW, minitemheight, *mMetSyncFileButton).withMargin(0).withFlex(1));


    metSendBox.items.clear();
    metSendBox.flexDirection = FlexBox::Direction::column;
    metSendBox.items.add(FlexItem(metSyncW, minitemheight, metSendSyncBox).withMargin(0).withFlex(0));
    metSendBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(1));
    metSendBox.items.add(FlexItem(60, minitemheight, *mMetSendButton).withMargin(0).withFlex(0));

    metBox.items.clear();
    metBox.flexDirection = FlexBox::Direction::row;
    metBox.items.add(FlexItem(metKnobW, minitemheight, metTempoBox).withMargin(0).withFlex(1));
    metBox.items.add(FlexItem(metKnobW, minitemheight, metVolBox).withMargin(0).withFlex(1));
    metBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0));
    metBox.items.add(FlexItem(metSyncW, minitemheight, metSendBox).withMargin(2).withFlex(1));

    
    // effects: every knob column as wide as the widest knob caption, the style choice as wide as its longest name
    // (the pop-up is sized from these minimums)
    const int revKnobW = jmax(jmax(minKnobWidth, SbTextFit::labelWidth(*mReverbPreDelayLabel), SbTextFit::labelWidth(*mReverbLevelLabel)),
                              SbTextFit::labelWidth(*mReverbSizeLabel), SbTextFit::labelWidth(*mReverbDampingLabel));
    const int revTitleW = jmax(minKnobWidth, SbTextFit::labelWidth(*mReverbTitleLabel));
    const int revModelW = jmax(minKnobWidth, SbTextFit::widestText(Font(15.0f * SonoLookAndFeel::getFontScale()),
                                                                   { TRANS("Freeverb"), TRANS("MVerb"), TRANS("Zita") }) + 22 + 10 + 2);

    reverbSizeBox.items.clear();
    reverbSizeBox.flexDirection = FlexBox::Direction::column;
    reverbSizeBox.items.add(FlexItem(minKnobWidth, knoblabelheight, *mReverbSizeLabel).withMargin(0).withFlex(0));
    reverbSizeBox.items.add(FlexItem(minKnobWidth, minitemheight, *mReverbSizeSlider).withMargin(0).withFlex(1));

    reverbLevelBox.items.clear();
    reverbLevelBox.flexDirection = FlexBox::Direction::column;
    reverbLevelBox.items.add(FlexItem(minKnobWidth, knoblabelheight, *mReverbLevelLabel).withMargin(0).withFlex(0));
    reverbLevelBox.items.add(FlexItem(minKnobWidth, minitemheight, *mReverbLevelSlider).withMargin(0).withFlex(1));

    reverbDampBox.items.clear();
    reverbDampBox.flexDirection = FlexBox::Direction::column;
    reverbDampBox.items.add(FlexItem(minKnobWidth, knoblabelheight, *mReverbDampingLabel).withMargin(0).withFlex(0));
    reverbDampBox.items.add(FlexItem(minKnobWidth, minitemheight, *mReverbDampingSlider).withMargin(0).withFlex(1));

    reverbPreDelayBox.items.clear();
    reverbPreDelayBox.flexDirection = FlexBox::Direction::column;
    reverbPreDelayBox.items.add(FlexItem(minKnobWidth, knoblabelheight, *mReverbPreDelayLabel).withMargin(0).withFlex(0));
    reverbPreDelayBox.items.add(FlexItem(minKnobWidth, minitemheight, *mReverbPreDelaySlider).withMargin(0).withFlex(1));

    
    reverbCheckBox.items.clear();
    reverbCheckBox.flexDirection = FlexBox::Direction::row;
    reverbCheckBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(0));
    reverbCheckBox.items.add(FlexItem(minKnobWidth, minitemheight, *mReverbEnabledButton).withMargin(0).withFlex(0));
    reverbCheckBox.items.add(FlexItem(revTitleW, minitemheight, *mReverbTitleLabel).withMargin(0).withFlex(2));
    reverbCheckBox.items.add(FlexItem(revModelW, minitemheight, *mReverbModelChoice).withMargin(0).withFlex(1));
    reverbCheckBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(0));


    
    reverbKnobBox.items.clear();
    reverbKnobBox.flexDirection = FlexBox::Direction::row;
    reverbKnobBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(0));
    reverbKnobBox.items.add(FlexItem(revKnobW, minitemheight, reverbPreDelayBox).withMargin(0).withFlex(1));
    reverbKnobBox.items.add(FlexItem(revKnobW, minitemheight, reverbLevelBox).withMargin(0).withFlex(1));
    reverbKnobBox.items.add(FlexItem(revKnobW, minitemheight, reverbSizeBox).withMargin(0).withFlex(1));
    reverbKnobBox.items.add(FlexItem(revKnobW, minitemheight, reverbDampBox).withMargin(0).withFlex(1));
    reverbKnobBox.items.add(FlexItem(5, 5).withMargin(0).withFlex(0));

    reverbBox.items.clear();
    reverbBox.flexDirection = FlexBox::Direction::column;
    reverbBox.items.add(FlexItem(6, 5).withMargin(0).withFlex(0));
    reverbBox.items.add(FlexItem(100, minitemheight, reverbCheckBox).withMargin(0).withFlex(0));
    reverbBox.items.add(FlexItem(6, 5).withMargin(0).withFlex(0));
    reverbBox.items.add(FlexItem(100, knoblabelheight + minitemheight, reverbKnobBox).withMargin(0).withFlex(1));

    
    effectsBox.items.clear();
    effectsBox.flexDirection = FlexBox::Direction::column;
    effectsBox.items.add(FlexItem(minKnobWidth, knoblabelheight + minitemheight + 10, reverbBox).withMargin(0).withFlex(1));
    
    
    toolbarBox.items.clear();
    toolbarBox.flexDirection = FlexBox::Direction::row;
    toolbarBox.alignItems = FlexBox::AlignItems::center;   // Taller bottom row, controls vertically centred
    toolbarBox.items.add(FlexItem(7, 6).withMargin(0).withFlex(0));
    toolbarBox.items.add(FlexItem(toolwidth, minitemheight, *mMainMuteButton).withMargin(0).withFlex(0));
    toolbarBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.1).withMaxWidth(8));
    toolbarBox.items.add(FlexItem(toolwidth, minitemheight, *mMainRecvMuteButton).withMargin(0).withFlex(0));
    toolbarBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.1).withMaxWidth(8));
    toolbarBox.items.add(FlexItem(toolwidth, minitemheight, *mMainPushToTalkButton).withMargin(0).withFlex(0));
    toolbarBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.1));
    toolbarBox.items.add(FlexItem(toolwidth, minitemheight, *mMetEnableButton).withMargin(0).withFlex(0).withMaxHeight(minitemheight+2).withAlignSelf(FlexItem::AlignSelf::center));
    toolbarBox.items.add(FlexItem(36, minitemheight, *mMetConfigButton).withMargin(0).withFlex(0).withMaxHeight(minitemheight+2).withAlignSelf(FlexItem::AlignSelf::center));
    toolbarBox.items.add(FlexItem(2, 5).withMargin(0).withFlex(0.1));

   
#if JUCE_IOS || JUCE_ANDROID
#else
    if (processor.getCurrentJoinedGroup().isEmpty() && processor.getNumberRemotePeers() > 1) {
        toolbarBox.items.add(FlexItem(6, 6).withMargin(1).withFlex(0.2));
        const int patchbayW = jmax(60, SbTextFit::buttonWidth(*mPatchbayButton, minitemheight));
        toolbarBox.items.add(FlexItem(patchbayW, minitemheight, *mPatchbayButton).withMargin(2).withFlex(0.5).withMaxWidth(jmax(120, patchbayW)));
    }
#endif

    if (mRecordingButton) {

        transportVBox.items.clear();
        transportVBox.flexDirection = FlexBox::Direction::column;

        transportBox.items.clear();
        transportBox.flexDirection = FlexBox::Direction::row;

        transportWaveBox.items.clear();
        transportWaveBox.flexDirection = FlexBox::Direction::row;

        transportWaveBox.items.add(FlexItem(isNarrow ? 11 : 5, 6).withMargin(0).withFlex(0));
        transportWaveBox.items.add(FlexItem(100, minitemheight, *mWaveformThumbnail).withMargin(0).withFlex(1));
        transportWaveBox.items.add(FlexItem(isNarrow ? 17 : 3, 6).withMargin(0).withFlex(0));

        transportBox.items.add(FlexItem(9, 6).withMargin(0).withFlex(0));
        transportBox.items.add(FlexItem(mintoolwidth, minitemheight, *mPlayButton).withMargin(0).withFlex(1).withMaxWidth(toolwidth));
        transportBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0));
        transportBox.items.add(FlexItem(mintoolwidth, minitemheight, *mSkipBackButton).withMargin(0).withFlex(1).withMaxWidth(toolwidth));
        transportBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0));
        transportBox.items.add(FlexItem(mintoolwidth, minitemheight, *mLoopButton).withMargin(0).withFlex(1).withMaxWidth(toolwidth));
        transportBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0));
        transportBox.items.add(FlexItem(40, minitemheight, *mFileMenuButton).withMargin(0).withFlex(0));
        
        if ( ! isNarrow) {
            transportBox.items.add(FlexItem(3, 6, transportWaveBox).withMargin(0).withFlex(1));  

            transportVBox.items.add(FlexItem(3, minitemheight, transportBox).withMargin(0).withFlex(0));              
        }
        else {
            transportBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0.1));

            transportVBox.items.add(FlexItem(3, minitemheight, transportWaveBox).withMargin(0).withFlex(0));  
            transportVBox.items.add(FlexItem(3, 3).withMargin(0).withFlex(0));
            transportVBox.items.add(FlexItem(3, minitemheight, transportBox).withMargin(0).withFlex(0));  
        }
            
        transportBox.items.add(FlexItem(minKnobWidth, minitemheight, *mPlaybackSlider).withMargin(0).withFlex(0));
        transportBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0));
        transportBox.items.add(FlexItem(mintoolwidth, minitemheight, *mFileSendAudioButton).withMargin(0).withFlex(1).withMaxWidth(toolwidth));
        transportBox.items.add(FlexItem(3, 6).withMargin(0).withFlex(0));
        transportBox.items.add(FlexItem(mintoolwidth, minitemheight, *mDismissTransportButton).withMargin(0).withFlex(1).withMaxWidth(toolwidth));
#if JUCE_IOS || JUCE_ANDROID
        transportBox.items.add(FlexItem(6, 6).withMargin(1).withFlex(0));
#else
        transportBox.items.add(FlexItem(14, 6).withMargin(1).withFlex(0));        
#endif

        toolbarBox.items.add(FlexItem(toolwidth, minitemheight, *mRecordingButton).withMargin(0).withFlex(0));
        toolbarBox.items.add(FlexItem(2, 6).withMargin(0).withFlex(0.1).withMaxWidth(6));
        toolbarBox.items.add(FlexItem(toolwidth, minitemheight, *mFileBrowseButton).withMargin(0).withFlex(0));
    }

    if (!isNarrow) {
        toolbarBox.items.add(FlexItem(1, 5).withMargin(0).withFlex(0.1));
        toolbarBox.items.add(FlexItem(jmax(120, outRowMin), bottomRowH, outputMainBox).withMargin(0).withFlex(1).withMaxWidth(jmax(390, outRowMin)));   // Tall output VU
        toolbarBox.items.add(FlexItem(6, 6).withMargin(0).withFlex(0));
    }
    else {    
        toolbarBox.items.add(FlexItem(14, 6).withMargin(0).withFlex(0));
    }
    // The bottom row with the output controls in it has to fit side by side as well
    int toolbarMin = 0;
    for (auto & item : toolbarBox.items) toolbarMin += (int) std::ceil(item.minWidth + item.margin.left + item.margin.right);
    if (isNarrow) toolbarMin += 1 + jmax(120, outRowMin - 5) + 6 - 14;
    mWideMinWidth = toolbarMin;
    

    
    int minheight = 0;
    
    mainBox.items.clear();
    mainBox.flexDirection = FlexBox::Direction::column;    
    mainBox.items.add(FlexItem(midboxminwidth, midboxminheight, middleBox).withMargin(3).withFlex(0)); minheight += midboxminheight;
    mainBox.items.add(FlexItem(120, 50, *mMainViewport).withMargin(3).withFlex(3)); minheight += 50 + 6;
    mainBox.items.add(FlexItem(10, 2).withFlex(0)); minheight += 2;

    if (!mCurrentAudioFile.isEmpty()) {
        mainBox.items.add(FlexItem(4, 5).withMargin(0).withFlex(0)); minheight += 5;
        if (isNarrow) {
            mainBox.items.add(FlexItem(100, 2*minitemheight + 3, transportVBox).withMargin(2).withFlex(0)); minheight += 2*minitemheight + 3;
        }
        else {
            mainBox.items.add(FlexItem(100, minitemheight, transportVBox).withMargin(2).withFlex(0)); minheight += minitemheight;
        }
        mainBox.items.add(FlexItem(4, 11).withMargin(0).withFlex(0)); minheight += 11;
    }
    
    if (isNarrow) {
        mainBox.items.add(FlexItem(100, bottomRowH, outputMainBox).withMargin(0).withFlex(0)); 
        mainBox.items.add(FlexItem(4, 4).withMargin(0).withFlex(0));
        minheight += minitemheight + 8;
    }
    mainBox.items.add(FlexItem(100, bottomRowH, toolbarBox).withMargin(0).withFlex(0)); minheight += bottomRowH + 6;   // Taller bottom row
    mainBox.items.add(FlexItem(10, 6).withFlex(0));
        

}

void SonobusAudioProcessorEditor::showPopTip(const String & message, int timeoutMs, Component * target, int maxwidth)
{
    // pop tips are visual only; also speak them for screen reader users
    SonoAccessibility::announce(message);

    if (!popTip) {
        popTip = std::make_unique<BubbleMessageComponent>();
    }
    
    popTip->setAllowedPlacement(BubbleMessageComponent::BubblePlacement::above | BubbleMessageComponent::BubblePlacement::below);
    
    if (target) {
        if (auto * parent = target->findParentComponentOfClass<AudioProcessorEditor>()) {
            parent->addChildComponent (popTip.get());
            parent->toFront(false);
        }
        else {
            addChildComponent(popTip.get());            
        }
    }
    else 
    {
        addChildComponent(popTip.get());
    }
    
    
    AttributedString text(message);
    text.setJustification (Justification::centred);
    text.setColour (findColour (TextButton::textColourOffId));
    text.setFont(Font(12));
    if (target) {
        popTip->showAt(target, text, timeoutMs);
    }
    else {
        Rectangle<int> topbox(getWidth()/2 - maxwidth/2, 0, maxwidth, 2);
        popTip->showAt(topbox, text, timeoutMs);
    }

    popTip->toFront(false);

    //Timer::callAfterDelay(200, [message]() {
    //    AccessibilityHandler::postAnnouncement(message, AccessibilityHandler::AnnouncementPriority::high);
    //});
}


void SonobusAudioProcessorEditor::showFilePopupMenu(Component * source)
{
    Array<GenericItemChooserItem> items;
    items.add(GenericItemChooserItem(TRANS("Trim to New")));
#if JUCE_IOS || JUCE_ANDROID
    items.add(GenericItemChooserItem(TRANS("Share File")));    
#else
    items.add(GenericItemChooserItem(TRANS("Reveal File")));
#endif
    
    Component* dw = this; 
    
    
    Rectangle<int> bounds =  dw->getLocalArea(nullptr, source->getScreenBounds());
    
    GenericItemChooser::launchPopupChooser(items, bounds, dw, this, 1000);
}




void SonobusAudioProcessorEditor::genericItemChooserSelected(GenericItemChooser *comp, int index)
{
    int choosertag = comp->getTag();

    if (choosertag == 1000) {
        if (index == 0) {
            // trim to new
            trimCurrentAudioFile(false);
        }
        else if (index == 1) {
#if JUCE_IOS || JUCE_ANDROID
            // share
            Array<URL> urlarray;
            SafePointer<SonobusAudioProcessorEditor> safeThis(this);
            urlarray.add(mCurrentAudioFile);
            mScopedShareBox = ContentSharer::shareFilesScoped(urlarray, [safeThis](bool result, const String& msg){ DBG("url share returned " << (int)result << " : " << msg);
                safeThis->mScopedShareBox = {};
            });
#else
            // reveal
            if (mCurrentAudioFile.getFileName().isNotEmpty()) {
                mCurrentAudioFile.getLocalFile().revealToUser();
                return; // needed in case we are already gone (weird windows issue)
            }
#endif

        }
    }
    
    if (CallOutBox* const cb = comp->findParentComponentOfClass<CallOutBox>()) {
        cb->dismiss();
    }

}


void SonobusAudioProcessorEditor::changeListenerCallback (ChangeBroadcaster* source)
{
    if (source == mWaveformThumbnail.get()) {
        loadAudioFromURL(URL (mWaveformThumbnail->getLastDroppedFile()));
    } else if (source == &(processor.getTransportSource())) {
        updateTransportState();
    }
}

class SonobusAudioProcessorEditor::TrimFileJob : public ThreadPoolJob
{
public:
    TrimFileJob(SonobusAudioProcessorEditor * parent_, const String & file_, double startPos_, double lenSecs_, bool replace_)
    : ThreadPoolJob("TrimFilesJob"), parent(parent_), file(file_), startPos(startPos_), lenSecs(lenSecs_), replaceExisting(replace_) {}
    
    JobStatus runJob ()
    {
        // AppState * app = AppState::getInstance();
        DBG("Starting trim file job");
        
        File sourcefile = File(file);
        File outputfile = sourcefile.getParentDirectory().getNonexistentChildFile(sourcefile.getFileNameWithoutExtension() + "-trim", sourcefile.getFileExtension());
        std::unique_ptr<AudioFormatReader> reader;
        reader.reset(parent->processor.getFormatManager().createReaderFor (sourcefile));
        
        bool success = false;
        
        if (reader != nullptr) {
            
            String pathname = outputfile.getFullPathName();

            std::unique_ptr<AudioFormat> audioFormat;
            int qualindex = 0;

            if (outputfile.getFileExtension().toLowerCase() == ".wav") {
                audioFormat = std::make_unique<WavAudioFormat>();
            }
            else if (outputfile.getFileExtension().toLowerCase() == ".ogg") {
                audioFormat = std::make_unique<OggVorbisAudioFormat>();
                qualindex = 8; // 256k
            }
            else {
                // default to flac
                audioFormat = std::make_unique<FlacAudioFormat>();
                if (outputfile.getFileExtension().toLowerCase() != ".flac") {
                    // force name to end in flac
                    outputfile = outputfile.getParentDirectory().getNonexistentChildFile(outputfile.getFileNameWithoutExtension(), ".flac");
                }
            }

            std::unique_ptr<FileOutputStream> fos (outputfile.createOutputStream());
            
            if (fos != nullptr) {
                // Now create a writer object that writes to our output stream...

                std::unique_ptr<AudioFormatWriter> writer;
                writer.reset(audioFormat->createWriterFor (fos.get(), reader->sampleRate, reader->numChannels, 16, {}, qualindex));
                
                if (writer != nullptr)
                {
                    fos.release(); // (passes responsibility for deleting the stream to the writer object that is now using it)
                    
                    writer->writeFromAudioReader(*reader, startPos * writer->getSampleRate(), lenSecs * writer->getSampleRate());
                
                    writer->flush();
                    success = true;
                }
                
                DBG("Finished trimming file JOB to: " << pathname);
            }
        }
        else {
            DBG("Error trimming file JOB to: " << file);
        }
        
        if (success && replaceExisting) {
            outputfile.moveFileTo(sourcefile);
            DBG("Moved " << outputfile.getFullPathName() << " to " << sourcefile.getFullPathName());
            
            // remove any meta file
            File metafname = sourcefile.getParentDirectory().getChildFile("." + sourcefile.getFileName() + ".json");
            metafname.deleteFile();
            
        }

        if (success) {
            parent->trimFinished(replaceExisting ? sourcefile.getFullPathName() : outputfile.getFullPathName());
        }
        
        
        return ThreadPoolJob::jobHasFinished;
    }
    
    SonobusAudioProcessorEditor * parent;
    String file;
    
    double startPos;
    double lenSecs;
    bool replaceExisting;
};

void SonobusAudioProcessorEditor::trimFinished(const String & trimmedFile)
{
    // load it up!
    mCurrentAudioFile = URL(File(trimmedFile));
    mReloadFile  = true;
    //mTrimDone = true;
    triggerAsyncUpdate();

}

void SonobusAudioProcessorEditor::trimCurrentAudioFile(bool replaceExisting)
{
    if (mCurrentAudioFile.getFileName().isNotEmpty()) {
        String selfile = mCurrentAudioFile.getLocalFile().getFullPathName();
        double startpos, looplen;
        mWaveformThumbnail->getLoopRangeSec(startpos, looplen);
        if (looplen < processor.getTransportSource().getLengthInSeconds()) {
            trimAudioFile(selfile, startpos, looplen, replaceExisting);
        }
    }

}

void SonobusAudioProcessorEditor::trimAudioFile(const String & fname, double startPos, double lenSecs, bool replaceExisting)
{

    mWorkPool->addJob(new TrimFileJob(this, fname, startPos, lenSecs, replaceExisting), true);

}


bool SonobusAudioProcessorEditor::setupLocalisation(const String & overrideLang)
{
    String displang = SystemStats::getDisplayLanguage();
    String lang = SystemStats::getDisplayLanguage();

    String origslang = lang.initialSectionNotContaining("_").initialSectionNotContaining("-").toLowerCase();

    // currently ignore the system default language if it's one of our
    // non-vetted translations
    if (origslang == "nl"
        || origslang == "ja") {
        // force default to english
        displang = lang = "en-us";
    }

    if (overrideLang.isNotEmpty()) {
        displang = lang = overrideLang;
    }

    LocalisedStrings::setCurrentMappings(nullptr);

    bool retval = false;

    int retbytes = 0;
    int retfbytes = 0;
    String region = SystemStats::getUserRegion();

    String sflang = lang.initialSectionNotContaining("_").toLowerCase().replace("-", "");
    String slang = lang.initialSectionNotContaining("_").initialSectionNotContaining("-").toLowerCase();

    String resname = String("localized_") + slang + String("_txt");
    String resfname = String("localized_") + sflang + String("_txt");
    String resfullfilename = String("localized_") + lang.toLowerCase() + String(".txt");
    String resfilename = String("localized_") + slang + String(".txt");

    const char * rawdata = BinaryData::getNamedResource(resname.toRawUTF8(), retbytes);
    const char * rawdataf = BinaryData::getNamedResource(resfname.toRawUTF8(), retfbytes);

    File   userfilename;
    if (JUCEApplication::isStandaloneApp() && mSettingsFolder.getFullPathName().isNotEmpty()) {
        userfilename = mSettingsFolder.getChildFile(resfullfilename);
        if (!userfilename.existsAsFile()) {
            userfilename = mSettingsFolder.getChildFile(resfilename);
        }
    }


    if (userfilename.existsAsFile()) {
        DBG("Found user localization file for language: " << lang << "  region: " << region << " displang: " <<  displang <<  "  - resname: " << resfname);
        LocalisedStrings * lstrings = new LocalisedStrings(userfilename.loadFileAsString(), true);

        LocalisedStrings::setCurrentMappings(lstrings);
        retval = true;
    }
    else if (rawdataf) {
        DBG("Found fulldisp localization for language: " << lang << "  region: " << region << " displang: " <<  displang <<  "  - resname: " << resfname);
        LocalisedStrings * lstrings = new LocalisedStrings(String::createStringFromData(rawdataf, retfbytes), true);

        LocalisedStrings::setCurrentMappings(lstrings);
        retval = true;
    }
    else if (rawdata) {
        DBG("Found localization for language: " << lang << "  region: " << region << " displang: " <<  displang <<  "  - resname: " << resname);
        LocalisedStrings * lstrings = new LocalisedStrings(String::createStringFromData(rawdata, retbytes), true);

        LocalisedStrings::setCurrentMappings(lstrings);
        retval = true;
    }
    else if (lang.startsWith("en")) {
        // special case, since untranslated is english
        retval = true;
    }
    else {
        DBG("Couldn't find mapping for lang: " << lang << "  region: " << region << " displang: " <<  displang <<  "  - resname: " << resname);
        retval = false;
    }

#ifdef JUCE_ANDROID
   // Font::setFallbackFontName("Droid Sans Fallback");
#endif

    if (retval) {
        mActiveLanguageCode = displang.toStdString();
    } else {
        mActiveLanguageCode = "en-us"; // indicates we are using english
    }

    DBG("Setup localization: active lang code: " << mActiveLanguageCode);
    
    return retval;
}


#pragma mark - ApplicationCommandTarget

enum
{
    MenuFileIndex = 0,
    MenuConnectIndex,
    MenuGroupIndex,
    MenuTransportIndex,
    MenuViewIndex,
    MenuHelpIndex
};


// SonoBus RP Apple-style About window — logo, name, release version, build, lineage, licence.
namespace {
class SonobusPlusAboutComponent : public Component
{
public:
    explicit SonobusPlusAboutComponent(const String & pluginHost) : plugHost(pluginHost)
    {
        info = SonobusPlusVersion::get();
        logo = ImageCache::getFromMemory(BinaryData::sonobus_logo_96_png, BinaryData::sonobus_logo_96_pngSize);
        setSize(640, 300);
    }

    void paint (Graphics& g) override
    {
        g.fillAll(Colour(0xff262626));
        auto area = getLocalBounds().reduced(28);
        auto left = area.removeFromLeft(170);
        if (logo.isValid())
            g.drawImageWithin(logo, left.getX(), left.getY() + 20, 140, 140, RectanglePlacement::centred);

        auto r = area.withTrimmedLeft(10);
        g.setColour(Colours::white);
        g.setFont(Font(34.0f, Font::bold));
        g.drawText("SonoBus RP", r.removeFromTop(48), Justification::centredLeft);

        g.setColour(Colour(0xffb0b0b0));
        g.setFont(Font(17.0f));
        // Marketing version first, like the hub's About ("Hub 1.0.0 · release …")
        String ver = info.marketing.isNotEmpty() ? ("Version " + info.marketing) : String();
        if (info.version.isNotEmpty()) ver += (ver.isNotEmpty() ? String::fromUTF8("  \u00b7  release ") : String("Release ")) + info.version;
        if (ver.isEmpty()) ver = "Development build (" + info.upstreamBase + ")";
        // The whole line, never compressed: a second line when it does not fit
        const bool verWraps = g.getCurrentFont().getStringWidthFloat(ver) > (float) r.getWidth();
        SonoLookAndFeel::drawTextNoSqueeze(g, ver, r.removeFromTop(verWraps ? 44 : 26), Justification::centredLeft, 2);

        g.setFont(Font(13.0f));
        r.removeFromTop(14);
        if (info.commit.isNotEmpty())
            g.drawText("Build " + info.commit + String::fromUTF8("  \u00b7  compiled ") + info.buildDate, r.removeFromTop(20), Justification::centredLeft);
        g.drawText("Developed by Jason Buecker (Random Planet)", r.removeFromTop(20), Justification::centredLeft);
        g.drawText(String::fromUTF8("Hub mode  \u00b7  PCM 16-bit") + (plugHost.isNotEmpty() ? String::fromUTF8("  \u00b7  ") + plugHost : String()),
                   r.removeFromTop(20), Justification::centredLeft);

        r.removeFromTop(18);
        g.setColour(Colour(0xff8a8a8a));
        g.setFont(Font(12.0f));
        SonoLookAndFeel::drawTextNoSqueeze(g, "SonoBus RP is an extensively modified version of SonoBus " + info.upstreamBase + " by Jesse Chappell (Sonosaurus). "
                         "Both are free software, licensed under the GNU General Public License v3.",
                         r.removeFromTop(48), Justification::topLeft, 3);
    }

private:
    SonobusPlusVersion::Info info;
    String plugHost;   // "AU in Logic Pro"; empty in the app
    Image logo;
};
}

void SonobusAudioProcessorEditor::showSonobusPlusAbout()
{
    DialogWindow::LaunchOptions o;
    o.content.setOwned(new SonobusPlusAboutComponent(processor.getPluginHostText()));
    o.dialogTitle = TRANS("About SonoBus RP");
    o.dialogBackgroundColour = Colour(0xff262626);
    o.escapeKeyTriggersCloseButton = true;
    o.useNativeTitleBar = true;
    o.resizable = false;
    o.launchAsync();
}

void SonobusAudioProcessorEditor::getCommandInfo (CommandID cmdID, ApplicationCommandInfo& info) {
    bool useKeybindings = !processor.getDisableKeyboardShortcuts();
    String name;

    switch (cmdID) {
        case SonobusCommands::MuteAllInput:
            info.setInfo (TRANS("Mute All Input"),
                          TRANS("Toggle Mute all input"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('m', ModifierKeys::noModifiers);
                info.addDefaultKeypress('m', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::MuteAllPeers:
            info.setInfo (TRANS("Mute All Users"),
                          TRANS("Toggle Mute all users"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('u', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::TogglePlayPause:
            info.setInfo (TRANS("Play/Pause"),
                          TRANS("Toggle file playback"),
                          TRANS("Popup"), 0);
            info.setActive(mCurrentAudioFile.getFileName().isNotEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress (' ', ModifierKeys::noModifiers);
                info.addDefaultKeypress ('p', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::ToggleLoop:
            info.setInfo (TRANS("Loop"),
                          TRANS("Toggle file looping"),
                          TRANS("Popup"), 0);
            info.setActive(mCurrentAudioFile.getFileName().isNotEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('l', ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::SkipBack:
            info.setInfo (TRANS("Return To Start"),
                          TRANS("Return to start of file"),
                          TRANS("Popup"), 0);
            info.setActive(mCurrentAudioFile.getFileName().isNotEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('0', ModifierKeys::noModifiers);
                info.addDefaultKeypress ('0', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::TrimSelectionToNewFile:
            info.setInfo (TRANS("Trim to New"),
                          TRANS("Trim file from selection to new file"),
                          TRANS("Popup"), 0);
            info.setActive(mCurrentAudioFile.getFileName().isNotEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('t', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::CloseFile:
            info.setInfo (TRANS("Close Audio File"),
                          TRANS("Close audio file"),
                          TRANS("Popup"), 0);
            info.setActive(mCurrentAudioFile.getFileName().isNotEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('w', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::OpenFile:
            info.setInfo (TRANS("Open Audio File..."),
                          TRANS("Open Audio file"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('o', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::ShareFile:
            info.setInfo (TRANS("Share Audio File"),
                          TRANS("Share audio file"),
                          TRANS("Popup"), 0);
            info.setActive(mCurrentAudioFile.getFileName().isNotEmpty());
            break;
        case SonobusCommands::RevealFile:
            info.setInfo (TRANS("Reveal Audio File"),
                          TRANS("Reveal audio file"),
                          TRANS("Popup"), 0);
            info.setActive(mCurrentAudioFile.getFileName().isNotEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('e', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::LoadSetupFile:
            info.setInfo (TRANS("Load Setup..."),
                          TRANS("Load Setup file"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('l', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::SaveSetupFile:
            info.setInfo (TRANS("Save Setup..."),
                          TRANS("Save Setup file"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('s', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::ZoomActualSize:
            info.setInfo (TRANS("Actual Size"), TRANS("Show the interface at its normal size"), TRANS("Popup"), 0);
            info.setActive(std::abs(processor.getLastUiScale() - 1.0f) > 0.01f);
            info.addDefaultKeypress ('0', ModifierKeys::commandModifier);
            break;
        case SonobusCommands::ZoomIn:
            info.setInfo (TRANS("Zoom In"), TRANS("Make the interface larger"), TRANS("Popup"), 0);
            info.setActive(processor.getLastUiScale() < kMaxUiScale - 0.01f);
            info.addDefaultKeypress ('=', ModifierKeys::commandModifier);
            info.addDefaultKeypress ('+', ModifierKeys::commandModifier);
            break;
        case SonobusCommands::ZoomOut:
            info.setInfo (TRANS("Zoom Out"), TRANS("Make the interface smaller"), TRANS("Popup"), 0);
            info.setActive(processor.getLastUiScale() > kMinUiScale + 0.01f);
            info.addDefaultKeypress ('-', ModifierKeys::commandModifier);
            break;
        case SonobusCommands::ChatToggle:
            info.setInfo (TRANS("Focus Chat Messages"),
                          TRANS("Open chat if not visible and focus the message display area"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('y', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::SoundboardToggle:
            info.setInfo (TRANS("Show/Hide Soundboard"),
                          TRANS("Show or hide soundboard panel"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('g', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::StopAllSoundboardPlayback:
            info.setInfo (TRANS("Stop All Soundboard Playback"),
                          TRANS("Stop All Soundboard Playback"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('k', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::ToggleAllMonitorDelay:
            info.setInfo (TRANS("Enable/Disable Monitor Delay"),
                          TRANS("Enable/Disable Monitor Delay"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('b', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::Connect:
            info.setInfo (TRANS("Connect"),
                          TRANS("Connect"),
                          TRANS("Popup"), 0);
            info.setActive(!currConnected || currGroup.isEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('n', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::Disconnect:
            info.setInfo (TRANS("Disconnect"),
                          TRANS("Disconnect"),
                          TRANS("Popup"), 0);
            info.setActive(currConnected && currGroup.isNotEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('d', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::ShowAbout:
            info.setInfo (TRANS("About SonoBus RP"),
                          TRANS("Version and build information"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            break;
        case SonobusCommands::ShowOptions:
            info.setInfo (TRANS("Show Options"),
                          TRANS("Show Options"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress (',', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::RecordToggle:
            info.setInfo (TRANS("Record"),
                          TRANS("Toggle Record"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('r', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::CheckForNewVersion:
            info.setInfo (TRANS("Check For New Version"),
                          TRANS("Check for New Version"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            break;
        case SonobusCommands::ToggleFullInfoView:
            info.setInfo(TRANS("Toggle Full Info View"),
                TRANS("Toggle Full Info View"),
                TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress('i', ModifierKeys::commandModifier);
            }
            break;
        case SonobusCommands::ShowFileMenu:
            info.setInfo(TRANS("Show File Menu"),
                TRANS("Show File Menu"),
                TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress('f', ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::ShowConnectMenu:
            info.setInfo(TRANS("Show Connect Menu"),
                TRANS("Show Connect Menu"),
                TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress('c', ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::ShowGroupMenu:
            info.setInfo(TRANS("Show Stage Menu"),
                TRANS("Show Stage Menu"),
                TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress('g', ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::ShowViewMenu:
            info.setInfo(TRANS("Show View Menu"),
                TRANS("Show View Menu"),
                TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress('v', ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::ShowTransportMenu:
            info.setInfo(TRANS("Show Transport Menu"),
                TRANS("Show Transport Menu"),
                TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress('t', ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::CopyGroupLink:
#if JUCE_IOS || JUCE_ANDROID
            name = TRANS("Share Stage Link");
#else
            name = TRANS("Copy Stage Link");
#endif

            info.setInfo (name, name,
                          TRANS("Popup"), 0);
            info.setActive(currConnected && !currGroup.isEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('c', ModifierKeys::commandModifier | ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::GroupLatencyMatch:
            info.setInfo (TRANS("Stage Latency Match..."),
                          TRANS("Stage Latency Match..."),
                          TRANS("Popup"), 0);
            info.setActive(currConnected && !currGroup.isEmpty() && !processor.isHostedMixModeEnabled());   // No per-peer latency test in hub mode
            if (useKeybindings) {
                info.addDefaultKeypress ('l', ModifierKeys::commandModifier | ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::VDONinjaVideoLink:
            info.setInfo (TRANS("VDO.Ninja Video Link..."),
                          TRANS("VDO.Ninja Video Link..."),
                          TRANS("Popup"), 0);
            info.setActive(currConnected && !currGroup.isEmpty());
            if (useKeybindings) {
                info.addDefaultKeypress ('v', ModifierKeys::commandModifier | ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::SuggestNewGroup:
            info.setInfo (TRANS("Suggest New Stage..."),
                          TRANS("Suggest New Stage..."),
                          TRANS("Popup"), 0);
            info.setActive(currConnected && !currGroup.isEmpty() && !processor.isHostedMixModeEnabled());   // Not on a hub (one group, operator-chosen)
            if (useKeybindings) {
                info.addDefaultKeypress ('s', ModifierKeys::commandModifier | ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::FocusChatInput:
            info.setInfo (TRANS("Focus Chat Input"),
                          TRANS("Open chat if not visible and focus the message input"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('y', ModifierKeys::commandModifier | ModifierKeys::altModifier);
            }
            break;
        case SonobusCommands::HideChatView:
            info.setInfo (TRANS("Hide Chat"),
                          TRANS("Hide the chat panel"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('y', ModifierKeys::commandModifier | ModifierKeys::shiftModifier);
            }
            break;
        case SonobusCommands::ToggleChatAnnouncements:
            info.setInfo (TRANS("Toggle Chat Announcements"),
                          TRANS("Turn screen reader announcements of new chat messages on or off"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('a', ModifierKeys::commandModifier | ModifierKeys::shiftModifier);
            }
            break;
        case SonobusCommands::SpeakConnectionStatus:
            info.setInfo (TRANS("Speak Ping and Latency"),
                          TRANS("Speak your ping and latency on the stage with the screen reader"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('p', ModifierKeys::commandModifier | ModifierKeys::altModifier | ModifierKeys::shiftModifier);
            }
            break;
        case SonobusCommands::ReadChatMessage1:
        case SonobusCommands::ReadChatMessage2:
        case SonobusCommands::ReadChatMessage3:
        case SonobusCommands::ReadChatMessage4:
        case SonobusCommands::ReadChatMessage5:
        case SonobusCommands::ReadChatMessage6:
        case SonobusCommands::ReadChatMessage7:
        case SonobusCommands::ReadChatMessage8:
        case SonobusCommands::ReadChatMessage9:
        {
            int nth = (int) cmdID - (int) SonobusCommands::ReadChatMessage1 + 1;
            info.setInfo (TRANS("Read Chat Message") + " " + String(nth),
                          TRANS("Speak a recent chat message with the screen reader (1 is the newest)"),
                          TRANS("Popup"), 0);
            info.setActive(true);
            if (useKeybindings) {
                info.addDefaultKeypress ('0' + nth, ModifierKeys::altModifier);
            }
            break;
        }

    }
}

void SonobusAudioProcessorEditor::getAllCommands (Array<CommandID>& cmds) {
    cmds.add(SonobusCommands::MuteAllInput);
    cmds.add(SonobusCommands::MuteAllPeers);
    cmds.add(SonobusCommands::TogglePlayPause);
    cmds.add(SonobusCommands::ToggleLoop);
    cmds.add(SonobusCommands::TrimSelectionToNewFile);
    cmds.add(SonobusCommands::CloseFile);
    cmds.add(SonobusCommands::ShareFile);
    cmds.add(SonobusCommands::RevealFile);
    cmds.add(SonobusCommands::Connect);
    cmds.add(SonobusCommands::Disconnect);
    cmds.add(SonobusCommands::ShowOptions);
    cmds.add(SonobusCommands::ShowAbout);
    cmds.add(SonobusCommands::OpenFile);
    cmds.add(SonobusCommands::RecordToggle);
    cmds.add(SonobusCommands::CheckForNewVersion);
    cmds.add(SonobusCommands::LoadSetupFile);
    cmds.add(SonobusCommands::SaveSetupFile);
    cmds.add(SonobusCommands::ChatToggle);
    cmds.add(SonobusCommands::SoundboardToggle);
    cmds.add(SonobusCommands::SkipBack);
    cmds.add(SonobusCommands::ShowFileMenu);
    cmds.add(SonobusCommands::ShowTransportMenu);
    cmds.add(SonobusCommands::ShowViewMenu);
    cmds.add(SonobusCommands::ShowGroupMenu);
    cmds.add(SonobusCommands::ShowConnectMenu);
    cmds.add(SonobusCommands::ToggleFullInfoView);
    cmds.add(SonobusCommands::ZoomActualSize);
    cmds.add(SonobusCommands::ZoomIn);
    cmds.add(SonobusCommands::ZoomOut);
    cmds.add(SonobusCommands::StopAllSoundboardPlayback);
    cmds.add(SonobusCommands::ToggleAllMonitorDelay);
    cmds.add(SonobusCommands::CopyGroupLink);
    cmds.add(SonobusCommands::GroupLatencyMatch);
    cmds.add(SonobusCommands::VDONinjaVideoLink);
    cmds.add(SonobusCommands::SuggestNewGroup);

    cmds.add(SonobusCommands::ToggleChatAnnouncements);
    cmds.add(SonobusCommands::FocusChatInput);
    cmds.add(SonobusCommands::HideChatView);
    for (int i = SonobusCommands::ReadChatMessage1; i <= SonobusCommands::ReadChatMessage9; ++i) {
        cmds.add(i);
    }
    cmds.add(SonobusCommands::SpeakConnectionStatus);
}

bool SonobusAudioProcessorEditor::perform (const InvocationInfo& info) {
    bool ret = true;
    
    switch (info.commandID) {
        case SonobusCommands::MuteAllInput:
            DBG("got mute toggle!");
            mMainMuteButton->setToggleState(!mMainMuteButton->getToggleState(), sendNotification);
            break;
        case SonobusCommands::MuteAllPeers:
            DBG("got mute peers toggle!");
            mMainRecvMuteButton->setToggleState(!mMainRecvMuteButton->getToggleState(), sendNotification);
            break;
        case SonobusCommands::TogglePlayPause:
            DBG("got play pause!");
            if (mPlayButton->isVisible()) {
                mPlayButton->setToggleState(!mPlayButton->getToggleState(), sendNotification);
            }
            break;
        case SonobusCommands::StopAllSoundboardPlayback:
            if (mSoundboardView) {
                mSoundboardView->stopAllSamples();
            }
            break;
        case SonobusCommands::ToggleAllMonitorDelay:
            if (getInputChannelGroupsView()) {
                getInputChannelGroupsView()->toggleAllMonitorDelay();
            }
            break;
        case SonobusCommands::ToggleFullInfoView:

            buttonClicked(processor.getPeerDisplayMode() == SonobusAudioProcessor::PeerDisplayModeMinimal ?
                          mPeerLayoutFullButton.get() : mPeerLayoutMinimalButton.get());
            break;
        case SonobusCommands::SkipBack:
            buttonClicked(mSkipBackButton.get());
            break;
        case SonobusCommands::ShowFileMenu:
            if (mMenuBar) {
                mMenuBar->showMenu(MenuFileIndex);
            }
            break;
        case SonobusCommands::ShowTransportMenu:
            if (mMenuBar) {
                mMenuBar->showMenu(MenuTransportIndex);
            }
            break;
        case SonobusCommands::ShowConnectMenu:
            if (mMenuBar) {
                mMenuBar->showMenu(MenuConnectIndex);
            }
            break;
        case SonobusCommands::ShowGroupMenu:
            if (mMenuBar) {
                mMenuBar->showMenu(MenuGroupIndex);
            }
            break;
        case SonobusCommands::ShowViewMenu:
            if (mMenuBar) {
                mMenuBar->showMenu(MenuViewIndex);
            }
            break;
        case SonobusCommands::ToggleLoop:
            DBG("got loop toggle!");
            if (mLoopButton->isVisible()) {
                mLoopButton->setToggleState(!mLoopButton->getToggleState(), sendNotification);
            }
            break;
        case SonobusCommands::TrimSelectionToNewFile:
            DBG("Got trim!");
            trimCurrentAudioFile(false);
            break;
        case SonobusCommands::CloseFile:
            DBG("got close file!");
            if (mDismissTransportButton->isVisible()) {
                buttonClicked(mDismissTransportButton.get());
            }

            break;
        case SonobusCommands::ShareFile:
            DBG("got share file!");

            break;
        case SonobusCommands::RevealFile:
            DBG("got reveal file!");
            if (mCurrentAudioFile.getFileName().isNotEmpty()) {
                mCurrentAudioFile.getLocalFile().revealToUser();
            }
            else {
                if (mCurrOpenDir.getFullPathName().isEmpty()) {
                    mCurrOpenDir = processor.getDefaultRecordingDirectory().getLocalFile();
                }
                mCurrOpenDir.revealToUser();
            }
            break;
        case SonobusCommands::OpenFile:
            DBG("got open file!");
            openFileBrowser();

            break;
        case SonobusCommands::LoadSetupFile:
            DBG("got load setup file!");
            showLoadSettingsPreset();

            break;
        case SonobusCommands::ChatToggle:
            if (mChatView) {
                if (!mChatView->isVisible()) {
                    showChatPanel(true);
                    resized();
                }
                mChatView->setFocusToMessageDisplay();
            }
            break;
        case SonobusCommands::FocusChatInput:
            if (mChatView) {
                if (!mChatView->isVisible()) {
                    showChatPanel(true);
                    resized();
                }
                mChatView->setFocusToChat();
            }
            break;
        case SonobusCommands::HideChatView:
            if (mChatView && mChatView->isVisible()) {
                showChatPanel(false);
                resized();
                ScreenReaderAnnouncer::announce(this, TRANS("Chat hidden"), true);
            }
            break;
        case SonobusCommands::SoundboardToggle:
            showSoundboardPanel(!mSoundboardView->isVisible());
            resized();
            break;
        case SonobusCommands::SaveSetupFile:
            DBG("got save setup file!");
            showSaveSettingsPreset();

            break;
        case SonobusCommands::Connect:
            DBG("got connect!");
            if (!currConnected || currGroup.isEmpty()) {
                buttonClicked(mConnectButton.get());
            }
            break;
        case SonobusCommands::Disconnect:
            DBG("got disconnect!");
            
            if (currConnected && currGroup.isNotEmpty()) {
                buttonClicked(mConnectButton.get());
            }

            break;
        case SonobusCommands::ShowAbout:
            showSonobusPlusAbout();
            break;
        case SonobusCommands::ShowOptions:
            DBG("got show options!");
            buttonClicked(mSettingsButton.get());

            break;
        case SonobusCommands::RecordToggle:
            DBG("got record toggle!");
            buttonClicked(mRecordingButton.get());

            break;
        case SonobusCommands::CheckForNewVersion:   
            LatestVersionCheckerAndUpdater::getInstance()->checkForNewVersion (true); 
            break;

        case SonobusCommands::CopyGroupLink:
            copyGroupLink();
            break;
        case SonobusCommands::GroupLatencyMatch:
            showLatencyMatchView(true);
            break;
        case SonobusCommands::VDONinjaVideoLink:
            showVDONinjaView(true, mVideoButton->isShowing());
            break;
        case SonobusCommands::ZoomActualSize: applyUiScale(1.0f); break;
        case SonobusCommands::ZoomIn:  applyUiScale(jmin(kMaxUiScale, processor.getLastUiScale() + kUiScaleStep)); break;
        case SonobusCommands::ZoomOut: applyUiScale(jmax(kMinUiScale, processor.getLastUiScale() - kUiScaleStep)); break;
        case SonobusCommands::SuggestNewGroup:
            if (!processor.isHostedMixModeEnabled()) showSuggestGroupView(true);   // Hidden on a hub
            break;
        case SonobusCommands::ToggleChatAnnouncements:
            if (mChatView) {
                bool newval = !mChatView->getAnnounceMessages();
                mChatView->setAnnounceMessages(newval);
                mChatView->announce(newval ? TRANS("Chat announcements on") : TRANS("Chat announcements off"), true);
            }
            break;
        case SonobusCommands::ReadChatMessage1:
        case SonobusCommands::ReadChatMessage2:
        case SonobusCommands::ReadChatMessage3:
        case SonobusCommands::ReadChatMessage4:
        case SonobusCommands::ReadChatMessage5:
        case SonobusCommands::ReadChatMessage6:
        case SonobusCommands::ReadChatMessage7:
        case SonobusCommands::ReadChatMessage8:
        case SonobusCommands::ReadChatMessage9:
            if (mChatView) {
                mChatView->readRecentMessage((int) info.commandID - (int) SonobusCommands::ReadChatMessage1 + 1);
            }
            break;
        case SonobusCommands::SpeakConnectionStatus:
            {
                // A short wait, so the screen reader has finished with the key press before it speaks
                Component::SafePointer<SonobusAudioProcessorEditor> safe(this);
                Timer::callAfterDelay(250, [safe]() {
                    if (safe == nullptr || ! safe->mPeerContainer) return;
                    safe->mPeerContainer->updatePeerViews();   // fresh figures, not the last timer tick's
                    ScreenReaderAnnouncer::announce(safe.getComponent(), safe->mPeerContainer->getSpokenConnectionStatus(), true);
                });
            }
            break;

        default:
            ret = false;
    }
    
    return ret;
}

void SonobusAudioProcessorEditor::populateRecentSetupsMenu(PopupMenu & popup)
{
    popup.clear();

    auto callback = [this](File file) {
        this->loadSettingsFromFile(file);
    };

    if (getRecentSetupFiles && getRecentSetupFiles()) {
        auto recents = getRecentSetupFiles();

        // load the recents in reverse order

        for (int i=recents->size()-1; i >= 0; --i) {
            const auto & fname = recents->getReference(i);
            File file(fname);
            if (file.existsAsFile()) {
                popup.addItem( file.getFileNameWithoutExtension() , [file, callback]() { callback(file); });
            }
            else {
                // remove it! (we can do this because we are traversing it from the end)
                recents->remove(i);
            }
        }

    }

}



#pragma MenuBarModel



StringArray SonobusAudioProcessorEditor::SonobusMenuBarModel::getMenuBarNames()
{
    return StringArray(TRANS("File"),
                       TRANS("Connect"),
                       TRANS("Stage"),
                       TRANS("Transport"),
                       TRANS("View")
                       );
    //TRANS("Help"));
}

PopupMenu SonobusAudioProcessorEditor::SonobusMenuBarModel::getMenuForIndex (int topLevelMenuIndex, const String& /*menuName*/)
{
    PopupMenu retval;
    PopupMenu recents;

    switch (topLevelMenuIndex) {
        case MenuFileIndex:
            retval.addCommandItem (&parent.commandManager, SonobusCommands::OpenFile);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::CloseFile);
#if JUCE_IOS || JUCE_ANDROID
            retval.addCommandItem (&parent.commandManager, SonobusCommands::ShareFile);
#else
            retval.addCommandItem (&parent.commandManager, SonobusCommands::RevealFile);            
#endif
            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::TrimSelectionToNewFile);

            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::LoadSetupFile);
            parent.populateRecentSetupsMenu(recents);
            retval.addSubMenu(TRANS("Load Recent Setup"), recents, recents.getNumItems() > 0);
            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::SaveSetupFile);

            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::CheckForNewVersion);   // SonoBus RP the project's update server

#if (JUCE_WINDOWS || JUCE_LINUX)
            retval.addCommandItem (&parent.commandManager, SonobusCommands::ShowOptions);
            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, StandardApplicationCommandIDs::quit);
#endif
            break;
        case MenuConnectIndex:
            retval.addCommandItem (&parent.commandManager, SonobusCommands::Connect);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::Disconnect);
            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::MuteAllInput);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::MuteAllPeers);
            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::ToggleAllMonitorDelay);
            break;
        case MenuGroupIndex:
            retval.addCommandItem (&parent.commandManager, SonobusCommands::SpeakConnectionStatus);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::CopyGroupLink);
            if (!parent.processor.isHostedMixModeEnabled()) {   // Stock direct-connect features, meaningless on a hub
                retval.addCommandItem (&parent.commandManager, SonobusCommands::GroupLatencyMatch);
            }
            retval.addCommandItem (&parent.commandManager, SonobusCommands::VDONinjaVideoLink);
            if (!parent.processor.isHostedMixModeEnabled()) {
                retval.addCommandItem (&parent.commandManager, SonobusCommands::SuggestNewGroup);
            }
            break;
        case MenuTransportIndex:
            retval.addCommandItem (&parent.commandManager, SonobusCommands::TogglePlayPause);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::SkipBack);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::ToggleLoop);
            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::RecordToggle);
            retval.addSeparator();
            retval.addCommandItem (&parent.commandManager, SonobusCommands::StopAllSoundboardPlayback);
            break;
        case MenuViewIndex:
            retval.addCommandItem (&parent.commandManager, SonobusCommands::ChatToggle);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::FocusChatInput);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::HideChatView);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::SoundboardToggle);
            retval.addCommandItem (&parent.commandManager, SonobusCommands::ToggleFullInfoView);
            if (JUCEApplicationBase::isStandaloneApp()) {
                retval.addSeparator();
                retval.addCommandItem (&parent.commandManager, SonobusCommands::ZoomActualSize);
                retval.addCommandItem (&parent.commandManager, SonobusCommands::ZoomIn);
                retval.addCommandItem (&parent.commandManager, SonobusCommands::ZoomOut);
            }
            break;

        case MenuHelpIndex:
            break;
    }
    
    return retval;
}

void SonobusAudioProcessorEditor::SonobusMenuBarModel::menuItemSelected (int menuItemID, int topLevelMenuIndex)
{
#if JUCE_MAC
    if (topLevelMenuIndex == -1) {
        switch (menuItemID) {
            case 1:
                // about
                break;
            case 2:
                parent.commandManager.invokeDirectly(SonobusCommands::ShowOptions, true);
                break;
        }
    }
#endif
}

