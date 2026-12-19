#include "log/log.h"

#include <windows.h>

#include <fcntl.h>
#include <io.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>

#include "logredact.h"
#include "paths.h"
#include "threading/thread.h"

namespace sup {

bool debugSpecEnables(const std::string &spec, const char *category)
{
    if (spec == "1" || spec == "all") return true;
    const std::string want(category);
    std::string tok;
    for (size_t i = 0; i <= spec.size(); ++i) {
        const char c = i < spec.size() ? spec[i] : ',';
        if (c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!tok.empty() && tok == want) return true;
            tok.clear();
        } else {
            tok += c;
        }
    }
    return false;
}

namespace {

// Written once by log::init before any other thread runs; read-only after.
std::string g_spec;
std::filesystem::path g_logPath;
std::mutex g_logMutex;
FILE *g_logFile = nullptr;
const long kMaxLog = 1 << 20;

std::string stamp()
{
    using namespace std::chrono;
    const auto now = system_clock::now();
    const std::time_t t = system_clock::to_time_t(now);
    const int ms = static_cast<int>(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
    std::tm tm = {};
    localtime_s(&tm, &t);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%02d-%02d %02d:%02d:%02d.%03d ", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                  tm.tm_sec, ms);
    return buf;
}

std::wstring wide(const std::string &utf8)
{
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &w[0], static_cast<int>(w.size()));
    return w;
}

// Written through to the flash: a phone that resets (supd looped some phones'
// boot, issue #2) loses what the file cache held, and the last lines say why.
FILE *openLog(const std::filesystem::path &p)
{
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_APPEND | _O_BINARY);
    if (fd < 0) {
        CloseHandle(h);
        return nullptr;
    }
    FILE *f = _fdopen(fd, "ab");
    if (!f) _close(fd);
    return f;
}

void write(const std::string &line)
{
    OutputDebugStringW(wide(line + "\n").c_str());
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (!g_logFile) return;
    // The debugger has the line whole; the file is shared (Shared/logredact.h).
    std::fprintf(g_logFile, "%s%s\n", stamp().c_str(), logredact::redactIds(line).c_str());
    std::fflush(g_logFile);
    if (std::ftell(g_logFile) > kMaxLog) {  // keep one old file
        std::fclose(g_logFile);
        std::error_code ec;
        std::filesystem::rename(g_logPath, std::filesystem::path(g_logPath).concat(L".1"), ec);
        g_logFile = openLog(g_logPath);
    }
}

} // namespace

namespace log {

void init(const std::string &logDir, const std::string &categories)
{
    g_spec = categories;
    if (g_spec.empty()) {
        std::ifstream f(paths::fsPath(paths::dataDir() + "/debug"));
        std::getline(f, g_spec, '\0');
        const size_t a = g_spec.find_first_not_of(" \t\r\n");
        const size_t b = g_spec.find_last_not_of(" \t\r\n");
        g_spec = a == std::string::npos ? std::string() : g_spec.substr(a, b - a + 1);  // Sup's trimmed()
    }
    std::error_code ec;
    std::filesystem::create_directories(paths::fsPath(logDir), ec);
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logFile) std::fclose(g_logFile);
    g_logPath = paths::fsPath(logDir + "/core.log");
    g_logFile = openLog(g_logPath);
}

} // namespace log

bool logEnabled(const char *category)
{
    return debugSpecEnables(g_spec, category);
}

LogLine::~LogLine()
{
    std::string line = std::string("[") + threadName() + "] ";
    if (warning_) line += "WARN ";
    line += std::string("[") + category_ + "] " + os_.str();
    write(line);
}

} // namespace sup
