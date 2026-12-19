// The WhatsApp connection's lifecycle (spec §2): owns the baileys socket on the
// daemon's `session` thread — creating it, following its connection updates,
// destroying it (which joins baileys' worker: can take seconds, never on main)
// and reconnecting per session::decide().
//
// Every public method is thread-safe: it posts to the session thread.
//
// SupRT: suspend()/resume() — the phone freezes a suspended app and its sockets
// die (spec §2), so the socket is closed before that and reopened after; Sup's
// daemon never sleeps.
#pragma once
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "threading/blockingqueue.h"
#include "wire/protocol.h"

namespace wa::auth {
struct Config;
}
namespace wa::socket {
class CallsSocket;  // = WASocketFull
struct ConnectionUpdate;
}

namespace sup::auth {
class AuthStore;
}

namespace sup::session {

class Heartbeat;

class Session {
public:
    using Socket = wa::socket::CallsSocket;

    struct Options {
        std::string caFile;         // PEM bundle for baileys' TLS
        bool fetchVersion = true;   // ask web.whatsapp.com for the current WA Web version
        // SupRT: where the address WhatsApp's server answered on is kept between starts (UTF-8; ""
        // not kept): a cold start then needs no DNS lookup, which stalls for 4-5 s now and then.
        std::string addressFile;
        std::string versionFile;    // SupRT: where the version is kept between starts (UTF-8; "": not kept)
        // Hooks, all on the session thread:
        std::function<void(wa::auth::Config &)> configure;  // before a socket is made
        std::function<void(Socket &)> attach;               // a new socket, before connect()
        std::function<void()> onOpen;                       // the connection is open
        std::function<void()> onClose;                      // … and no longer
        std::function<void()> onWiped;                      // the session was dropped: forget its data
        // Keep-alive window (s): a ping on each heartbeat inside it. The tuning
        // knob for battery vs. WhatsApp dropping an idle connection.
        int beatMinSec = 30;
        int beatMaxSec = 60;
    };
    using StateFn = std::function<void(const wire::State &)>;  // session thread
    using ReplyFn = std::function<void(const wire::Reply &)>;  // session thread

    // Publishes the initial state and, if already paired, connects.
    Session(auth::AuthStore &auth, Options opts, StateFn onState);
    ~Session();  // disconnects, joins

    void login();                                             // connect (QR flow when not paired)
    void logout(ReplyFn reply);                               // unlink from the phone, wipe the session
    void requestPairingCode(std::string phone, ReplyFn reply);  // login by code instead of QR
    void networkUp();                                         // retry a pending reconnect now
    // SupRT: the phone freezes a suspended app and its sockets die (spec §2);
    // Sup's daemon never sleeps. suspend() closes the socket and plans no
    // reconnect, leaving the state as it was; resume() connects at once (no
    // backoff) if a connection is wanted.
    void suspend();
    void resume();

    // The current socket, for blocking calls from the job lanes; null when there
    // is none. Holding it keeps the object alive, not the connection: calls on a
    // replaced socket fail fast (428), and it is destroyed with the last holder.
    std::shared_ptr<Socket> socket() const;

private:
    void post(std::function<void()> job);
    void run();
    void connectNow();
    void destroySocket();
    void onUpdate(uint64_t gen, const wa::socket::ConnectionUpdate &u);
    void onClosed(int reason, const std::string &error);
    void requestCodeNow();
    void setState(wire::Conn conn, std::string error = std::string());
    void publish();
    void finishLogout(bool tellWhatsApp);  // the socket's logout (when open), then everything local goes
    void beat();  // a heartbeat: ping, or reconnect a silent connection
    void chooseVersion();  // the saved WA Web version, or a fetched one

    auth::AuthStore &auth_;
    Options opts_;
    StateFn onState_;
    BlockingQueue<std::function<void()>> queue_;
    std::thread thread_;

    // Session thread only.
    std::shared_ptr<Socket> sock_;     // written on the session thread only
    mutable std::mutex sockMtx_;      // guards sock_ for socket()
    uint64_t gen_ = 0;                  // tags updates: late ones from a destroyed socket are ignored
    std::array<int, 3> version_;
    bool versionFetched_ = false;
    std::chrono::steady_clock::time_point connectBegan_;  // for the log: from connectNow() to "open"
    std::chrono::steady_clock::time_point openedAt_;      // for the log: when the connection opened (none: not open)
    long long versionMs_ = 0;                             // …of which choosing the WA Web version
    bool versionRejected_ = false;
    bool addressLoaded_ = false;
    std::string addressSaved_;  // what addressFile holds (this process)  // WhatsApp answered 405: the saved version is no good
    bool wantConnected_ = false;
    bool suspended_ = false;  // SupRT: between suspend() and resume(), no socket
    int failures_ = 0;
    std::optional<std::chrono::steady_clock::time_point> retryAt_;
    std::string pairPhone_;
    ReplyFn pairReply_;
    // A logout asked for while not connected: connect first (the phone must be
    // told to drop this device), then log out; or, past the deadline, only here.
    ReplyFn logoutReply_;
    std::optional<std::chrono::steady_clock::time_point> logoutBy_;
    static constexpr int kLogoutConnectMs = 20000;
    bool codeRequested_ = false;
    wire::State state_;
    // [power] counters, logged hourly (session thread).
    int beats_ = 0, pings_ = 0, silentDrops_ = 0;
    std::chrono::steady_clock::time_point countersSince_ = std::chrono::steady_clock::now();

    std::unique_ptr<Heartbeat> heartbeat_;
    std::thread beatThread_;  // waits for heartbeats, posts beat()
};

} // namespace sup::session
