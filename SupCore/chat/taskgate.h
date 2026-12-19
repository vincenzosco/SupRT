// SupRT: the jobs after a connection (the group lists, LIDs, verified names)
// asked the server the same things at every connect. On EDGE, with a connection
// that drops now and then, that was much of what the line carried and it
// crowded out the messages. A job notes in sup.db's meta when it last asked and
// what was left unanswered; the next connect asks again only if the open
// question changed (a new chat without a name) or the note is old.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace sup::chat {

struct TaskNote {
    int64_t at = 0;   // ms since the epoch; 0: never
    std::string sig;  // what was left open then (taskSignature)
};

// Order-free fingerprint of a set of ids: "<count>:<FNV-1a 64, hex>".
inline std::string taskSignature(std::vector<std::string> ids)
{
    std::sort(ids.begin(), ids.end());
    uint64_t h = 1469598103934665603ULL;
    for (const std::string &id : ids) {
        for (unsigned char c : id) h = (h ^ c) * 1099511628211ULL;
        h = (h ^ 0xff) * 1099511628211ULL;  // the end of an id: "ab","c" is not "a","bc"
    }
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(h));
    return std::to_string(ids.size()) + ":" + hex;
}

inline std::string formatTaskNote(const TaskNote &n) { return std::to_string(n.at) + " " + n.sig; }

inline TaskNote parseTaskNote(const std::string &text)
{
    TaskNote n;
    const size_t sp = text.find(' ');
    if (sp == std::string::npos || sp == 0) return n;
    for (size_t i = 0; i < sp; ++i)
        if (text[i] < '0' || text[i] > '9') return TaskNote();
    n.at = std::strtoll(text.substr(0, sp).c_str(), nullptr, 10);
    n.sig = text.substr(sp + 1);
    return n;
}

// Ask again when never asked, when what is open changed, after maxAgeMs, or when
// the clock went back (the note then says nothing about now).
inline bool taskDue(const TaskNote &note, const std::string &sig, int64_t nowMs, int64_t maxAgeMs)
{
    return note.at == 0 || note.sig != sig || nowMs < note.at || nowMs - note.at >= maxAgeMs;
}

} // namespace sup::chat
