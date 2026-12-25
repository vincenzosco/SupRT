#include "Data/chatlistmerge.h"

#include <algorithm>

namespace sup { namespace data {

namespace {

ListOp op(ListOp::Kind kind, int index, int64_t id, int to = 0)
{
    ListOp o;
    o.kind = kind;
    o.index = index;
    o.to = to;
    o.id = id;
    return o;
}

int indexOf(const std::vector<ChatRow> &rows, int64_t id)
{
    for (size_t i = 0; i < rows.size(); ++i)
    {
        if (rows[i].id == id)
            return static_cast<int>(i);
    }
    return -1;
}

void removeId(std::vector<ChatRow> *rows, int64_t id, std::vector<ListOp> *ops)
{
    const int i = indexOf(*rows, id);
    if (i < 0)
        return;
    rows->erase(rows->begin() + i);
    ops->push_back(op(ListOp::Remove, i, id));
}

// Sup's upsert: a linear walk - the list has hundreds of chats, not more.
void upsert(std::vector<ChatRow> *rows, const ChatRow &row, std::vector<ListOp> *ops)
{
    const int old = indexOf(*rows, row.id);
    int pos = 0;  // where the row belongs among the others
    for (int i = 0; i < static_cast<int>(rows->size()); ++i)
    {
        if (i == old)
            continue;
        if (chatBefore((*rows)[i], row))
            ++pos;
        else
            break;
    }
    if (old < 0)
    {
        rows->insert(rows->begin() + pos, row);
        ops->push_back(op(ListOp::Insert, pos, row.id));
        return;
    }
    if (pos != old)
    {
        rows->erase(rows->begin() + old);
        rows->insert(rows->begin() + pos, row);
        ops->push_back(op(ListOp::Move, old, row.id, pos));
    }
    else
    {
        (*rows)[pos] = row;
    }
    ops->push_back(op(ListOp::Update, pos, row.id));
}

} // namespace

bool chatListed(const ChatRow &r, ChatPart part)
{
    switch (part)
    {
    case ChatPart::Pinned: return r.pinned && !r.archived;
    case ChatPart::Archived: return r.archived && r.lastTs > 0;
    default: return !r.archived && !r.pinned && r.lastTs > 0 && r.kind != ChatKind::Newsletter;
    }
}

bool chatBefore(const ChatRow &a, const ChatRow &b)
{
    if (a.pinned != b.pinned)
        return a.pinned;
    if (a.lastTs != b.lastTs)
        return a.lastTs > b.lastTs;
    return a.id > b.id;
}

std::vector<ChatRow> listedSorted(const std::vector<ChatRow> &rows, ChatPart part)
{
    std::vector<ChatRow> out;
    for (size_t i = 0; i < rows.size(); ++i)
    {
        if (chatListed(rows[i], part))
            out.push_back(rows[i]);
    }
    std::stable_sort(out.begin(), out.end(), chatBefore);
    return out;
}

std::vector<int64_t> newIncoming(const std::vector<ChatRow> &listed, const std::vector<ChatRow> &answer, int64_t nowMs)
{
    std::vector<int64_t> ids;
    for (size_t i = 0; i < answer.size(); ++i) {
        const ChatRow &r = answer[i];
        const bool muted = r.mutedUntil == -1 || r.mutedUntil > nowMs;
        if (!r.hasLast || r.lastFromMe || r.unread <= 0 || muted || r.archived || r.kind == ChatKind::Newsletter)
            continue;
        const ChatRow *before = nullptr;
        for (size_t k = 0; k < listed.size() && before == nullptr; ++k) {
            if (listed[k].id == r.id)
                before = &listed[k];
        }
        if (before == nullptr || (r.lastTs > before->lastTs && r.unread > before->unread))
            ids.push_back(r.id);
    }
    return ids;
}

std::vector<ListOp> mergeChats(std::vector<ChatRow> *rows, const ChatsResult &r, ChatPart part)
{
    std::vector<ListOp> ops;
    for (size_t i = 0; i < r.rows.size(); ++i)
    {
        if (chatListed(r.rows[i], part))
            upsert(rows, r.rows[i], &ops);
        else
            removeId(rows, r.rows[i].id, &ops);
    }
    for (size_t i = 0; i < r.gone.size(); ++i)
        removeId(rows, r.gone[i], &ops);
    return ops;
}

RefreshGate::RefreshGate()
    : _seq(0), _epoch(-1), _busy(false), _dirty(true), _full(true)
{
}

void RefreshGate::reload()
{
    _full = true;
    _dirty = true;
}

void RefreshGate::onChanged(int64_t seq, const std::vector<int64_t> &chats)
{
    if (_epoch < 0)
    {
        reload();  // nothing loaded yet: only a full read helps
        return;
    }
    if (seq <= _seq && chats.empty())
        return;
    _hints.insert(chats.begin(), chats.end());
    _dirty = true;
}

bool RefreshGate::take(RefreshRequest *out)
{
    if (_busy || !_dirty)
        return false;
    _busy = true;
    _dirty = false;
    out->full = _full || _epoch < 0;
    out->since = out->full ? -1 : _seq;
    _full = false;
    out->hints.clear();
    if (!out->full)
        out->hints.assign(_hints.begin(), _hints.end());
    _hints.clear();
    _asked = out->hints;
    return true;
}

RefreshGate::Outcome RefreshGate::finished(const ChatsResult &r)
{
    _busy = false;
    _asked.clear();
    if (r.full)
    {
        _seq = r.seq;
        _epoch = r.epoch;
        return Replace;
    }
    if (r.epoch != _epoch)
    {
        reload();  // wiped meanwhile: our ids mean nothing any more
        return Discard;
    }
    if (r.seq > _seq)
        _seq = r.seq;
    return Merge;
}

void RefreshGate::failed()
{
    _busy = false;
    _hints.insert(_asked.begin(), _asked.end());
    _asked.clear();
}

}} // namespace sup::data
