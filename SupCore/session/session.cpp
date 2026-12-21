#include "session/session.h"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <iterator>

#include "auth/authstore.h"
#include "config.h"
#include "log/log.h"
#include "net/net.h"
#include "paths.h"
#include "logger.h"
#include "session/heartbeat.h"
#include "session/policy.h"
#include "socket/make_socket.h"
#include "socket/version.h"
#include "threading/thread.h"

// setAddressHint/addressHint sono definiti in baileys-cpp/src/net/net.cpp ma la
// libreria statica baileys-cpp potrebbe non estrarre net.cpp.o se nulla al suo
// interno vi fa riferimento. Definiamoli qui (no-op: l'hint non è usato per il
// routing, solo per il caching opzionale dell'IP risolto).
namespace wa {
namespace net {
std::string addressHint(const std::string&) { return {}; }
void setAddressHint(const std::string&, const std::string&) {}
}  // namespace net
}  // namespace wa

namespace sup::session {

using wa::socket::ConnectionUpdate;
using wa::socket::CredsUpdate;

namespace {

// baileys logs through one global sink: route it into ours. Debug and below only
// with SUP_DEBUG=wa (baileys is chatty); warnings and errors always.
void installBaileysLog()
{
    static bool done = false;
    if (done) return;
    done = true;
    if (logEnabled("wa")) wa::log::setLevel(wa::log::Level::Debug);
    wa::log::setSink([](wa::log::Level level, const std::string &msg) {
        if (level >= wa::log::Level::Warn) SUP_WARN("wa") << msg.c_str();
        else SUP_LOG("wa") << msg.c_str();
    });
}

wire::Reply failed(wire::ErrorCode code, const std::string &error)
{
    wire::Reply r;
    r.code = code;
    r.error = error;
    return r;
}

} // namespace

Session::Session(auth::AuthStore &auth, Options opts, StateFn onState)
    : auth_(auth)
    , opts_(std::move(opts))
    , onState_(std::move(onState))
    , version_(wa::auth::kDefaultWaVersion)
{
    installBaileysLog();
    // Before the thread exists nothing else reads these.
    wantConnected_ = auth_.registered();
    state_.me = auth_.me();
    state_.conn = wantConnected_ ? wire::Conn::Connecting : wire::Conn::LoggedOut;
    thread_ = std::thread([this] { run(); });
    post([this] {
        publish();
        connectNow();
    });
    // Keep-alive: baileys' own pinger is off (keepAliveIntervalMs = 0); the
    // heartbeat wakes with the rest of the phone and the session pings then.
    heartbeat_ = makeHeartbeat();
    beatThread_ = std::thread([this] {
        setThreadName("sup-beat");
        while (heartbeat_->wait(opts_.beatMinSec, opts_.beatMaxSec)) post([this] { beat(); });
    });
}

Session::~Session()
{
    heartbeat_->cancel();
    if (beatThread_.joinable()) beatThread_.join();
    queue_.close();
    if (thread_.joinable()) thread_.join();
}

void Session::post(std::function<void()> job) { queue_.push(std::move(job)); }

void Session::run()
{
    setThreadName("sup-session");
    for (;;) {
        std::chrono::milliseconds wait = std::chrono::hours(1);
        for (const auto &at : {retryAt_, logoutBy_}) {
            if (!at) continue;
            wait = std::min(wait, std::chrono::duration_cast<std::chrono::milliseconds>(*at - std::chrono::steady_clock::now()));
            if (wait.count() < 0) wait = std::chrono::milliseconds(0);
        }
        std::optional<std::function<void()>> job = queue_.pop(wait);
        if (job) {
            try {
                (*job)();
            } catch (const std::exception &e) {
                SUP_WARN("wa") << "session:" << e.what();
            }
            continue;
        }
        if (queue_.closed()) break;
        if (logoutBy_ && std::chrono::steady_clock::now() >= *logoutBy_) {
            SUP_WARN("wa") << "logout: WhatsApp not reached; logged out here only (the phone still lists this device)";
            finishLogout(false);
            continue;
        }
        if (retryAt_ && std::chrono::steady_clock::now() >= *retryAt_) {
            retryAt_.reset();
            connectNow();
        }
    }
    destroySocket();
}

void Session::connectNow()
{
    if (sock_ || !wantConnected_ || suspended_) return;
    retryAt_.reset();
    if (!addressLoaded_ && !opts_.addressFile.empty()) {  // the server's address from the last start
        addressLoaded_ = true;
        std::ifstream in(paths::fsPath(opts_.addressFile));
        std::string ip;
        if (std::getline(in, ip)) {
            while (!ip.empty() && (ip.back() == '\r' || ip.back() == ' ')) ip.pop_back();
            wa::net::setAddressHint("web.whatsapp.com", ip);  // refuses anything that is not an address
            addressSaved_ = ip;
        }
    }
    connectBegan_ = std::chrono::steady_clock::now();
    versionMs_ = 0;
    if (opts_.fetchVersion && !versionFetched_) {
        versionFetched_ = true;
        chooseVersion();
        versionMs_ = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - connectBegan_).count();
    }

    wa::auth::Config cfg;
    cfg.version = version_;
    cfg.tlsCaFile = opts_.caFile;
    // A permanently "online" linked device stops the phone's push notifications:
    // presence follows the UI (SetForeground).
    cfg.markOnlineOnConnect = false;
    cfg.keepAliveIntervalMs = 0;  // pings come from beat()
    clientIdentity(cfg);
    if (opts_.configure) opts_.configure(cfg);

    const uint64_t gen = ++gen_;
    state_.qr.clear();
    setState(wire::Conn::Connecting);
    try {
        std::shared_ptr<Socket> sock = wa::socket::makeWASocket(cfg, auth_.state());
        auth::AuthStore &store = auth_;
        sock->ev.on<CredsUpdate>([&store](const CredsUpdate &u) { store.saveCreds(u.creds); });  // before continuing
        sock->ev.on<ConnectionUpdate>([this, gen](const ConnectionUpdate &u) {
            post([this, gen, u] { onUpdate(gen, u); });
        });
        if (opts_.attach) opts_.attach(*sock);
        {
            std::lock_guard<std::mutex> lk(sockMtx_);
            sock_ = sock;
        }
        sock->connect();
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "connect failed:" << e.what();
        onClosed(0, e.what());
    }
}

// SupRT: the saved version when it is a week old at most and WhatsApp has not
// refused it; otherwise fetched (blocks up to 10 s: this thread only) and saved.
void Session::chooseVersion()
{
    const int64_t now = std::time(nullptr);
    if (!opts_.versionFile.empty() && !versionRejected_) {
        std::ifstream in(paths::fsPath(opts_.versionFile));
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (std::optional<SavedVersion> saved = parseSavedVersion(text)) {
            version_ = saved->version;  // also the one to fall back on if the fetch fails
            if (savedVersionFresh(*saved, now)) {
                SUP_LOG("wa") << "WA Web version" << version_[0] << version_[1] << version_[2] << "(saved)";
                return;
            }
        }
    }
    versionRejected_ = false;
    SUP_LOG("wa") << "fetching the WA Web version";
    if (std::optional<std::array<int, 3>> v = wa::socket::fetchLatestWaWebVersion(opts_.caFile, 10)) {
        version_ = *v;
        if (!opts_.versionFile.empty()) {
            std::ofstream out(paths::fsPath(opts_.versionFile), std::ios::trunc);
            out << formatSavedVersion({version_, now});
        }
    }
    SUP_LOG("wa") << "WA Web version" << version_[0] << version_[1] << version_[2];
}

void Session::destroySocket()
{
    std::shared_ptr<Socket> sock;
    {
        std::lock_guard<std::mutex> lk(sockMtx_);
        sock.swap(sock_);
    }
    if (!sock) return;
    if (opts_.onClose) opts_.onClose();
    // A lane may still hold it: end the connection now either way. The object
    // (and baileys' threads) goes with the last holder, usually right here.
    sock->end(wa::socket::kConnectionClosed, "Connection Closed");
}

std::shared_ptr<Session::Socket> Session::socket() const
{
    std::lock_guard<std::mutex> lk(sockMtx_);
    return sock_;
}

void Session::onUpdate(uint64_t gen, const ConnectionUpdate &u)
{
    if (gen != gen_ || !sock_) return;  // from a socket already destroyed
    if (u.isNewLogin) {  // SupRT: braces — SUP_LOG is an if/else (clang -Wdangling-else)
        SUP_LOG("wa") << "paired";
    }
    if (u.qr) {
        state_.qr = *u.qr;
        setState(wire::Conn::Pairing);
        if (!pairPhone_.empty() && !codeRequested_) requestCodeNow();
    }
    if (!u.connection) return;
    if (*u.connection == "open") {
        failures_ = 0;
        state_.qr.clear();
        state_.pairingCode.clear();
        pairPhone_.clear();
        if (std::optional<wa::auth::Me> me = sock_->user()) state_.me = me->id;
        if (logoutBy_) {  // connected only to log out
            finishLogout(true);
            return;
        }
        setState(wire::Conn::Open);
        openedAt_ = std::chrono::steady_clock::now();
        if (!opts_.addressFile.empty()) {
            const std::string ip = wa::net::addressHint("web.whatsapp.com");
            if (!ip.empty() && ip != addressSaved_) {
                std::ofstream out(paths::fsPath(opts_.addressFile), std::ios::trunc);
                out << ip << "\n";
                addressSaved_ = ip;
            }
        }
        {
            // Where the time to "open" went (-1: a phase the socket did not reach).
            const Socket::ConnectTimings t = sock_->connectTimings();
            const long long total = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - connectBegan_).count();
            SUP_NOTE("wa") << "open after" << total << "ms: WA version" << versionMs_ << "ms, dns" << t.dnsMs << "ms, tcp"
                           << t.tcpMs << "ms, tls" << t.tlsMs << "ms, upgrade" << t.upgradeMs << "ms, noise" << t.noiseMs
                           << "ms, login" << t.loginMs << "ms, tries" << t.attempts << "(socket total" << t.totalMs << "ms)";
        }
        if (opts_.onOpen) opts_.onOpen();
    } else if (*u.connection == "close") {
        onClosed(u.lastDisconnectReason.value_or(0), u.error.value_or(std::string()));
    }
}

void Session::onClosed(int reason, const std::string &error)
{
    destroySocket();
    const bool registered = auth_.registered();
    const Decision d = decide(reason, registered, failures_);
    // Always logged: why the connection went and how long it had been open (a line per connection).
    {
        const long long openFor =
            openedAt_ == std::chrono::steady_clock::time_point()
                ? -1
                : std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - openedAt_).count();
        const std::string wasOpen = openFor < 0 ? std::string("never open") : std::to_string(openFor) + " s open";
        SUP_NOTE("wa") << "closed" << reason << error.c_str() << "after" << wasOpen.c_str() << "->"
                       << (d.kind == Decision::Reconnect ? "reconnect in" : d.kind == Decision::Stop ? "stop" : "wipe")
                       << d.delayMs << "ms";
        openedAt_ = std::chrono::steady_clock::time_point();
    }

    if (d.kind == Decision::Reconnect) {
        if (d.refetchVersion) {
            versionFetched_ = false;
            versionRejected_ = true;
        }
        if (reason != 515) ++failures_;
        if (d.delayMs == 0) {
            connectNow();
        } else {
            retryAt_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(d.delayMs);
            setState(wire::Conn::Offline, d.error);
        }
        return;
    }

    if (logoutBy_) {  // no reconnecting: nothing more to tell WhatsApp
        finishLogout(false);
        return;
    }
    wantConnected_ = false;
    state_.qr.clear();
    state_.pairingCode.clear();
    if (pairReply_) {
        pairReply_(failed(wire::ErrorCode::Failed, "Pairing did not complete"));
        pairReply_ = nullptr;
    }
    pairPhone_.clear();
    if (d.kind == Decision::Wipe || !registered) {
        // Also after a failed pairing: a pairing-code request left creds.me set,
        // which would turn the next attempt into a login instead of a registration.
        auth_.reset();
        if (registered && opts_.onWiped) opts_.onWiped();
        state_.me.clear();
        setState(wire::Conn::LoggedOut, d.error);
    } else {
        setState(wire::Conn::Offline, d.error);
    }
}

void Session::requestCodeNow()
{
    codeRequested_ = true;
    try {
        state_.pairingCode = formatPairingCode(sock_->requestPairingCode(pairPhone_));  // blocks on a query
        publish();
        if (pairReply_) pairReply_(wire::Reply());
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "pairing code request failed:" << e.what();
        if (pairReply_) pairReply_(failed(wire::ErrorCode::Failed, e.what()));
        pairPhone_.clear();
    }
    pairReply_ = nullptr;
}

void Session::setState(wire::Conn conn, std::string error)
{
    static const char *const names[] = {"LoggedOut", "Connecting", "Pairing", "Open", "Offline"};
    if (conn != state_.conn || !error.empty()) {  // SupRT: braces, as in onUpdate()
        SUP_LOG("wa") << "state" << names[static_cast<int>(conn)] << error.c_str();
    }
    state_.conn = conn;
    state_.error = std::move(error);
    publish();
}

void Session::publish()
{
    if (onState_) onState_(state_);
}

void Session::beat()
{
    ++beats_;
    const auto now = std::chrono::steady_clock::now();
    if (now - countersSince_ >= std::chrono::hours(1)) {
        SUP_LOG("wa") << "power: last hour beats" << beats_ << "pings" << pings_ << "silent drops" << silentDrops_;
        beats_ = pings_ = silentDrops_ = 0;
        countersSince_ = now;
    }
    if (!sock_ || state_.conn != wire::Conn::Open) return;
    if (onBeat(sock_->sinceLastReceived(), opts_.beatMaxSec) == Beat::Reconnect) {
        ++silentDrops_;
        SUP_WARN("wa") << "no answer from WhatsApp: reconnecting";
        onClosed(wa::socket::kConnectionLost, "Connection was lost");
        return;
    }
    ++pings_;
    sock_->sendKeepAlive();
}

void Session::login()
{
    post([this] {
        wantConnected_ = true;
        failures_ = 0;
        connectNow();
    });
}

void Session::logout(ReplyFn reply)
{
    post([this, reply] {
        if (logoutReply_) logoutReply_(wire::Reply());  // asked twice: one logout
        logoutReply_ = reply;
        if (sock_ && state_.conn == wire::Conn::Open) {
            finishLogout(true);
            return;
        }
        if (!auth_.registered()) {  // never paired: nothing to tell WhatsApp
            finishLogout(false);
            return;
        }
        // Paired but not connected: connect to tell the phone, for a while.
        SUP_LOG("wa") << "logout: connecting to tell WhatsApp";
        logoutBy_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(kLogoutConnectMs);
        wantConnected_ = true;
        retryAt_.reset();
        connectNow();
    });
}

void Session::finishLogout(bool tellWhatsApp)
{
    logoutBy_.reset();
    wantConnected_ = false;
    retryAt_.reset();
    if (tellWhatsApp && sock_) {
        try {
            sock_->logout();  // remove-companion-device, its answer waited for: the phone drops this device
            SUP_LOG("wa") << "logged out: the phone was told";
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "logout:" << e.what();
        }
    }
    destroySocket();
    auth_.reset();
    if (opts_.onWiped) opts_.onWiped();
    pairPhone_.clear();
    if (pairReply_) {
        pairReply_(failed(wire::ErrorCode::Failed, "Logged out"));
        pairReply_ = nullptr;
    }
    state_ = wire::State();
    publish();
    if (logoutReply_) {
        logoutReply_(wire::Reply());
        logoutReply_ = nullptr;
    }
}

void Session::requestPairingCode(std::string phone, ReplyFn reply)
{
    post([this, phone = std::move(phone), reply] {
        const std::string digits = phoneDigits(phone);
        if (digits.size() < 7) {
            reply(failed(wire::ErrorCode::BadRequest, "Enter the phone number with the country code"));
            return;
        }
        if (state_.conn == wire::Conn::Open) {
            reply(failed(wire::ErrorCode::BadRequest, "Already logged in"));
            return;
        }
        if (pairReply_) pairReply_(failed(wire::ErrorCode::Failed, "Superseded by a new request"));
        pairPhone_ = digits;
        pairReply_ = reply;
        codeRequested_ = false;
        state_.pairingCode.clear();
        if (sock_ && state_.conn == wire::Conn::Pairing) {
            requestCodeNow();
        } else {  // requested on the next QR
            wantConnected_ = true;
            connectNow();
        }
    });
}

void Session::networkUp()
{
    post([this] {
        if (!retryAt_) return;
        failures_ = 0;
        connectNow();
    });
}

// SupRT: the phone freezes a suspended app and its sockets die (spec §2); Sup's
// daemon never sleeps. Updates of the closed socket are dropped by onUpdate()
// (sock_ is null), so the close is not taken for a failure.
void Session::suspend()
{
    post([this] {
        suspended_ = true;
        retryAt_.reset();
        destroySocket();
    });
}

void Session::resume()
{
    post([this] {
        suspended_ = false;
        failures_ = 0;
        connectNow();  // no-op unless a connection is wanted
    });
}

} // namespace sup::session
