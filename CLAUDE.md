# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

**SupRT** is Sup — a WhatsApp client (linked device, like WhatsApp Web) — for **Windows Phone 8.1**,
written in pure **C++/CX + XAML** (WinRT). No Qt, no C#. The protocol is
[baileys-cpp](https://github.com/IarChep/BaileysCPP) (`master`); the logic is ported from Sup for
MeeGo Harmattan (`F:\opt\projects\sup`); the UI comes from the official WhatsApp for WP.

**Read the spec first:** [docs/superpowers/specs/2026-10-21-suprt-design.md](docs/superpowers/specs/2026-10-21-suprt-design.md)
— structure, threads, the core seam, data, UI sources, localization, build, code rules, phases.
It is the source of truth; when code and spec disagree, fix one of them in the same change.

**Status:** phase 0 done (spec §16.1): on the phone and the emulator the core and sqlite3.dll load,
and libc++ exceptions, threads, BCrypt, Winsock, mbedTLS and lib/appimports work from the app's
sandbox — MainPage's Self-test button (wire `SelfTest`) re-checks it all. Phase 1 (the core):
Sup's `common`, `core` and daemon are ported (`SupCore/host/CoreHost` is Sup's Daemon behind the
C ABI), the whole of protocol v14 is in `Shared/wire`, and Sup's tests pass on the host
(`tests/build.cmd`). Phase 2 (setup wizard, localization, login): `SetupPage` leads from language
to Open on `NoiseBackground` (Direct3D 9_3), strings are WhatsApp's plus `Sup*` keys in five
languages switched live (`Localizer`, `Loc.Key`), and the wizard's decisions are in `Sup/Data`
(host-tested in `tst_data`, built as C++11). Phase 3 (main page): the app reads `sup.db` on its
own thread (`Data/reader`, `Data/queries`, host-tested against the core's schema in
`tst_queries`/`tst_reader`), the chat list merges `Changed` in place without a Reset
(`Data/chatlistmerge`, `ViewModels/ChatListModel`), rows are WhatsApp's (`ChatItemControl`,
previews and times in `Data/preview`, `Data/chattime`), the Metro view shows the lists
(`Views/`; the Zune view and the style choice were removed before the beta - UI spec §16), and
`SettingsPage` switches language and logs out. Phases 1-3 still wait
for their check on the emulator and the phone (plan 3, task 9). Phase 3c (the UI spec,
[docs/superpowers/specs/2026-10-23-wa-ui-winrt-design.md](docs/superpowers/specs/2026-10-23-wa-ui-winrt-design.md)):
the WhatsApp look is 2.16.14's, built the WinRT way - its numbers x0.8 once (no zoom box),
its PNGs through MRT (`Sup/Assets/Wa`, `tools/import-wa-assets.py`), `BitmapIcon`, the
system pivot. Done: the Metro main page (chats / favorites / all, "WHATSAPP" with its badge,
square rows, letter groups by `CharacterGroupings`, the phone's address book), `WaPageTitle`,
WhatsApp's plurals (`Data/plurals`). The probes S1-S4 ran on the emulators (UI spec §12.1;
the phone is ahead). Phase 4 / U3 (the chat, plan `2026-10-24-u3-chat.md`) is done: `ChatPage`
with 2.16's title, the inverted message list (`Views/MessageListView`, `Controls/HoldGesture`),
`MessageModel` over Sup's window (`Data/messagewindow`), `MessageBubble` with a view per kind
(`Controls/Messages/`), grouping, emoji runs and rich text in `Data/` (host-tested in
`tst_chat`), the input (`WaInputBox`, `Views/ChatInputPanel`), attachments through the
phone's pickers (`Views/AttachPanel`, `Services/PickerContinuation`), the message menu and
select mode, copy through `Platform/Clipboard`, forwarding and a new chat
(`Pages/RecipientPickerPage`), the in-app banner (`Views/InAppBanner`). What differs from
2.16 and why: UI spec §11.1. Waiting: the scroll measure and the check on a Lumia 520.
Next: U4 (contact and group info, media, the picture viewer). Calls (spec
[docs/superpowers/specs/2026-11-08-voip-calls-design.md](docs/superpowers/specs/2026-11-08-voip-calls-design.md),
1:1 voice and video, foreground only): V1, the core, is done (plan `2026-11-08-voip-v1-core.md`) -
baileys-cpp on its `voip` branch, the call frames (protocol 15), `SupCore/call/` (`CallBook`, the
media bridge, `Calls`), the media channel of C ABI 2, the `calls` table (schema v2, SupRT's first
migration step). V2 (plan `2026-11-08-voip-v2-voice.md`): `Services/CallAudio` (WASAPI),
`Services/CallService`, `Pages/CallScreenPage` (2.16), the chat's call button; the screen is
blanked at the ear (`Platform/Proximity`) from the first ring, unless on the speaker. V3 (video,
written, waits for the phone - probes P3/P4): `Services/CallVideo` - the camera through
`MediaCapture.StartRecordToCustomSinkAsync` into its own `IMFMediaSink`, H.264 made sendable by
`Data/annexb` (host-tested), an IDR on request by restarting the recording; the peer's video a
`MediaStreamSource` in a `MediaElement`; 2.18's video buttons and overlays on the call screen,
"video call" in the chat's menu. After the beta (2026-11-11, UI spec §17, protocol 16, C ABI 3): groups were
wrongly read-only (State.me carries the device - `Data/phonematch` `bareJid`),
digits vanished in some languages (Twemoji's empty `0-9#*`, gone from its cmap),
calls in the chat list, `ProfilePage`, voice notes played and recorded
(`Services/VoicePlayer`, `VoiceRecorder`; the core's `chat/voicenote`),
2.16's emoji keyboard with a stickers tab (`Views/EmojiPanel`; stickers drawn via
`chat/sticker`, libwebp in `deps/libwebp`), `ChatInfoPage` (person and group, group
management), `NewGroupPage`, `SearchPage`, `StatusPage`, location and contact
attachments (`Services/CardSharing`). 2026-11-13, built for ARM and host-tested, all
waiting for the phone: the media viewer (`Pages/ChatMediaPage`: a chat's photos and
videos one by one with zoom, from the media tab, a bubble's tap and a status photo),
the address book's rows under a person's info (`Services/BookFooter`), `Pages/CropPage`
(the square of a picked picture: the profile photo, and a sticker of one's own from the
stickers tab's "+" - the core's `sup_image_png_to_webp`), a photo or a video as our
status (SendMedia to `status@broadcast`), the place to send picked on the phone's map
(`Pages/LocationPage`, a pin at the centre of OpenStreetMap's tiles laid out by the page -
`Data/tilemath`; the phone's `MapControl` was black without a Store token; the tiles are HOT's from
OpenStreetMap France - an ISP holds handshakes with tile.openstreetmap.org for 8-10 s - by the core's
`sup_http_get` through `Services/TileLoader` and `Data/tilequeue`, since the phone's Schannel offers
ECDHE-RSA only with CBC, which OSM's own servers refuse); since 2026-11-29 the page is modern Metro's
(spec §6.7, probe D2's moves): the map under a sheet with the place, "find a place", "send" and the
places nearby, its words from `Services/PlaceFinder` - no provider yet (`NoPlaceFinder`). M7 (2026-11-29,
modern Metro §6.8-6.9; built, waits for the phone): settings, profile, search, new group, statuses in the
viewer, crop, the emoji tabs' line, the banner's swipes; our own chat is "Saved messages" (`AppHost::ChatTitle`),
businesses and bots by their usync verified names (`Messenger::resolveNames`). Not yet: invitations and an info page for
people without WhatsApp, rich text in the viewer's caption. The emulator refuses the package since
the reserved call capabilities: checks are on the phone.
V4: the calls tab of the Metro main page
(`Views/CallHistoryList`, `ViewModels/CallLogModel`, `Data/calllog`, `readCalls`) and the
missed calls in its title, every call of a chat among its messages as a band (`readMessages`'
`MessageRow.call`, `MessageKind::Call`), a person's last calls under their info, the banner
back to a running call left by Back (`Views/InAppBanner` `UpdateCall`), "delete call history"
(`ClearCalls`, protocol 19).
Icon and live tiles (design `2026-11-12-icon-and-live-tiles-design.md`): Sup's own icon in every
logo (`tools/make-icons.py`); the core reads what the tile shows (`SupCore/tile/tilestate`), draws
it with Direct2D/DirectWrite/WIC as PNGs with holes for any Start background (`tile/render`), and
sends `TileState` (protocol 17) on change (`tile/tiles`, after every Changed flush and again after
Hello); the app puts it on the tile and the lock screen's badge (`Services/LiveTile`). supd does
not post tiles yet (its probe P1 comes first). `Pages/AboutPage` (the main menu's "about"): the
wizard's living background opened as a circle over the main page and closed onto it.
The first sync's status line says what the phone sends (chats, contacts, statuses, messages with
their per cent) from the core's `SyncState` (protocol 18: baileys' history chunks and its "complete"/
"paused"), ending on its done or, without it, on quiet (`Data/mainstatus` `SyncWatch`).
Pages never move as bars come and go: the window is laid out whole (`UseCoreWindow`) and
`Controls/BarRoom` gives each page, at navigation, a top margin of the status bar (not the wizard,
nor the main page: the phone's Pivot keeps that room itself)
and a bottom one of the on-screen navigation bar (followed live) plus its app bar, the heights
learnt from the visible bounds (Settings `ui.statusheight`, `ui.appbarheight`). The keyboard
stands above the app bar, so the chat ends at its top (`OccludedRect.Y`), and the message menu
is shown at a line inside the page (the phone would put it under the bars). What the phone does
with the whole window was measured with `experiments/bounds-probe` (its README).
The font is 8.1's Segoe WP from the package (`Sup/Assets/Fonts/SegoeWP.ttc`,
`tools/make-segoe-font.py`): Windows 10 Mobile answers for that name with another. XAML names it
by URI (`...SegoeWP.ttc#Segoe WP`, and the one-face families `Segoe WP L` / `SL` / `SB` for Light /
SemiLight / Semibold - never the bare "Segoe WP ..."), `App.xaml` overrides the phone's
`PhoneFontFamily*` keys for its control templates, the frame gives it to text that names none.
The core's tile (`tile/render`) still draws with the phone's own.
Modern Metro (spec [docs/superpowers/specs/2026-11-13-modern-metro-design.md](docs/superpowers/specs/2026-11-13-modern-metro-design.md),
the redesign past 2.16's look; stages M0-M7): M0-M1 are built and wait for the phone - the probes
D1-D6 (`Pages/DesignProbePage`, `Pages/DesignProbeSheetPage`, Settings' "Design probes" in Debug),
the layers' shadow (`Themes/Layers.xaml` `WaLayer1Style`/`WaLayer2Style` over
`tools/make-shadows.py`'s PNGs), and the theme - same as phone, dark, black, light
(`Settings::Theme`), set in `App::App` and so taken at the next launch; `Wa*` brushes drawn on the
page are per theme, the always-dark pages (wizard, About, call, media viewer, crop) keep fixed colours.
M2 (plan `2026-11-14-modern-metro-m2.md`), built and waiting for the phone: the main page's tabs
chats / calls / statuses / people with the counts in their headers (`ViewModels/TabHeader`; the
title keeps "SUP" and the connection only), the chat list in three parts from one merge
(`Data/chatlistmerge` `ChatPart`: rows, pinned chats as tiles over them, the archive -
`Pages/ArchivedChatsPage`), "typing..." in the rows from every chat's Presence (`Data/typing`),
the row's menu (`ChatListPanel::ShowChatMenu`: read/unread, pin, archive, mute, delete, pin to
Start - `SecondaryTile`, `Data/tileid`) over protocol 20's `ChatAction` (app state through
baileys' `chatModify`), the call log's groups opened in place (`CallLogModel::Toggle`), the
people tab (`Views/PeopleList`: WhatsApp's people, then the address book's without WhatsApp -
`Data/phonematch` `onWhatsApp`), the statuses as tiles (`Views/StatusGrid`; `StatusPage` is gone).
M3 (plan `2026-11-14-modern-metro-m3.md`), built and waiting for the phone: the chat from the
artifact's CSS x1.6 - a one-line title with call and video (`WaCircleButtonStyle`), bubbles by side
(`WaIncomingBrush`), the day's title over its first
message and pinned over the list's top while that day is read (`MessageListView::ShowDay`; a day ends a run) and 4+ album photos as a mosaic (`Data/bubblelayout` `dayStarts`, `albumRoles`;
`Controls/Messages/AlbumMessageView`), photos as tiles and bands for documents, contacts, places,
the input line as a layer (`WaLayer1UpStyle`), attach tiles as a board (`Motion::AddBoardIn`),
reply by swiping a bubble (`MessageBubble::Swiped`, probe D3) with the quote line growing (D4),
arrivals moving in, a "down" button, "typing..." under the last message, the chat's search and a
quote's tap reading down to the message at once (`readMessagesDownTo`,
`MessageModel::RevealOlder`), stars over protocol 21's `StarMessage` (`Socket::star`, flag 16).
M4 (plan `2026-11-15-modern-metro-m4.md`), built and waiting for the phone: the info page without
its pivot - one `ListView`, the hero 0.704 of the width with the name in Light 40 and the picture
left behind at half the scroll (`ViewChanging`, probe D1), message / call / video / mute as rings,
fields "label over value" (`Controls/InfoField`, also `Services/BookFooter`'s rows), the last four
media as a strip (`Views/MediaStrip`; all of it `Pages/MediaListPage`), calls added in place,
"add participant" as a group's first row, edit / share / search in the bar - a
person's edit is their name in our WhatsApp over protocol 22's `EditContact` (baileys'
`addOrEditContact`); the viewer full screen with the mock-up's chrome gone after 3 s, actions as
rings on the picture, the thumbnail growing out of its bubble or cell and back (`ChatMediaPage::Morph`,
`App::Seamless`, probe D5), closed by Back or a pinch (`Data/viewerclose`); zoom (to 8x), pan and the swipe
between pictures are by hand from the page's raw pointer events (`ChatMediaPage::OnTouch*`: a FlipView and a
ScrollViewer took the gesture), so there is no drag down to close.
After the phone (2026-11-15, modern Metro spec §6.4-6.5; built, waits for the phone): the hero in
the picture's own shape (`ChatInfoPage::FitHero`), the actions spaced by one gap for any number
(`LayActions`), heads as the main page's tabs (`Controls/InfoField`), calls as the calls tab's rows
(`WaCallDetailTemplate`), participants with their pictures (`readGroupInfo`'s `avatarPath`) kept
in place (`SetMembers`), the page kept by the frame while a page opened from it shows
(`ChatInfoPage::Forget`), a bar's room taken when it comes late (`BarRoom::Refit`); the viewer's
actions on the phone's translucent bar.
Motion by the spec (2026-11-17, modern Metro spec §5.1; built, waits for the phone): the system's
transitions where the spec names them - the chat and the info page by `ContinuumNavigationTransitionInfo`
(the row's name, the chat's title, the hero's name; the hand-made `NameFlight`, `App::FadeTo` and the
info page's flight are gone), settings by the turnstile, crop by the slide, a person's calls as
added items (`AddDeleteThemeTransition`; the call log's group keeps `Motion::Roll`, the user's); the
banner's swivel at the toolkit's numbers; opacity a switch, not a fade (the chat's subtitle, the
footer's status, the main title's line); the phone's "turn off animations" followed
(`Motion::Enabled`, `Motion::Begin`). 8.1 cannot hand the frame a transition of one's own
(`INavigationTransitionInfoOverrides` has no `CreateStoryboards` there).
Page transitions (2026-12-08, research `specs/2026-12-08-winrt-page-navigation-research.md`, plan
`plans/2026-12-08-page-transitions.md`; the phone is 8.1, W10M a target too): the turnstile is
the system's, with its own feather (`CommonNavigationTransitionInfo IsStaggeringEnabled` on the
main page and Settings, their rows `IsStaggerElement`) - at launch too; no turnstile of ours (the
author's word: "as the system gives"). About, the call screen, the map and the D2
probe are layers over the live page (`Controls/Overlay`: a `Grid` over the pages' `ContentPresenter`
in the frame's template, App.xaml `SupFrameStyle`; every page's Back gives way while a layer is up;
the page under is not drawn while covered - `Cover`; `BarRoom::Track` gives the layer its room) -
`App::Seamless`, its picture and the quiet navigation are gone: the picture (RenderTargetBitmap's
inner bounds) lay smaller and higher than the page, and the quiet step let the turnstile through.
The main page after the wizard navigates with `Controls/QuietTransitionInfo` (no storyboards,
both ways). The media viewer was a layer for a day and is a page again (the author's word: as a
layer "everything works crooked" - its bar, the status bar, forward, Back): opened from a thumbnail,
the picture flies over the live page in Overlay's panel (`Overlay::Host`, ConnectedAnimation's way),
lands where the page will show it (`BarRoom::Nav`), and the page comes by `QuietTransitionInfo` under
the black; back, the frame goes back quietly under the picture, which then flies into the thumbnail
where it stands now (a page's Back held meanwhile). The thumbnail is clipped from its crop and
hidden while it flies.
Bubble parts (2026-11-17, design `2026-11-17-bubble-parts-design.md`, plan of the same day; built,
waits for the phone): a media message's parts are apart - the bubble tilts by itself
(`PART_BubbleTap`, `WaTiltButtonStyle`), a picture or a document's band dims alone, the round
button is a Button of its own (`WaMediaButtonStyle`: the app bar's ring, pressed white; download /
cancel / retry / play by `Data/mediabutton`), every album tile has one, a voice note and an audio file
too, their bar the platform's `Slider` that seeks (`WaSeekSliderStyle`, `VoicePlayer::Seek`); the author's picture tilts alone and opens their info; the row itself no longer
tilts (the phone's `ListViewItem` template copied without it, `Views/MessageListView.xaml`). A
download can be cancelled (protocol 23 `CancelDownload`, `MediaState::Cancelled = 4`, kept:
`Messenger::thumbnail` fetches `None` only).
The call screen, M5 (2026-11-18, design `2026-11-17-m5-call-screen-design.md`, plan of 11-17; built,
waits for the phone): `CallScreenPage` on the wizard's Perlin noise over the whole page, under the
status bar - its palette by `Data/callview`'s `tint` (emerald while the call is made or rings, the
peer's picture's while it runs - `Data/callpalette`, one clean hue, never muddy - red for a call
declined or broken; `NoiseBackground` takes any four colours and stops drawing under the peer's
video, `SetCovered`), the name with the picture as a square to its right, modern Metro tiles
(`CallTileStyle`: speaker / microphone / video, end across; incoming; the peer asking for video).
A video call has one row of four icon-only tiles, the peer's video whole with the controls gone
after 3 s, and our camera's window dragged anywhere and always pulled to its nearest side, into a
corner near two (`Data/selfwindow`); let go, it goes on at the throw's speed and stops without a
bounce (`selfGlide`, 2026-11-23), never over the name, the square and the time (or the video's line).
The chat's day picker (2026-11-23, modern Metro spec §6.3; built, waits for the phone): a day's
title tapped shows the chat's months as the phone's jump list, a month opens into its days in place
(`Views/DayPicker`, `Data/daypicker`, `readMessageDays`); a day picked is read in as a quote is and
put at the top (`MessageListView::RevealAtTop`). The lock screen's badge as large as the system's.
State machines (2026-11-27, spec [docs/superpowers/specs/2026-11-27-state-machine-design.md](docs/superpowers/specs/2026-11-27-state-machine-design.md);
built and host-tested, waits for the phone): one engine for the app, `Sup/Data/hsm.h` - QHsm's
states as functions, UML's entry/exit, gen_statem's defer and state timers (`after`), statig's
"leave only up to the common ancestor of the current state and the target"; timers on the UI
thread by `Services/UiScheduler`. The calls are on it: `Data/callflow` (CallService's taps, a
hang-up before the id, the screen and the speaker), `Data/cameraflow` (CallVideo's camera: a stop
or a switch deferred while a step is in flight, IDR restarts held 2 s), `Data/screenflow`
(CallScreenPage's ringing / video controls / ended / leaving); each is pure with ports, tested in
`tst_hsm`, `tst_callflow`, `tst_cameraflow`, `tst_screenflow`, and logs "hsm call: / camera: /
screen:" transitions into `call-log`. What follows from a snapshot alone stays a pure function
(`Data/callview`), not a state. The setup wizard is on it too (2026-12-08, before its redesign;
waits for the phone): `Data/wizardflow` (intro, the network's check, a step at a time with taps dropped
while one slides and supd's end deferred, "no network" and back, the end), `tst_wizardflow`, "hsm setup:"
in the debugger's output; `SetupPage` keeps only the how (its ports). Then (2026-12-09, waits for the phone):
the microphone (`Data/micflow`, `ChatInputPanel`), the media viewer's modes (`Data/viewerflow`: arriving or
landing, the chrome's 3 s, leaving), the in-app banner (`Data/bannerflow`), supd's install and removal
(`Data/supdflow`, `BackgroundSetupView`: every operation's answer an event), our camera's window over a video
call (`Data/selfflow`, `CallScreenPage`: hidden, resting, gliding, dragged - a glide kept for the same room, never a
second board over it); each `tst_<name>`, "hsm mic: / viewer: / banner: / supd:" in the output, "hsm self:" in `call-log`. The rest of the app moves onto it later.
The wizard in the app's look (2026-12-09, modern Metro spec §6.10; waits for the phone): "SUP" over
its pivot kept as the main page's "connecting..." line (the same `MainPageTitlePanel` over the pivot,
the pivot moved by its height - `SetupPage::OnTitleSized`, not `Pivot.Title`), the step's name as the main page's tabs (`WaPivotHeaderTemplate`), 19.2 from the sides,
heads `WaFieldLabelStyle`, the language still a ComboBox; the steps ahead greyed after the step's
name in a strip of the page's own (`Controls/StepStrip`, `Data/setupflow` `nextSteps`: a locked
pivot hides other headers) that slides as a pivot's headers on a step change, apart from the content
(`MoveHeader`); the step's description Light 25.6 at 60 % (`SupStepHintTextStyle`); `FlowButton`
Light 25.6 white, its ring filled while pressed, as the app bar's. `NewGroupPage` has the same
strip ("pick people", "group info" greyed) and its line in the theme's foreground; `MediaListPage`
shows the chat's name in the `MainPageTitlePanel` itself, not a copy of it.

## Build

```sh
git submodule update --init --recursive --depth 1

# Everything (the solution builds SupCore first: a dependency in Sup.sln)
MSBUILD="C:/Program Files (x86)/MSBuild/12.0/Bin/MSBuild.exe"
"$MSBUILD" Sup.sln -p:Configuration=Debug -p:Platform=ARM     # or Platform=Win32 (emulator)

# The core alone
SupCore/build.cmd ARM Debug        # -> SupCore/out/ARM/Debug: SupCore.dll/.lib, sqlite3.dll/.lib, cacert.pem
SupCore/build.cmd ARM Release      # the shipping core: -O3, LTO over everything, gc-sections, stripped
SupCore/build.cmd ARM Debug clean

# The background daemon alone (ARM only; needs SupCore built first)
SupDaemon/build.cmd ARM Debug      # -> SupDaemon/out/ARM/Debug: supd.exe + SupCore.dll, sqlite3.dll, cacert.pem

# Host tests (llvm-mingw x86_64 + googletest from deps/baileys-cpp) -> tests/out, then ctest
tests/build.cmd
```

- `Sup/Data` (plain C++11, no WinRT) is host-tested too: `tests/CMakeLists.txt` builds it as the
  C++11 library `app_data` for `tst_data`. `tools/build-shaders.cmd` regenerates
  `Sup/Controls/NoiseVs.h`/`NoisePs.h` after a change to `Noise.hlsl`; `tools/import-resx.py`
  re-imports WhatsApp's strings into en-US (keys `Sup` + uppercase are kept);
  `tools/import-wa-assets.py` puts the PNGs listed in `tools/wa-assets.txt` from the 2.16 (and
  2.18) XAP into `Sup/Assets/Wa` as `.scale-240` (hd; wvga is left - an 8.1 phone has no scale
  100) - its items go into `Sup.vcxproj`. Its tests: `python -I tools/test_import_wa_assets.py`.
  `tools/patch-emoji-font.py` makes `Sup/Assets/Fonts/TwemojiMozilla.ttf` from Twemoji Mozilla
  0.7.0: blank spaces and FE0F-less twins of its ligatures, which DirectWrite 8.1 needs (UI spec
  §6.8). fontTools is in the user's site-packages, so `python -E`, also for
  `tools/test_patch_emoji_font.py`. `tools/gen-emoji-tables.py` writes
  `Sup/Data/emojitables.inc` (UTS #51 ranges for `Data/emoji`) from Unicode 15.0's
  `emoji-data.txt`, downloaded outside the repo (its URL is in the script); tests:
  `python -I tools/test_gen_emoji_tables.py`. `tools/make-icons.py` draws Sup's icon (design
  `2026-11-12-icon-and-live-tiles-design.md` §2) into every logo of the manifest
  (`Sup/Assets/*Logo*`, `SplashScreen`, scales 100/140/240) and `SupCore/tile/glyphs.inc` from
  Segoe WP's outlines with MSYS2's `rsvg-convert`; `python -E`, tests
  `python -E tools/test_make_icons.py`. `tools/make-segoe-font.py <folder>` makes
  `Sup/Assets/Fonts/SegoeWP.ttc` from an 8.1 phone's `SegoeWP*.ttf` (`python -E`; it checks the
  families it wrote). `tools/make-shadows.py` draws the two layers' shadows (modern Metro spec
  §4) into `Sup/Assets/Shadow/layer{1,2}.scale-240.png` for `Image.NineGrid`
  (`Themes/Layers.xaml`); `python -I`, tests `python -I tools/test_make_shadows.py`.
- A signed-in Sup survives an emulator reset: `python -I tools/emu-data.py save` (Sup closed in
  the task switcher, not just suspended - SQLite holds its files) copies its LocalFolder with the
  SDK's ISETool to `%LOCALAPPDATA%\SupRT\emu-data`, outside the repo (it is credentials);
  `restore --install <package>` puts it on a fresh install and launches it. LocalSettings is out of
  ISETool's reach, so the copy carries `debug-settings.txt`, which a Debug build takes once at
  launch (`Services/Settings.cpp`). Device indexes: `emu-data.py list`.
- The emulator is driven by `python -I tools/emu.py` (`build`, `deploy` - a fresh install with
  the saved sign-in, `shot`, `tap`, `hold`, `swipe`, `flick`, `back`, `key`, `type`, `wait`,
  `burst`): coordinates are the phone screen's as `shot` saves it; drags are real touch input
  (mouse moves never reach XDE), keys need a click in its window first, `/update` fails there
  (0x81030137) - its docstring has the rest. Tests: `python -I tools/test_emu.py`.
- The `ID_CAP_*` no 8.1 manifest can ask for are in `Sup/WindowsPhoneReservedAppInfo.xml`, which
  the phone's installer reads from the package root: `ID_CAP_BUILTIN_SHUTDOWN` (SeShutdownPrivilege,
  for the screen off at the ear) and `ID_CAP_AUDIO_INTERNAL` (`ID_CAP_VOIP` was dropped: it gave
  nothing on the phone). Both need a capability-unlocked phone (a stock one
  refuses the package, the emulator too), and the phone reads the file only when the package is
  registered: after a change, uninstall Sup and deploy. The call's code has no path without
  them. `python -I tools/phone-cap.py` gives one capability by hand in the registry over CMD
  Injector's telnet, for experiments (SecurityManager and the AppModel repository must agree, or
  Sup dies at launch with CO_E_WRONG_SERVER_IDENTITY; its docstring has them). Settings' Self-test shows `call-caps`, `call-ui`, the call's streams and the last
  `CallAudio` lines. Tests: `python -I tools/test_phone_cap.py`.
- The appx (and bundle) is signed at packaging with `Sup/Sup_SigningKey.pfx` - a password-less
  self-signed `CN=IarChep` (the manifest's Publisher), kept out of git with its `.cer`; without it
  the package stays unsigned. `-p:SupSigningKey=<pfx>` takes another key.
- `SupCore.vcxproj` is a desktop Makefile project: it has only `Win32`, so the phone platform is
  in its configuration name (`Debug-ARM`, `Debug-x86`, ...), mapped by `Sup.sln`. It lists every source of
  the core (plus the `Shared/` files it compiles and the build scripts) by folder in
  `SupCore.vcxproj.filters` for Solution Explorer only - what builds is `CMakeLists.txt`; a new source
  goes into both.
- `build.cmd` configures once into `SupCore/out/<Platform>/<Config>/build` (CMake + Ninja from
  `C:\msys64\ucrt64\bin`, llvm-mingw from `C:\tools\llvm-mingw-20261006-msvcrt-x86_64`;
  `CMAKE`, `NINJA`, `LLVM_MINGW` override). Delete that folder after changing CMake options.
- Import libraries for MSVC are made by `llvm-dlltool` from the `.def` lld writes (`import_lib()`
  in `SupCore/CMakeLists.txt`); every image goes through `phone_link()` + `check_imports.py`
  (`build/toolchain/phone.cmake`).
- The first build compiles protoc (host), protobuf, zlib, mbedTLS and baileys-cpp: minutes.
- **Release** is the shipping package (spec §10): the core -O3 + ThinLTO across baileys-cpp and
  every vendored library + `--gc-sections`/`--icf=safe` + `--strip-all`; Sup.exe `/GL` `/LTCG`
  `/O2` `/Gy` `/OPT:REF,ICF`. Debug stays debuggable (core RelWithDebInfo).

## Shape (spec §3)

- **`Sup.exe`** — the app: MSVC 2013, `v120_wp81`, C++/CX + XAML. Pages, models, platform services.
- **`SupCore.dll`** — the core: llvm-mingw (armv7 / i686, msvcrt, `-static`), C++23 (baileys' `voip`
  branch needs it). baileys-cpp +
  Sup's `common`/`core`/`daemon` logic, same file and class names as Sup: `SupCore/common/` is
  Sup's `src/common` without `wire`, `SupCore/<module>/` (`session`, `auth`, `ingest`, `store`,
  `chat`, `ops`, `notify`) is Sup's `src/core` (plus SupRT's `call`: calls, which Sup lacks),
  `SupCore/host/` is its daemon (`CoreHost`,
  `Dispatcher`). Include roots are Sup's (`common/`, `SupCore/`, `Shared/`). Everything but
  `api.cpp` is the static library `supcore`, linked by `SupCore.dll` and by the host tests.
- **`sqlite3.dll`** — one SQLite per process, built like the core.
- **`supd.exe`** — the background daemon (`SupDaemon/`, design
  `docs/superpowers/specs/2026-10-27-background-daemon-design.md`): an NT service (SYSTEM,
  outside the app package) with its own CMake tree and Makefile project, ARM only. It loads the
  same `SupCore.dll` through `SupCore.lib` and relays frames between the C ABI and a named pipe the
  app serves (`Sup/Platform/NamedPipe`, `Services/PipeCoreLink`); `Settings::Background` picks that
  link over `InProcCoreLink`, and then no core runs in the app. Host-tested in `tst_pipe`,
  `tst_relay`, `tst_apppipe`, `tst_supd_args`. It starts delayed and guards itself against a
  boot loop (`supd.fuse` / `supd.blocked`, issue #2); its log and the core's are written through,
  masked (`Shared/logredact.h`, `tst_logredact`) and copied to `Documents\Sup logs` at the app's
  launch (`Services/LogExport`); the self-test opens with supd's state (background design §6).
- The seam is **Sup's control protocol** (`Shared/wire`: frames `Hello`, `Reply`, `State`,
  `Changed`, commands) passed through a tiny C ABI (`Shared/sup_core.h`). The core is the only
  writer of `sup.db`; the app reads it read-only and catches up by `seq`. With the daemon the same
  DLL runs in `supd.exe` and the same frames go over the pipe (`Shared/ipc/framestream`) — the
  app's `ControlClient` does not change. A call's audio and video take the C ABI's media channel
  (`sup_core_config::media`, `sup_core_media_post`), not frames; supd passes none, so calls are off
  there.
- baileys builds its MLow tables with a generator it runs at build time; the phone trees take a
  host build of it from `deps/mlow-host` (`BAILEYS_MLOW_GEN_TABLES`, like `protoc_host`).

## References (read-only — never edit them)

| Path | What to take from it |
|---|---|
| `F:\opt\projects\sup` | the logic to port (core, protocol, schema), its CLAUDE.md and spec |
| `..\EchoHelper` | llvm-mingw toolchain for the phone, `lib/phone` (import libs dumped from the device + `exports_index.tsv`), `tools/check_imports.py`, `lib/appimports` (per-symbol `.def` imports for the app), Sup's wire ported to MSVC 2013 |
| `..\WhatsAppUWP` | **only the look** of the setup wizard and the Zune main page (`docs/superpowers/specs/2026-10-20-setup-flow-design.md`), `lib/phone-x86`. Do not copy its code or structure |
| `C:\Users\yarch\Downloads\whatsapp.xap` | **WhatsApp 2.16.14 - the look** (the UI spec's reference): the real XAML inside `WhatsApp.dll` (125 files, dumped from its `.g.resources`), `Images/` (`tools/wa-assets.txt` takes from here). Extract into a scratch folder; never into the repo |
| `..\WhatsAppDecompilated\216` | WhatsApp 2.16.14 decompiled: pages, controls, message panels, the Metro main page, their numbers and code-built trees (`ItemControlBase`, `ChatItemControl`, `MessageBubble*`, `PageTitlePanel`...) |
| `..\WhatsAppDecompilated\WhatsApp` | WhatsApp 2.18.370 decompiled: only what Sup has and 2.16 lacks (quotes, revoked messages, stickers, pinned chats - UI spec §7) |
| `..\WhatsAppDecompilated\WhatsAppCommon` | `Loc/AppResources.resx` (1880 en-US strings), plurals, date/preview/system-message texts, rich text, emoji (spec §8.7) |
| `C:\Users\yarch\Downloads\WhatsApp_v2_18_370_0.xap` | WhatsApp 2.18 (a zip): the four 2.18-only icons of `tools/wa-assets.txt`, `<lang>/WhatsAppCommon.resources.dll` (ru/de/es/tr strings, `tools/import-resx.py`), the real XAML inside `WhatsApp.dll` (its `themes/generic.xaml` is fuller than the decompiled one). Extract into a scratch folder; never into the repo |
| `C:\Users\yarch\Documents\Visual Studio 2013\Projects\CPPExample` | the project layout and `.vcxproj` form to follow; `Common/` comes from here |

## Rules that bite

- **MSVC 2013 is a partial C++11 compiler.** No `noexcept`, `constexpr`, `namespace a::b {`,
  inheriting constructors; **no implicit move constructors**; **function-local statics are not
  thread-safe**. MSBuild 12: no `NormalizeDirectory`, no `Update=`/`Remove=`.
- **The UI thread never waits**: no SQL, file I/O, `task::get()`/`wait()`, or locks held across
  work on it. Every object has one owning thread (UI or a worker); data crosses threads by value.
- **Nothing C++ crosses `SupCore.dll`**: C ABI only, every export catches everything, no ownership
  transfer, the callback never fires synchronously from `sup_core_post`.
- **Layers are enforced by the build**: `Data/` and `Shared/` compile without WinRT
  (`CompileAsWinRT=false`). Direct imports from phone DLLs outside the SDK live only in
  `Sup/Platform/` (spec §7.6) — WinRT from the SDK first, phone DLLs when WinRT falls short.
- **Every image is import-checked** (`check_imports.py` against `lib/phone/exports_index.tsv`):
  the phone's loader refuses an image with one missing import and says nothing.
- **x86 images say version 6.2** (`llvm-mingw-i686.cmake`): the emulator's loader refuses a
  package DLL marked 6.3 with 0xC000007B, though it is NT 6.3 itself.
- **WP8.1 is not Windows 10**: no `x:Bind`/`x:Phase`, no `KeepLastItemInView`. Check an API
  against `Windows Phone Kits\8.1\References\CommonConfiguration\Neutral\Windows.winmd` before
  relying on it.
- **Strings use WhatsApp's keys and format** (plural values are separator-first arrays,
  `|one|other`); Sup's own keys are prefixed `Sup`. Language switches live through `Loc.Key`, not
  `x:Uid`.
- **baileys-cpp changes go upstream** (`IarChep/BaileysCPP`, `master`), never as local patches.
- **Divergence from Sup is justified in a comment.** Ported files keep Sup's names so a diff with
  MeeGo stays readable.
- **A round button always has the app bar button's proportions** - any kind, any size (the
  user's rule, 2026-11-15, for good): `AppBarButton` of SDK 8.1 - a ring of 38.5 with a stroke of
  2.5, the icon an `IconElement` stretched over the whole ring (a `SymbolIcon`, or a `BitmapIcon`
  of a bar picture, with no size of its own), a label of 9.5 under it, 4 away. Use
  `WaCircleButtonStyle` (`Themes/WhatsApp.xaml`: that ring inside a `Viewbox`, so Width / Height
  scale ring, stroke and icon together) or `FlowButton`; never an `Ellipse` with a stroke and an
  icon sized by hand.
- **Every header opens with a comment saying why it is shaped this way** (platform bug,
  invariant, what broke before). When behaviour changes, that comment changes with it.
- Code comments in English; docs in Russian.
