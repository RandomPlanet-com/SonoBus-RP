# Changelog

What changed in each release of SonoBus RP (the player) and SonoBus RP Hub (the server). Newest first.

## 2027-01-02

### SonoBus RP Hub 1.4.6 (Mac, Linux, Windows)

- Fixed: on rare occasions the hub could crash when a player joined at the same moment as another player's channel count changed, for example a player who sends one channel. Thanks to mcfnord for finding it.

## 2026-12-27

### SonoBus RP Hub 1.4.5 (Mac, Linux, Windows)

- Fixed: after a hub restart or update, a player could stay silent until they left and joined again. Players now come back by themselves.
- Fixed: on good internet connections, the extra delay the hub adds after a rough moment could stay up to 5 ms too high. It now comes back down.
- Fixed: a hub that started before its network was up could give players outside your network a wrong address, so they had no audio. It now keeps looking until it has the right one.
- Fixed (Mac): opening SonoBus RP Hub did nothing while only one of your other stages was still running. The main hub's window now always opens.
- Changed (Mac): quitting the hub now also stops your other stages, and it asks first if players are on them. They start again when you open the hub.
- Security: limits on the hub's connection port. After 5 different wrong stage passwords, an address has to wait 15 minutes. Please update.
- Linux: setup asks for a web page password, and the web page stays on unless you set its port to 0. Lost the password? Run sudo /opt/sonobus-rp-hub/sonobus-rp-hub --reset-web-password.

## 2026-12-24

### SonoBus RP Hub 1.4.4 (Mac, Linux, Windows)

- Security fixes for the hub, its web page and its updater. Please update.
- The web page keeps answering while a slow or stuck visitor is connected.
- From the web page the log file can be renamed inside its folder; another folder is set in the settings file or with --log-file.
- Sign-in to the web page: a computer on the hub's own network now gets 30 wrong passwords in 15 minutes (the hub's own machine is never locked out).

### SonoBus RP 1.4.7 (Mac, Linux, Windows)

- Security fixes. Please update.

### SonoBus RP Plugins 1.4.7 (Mac AU + VST3, Windows VST3)

- Security fixes. Please update.

## 2026-12-21

### SonoBus RP 1.4.6 (Mac, Linux, Windows)

- Screen readers: Settings now ends with a Close button you can reach with Tab (read as "Close settings"; Enter or Space closes Settings and puts you back on the Settings button). Thanks to BlindRyan.
- Screen readers: Tab no longer stops on the small value box under each slider (the slider itself says its value; a double-click still opens the box) or on the main window itself, places a screen reader could only call "the window". Thanks to BlindRyan.
- Screen readers: the Your Name box is read as "Your Name" when it is empty, and a Soundboard sound left without a name is read by its file name ("Sound with no name, ...") or as "Empty sound, press to choose a file" instead of just "button". Thanks to BlindRyan.

### SonoBus RP Plugins 1.4.6 (Mac AU + VST3, Windows VST3)

- Everything of SonoBus RP 1.4.4, 1.4.5 and 1.4.6 that applies to the plugin, including all their screen reader fixes and the video settings in the video link window (the plugins were at 1.4.3 until now).

## 2026-12-20

### SonoBus RP 1.4.5 (Mac, Linux, Windows)

- Screen readers: the video link window now speaks the line about how much upload your video needs, the line about the video room, and the note on extra parameters it left out, when they change; Tab on the bitrate, extra parameters and Join Video controls also reads them. Thanks to BlindRyan.
- Screen readers: Tab no longer stops on places a screen reader cannot name (two in every player row, the edge of the video link and other pop-up windows, a hidden window button). Up and Down on a choice box now open its list, so the arrows move through the choices and nothing changes until you press Enter.
- Fixed: a player started with a stage (from the command line or a join link) that could not connect went on to join the stage it was on last time. It now keeps trying the stage it was asked for, or stays out.
- Changed: after the player was force-quit or did not start properly, it no longer moves your settings aside and starts on defaults ("Crashed Last Time"). It keeps your settings and starts normally.
- Fixed: in the Stages list, every stage could show "older" when one stage ran a test build. "Older" now means older than the released hub.
- Changed: the Stages list pings the stages less when you are not using it: every 30 seconds for 5 minutes after you last clicked, scrolled, sorted or typed in it, then every 2 minutes, and after 30 minutes it pauses ("Ping paused, click Refresh") until you use it again.
- Privacy: the pings of the Stages list can no longer be tied to one player. Each one carries a new random number and leaves from its own network port, and the stages are pinged in a random order.
- For developers: the Windows player builds with the current Steinberg ASIO SDK. Thanks to BlindRyan.

## 2026-12-18

### SonoBus RP Hub 1.4.3 (Mac, Linux, Windows)

- Fixed: a security issue in how the hub handles a second login under a player's name. Thanks to mcfnord for reporting it privately.

## 2026-12-16

### SonoBus RP Hub 1.4.2 (Mac, Linux, Windows)

- Fixed: a security issue in how the hub recovers a player's connection. Thanks to mcfnord for reporting it privately.

## 2026-12-16

### SonoBus RP Hub 1.4.1 (Mac, Linux, Windows)

- Fixed: a player could post a chat that appeared to come from another player or from the stage host. The hub now passes on only chats signed with the sender's own name, and the name "Hub" cannot be used to join a stage.

## 2026-12-15

### SonoBus RP Hub 1.4.0 (Mac, Linux, Windows)

Privacy defaults, tightened. Nothing changes in the audio.

- A player's network address stays with the hub. The original SonoBus design shares addresses between players so they can connect directly; with a hub carrying the audio, that is not needed.
- "Player locations" (city and state of each outside player, shown to the host) is the host's choice and starts switched off. When on, the hub looks the city up at ip-api.com using the player's network address. This update switches it off once; turn it on in Settings if you want it.
- The hub keeps a player's network address for 30 days after the last visit. Names stay in the Previous players and stage lists, and players you removed stay removed.
- The hub's log starts a new file every 30 days and keeps one earlier file.
- A stage that hides its player names keeps them on the hub; they are not sent to the stage directory.
- The logs zip for support shows tags (addr-1, addr-2, ...) in place of public network addresses.

## 2026-12-10

### SonoBus RP 1.4.4 (Mac, Linux, Windows)

- New: video settings in the video link window. Choose the resolution (720p, 1080p or 4K), the frame rate (30 or 60) and the video bitrate (2.5, 5 or 8 Mbps). The window shows how much upload that needs for each player watching you, and the bitrate you choose is now also the most your video sends to each of them.
- Changed: the video link window says plainly that opening video joins the stage's video room, where everyone sees everyone, also players who come later. The older Push/View way (a fixed list of players) is still there, under Advanced.
- Changed: closing the video page no longer asks whether you are sure, and its control bar has its own strip under the pictures instead of lying over them.

## 2026-12-09

### SonoBus RP Hub 1.3.9 for Windows

- The Windows hub is no longer a beta. It is the same hub as 1.3.9 for Mac and Linux.
- New: run the hub as a Windows service. It starts with Windows (about two minutes after boot, even when nobody is signed in) and comes back by itself after a crash, a restart from its web page, or an update. Set a web page password first, then from an administrator Command Prompt run `sonobus-rp-hub.exe --install-service` (to undo: `--remove-service`). A service hub has no window: manage it on its web page, http://localhost:18080 on that PC.
- The service runs under its own Windows account, with access only to the hub's own folders.
- Hubs on Windows beta 9 or beta 10 are offered this update and keep their settings and stages.

### SonoBus RP Hub 1.3.9 (Mac, Linux, Windows beta)

- Fixed: after the hub computer restarted, the hub could take a virtual network (such as ZeroTier or a VPN) for your local network, so players on the same network as the hub were treated as internet players, with more delay. The hub now always uses the real network and finds it even when it starts before the network is up.
- Fixed (Windows): with the hub running without a window, minimising its command window could break up the audio for everyone. Windows no longer slows the hub down in the background.
- Fixed: when a player's computer briefly skipped audio, the hub could keep too little of that player's audio in reserve until it ran out, which was heard as a dropout. The hub now refills it within seconds.
- New: screen reader access in the hub window (JAWS, NVDA, Narrator and VoiceOver): every field, button and setting has a name, and the tables (players, stages, previous players) can be read with the arrow keys. Written by BlindRyan. Thank you!
- The hub window and web page show which local network the hub uses.

## 2026-12-05

### SonoBus RP 1.4.3 (Mac, Linux, Windows beta)

- New: screen reader access (JAWS, NVDA, Narrator and VoiceOver). Every button, field and knob has a name; the Connect window, Settings, the chat and the update window work from the keyboard; chat shortcuts, and a key that speaks your ping and latency on a stage. Written and tested by BlindRyan. Thank you!
- Fixed: the level meters on player rows. A mono player showed two thin bars, and setting more outputs made every player's meter thinner. Each meter now shows one normal-width bar per channel that player sends.
- Fixed: "Your hub is on this network" appeared when a hub restarted or a stage was stopped. It now appears only when the hub really is on your network and SonoBus RP cannot reach it there, as a line in the chat instead of a pop-up.
- Fixed (Mac): opening SonoBus RP a second time while it was already running showed "Already in a stage" and could stop it from quitting normally. The running window now just comes to the front.
- Fixed: you could stay unable to hear a player who joined after you until one of you rejoined.
- Changed: the receive buffer slider moves in whole audio blocks (1.33, 2, 2.67 ms ...), and Manual now runs at exactly the value shown.

### SonoBus RP Plugins 1.4.3 (Mac AU + VST3, Windows VST3 beta)

- Removed old entries from the list of plugin parameters your DAW shows (Default Jitter Buffer Time, Def Auto Net Buffer Mode, Dynamic Resampling, Def Send Format, In Pan). They are not used by SonoBus RP's own controls.
- The screen reader access and the fixes of SonoBus RP 1.4.3.

## 2026-12-02

### SonoBus RP 1.4.2

- Fixed: a crash when the Stages directory pinged a stage whose address could not be looked up. That stage now shows "no answer to ping".
- Fixed (Mac): quitting SonoBus RP while macOS was still asking about the microphone could replace your settings with the defaults. Your settings are now kept.
- Running without a window (-q): a stage link now works as the stage to join, and long options take their value after a space (--group TESTGROUP) as well as with = (--group=TESTGROUP).

### SonoBus RP Plugins 1.4.2

- Fixed: the plugin could crash the DAW (seen in Logic) when the DAW suddenly handed it a larger audio buffer, for example when a track's input monitoring was switched back on.
- The Stages directory fix of SonoBus RP 1.4.2.

## 2026-11-29

### SonoBus RP 1.4.1

- Fixed: with "Auto-Reconnect to Last Stage" turned off, SonoBus RP no longer rejoins the last stage at start. With it on, it rejoins only if you quit while you were on the stage (the hover on the option says so).
- Connect window and the keyboard: it opens on Stages with the cursor in Search; Tab moves through the fields of the open tab and a ring shows where you are; Enter in a field connects; Ctrl+Tab or Cmd+1, 2, 3 (Ctrl on Windows and Linux) switch tabs.
- A stage can allow a set number of channels per player. If you send more, SonoBus RP tells you before it connects, and on a stage it will not let you add channels beyond the limit.
- Stages list: the padlock of a locked stage now follows its name, so names line up.

### SonoBus RP Plugins 1.4.1

- The latency hover counts your DAW's full audio buffer on the Mac, also when the DAW hands the plugin smaller pieces. Where that cannot be read (Windows, Linux), it says "at least N samples" instead of a number that is too low.
- The Connect window keys and the channel limit of SonoBus RP 1.4.1.

### SonoBus RP Hub 1.3.8 (Mac, Linux, Windows beta)

- The program is now called sonobus-rp-hub (on Linux also the service, sonobus-rp-hub). Hubs that update themselves move over in one step; nothing to do by hand.
- A stage's channel limit now counts: a player who sends more channels than the stage allows is told why and taken off the stage (they can rejoin at once with fewer channels). Players are told the limit before they connect.
- Previous players keep each player's app version, system and DAW, in the window and on the web page.
- Port check: if only the audio port is closed, the line turns amber and says what it means (most players still connect; players behind strict routers may not hear or be heard).
- The Genre choice for a stage comes from the stage directory, so new genres appear without a hub update.
- Web page sign-in: a computer on your own network is never locked out, and the same wrong password sent again (a browser that saved it) counts as one try.
- Windows: stages run in the background like on the Mac (no extra window to close by mistake) and come back by themselves when the hub starts again; a hub started without a desktop runs its stages too; folder names in any language work.

## 2026-11-24

### SonoBus RP 1.4.0

- New look for all tooltips. The latency hover shows where your delay comes from, with a bar, and your audio buffer and converters on one line.
- Invite links are now web links (stages.randomplanet.com/join/...) that open SonoBus RP, so they are clickable in messages, email and Discord.
- At start, one short notice if something will cost you latency or cause dropouts: Wi-Fi, an audio buffer above 128 samples, or an interface not at 48 kHz. You can turn it off in Options.
- New installs start with a 32-sample audio buffer; the buffer list stops at 512.
- The Stages list uses the room on wide screens, so you see more of each stage's description.
- The chat opens when you join a stage, not when the app starts.
- Windows: clicking a stage link opens SonoBus RP and joins the stage.
- At your hub's own site, if your Mac blocks the app (or your DAW, for the plugins) from the local network, a notice says where to allow it, instead of quietly connecting through the internet.
- Fixed: when the last stage you were on does not answer, you can still join any other stage at once, and the window no longer jumps to the Private Stage tab.
- Fixed: Soundboard, file playback and metronome meters no longer stick at a high level.

### SonoBus RP Plugins 1.4.0

- The changes of SonoBus RP 1.4.0 that apply inside a DAW: the new tooltips, and the latency hover shows your DAW's buffer with a hint when it is above 64 samples.

## 2026-11-23

### SonoBus RP Plugins 1.3.9

- The Soundboard meter in the Input Mixer no longer shows full level when nothing is playing (seen in some DAWs). The file playback and metronome meters had the same fault and are fixed too.

## 2026-11-22

### SonoBus RP 1.3.8

- Your name and instrument are at the top of the Stages, Recents and Private Stage tabs, so you see and can change them before you join.
- Change your name while on a stage: click your name under the stage name, type the new one and press Enter. Everyone on the stage sees it at once.
- Chat opens when you join a stage, so you see the stage's welcome message.
- Each player has one chat color, the same on everyone's screen, kept through a name change or a rejoin.
- At your own hub server's site, the player app connects to the hub server through your local network by itself, even when you use the public stage link.
- Connect window: tabs and content stay better aligned in the window; Recents is a list with columns; one click selects, double-click or Connect joins.
- All drop-down lists open in the same pop-up style.

### SonoBus RP Plugins 1.3.8

- The changes of SonoBus RP 1.3.8.

### SonoBus RP Hub 1.3.7

- Players can change their name while on the stage; the hub window, the web page and the stages list show the new name.
- The hub gives each player one chat color for everyone on the stage.
- A player at the hub's own site is sent to the local network by itself; the old chat hint is gone.
- The web page refuses an address for 15 minutes after 5 wrong passwords.
- A player name AND  instrument name can contain special characters '&#$' etc
- Linux: the port help also says to forward the ports on the router.

## 2026-11-21

### SonoBus RP 1.3.7

- Chat opens with the app.
- Chat: bold, italic and underline in messages.
- Chat: each player has one color for name and text, different from everyone else on the stage.
- Chat: the stage's welcome message comes first when you join, then the players on the stage.
- Chat: player joins and leaves are quiet grey lines.
- Player rows show each player's instrument: "Name (Instrument)".
- Stages list: Copy invite link is a button, and "Link copied" shows right beside it.
- Clicking a player's name no longer hides that player's details; clicks next to the "SonoBus RP" title no longer open Settings.

### SonoBus RP Plugins 1.3.7

- The changes of SonoBus RP 1.3.7.

### SonoBus RP Hub 1.3.6

- *New* Welcome message: set one per stage in Settings; each player who joins sees it in the chat when they first connect.
- Save Logs for Support (window) and Download Logs (web page): one zip to send for help, with no passwords inside.
- The main hub's Status shows everyone on its other stages and the total on the server.
- A padlock marks stages with a password.
- The web pages are now mobile optimized to fit better on a phone.
- Other stages: Open takes you to the stage's own page; each stage page has a Main hub page button.
- A stage that crashes is started again by the main hub.
- Players who run their own Stage/HUB Server at home are told the hub's local address, so they do not loop through the router.
- "Port 12XXX is already in use" is said plainly when the hub cannot start.
- Listing a stage needs city, state or province and country; "California" is saved as "CA".
- Log files that grew without end now stop at 8 MB and keep one old copy.

## 2026-11-20

### SonoBus RP 1.3.6

- Default User Level now sets the starting level of each new player on a stage; players you have set before keep your level.
- Stages list: stages open with their players shown; Expand all / Collapse all in the header corner.
- Tick boxes take clicks on the box and its text only.
- The sort arrow in table headers is easy to see.
- Sends the hub an anonymous install id, so a removal by the host still holds after a name change.

### SonoBus RP Plugins 1.3.6

- The changes of SonoBus RP 1.3.6.

### SonoBus RP Hub 1.3.5

- Previous players: kept (up to 1000); remove with the same choices as Kick; forget one or clear the list.
- A removed player stays out under another name (players 1.3.6 and newer); Allow back from the list.
- Optional: forget players not seen for a number of days (off by default).
- Run MULTIPLE stages on one server: New stage, Start, Stop, Settings, Move ports, Delete, from the window or the web page.
- Stages take the next ports in a row, so one port range covers them all.
- Stages come back by themselves after a restart or an update.
- A stage's place is City and State / Region.
- Wider version column; plugin players show Mac AU, Mac VST3 or Win VST3.

## 2026-11-19

### SonoBus RP Plugins 1.3.5

- SonoBus RP inside your DAW: AU and VST3 (beta)
- Same stages, hubs and low-latency engine as the app.
- Use 48 kHz and a 32 or 64 sample buffer

### SonoBus RP 1.3.5

- No audio artifacts when switching an effect on or off.
- Noise gate no longer lowers the existing level.
- EQ: removed audio artifacts; band 2 width is saved.
- Text fields now maintain their full names
- Input Mixer: PAN, WIDTH and MONITOR knobs; aligned columns.
- Wider settings window.
- Cleaner Private Stage tab / section.
- Remembers stage passwords.
- Reliable joins right after launch.

### SonoBus RP Hub 1.3.4

- A stage is not listed while its ports are blocked.
- Clearer log lines.
- No web page without a password.
- New-version banner; stage name in the window title.
- Windows: steadier timing on slower PCs.

## 2026-11-18

### SonoBus RP 1.3.4

- SonoBus RP 1.3.4: fixes the FX button on player rows, which closed right after opening.

## 2026-11-17

### SonoBus RP 1.3.3

Sound
- Fewer short cuts: the audio no longer waits on the app's list of players.
- Smoother buffer changes: when the receive buffer is adjusted, the sound is blended across the change instead of cut.
- Flat treble to 20 kHz: the clock-drift correction no longer rolls off the top end, and adds no latency.
- After a network storm the buffer returns to low latency in one step, and reacts to the storm faster.
- Cleaner start when you join: your outgoing stream no longer restarts several times.

Window
- Player rows redesigned: every volume slider starts at the same place, MUTE, SOLO and FX sit on the lower line next to the latency, and the Output button sits beside the meter.
- PAN knob on every player. Stereo players also get a WIDTH knob (100% as sent, 0% mono). Players with several instruments get a PAN that moves their whole mix.
- Meters use the same bar size everywhere. A player with more channels shows more bars, not thinner ones.
- The top line says Latency (the Overall Delay, hover your mouse here to see details) and shows the server address without "Hub". Each player row shows a quality light and one Latency figure, the round trip through that player with both audio interfaces included. Hover your mouse over it for the details.
- Audio interface latency is now counted correctly.
- Set your instrument right next to your name at the top, any time, even while connected.
- Point at a channel on a player's meter to see its name.
- Text is never squeezed: names that do not fit wrap or end with "…".
- A redesigned Stages list with one Connect button and a table of the players on each stage.
- Joining a stage lists the players already there in one block, one name per line.
- Chat stays with its stage. A removed player is told why. Drop counts never show below zero.

Fixes
- No crash when you disconnect or another player leaves.
- Resetting a row's drop count resets that player, not another one.
- The Windows fix from 1.3.2 is now in every player.

### SonoBus RP Hub 1.3.3

- Set or remove the stage password with clear buttons (takes effect when the hub restarts).
- The advanced settings sit under "For advanced users only".
- A list of removed players with Allow back, and a choice of how long they stay out: one hour, until the hub restarts, or for good.
- A player's audio interface latency shows instantly when you point at the player.
- Steadier buffers for players on bursty connections.
- Mute, solo and gain changes fade instead of clicking.
- A player on the hub's own computer can join by 127.0.0.1 or localhost.

## 2026-11-16

### SonoBus RP 1.3.2

- Windows: the player no longer crashes when you disconnect from a stage with other players on it.

## 2026-11-14

### SonoBus RP Hub 1.3.1

- A lost packet from a player no longer makes a click. The hub fills the gap with the sound just before it and
  blends back into the real audio.
- When a player's stream arrives late, the late part is no longer played and then thrown away a moment later.
  The others hear one short gap with soft edges instead of two gaps with clicks.
- The hub measures the difference between each player's audio clock and its own and corrects it within about a
  minute. Before, a player with a slightly fast or slow audio interface could be cut by a block every few seconds.
- A player's buffer at the hub settles about a second after the player joins when the line needs more than the
  minimum. Before, this took 15 to 20 seconds, with dropouts for the others until then. The buffer still starts at
  the minimum.
- When the hub changes a player's buffer it no longer restarts that player's stream.
- A player's buffer no longer swings back and forth on a line with long stalls.
- The log no longer prints "decode failed" for a filled gap.

### SonoBus RP 1.3.1

- A lost packet no longer makes a click. The gap is filled with the sound just before it and blended back into
  the real audio.
- After a late patch on the line you hear one short gap with soft edges: the last sound rings out and the audio
  fades back in. Before, the late audio was played and then thrown away, which gave two gaps with clicks.
- Clock differences between players are measured and corrected within about a minute. Before, a small
  difference between two audio interfaces could cause a cut every few seconds.
- The receive buffer keeps its level more steadily, with fewer small corrections on a quiet line.
- With a larger audio buffer size the sound comes back a few milliseconds sooner after a late patch.
- New Stages button next to Disconnect: open the stage list while you stay connected and keep playing. Your own
  stage is marked "You are here". Joining another stage asks first.
- The stage list rests when you are not looking at it: no refreshing while it is closed, and a slower refresh
  when it has been left open and untouched for two minutes.

## 2026-11-12

### SonoBus RP Hub 1.3.0

- Stage directory: a new option in the hub's Settings lets you list your stage, so players can find it in the
  STAGES tab of the player. Listing is off until you turn it on. You set the city, country, genre and a one-line
  description; a stage with a password is shown as locked. Player names are shown for an open stage and hidden for
  a locked one unless you choose otherwise.
- Stage limits: the most players and the most channels one player may send (20 and 12 unless you change them).
- Remove a player: the player is kept out for one hour.
- The Players table has an Instrument column.
- The hub's buffer for a player on the local network returns to normal within seconds after a stumble.
- "Group" is now called "stage" everywhere.
- Fewer lines in the log after lost packets.

### SonoBus RP 1.3.0

- New STAGES tab in Connect: the public stages with your ping to each one. Sort by any column, open a stage to
  see who is playing, and join from the list.
- The top line shows Ping, Delay and a Link light. Delay is the whole loop: network, buffering and your audio
  interface. Point at the line for the details.
- After a rough patch on the line the receive buffer returns to normal within seconds instead of minutes.
- Recents has its own tab. "Group" is now called "stage" everywhere, and invite links with "stage=" are understood.
- You can set your instrument next to your name. It is shown in the stage list and to the stage's host.
- Monitor delay: "Set From Stage" sets the time from how late the other players hear you.
- Names are limited to 30 characters.
- Windows: the player can install an update itself.
- Fixed: squeezed text in the update window, the cut-off version line in About, and updates that failed to download.

## 2026-11-11

### SonoBus RP Hub 1.2.9

- Lower latency for players joining over the internet: the hub's buffer for each of them is about 1.3 ms smaller.
- After a network stall, the hub's buffer returns to normal within about two minutes instead of ten or more.
- The Players list shows each player's version and system.
- The "To hub" figure for players on the local network now follows the real buffer.
- A player who joins with the send muted is no longer treated as stalled.
- The Players table is tidier and holds still, with the same columns in the hub window and on the web page:
  values on the left with their unit, pairs such as To / From hub in one column, the player's address shown
  when you point at the name, and a clear arrow on the column you sort by.
- Linux: the copy of the previous version kept by an update can be run again for a rollback.

### SonoBus RP 1.2.8

- Fixed a short dropout on every incoming stream about six minutes after joining.
- Starting the app rejoins your last room only if you were in it when you quit. If you disconnected first, it
  stays out.
- A muted send is now obvious: a red SEND MUTED banner appears and the input meters dim.
- A stereo pair shows both channels on its output-side meter.
- The meters are labelled IN and OUT.
- Double-clicking a room in Recents connects to it.
- The player reports its version to the hub, so the host can see who needs an update.
- First beta for Windows (64-bit; needs an audio interface with its own ASIO driver).

## 2026-11-09

### SonoBus RP Hub 1.2.8

- The Players heading shows how many players are connected now and how many different players have joined since
  the hub started.
- The hub's web page shows the room name in the browser tab, so several hubs are easy to tell apart.
- The hub's icon appears in the browser tab without asking for the password first.
- A player who mutes their send is no longer treated as a stalled stream.
- Steadier receive buffers when a stream starts.
- Linux on ARM servers: Install Update now picks the ARM program from the download.
- Linux: the update check and download try again when the server does not answer at first.
- Clearer `--help` for people running a hub on a server.

## 2026-11-07

### SonoBus RP Hub 1.2.7

- The outside port check now uses its own server name, so it keeps working if that server moves.
- Code cleanup for public release, with no change to how the hub sounds or behaves.

### SonoBus RP 1.2.7

- Settings and logs moved to the standard Mac folders. Existing files move automatically.
- Updated the About box.
- First release for Linux (Intel and ARM, Ubuntu 20.04 or newer, Debian 11 or newer).
