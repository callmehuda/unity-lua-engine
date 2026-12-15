// ---------------------------------------------------------------------------
// Unified logging implementation (see support/log.hpp).
//
// Thread-safety notes:
//   * the sink (file + path + alsoLogcat) has its own mutex; FilePath()
//     copies the path under that mutex and returns it by value
//   * the history ring and the listener set share a second mutex; neither
//     operation takes the sink mutex, and no listener is invoked while any
//     log mutex is held (so a listener may call log.* without deadlocking;
//     its own output is simply not re-delivered - see the re-entrancy flag)
// ---------------------------------------------------------------------------
#include "log.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <unordered_map>

namespace ule::log {
namespace {

struct Sink {
    std::mutex mu;
    FILE* file{};
    std::string path;
    bool alsoLogcat{true};
};
Sink& S() {
    static Sink sink;
    return sink;
}

void Timestamp(char* buf, size_t cap) {
    using clock = std::chrono::system_clock;
    auto now = clock::now();
    std::time_t t = clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch()).count() % 1000;
    struct tm tmv{};
    localtime_r(&t, &tmv);
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int) ms);
}

// --- history ring + listeners ----------------------------------------------
//
// Bounded ring: 512 lines, 400 chars kept per line. That is plenty for a
// WebUI console tail and keeps the worst case at ~200 KB.
constexpr size_t kHistoryLines = 512;
constexpr size_t kHistoryLineCap = 400;
constexpr size_t kMaxListeners = 16;

struct HistoryState {
    std::mutex mu;
    std::vector<std::string> ring;   // oldest .. newest, size <= kHistoryLines
    std::unordered_map<uint64_t, LogListener> listeners;
    uint64_t nextListenerId{1};
    bool listenersFullLogged{false};
};
HistoryState& H() {
    static HistoryState h;
    return h;
}

// Re-entrancy guard: a listener that logs must not be re-invoked for its own
// output (infinite recursion otherwise).
thread_local int t_inListenerDepth = 0;

struct ListenerScope {
    bool active;
    explicit ListenerScope(bool engage) : active(engage) {
        if (active) ++t_inListenerDepth;
    }
    ~ListenerScope() { if (active) --t_inListenerDepth; }
};

void AppendHistory(const char* line) {
    HistoryState& h = H();
    std::lock_guard<std::mutex> g(h.mu);
    if (h.ring.size() >= kHistoryLines) h.ring.erase(h.ring.begin());
    h.ring.emplace_back(line ? line : "");
    std::string& s = h.ring.back();
    if (s.size() > kHistoryLineCap) s.resize(kHistoryLineCap);
}

void DeliverListeners(int prio, const char* line) {
    if (t_inListenerDepth > 0) return;   // listener logging: skip delivery
    HistoryState& h = H();
    std::vector<LogListener> toCall;
    {
        std::lock_guard<std::mutex> g(h.mu);
        toCall.reserve(h.listeners.size());
        for (auto& [_, fn] : h.listeners) toCall.push_back(fn);
    }
    if (toCall.empty()) return;
    ListenerScope scope(true);
    char lvl = *LevelLetter(prio);
    const std::string msg(line ? line : "");
    for (auto& fn : toCall) {
        try {
            fn(lvl, msg);
        } catch (...) {
            // a broken listener must not take the engine down
        }
    }
}

} // namespace

bool SetFile(const char* path, bool alsoLogcat) {
    if (!path || !*path) return false;
    Sink& s = S();
    std::lock_guard<std::mutex> g(s.mu);
    if (s.file) { fclose(s.file); s.file = nullptr; }
    s.path.clear();
    FILE* f = fopen(path, "a");
    if (!f) return false;
    s.file = f;
    s.path = path;
    s.alsoLogcat = alsoLogcat;
    char ts[40];
    Timestamp(ts, sizeof(ts));
    fprintf(f, "%s [I][%s] --- log file opened (%s) ---\n",
            ts, ULE_LOG_TAG, path);
    fflush(f);
    return true;
}

void CloseFile() {
    Sink& s = S();
    std::lock_guard<std::mutex> g(s.mu);
    if (s.file) fclose(s.file);
    s.file = nullptr;
    s.path.clear();
}

bool FileOpen() {
    Sink& s = S();
    std::lock_guard<std::mutex> g(s.mu);
    return s.file != nullptr;
}

std::string FilePath() {
    Sink& s = S();
    std::lock_guard<std::mutex> g(s.mu);
    return s.path;
}

bool AlsoLogcat() {
    Sink& s = S();
    std::lock_guard<std::mutex> g(s.mu);
    return s.alsoLogcat;
}

const char* LevelLetter(int prio) {
    switch (prio) {
        case ANDROID_LOG_VERBOSE: return "V";
        case ANDROID_LOG_DEBUG:    return "D";
        case ANDROID_LOG_INFO:     return "I";
        case ANDROID_LOG_WARN:     return "W";
        case ANDROID_LOG_ERROR:    return "E";
        default:                   return "?";
    }
}

void WriteLine(int prio, const char* line) {
    const char* msg = line ? line : "";
    {
        Sink& s = S();
        std::lock_guard<std::mutex> g(s.mu);
        if (s.file) {
            char ts[40];
            Timestamp(ts, sizeof(ts));
            fprintf(s.file, "%s [%s][%s] %s\n", ts, LevelLetter(prio),
                    ULE_LOG_TAG, msg);
            fflush(s.file);
        }
        if (!s.file || s.alsoLogcat)
            __android_log_print(prio, ULE_LOG_TAG, "%s", msg);
    }
    AppendHistory(msg);
    DeliverListeners(prio, msg);
}

void Write(int prio, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    WriteLine(prio, buf);
}

// ---------------------------------------------------------------------------
// History + listeners
// ---------------------------------------------------------------------------

std::vector<std::string> History(size_t limit) {
    HistoryState& h = H();
    std::lock_guard<std::mutex> g(h.mu);
    size_t n = h.ring.size();
    if (limit == 0 || limit > n) limit = n;
    return std::vector<std::string>(h.ring.end() - (std::ptrdiff_t) limit,
                                    h.ring.end());
}

uint64_t AddListener(LogListener fn) {
    if (!fn) return 0;
    HistoryState& h = H();
    std::lock_guard<std::mutex> g(h.mu);
    if (h.listeners.size() >= kMaxListeners) return 0;
    uint64_t id = h.nextListenerId++;
    h.listeners.emplace(id, std::move(fn));
    return id;
}

bool RemoveListener(uint64_t id) {
    HistoryState& h = H();
    std::lock_guard<std::mutex> g(h.mu);
    return h.listeners.erase(id) > 0;
}

void ClearListeners() {
    HistoryState& h = H();
    std::lock_guard<std::mutex> g(h.mu);
    h.listeners.clear();
}

} // namespace ule::log
