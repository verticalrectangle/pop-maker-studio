#include "exit_log.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>

#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

int                      g_log = -1;
std::string              g_running;            // this process's mark, locked while it lives
std::atomic<bool>        g_finished{false};
std::atomic<const char*> g_requested{nullptr};
long                     g_utc_offset = 0;     // localtime() is not safe in a signal handler

// Everything below down to line() runs inside signal handlers: no allocation,
// no locks, no stdio.
struct Text {
    char   s[400];
    size_t n = 0;
    Text& add(const char* t) { while (*t && n < sizeof s) s[n++] = *t++; return *this; }
    Text& num(long v, int width = 1) {
        char d[24]; int k = 0;
        do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v || k < width);
        while (k && n < sizeof s) s[n++] = d[--k];
        return *this;
    }
};

void add_time(Text& t) {
    long now = (long)time(nullptr) + g_utc_offset;
    const long day = now / 86400, sec = now % 86400;
    // Days since 1970 to a date (proleptic Gregorian, years from March).
    const long z = day + 719468, era = z / 146097, doe = z - era * 146097;
    const long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const long d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    t.num(yoe + era * 400 + (m <= 2), 4).add("-").num(m, 2).add("-").num(d, 2).add(" ");
    t.num(sec / 3600, 2).add(":").num(sec / 60 % 60, 2).add(":").num(sec % 60, 2);
}

void line(const char* a, const char* b = "") {
    Text t;
    add_time(t);
    t.add("  pid ").num((long)getpid()).add("  ").add(a).add(b).add("\n");
    if (g_log >= 0) (void)!write(g_log, t.s, t.n);
    (void)!write(STDERR_FILENO, t.s, t.n);
}

const char* signal_name(int s) {
    switch (s) {
        case SIGSEGV: return "SIGSEGV"; case SIGBUS:  return "SIGBUS";
        case SIGILL:  return "SIGILL";  case SIGFPE:  return "SIGFPE";
        case SIGABRT: return "SIGABRT"; case SIGTERM: return "SIGTERM";
        case SIGINT:  return "SIGINT";  case SIGHUP:  return "SIGHUP";
        default:      return "a signal";
    }
}

void on_crash(int s) {          // SA_RESETHAND: the second time the system handles it, with a core dump
    line("crashed: ", signal_name(s));
    void* frames[40];
    const int n = backtrace(frames, 40);
    if (g_log >= 0) backtrace_symbols_fd(frames, n, g_log);
    unlink(g_running.c_str());  // explained: not for the next start to report
    raise(s);
}

void on_request(int s) {        // SA_RESETHAND: asking twice ends the app at once
    g_requested.store(signal_name(s));
    line("asked to close by ", signal_name(s));
}

[[noreturn]] void on_terminate() {
    if (auto e = std::current_exception()) {
        try { std::rethrow_exception(e); }
        catch (const std::exception& x) { line("uncaught exception: ", x.what()); }
        catch (...) { line("uncaught exception"); }
    }
    std::abort();
}

void handle(int s, void (*f)(int)) {
    struct sigaction now{};
    if (sigaction(s, nullptr, &now) == 0 && now.sa_handler == SIG_IGN) return;   // nohup and the like
    struct sigaction a{};
    a.sa_handler = f;
    a.sa_flags   = SA_RESETHAND | SA_ONSTACK;
    sigemptyset(&a.sa_mask);
    sigaction(s, &a, nullptr);
}

} // namespace

void exit_log_line(const char* text) { line(text); }
const char* exit_log_requested() { return g_requested.load(); }

void exit_log_finish() {
    g_finished.store(true);
    unlink(g_running.c_str());
}

void exit_log_start(const std::string& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(dir, ec);
    const time_t now = time(nullptr);
    struct tm local{};
    localtime_r(&now, &local);
    g_utc_offset = local.tm_gmtoff;

    const std::string path = dir + "/exit.log";
    if (fs::file_size(path, ec) > 256 * 1024 && !ec) fs::rename(path, path + ".old", ec);
    g_log = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);

    // A mark nobody holds a lock on belongs to a run that never got to its end.
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("running-", 0) != 0) continue;
        const int fd = open(it->path().c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            line("an earlier run was killed from outside (out of memory, or power lost): pid ", name.c_str() + 8);
            unlink(it->path().c_str());
        }
        close(fd);
    }
    g_running = dir + "/running-" + std::to_string((long)getpid());
    const int mark = open(g_running.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (mark >= 0) flock(mark, LOCK_EX | LOCK_NB);   // held until the process is gone

    void* warm[4];
    backtrace(warm, 4);         // the first call loads a library, which a handler must not
    static char stack[64 * 1024];
    stack_t alt{};
    alt.ss_sp   = stack;
    alt.ss_size = sizeof stack;
    sigaltstack(&alt, nullptr);
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) handle(s, on_crash);
    for (int s : {SIGTERM, SIGINT, SIGHUP}) handle(s, on_request);
    std::set_terminate(on_terminate);
    // A library that calls exit() skips our closing: Xlib does when its server goes away.
    atexit([] {
        if (g_finished.load()) return;
        line("exit() was called before the app had closed");
        unlink(g_running.c_str());
    });
}
