// The network watch's headers first: netioapi declares its notifications
// only after ws2ipdef, and windows.h (relay.h) must come after winsock2.
#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>

#include "relay.h"

#include <cstdio>

#include "say.h"
#include "wire/protocol.h"
#include "wire/wire.h"

namespace sup {
namespace supd {

namespace {

// One whole frame, or false (malformed: the core reports it as it always has).
bool parse(const std::string &f, wire::Frame *frame)
{
    try {
        wire::FrameBuffer fb;
        fb.append(f.data(), f.size());
        return fb.next(frame);
    } catch (...) {
        return false;
    }
}

// Suspend/Resume follow the app's process, not the session: the phone froze
// or woke the app. Behind the daemon the session stays up, so they are
// answered here and never reach the core (in-process they close the socket).
bool isLifecycle(const wire::Frame &frame)
{
    return frame.type == wire::Type::Suspend || frame.type == wire::Type::Resume;
}

} // namespace

Relay::Relay(const sup_core_config &cfg) : _cfg(cfg), _core(NULL), _appInFront(false) {}

void SUP_CALL Relay::onCore(void *ctx, const unsigned char *frame, unsigned len)
{
    // The core's dispatch thread. A broken or absent link drops the frame.
    Relay *self = static_cast<Relay *>(ctx);
    const std::string f(reinterpret_cast<const char *>(frame), len);
    wire::Frame parsed;
    if (self->onNotify && parse(f, &parsed) && parsed.type == wire::Type::Notify) {
        try {
            wire::Notify n;
            wire::decode(parsed.body, n);
            self->onNotify(n, self->_appInFront);
        } catch (...) {
            // a notification lost; the frame still goes to the app
        }
    }
    self->_pipe.send(f);
}

void WINAPI Relay::onNetwork(void *ctx, void *, int)
{
    // Any change (an address, Wi-Fi back): a shortcut the core ignores unless
    // it is waiting to reconnect (Session::networkUp).
    wire::NetworkChanged up;
    up.up = true;
    static_cast<Relay *>(ctx)->postToCore(wire::encode(0, up));
}

void Relay::postToCore(const std::string &frame)
{
    sup_core_post(_core, reinterpret_cast<const unsigned char *>(frame.data()), (unsigned)frame.size());
}

std::wstring Relay::readAnnounce(const std::wstring &file)
{
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return std::wstring();
    char buf[512];
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf, sizeof buf, &got, NULL);
    CloseHandle(h);
    if (!ok)
        return std::wstring();
    DWORD b = 0, e = got;
    while (b < e && (unsigned char)buf[b] <= ' ') ++b;
    while (e > b && (unsigned char)buf[e - 1] <= ' ') --e;
    if (b == e)
        return std::wstring();
    wchar_t wide[512];
    const int n = MultiByteToWideChar(CP_UTF8, 0, buf + b, (int)(e - b), wide, 512);
    return std::wstring(wide, n > 0 ? n : 0);
}

bool Relay::run(const std::wstring &announceFile, HANDLE stop)
{
    if (sup_core_open(&_cfg, &Relay::onCore, this, &_core) != SUP_OK)
        return false;
    _pipe.onFrame = [this](const std::string &f) {
        wire::Frame frame;
        const bool whole = parse(f, &frame);
        if (whole && isLifecycle(frame)) {
            _pipe.send(wire::encode(frame.reqId, wire::Reply()));
            return;
        }
        if (whole && frame.type == wire::Type::SetForeground) {
            try {
                wire::SetForeground m;
                wire::decode(frame.body, m);
                _appInFront = m.on;
                say("supd: app %s\n", m.on ? "in front" : "away");
            } catch (...) {
            }
        }
        postToCore(f);
    };
    HANDLE netWatch = NULL;
    if (watchNetwork &&
        NotifyIpInterfaceChange(AF_UNSPEC, reinterpret_cast<PIPINTERFACE_CHANGE_CALLBACK>(&Relay::onNetwork), this,
                                FALSE, &netWatch) != NO_ERROR)
        netWatch = NULL;   // no shortcut then: the core retries on its own
    DWORD backoff = kMinBackoffMs;
    bool waiting = false;   // a streak of failed dials: said once
    for (;;) {
        const std::wstring name = readAnnounce(announceFile);
        if (!name.empty() && _pipe.dial(name)) {
            backoff = kMinBackoffMs;
            waiting = false;
            say("supd: app connected\n");
            HANDLE wait[2] = { stop, _pipe.brokenEvent() };
            if (WaitForMultipleObjects(2, wait, FALSE, INFINITE) == WAIT_OBJECT_0)
                break;
            _pipe.close();
            _appInFront = false;
            say("supd: app gone\n");
            // The app may have died in front: for the core it is away now. A
            // live app says SetForeground(true) again when it reconnects.
            // reqId 0: no app request has it, its Reply is ignored.
            wire::SetForeground away;
            away.on = false;
            const std::string f = wire::encode(0, away);
            sup_core_post(_core, reinterpret_cast<const unsigned char *>(f.data()), (unsigned)f.size());
            continue;          // the app usually re-serves at once
        }
        if (!waiting)
            say("supd: waiting for the app (%s)\n", name.empty() ? "no pipe announced" : "its pipe does not answer");
        waiting = true;
        if (WaitForSingleObject(stop, backoff) == WAIT_OBJECT_0)
            break;
        backoff = backoff * 2 < kMaxBackoffMs ? backoff * 2 : kMaxBackoffMs;
    }
    if (netWatch)
        CancelMibChangeNotify2(netWatch);   // waits for a running callback: none after this
    _pipe.close();             // joins the reader: no sup_core_post after this
    sup_core_close(_core);     // after it, no onCore either
    _core = NULL;
    return true;
}

} // namespace supd
} // namespace sup
