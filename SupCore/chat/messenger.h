// Chats and messages in the daemon (spec §2, phase 2): feeds baileys' events to
// the writer, sends texts (shown at once as pending, sent on the interactive
// lane, re-sent after a reconnect), read receipts, presence, and answers
// baileys' getMessage from sup.db.
#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "chat/taskgate.h"
#include "notify/alerts.h"
#include "wire/protocol.h"

namespace wa::auth {
struct Config;
}
namespace wa::utils {
class MediaCache;
struct ImageThumb;
struct AnyMessageContent;
}
namespace wa::socket {
class CallsSocket;
}
namespace sup::db {
class Db;
}
namespace sup::store {
class Writer;
class Txn;
}
namespace sup::ops {
class Lane;
}

namespace sup::chat {

class Messenger {
public:
    using Socket = wa::socket::CallsSocket;
    using SocketFn = std::function<std::shared_ptr<Socket>()>;

    // Separate lanes so nothing slow holds up what the person waits for.
    struct Lanes {
        ops::Lane &interactive;  // sends, receipts, presence, history requests
        ops::Lane &bulk;         // group metadata, one-off scans
        ops::Lane &media;        // downloads the person asked for
        ops::Lane &thumbs;       // previews (Lifo: what is on screen first)
        ops::Lane &avatars;      // profile pictures (Lifo; a 10 s query each must not delay groups)
    };
    // Called on lane / writer threads.
    struct Hooks {
        std::function<void(std::vector<notify::Alert>)> alerts;
        std::function<void(int64_t msgId, int64_t done, int64_t total)> progress;
        std::function<void(int64_t msgId, std::string jpeg)> thumb;
        // Avatars lane: a chat's info page (photo "" none, since: unix seconds).
        std::function<void(std::string jid, std::string photo, std::string about, int64_t since, std::string name)>
            profile;
        // Session thread: jid and participant canonical, state as baileys has it.
        std::function<void(std::string jid, std::string participant, std::string state, int64_t lastSeen, int online)>
            presence;
        // SupRT, session thread: a history chunk came (baileys' syncType and
        // progress, -1 none), or the recent history is in (done).
        std::function<void(int syncType, int progress, bool done)> sync;
    };

    Messenger(const std::string &dbPath, store::Writer &writer, Lanes lanes, SocketFn socket, Hooks hooks = Hooks());
    ~Messenger();

    // Session hooks (session thread).
    void configure(wa::auth::Config &cfg);  // getMessage from sup.db
    void attach(Socket &sock);             // event batches + LID mappings -> the writer
    void onOpen();                         // re-send the outbox, restore presence
    void onClose();
    void onWiped();                        // logged out: drop every chat
    void stop();                           // shutting down: running downloads give up (any thread)

    // Commands (main thread).
    void sendText(const std::string &jid, const std::string &text, int64_t quotedMsgId = 0);  // a reply to it
    // A local file (db::MsgType Image, Video, Audio, Document): pending row with
    // the file at once, uploaded on the media lane.
    void sendMedia(const std::string &jid, const std::string &path, int type, const std::string &caption);
    void markRead(const std::string &jid);
    void react(int64_t msgId, const std::string &emoji);  // interactive lane; "" removes ours
    void editMessage(int64_t msgId, const std::string &text);       // ours; interactive lane
    void deleteMessage(int64_t msgId, bool forEveryone);            // for everyone: ours only
    void setForeground(bool on);
    void watchPresence(const std::string &jid);  // the chat on screen ("" = none); again after a reconnect
    void fetchHistory(const std::string &jid);  // the 50 messages before the oldest stored one
    void downloadMedia(int64_t msgId);          // media lane -> ~/MyDocs/Sup; state + progress follow
    void cancelDownload(int64_t msgId);         // SupRT (protocol 23): stops it; media.state Cancelled
    void thumbnail(int64_t msgId);              // thumbs lane -> hooks.thumb (embedded preview; none: downloads photos)
    void fetchAvatar(const std::string &jid);   // bulk lane -> ~/.sup/avatars (64x64), once per session
    // SupRT: the live tile's picture of a chat (tile/tiles.h), 192x192 from the
    // full one into `path`; `done` once it is there. Once per path a session;
    // offline it is not asked (the next refresh asks again).
    void fetchLargeAvatar(const std::string &jid, const std::string &path, std::function<void()> done);
    // hooks.profile at once, on the caller's thread, with the kept picture; then,
    // on the avatars lane, the fresh full-size one (~/.sup/avatars/full) and the about text / description.
    void fetchProfile(const std::string &jid);
    void downloadStickers();   // media lane: favorite stickers not fetched yet
    // Ours (wire::UpdateProfile::Field): avatars lane, then fetchProfile(us).
    void updateProfile(int field, const std::string &value);
    // SupRT, protocol 16: groups made and changed here (bulk lane). done gets
    // "" or WhatsApp's error, and CreateGroup's new JID; the rows follow.
    using GroupDone = std::function<void(const std::string &error, const std::string &value)>;
    void createGroup(const std::string &subject, const std::vector<std::string> &participants, GroupDone done);
    void groupAction(const wire::GroupAction &m, GroupDone done);
    // SupRT, protocol 16: a place and a contact card (interactive lane); the
    // row comes with the socket's own echo.
    void sendLocation(const wire::SendLocation &m);
    void sendContact(const wire::SendContact &m);
    // SupRT, protocol 16: our text status, to the people of sup.db's
    // contacts (WhatsApp's statusJidList); bulk lane, done as GroupDone.
    // A photo or a video status is SendMedia to status@broadcast.
    void postStatus(const std::string &text, GroupDone done);
    // SupRT, protocol 20 (wire::ChatAction::Action): a chat's own state through
    // app state (bulk lane), written here only once the patch went out - not
    // queued, so offline nothing changes rather than snapping back later.
    void chatAction(const std::string &jid, uint8_t action, int64_t value, GroupDone done);
    // SupRT, protocol 21: a message starred or not, the same way - app state
    // first, the flag written only once the patch went out.
    void star(int64_t msgId, bool on, GroupDone done);
    // A contact's name through app state (protocol 22, WhatsApp Web's "edit
    // contact"), then kept as contacts.name here at once; bulk lane.
    void editContact(const std::string &jid, const std::string &firstName, const std::string &fullName,
                     GroupDone done);

private:
    void removeAbout(Socket &sock);
    void sendCard(const std::string &jid, const wa::utils::AnyMessageContent &content);
    void sendNow(const std::string &jid, const std::string &waId, const std::string &text, int64_t ts,
                 const std::string &quotedWaId);
    void resendOutbox();
    void sendMediaNow(const std::string &jid, const std::string &waId, int type, const std::string &caption,
                      const std::string &path, int64_t ts, const std::optional<wa::utils::ImageThumb> &thumb);
    // SupRT: the jobs that follow a connection wait for its offline backlog (the messages
    // first, on a slow line), then run once: onOpen, the backlog's end and a 20 s fallback
    // each call this; the last of them to arrive posts the jobs.
    void trySettle();
    TaskNote taskNote(const char *name);                          // any thread: what a job noted last
    void noteTask(const char *name, const std::string &sig);      // …and how it ended
    void syncGroups();    // bulk lane: subjects + members of every group we are in
    void resolveLids();   // bulk lane: LID contacts whose number is known now -> merged
    void resolveNames();  // bulk lane (SupRT): nameless 1:1 chats -> their verified names, if any
    void removeStaleMediaFiles();  // bulk lane, at start

    store::Writer &writer_;
    ops::Lane &lane_;
    ops::Lane &bulk_;
    ops::Lane &media_;
    ops::Lane &thumbs_;
    ops::Lane &avatars_;
    SocketFn socket_;
    Hooks hooks_;
    db::Db &reader();                    // this thread's read connection (spec §2: R)
    // Who sees a status of ours: sup.db's named contacts and our other devices
    // (WhatsApp's statusJidList) - a text's (postStatus) and a photo's or
    // video's (SendMedia to status@broadcast).
    std::vector<std::string> statusAudience(Socket &sock);
    std::string dbPath_;
    std::mutex readersMtx_;              // guards the map; each Db is used by its own thread only
    std::map<std::thread::id, std::unique_ptr<db::Db>> readers_;
    std::atomic<bool> foreground_{false};  // written on main, read on the session thread
    std::atomic<bool> online_{false};      // logged in (not just the WebSocket up): lane reads
    // SupRT: what has been uploaded, kept across reconnects: a media message whose connection dropped once
    // the file was up (a photo takes minutes on EDGE) is sent again without uploading it again.
    std::shared_ptr<wa::utils::MediaCache> mediaCache_;
    std::atomic<bool> backlogDone_{false}; // this connection's offline messages are in (or 20 s passed)
    std::atomic<bool> settled_{false};     // the jobs after the connection are posted
    std::atomic<long long> attachedAtMs_{0}, openedAtMs_{0}, backlogAtMs_{0};  // steady ms, for the log's timings
    std::atomic<int64_t> serverOffsetMs_{0};  // server clock - ours, from each login
    std::set<std::string> sentThisConn_; // lane thread only: not re-sent from the outbox
    std::string watched_;                // lane thread only: the chat whose presence we follow
    std::mutex dlMtx_;                   // the media lane's workers share these two:
    std::set<int64_t> downloaded_;       // done this session (the DB may lag behind)
    std::set<int64_t> inFlight_;         // being downloaded now
    std::set<int64_t> cancelled_;        // SupRT: stopped by CancelDownload, until asked for again
    std::set<std::string> mediaSending_; // uploads in progress or done this session (wa ids)
    std::set<std::string> avatarAsked_;  // avatars lane only: this session
    std::set<std::string> largeAsked_;   // avatars lane only: the tile's pictures asked this session
    std::mutex ownNameMutex_;             // ownName_ is read off the lane too (fetchProfile's first answer)
    std::string ownName_;                 // under ownNameMutex_: our name as last set here (creds lag behind)
    std::set<std::string> avatarWaiting_;  // avatars lane only: asked while offline, fetched on open
    std::atomic<bool> stopping_{false};
};

} // namespace sup::chat
