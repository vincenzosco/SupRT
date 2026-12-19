// Categorised debug trace (Sup's log, from MeeTube's MLOG). A category is on
// when the spec selects it: "1" | "all", or a list like "db,ipc".
//
// SupRT: no Qt and no environment. The spec is sup_core_config.log_categories,
// else the file <data>\debug (as Sup's ~/.sup/debug for a daemon upstart
// started); lines go to <data>\logs\core.log - stamped (ms), with the thread's
// name (no thread names in the OS before Windows 10, spec §5.2), rotated to
// core.log.1 past 1 MB (spec §11) - and to the debugger (OutputDebugString).
// SUP_LOG / SUP_WARN keep Sup's form: `SUP_LOG("db") << "a" << n;` with a space
// between items, as qDebug() put one.
#pragma once
#include <sstream>
#include <string>
#include <string_view>

namespace sup {

// Before any thread logs (CoreHost, after paths::init): where core.log goes
// and which categories are on ("" = read <data>\debug).
namespace log {
void init(const std::string &logDir, const std::string &categories);
}

bool logEnabled(const char *category);
// Pure predicate behind logEnabled(), for tests.
bool debugSpecEnables(const std::string &spec, const char *category);

// One line: built by <<, written whole when it goes out of scope.
class LogLine {
public:
    LogLine(const char *category, bool warning) : category_(category), warning_(warning) { os_ << std::boolalpha; }
    ~LogLine();
    LogLine(const LogLine &) = delete;
    LogLine &operator=(const LogLine &) = delete;

    template <class T>
    LogLine &operator<<(const T &v)
    {
        if (!first_) os_ << ' ';
        first_ = false;
        os_ << v;
        return *this;
    }

private:
    const char *category_;
    bool warning_;
    bool first_ = true;
    std::ostringstream os_;
};

} // namespace sup

// SUP_LOG("db") << … — `cat` must be a string literal; args are not evaluated when off.
#define SUP_LOG(cat) if (!::sup::logEnabled(cat)) {} else ::sup::LogLine(cat, false)
// Always-on warning line.
#define SUP_WARN(cat) ::sup::LogLine(cat, true)
// SupRT: always-on line that is no warning - the timings of a connection and of the sends and downloads,
// which have to be in a Release build's core.log (SUP_LOG there is off unless <data>/debug names the category).
// A few lines per connection or transfer, never per message.
#define SUP_NOTE(cat) ::sup::LogLine(cat, false)
