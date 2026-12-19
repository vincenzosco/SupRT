#include "toaster.h"

#include <windows.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>

#include <chrono>
#include <cstdio>

#include "say.h"
#include "toastinfo.h"
#include "toasttag.h"

namespace sup {
namespace supd {

namespace {

// Windows.Data.Xml.Dom / Windows.UI.Notifications, only the slots used; the
// order of each vtable is the winmd's.
struct IXmlDocumentIO : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE LoadXml(HSTRING xml) = 0;
};
struct IXmlDocument : public IInspectable {};
struct IToastNotification : public IInspectable {};
struct IToastNotification2 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE put_Tag(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Tag(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Group(HSTRING value) = 0;
};
struct IToastNotificationFactory : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateToastNotification(IXmlDocument *content, IToastNotification **value) = 0;
};
struct IToastNotifier : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Show(IToastNotification *n) = 0;
};
struct IToastNotificationManagerStatics : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateToastNotifier(IToastNotifier **result) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateToastNotifierWithId(HSTRING applicationId, IToastNotifier **result) = 0;
};

const GUID IID_IXmlDocumentIO = {0x6cd0e74e, 0xee65, 0x4489, {0x9e, 0xbf, 0xca, 0x43, 0xe8, 0x7b, 0xa6, 0x37}};
const GUID IID_IXmlDocument = {0xf7f3a506, 0x1e87, 0x42d6, {0xbc, 0xfb, 0xb8, 0xc8, 0x09, 0xfa, 0x54, 0x94}};
const GUID IID_IToastNotification2 = {0x9dfb9fd1, 0x143a, 0x490e, {0x90, 0xbf, 0xb9, 0xfb, 0xa7, 0x13, 0x2d, 0xe7}};
const GUID IID_IToastNotificationFactory = {0x04124b20, 0x82c6, 0x4229, {0xb1, 0x09, 0xfd, 0x9e, 0xd4, 0x66, 0x2b, 0x53}};
const GUID IID_IToastNotificationManagerStatics = {0x50ac103f, 0xd235, 0x4598, {0xbb, 0xef, 0x98, 0xfe, 0x4d, 0x1a, 0x3a, 0xd4}};

// An HSTRING for the length of a call.
class HStr {
public:
    explicit HStr(const std::wstring &s) : _h(NULL) { WindowsCreateString(s.c_str(), (UINT32)s.size(), &_h); }
    ~HStr() { WindowsDeleteString(_h); }
    operator HSTRING() const { return _h; }

private:
    HStr(const HStr &);
    HStr &operator=(const HStr &);
    HSTRING _h;
};

template <class T> void release(T *&p)
{
    if (p) p->Release();
    p = NULL;
}

void report(const char *step, HRESULT hr)
{
    if (FAILED(hr)) say("supd: toast %s failed: 0x%08lx\n", step, (unsigned long)hr);
}

} // namespace

Toaster::Toaster(const std::wstring &aumid) : _aumid(aumid), _stop(false)
{
    if (!_aumid.empty()) _thread = std::thread([this] { loop(); });
}

Toaster::~Toaster()
{
    {
        std::lock_guard<std::mutex> lk(_m);
        _stop = true;
    }
    _cv.notify_all();
    if (_thread.joinable()) _thread.join();
}

void Toaster::show(const std::string &jid, const std::string &title, const std::string &body)
{
    if (_aumid.empty()) return;
    Job j;
    j.jid = jid;
    j.title = title;
    j.body = body;
    {
        std::lock_guard<std::mutex> lk(_m);
        _jobs.push_back(j);
    }
    _cv.notify_all();
}

void Toaster::loop()
{
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    report("RoInitialize", hr);
    if (FAILED(hr)) return;

    IToastNotificationFactory *factory = NULL;
    IToastNotificationManagerStatics *manager = NULL;
    IToastNotifier *notifier = NULL;
    bool waiting = false;  // a streak of failed tries: said once

    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(_m);
            _cv.wait(lk, [this] { return _stop || !_jobs.empty(); });
            if (_stop) break;
            j = _jobs.front();
        }
        // Got when a toast first needs them, and again after a failed show: at
        // boot SCM starts this service before the notification platform, and
        // the notifier then fails with WPN_E_PLATFORM_UNAVAILABLE (0x803e0105,
        // seen on a Lumia 930) - got once at start, every toast until the next
        // restart was dropped. The toast waits meanwhile, tried every 5 s.
        HRESULT got = S_OK;
        if (!factory)
            got = RoGetActivationFactory(HStr(L"Windows.UI.Notifications.ToastNotification"),
                                         IID_IToastNotificationFactory, (void **)&factory);
        if (SUCCEEDED(got) && !manager)
            got = RoGetActivationFactory(HStr(L"Windows.UI.Notifications.ToastNotificationManager"),
                                         IID_IToastNotificationManagerStatics, (void **)&manager);
        if (SUCCEEDED(got) && !notifier) got = manager->CreateToastNotifierWithId(HStr(_aumid), &notifier);
        if (FAILED(got)) {
            if (!waiting) say("supd: toast waits: notifier 0x%08lx, tried every 5 s\n", (unsigned long)got);
            waiting = true;
            std::unique_lock<std::mutex> lk(_m);
            _cv.wait_for(lk, std::chrono::seconds(5), [this] { return _stop; });
            continue;
        }
        if (waiting) say("supd: toast notifier ready\n");
        waiting = false;
        {
            std::lock_guard<std::mutex> lk(_m);
            _jobs.pop_front();
        }
        const std::wstring tag = toast::tagFor(j.jid);
        IInspectable *inspectable = NULL;
        IXmlDocumentIO *io = NULL;
        IXmlDocument *doc = NULL;
        IToastNotification *toast = NULL;
        IToastNotification2 *toast2 = NULL;
        hr = RoActivateInstance(HStr(L"Windows.Data.Xml.Dom.XmlDocument"), &inspectable);
        if (SUCCEEDED(hr)) hr = inspectable->QueryInterface(IID_IXmlDocumentIO, (void **)&io);
        if (SUCCEEDED(hr)) hr = io->LoadXml(HStr(toastXml(j.title, j.body, j.jid)));
        if (SUCCEEDED(hr)) hr = io->QueryInterface(IID_IXmlDocument, (void **)&doc);
        if (SUCCEEDED(hr)) hr = factory->CreateToastNotification(doc, &toast);
        if (SUCCEEDED(hr) && SUCCEEDED(toast->QueryInterface(IID_IToastNotification2, (void **)&toast2))) {
            toast2->put_Tag(HStr(tag));    // a newer message replaces its chat's toast
            toast2->put_Group(HStr(toast::kGroup));
        }
        if (SUCCEEDED(hr)) hr = notifier->Show(toast);
        report("show", hr);
        if (SUCCEEDED(hr)) say("supd: toast shown, tag %ls\n", tag.c_str());
        else release(notifier);  // the platform went away (restarted): got anew for the next toast
        release(toast2);
        release(toast);
        release(doc);
        release(io);
        release(inspectable);
    }

    release(notifier);
    release(manager);
    release(factory);
    RoUninitialize();
}

} // namespace supd
} // namespace sup
