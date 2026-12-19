#include "host/corehost.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <system_error>
#include <utility>

#include "auth/authstore.h"
#include "call/calls.h"
#include "chat/messenger.h"
#include "config.h"
#include "db/db.h"
#include "host/selftest.h"
#include "log/log.h"
#include "logger.h"
#include "ops/lane.h"
#include "paths.h"
#include "session/session.h"
#include "store/schema.h"
#include "store/writer.h"
#include "tile/tiles.h"

namespace sup::host {

namespace {

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

wire::Reply error(wire::ErrorCode code, const char *text)
{
    wire::Reply r;
    r.code = code;
    r.error = text;
    return r;
}

wire::Reply notImplemented()
{
    return error(wire::ErrorCode::NotImplemented, "not implemented");
}

bool exists(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::exists(paths::fsPath(path), ec);
}

// Left beside sup.db when it could not be moved aside at once (open files
// cannot be renamed on Windows): the next start moves it before opening it.
std::string corruptMarker(const std::string &dbPath)
{
    return dbPath + ".corrupt";
}

} // namespace

std::string storageErrorText(int sqliteCode)
{
    if (sqliteCode == 0) return std::string();
    return sqliteCode == 13 ? "storage full" : "storage failed";  // SQLITE_FULL: writes wait for space
}

void moveCorruptAside(const std::string &dbPath, int64_t nowMs)
{
    const std::string aside = dbPath + ".corrupt-" + std::to_string(nowMs);
    const char *const suffixes[] = {"", "-wal", "-shm"};
    for (const char *sfx : suffixes) {
        std::error_code ec;
        if (!exists(dbPath + sfx)) continue;
        std::filesystem::rename(paths::fsPath(dbPath + sfx), paths::fsPath(aside + sfx), ec);
        if (ec) SUP_WARN("db") << "cannot move" << (dbPath + sfx).c_str() << "aside:" << ec.message().c_str();
    }
    SUP_WARN("db") << "sup.db moved to" << aside.c_str();
}

CoreHost::CoreHost(CoreConfig config, sup_frame_fn fn, void *ctx)
    : config_(std::move(config)), fn_(fn), ctx_(ctx)
{
}

CoreHost::~CoreHost()
{
    stop();
}

bool CoreHost::start(std::string *error)
{
    paths::init(config_.dataDir);
    log::init(paths::logDir(), config_.logCategories);

    const std::string dbPath = paths::dbPath();
    try {
        if (exists(corruptMarker(dbPath))) {  // the last run's writer found sup.db corrupt
            moveCorruptAside(dbPath, nowMs());
            std::error_code ec;
            std::filesystem::remove(paths::fsPath(corruptMarker(dbPath)), ec);
        }
        const bool fresh = !exists(dbPath);
        db::Db db(dbPath, db::Mode::Writer);
        store::migrate(db);
        if (fresh) {
            // A UI still running from before (a database recreated after
            // corruption) only catches up on a higher seq, and reloads on a new
            // epoch: start both at the clock.
            db.prepare("UPDATE meta SET value = ?1 WHERE key IN ('seq', 'epoch')").bind(1, nowMs()).exec();
        }
        auth_.reset(new auth::AuthStore(paths::authDbPath()));
    } catch (const std::exception &e) {
        SUP_WARN("db") << "cannot open the state in" << paths::dataDir().c_str() << e.what();
        if (error) *error = e.what();
        return false;
    }

    // Commits are reported on the writer thread, state on the session thread;
    // frames leave from the dispatch thread.
    store::Writer::Options wopts;
    wopts.failed = [this](int code, std::string message) {  // writer thread
        dispatcher_.post([this, code, message] { onStorageFailed(code, message); });
    };
    writer_.reset(new store::Writer(
        dbPath,
        [this](store::Committed c) { dispatcher_.post([this, c] { notifyChanged(c.seq, c.chats); }); },
        wopts));
    interactive_.reset(new ops::Lane("sup-interactive"));
    bulk_.reset(new ops::Lane("sup-bulk"));
    mediaLane_.reset(new ops::Lane("sup-media", ops::Lane::Order::Fifo, 2));  // two downloads at once
    thumbs_.reset(new ops::Lane("sup-thumbs", ops::Lane::Order::Lifo));
    avatars_.reset(new ops::Lane("sup-avatars", ops::Lane::Order::Lifo));

    try {
        chat::Messenger::Hooks hooks;
        hooks.alerts = [this](std::vector<notify::Alert> alerts) {  // writer thread
            dispatcher_.post([this, alerts = std::move(alerts)] { onAlerts(alerts); });
        };
        hooks.progress = [this](int64_t msgId, int64_t done, int64_t total) {  // media lane
            wire::Progress m;
            m.msgId = msgId;
            m.done = done;
            m.total = total;
            broadcastLater(wire::encode(0, m));
        };
        hooks.profile = [this](std::string jid, std::string photo, std::string about, int64_t since,
                               std::string name) {  // avatars lane
            wire::Profile m;
            m.jid = std::move(jid);
            m.photo = std::move(photo);
            m.about = std::move(about);
            m.since = since;
            m.name = std::move(name);
            broadcastLater(wire::encode(0, m));
        };
        hooks.thumb = [this](int64_t msgId, std::string jpeg) {  // thumbs lane
            wire::ThumbData m;
            m.msgId = msgId;
            m.jpeg = std::move(jpeg);
            broadcastLater(wire::encode(0, m));
        };
        hooks.presence = [this](std::string jid, std::string participant, std::string state, int64_t lastSeen,
                                int online) {  // session thread
            wire::Presence m;
            m.jid = std::move(jid);
            m.participant = std::move(participant);
            m.state = std::move(state);
            m.lastSeen = lastSeen;
            m.online = online;
            broadcastLater(wire::encode(0, m));
        };
        hooks.sync = [this](int syncType, int progress, bool done) {  // session thread
            dispatcher_.post([this, syncType, progress, done] {
                // baileys' HistorySyncType: what each chunk carries.
                switch (syncType) {
                case 0: sync_.stage = wire::SyncStage::Chats; break;     // INITIAL_BOOTSTRAP
                case 1: sync_.stage = wire::SyncStage::Statuses; break;  // INITIAL_STATUS_V3
                case 2:                                                   // FULL
                case 3:                                                   // RECENT
                case 6: sync_.stage = wire::SyncStage::Messages; break;  // ON_DEMAND
                case 4: sync_.stage = wire::SyncStage::Contacts; break;  // PUSH_NAME
                default: break;  // NON_BLOCKING_DATA and the end: the part stays
                }
                if (progress >= 0 && progress <= 100 && sync_.stage == wire::SyncStage::Messages)
                    sync_.percent = static_cast<uint8_t>(progress);
                sync_.done = done;
                broadcast(wire::encode(0, sync_));
            });
        };
        messenger_.reset(new chat::Messenger(
            dbPath, *writer_, chat::Messenger::Lanes{*interactive_, *bulk_, *mediaLane_, *thumbs_, *avatars_},
            [this] { return session_ ? session_->socket() : nullptr; }, hooks));
    } catch (const std::exception &e) {
        SUP_WARN("db") << "cannot open" << dbPath.c_str() << e.what();
        if (error) *error = e.what();
        return false;
    }
    chat::Messenger *m = messenger_.get();

    tile::Tiles::Hooks tileHooks;
    tileHooks.emit = [this](wire::TileState s) {  // the tile lane
        std::string f = wire::encode(0, s);
        dispatcher_.post([this, f = std::move(f)] {
            lastTile_ = f;
            broadcast(f);
        });
    };
    tileHooks.fetchAvatar = [m](const std::string &jid) { m->fetchAvatar(jid); };
    tileHooks.fetchLarge = [m](const std::string &jid, const std::string &path, std::function<void()> done) {
        m->fetchLargeAvatar(jid, path, std::move(done));
    };
    tiles_.reset(new tile::Tiles(dbPath, paths::dataDir() + "\\tiles", tileHooks));
    tiles_->refresh();  // what sup.db says now: the tile may be from before

    // Calls (voip spec §3.2): snapshots go out like Presence; media goes to the
    // host's callback straight from baileys' media thread, never through here.
    callLane_.reset(new ops::Lane("sup-calls"));
    call::Calls::Hooks callHooks;
    callHooks.state = [this](wire::CallState s) { broadcastLater(wire::encode(0, s)); };
    if (config_.media) {
        sup_media_fn fn = config_.media;
        void *ctx = config_.mediaCtx;
        callHooks.media = [fn, ctx](unsigned kind, const std::string &id, const uint8_t *data, size_t len,
                                    unsigned arg) { fn(ctx, kind, id.c_str(), data, static_cast<unsigned>(len), arg); };
    }
    calls_.reset(new call::Calls(*writer_, *callLane_, [this] { return session_ ? session_->socket() : nullptr; },
                                 callHooks));
    call::Calls *calls = calls_.get();

    session::Session::Options opts;
    opts.caFile = paths::utf8(config_.caFile);
    opts.versionFile = paths::dataDir() + "/wa-version";
    opts.addressFile = paths::dataDir() + "/wa-address";
    // SupRT: no SUP_HEARTBEAT (no environment for a phone app): Sup's default window.
    opts.configure = [m, calls](wa::auth::Config &cfg) {
        m->configure(cfg);
        calls->configure(cfg);
        // What the socket logs from its own threads, into core.log.
        cfg.logger = [](wa::log::Level level, const std::string &msg) {
            if (level >= wa::log::Level::Warn) SUP_WARN("baileys") << msg.c_str();
            else SUP_LOG("baileys") << msg.c_str();
        };
    };
    opts.attach = [m, calls](session::Session::Socket &sock) {
        m->attach(sock);
        calls->attach(sock);
    };
    opts.onOpen = [m] { m->onOpen(); };
    opts.onClose = [m, calls] {
        m->onClose();
        calls->onClose();
    };
    opts.onWiped = [m] { m->onWiped(); };  // SupRT: no notifications to clear
    // SupRT: the app says Hello the moment sup_core_open returns, which can be
    // before the session's first report reaches this thread (Sup's UI connected
    // long after its daemon started). Seed the state the session starts with
    // (Session's constructor computes the same), queued ahead of any Hello, so
    // a paired user never sees LoggedOut for an instant.
    {
        wire::State seed;
        seed.me = auth_->me();
        seed.conn = auth_->registered() ? wire::Conn::Connecting : wire::Conn::LoggedOut;
        dispatcher_.post([this, seed] { sessionState_ = seed; });
    }
    session_.reset(new session::Session(*auth_, opts, [this](const wire::State &s) {  // session thread
        dispatcher_.post([this, s] {
            sessionState_ = s;
            publishState();
        });
    }));
    return true;
}

bool CoreHost::post(const unsigned char *frame, unsigned len)
{
    std::string bytes(reinterpret_cast<const char *>(frame), len);
    return dispatcher_.post([this, bytes = std::move(bytes)] { onBytes(bytes); });
}

void CoreHost::postMedia(unsigned kind, const std::string &callId, const unsigned char *data, unsigned len,
                         unsigned arg)
{
    if (calls_) calls_->postMedia(kind, callId, data, len, arg);
}

void CoreHost::stop()
{
    // Queued commands run while everything they use is alive; after this the
    // callback is never called again.
    dispatcher_.stop();

    // Sup's ~Daemon. Lanes first: their jobs ask the session for its socket.
    // Queued jobs are dropped rather than run (a queue of avatar queries or
    // downloads takes minutes): unsent texts stay in the outbox, receipts go
    // with the next MarkRead, a download left "loading" is reset on the next start.
    if (messenger_) messenger_->stop();
    for (ops::Lane *l : {interactive_.get(), bulk_.get(), mediaLane_.get(), thumbs_.get(), avatars_.get(), callLane_.get()})
        if (l) l->drop();
    for (ops::Lane *l : {interactive_.get(), bulk_.get(), mediaLane_.get(), thumbs_.get(), avatars_.get(), callLane_.get()})
        if (l) l->stop();
    tiles_.reset();  // after the avatars lane: its fetches call back into it
    session_.reset();
    calls_.reset();  // after the socket: its call handlers point here
    callLane_.reset();
    interactive_.reset();
    bulk_.reset();
    mediaLane_.reset();
    thumbs_.reset();
    avatars_.reset();
    messenger_.reset();
    auth_.reset();
    writer_.reset();

    // The self-test may still be in its TLS check (up to its 15 s deadline);
    // its report is dropped - the dispatcher no longer takes posts.
    if (selfTest_.joinable())
        selfTest_.join();
}

void CoreHost::onBytes(const std::string &bytes)
{
    try {
        buffer_.append(bytes.data(), bytes.size());
        wire::Frame frame;
        while (buffer_.next(&frame))
            onFrame(frame);
    } catch (const std::exception &e) {
        // A malformed frame: Sup drops that client. In-process there is one
        // client and no connection, so the stream starts over.
        SUP_WARN("ipc") << "bad frame, the stream starts over:" << e.what();
        buffer_ = wire::FrameBuffer();
    } catch (...) {
        SUP_WARN("ipc") << "bad frame, the stream starts over";
        buffer_ = wire::FrameBuffer();
    }
}

void CoreHost::onFrame(const wire::Frame &frame)
{
    if (frame.type == wire::Type::Hello) {
        wire::Hello hello;
        wire::decode(frame.body, hello);
        if (hello.protocol != wire::kProtocolVersion || hello.schema != static_cast<uint32_t>(db::kSchemaVersion)) {
            // SupRT: no older daemon to retire for a newer UI - one binary.
            greeted_ = false;
            emit(wire::encode(frame.reqId, error(wire::ErrorCode::VersionMismatch, "core and UI versions differ")));
            return;
        }
        greeted_ = true;
        emit(wire::encode(frame.reqId, wire::Reply()));
        publishState();  // Sup's rule: State right after the handshake
        if (!lastTile_.empty()) emit(lastTile_);
        if (sync_.stage != wire::SyncStage::None) emit(wire::encode(0, sync_));
        // A call that rang before this UI said Hello (voip plan, Review Focus).
        for (const wire::CallState &s : calls_->live()) emit(wire::encode(0, s));
        return;
    }
    if (!greeted_) {
        emit(wire::encode(frame.reqId, error(wire::ErrorCode::BadRequest, "Hello first")));
        return;
    }
    onCommand(frame, replyFor(frame.reqId));
}

CoreHost::ReplyFn CoreHost::replyFor(uint32_t reqId)
{
    // Answers come from any thread (the session's logout, pairing): they hop
    // back here, as ControlServer's did.
    return [this, reqId](const wire::Reply &r) {
        if (dispatcher_.onThread()) emit(wire::encode(reqId, r));
        else dispatcher_.post([this, reqId, r] { emit(wire::encode(reqId, r)); });
    };
}

// Sup's Daemon::Private::onCommand, plus SupRT's frames.
void CoreHost::onCommand(const wire::Frame &f, ReplyFn reply)
{
    switch (f.type) {
    case wire::Type::Login:
        session_->login();
        reply(wire::Reply());
        break;
    case wire::Type::Logout:
        calls_->endAll();
        session_->logout(reply);
        break;
    case wire::Type::SendText: {
        wire::SendText m;
        wire::decode(f.body, m);
        messenger_->sendText(m.jid, m.text, m.quotedMsgId);
        reply(wire::Reply());
        break;
    }
    case wire::Type::SendMedia: {
        wire::SendMedia m;
        wire::decode(f.body, m);
        messenger_->sendMedia(m.jid, m.path, m.type, m.caption);
        reply(wire::Reply());
        break;
    }
    case wire::Type::React: {
        wire::React m;
        wire::decode(f.body, m);
        messenger_->react(m.msgId, m.emoji);
        reply(wire::Reply());
        break;
    }
    case wire::Type::EditMessage: {
        wire::EditMessage m;
        wire::decode(f.body, m);
        messenger_->editMessage(m.msgId, m.text);
        reply(wire::Reply());
        break;
    }
    case wire::Type::DeleteMessage: {
        wire::DeleteMessage m;
        wire::decode(f.body, m);
        messenger_->deleteMessage(m.msgId, m.forEveryone);
        reply(wire::Reply());
        break;
    }
    case wire::Type::MarkRead: {
        wire::MarkRead m;
        wire::decode(f.body, m);
        messenger_->markRead(m.jid);
        reply(wire::Reply());
        notify::Alert cleared;  // read here: its notification goes (Sup's notifier.clear)
        cleared.jid = m.jid;
        cleared.clear = true;
        emitNotify(cleared);
        break;
    }
    case wire::Type::SetForeground: {
        wire::SetForeground m;
        wire::decode(f.body, m);
        messenger_->setForeground(m.on);
        setBackground(!m.on);
        reply(wire::Reply());
        break;
    }
    case wire::Type::DownloadMedia: {
        wire::DownloadMedia m;
        wire::decode(f.body, m);
        messenger_->downloadMedia(m.msgId);
        reply(wire::Reply());
        break;
    }
    case wire::Type::CancelDownload: {
        wire::CancelDownload m;
        wire::decode(f.body, m);
        messenger_->cancelDownload(m.msgId);
        reply(wire::Reply());
        break;
    }
    case wire::Type::Thumbnail: {
        wire::Thumbnail m;
        wire::decode(f.body, m);
        messenger_->thumbnail(m.msgId);
        reply(wire::Reply());
        break;
    }
    case wire::Type::FetchAvatar: {
        wire::FetchAvatar m;
        wire::decode(f.body, m);
        messenger_->fetchAvatar(m.jid);
        reply(wire::Reply());
        break;
    }
    case wire::Type::FetchProfile: {
        wire::FetchProfile m;
        wire::decode(f.body, m);
        messenger_->fetchProfile(m.jid);
        reply(wire::Reply());
        break;
    }
    case wire::Type::UpdateProfile: {
        wire::UpdateProfile m;
        wire::decode(f.body, m);
        messenger_->updateProfile(m.field, m.value);
        reply(wire::Reply());
        break;
    }
    case wire::Type::FetchHistory: {
        wire::FetchHistory m;
        wire::decode(f.body, m);
        messenger_->fetchHistory(m.jid);
        reply(wire::Reply());
        break;
    }
    case wire::Type::SetActiveChat: {
        wire::SetActiveChat m;
        wire::decode(f.body, m);
        messenger_->watchPresence(m.jid);
        activeChat_ = m.jid;
        reply(wire::Reply());
        break;
    }
    case wire::Type::RequestPairingCode: {
        wire::RequestPairingCode m;
        wire::decode(f.body, m);  // a bad body throws: the stream starts over
        session_->requestPairingCode(m.phone, reply);
        break;
    }
    // ---- SupRT
    case wire::Type::NetworkChanged: {
        wire::NetworkChanged m;
        wire::decode(f.body, m);
        SUP_LOG("wa") << "network" << (m.up ? "up" : "down");
        // Only ever a shortcut: attempts never wait for it.
        if (m.up) session_->networkUp();
        reply(wire::Reply());
        break;
    }
    case wire::Type::Suspend:
        calls_->endAll();  // the peer sees the end before the socket goes
        session_->suspend();
        reply(wire::Reply());
        break;
    case wire::Type::Resume:
        session_->resume();
        reply(wire::Reply());
        break;
    case wire::Type::SelfTest:
        if (selfTestRunning_) {
            reply(error(wire::ErrorCode::BadRequest, "self-test running"));
        } else {
            reply(wire::Reply());
            startSelfTest(f.reqId);
        }
        break;
    case wire::Type::SendLocation: {
        wire::SendLocation m;
        wire::decode(f.body, m);
        messenger_->sendLocation(m);
        reply(wire::Reply());
        break;
    }
    case wire::Type::SendContact: {
        wire::SendContact m;
        wire::decode(f.body, m);
        messenger_->sendContact(m);
        reply(wire::Reply());
        break;
    }
    case wire::Type::ClearCalls:
        writer_->post([](store::Txn &t) { store::clearCalls(t); });
        reply(wire::Reply());
        break;
    case wire::Type::CreateGroup:
    case wire::Type::GroupAction:
    case wire::Type::ChatAction:
    case wire::Type::StarMessage:
    case wire::Type::EditContact:
    case wire::Type::PostStatus: {
        auto answer = [reply](const std::string &error, const std::string &value) {
            wire::Reply r;
            if (!error.empty()) {
                r.code = wire::ErrorCode::Failed;
                r.error = error;
            }
            r.value = value;
            reply(r);
        };
        if (f.type == wire::Type::PostStatus) {
            wire::PostStatus m;
            wire::decode(f.body, m);
            messenger_->postStatus(m.text, answer);
        } else if (f.type == wire::Type::EditContact) {
            wire::EditContact m;
            wire::decode(f.body, m);
            messenger_->editContact(m.jid, m.firstName, m.fullName, answer);
        } else if (f.type == wire::Type::StarMessage) {
            wire::StarMessage m;
            wire::decode(f.body, m);
            messenger_->star(m.msgId, m.on, answer);
        } else if (f.type == wire::Type::ChatAction) {
            wire::ChatAction m;
            wire::decode(f.body, m);
            messenger_->chatAction(m.jid, m.action, m.value, answer);
        } else if (f.type == wire::Type::CreateGroup) {
            wire::CreateGroup m;
            wire::decode(f.body, m);
            messenger_->createGroup(m.subject, m.participants, answer);
        } else {
            wire::GroupAction m;
            wire::decode(f.body, m);
            messenger_->groupAction(m, answer);
        }
        break;
    }
    case wire::Type::StartCall: {
        wire::StartCall m;
        wire::decode(f.body, m);
        calls_->start(m, reply);
        break;
    }
    case wire::Type::AcceptCall:
    case wire::Type::RejectCall:
    case wire::Type::EndCall:
    case wire::Type::SetCallMuted:
    case wire::Type::SetCallVideo:
    case wire::Type::AnswerVideoUpgrade:
    case wire::Type::SetCallOrientation:
        calls_->act(f, reply);
        break;
    default:  // Cancel too: Sup never implemented it
        reply(notImplemented());
        break;
    }
}

void CoreHost::startSelfTest(uint32_t reqId)
{
    selfTestRunning_ = true;
    if (selfTest_.joinable())
        selfTest_.join();  // the previous run, finished: its report is out
    selfTest_ = std::thread([this, reqId] {
        std::string text;
        try {
            text = runSelfTest(config_.caFile);
        } catch (...) {
            text = "self-test crashed\n";
        }
        dispatcher_.post([this, reqId, text] {
            selfTestRunning_ = false;
            wire::SelfTestReport report;
            report.text = text;
            emit(wire::encode(reqId, report));
        });
    });
}

void CoreHost::publishState()
{
    wire::State s = sessionState_;
    if (!storageError_.empty()) s.error = storageError_;
    if (greeted_) emit(wire::encode(0, s));
}

void CoreHost::notifyChanged(int64_t seq, const std::vector<int64_t> &chats)
{
    pendingSeq_ = std::max(pendingSeq_, seq);
    pendingChats_.insert(chats.begin(), chats.end());
    if (!flushArmed_) armFlush();
}

void CoreHost::armFlush()
{
    flushArmed_ = true;
    const uint64_t gen = ++flushGen_;
    dispatcher_.postAfter(std::chrono::milliseconds(background_ ? 5000 : 100), [this, gen] {
        if (gen == flushGen_) flushChanged();
    });
}

void CoreHost::flushChanged()
{
    flushArmed_ = false;
    ++flushGen_;
    wire::Changed c;
    c.seq = pendingSeq_;
    c.chats.assign(pendingChats_.begin(), pendingChats_.end());
    pendingChats_.clear();
    broadcast(wire::encode(0, c));
    if (tiles_) tiles_->refresh();
}

// The UI in the background: Changed at most every 5 s (its reader would wake
// the CPU on every message); back in front, what waited goes out now.
void CoreHost::setBackground(bool on)
{
    if (on == background_) return;
    background_ = on;
    if (!flushArmed_) return;
    if (on) armFlush();  // the waiting one restarts with the longer window, as QTimer::setInterval did
    else flushChanged();
}

void CoreHost::onAlerts(const std::vector<notify::Alert> &alerts)
{
    for (const notify::Alert &a : alerts)
        if (a.clear || notify::shouldShow(a, !background_, activeChat_)) emitNotify(a);
}

void CoreHost::emitNotify(const notify::Alert &a)
{
    wire::Notify n;
    n.jid = a.jid;
    n.title = a.title;
    n.body = a.body;
    n.unread = a.unread;
    n.clear = a.clear;
    // Not broadcast(): Notify is for the host (supd's toasts), not a UI frame,
    // so it does not wait for a Hello. After a reboot supd runs the core with no
    // app until one is opened, and until then every notification was dropped
    // (seen on a Lumia 930). The app ignores a Notify, before Hello too.
    emit(wire::encode(0, n));
}

void CoreHost::onStorageFailed(int code, const std::string &message)
{
    storageError_ = storageErrorText(code);
    if (code != 0 && code != 13) {  // 0: written again; SQLITE_FULL: writes wait for space
        // SupRT: in-process, the core cannot exit and be respawned (Sup's daemon
        // exited and upstart restarted it): the writer is gone, State says so,
        // and the app's next start begins anew.
        SUP_WARN("db") << "writer dead (" << code << message.c_str() << ")";
        if (code == 11 || code == 26) {  // corrupt: kept aside, the next start begins anew
            const std::string db = paths::dbPath();
            moveCorruptAside(db, nowMs());
            // Windows does not rename a file still open (the messenger's and the
            // app's readers): the next start moves it before opening it.
            if (exists(db)) std::ofstream(paths::fsPath(corruptMarker(db)));
        }
    }
    publishState();
}

void CoreHost::broadcastLater(std::string frame)
{
    dispatcher_.post([this, frame = std::move(frame)] { broadcast(frame); });
}

void CoreHost::broadcast(const std::string &frame)
{
    if (greeted_) emit(frame);
}

void CoreHost::emit(const std::string &frame)
{
    fn_(ctx_, reinterpret_cast<const unsigned char *>(frame.data()), static_cast<unsigned>(frame.size()));
}

}  // namespace sup::host
