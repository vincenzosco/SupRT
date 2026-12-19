// Phone numbers and message IDs in a log, partly masked: the logs are copied
// to Documents to be sent to whoever asks for them (issue #2), and the numbers
// are people's. Enough is kept to tell two apart in one log:
// - the digits before '@' in a JID (a user, a LID, a group; a device after
//   ':' is kept) and after a '+': runs of 5+ show their first 3 and last 2;
// - a message ID (16+ uppercase hex with a letter and a digit): first 4, last 2.
// Masked characters become '*', so the length stays. One definition for the
// core's log, supd's and the app's copy of both. Header-only C++11: MSVC 2013
// builds the app.
#pragma once

#include <string>

namespace sup {
namespace logredact {

inline bool isDigit(char c) { return c >= '0' && c <= '9'; }
inline bool isUpperHex(char c) { return isDigit(c) || (c >= 'A' && c <= 'F'); }
inline bool isAlnum(char c) { return isDigit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

// Every digit run of 5+ in [b, e), keeping its first 3 and last 2.
inline void maskDigits(std::string &s, size_t b, size_t e)
{
    size_t i = b;
    while (i < e) {
        if (!isDigit(s[i])) { ++i; continue; }
        size_t j = i;
        while (j < e && isDigit(s[j])) ++j;
        if (j - i >= 5)
            for (size_t k = i + 3; k < j - 2; ++k) s[k] = '*';
        i = j;
    }
}

inline std::string redactIds(const std::string &in)
{
    std::string s(in);
    for (size_t at = s.find('@'); at != std::string::npos; at = s.find('@', at + 1)) {
        size_t b = at;
        while (b > 0 && (isDigit(s[b - 1]) || s[b - 1] == '-' || s[b - 1] == ':')) --b;
        size_t e = s.find(':', b);
        maskDigits(s, b, e == std::string::npos || e > at ? at : e);
    }
    for (size_t plus = s.find('+'); plus != std::string::npos; plus = s.find('+', plus + 1)) {
        size_t e = plus + 1;
        while (e < s.size() && isDigit(s[e])) ++e;
        maskDigits(s, plus + 1, e);
    }
    size_t i = 0;
    while (i < s.size()) {
        if (!isUpperHex(s[i]) || (i > 0 && isAlnum(s[i - 1]))) { ++i; continue; }
        size_t j = i;
        bool letter = false, digit = false;
        while (j < s.size() && isUpperHex(s[j])) {
            if (isDigit(s[j])) digit = true; else letter = true;
            ++j;
        }
        if (j - i >= 16 && letter && digit && (j == s.size() || !isAlnum(s[j])))
            for (size_t k = i + 4; k < j - 2; ++k) s[k] = '*';
        i = j;
    }
    return s;
}

} // namespace logredact
} // namespace sup
