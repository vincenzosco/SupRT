#include "session/policy.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "binary/node.h"
#include "config.h"

namespace sup::session {

int backoffMs(int failures)
{
    if (failures <= 0) return 0;
    return std::min(60'000, 1'000 << std::min(failures - 1, 6));
}

Beat onBeat(std::chrono::milliseconds sinceLastReceived, int maxSec)
{
    return sinceLastReceived > std::chrono::seconds(2 * maxSec) ? Beat::Reconnect : Beat::Ping;
}

Decision decide(int reason, bool registered, int failures)
{
    Decision d;
    switch (reason) {
    case 401:  // removed from the phone's linked devices
        d.kind = Decision::Wipe;
        d.error = "Logged out on the phone";
        return d;
    case 403:
        d.kind = Decision::Wipe;
        d.error = "WhatsApp refused this account";
        return d;
    case 411:  // multi-device mismatch
    case 419:  // unauthorized
        d.kind = Decision::Wipe;
        d.error = "The session is no longer valid";
        return d;
    case 440:  // the same session connected from somewhere else
        d.kind = Decision::Stop;
        d.error = "The session was opened elsewhere";
        return d;
    case 405:  // client version rejected: fetch the current one and retry, with backoff
        d.kind = Decision::Reconnect;
        d.refetchVersion = true;
        d.delayMs = backoffMs(failures + 1);
        return d;
    case 515:  // restart required, e.g. right after pairing
        d.kind = Decision::Reconnect;
        return d;
    default:
        break;
    }
    if (!registered) {
        // Pairing ended without success (the QR expired, …): wait for the user.
        d.kind = Decision::Stop;
        return d;
    }
    d.kind = Decision::Reconnect;
    d.delayMs = backoffMs(failures + 1);
    return d;
}

void clientIdentity(wa::auth::Config &cfg)
{
    cfg.browser = wa::auth::Browsers::ubuntu("Chrome");
    cfg.syncFullHistory = true;
    cfg.shouldSyncHistoryMessage = [](const proto::Message_HistorySyncNotification &) { return true; };
}

std::optional<int64_t> serverOffsetMs(const wa::binary::BinaryNode &success, int64_t localNowMs)
{
    auto it = success.attrs.find("t");
    if (it == success.attrs.end()) return std::nullopt;
    int64_t t = 0;
    for (char c : it->second) {
        if (c < '0' || c > '9') return std::nullopt;
        t = t * 10 + (c - '0');
    }
    if (t <= 0) return std::nullopt;
    return t * 1000 - localNowMs;
}

std::string formatSavedVersion(const SavedVersion &v)
{
    return std::to_string(v.version[0]) + " " + std::to_string(v.version[1]) + " " + std::to_string(v.version[2]) + " " +
           std::to_string(v.savedAt);
}

std::optional<SavedVersion> parseSavedVersion(const std::string &text)
{
    long long n[4];
    int used = 0;
    if (std::sscanf(text.c_str(), "%lld %lld %lld %lld %n", &n[0], &n[1], &n[2], &n[3], &used) != 4) return std::nullopt;
    // Every part positive and a plausible size: a damaged file must not become a version.
    for (long long x : n)
        if (x <= 0) return std::nullopt;
    if (n[0] > 100 || n[1] > 100000 || n[2] > 2000000000LL) return std::nullopt;
    SavedVersion v;
    v.version = {int(n[0]), int(n[1]), int(n[2])};
    v.savedAt = n[3];
    return v;
}

bool savedVersionFresh(const SavedVersion &v, int64_t nowSec)
{
    return v.savedAt <= nowSec && nowSec - v.savedAt < kVersionMaxAgeSec;
}

std::string phoneDigits(const std::string &phone)
{
    std::string d;
    for (char c : phone)
        if (std::isdigit(static_cast<unsigned char>(c))) d.push_back(c);
    return d;
}

std::string formatPairingCode(const std::string &code)
{
    return code.size() == 8 ? code.substr(0, 4) + "-" + code.substr(4) : code;
}

} // namespace sup::session
