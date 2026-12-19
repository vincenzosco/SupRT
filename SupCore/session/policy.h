// What the session does when a connection closes (spec §2): pure, so it is
// unit-tested (tst_session) apart from the network.
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace wa::auth {
struct Config;
}
namespace wa::binary {
struct BinaryNode;
}

namespace sup::session {

struct Decision {
    enum Kind {
        Reconnect,  // after delayMs
        Stop,       // stay down until the user logs in again (conn: Offline or LoggedOut)
        Wipe,       // the session is gone: drop creds + keys, LoggedOut
    };
    Kind kind = Stop;
    int delayMs = 0;
    bool refetchVersion = false;  // WhatsApp rejected our client version
    std::string error;            // shown to the user; empty for routine reconnects
};

// `reason`: the disconnect status code (baileys DisconnectReason, 0 if none).
// `registered`: paired with a phone. `failures`: consecutive closes without
// reaching "open" (drives the backoff; the caller resets it on open).
Decision decide(int reason, bool registered, int failures);

// Reconnect delay after `failures` consecutive failures: 0, 1 s, 2 s, 4 s … 60 s.
int backoffMs(int failures);

// A keep-alive beat (phase 6): ping, or give the connection up when the server
// said nothing for two whole beat windows (every ping gets an answer).
enum class Beat { Ping, Reconnect };
Beat onBeat(std::chrono::milliseconds sinceLastReceived, int maxSec);

// Who we register as: a web browser (Chrome) that still asks for the full
// history — requireFullSync is a separate device property — and takes every
// chunk (baileys' default skips FULL ones). Older messages beyond what the
// phone sends come on demand (Messenger::fetchHistory). Fixed at pairing: a
// session paired under another identity is refused at login and has to be
// paired again. (A macOS desktop identity with full sync is refused before the
// QR — host + device, 2026-09-27.)
void clientIdentity(wa::auth::Config &cfg);

// Server clock minus ours, from the login's <success t="seconds">; nullopt
// without a time. Outgoing messages are stamped with the server's clock: the
// N9's may be off, and sorting mixes our stamps with the server's.
std::optional<int64_t> serverOffsetMs(const wa::binary::BinaryNode &success, int64_t localNowMs);

// SupRT: the WA Web version kept on disk between starts. Asking web.whatsapp.com
// for it before every connection is a whole TLS + HTTP round on the way to the
// connection itself - the longest step of a start on EDGE; WhatsApp answers an
// old version with 405, which fetches it again (decide()). So a saved version is
// used as it is for a week.
struct SavedVersion {
    std::array<int, 3> version;
    int64_t savedAt;  // unix seconds
};
std::string formatSavedVersion(const SavedVersion &v);              // "2 3000 1043857760 1766000000"
std::optional<SavedVersion> parseSavedVersion(const std::string &text);  // nullopt: not ours / damaged
// Fresh: saved in the last kVersionMaxAgeSec, and not in the future (a clock set back).
constexpr int64_t kVersionMaxAgeSec = 7 * 24 * 3600;
bool savedVersionFresh(const SavedVersion &v, int64_t nowSec);

// "79001234567" from "+7 (900) 123-45-67".
std::string phoneDigits(const std::string &phone);
// "ABCD1234" -> "ABCD-1234".
std::string formatPairingCode(const std::string &code);

} // namespace sup::session
