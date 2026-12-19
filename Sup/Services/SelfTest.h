//
// SelfTest.h
// The app's half of the self-test (the core's is host/selftest.h): what phase
// 0 (spec §15) proves on the device about the app itself, kept as a
// diagnostic - the emulator and the phone differ.
//   supd          first, to be seen without scrolling: whether supd keeps
//                 itself off since a boot went down while its core started
//                 (supd.blocked, SupDaemon/supd.cpp; issue #2), then the last
//                 lines of its log - the phone shows LocalState to no one
//   app-thread    std::thread of the app's CRT (msvcp120_app)
//   sqlite        sqlite3.dll loads into the app: until this call nothing in
//                 Sup.exe imported it, so it never had
//   appcontainer  an import from lib/appimports answers from the sandbox
//                 (Platform/AppContainer)
//   call-ui       the phone's call UI (VoipCallCoordinator): an outgoing call
//                 asked for (then the incoming path), each HRESULT reported -
//                 E_INVALIDARG is the app's missing VoIP agent (spec §2)
//   proximity     CommsAppsShared's screen-off at the ear: made, blanked and
//                 restored, each HRESULT reported (Platform/Proximity)
//   audio-routing AudioRoutingManager answers (the speaker)
//   call-capture, call-render  the microphone and the earpiece take the
//                 Communications category and initialize (probe P1)
//   telnet        plain Winsock connects to :23 on 127.0.0.1 and each of the
//                 phone's IPv4 addresses: which of them the sandbox lets
//                 through to CMD Injector (background setup §9.2)
//   http-*, tcp-tile, tls-tile, core-tile  which way out works (the map's
//                 tiles stayed empty on the phone): the system's HTTP
//                 (Windows.Web.Http) to OSM's tiles and Nominatim over TLS, to
//                 another host over TLS and over plain HTTP; a WinRT socket to
//                 the tile server, plain and TLS 1.2; the core's sup_http_get;
//                 the OSM tile servers whose TLS 8.1's Schannel can speak
//                 (osmde, osmhot, carto) and the suites the phone offers
//                 (http-suites, howsmyssl's JSON); core-tile2/3 the core's
//                 client again on its kept connection, tcp-tile-v6/v4 OSM's
//                 addresses one by one (where sup_http_get's 13 s go)
//   tile          the live tile: TileState frames seen, the last one and how
//                 putting it on the tile went (Services/LiveTile)
//   call-log      what CallAudio logged since the app started: the phone has
//                 no debugger to read it, and redeploying to attach one
//                 would drop the reserved capabilities
// Lines in the core's format, "<name> ok|FAIL <detail>\n".
//
// Threads: called on the UI thread, which starts activating the call's
// streams (as a call does); the checks run on the thread pool (one joins a
// thread, one waits up to 3 s for the streams), done runs back on the UI
// thread, once.
//

#pragma once

#include <functional>
#include <string>

namespace Sup
{
	namespace Services
	{
		void RunAppSelfTest(std::function<void(const std::string &report)> done);
	}
}
