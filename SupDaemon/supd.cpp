// supd.exe - the SupRT background daemon (основной спек §14, дизайн
// docs/superpowers/specs/2026-10-27-background-daemon-design.md).
//
// Нативная сервисная запись (llvm-mingw armv7): линкует ту же SupCore.dll по
// C ABI и переправляет кадры между C ABI и именованным каналом, который
// обслуживает приложение (Relay). Живёт ВНЕ папки установки приложения: из неё
// SCM недоступен.
//
// `run <dataDir>` - так его запускает SCM (install регистрирует эту строку).
// `console <dataDir>` - то же реле на переднем плане (отладка через CMD
// Injector), Ctrl+C или `supd stop` останавливают. Остальные глаголы управляют службой.
// Одно ядро на sup.db: именованный мьютекс не пускает второй run/console.
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <psapi.h>

#include <cstdio>
#include <string>
#include <thread>

#include "relay.h"
#include "say.h"
#include "service.h"
#include "sup_core.h"
#include "toaster.h"
#include "toastinfo.h"

using namespace sup::supd;

namespace {

HANDLE g_consoleStop;

BOOL WINAPI onConsoleCtrl(DWORD)
{
    SetEvent(g_consoleStop);
    return TRUE;
}

// SCM gives a service no stdout: supd's lines go to logs\supd.log beside
// core.log. Appended, so the boot that went wrong is still there after the
// next one (one old file kept), and written through to the flash, since a
// phone that resets loses what the file cache held (issue #2).
void openLog(const std::wstring &path)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) && a.nFileSizeLow > (256u << 10))
        MoveFileExW(path.c_str(), (path + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!_wfreopen(path.c_str(), L"a", stdout)) return;
    setvbuf(stdout, NULL, _IONBF, 0);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    const int fd = h == INVALID_HANDLE_VALUE ? -1 : _open_osfhandle((intptr_t)h, _O_APPEND | _O_TEXT);
    if (fd >= 0) {
        _dup2(fd, _fileno(stdout));
        _close(fd);
    } else if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    printf("---- supd %02u-%02u %02u:%02u:%02u, phone up %llu s\n", t.wMonth, t.wDay, t.wHour, t.wMinute,
           t.wSecond, GetTickCount64() / 1000);
}

// cacert.pem ships next to supd.exe (SupCore/out has it beside SupCore.dll).
std::wstring caFileBesideExe()
{
    wchar_t self[MAX_PATH];
    const DWORD n = GetModuleFileNameW(NULL, self, MAX_PATH);
    std::wstring p(self, n);
    const size_t slash = p.find_last_of(L'\\');
    return (slash == std::wstring::npos ? std::wstring() : p.substr(0, slash + 1)) + L"cacert.pem";
}

int relay(const std::wstring &dataDir, HANDLE stop)
{
    HANDLE one = CreateMutexW(NULL, TRUE, L"Global\\SupRT.supd");
    if (!one || GetLastError() == ERROR_ALREADY_EXISTS) {
        say("supd: another daemon already owns sup.db\n");
        if (one) CloseHandle(one);
        return 1;
    }
    const std::wstring ca = caFileBesideExe();
    sup_core_config cfg = {};
    cfg.size = sizeof cfg;
    cfg.data_dir = dataDir.c_str();
    cfg.ca_file = ca.c_str();
    cfg.log_categories = "wa,db,ipc";
    // Toasts while the app is away (дизайн фона §4), under the app the data
    // folder belongs to. Declared before the relay: it outlives every onNotify.
    const std::wstring aumid = aumidFromDataDir(dataDir);
    say("supd: toasts as %ls\n", aumid.empty() ? L"(none: not a package's folder)" : aumid.c_str());
    Toaster toaster(aumid);
    Relay r(cfg);
    r.watchNetwork = true;
    r.onNotify = [&toaster](const sup::wire::Notify &n, bool appInFront) {
        // One line each: why a toast came or did not is otherwise invisible.
        say("supd: notify %s %s, app %s\n", n.jid.c_str(), n.clear ? "clear" : "new",
               appInFront ? "in front: no toast" : "away");
        // A clear is the app's to do (Shared/toasttag.h says why).
        if (!n.clear && !appInFront)
            toaster.show(n.jid, n.title, n.body);
    };
    const bool ok = r.run(dataDir + L"\\ui\\ui.pipe", stop);
    if (!ok) say("supd: core did not open in %ls\n", dataDir.c_str());
    ReleaseMutex(one);
    CloseHandle(one);
    return ok ? 0 : 1;
}

// Started with the phone, supd put some Lumias (930, 735, 1520) into a boot
// loop: a restart at the second logo, again and again, gone with supd.exe
// (issue #2). Why is not known. Started some 2 minutes later (doInstall asks
// SCM for a delayed start) it no longer did; the wait below is for a phone
// that ignores the delay.
// If it comes back, the fuse stops it after one reset: supd.fuse lives while
// the core's first minute after boot runs, and found at start it becomes
// supd.blocked, which keeps supd off until installed again and which the
// app's self-test shows. Only at boot and only for a minute: a restart by
// hand 2 minutes after an install left a longer fuse behind (the shutdown
// control did not clear it) and kept supd off for nothing.
const ULONGLONG kBootSettleMs = 2 * 60 * 1000;
const ULONGLONG kBootStartMs = 10 * 60 * 1000;   // later, it was started by hand
const DWORD kStableMs = 60 * 1000;

// Said at the core's start and then every kMemoryEveryMs: a phone that
// resets may be out of memory.
const DWORD kMemoryEveryMs = 5 * 60 * 1000;

void sayMemory()
{
    PROCESS_MEMORY_COUNTERS pm = {};
    pm.cb = sizeof pm;
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof ms;
    GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm);
    GlobalMemoryStatusEx(&ms);
    say("supd: memory: supd %lu MB (peak %lu), phone %llu of %llu MB free\n",
        (unsigned long)(pm.WorkingSetSize >> 20), (unsigned long)(pm.PeakWorkingSetSize >> 20),
        ms.ullAvailPhys >> 20, ms.ullTotalPhys >> 20);
}

void guardedRelay(const std::wstring &dataDir, HANDLE stop)
{
    const ULONGLONG up = GetTickCount64();
    if (up < kBootSettleMs) {
        say("supd: the core waits %llu s for the phone to boot\n", (kBootSettleMs - up) / 1000);
        if (WaitForSingleObject(stop, (DWORD)(kBootSettleMs - up)) == WAIT_OBJECT_0)
            return;
    }
    const std::wstring fuse = fuseFile(dataDir);
    const std::wstring blocked = blockedFile(dataDir);
    if (GetFileAttributesW(fuse.c_str()) != INVALID_FILE_ATTRIBUTES) {
        MoveFileExW(fuse.c_str(), blocked.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        say("supd: the phone went down while the core started last time (supd.fuse): off until installed again\n");
        return;
    }
    if (GetFileAttributesW(blocked.c_str()) != INVALID_FILE_ATTRIBUTES) {
        say("supd: blocked since a boot went down (supd.blocked): off until installed again\n");
        return;
    }
    bool fused = up < kBootStartMs;
    if (fused) {
        HANDLE f = CreateFileW(fuse.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_WRITE_THROUGH, NULL);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    }
    HANDLE done = CreateEventW(NULL, TRUE, FALSE, NULL);
    std::thread watch([&] {
        HANDLE ends[2] = { stop, done };
        for (;;) {
            const bool ended = WaitForMultipleObjects(2, ends, FALSE, fused ? kStableMs : kMemoryEveryMs) != WAIT_TIMEOUT;
            if (fused) {
                DeleteFileW(fuse.c_str());
                say("supd: fuse cleared\n");
                fused = false;
            }
            if (ended) break;
            sayMemory();
        }
    });
    if (fused) say("supd: the core opens (fuse for %lu s)\n", kStableMs / 1000);
    else say("supd: the core opens (started by hand: no fuse)\n");
    sayMemory();
    relay(dataDir, stop);
    say("supd: the core closed\n");
    SetEvent(done);
    watch.join();
    CloseHandle(done);
}

} // namespace

int main(int argc, char **argv)
{
    const std::string verb = argc >= 2 ? cleanArg(argv[1]) : std::string();
    const std::string arg2 = argc >= 3 ? cleanArg(argv[2]) : std::string();
    switch (parseVerb(verb)) {
    case Verb::Version: printf("supd abi=%u\n", sup_core_abi()); return 0;
    case Verb::Install: return doInstall(arg2, argc >= 4 ? cleanArg(argv[3]) : std::string());
    case Verb::Start:   return doStart();
    case Verb::Stop:    return doStop();
    case Verb::Status:  return doStatus();
    case Verb::Remove:  return doRemove();
    case Verb::Run: {
        const std::wstring dataDir = widen(arg2);
        CreateDirectoryW((dataDir + L"\\logs").c_str(), NULL);
        openLog(dataDir + L"\\logs\\supd.log");
        runService([&dataDir](HANDLE stop) { guardedRelay(dataDir, stop); });
        return 0;
    }
    case Verb::Console: {
        if (arg2.empty()) { printf("supd console <LocalState\\sup>\n"); return 2; }
        // Unbuffered: the console's output often goes to a file on the phone,
        // and a daemon that dies must not take its last lines with it.
        setvbuf(stdout, NULL, _IONBF, 0);
        g_consoleStop = createConsoleStop();  // Ctrl+C sets it, and `supd stop` too
        SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
        const int rc = relay(widen(arg2), g_consoleStop);
        CloseHandle(g_consoleStop);
        return rc;
    }
    default:
        printf("supd: install <LocalState\\sup> [image] | start | stop | status | remove | console <dir> | version\n");
        return 2;
    }
}
