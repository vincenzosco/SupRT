#include "store/records.h"

#include <unordered_map>

#include "db/db.h"
#include "db/types.h"
#include "store/writer.h"
#include "types/events.h"

namespace sup::store {

namespace {
// message_raw keeps the WebMessageInfo; a re-upload replaces its message
// (the new media link), key and timestamp stay.
void replaceRawMessage(Txn &t, int64_t msgId, const std::string &message)
{
    db::Stmt sel = t.db().prepare("SELECT proto FROM message_raw WHERE msg = ?1");
    sel.bind(1, msgId);
    if (!sel.step()) return;
    proto::WebMessageInfo info;
    const std::string_view raw = sel.blob(0);
    proto::Message m;
    if (!info.ParseFromArray(raw.data(), static_cast<int>(raw.size())) ||
        !m.ParseFromArray(message.data(), static_cast<int>(message.size())))
        return;
    *info.mutable_message() = std::move(m);
    t.db().prepare("UPDATE message_raw SET proto = ?2 WHERE msg = ?1").bind(1, msgId).bindBlob(2, info.SerializeAsString()).exec();
}
} // namespace

namespace {

template <class T>
void bindOpt(db::Stmt &s, int i, const std::optional<T> &v)
{
    if (v) s.bind(i, *v);
    else s.bindNull(i);
}

void bindOpt(db::Stmt &s, int i, const std::optional<bool> &v)
{
    if (v) s.bind(i, int64_t(*v ? 1 : 0));
    else s.bindNull(i);
}

int kindOf(const std::string &jid)
{
    auto ends = [&](const char *suffix) {
        const std::string sfx(suffix);
        return jid.size() >= sfx.size() && jid.compare(jid.size() - sfx.size(), sfx.size(), sfx) == 0;
    };
    if (ends("@g.us")) return int(db::ChatKind::Group);
    if (ends("@newsletter")) return int(db::ChatKind::Newsletter);
    if (ends("@broadcast")) return int(db::ChatKind::Broadcast);
    return int(db::ChatKind::User);
}

// Statements prepared once per batch, chat/contact ids cached across it.
class Ctx {
public:
    explicit Ctx(Txn &t) : t_(t), db_(t.db()) {}

    int64_t chat(const std::string &jid)
    {
        auto it = chats_.find(jid);
        if (it != chats_.end()) return it->second;
        insChat_.bind(1, jid).bind(2, int64_t(kindOf(jid))).bind(3, t_.seq()).exec();
        selChat_.bind(1, jid);
        selChat_.step();
        const int64_t id = selChat_.i64(0);
        selChat_.reset();
        chats_.emplace(jid, id);
        return id;
    }

    // The chat's id if it is stored; never makes one.
    std::optional<int64_t> knownChat(const std::string &jid)
    {
        auto it = chats_.find(jid);
        if (it != chats_.end()) return it->second;
        selChat_.bind(1, jid);
        std::optional<int64_t> id;
        if (selChat_.step()) id = selChat_.i64(0);
        selChat_.reset();
        if (id) chats_.emplace(jid, *id);
        return id;
    }

    int64_t contact(const std::string &jid)
    {
        auto it = contacts_.find(jid);
        if (it != contacts_.end()) return it->second;
        insContact_.bind(1, jid).bind(2, t_.seq()).exec();
        selContact_.bind(1, jid);
        selContact_.step();
        const int64_t id = selContact_.i64(0);
        selContact_.reset();
        contacts_.emplace(jid, id);
        return id;
    }

    // The chat's title may have changed with its contact: re-list it.
    void touchChatByJid(const std::string &jid)
    {
        bumpChat_.bind(1, t_.seq()).bind(2, jid).exec();
        if (db_.changes() > 0) t_.touchChat(chat(jid));
    }

    // The chat's last message follows the newest one. Prepared once per batch:
    // a history chunk runs this for thousands of messages.
    void bumpLast(int64_t chatId, int64_t msgId, int64_t ts)
    {
        bumpLast_.bind(1, msgId).bind(2, ts).bind(3, t_.seq()).bind(4, chatId).exec();
        t_.touchChat(chatId);
    }

    std::optional<int64_t> message(int64_t chatId, const std::string &waId)
    {
        selMsg_.bind(1, chatId).bind(2, waId);
        std::optional<int64_t> id;
        if (selMsg_.step()) id = selMsg_.i64(0);
        selMsg_.reset();
        return id;
    }

    Txn &t_;
    db::Db &db_;

private:
    db::Stmt insChat_ = db_.prepare("INSERT INTO chats (jid, kind, seq) VALUES (?1, ?2, ?3) ON CONFLICT (jid) DO NOTHING");
    db::Stmt selChat_ = db_.prepare("SELECT id FROM chats WHERE jid = ?1");
    db::Stmt insContact_ = db_.prepare("INSERT INTO contacts (jid, seq) VALUES (?1, ?2) ON CONFLICT (jid) DO NOTHING");
    db::Stmt selContact_ = db_.prepare("SELECT id FROM contacts WHERE jid = ?1");
    db::Stmt bumpChat_ = db_.prepare("UPDATE chats SET seq = ?1 WHERE jid = ?2");
    db::Stmt selMsg_ = db_.prepare("SELECT id FROM messages WHERE chat = ?1 AND wa_id = ?2");
    db::Stmt bumpLast_ = db_.prepare("UPDATE chats SET last_msg = ?1, last_ts = ?2, seq = ?3 WHERE id = ?4"
                                     " AND (last_ts IS NULL OR last_ts <= ?2)");
    std::unordered_map<std::string, int64_t> chats_;
    std::unordered_map<std::string, int64_t> contacts_;
};

// A chat's messages and everything hanging off them (deleted and cleared chats).
void dropMessages(Txn &t, int64_t chat)
{
    t.db().prepare("DELETE FROM message_raw WHERE msg IN (SELECT id FROM messages WHERE chat = ?1)").bind(1, chat).exec();
    t.db().prepare("DELETE FROM media WHERE msg IN (SELECT id FROM messages WHERE chat = ?1)").bind(1, chat).exec();
    t.db().prepare("DELETE FROM reactions WHERE msg IN (SELECT id FROM messages WHERE chat = ?1)").bind(1, chat).exec();
    t.db().prepare("DELETE FROM receipts WHERE msg IN (SELECT id FROM messages WHERE chat = ?1)").bind(1, chat).exec();
    t.db().prepare("DELETE FROM messages WHERE chat = ?1").bind(1, chat).exec();
}

} // namespace

void apply(Txn &t, const Batch &b)
{
    Ctx c(t);

    for (const auto &[lid, pn] : b.lidToPn) mergeLid(t, lid, pn);

    db::Stmt upContact = t.db().prepare(
        "UPDATE contacts SET lid = COALESCE(?2, lid), name = COALESCE(?3, name), notify = COALESCE(?4, notify),"
        " seq = ?5 WHERE id = ?1");
    for (const ContactRec &r : b.contacts) {
        const int64_t id = c.contact(r.jid);
        upContact.bind(1, id);
        bindOpt(upContact, 2, r.lid);
        bindOpt(upContact, 3, r.name);
        bindOpt(upContact, 4, r.notify);
        upContact.bind(5, t.seq()).exec();
        if (r.avatarChanged)
            t.db().prepare("UPDATE contacts SET avatar_id = NULL, avatar_path = NULL WHERE id = ?1").bind(1, id).exec();
        c.touchChatByJid(r.jid);
    }

    db::Stmt upChat = t.db().prepare(
        "UPDATE chats SET name = COALESCE(?2, name),"
        " last_ts = CASE WHEN ?3 IS NOT NULL AND ?3 > COALESCE(last_ts, 0) THEN ?3 ELSE last_ts END,"
        " unread = CASE WHEN ?4 IS NOT NULL THEN ?4 WHEN ?5 > 0 THEN MAX(unread, 0) + ?5 ELSE unread END,"
        " archived = COALESCE(?6, archived), pinned = COALESCE(?7, pinned),"
        " muted_until = COALESCE(?8, muted_until), seq = ?9 WHERE id = ?1");
    for (const ChatRec &r : b.chats) {
        const int64_t id = c.chat(r.jid);
        upChat.bind(1, id);
        bindOpt(upChat, 2, r.name);
        bindOpt(upChat, 3, r.lastTs);
        bindOpt(upChat, 4, r.unread);
        upChat.bind(5, r.unreadAdd);
        bindOpt(upChat, 6, r.archived);
        bindOpt(upChat, 7, r.pinned);
        bindOpt(upChat, 8, r.mutedUntil);
        upChat.bind(9, t.seq()).exec();
        t.touchChat(id);
    }

    // History arrives again on re-pairing and our own sends echo back: upsert.
    // Status only rises; a revoked text stays gone, an edited one stays edited
    // (the original comes again with history and echoes).
    db::Stmt insMsg = t.db().prepare(
        "INSERT INTO messages (chat, wa_id, from_me, sender, ts, type, text, status, quoted_wa_id, seq, album,"
        " quoted_text, quoted_sender, flags) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14)"
        " ON CONFLICT (chat, wa_id) DO UPDATE SET status = MAX(status, excluded.status), type = excluded.type,"
        " flags = flags | excluded.flags,"
        " text = CASE WHEN flags & 6 THEN text ELSE excluded.text END, seq = excluded.seq,"
        " album = COALESCE(excluded.album, album), quoted_wa_id = COALESCE(excluded.quoted_wa_id, quoted_wa_id),"
        " quoted_text = COALESCE(excluded.quoted_text, quoted_text),"
        " quoted_sender = COALESCE(excluded.quoted_sender, quoted_sender)"
        " RETURNING id");
    db::Stmt insRaw = t.db().prepare("INSERT OR REPLACE INTO message_raw (msg, proto) VALUES (?1, ?2)");
    // A re-delivered message keeps its download (state, path). Previews are not
    // stored: the UI asks for them (Messenger::thumbnail) and keeps them in memory.
    db::Stmt insMedia = t.db().prepare(
        "INSERT INTO media (msg, mime, size, width, height, duration, waveform) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)"
        " ON CONFLICT (msg) DO UPDATE SET mime = excluded.mime, size = excluded.size, width = excluded.width,"
        " height = excluded.height, duration = excluded.duration,"
        " waveform = COALESCE(excluded.waveform, waveform)");
    db::Stmt notify = t.db().prepare("UPDATE contacts SET notify = ?2, seq = ?3 WHERE id = ?1 AND"
                                     " notify IS NOT ?2");
    for (const MsgRec &m : b.messages) {
        const int64_t chatId = c.chat(m.chat);
        insMsg.bind(1, chatId).bind(2, m.waId).bind(3, int64_t(m.fromMe ? 1 : 0));
        if (m.sender.empty()) {
            insMsg.bindNull(4);
        } else {
            const int64_t sender = c.contact(m.sender);
            insMsg.bind(4, sender);
            if (m.pushName && !m.pushName->empty()) {
                notify.bind(1, sender).bind(2, *m.pushName).bind(3, t.seq()).exec();
                if (c.db_.changes() > 0) c.touchChatByJid(m.sender);
            }
        }
        insMsg.bind(5, m.ts).bind(6, int64_t(m.type)).bind(7, m.text).bind(8, int64_t(m.status));
        if (m.quotedId.empty()) insMsg.bindNull(9);
        else insMsg.bind(9, m.quotedId);
        insMsg.bind(10, t.seq());
        if (m.album.empty()) insMsg.bindNull(11);
        else insMsg.bind(11, m.album);
        if (m.quotedText.empty()) insMsg.bindNull(12);
        else insMsg.bind(12, m.quotedText);
        if (m.quotedSender.empty()) insMsg.bindNull(13);
        else insMsg.bind(13, m.quotedSender);
        insMsg.bind(14, int64_t((m.gif ? db::Gif : 0) | (m.starred ? db::Starred : 0)));
        insMsg.step();
        const int64_t msgId = insMsg.i64(0);
        insMsg.reset();
        if (!m.proto.empty()) insRaw.bind(1, msgId).bindBlob(2, m.proto).exec();
        if (m.media) {
            const MediaRec &x = *m.media;
            insMedia.bind(1, msgId).bind(2, x.mime).bind(3, x.size).bind(4, x.width).bind(5, x.height);
            insMedia.bind(6, x.duration);
            if (x.waveform.empty()) insMedia.bindNull(7);
            else insMedia.bindBlob(7, x.waveform);
            insMedia.exec();
        }
        c.bumpLast(chatId, msgId, m.ts);
    }

    db::Stmt upMsg = t.db().prepare(
        "UPDATE messages SET status = CASE WHEN ?2 IS NOT NULL AND ?2 > status THEN ?2 ELSE status END,"
        " flags = (flags | ?3) & ~?6, text = CASE WHEN ?3 & 4 THEN '' WHEN ?4 IS NOT NULL THEN ?4 ELSE text END,"
        " seq = ?5 WHERE id = ?1");
    db::Stmt requote = t.db().prepare("UPDATE messages SET quoted_text = ?3, seq = ?4 WHERE chat = ?1 AND quoted_wa_id = ?2");
    // SupRT: a receipt for our message from the person's LID, not mapped yet,
    // names a chat our message is not in (it is in the phone-number chat). It
    // was dropped - and an empty LID chat made - so our messages kept their
    // clock until a read receipt came once the mapping was known (the phone,
    // 2026-12-09). Our own message is found by its id then: ids are random and
    // we sent it. An update never makes a chat.
    db::Stmt oursById = t.db().prepare("SELECT id, chat FROM messages WHERE wa_id = ?1 AND from_me = 1 LIMIT 2");
    for (const MsgUpdate &u : b.updates) {
        int64_t chatId = 0;
        std::optional<int64_t> id;
        if (const std::optional<int64_t> known = c.knownChat(u.chat)) {
            chatId = *known;
            id = c.message(chatId, u.waId);
        }
        if (!id) {
            oursById.bind(1, u.waId);
            if (oursById.step()) {
                id = oursById.i64(0);
                chatId = oursById.i64(1);
                if (oursById.step()) id.reset();  // two of ours with this id: neither
            }
            oursById.reset();
        }
        if (!id) continue;  // an update for a message we never stored
        int64_t flags = 0;
        if (u.revoked) flags |= db::Revoked;
        if (u.hidden) flags |= db::Hidden;
        if (u.editedText) flags |= db::Edited;
        if (u.starred && *u.starred) flags |= db::Starred;
        upMsg.bind(6, int64_t(u.starred && !*u.starred ? db::Starred : 0));
        upMsg.bind(1, *id);
        if (u.status) upMsg.bind(2, int64_t(*u.status));
        else upMsg.bindNull(2);
        upMsg.bind(3, flags);
        bindOpt(upMsg, 4, u.editedText);
        upMsg.bind(5, t.seq()).exec();
        t.touchChat(chatId);
        if (!u.message.empty()) replaceRawMessage(t, *id, u.message);
        if (u.editedText) {  // replies quoting it show the new text
            requote.bind(1, chatId).bind(2, u.waId).bind(3, *u.editedText).bind(4, t.seq()).exec();
        }
    }

    // Reactions and per-participant receipts (phase 5): only for messages we
    // have; the message is stamped when something changed (the open chat
    // catches up by seq).
    db::Stmt findMsg = t.db().prepare("SELECT m.id, m.chat FROM messages m JOIN chats c ON c.id = m.chat"
                                      " WHERE c.jid = ?1 AND m.wa_id = ?2");
    db::Stmt stamp = t.db().prepare("UPDATE messages SET seq = ?2 WHERE id = ?1");
    auto target = [&](const std::string &chat, const std::string &waId, int64_t &msg, int64_t &chatId) {
        findMsg.bind(1, chat).bind(2, waId);
        const bool found = findMsg.step();
        if (found) {
            msg = findMsg.i64(0);
            chatId = findMsg.i64(1);
        }
        findMsg.reset();
        return found;
    };
    auto changed = [&](int64_t msg, int64_t chatId) {
        if (t.db().changes() == 0) return;
        stamp.bind(1, msg).bind(2, t.seq()).exec();
        t.touchChat(chatId);
    };
    db::Stmt putReaction = t.db().prepare(
        "INSERT INTO reactions (msg, sender, emoji, ts) VALUES (?1, ?2, ?3, ?4) ON CONFLICT (msg, sender)"
        " DO UPDATE SET emoji = excluded.emoji, ts = excluded.ts WHERE excluded.ts >= reactions.ts");
    db::Stmt dropReaction = t.db().prepare("DELETE FROM reactions WHERE msg = ?1 AND sender = ?2 AND ts <= ?3");
    for (const ReactionRec &r : b.reactions) {
        int64_t msg = 0, chatId = 0;
        if (!target(r.chat, r.waId, msg, chatId)) continue;  // not stored: comes again with its history
        const int64_t sender = r.sender.empty() ? 0 : c.contact(r.sender);
        if (r.emoji.empty()) dropReaction.bind(1, msg).bind(2, sender).bind(3, r.ts).exec();
        else putReaction.bind(1, msg).bind(2, sender).bind(3, r.emoji).bind(4, r.ts).exec();
        changed(msg, chatId);
    }
    db::Stmt putReceipt = t.db().prepare(
        "INSERT INTO receipts (msg, contact, status, ts) VALUES (?1, ?2, ?3, ?4) ON CONFLICT (msg, contact)"
        " DO UPDATE SET status = excluded.status, ts = excluded.ts WHERE excluded.status > receipts.status");
    for (const ReceiptRec &r : b.receipts) {
        int64_t msg = 0, chatId = 0;
        if (!target(r.chat, r.waId, msg, chatId)) continue;
        putReceipt.bind(1, msg).bind(2, c.contact(r.contact)).bind(3, int64_t(r.status)).bind(4, r.ts).exec();
        changed(msg, chatId);
    }

    for (const std::string &jid : b.deletedChats) {
        db::Stmt sel = t.db().prepare("SELECT id FROM chats WHERE jid = ?1");
        sel.bind(1, jid);
        if (!sel.step()) continue;
        const int64_t id = sel.i64(0);
        dropMessages(t, id);
        t.db().prepare("DELETE FROM chats WHERE id = ?1").bind(1, id).exec();
        t.touchChat(id);  // the reader finds it gone
    }
}

void insertOutgoingMedia(Txn &t, const std::string &chat, const std::string &waId, int type, const std::string &caption,
                         const MediaRec &media, const std::string &localPath, int64_t ts)
{
    Batch b;
    MsgRec m;
    m.chat = chat;
    m.waId = waId;
    m.fromMe = true;
    m.ts = ts;
    m.type = type;
    m.text = caption;
    m.status = int(db::MsgStatus::Pending);
    m.media = media;
    b.messages.push_back(std::move(m));
    apply(t, b);
    db::Stmt s = t.db().prepare("SELECT m.id FROM messages m JOIN chats c ON c.id = m.chat WHERE c.jid = ?1 AND m.wa_id = ?2");
    s.bind(1, chat).bind(2, waId);
    if (s.step()) setMediaState(t, s.i64(0), int(db::MediaState::Done), localPath);
}

void insertOutgoing(Txn &t, const std::string &chat, const std::string &waId, const std::string &text, int64_t ts,
                    const MsgRec &quote)
{
    Batch b;
    MsgRec m;
    m.quotedId = quote.quotedId;
    m.quotedSender = quote.quotedSender;
    m.quotedText = quote.quotedText;
    m.chat = chat;
    m.waId = waId;
    m.fromMe = true;
    m.ts = ts;
    m.type = int(db::MsgType::Text);
    m.text = text;
    m.status = int(db::MsgStatus::Pending);
    b.messages.push_back(std::move(m));
    apply(t, b);
}

void setStatus(Txn &t, const std::string &chat, const std::string &waId, int status)
{
    t.db().prepare("UPDATE messages SET status = ?3, seq = ?4 WHERE wa_id = ?2 AND chat = (SELECT id FROM chats WHERE"
                   " jid = ?1)")
        .bind(1, chat)
        .bind(2, waId)
        .bind(3, int64_t(status))
        .bind(4, t.seq())
        .exec();
    Ctx c(t);
    c.touchChatByJid(chat);
}

void clearUnread(Txn &t, const std::string &chat)
{
    t.db().prepare("UPDATE chats SET unread = 0, seq = ?2 WHERE jid = ?1 AND unread <> 0").bind(1, chat).bind(2, t.seq()).exec();
    if (t.db().changes() > 0) Ctx(t).touchChatByJid(chat);
}

void setReadUpTo(Txn &t, const std::string &chat, int64_t ts)
{
    t.db().prepare("UPDATE chats SET read_ts = MAX(read_ts, ?2) WHERE jid = ?1").bind(1, chat).bind(2, ts).exec();
}

void setVerifiedName(Txn &t, const std::string &jid, const std::string &name)
{
    t.db().prepare("UPDATE contacts SET name = ?2, seq = ?3 WHERE jid = ?1 AND COALESCE(name, '') = ''")
        .bind(1, jid).bind(2, name).bind(3, t.seq())
        .exec();
    if (t.db().changes() > 0) Ctx(t).touchChatByJid(jid);
}

// The LID's contact becomes the number's: a group author's messages, their
// reactions, receipts and seats in groups; the number keeps names it has.
void mergeLidContact(Txn &t, const std::string &lidJid, const std::string &pnJid)
{
    db::Stmt sel = t.db().prepare("SELECT id, name, notify FROM contacts WHERE jid = ?1");
    sel.bind(1, lidJid);
    if (!sel.step()) return;
    const int64_t lid = sel.i64(0);
    const std::string name(sel.text(1)), notify(sel.text(2));
    Ctx c(t);
    const int64_t pn = c.contact(pnJid);
    t.db().prepare("UPDATE contacts SET name = COALESCE(name, NULLIF(?2, '')), notify = COALESCE(notify, NULLIF(?3, '')),"
                   " lid = COALESCE(lid, ?4), seq = ?5 WHERE id = ?1")
        .bind(1, pn).bind(2, name).bind(3, notify).bind(4, lidJid).bind(5, t.seq())
        .exec();
    db::Stmt chats = t.db().prepare("SELECT DISTINCT chat FROM messages WHERE sender = ?1");
    chats.bind(1, lid);
    while (chats.step()) t.touchChat(chats.i64(0));
    t.db().prepare("UPDATE messages SET sender = ?2, seq = ?3 WHERE sender = ?1").bind(1, lid).bind(2, pn).bind(3, t.seq()).exec();
    t.db().prepare("UPDATE messages SET quoted_sender = ?2, seq = ?3 WHERE quoted_sender = ?1")  // quotes of theirs
        .bind(1, lidJid).bind(2, pnJid).bind(3, t.seq())
        .exec();
    // Moved where the number has none yet; the rest (already the number's) dropped.
    const char *const moves[] = {"UPDATE OR IGNORE reactions SET sender = ?2 WHERE sender = ?1",
                                 "UPDATE OR IGNORE receipts SET contact = ?2 WHERE contact = ?1",
                                 "UPDATE OR IGNORE members SET contact = ?2 WHERE contact = ?1"};
    for (const char *sql : moves) t.db().prepare(sql).bind(1, lid).bind(2, pn).exec();
    const char *const drops[] = {"DELETE FROM reactions WHERE sender = ?1", "DELETE FROM receipts WHERE contact = ?1",
                                 "DELETE FROM members WHERE contact = ?1", "DELETE FROM contacts WHERE id = ?1"};
    for (const char *sql : drops) t.db().prepare(sql).bind(1, lid).exec();
}

void mergeLid(Txn &t, const std::string &lidJid, const std::string &pnJid)
{
    if (lidJid == pnJid) return;
    mergeLidContact(t, lidJid, pnJid);
    db::Stmt sel = t.db().prepare("SELECT id, unread FROM chats WHERE jid = ?1");
    sel.bind(1, lidJid);
    if (!sel.step()) return;  // no chat under the LID: nothing to merge
    const int64_t lidId = sel.i64(0);
    const int64_t lidUnread = sel.i64(1);
    Ctx c(t);
    const int64_t pnId = c.chat(pnJid);

    // Messages move over; a message already under the PN (same id) wins.
    t.db().prepare("UPDATE OR IGNORE messages SET chat = ?2, seq = ?3 WHERE chat = ?1")
        .bind(1, lidId)
        .bind(2, pnId)
        .bind(3, t.seq())
        .exec();
    t.db().prepare("DELETE FROM message_raw WHERE msg IN (SELECT id FROM messages WHERE chat = ?1)").bind(1, lidId).exec();
    t.db().prepare("DELETE FROM media WHERE msg IN (SELECT id FROM messages WHERE chat = ?1)").bind(1, lidId).exec();
    t.db().prepare("DELETE FROM messages WHERE chat = ?1").bind(1, lidId).exec();
    t.db().prepare("UPDATE calls SET chat = ?2, seq = ?3 WHERE chat = ?1").bind(1, lidId).bind(2, pnId).bind(3, t.seq()).exec();
    t.db().prepare("DELETE FROM chats WHERE id = ?1").bind(1, lidId).exec();
    t.db().prepare("UPDATE chats SET unread = MAX(unread, 0) + ?2, seq = ?3,"
                   " (last_msg, last_ts) = (SELECT id, ts FROM messages WHERE chat = ?1 ORDER BY ts DESC, id DESC"
                   " LIMIT 1) WHERE id = ?1")
        .bind(1, pnId)
        .bind(2, lidUnread > 0 ? lidUnread : 0)
        .bind(3, t.seq())
        .exec();
    t.touchChat(lidId);
    t.touchChat(pnId);
}

void setMediaState(Txn &t, int64_t msgId, int state, const std::string &path)
{
    // An UPDATE alone did nothing for older messages (no media row): the
    // download finished, the state never showed (device, 2026-09-29).
    // The message may be gone meanwhile (chat deleted, LID merge): no orphan row.
    t.db().prepare("INSERT INTO media (msg) SELECT ?1 WHERE EXISTS (SELECT 1 FROM messages WHERE id = ?1)"
                   " ON CONFLICT (msg) DO NOTHING")
        .bind(1, msgId)
        .exec();
    t.db().prepare("UPDATE media SET state = ?2, path = CASE WHEN ?3 = '' THEN path ELSE ?3 END WHERE msg = ?1")
        .bind(1, msgId)
        .bind(2, int64_t(state))
        .bind(3, path)
        .exec();
    // The bubble shows the state: the message changes with it.
    t.db().prepare("UPDATE messages SET seq = ?2 WHERE id = ?1").bind(1, msgId).bind(2, t.seq()).exec();
    db::Stmt s = t.db().prepare("SELECT chat FROM messages WHERE id = ?1");
    s.bind(1, msgId);
    if (s.step()) t.touchChat(s.i64(0));
}

void resetLoading(Txn &t)
{
    db::Stmt s = t.db().prepare("SELECT DISTINCT m.chat FROM media md JOIN messages m ON m.id = md.msg WHERE md.state = ?1");
    s.bind(1, int64_t(db::MediaState::Loading));
    while (s.step()) t.touchChat(s.i64(0));
    t.db().prepare("UPDATE messages SET seq = ?1 WHERE id IN (SELECT msg FROM media WHERE state = ?2)")
        .bind(1, t.seq())
        .bind(2, int64_t(db::MediaState::Loading))
        .exec();
    t.db().prepare("UPDATE media SET state = ?1 WHERE state = ?2")
        .bind(1, int64_t(db::MediaState::None))
        .bind(2, int64_t(db::MediaState::Loading))
        .exec();
}

void cancelMedia(Txn &t, int64_t msgId)
{
    t.db().prepare("UPDATE media SET state = ?2 WHERE msg = ?1 AND state = ?3")
        .bind(1, msgId)
        .bind(2, int64_t(db::MediaState::Cancelled))
        .bind(3, int64_t(db::MediaState::Loading))
        .exec();
    if (t.db().changes() == 0) return;
    t.db().prepare("UPDATE messages SET seq = ?2 WHERE id = ?1").bind(1, msgId).bind(2, t.seq()).exec();
    db::Stmt s = t.db().prepare("SELECT chat FROM messages WHERE id = ?1");
    s.bind(1, msgId);
    if (s.step()) t.touchChat(s.i64(0));
}

void setAvatar(Txn &t, const std::string &jid, const std::string &avatarId, const std::string &path)
{
    Ctx c(t);
    const int64_t id = c.contact(jid);
    t.db().prepare("UPDATE contacts SET avatar_id = ?2, avatar_path = ?3, seq = ?4 WHERE id = ?1")
        .bind(1, id)
        .bind(2, avatarId)
        .bind(3, path)
        .bind(4, t.seq())
        .exec();
    c.touchChatByJid(jid);
}

void setGroup(Txn &t, const std::string &jid, const std::string &subject,
              const std::vector<std::pair<std::string, int>> &members)
{
    Ctx c(t);
    const int64_t chat = c.chat(jid);
    if (!subject.empty()) {
        t.db().prepare("UPDATE chats SET name = ?2, seq = ?3 WHERE id = ?1 AND name IS NOT ?2")
            .bind(1, chat)
            .bind(2, subject)
            .bind(3, t.seq())
            .exec();
        if (t.db().changes() > 0) t.touchChat(chat);
    }
    t.db().prepare("DELETE FROM members WHERE chat = ?1").bind(1, chat).exec();
    db::Stmt ins = t.db().prepare("INSERT OR REPLACE INTO members (chat, contact, role) VALUES (?1, ?2, ?3)");
    for (const auto &[member, role] : members) ins.bind(1, chat).bind(2, c.contact(member)).bind(3, int64_t(role)).exec();
}

void markCreated(Txn &t, const std::string &jid, int64_t ts)
{
    Ctx c(t);
    const int64_t chat = c.chat(jid);
    t.db().prepare("UPDATE chats SET last_ts = ?2, seq = ?3 WHERE id = ?1 AND COALESCE(last_ts, 0) = 0")
        .bind(1, chat).bind(2, ts).bind(3, t.seq()).exec();
    t.touchChat(chat);
}

void removeMember(Txn &t, const std::string &jid, const std::string &member)
{
    Ctx c(t);
    const int64_t chat = c.chat(jid);
    t.db().prepare("DELETE FROM members WHERE chat = ?1 AND contact = (SELECT id FROM contacts WHERE jid = ?2)")
        .bind(1, chat).bind(2, member).exec();
    t.db().prepare("UPDATE chats SET seq = ?2 WHERE id = ?1").bind(1, chat).bind(2, t.seq()).exec();
    t.touchChat(chat);
}

void putSticker(Txn &t, const StickerRec &s)
{
    t.db().prepare("INSERT INTO stickers (key, direct_path, url, media_key, mime, width, height, size, lottie, ts)"
                   " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10) ON CONFLICT (key) DO UPDATE SET"
                   " state = CASE WHEN media_key IS excluded.media_key THEN state ELSE 0 END,"
                   " direct_path = excluded.direct_path, url = excluded.url, media_key = excluded.media_key,"
                   " mime = excluded.mime, width = excluded.width, height = excluded.height, size = excluded.size,"
                   " lottie = excluded.lottie, ts = excluded.ts")
        .bind(1, s.key).bind(2, s.directPath).bind(3, s.url).bindBlob(4, s.mediaKey).bind(5, s.mime)
        .bind(6, s.width).bind(7, s.height).bind(8, s.size).bind(9, int64_t(s.lottie ? 1 : 0)).bind(10, s.ts).exec();
}

void removeSticker(Txn &t, const std::string &key)
{
    t.db().prepare("DELETE FROM stickers WHERE key = ?1").bind(1, key).exec();
}

void setStickerFile(Txn &t, const std::string &key, int state, const std::string &path)
{
    db::Stmt s = t.db().prepare("UPDATE stickers SET state = ?2, path = NULLIF(?3, '') WHERE key = ?1");
    s.bind(1, key).bind(2, int64_t(state)).bind(3, path).exec();
}

void recordCall(Txn &t, const CallRecord &r)
{
    std::string jid = r.peerJid;
    if (jid.size() > 4 && jid.compare(jid.size() - 4, 4, "@lid") == 0) {
        db::Stmt pn = t.db().prepare("SELECT jid FROM contacts WHERE lid = ?1");
        pn.bind(1, jid);
        if (pn.step()) jid = pn.text(0);
    }
    Ctx c(t);
    const int64_t chat = c.chat(jid);
    t.db().prepare("INSERT INTO calls (wa_id, chat, from_me, video, grp, ts, duration, result, seq)"
                   " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)"
                   " ON CONFLICT (wa_id) DO UPDATE SET duration = excluded.duration, result = excluded.result,"
                   " seq = excluded.seq")
        .bind(1, r.waId).bind(2, chat).bind(3, int64_t(r.fromMe)).bind(4, int64_t(r.video)).bind(5, int64_t(r.group))
        .bind(6, r.ts).bind(7, r.duration).bind(8, int64_t(static_cast<int>(r.result))).bind(9, t.seq())
        .exec();
    t.touchChat(chat);
}

void clearCalls(Txn &t)
{
    db::Stmt chats = t.db().prepare("SELECT DISTINCT chat FROM calls");
    while (chats.step()) t.touchChat(chats.i64(0));
    t.db().exec("DELETE FROM calls");
}

void clearChat(Txn &t, const std::string &jid)
{
    db::Stmt sel = t.db().prepare("SELECT id FROM chats WHERE jid = ?1");
    sel.bind(1, jid);
    if (!sel.step()) return;
    const int64_t id = sel.i64(0);
    dropMessages(t, id);
    t.db().prepare("UPDATE chats SET unread = 0, seq = ?2 WHERE id = ?1").bind(1, id).bind(2, t.seq()).exec();
    t.touchChat(id);
}

void wipe(Txn &t)
{
    t.db().exec("DELETE FROM calls; DELETE FROM stickers; DELETE FROM message_raw; DELETE FROM media; DELETE FROM reactions; DELETE FROM receipts;"
                " DELETE FROM messages; DELETE FROM members;"
                " DELETE FROM contacts; DELETE FROM chats;"
                " DELETE FROM meta WHERE key LIKE 'task.%';"  // what the bulk jobs asked: of the old account
                " UPDATE meta SET value = value + 1 WHERE key = 'epoch';");
}

} // namespace sup::store
