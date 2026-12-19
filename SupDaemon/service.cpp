#include "service.h"

#include <windows.h>

#include <cstdio>

#include "say.h"

namespace sup {
namespace supd {

const wchar_t *const kServiceName = L"SupBackground";
static const wchar_t *const kConsoleStopEvent = L"Global\\SupRT.supd.stop";

// ----- pure helpers (host-tested) -----------------------------------------

std::string cleanArg(const char *s)
{
    std::string a(s ? s : "");
    size_t b = 0, e = a.size();
    while (b < e && (unsigned char)a[b] <= ' ')
        ++b;
    while (e > b && (unsigned char)a[e - 1] <= ' ')
        --e;
    return a.substr(b, e - b);
}

Verb parseVerb(const std::string &v)
{
    if (v.empty()) return Verb::None;
    if (v == "install") return Verb::Install;
    if (v == "start") return Verb::Start;
    if (v == "stop") return Verb::Stop;
    if (v == "status") return Verb::Status;
    if (v == "remove") return Verb::Remove;
    if (v == "console") return Verb::Console;
    if (v == "run") return Verb::Run;
    if (v == "version") return Verb::Version;
    return Verb::Unknown;
}

std::wstring widen(const std::string &s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, NULL, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n) MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, &w[0], n);
    return w;
}

std::wstring serviceCommandLine(const std::wstring &image, const std::wstring &dataDir)
{
    return L"\"" + image + L"\" run \"" + dataDir + L"\"";
}

std::wstring fuseFile(const std::wstring &dataDir)
{
    return dataDir + L"\\supd.fuse";
}

std::wstring blockedFile(const std::wstring &dataDir)
{
    return dataDir + L"\\supd.blocked";
}

// ----- SCM lifecycle (device) ---------------------------------------------

namespace {

// Started with the phone, supd put some Lumias into a boot loop (supd.cpp
// guardedRelay says more); delayed, it did not.
void delayStart(SC_HANDLE svc)
{
    SERVICE_DELAYED_AUTO_START_INFO info = { TRUE };
    if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &info))
        printf("no delayed start: %lu\n", GetLastError());
}

SC_HANDLE openService(DWORD access)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) { printf("no service manager: %lu\n", GetLastError()); return NULL; }
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, access);
    if (!svc) printf("not installed: %lu\n", GetLastError());
    CloseServiceHandle(scm);
    return svc;
}

} // namespace

int doInstall(const std::string &dataDir, const std::string &image)
{
    wchar_t self[MAX_PATH];
    const std::wstring exe = image.empty() ? (GetModuleFileNameW(NULL, self, MAX_PATH), std::wstring(self))
                                           : widen(image);
    if (!image.empty() && GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        printf("install failed: no such image: %lu\n", GetLastError());
        return 1;
    }
    const std::wstring data = widen(dataDir);
    const DWORD attr = data.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(data.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        printf("install failed: no such data folder (supd install <LocalState\\sup> [image])\n");
        return 1;
    }
    const std::wstring path = serviceCommandLine(exe, data);
    DeleteFileW(fuseFile(data).c_str());   // installed again: the user wants it tried again
    DeleteFileW(blockedFile(data).c_str());
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) { printf("no service manager: %lu\n", GetLastError()); return 1; }
    SC_HANDLE svc = CreateServiceW(scm, kServiceName, kServiceName, SERVICE_ALL_ACCESS,
                                   SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                                   SERVICE_ERROR_NORMAL, path.c_str(), NULL, NULL, NULL, NULL, NULL);
    if (svc) {
        printf("installed: %ls -> %ls\n", kServiceName, path.c_str());
        delayStart(svc);
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return 0;
    }
    if (GetLastError() == ERROR_SERVICE_EXISTS) {
        svc = OpenServiceW(scm, kServiceName, SERVICE_CHANGE_CONFIG);
        if (svc) {
            ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
                                 path.c_str(), NULL, NULL, NULL, NULL, NULL, NULL);
            printf("already installed; image refreshed -> %ls\n", path.c_str());
            delayStart(svc);
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
        return 0;
    }
    printf("install failed: %lu\n", GetLastError());
    CloseServiceHandle(scm);
    return 1;
}

int doStart()
{
    SC_HANDLE svc = openService(SERVICE_START);
    if (!svc) return 1;
    int rc = 0;
    if (!StartServiceW(svc, 0, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_SERVICE_ALREADY_RUNNING) printf("already running\n");
        else { printf("start failed: %lu\n", e); rc = 1; }
    } else {
        printf("start ok\n");
    }
    CloseServiceHandle(svc);
    return rc;
}

HANDLE createConsoleStop()
{
    HANDLE e = CreateEventW(NULL, TRUE, FALSE, kConsoleStopEvent);
    if (e) ResetEvent(e);  // a stop left set by a racing `supd stop` is not ours
    return e;
}

bool signalConsoleStop()
{
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, kConsoleStopEvent);
    if (!e) return false;
    const bool ok = SetEvent(e) != FALSE;
    CloseHandle(e);
    return ok;
}

int doStop()
{
    const bool console = signalConsoleStop();
    if (console) printf("console stop requested\n");
    SC_HANDLE svc = openService(SERVICE_STOP);
    if (!svc) return console ? 0 : 1;
    SERVICE_STATUS ss;
    if (!ControlService(svc, SERVICE_CONTROL_STOP, &ss)) {
        // Not running is no failure when it was the console that ran.
        if (!console || GetLastError() != ERROR_SERVICE_NOT_ACTIVE) printf("stop failed: %lu\n", GetLastError());
    } else {
        printf("stop requested\n");
    }
    CloseServiceHandle(svc);
    return 0;
}

int doStatus()
{
    SC_HANDLE svc = openService(SERVICE_QUERY_STATUS);
    if (!svc) return 1;   // openService already printed why (not installed)
    SERVICE_STATUS ss;
    if (!QueryServiceStatus(svc, &ss)) printf("status failed: %lu\n", GetLastError());
    else printf("state=%lu\n", ss.dwCurrentState);
    CloseServiceHandle(svc);
    return 0;
}

int doRemove()
{
    SC_HANDLE svc = openService(DELETE);
    if (!svc) return 1;
    if (!DeleteService(svc)) printf("remove failed: %lu\n", GetLastError());
    else printf("removed\n");
    CloseServiceHandle(svc);
    return 0;
}

// ----- the service body --------------------------------------------------------

namespace {

SERVICE_STATUS_HANDLE g_statusHandle;
SERVICE_STATUS g_status;
HANDLE g_stopEvent;
std::function<void(HANDLE)> g_body;

void setState(DWORD state)
{
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    // Shutdown too: the core then closes cleanly, and supd.log shows whether a
    // phone sends it at all (a restart on a Lumia did not clear the fuse).
    g_status.dwControlsAccepted = (state == SERVICE_RUNNING) ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    g_status.dwWin32ExitCode = NO_ERROR;
    g_status.dwWaitHint = 3000;
    SetServiceStatus(g_statusHandle, &g_status);
}

DWORD WINAPI ctrlHandler(DWORD ctrl, DWORD, LPVOID, LPVOID)
{
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        say("supd: %s asked\n", ctrl == SERVICE_CONTROL_SHUTDOWN ? "shutdown" : "stop");
        setState(SERVICE_STOP_PENDING);
        SetEvent(g_stopEvent);
        return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

void WINAPI serviceEntry(DWORD, LPWSTR *)
{
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ctrlHandler, NULL);
    if (!g_statusHandle) return;
    g_stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    setState(SERVICE_RUNNING);
    g_body(g_stopEvent);
    setState(SERVICE_STOPPED);
    CloseHandle(g_stopEvent);
}

} // namespace

void runService(const std::function<void(HANDLE stop)> &body)
{
    g_body = body;
    SERVICE_TABLE_ENTRYW table[] = {
        { const_cast<LPWSTR>(kServiceName), serviceEntry },
        { NULL, NULL }
    };
    if (!StartServiceCtrlDispatcherW(table))
        printf("not started as a service: %lu\n", GetLastError());
}

} // namespace supd
} // namespace sup
