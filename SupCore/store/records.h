// What the daemon writes into sup.db (spec §2–3): plain rows, built from baileys
// events on baileys' worker (ingest/) and applied by the writer thread.
// Chat JIDs are canonical here (a user's phone-number JID when known, see ingest).
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "db/types.h"

namespace sup::store {

class Txn;

struct ChatRec {
    std::string jid;
    int kind = 0;                        // db::ChatKind
    std::optional<std::string> name;
    std::optional<int64_t> lastTs;       // ms
    std::optional<int64_t> unread;       // absolute; -1 = marked unread
    int64_t unreadAdd = 0;               // chats.update increments (new incoming messages)
    std::optional<bool> archived;
    std::optional<bool> pinned;
    std::optional<int64_t> mutedUntil;
};

struct ContactRec {
    std::string jid;
    std::optional<std::string> lid;
    std::optional<std::string> name;     // address book / verified business name
    std::optional<std::string> notify;   // the name they set themselves
    bool avatarChanged = false;          // their picture changed or went: ask again
};

// What a media message carries besides its text (media table).
struct MediaRec {
    std::string mime;
    int64_t size = 0;
    int64_t width = 0;
    int64_t height = 0;
    int64_t duration = 0;   // seconds
    std::string waveform;   // voice messages: WhatsApp's 64 levels, 0..100 each
};

struct MsgRec {
    std::string chat;
    std::string waId;
    bool fromMe = false;
    std::string sender;                  // groups: the participant; 1:1 incoming: the chat; own: ""
    std::optional<std::string> pushName; // sender's own name, refreshes contacts.notify
    int64_t ts = 0;                      // ms
    int type = 0;                        // db::MsgType
    std::string text;                    // text, caption, file name …
    int status = 0;                      // db::MsgStatus
    std::string quotedId;                // a reply: the quoted message's id …
    std::string quotedSender;            // … its author (canonical; "" unknown) …
    std::string quotedText;              // … and its text as a preview shows it
    std::string album;                   // a photo / video sent as one album: its album message's id
    bool gif = false;                    // a video sent as a GIF (db::Gif)
    bool starred = false;                // WebMessageInfo.starred (db::Starred); history only sets it
    std::string proto;                   // serialized WebMessageInfo (message_raw)
    std::optional<MediaRec> media;
};

struct MsgUpdate {
    std::string chat;
    std::string waId;
    std::optional<int> status;           // raised only
    bool revoked = false;
    bool hidden = false;
    std::optional<std::string> editedText;
    std::optional<bool> starred;         // SupRT: set or cleared (app state's star, StarMessage)
    std::string message;                 // serialized proto::Message: media re-uploaded (new link) -> message_raw
};

// Phase 5. sender / contact: canonical JIDs; sender "" = us.
struct ReactionRec {
    std::string chat, waId;              // the message reacted to
    std::string sender;
    std::string emoji;                   // "" = the reaction was removed
    int64_t ts = 0;                      // ms
};

struct ReceiptRec {
    std::string chat, waId;
    std::string contact;
    int status = 0;                      // db::MsgStatus: Delivered, Read, Played
    int64_t ts = 0;                      // ms
};

struct Batch {
    std::vector<ChatRec> chats;
    std::vector<ContactRec> contacts;
    std::vector<MsgRec> messages;
    std::vector<MsgUpdate> updates;
    std::vector<std::string> deletedChats;
    std::vector<std::pair<std::string, std::string>> lidToPn;  // merge LID chats into PN ones
    std::vector<ReactionRec> reactions;
    std::vector<ReceiptRec> receipts;
    // Not written: what the daemon tells the person (spec §8, phase 3).
    std::vector<std::string> notifyChats;  // new incoming messages, live (not history, not ours)
    std::vector<std::string> readChats;    // read elsewhere (the phone): their notifications go
    bool empty() const
    {
        return chats.empty() && contacts.empty() && messages.empty() && updates.empty() && deletedChats.empty() &&
               lidToPn.empty() && reactions.empty() && receipts.empty();
    }
};

// Each runs inside the writer's transaction and stamps txn.seq() on what it touches.
void apply(Txn &t, const Batch &b);
// quote: a reply's quoted message (quotedId, quotedSender, quotedText), else empty.
void insertOutgoing(Txn &t, const std::string &chat, const std::string &waId, const std::string &text, int64_t ts,
                    const MsgRec &quote = MsgRec());
// A file we send: pending, its media row Done with the local file (the bubble shows it at once).
void insertOutgoingMedia(Txn &t, const std::string &chat, const std::string &waId, int type, const std::string &caption,
                         const MediaRec &media, const std::string &localPath, int64_t ts);
void setStatus(Txn &t, const std::string &chat, const std::string &waId, int status);  // exact, e.g. Error
void clearUnread(Txn &t, const std::string &chat);
void setReadUpTo(Txn &t, const std::string &chat, int64_t ts);
void mergeLid(Txn &t, const std::string &lidJid, const std::string &pnJid);
// SupRT: a business's or a bot's verified name (Messenger::resolveNames) for a contact with no
// name: its chat is listed again under it.
void setVerifiedName(Txn &t, const std::string &jid, const std::string &name);
// One row of the call log (voip spec §3.5).
struct CallRecord {
    std::string waId;      // WhatsApp's call id
    std::string peerJid;   // PN-JID, or the LID when no number is known
    bool fromMe = false, video = false, group = false;
    int64_t ts = 0;        // ms: the offer / the start
    int64_t duration = 0;  // s, Answered only
    db::CallResult result = db::CallResult::Missed;
};
// Upsert by wa_id (the end rewrites duration and result, never the start); a LID
// sup.db knows as a number's goes to that number's chat. Touches the chat.
void recordCall(Txn &t, const CallRecord &r);
// "Delete call history": every call goes; touches their chats (the chat list
// and an open chat show calls too).
void clearCalls(Txn &t);
// "Clear chat" (ChatAction, protocol 20): the chat's messages go with their
// media, reactions, receipts and raw protos; the chat stays, read.
void clearChat(Txn &t, const std::string &jid);
// A favorite sticker from the phone (app state): stored, or gone.
struct StickerRec {
    std::string key;                     // its hash (the mutation's index)
    std::string directPath, url, mediaKey, mime;
    int64_t width = 0, height = 0, size = 0;
    bool lottie = false;
    int64_t ts = 0;                      // when it was made a favorite (ms)
};
void putSticker(Txn &t, const StickerRec &s);   // new or changed (its file kept when the media is the same)
void removeSticker(Txn &t, const std::string &key);
void setStickerFile(Txn &t, const std::string &key, int state, const std::string &path);

void wipe(Txn &t);  // logout: everything but meta (bar its "task.*" notes); bumps meta.epoch

// Media downloads (phase 4). States: db::MediaState. Creates the media row if
// the message came before media rows existed.
void setMediaState(Txn &t, int64_t msgId, int state, const std::string &path);
// Daemon start: downloads left "loading" by a previous run (killed, crashed,
// upgraded) go back to "none" — the bubble would otherwise spin forever and
// ignore taps.
void resetLoading(Txn &t);
// SupRT (protocol 23): a download stopped by the person - Loading becomes
// Cancelled; any other state (done meanwhile, failed) stays as it is.
void cancelMedia(Txn &t, int64_t msgId);
// Avatars: path "" with id "none" = the jid has no picture (asked, not found).
void setAvatar(Txn &t, const std::string &jid, const std::string &avatarId, const std::string &path);
// Group subject + participants (jid, role: 0 member, 1 admin, 2 superadmin).
// SupRT: a group made here has no message yet; its chat is listed from now (ts, ms).
void markCreated(Txn &t, const std::string &jid, int64_t ts);
// SupRT: someone (we, on leaving) is no longer in a group.
void removeMember(Txn &t, const std::string &jid, const std::string &member);
void setGroup(Txn &t, const std::string &jid, const std::string &subject,
              const std::vector<std::pair<std::string, int>> &members);

} // namespace sup::store
