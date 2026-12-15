// ---------------------------------------------------------------------------
// Unified logging implementation (see support/log.hpp).
// ---------------------------------------------------------------------------
#include "log.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>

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

const char* FilePath() {
    Sink& s = S();
    std::lock_guard<std::mutex> g(s.mu);
    return s.path.c_str();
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
    Sink& s = S();
    std::lock_guard<std::mutex> g(s.mu);
    if (s.file) {
        char ts[40];
        Timestamp(ts, sizeof(ts));
        fprintf(s.file, "%s [%s][%s] %s\n", ts, LevelLetter(prio),
                ULE_LOG_TAG, line ? line : "");
        fflush(s.file);
    }
    if (!s.file || s.alsoLogcat)
        __android_log_print(prio, ULE_LOG_TAG, "%s", line ? line : "");
}

void Write(int prio, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    WriteLine(prio, buf);
}

} // namespace ule::log
