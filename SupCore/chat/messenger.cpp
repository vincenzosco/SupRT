#include "chat/messenger.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>

#include "chat/files.h"
#include "paths.h"
#include "utils/audio.h"
#include "utils/generics.h"
#include "utils/http.h"
#include "utils/image.h"

#include "binary/jid.h"
#include "binary/node_utils.h"
#include "config.h"
#include "db/db.h"
#include "db/display.h"
#include "db/types.h"
#include "ingest/ingest.h"
#include "log/log.h"
#include "ops/lane.h"
#include "session/policy.h"
#include "socket/make_socket.h"
#include "store/records.h"
#include "store/writer.h"
#include "wire/protocol.h"

#include "common.h"
#include "utils/messages.h"
#include "wa_error.h"

namespace sup::chat {

namespace {
bool writeFile(const std::string &path, const char *data, size_t size);  // below

// SupRT: no QFile/QDir. Paths are UTF-8 (Sup's local() is not needed), and the
// C runtime's narrow calls read a path in the ANSI code page: every file goes
// through paths::fsPath() - std::filesystem, or _wfopen for a FILE.
FILE *openFile(const std::string &path, const wchar_t *mode) { return ::_wfopen(paths::fsPath(path).c_str(), mode); }

bool fileExists(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::exists(paths::fsPath(path), ec);
}

void removeFile(const std::string &path)
{
    std::error_code ec;
    std::filesystem::remove(paths::fsPath(path), ec);
}

// Replaces `to`, as POSIX rename() did (the CRT's rename() refuses to).
bool renameFile(const std::string &from, const std::string &to)
{
    std::error_code ec;
    std::filesystem::rename(paths::fsPath(from), paths::fsPath(to), ec);
    return !ec;
}

std::string makeDir(const std::string &dir)
{
    std::error_code ec;
    std::filesystem::create_directories(paths::fsPath(dir), ec);
    return dir;
}

// The whole file, for baileys: its MediaInput::fromFile opens a narrow path
// (ANSI here), and it reads the file whole anyway.
wa::Bytes readFile(const std::string &path)
{
    FILE *f = openFile(path, L"rb");
    if (!f) throw std::runtime_error("cannot read " + path);
    wa::Bytes out;
    uint8_t buf[64 * 1024];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    const bool failed = std::ferror(f) != 0;
    std::fclose(f);
    if (failed) throw std::runtime_error("cannot read " + path);
    return out;
}

// Names of the files in `dir` that start with `prefix` and end with `suffix`,
// sorted (QDir::entryList with a "prefix*suffix" pattern).
std::vector<std::string> filesLike(const std::string &dir, const std::string &prefix, const std::string &suffix)
{
    std::vector<std::string> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(paths::fsPath(dir), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = paths::utf8(it->path().filename());
        if (name.size() >= prefix.size() + suffix.size() && name.compare(0, prefix.size(), prefix) == 0 &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
            out.push_back(name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// SupRT: the phases and jobs are timed into core.log, to see where a slow line spends its time.
struct Stopwatch {
    std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
    long long ms() const
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    }
};

long long steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Losing the connection mid-send leaves the message in the outbox; anything
// else is a real failure.
// What an upload is remembered by: the file's path, size and time, so an edited file is uploaded anew.
std::string mediaCacheKey(const std::string &path)
{
    std::error_code ec;
    const std::filesystem::path p = paths::fsPath(path);
    const auto size = std::filesystem::file_size(p, ec);
    if (ec) return std::string();
    const auto time = std::filesystem::last_write_time(p, ec);
    if (ec) return std::string();
    return path + "|" + std::to_string(static_cast<unsigned long long>(size)) + "|" +
           std::to_string(static_cast<long long>(
               std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count()));
}

bool connectionError(const wa::WaError &e) { return e.statusCode == 428 || e.statusCode == 408; }

// What we tell WhatsApp a local file is (the receiving phone opens it by this).
std::string mimeFor(const std::string &path, int type)
{
    if (type == int(db::MsgType::Voice)) return "audio/ogg; codecs=opus";  // WhatsApp's own voice notes
    std::string ext = path.substr(path.rfind('.') == std::string::npos ? path.size() : path.rfind('.') + 1);
    for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const std::pair<const char *, const char *> kTypes[] = {
        {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"png", "image/png"},  {"gif", "image/gif"},
        {"mp4", "video/mp4"},  {"3gp", "video/3gpp"},  {"ogg", "audio/ogg"},  {"opus", "audio/ogg"},
        {"mp3", "audio/mpeg"}, {"m4a", "audio/mp4"},   {"aac", "audio/aac"},  {"pdf", "application/pdf"},
        {"webp", "image/webp"},
    };
    for (const auto &[e, mime] : kTypes)
        if (ext == e) return mime;
    return type == int(db::MsgType::Image) ? "image/jpeg" : type == int(db::MsgType::Sticker) ? "image/webp" : "application/octet-stream";
}


// SupRT: LIDs resolved by baileys' mappings, and ours by the creds - the mapping
// store need not hold our own, and our own chat ("Saved messages") got a LID
// twin, its receipts from our other devices nowhere to go (2026-12-09).
ingest::Canon canonOf(wa::socket::CallsSocket *s)
{
    std::string meLid, mePn;
    if (std::optional<wa::auth::Me> me = s->user()) {
        mePn = wa::binary::jidNormalizedUser(me->id);
        if (me->lid) meLid = wa::binary::jidNormalizedUser(*me->lid);
    }
    return ingest::Canon([s, meLid, mePn](const std::string &lid) -> std::optional<std::string> {
        if (!meLid.empty() && lid == meLid) return mePn;
        return s->signalRepository().lidMapping().getPNForLID(lid);
    });
}

} // namespace

Messenger::Messenger(const std::string &dbPath, store::Writer &writer, Lanes lanes, SocketFn socket, Hooks hooks)
    : writer_(writer)
    , lane_(lanes.interactive)
    , bulk_(lanes.bulk)
    , media_(lanes.media)
    , thumbs_(lanes.thumbs)
    , avatars_(lanes.avatars)
    , socket_(std::move(socket))
    , hooks_(std::move(hooks))
    , dbPath_(dbPath)
{
    reader();  // fails here, not in a lane, when sup.db cannot be read
    writer_.post([](store::Txn &t) { store::resetLoading(t); });
    bulk_.post([this] { removeStaleMediaFiles(); });
}

Messenger::~Messenger() = default;

// One read connection per thread (lanes, baileys' worker): WAL readers do not
// block each other, so a lane's long scan never holds up getMessage.
db::Db &Messenger::reader()
{
    std::lock_guard<std::mutex> lk(readersMtx_);
    std::unique_ptr<db::Db> &db = readers_[std::this_thread::get_id()];
    if (!db) db.reset(new db::Db(dbPath_, db::Mode::Reader));
    return *db;
}

void Messenger::configure(wa::auth::Config &cfg)
{
    if (!mediaCache_) mediaCache_ = wa::utils::makeMemoryMediaCache(std::chrono::hours(2));
    cfg.mediaCache = mediaCache_;
    // Retries and poll votes need the original message: from message_raw.
    cfg.getMessage = [this](const wa::WAMessageKey &key) -> std::optional<proto::Message> {
        db::Stmt s = reader().prepare("SELECT r.proto FROM message_raw r JOIN messages m ON m.id = r.msg"
                                    " JOIN chats c ON c.id = m.chat WHERE m.wa_id = ?1 AND c.jid IN (?2, ?3)");
        s.bind(1, key.id).bind(2, wa::binary::jidNormalizedUser(key.remoteJid));
        s.bind(3, key.remoteJidAlt.empty() ? std::string() : wa::binary::jidNormalizedUser(key.remoteJidAlt));
        if (!s.step()) return std::nullopt;
        proto::WebMessageInfo info;
        const std::string_view b = s.blob(0);
        if (!info.ParseFromArray(b.data(), static_cast<int>(b.size())) || !info.has_message()) return std::nullopt;
        return info.message();
    };
}

void Messenger::attach(Socket &sock)
{
    Socket *s = &sock;  // the handlers die with the socket
    backlogDone_ = false;
    settled_ = false;
    attachedAtMs_ = steadyMs();
    openedAtMs_ = 0;
    backlogAtMs_ = 0;
    sock.ev.on<wa::socket::ConnectionUpdate>([this](const wa::socket::ConnectionUpdate &u) {
        if (!u.receivedPendingNotifications.value_or(false)) return;
        backlogAtMs_ = steadyMs();
        backlogDone_ = true;
        trySettle();
    });
    // Consolidated batches (a whole history chunk at once): one writer operation each.
    sock.eventBuffer().process([this, s](const wa::EventBatch &b) {
        if (b.historySet && hooks_.sync)
            hooks_.sync(b.historySet->syncType.value_or(-1), b.historySet->progress ? int(*b.historySet->progress) : -1,
                        false);
        Stopwatch sw;
        ingest::Canon canon = canonOf(s);
        auto batch = std::make_shared<store::Batch>(ingest::batch(b, canon));
        if (batch->empty()) return;
        SUP_LOG("wa") << "ingest:" << batch->chats.size() << "chats" << batch->messages.size() << "messages"
                      << batch->updates.size() << "updates" << batch->notifyChats.size() << "to notify"
                      << "(decoded in" << sw.ms() << "ms)";
        for (const store::ContactRec &c : batch->contacts)
            if (c.avatarChanged) avatars_.post([this, jid = c.jid] { avatarAsked_.erase(jid); });
        auto onAlerts = hooks_.alerts;
        writer_.post([batch, onAlerts](store::Txn &t) {
            Stopwatch stored;
            store::apply(t, *batch);
            if (batch->messages.size() >= 20 || stored.ms() >= 250)
                SUP_NOTE("db") << "stored" << batch->messages.size() << "messages in" << stored.ms() << "ms";
            // Read back inside the same transaction: title, count and text agree
            // with what the batch just wrote.
            if (onAlerts && (!batch->notifyChats.empty() || !batch->readChats.empty())) {
                std::vector<notify::Alert> alerts =
                    notify::collect(t.db(), batch->notifyChats, batch->readChats, nowMs());
                if (!alerts.empty())
                    t.afterCommit([onAlerts, alerts = std::move(alerts)]() mutable { onAlerts(std::move(alerts)); });
            }
        });
    });
    // The server's clock, from the login answer (baileys keeps it private).
    sock.onNode("CB:success", [this](const wa::binary::BinaryNode &n) {
        if (std::optional<int64_t> off = session::serverOffsetMs(n, nowMs())) {
            serverOffsetMs_ = *off;
            SUP_LOG("wa") << "server clock offset" << *off << "ms";
        }
    });
    // SupRT: the recent history complete, or paused (the phone stopped sending).
    if (hooks_.sync) {
        auto onSync = hooks_.sync;
        sock.ev.on<wa::MessagingHistoryStatus>([onSync](const wa::MessagingHistoryStatus &st) {
            if (st.syncType == proto::Message_HistorySyncType_RECENT) onSync(st.syncType, -1, true);
        });
    }
    // SupRT: the recent history's chats are in sup.db once the writer is past them: their names then.
    sock.ev.on<wa::MessagingHistoryStatus>([this](const wa::MessagingHistoryStatus &st) {
        if (st.syncType == proto::Message_HistorySyncType_RECENT)
            writer_.post([this](store::Txn &) { bulk_.post([this] { resolveNames(); }); });
    });
    sock.ev.on<wa::LidMappingUpdate>([this](const wa::LidMappingUpdate &u) {
        const std::string lid = wa::binary::jidNormalizedUser(u.lid);
        const std::string pn = wa::binary::jidNormalizedUser(u.pn);
        writer_.post([lid, pn](store::Txn &t) { store::mergeLid(t, lid, pn); });
    });
    // Favorite stickers set on the phone (app state): kept, fetched.
    sock.ev.on<wa::StickerActionUpdate>([this](const wa::StickerActionUpdate &u) {
        const auto &a = u.action;
        std::string key = u.index.size() > 1 ? u.index[1] : std::string();
        if (key.empty() && a) key = wa::toHex(wa::Bytes(a->fileencsha256().begin(), a->fileencsha256().end()));
        if (key.empty()) return;
        const bool favorite = a && (a->isfavorite() || (!u.index.empty() && u.index[0] == "favoriteSticker"));
        if (!favorite) {
            writer_.post([key](store::Txn &t) { store::removeSticker(t, key); });
            return;
        }
        store::StickerRec r;
        r.key = key;
        r.directPath = a->directpath();
        r.url = a->url();
        r.mediaKey = a->mediakey();
        r.mime = a->mimetype();
        r.width = a->width();
        r.height = a->height();
        r.size = static_cast<int64_t>(a->filelength());
        r.lottie = a->islottie();
        r.ts = nowMs();
        writer_.post([r](store::Txn &t) { store::putSticker(t, r); });
        media_.post([this] { downloadStickers(); });
    });
    if (hooks_.presence) {
        auto onPresence = hooks_.presence;
        sock.ev.on<wa::PresenceUpdate>([s, onPresence](const wa::PresenceUpdate &u) {
            ingest::Canon canon = canonOf(s);
            const std::string jid = canon.jid(u.id);
            for (const auto &[who, p] : u.presences) {
                SUP_LOG("wa") << "presence" << u.id.c_str() << who.c_str() << p.lastKnownPresence.c_str()
                              << (p.lastSeen ? *p.lastSeen : 0) << (p.groupOnlineCount ? *p.groupOnlineCount : -1);
                onPresence(jid, canon.jid(who), p.lastKnownPresence, p.lastSeen.value_or(0), p.groupOnlineCount.value_or(-1));
            }
        });
    }
}

void Messenger::onOpen()
{
    openedAtMs_ = steadyMs();
    online_ = true;
    const bool fg = foreground_;
    lane_.post([this, fg] {
        sentThisConn_.clear();
        if (std::shared_ptr<Socket> sock = socket_()) {
            try {
                sock->sendPresenceUpdate(fg ? "available" : "unavailable");
            } catch (const std::exception &e) {
                SUP_WARN("wa") << "presence:" << e.what();
            }
        }
        resendOutbox();
        watchPresence(watched_);
    });
    // The rest waits for the offline messages (trySettle). Should the server never say
    // they are in, 20 s is long enough to stop waiting.
    if (std::shared_ptr<Socket> sock = socket_())
        sock->schedule(std::chrono::seconds(20), [this] {
            backlogDone_ = true;
            trySettle();
        });
    trySettle();
}

// SupRT: on a slow line the groups' lists, names, avatars and stickers used to start with the
// connection and share the few kB/s with the messages the person came for.
void Messenger::trySettle()
{
    if (!online_ || !backlogDone_ || settled_.exchange(true)) return;
    // Times from the start of the connection: open, the end of the offline backlog (0: the 20 s fallback).
    SUP_NOTE("wa") << "connection settled: open at +" << (openedAtMs_ - attachedAtMs_) << "ms, offline backlog"
                  << (backlogAtMs_ ? "in at +" + std::to_string(backlogAtMs_ - attachedAtMs_) + "ms" : std::string("not told"))
                  << "- the jobs after it start";
    auto timed = [](const char *name, std::function<void()> job) {
        return [name, job] {
            Stopwatch sw;
            job();
            SUP_NOTE("wa") << "job" << name << sw.ms() << "ms";
        };
    };
    bulk_.post(timed("groups", [this] { syncGroups(); }));
    bulk_.post(timed("lids", [this] { resolveLids(); }));
    bulk_.post(timed("names", [this] { resolveNames(); }));
    media_.post(timed("stickers", [this] { downloadStickers(); }));
    avatars_.post(timed("waiting avatars", [this] {
        std::set<std::string> waiting;
        waiting.swap(avatarWaiting_);
        for (const std::string &jid : waiting) fetchAvatar(jid);
    }));
}

TaskNote Messenger::taskNote(const char *name)
{
    try {
        db::Stmt s = reader().prepare("SELECT value FROM meta WHERE key = ?1");
        s.bind(1, std::string("task.") + name);
        if (s.step()) return parseTaskNote(std::string(s.text(0)));
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "task note" << name << e.what();
    }
    return TaskNote();
}

void Messenger::noteTask(const char *name, const std::string &sig)
{
    const std::string key = std::string("task.") + name;
    const std::string value = formatTaskNote({nowMs(), sig});
    writer_.post([key, value](store::Txn &t) {
        t.db().prepare("INSERT OR REPLACE INTO meta (key, value) VALUES (?1, ?2)").bind(1, key).bind(2, value).exec();
    });
}

// Media lane: the favorite stickers not here yet (Lottie ones are not shown).
void Messenger::downloadStickers()
{
    std::shared_ptr<Socket> sock = socket_();
    if (!sock || !online_) return;
    struct Pending {
        std::string key, directPath, url, mediaKey;
    };
    std::vector<Pending> todo;
    {
        db::Stmt s = reader().prepare("SELECT key, COALESCE(direct_path, ''), COALESCE(url, ''), media_key FROM stickers"
                                      " WHERE state = 0 AND lottie = 0 AND media_key IS NOT NULL");
        while (s.step())
            todo.push_back({std::string(s.text(0)), std::string(s.text(1)), std::string(s.text(2)), std::string(s.blob(3))});
    }
    if (todo.empty()) return;
    const std::string dir = makeDir(paths::mediaDir() + "/.stickers");
    const wa::utils::HttpOptions http = sock->httpOptions();
    wa::utils::MediaDownloadOptions opts;
    opts.tlsCaFile = http.tlsCaFile;
    opts.proxy = http.proxy;
    for (const Pending &p : todo) {
        if (stopping_ || !online_) return;
        try {
            wa::utils::DownloadableMessage d;
            d.mediaKey = wa::Bytes(p.mediaKey.begin(), p.mediaKey.end());
            d.directPath = p.directPath;
            d.url = p.url;
            const wa::Bytes webp = wa::utils::downloadContentFromMessage(d, "sticker", opts);
            const std::string path = dir + "/fav-" + safeName(p.key) + ".webp";
            const std::string key = p.key;
            if (!writeFile(path, reinterpret_cast<const char *>(webp.data()), webp.size())) continue;
            writer_.post([key, path](store::Txn &t) { store::setStickerFile(t, key, int(db::MediaState::Done), path); });
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "favorite sticker" << p.key.c_str() << e.what();
            const std::string key = p.key;
            writer_.post([key](store::Txn &t) { store::setStickerFile(t, key, int(db::MediaState::Failed), ""); });
        }
    }
}

void Messenger::stop() { stopping_ = true; }

void Messenger::onClose() { online_ = false; }

void Messenger::onWiped()
{
    writer_.post([](store::Txn &t) { store::wipe(t); });
}

void Messenger::sendText(const std::string &jid, const std::string &text, int64_t quotedMsgId)
{
    if (jid.empty() || text.empty()) return;
    // A reply: the quote shows on the pending bubble at once.
    store::MsgRec quote;
    if (quotedMsgId > 0) {
        db::Stmt q = reader().prepare("SELECT m.wa_id, m.from_me, COALESCE(ct.jid, ''), COALESCE(m.text, ''), m.type, m.flags"
                                      " FROM messages m JOIN chats c ON c.id = m.chat LEFT JOIN contacts ct ON ct.id = m.sender"
                                      " WHERE m.id = ?1 AND c.jid = ?2");
        if (q.bind(1, quotedMsgId).bind(2, jid).step()) {
            quote.quotedId = std::string(q.text(0));
            quote.quotedSender = q.i64(1) ? std::string() : std::string(q.text(2));
            quote.quotedText = display::preview(static_cast<int>(q.i64(4)), std::string(q.text(3)), static_cast<int>(q.i64(5)));
        }
    }
    std::string me;
    if (std::shared_ptr<Socket> sock = socket_())
        if (std::optional<wa::auth::Me> u = sock->user()) me = u->id;
    const std::string id = wa::utils::generateMessageIDV2(me);
    const int64_t ts = nowMs() + serverOffsetMs_;  // the server's clock: sorts with incoming stamps
    writer_.post([jid, id, text, ts, quote](store::Txn &t) { store::insertOutgoing(t, jid, id, text, ts, quote); });
    const std::string quotedWaId = quote.quotedId;
    lane_.post([this, jid, id, text, ts, quotedWaId] { sendNow(jid, id, text, ts, quotedWaId); });
}

void Messenger::sendMedia(const std::string &jid, const std::string &path, int type, const std::string &caption)
{
    using db::MsgType;
    if (jid.empty() || path.empty()) return;
    if (type != int(MsgType::Image) && type != int(MsgType::Video) && type != int(MsgType::Audio) &&
        type != int(MsgType::Voice) && type != int(MsgType::Document) && type != int(MsgType::Sticker))
        return;
    std::string me;
    if (std::shared_ptr<Socket> sock = socket_())
        if (std::optional<wa::auth::Me> u = sock->user()) me = u->id;
    const std::string id = wa::utils::generateMessageIDV2(me);
    const int64_t ts = nowMs() + serverOffsetMs_;
    // The media lane: a photo is decoded once here (size + preview for the
    // bubble and for WhatsApp), then uploaded.
    media_.post([this, jid, path, type, caption, id, ts] {
        std::error_code ec;
        const std::filesystem::path fp = paths::fsPath(path);
        const uintmax_t size = std::filesystem::file_size(fp, ec);
        FILE *probe = ec || !std::filesystem::is_regular_file(fp, ec) ? nullptr : openFile(path, L"rb");
        if (!probe) {
            SUP_WARN("wa") << "cannot send" << path.c_str() << ": not a readable file";
            return;
        }
        std::fclose(probe);
        store::MediaRec rec;
        rec.mime = mimeFor(path, type);
        rec.size = static_cast<int64_t>(size);
        std::optional<wa::utils::ImageThumb> thumb;
        if (type == int(db::MsgType::Image)) {
            try {
                thumb = wa::utils::extractImageThumb(readFile(path));
                rec.width = thumb->width;
                rec.height = thumb->height;
            } catch (const std::exception &e) {
                SUP_WARN("wa") << "cannot read" << path.c_str() << e.what();
                return;
            }
        }
        // SupRT: a voice note recorded here (an Ogg/Opus from sup_voice_encode)
        // shows its length and levels in its bubble before the server echoes it.
        if (type == int(db::MsgType::Voice)) {
            const wa::Bytes ogg = readFile(path);
            if (std::optional<double> seconds = wa::utils::getAudioDuration(ogg)) rec.duration = int64_t(*seconds + 0.5);
            if (std::optional<wa::Bytes> levels = wa::utils::getAudioWaveform(ogg))
                rec.waveform.assign(levels->begin(), levels->end());
        }
        writer_.post([jid, id, type, caption, rec, path, ts](store::Txn &t) {
            store::insertOutgoingMedia(t, jid, id, type, caption, rec, path, ts);
        });
        sendMediaNow(jid, id, type, caption, path, ts, thumb);
    });
}

// Media lane. A failed connection leaves it pending (the outbox uploads it again).
void Messenger::sendMediaNow(const std::string &jid, const std::string &waId, int type, const std::string &caption,
                             const std::string &path, int64_t ts, const std::optional<wa::utils::ImageThumb> &thumb)
{
    std::shared_ptr<Socket> sock = socket_();
    if (!sock || !online_) return;
    {
        std::lock_guard<std::mutex> lk(dlMtx_);
        if (!mediaSending_.insert(waId).second) return;  // queued twice (sendMedia + the outbox)
    }
    // Upload progress as Progress, like downloads (~4 times a second): the row's
    // sup.db id is looked up once it is committed.
    int64_t msgId = 0;
    auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto progress = [&](int64_t done, int64_t total) {
        if (!hooks_.progress) return;
        if (!msgId) {
            db::Stmt q = reader().prepare("SELECT m.id FROM messages m JOIN chats c ON c.id = m.chat"
                                          " WHERE c.jid = ?1 AND m.wa_id = ?2");
            if (q.bind(1, jid).bind(2, waId).step()) msgId = q.i64(0);
        }
        if (msgId) hooks_.progress(msgId, done, total);
    };
    auto fail = [&](int status) {
        {
            std::lock_guard<std::mutex> lk(dlMtx_);
            mediaSending_.erase(waId);
        }
        if (msgId) progress(-1, 0);  // the bar goes; it comes back with the next attempt
        if (status >= 0) writer_.post([jid, waId, status](store::Txn &t) { store::setStatus(t, jid, waId, status); });
    };
    if (!fileExists(path)) {  // deleted since: it cannot go out any more
        SUP_WARN("wa") << "send" << waId.c_str() << ": the file is gone";
        return fail(int(db::MsgStatus::Error));
    }
    try {
        wa::utils::MediaMessageInput in;
        Stopwatch sw;
        wa::Bytes bytes = readFile(path);  // SupRT: see readFile()
        const size_t sentBytes = bytes.size();
        in.media = wa::utils::MediaInput::fromBytes(std::move(bytes));
        in.cacheKey = mediaCacheKey(path);
        in.caption = caption;
        in.mimetype = mimeFor(path, type);
        if (thumb) {
            in.jpegThumbnail = thumb->jpeg;
            in.width = static_cast<uint32_t>(thumb->width);
            in.height = static_cast<uint32_t>(thumb->height);
        }
        wa::utils::AnyMessageContent content;
        if (type == int(db::MsgType::Image)) content.image = in;
        else if (type == int(db::MsgType::Video)) content.video = in;
        else if (type == int(db::MsgType::Audio) || type == int(db::MsgType::Voice)) {
            in.ptt = type == int(db::MsgType::Voice);  // baileys adds the seconds and the waveform
            content.audio = in;
        }
        else if (type == int(db::MsgType::Sticker)) content.sticker = in;
        else {
            in.fileName = paths::utf8(paths::fsPath(path).filename());
            content.document = in;
        }
        wa::socket::SendMessageOptions opts;
        opts.messageId = waId;
        opts.timestampSec = ts / 1000;
        // SupRT: a photo or a video sent to status@broadcast is our status.
        if (jid == "status@broadcast") opts.statusJidList = statusAudience(*sock);
        opts.onUploadProgress = [&](uint64_t sent, uint64_t total) {
            if (stopping_) throw std::runtime_error("daemon stopping");
            const auto now = std::chrono::steady_clock::now();
            if (sent < total && now - last < std::chrono::milliseconds(250)) return;
            last = now;
            progress(static_cast<int64_t>(sent), static_cast<int64_t>(total));
        };
        sock->sendMessage(jid, content, opts);  // its echo and the server ack raise the status
        const long long took = sw.ms();
        SUP_NOTE("wa") << "sent media" << waId.c_str() << sentBytes << "bytes in" << took << "ms ("
                      << (took ? static_cast<long long>(sentBytes) / took : 0) << "kB/s, the file read and encrypted too)";
    } catch (const wa::WaError &e) {
        SUP_WARN("wa") << "media send failed:" << e.statusCode << e.what();
        return fail(connectionError(e) ? -1 : int(db::MsgStatus::Error));
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "media send failed:" << e.what();
        return fail(int(db::MsgStatus::Error));
    }
}

void Messenger::sendNow(const std::string &jid, const std::string &waId, const std::string &text, int64_t ts,
                        const std::string &quotedWaId)
{
    std::shared_ptr<Socket> sock = socket_();
    if (!sock || !online_) return;  // stays pending: the outbox goes out on the next open
    sentThisConn_.insert(waId);
    try {
        wa::utils::AnyMessageContent content;
        content.text = text;
        wa::socket::SendMessageOptions opts;
        opts.messageId = waId;
        opts.timestampSec = ts / 1000;
        if (!quotedWaId.empty()) {  // the quoted message as stored: baileys builds the quote from it
            db::Stmt q = reader().prepare("SELECT r.proto FROM messages m JOIN chats c ON c.id = m.chat"
                                          " JOIN message_raw r ON r.msg = m.id WHERE c.jid = ?1 AND m.wa_id = ?2");
            if (q.bind(1, jid).bind(2, quotedWaId).step()) {
                proto::WebMessageInfo info;
                const std::string_view raw = q.blob(0);
                if (info.ParseFromArray(raw.data(), static_cast<int>(raw.size())))
                    opts.quoted = wa::WAMessage::fromProto(std::move(info));
            }
        }
        Stopwatch sw;
        sock->sendMessage(jid, content, opts);  // its echo and the server ack raise the status
        SUP_NOTE("wa") << "sent text" << waId.c_str() << text.size() << "chars in" << sw.ms() << "ms";
    } catch (const wa::WaError &e) {
        SUP_WARN("wa") << "send failed:" << e.statusCode << e.what();
        if (connectionError(e)) {
            sentThisConn_.erase(waId);
            return;
        }
        writer_.post([jid, waId](store::Txn &t) { store::setStatus(t, jid, waId, int(db::MsgStatus::Error)); });
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "send failed:" << e.what();
        writer_.post([jid, waId](store::Txn &t) { store::setStatus(t, jid, waId, int(db::MsgStatus::Error)); });
    }
}

void Messenger::resendOutbox()
{
    struct Row {
        std::string jid, waId, text, quoted;
        int64_t ts;
    };
    std::vector<Row> rows;
    {
        db::Stmt s = reader().prepare("SELECT c.jid, m.wa_id, m.text, m.ts, COALESCE(m.quoted_wa_id, '') FROM messages m"
                                    " JOIN chats c ON c.id = m.chat"
                                    " WHERE m.from_me = 1 AND m.status = 1 AND m.type = 0 ORDER BY m.ts LIMIT 200");
        while (s.step())
            rows.push_back({std::string(s.text(0)), std::string(s.text(1)), std::string(s.text(2)), std::string(s.text(4)),
                            s.i64(3)});
    }
    for (const Row &r : rows)
        if (!sentThisConn_.count(r.waId)) sendNow(r.jid, r.waId, r.text, r.ts, r.quoted);

    // Pending files: uploaded again from where they were picked.
    struct MediaRow {
        std::string jid, waId, caption, path;
        int type;
        int64_t ts;
    };
    std::vector<MediaRow> media;
    {
        db::Stmt s = reader().prepare(
            "SELECT c.jid, m.wa_id, m.text, md.path, m.type, m.ts FROM messages m JOIN chats c ON c.id = m.chat"
            " JOIN media md ON md.msg = m.id WHERE m.from_me = 1 AND m.status = 1 AND m.type IN (1, 2, 3, 4, 5)"
            " AND md.path IS NOT NULL ORDER BY m.ts LIMIT 50");
        while (s.step())
            media.push_back({std::string(s.text(0)), std::string(s.text(1)), std::string(s.text(2)),
                             std::string(s.text(3)), static_cast<int>(s.i64(4)), s.i64(5)});
    }
    for (const MediaRow &r : media)
        media_.post([this, r] { sendMediaNow(r.jid, r.waId, r.type, r.caption, r.path, r.ts, std::nullopt); });
}

void Messenger::markRead(const std::string &jid)
{
    writer_.post([jid](store::Txn &t) { store::clearUnread(t, jid); });
    lane_.post([this, jid] {
        // Receipts go out with the keys the messages arrived with (LID or phone
        // number addressing as the sender used it), from message_raw.
        std::vector<wa::WAMessageKey> keys;
        int64_t upTo = 0;
        {
            db::Stmt s = reader().prepare(
                "SELECT r.proto, m.ts FROM messages m JOIN chats c ON c.id = m.chat JOIN message_raw r ON r.msg = m.id"
                " WHERE c.jid = ?1 AND m.from_me = 0 AND m.ts > c.read_ts ORDER BY m.ts DESC LIMIT 100");
            s.bind(1, jid);
            while (s.step()) {
                proto::WebMessageInfo info;
                const std::string_view b = s.blob(0);
                if (!info.ParseFromArray(b.data(), static_cast<int>(b.size()))) continue;
                keys.push_back(wa::WAMessageKey::fromProto(info.key()));
                upTo = std::max(upTo, s.i64(1));
            }
        }
        if (keys.empty()) return;
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return;  // read_ts stays: sent with the next MarkRead
        try {
            sock->readMessages(keys);
            writer_.post([jid, upTo](store::Txn &t) { store::setReadUpTo(t, jid, upTo); });
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "read receipts:" << e.what();
        }
    });
}

void Messenger::fetchHistory(const std::string &jid)
{
    lane_.post([this, jid] {
        // The phone answers with a history chunk (ON_DEMAND), ingested like any
        // other; it needs the oldest message's key as WhatsApp addressed it.
        wa::WAMessageKey key;
        int64_t ts = 0;
        {
            db::Stmt s = reader().prepare(
                "SELECT r.proto, m.ts FROM messages m JOIN chats c ON c.id = m.chat JOIN message_raw r ON r.msg = m.id"
                " WHERE c.jid = ?1 ORDER BY m.ts, m.id LIMIT 1");
            s.bind(1, jid);
            if (!s.step()) return;  // nothing stored: nothing to page back from
            proto::WebMessageInfo info;
            const std::string_view b = s.blob(0);
            if (!info.ParseFromArray(b.data(), static_cast<int>(b.size()))) return;
            key = wa::WAMessageKey::fromProto(info.key());
            ts = s.i64(1);
        }
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return;
        try {
            sock->fetchMessageHistory(50, key, ts);
            SUP_LOG("wa") << "asked the phone for history before" << ts << "in" << jid.c_str();
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "history request:" << e.what();
        }
    });
}

namespace {
// Written whole or not at all: a half file would pass for a download.
bool writeFile(const std::string &path, const char *data, size_t size)
{
    const std::string tmp = path + ".part";
    FILE *f = openFile(tmp, L"wb");
    if (!f) return false;
    const bool ok = std::fwrite(data, 1, size, f) == size;
    if (std::fclose(f) != 0 || !ok || !renameFile(tmp, path)) {
        removeFile(tmp);
        return false;
    }
    return true;
}

// The JPEG preview WhatsApp embeds in a media message, if any.
// The photo's link has expired (oe= in its directPath or url).
bool expired(const proto::WebMessageInfo &info)
{
    if (!info.has_message() || !info.message().has_imagemessage()) return false;
    const auto &img = info.message().imagemessage();
    std::optional<int64_t> oe = mediaLinkExpiry(img.directpath());
    if (!oe) oe = mediaLinkExpiry(img.url());
    return oe && *oe < static_cast<int64_t>(std::time(nullptr));
}

std::string embeddedThumb(const proto::WebMessageInfo &info)
{
    const proto::Message *c = info.has_message() ? wa::utils::normalizeMessageContent(&info.message()) : nullptr;
    if (!c) return std::string();
    if (c->has_imagemessage()) return c->imagemessage().jpegthumbnail();
    if (c->has_videomessage()) return c->videomessage().jpegthumbnail();
    if (c->has_ptvmessage()) return c->ptvmessage().jpegthumbnail();
    if (c->has_documentmessage()) return c->documentmessage().jpegthumbnail();
    return std::string();
}

bool parse(proto::WebMessageInfo &info, std::string_view b)
{
    return info.ParseFromArray(b.data(), static_cast<int>(b.size()));
}
} // namespace

void Messenger::react(int64_t msgId, const std::string &emoji)
{
    lane_.post([this, msgId, emoji] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) {
            SUP_LOG("wa") << "reaction not sent: offline";
            return;
        }
        proto::WebMessageInfo info;
        std::string chat, waId;
        {
            db::Stmt s = reader().prepare("SELECT r.proto, c.jid, m.wa_id FROM messages m JOIN message_raw r ON r.msg = m.id"
                                          " JOIN chats c ON c.id = m.chat WHERE m.id = ?1");
            s.bind(1, msgId);
            if (!s.step() || !parse(info, s.blob(0))) return;  // no key yet (our own, before its echo)
            chat = std::string(s.text(1));
            waId = std::string(s.text(2));
        }
        try {
            proto::Message_ReactionMessage r;
            *r.mutable_key() = info.key();
            r.set_text(emoji);
            r.set_sendertimestampms(nowMs() + serverOffsetMs_);
            wa::utils::AnyMessageContent content;
            content.react = r;
            sock->sendMessage(info.key().remotejid(), content);
            // Ours at once (the echo says the same later).
            const int64_t ts = r.sendertimestampms();
            writer_.post([chat, waId, emoji, ts](store::Txn &t) {
                store::Batch b;
                b.reactions.push_back({chat, waId, std::string(), emoji, ts});
                store::apply(t, b);
            });
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "reaction failed:" << e.what();
        }
    });
}

namespace {
// A stored message as WhatsApp names it: the key from its raw proto, else
// (ours, sent before its echo came) made from what we stored.
struct Target {
    std::string chat, waId;  // canonical chat (store ops) and id
    wa::WAMessageKey key;
    bool fromMe = false;
    int64_t ts = 0;          // ms
};

std::optional<Target> targetOf(db::Db &db, int64_t msgId)
{
    db::Stmt s = db.prepare("SELECT c.jid, m.wa_id, m.from_me, m.ts, r.proto FROM messages m JOIN chats c ON c.id = m.chat"
                            " LEFT JOIN message_raw r ON r.msg = m.id WHERE m.id = ?1");
    s.bind(1, msgId);
    if (!s.step()) return std::nullopt;
    Target t;
    t.chat = std::string(s.text(0));
    t.waId = std::string(s.text(1));
    t.fromMe = s.i64(2) != 0;
    t.ts = s.i64(3);
    proto::WebMessageInfo info;
    const std::string_view raw = s.blob(4);
    if (!raw.empty() && info.ParseFromArray(raw.data(), static_cast<int>(raw.size()))) {
        t.key = wa::WAMessageKey::fromProto(info.key());
    } else {
        t.key.remoteJid = t.chat;
        t.key.fromMe = t.fromMe;
        t.key.id = t.waId;
    }
    return t;
}

// The chat's newest message as app state's message ranges name it
// (archive, read marks, clear, delete); none for a chat without messages.
std::vector<wa::utils::LastMessage> lastOf(db::Db &db, const std::string &jid)
{
    db::Stmt s = db.prepare("SELECT m.id FROM messages m JOIN chats c ON c.id = m.chat WHERE c.jid = ?1"
                            " ORDER BY m.ts DESC, m.id DESC LIMIT 1");
    s.bind(1, jid);
    std::vector<wa::utils::LastMessage> out;
    if (!s.step()) return out;
    if (std::optional<Target> t = targetOf(db, s.i64(0))) {
        wa::utils::LastMessage last;
        last.key = t->key;
        last.messageTimestamp = t->ts / 1000;
        out.push_back(last);
    }
    return out;
}
} // namespace

void Messenger::editMessage(int64_t msgId, const std::string &text)
{
    if (text.empty()) return;
    lane_.post([this, msgId, text] {
        std::shared_ptr<Socket> sock = socket_();
        std::optional<Target> t = targetOf(reader(), msgId);
        if (!sock || !online_ || !t || !t->fromMe) {
            SUP_LOG("wa") << "edit not sent:" << (t ? "offline" : "no such message");
            return;
        }
        try {
            wa::utils::AnyMessageContent content;
            content.text = text;
            content.edit = t->key;
            sock->sendMessage(t->key.remoteJid, content);
            // Ours at once (WhatsApp's echo says the same later).
            store::MsgUpdate u;
            u.chat = t->chat;
            u.waId = t->waId;
            u.editedText = text;
            writer_.post([u](store::Txn &txn) {
                store::Batch b;
                b.updates.push_back(u);
                store::apply(txn, b);
            });
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "edit failed:" << e.what();
        }
    });
}

void Messenger::deleteMessage(int64_t msgId, bool forEveryone)
{
    lane_.post([this, msgId, forEveryone] {
        std::optional<Target> t = targetOf(reader(), msgId);
        if (!t || (forEveryone && !t->fromMe)) return;
        std::shared_ptr<Socket> sock = socket_();
        store::MsgUpdate u;
        u.chat = t->chat;
        u.waId = t->waId;
        if (forEveryone) {
            if (!sock || !online_) {
                SUP_LOG("wa") << "delete not sent: offline";
                return;  // nothing changes: it would come back on the other devices
            }
            try {
                wa::utils::AnyMessageContent content;
                content.deleteKey = t->key;
                sock->sendMessage(t->key.remoteJid, content);
                u.revoked = true;
            } catch (const std::exception &e) {
                SUP_WARN("wa") << "delete failed:" << e.what();
                return;
            }
        } else {
            // Gone here at once; our other devices follow through app state
            // when it can be sent (it is not queued).
            u.hidden = true;
            if (sock && online_) {
                try {
                    wa::utils::ChatModification mod;
                    wa::utils::ChatModification::DeleteForMe d;
                    d.key = t->key;
                    d.timestamp = t->ts / 1000;
                    d.deleteMedia = true;
                    mod.deleteForMe = d;
                    sock->chatModify(mod, t->key.remoteJid);
                } catch (const std::exception &e) {
                    SUP_WARN("wa") << "delete for me not synced:" << e.what();
                }
            }
        }
        writer_.post([u](store::Txn &txn) {
            store::Batch b;
            b.updates.push_back(u);
            store::apply(txn, b);
        });
    });
}

void Messenger::downloadMedia(int64_t msgId)
{
    {
        std::lock_guard<std::mutex> lk(dlMtx_);
        cancelled_.erase(msgId);  // asked for again: an earlier cancel is over
    }
    // Feedback at once: the bubble shows "downloading" even while the lane is
    // busy with an earlier download.
    writer_.post([msgId](store::Txn &t) { store::setMediaState(t, msgId, int(db::MediaState::Loading), ""); });
    media_.post([this, msgId] {
        // Two media workers: the same message is never fetched twice at once
        // (two taps would write the same .part).
        {
            std::lock_guard<std::mutex> lk(dlMtx_);
            if (cancelled_.count(msgId)) return;  // cancelled while it waited: CancelDownload set the state
            if (!inFlight_.insert(msgId).second) return;
        }
        struct Done {
            Messenger *m;
            int64_t id;
            ~Done()
            {
                std::lock_guard<std::mutex> lk(m->dlMtx_);
                m->inFlight_.erase(id);
            }
        } done_{this, msgId};
        proto::WebMessageInfo info;
        int type = 0;
        int64_t total = 0;
        std::string waId, text, mime, path;
        {
            db::Stmt s = reader().prepare(
                "SELECT r.proto, m.type, m.wa_id, m.text, COALESCE(md.mime, ''), COALESCE(md.path, ''),"
                " COALESCE(md.size, 0) FROM messages m JOIN message_raw r ON r.msg = m.id"
                " LEFT JOIN media md ON md.msg = m.id WHERE m.id = ?1");
            s.bind(1, msgId);
            if (!s.step() || !parse(info, s.blob(0))) return;
            type = static_cast<int>(s.i64(1));
            waId = std::string(s.text(2));
            text = std::string(s.text(3));
            mime = std::string(s.text(4));
            path = std::string(s.text(5));
            total = s.i64(6);
        }
        // Asked twice (taps, or a queued repeat): the file is already here.
        bool already;
        {
            std::lock_guard<std::mutex> lk(dlMtx_);
            already = downloaded_.count(msgId) != 0;
        }
        if (already || (!path.empty() && fileExists(path))) {
            writer_.post([msgId, path](store::Txn &t) { store::setMediaState(t, msgId, int(db::MediaState::Done), path); });
            return;
        }
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) {
            writer_.post([msgId](store::Txn &t) { store::setMediaState(t, msgId, int(db::MediaState::Failed), ""); });
            return;
        }
        const std::string dir = makeDir(paths::mediaDir() + "/" + mediaSubdir(type));
        path = dir + "/" + mediaFileName(type, waId, text, mime.empty() ? std::string("application/octet-stream") : mime);
        const std::string tmp = path + ".part";
        FILE *f = openFile(tmp, L"wb");
        try {
            if (!f) throw std::runtime_error("cannot write " + tmp);
            // Streamed to the file (no whole video in memory), progress ~4 times a second.
            int64_t done = 0;
            auto last = std::chrono::steady_clock::now();
            // Progress counts bytes off the network: the file lags up to 64 KiB behind
            // (baileys holds the start back until the response is known good).
            wa::utils::MediaDownloadOptions opts;
            opts.onReceived = [&](uint64_t received) {
                if (stopping_) throw std::runtime_error("daemon stopping");  // don't hold up the exit
                {
                    std::lock_guard<std::mutex> lk(dlMtx_);
                    if (cancelled_.count(msgId)) throw std::runtime_error("cancelled");
                }
                const auto now = std::chrono::steady_clock::now();
                if (hooks_.progress && now - last >= std::chrono::milliseconds(250)) {
                    last = now;
                    hooks_.progress(msgId, static_cast<int64_t>(received), total);
                }
            };
            Stopwatch sw;
            sock->downloadMediaMessage(wa::WAMessage::fromProto(info), [&](const uint8_t *data, size_t len) {
                if (std::fwrite(data, 1, len, f) != len) throw std::runtime_error("cannot write " + tmp);
                done += static_cast<int64_t>(len);
            }, opts);
            const bool closed = std::fclose(f) == 0;
            f = nullptr;
            if (!closed || !renameFile(tmp, path)) throw std::runtime_error("cannot write " + path);
            {
                std::lock_guard<std::mutex> lk(dlMtx_);
                downloaded_.insert(msgId);
            }
            SUP_NOTE("wa") << "downloaded" << msgId << done << "bytes in" << sw.ms() << "ms ("
                          << (sw.ms() ? done / sw.ms() : 0) << "kB/s)";
            writer_.post([msgId, path](store::Txn &t) { store::setMediaState(t, msgId, int(db::MediaState::Done), path); });
        } catch (const std::exception &e) {
            if (f) std::fclose(f);
            removeFile(tmp);
            bool cancelled;
            {
                std::lock_guard<std::mutex> lk(dlMtx_);
                cancelled = cancelled_.count(msgId) != 0;
            }
            if (cancelled) {
                SUP_LOG("wa") << "download" << msgId << "cancelled";
                return;  // CancelDownload set Cancelled: not Failed over it
            }
            SUP_WARN("wa") << "download" << msgId << "failed:" << e.what();
            writer_.post([msgId](store::Txn &t) { store::setMediaState(t, msgId, int(db::MediaState::Failed), ""); });
        }
    });
}

// SupRT (protocol 23): the download gives up at its next chunk - or never
// starts, if it still waits for the lane - and the message is Cancelled, which
// thumbnail() does not fetch again by itself. Only a download under way
// changes state (store::cancelMedia): one done meanwhile keeps its file.
void Messenger::cancelDownload(int64_t msgId)
{
    {
        std::lock_guard<std::mutex> lk(dlMtx_);
        cancelled_.insert(msgId);
    }
    writer_.post([msgId](store::Txn &t) { store::cancelMedia(t, msgId); });
}

void Messenger::thumbnail(int64_t msgId)
{
    thumbs_.post([this, msgId] {
        proto::WebMessageInfo info;
        int type = 0;
        int state = 0;
        {
            db::Stmt s = reader().prepare("SELECT r.proto, m.type, COALESCE(md.state, 0) FROM messages m"
                                        " JOIN message_raw r ON r.msg = m.id LEFT JOIN media md ON md.msg = m.id"
                                        " WHERE m.id = ?1");
            s.bind(1, msgId);
            if (!s.step() || !parse(info, s.blob(0))) {
                if (hooks_.thumb) hooks_.thumb(msgId, std::string());
                return;
            }
            type = static_cast<int>(s.i64(1));
            state = static_cast<int>(s.i64(2));
        }
        std::string jpeg = embeddedThumb(info);
        // No preview embedded: a preview would cost the whole photo anyway, so
        // download the photo itself (kept, as a tap would) — the bubble shows
        // it once done. Only never-tried photos: after a failure (an expired
        // link the phone does not re-upload: a 60 s wait each) only a tap
        // retries, not every opening of the chat.
        // Nor photos whose link expired: the phone would be asked to upload
        // again, and history photos mostly never are (2026-09-30: 91 of 103).
        if (jpeg.empty() && type == int(db::MsgType::Image) && state == int(db::MediaState::None) && !expired(info))
            downloadMedia(msgId);
        if (hooks_.thumb) hooks_.thumb(msgId, std::move(jpeg));
    });
}

void Messenger::fetchAvatar(const std::string &jid)
{
    avatars_.post([this, jid] {
        if (!avatarAsked_.insert(jid).second) return;
        {
            db::Stmt s = reader().prepare("SELECT avatar_id FROM contacts WHERE jid = ?1 AND avatar_id IS NOT NULL");
            s.bind(1, jid);
            if (s.step()) return;  // known (a picture, or "none")
        }
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) {
            // The UI asks as soon as it lists a chat, usually before the session
            // is up: keep it for onOpen instead of losing it for the session.
            avatarAsked_.erase(jid);
            avatarWaiting_.insert(jid);
            return;
        }
        std::optional<std::string> url;
        Stopwatch queryTime;
        try {
            // Short: an unanswered query (WhatsApp's own account timed out after
            // the default 60 s on the device) must not hold up every other avatar.
            url = sock->profilePictureUrl(jid, "preview", std::chrono::milliseconds(10000));
        } catch (const wa::WaError &e) {
            if (e.statusCode == 408 || e.statusCode == 428) {
                avatarAsked_.erase(jid);  // no answer: ask again later
                return;
            }
            SUP_LOG("wa") << "no picture for" << jid.c_str() << e.what();  // hidden or none: stored as none
        } catch (const std::exception &e) {
            SUP_LOG("wa") << "no picture for" << jid.c_str() << e.what();
        }
        if (!url) {
            writer_.post([jid](store::Txn &t) { store::setAvatar(t, jid, "none", ""); });
            return;
        }
        const long long queried = queryTime.ms();
        Stopwatch downloadTime;
        const wa::utils::HttpResult r = wa::utils::httpRequest("GET", *url, std::string(), sock->httpOptions());
        if (r.status != 200 || r.body.empty()) {
            SUP_WARN("wa") << "avatar download" << r.status << r.error.c_str();
            avatarAsked_.erase(jid);  // try again later
            return;
        }
        SUP_LOG("wa") << "avatar" << jid.c_str() << "asked in" << queried << "ms, downloaded" << r.body.size() << "bytes in"
                      << downloadTime.ms() << "ms";
        // 64x64, the size the list draws: the UI decodes a tiny file and never scales.
        std::string jpeg = r.body;
        try {
            const wa::Bytes small = wa::utils::generateProfilePicture(wa::Bytes(r.body.begin(), r.body.end()), 64, 64);
            jpeg.assign(small.begin(), small.end());
        } catch (const std::exception &) {
        }
        // A new name per picture: QML caches images by URL, so a changed picture
        // under the old name would never show. Older pictures of the jid go.
        const std::string dir = paths::avatarDir();
        const std::string base = safeName(jid);
        std::vector<std::string> old = filesLike(dir, base + "-", ".jpg");
        if (fileExists(dir + "/" + base + ".jpg")) old.push_back(base + ".jpg");
        const std::string path = dir + "/" + base + "-" + std::to_string(nowMs()) + ".jpg";
        if (!writeFile(path, jpeg.data(), jpeg.size())) return;
        for (const std::string &name : old) removeFile(dir + "/" + name);
        writer_.post([jid, path](store::Txn &t) { store::setAvatar(t, jid, "set", path); });
    });
}

void Messenger::fetchLargeAvatar(const std::string &jid, const std::string &path, std::function<void()> done)
{
    avatars_.post([this, jid, path, done = std::move(done)] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_ || largeAsked_.count(path)) return;
        largeAsked_.insert(path);
        std::optional<std::string> url;
        try {
            url = sock->profilePictureUrl(jid, "image", std::chrono::milliseconds(10000));
        } catch (const std::exception &e) {
            SUP_LOG("wa") << "no large picture for" << jid.c_str() << e.what();
        }
        if (!url) return;
        const wa::utils::HttpResult r = wa::utils::httpRequest("GET", *url, std::string(), sock->httpOptions());
        if (r.status != 200 || r.body.empty()) {
            largeAsked_.erase(path);  // try again later
            return;
        }
        try {
            // The tile's 156 px at scale 240, a little over. Named after the 64x64
            // file: a new picture of the jid is a new name, and fetchAvatar's
            // clean-up takes the old one with it.
            const wa::Bytes large = wa::utils::generateProfilePicture(wa::Bytes(r.body.begin(), r.body.end()), 192, 192);
            if (writeFile(path, reinterpret_cast<const char *>(large.data()), large.size()) && done) done();
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "large picture" << jid.c_str() << e.what();
        }
    });
}

void Messenger::fetchProfile(const std::string &jid)
{
    if (!hooks_.profile) return;
    // What is kept, at once - here, not on the avatars lane (SupRT): there it
    // waited for the picture fetch under way (a 10 s query) and for every one
    // posted after it (the lane is Lifo), and the profile page stood empty for
    // that long (the phone, 2026-12-09). Only files and the creds are read.
    const std::string dir = makeDir(paths::avatarDir() + "/full");
    const std::vector<std::string> kept = filesLike(dir, safeName(jid) + "-", ".jpg");
    std::string keptPhoto = kept.empty() ? std::string() : dir + "/" + kept.back();
    std::string name;  // ours: the name we show others too
    if (std::shared_ptr<Socket> sock = socket_())
        if (std::optional<wa::auth::Me> me = sock->user())
            if (wa::binary::jidNormalizedUser(me->id) == wa::binary::jidNormalizedUser(jid)) {
                std::lock_guard<std::mutex> lock(ownNameMutex_);
                name = !ownName_.empty() ? ownName_ : me->name.value_or(std::string());
            }
    hooks_.profile(jid, keptPhoto, std::string(), 0, name);

    avatars_.post([this, jid, dir, kept, keptPhoto, name] {
        std::string photo = keptPhoto;
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return;
        std::string about;
        int64_t since = 0;
        try {
            if (wa::binary::isJidGroup(jid)) {
                const wa::GroupMetadata g = sock->groupMetadata(jid);
                about = g.desc.value_or(std::string());
                since = g.creation.value_or(0);
            } else {
                const std::vector<wa::socket::USyncResultItem> r = sock->fetchStatus({jid});
                if (!r.empty() && r[0].status && r[0].status->status) {
                    about = *r[0].status->status;
                    since = r[0].status->setAt;
                }
            }
        } catch (const std::exception &e) {
            SUP_LOG("wa") << "no about for" << jid.c_str() << e.what();
        }
        bool gone = false;  // WhatsApp says there is none (or it is hidden from us)
        try {
            if (std::optional<std::string> url = sock->profilePictureUrl(jid, "image", std::chrono::milliseconds(10000))) {
                const wa::utils::HttpResult r = wa::utils::httpRequest("GET", *url, std::string(), sock->httpOptions());
                // A new name per picture (QML caches images by URL); the older ones go.
                const std::string path = dir + "/" + safeName(jid) + "-" + std::to_string(nowMs()) + ".jpg";
                if (r.status == 200 && !r.body.empty() && writeFile(path, r.body.data(), r.body.size())) {
                    for (const std::string &name : kept) removeFile(dir + "/" + name);
                    photo = path;
                }
            } else {
                gone = true;
            }
        } catch (const wa::WaError &e) {
            gone = e.statusCode != 408 && e.statusCode != 428;  // no answer: keep what we have
            SUP_LOG("wa") << "no full picture for" << jid.c_str() << e.what();
        } catch (const std::exception &e) {
            SUP_LOG("wa") << "no full picture for" << jid.c_str() << e.what();
        }
        if (gone && !photo.empty()) {
            for (const std::string &name : kept) removeFile(dir + "/" + name);
            photo.clear();
        }
        // Set to "nothing" with blanks: none, so the UI leaves it out.
        about = display::visibleText(about);
        hooks_.profile(jid, photo, about, since, name);
    });
}

// No about: an empty <status> WhatsApp refuses (not-acceptable, the device,
// 2026-10-09); a <status/> without content first, else the Hangul filler
// U+3164, which WhatsApp shows as an empty about (and Sup as none:
// display::visibleText).
void Messenger::removeAbout(Socket &sock)
{
    try {
        sock.query(wa::binary::node("iq", {{"to", "s.whatsapp.net"}, {"type", "set"}, {"xmlns", "status"}},
                                    std::vector<wa::binary::BinaryNode>{wa::binary::node("status")}));
        SUP_LOG("wa") << "about removed";
    } catch (const std::exception &e) {
        SUP_LOG("wa") << "about not removed (" << e.what() << "): set blank";
        sock.updateProfileStatus("\xe3\x85\xa4");
    }
}

void Messenger::updateProfile(int field, const std::string &value)
{
    avatars_.post([this, field, value] {
        std::shared_ptr<Socket> sock = socket_();
        std::optional<wa::auth::Me> me = sock ? sock->user() : std::nullopt;
        if (!me) return;
        const std::string jid = wa::binary::jidNormalizedUser(me->id);
        if (online_) {
            try {
                switch (field) {
                case wire::UpdateProfile::Name:
                    sock->updateProfileName(value);
                    {
                        std::lock_guard<std::mutex> lock(ownNameMutex_);
                        ownName_ = value;
                    }
                    break;
                case wire::UpdateProfile::About:
                    if (value.empty())
                        removeAbout(*sock);
                    else
                        sock->updateProfileStatus(value);
                    break;
                case wire::UpdateProfile::Photo:
                    sock->updateProfilePicture(jid, wa::utils::MediaInput::fromBytes(readFile(value)));  // SupRT: see readFile()
                    break;
                case wire::UpdateProfile::RemovePhoto: sock->removeProfilePicture(jid); break;
                }
                SUP_LOG("wa") << "profile updated:" << field;
            } catch (const std::exception &e) {
                SUP_WARN("wa") << "profile update" << field << "failed:" << e.what();
            }
        }
        fetchProfile(jid);  // as it is now (failed or offline: as it was)
    });
}

// Interrupted downloads (.part: the daemon died mid-file).
void Messenger::removeStaleMediaFiles()
{
    namespace fs = std::filesystem;
    // Not one being written right now (a tap right after start, on the other media worker).
    const fs::file_time_type before = fs::file_time_type::clock::now() - std::chrono::seconds(60);
    std::vector<fs::path> stale;  // removed after the walk: not under the iterator
    std::error_code ec;
    for (fs::recursive_directory_iterator it(paths::fsPath(paths::mediaDir()), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (it->path().extension() == L".part" && it->is_regular_file(fec) && it->last_write_time(fec) < before && !fec)
            stale.push_back(it->path());
    }
    for (const fs::path &f : stale) fs::remove(f, ec);
}

// Contacts stored under a LID (group authors from history) whose number the
// LID store knows now: they become the number's contact (mergeLid).
void Messenger::resolveLids()
{
    std::shared_ptr<Socket> sock = socket_();
    if (!sock) return;
    ingest::Canon canon = canonOf(sock.get());
    auto pairs = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
    std::vector<std::string> unknown;
    auto resolve = [&](std::vector<std::string> &lids) {
        std::vector<std::string> left;
        for (const std::string &lid : lids) {
            const std::string pn = canon.jid(lid);
            if (pn != lid) pairs->emplace_back(lid, pn);
            else left.push_back(lid);
        }
        lids.swap(left);
    };
    try {
        // SupRT: LID chats too, not only contacts - a chat came by a LID alone
        // (history, a receipt) and stood beside the number's (2026-12-09).
        db::Stmt s = reader().prepare("SELECT jid FROM contacts WHERE jid LIKE '%@lid'"
                                      " UNION SELECT jid FROM chats WHERE jid LIKE '%@lid'");
        while (s.step()) unknown.emplace_back(s.text(0));
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "resolving LIDs:" << e.what();
        return;
    }
    resolve(unknown);
    // SupRT: the same LIDs stay unknown for good (no number is told), and asking about them at every
    // connect only crowds the line: once more only when the set of them changed, or after a day.
    const std::string openSig = taskSignature(unknown);
    const bool ask = !unknown.empty() && online_ && taskDue(taskNote("lids"), openSig, nowMs(), 24 * 3600 * 1000);
    if (ask) {
        // SupRT: the server tells a number's LID, not a LID's number: ask it for
        // the numbers of our 1:1 chats whose LID we do not know (usync, in
        // chunks); baileys keeps what it learns, and the LIDs left resolve.
        std::vector<std::string> pns;
        try {
            db::Stmt s = reader().prepare(
                "SELECT c.jid FROM chats c LEFT JOIN contacts ct ON ct.jid = c.jid WHERE c.kind = ?1"
                " AND c.jid LIKE '%@s.whatsapp.net' AND COALESCE(ct.lid, '') = ''");
            s.bind(1, int64_t(db::ChatKind::User));
            while (s.step()) pns.emplace_back(s.text(0));
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "numbers without a LID:" << e.what();
        }
        const size_t kChunk = 100;
        bool failed = false;
        for (size_t i = 0; i < pns.size() && !stopping_; i += kChunk) {
            const std::vector<std::string> chunk(pns.begin() + i, pns.begin() + (std::min)(pns.size(), i + kChunk));
            try {
                sock->signalRepository().lidMapping().getLIDsForPNs(chunk);
            } catch (const std::exception &e) {
                SUP_WARN("wa") << "LIDs of numbers:" << e.what();
                failed = true;
                break;
            }
        }
        resolve(unknown);
        if (!failed && !stopping_) noteTask("lids", taskSignature(unknown));
    }
    SUP_LOG("wa") << "LIDs resolved:" << pairs->size() << "left:" << unknown.size();
    if (pairs->empty()) return;
    writer_.post([pairs](store::Txn &t) {
        for (const auto &[lid, pn] : *pairs) store::mergeLid(t, lid, pn);
    });
}

// SupRT: a business's or a bot's chat that came by history alone had no name in sup.db - its
// messages there carry neither pushName nor verifiedBizName, which only live ones do - and was
// listed as its number. WhatsApp's apps ask usync for the verified name (whatsmeow's GetUserInfo);
// asked here for every 1:1 chat with no name of any kind. A person has none and stays a number.
void Messenger::resolveNames()
{
    std::shared_ptr<Socket> sock = socket_();
    if (!sock || !online_) return;
    std::string me;
    if (std::optional<wa::auth::Me> u = sock->user()) me = wa::binary::jidNormalizedUser(u->id);
    std::vector<std::string> jids;
    try {
        db::Stmt s = reader().prepare(
            "SELECT c.jid FROM chats c LEFT JOIN contacts ct ON ct.jid = c.jid WHERE c.kind = ?1"
            " AND COALESCE(ct.name, '') = '' AND COALESCE(ct.notify, '') = '' AND COALESCE(c.name, '') = ''");
        s.bind(1, int64_t(db::ChatKind::User));
        while (s.step()) {
            std::string jid(s.text(0));
            if (jid != me) jids.push_back(std::move(jid));  // our own chat: the app names it
        }
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "nameless chats:" << e.what();
        return;
    }
    // A person has no verified name and stays a number: they would be asked about at every connect.
    // Asked again when the set of nameless chats changed, or after a day.
    if (jids.empty() || !taskDue(taskNote("names"), taskSignature(jids), nowMs(), 24 * 3600 * 1000)) {
        SUP_LOG("wa") << "nameless chats:" << jids.size() << "- asked lately, not again";
        return;
    }
    auto names = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
    const size_t kBatch = 50;  // users per usync query
    for (size_t i = 0; i < jids.size() && !stopping_; i += kBatch) {
        const std::vector<std::string> batch(jids.begin() + i, jids.begin() + std::min(jids.size(), i + kBatch));
        try {
            for (const wa::socket::USyncResultItem &r : sock->fetchVerifiedNames(batch))
                if (r.verifiedName) names->emplace_back(wa::binary::jidNormalizedUser(r.id), *r.verifiedName);
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "verified names:" << e.what();
            return;
        }
    }
    SUP_LOG("wa") << "nameless chats:" << jids.size() << "verified names:" << names->size();
    {
        std::set<std::string> named;
        for (const auto &n : *names) named.insert(n.first);
        std::vector<std::string> left;
        for (const std::string &jid : jids)
            if (!named.count(jid)) left.push_back(jid);
        if (!stopping_) noteTask("names", taskSignature(left));
    }
    if (names->empty()) return;
    writer_.post([names](store::Txn &t) {
        for (const auto &[jid, name] : *names) store::setVerifiedName(t, jid, name);
    });
}

void Messenger::sendLocation(const wire::SendLocation &m)
{
    lane_.post([this, m] {
        proto::Message_LocationMessage l;
        l.set_degreeslatitude(double(m.latE7) / 1e7);
        l.set_degreeslongitude(double(m.lonE7) / 1e7);
        if (!m.name.empty()) l.set_name(m.name);
        if (!m.address.empty()) l.set_address(m.address);
        wa::utils::AnyMessageContent content;
        content.location = l;
        sendCard(m.jid, content);
    });
}

void Messenger::sendContact(const wire::SendContact &m)
{
    lane_.post([this, m] {
        wa::utils::AnyMessageContent content;
        content.contacts = std::vector<wa::utils::ContactCard>{{m.name, m.vcard}};
        content.contactsDisplayName = m.name;
        sendCard(m.jid, content);
    });
}

// Interactive lane. Not kept for the outbox: offline, it is lost (the tile
// is greyed in the app while the connection is down).
void Messenger::sendCard(const std::string &jid, const wa::utils::AnyMessageContent &content)
{
    std::shared_ptr<Socket> sock = socket_();
    if (!sock || !online_) {
        SUP_WARN("wa") << "card not sent: offline";
        return;
    }
    try {
        sock->sendMessage(jid, content, wa::socket::SendMessageOptions());
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "card not sent:" << e.what();
    }
}

std::vector<std::string> Messenger::statusAudience(Socket &sock)
{
    std::vector<std::string> jids;
    db::Stmt q = reader().prepare("SELECT jid FROM contacts WHERE jid LIKE '%@s.whatsapp.net' AND name IS NOT NULL");
    while (q.step()) jids.push_back(std::string(q.text(0)));
    if (std::optional<wa::auth::Me> me = sock.user())
        jids.push_back(wa::binary::jidNormalizedUser(me->id));  // our other devices
    return jids;
}

void Messenger::postStatus(const std::string &text, GroupDone done)
{
    bulk_.post([this, text, done] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return done("not connected", std::string());
        wa::socket::SendMessageOptions opts;
        opts.statusJidList = statusAudience(*sock);
        try {
            wa::utils::AnyMessageContent content;
            content.text = text;
            sock->sendMessage("status@broadcast", content, opts);
            done(std::string(), std::string());
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "status not posted:" << e.what();
            done(e.what(), std::string());
        }
    });
}

void Messenger::createGroup(const std::string &subject, const std::vector<std::string> &participants, GroupDone done)
{
    bulk_.post([this, subject, participants, done] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return done("not connected", std::string());
        try {
            const wa::GroupMetadata g = sock->groupCreate(subject, participants);
            const int64_t ts = nowMs() + serverOffsetMs_;
            writer_.post([jid = g.id, ts](store::Txn &t) { store::markCreated(t, jid, ts); });
            syncGroups();  // its subject and members, as WhatsApp has them
            SUP_LOG("wa") << "group created:" << g.id.c_str();
            done(std::string(), g.id);
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "group not created:" << e.what();
            done(e.what(), std::string());
        }
    });
}

void Messenger::groupAction(const wire::GroupAction &m, GroupDone done)
{
    bulk_.post([this, m, done] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return done("not connected", std::string());
        static const char *const kActions[] = {"", "", "add", "remove", "promote", "demote"};
        try {
            switch (m.action) {
            case wire::GroupAction::Subject: sock->groupUpdateSubject(m.jid, m.value); break;
            case wire::GroupAction::Description:
                sock->groupUpdateDescription(m.jid, m.value.empty() ? std::nullopt : std::optional<std::string>(m.value));
                break;
            case wire::GroupAction::Add:
            case wire::GroupAction::Remove:
            case wire::GroupAction::Promote:
            case wire::GroupAction::Demote:
                sock->groupParticipantsUpdate(m.jid, m.participants, kActions[m.action]);
                break;
            case wire::GroupAction::Picture:  // SupRT (protocol 24): as our own photo (UpdateProfile Photo)
                sock->updateProfilePicture(m.jid, wa::utils::MediaInput::fromBytes(readFile(m.value)));
                break;
            case wire::GroupAction::Leave: {
                sock->groupLeave(m.jid);
                std::optional<wa::auth::Me> me = sock->user();
                if (me)
                    writer_.post([jid = m.jid, us = wa::binary::jidNormalizedUser(me->id)](store::Txn &t) {
                        store::removeMember(t, jid, us);
                    });
                break;
            }
            default: return done("unknown group action", std::string());
            }
            if (m.action != wire::GroupAction::Leave && m.action != wire::GroupAction::Picture) syncGroups();
            done(std::string(), std::string());
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "group action" << int(m.action) << "failed:" << e.what();
            done(e.what(), std::string());
        }
    });
}

void Messenger::syncGroups()
{
    std::shared_ptr<Socket> sock = socket_();
    if (!sock || !online_) return;
    // Every group with every member in one answer: big, and a connection that drops often would
    // fetch it again each time. Groups change on the phone, so not for longer than this.
    if (!taskDue(taskNote("groups"), std::string(), nowMs(), 30 * 60 * 1000)) {
        SUP_LOG("wa") << "groups: fetched lately, not again";
        return;
    }
    std::map<std::string, wa::GroupMetadata> groups;
    try {
        groups = sock->groupFetchAllParticipating();
    } catch (const std::exception &e) {
        SUP_WARN("wa") << "groups:" << e.what();
        return;
    }
    struct Group {
        std::string jid, subject;
        std::vector<std::pair<std::string, int>> members;
    };
    auto list = std::make_shared<std::vector<Group>>();
    ingest::Canon canon = canonOf(sock.get());
    for (const auto &[jid, g] : groups) {
        Group out;
        out.jid = jid;
        out.subject = g.subject.value_or(std::string());
        for (const wa::GroupParticipant &p : g.participants) {
            const int role = p.admin == std::string("superadmin") ? 2 : p.admin == std::string("admin") ? 1 : 0;
            out.members.emplace_back(canon.jid(p.id, p.phoneNumber.value_or(std::string())), role);
        }
        list->push_back(std::move(out));
    }
    SUP_LOG("wa") << "groups:" << list->size();
    noteTask("groups", std::string());
    writer_.post([list](store::Txn &t) {
        for (const Group &g : *list) store::setGroup(t, g.jid, g.subject, g.members);
    });
}

// Presence arrives only for what we subscribed to; the server answers a
// subscription with the current state, so each open of a chat asks again.
void Messenger::watchPresence(const std::string &jid)
{
    lane_.post([this, jid] {
        watched_ = jid;
        std::shared_ptr<Socket> sock = socket_();
        if (jid.empty() || !sock || !online_) return;  // subscribed on the next open
        try {
            SUP_LOG("wa") << "presence subscribe" << jid.c_str();
            sock->presenceSubscribe(jid);
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "presence subscribe:" << e.what();
        }
    });
}

void Messenger::setForeground(bool on)
{
    foreground_ = on;
    lane_.post([this, on] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return;  // applied on the next open
        try {
            sock->sendPresenceUpdate(on ? "available" : "unavailable");
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "presence:" << e.what();
        }
    });
}

void Messenger::chatAction(const std::string &jid, uint8_t action, int64_t value, GroupDone done)
{
    bulk_.post([this, jid, action, value, done] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return done("not connected", std::string());
        using A = wire::ChatAction;
        wa::utils::ChatModification mod;
        store::Batch b;
        store::ChatRec c;
        c.jid = jid;
        bool clear = false;
        switch (action) {
        case A::Pin:
        case A::Unpin: mod.pin = action == A::Pin; c.pinned = action == A::Pin; break;
        case A::Archive: mod.archive = true; c.archived = true; c.pinned = false; break;  // WhatsApp unpins what it archives
        case A::Unarchive: mod.archive = false; c.archived = false; break;
        case A::Mute: mod.mute = value; c.mutedUntil = value; break;
        case A::MarkUnread: mod.markRead = false; c.unread = -1; break;
        case A::MarkRead: mod.markRead = true; c.unread = 0; break;
        case A::Delete: mod.deleteChat = true; b.deletedChats.push_back(jid); break;
        case A::Clear: mod.clear = true; clear = true; break;
        default: return done("unknown action", std::string());
        }
        if (action != A::Pin && action != A::Unpin && action != A::Mute) mod.lastMessages = lastOf(reader(), jid);
        try {
            sock->chatModify(mod, jid);
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "chat action" << int(action) << "not sent:" << e.what();
            return done(e.what(), std::string());
        }
        if (b.deletedChats.empty() && !clear) b.chats.push_back(c);
        writer_.post([b, clear, jid](store::Txn &t) {
            if (clear) store::clearChat(t, jid);
            else store::apply(t, b);
        });
        done(std::string(), std::string());
    });
}

void Messenger::star(int64_t msgId, bool on, GroupDone done)
{
    bulk_.post([this, msgId, on, done] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return done("not connected", std::string());
        std::optional<Target> t = targetOf(reader(), msgId);
        if (!t) return done("no such message", std::string());
        try {
            sock->star(t->key.remoteJid, {{t->key.id, t->key.fromMe}}, on);
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "star not sent:" << e.what();
            return done(e.what(), std::string());
        }
        store::Batch b;
        store::MsgUpdate u;
        u.chat = t->chat;
        u.waId = t->waId;
        u.starred = on;
        b.updates.push_back(u);
        writer_.post([b](store::Txn &tx) { store::apply(tx, b); });
        done(std::string(), std::string());
    });
}

void Messenger::editContact(const std::string &jid, const std::string &firstName, const std::string &fullName,
                            GroupDone done)
{
    bulk_.post([this, jid, firstName, fullName, done] {
        std::shared_ptr<Socket> sock = socket_();
        if (!sock || !online_) return done("not connected", std::string());
        proto::SyncActionValue_ContactAction action;
        action.set_fullname(fullName);
        action.set_firstname(firstName);
        action.set_saveonprimaryaddressbook(true);
        try {
            sock->addOrEditContact(jid, action);
        } catch (const std::exception &e) {
            SUP_WARN("wa") << "contact not edited:" << e.what();
            return done(e.what(), std::string());
        }
        store::Batch b;
        store::ContactRec c;
        c.jid = jid;
        c.name = fullName;
        b.contacts.push_back(c);
        writer_.post([b](store::Txn &tx) { store::apply(tx, b); });
        done(std::string(), std::string());
    });
}

} // namespace sup::chat
