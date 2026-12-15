// ---------------------------------------------------------------------------
// Unified logging: logcat, an optional script-controlled file sink, a bounded
// in-memory history ring (log.history) and push listeners (log.on_log).
//
// Every engine module logs through these macros (no per-file TAG/LOGx
// boilerplate). When a script opens a log file with log.set_file(path),
// all UnityLua output is appended to that file as well (or instead, when
// also_logcat = false) - including log.* / print() output from scripts and
// script error reports.
//
// File line format:  "2026-12-16 14:03:05.123 [I][UnityLua] message"
// ---------------------------------------------------------------------------
#pragma once

#include <android/log.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ule::log {

// Open (append) `path` as the log file. Returns false when the file cannot
// be opened. `alsoLogcat` keeps mirroring every line to logcat.
bool SetFile(const char* path, bool alsoLogcat);

// Close the current log file (if any). Logging continues to logcat.
void CloseFile();

bool FileOpen();

// Path of the open log file ("" when none). Returns BY VALUE: the internal
// buffer is owned by the sink and swapped under its mutex, so a `const char*`
// returned after releasing the lock could dangle.
std::string FilePath();

bool AlsoLogcat();

// Core writers (thread-safe). `Write` formats printf-style; `WriteLine`
// takes an already formatted message (used by the Lua bindings, which
// format with Lua values). Every written line is also copied into the
// history ring and delivered to the registered listeners.
__attribute__((format(printf, 2, 3)))
void Write(int prio, const char* fmt, ...);
void WriteLine(int prio, const char* line);

// Level letter for file lines: V/D/I/W/E.
const char* LevelLetter(int prio);

// --- in-memory history (bounded, thread-safe) -------------------------------
//
// A fixed-size ring of recent lines so scripts (e.g. a local WebUI console)
// can read what happened before they attached. `limit` caps the number of
// returned lines (oldest-first).
std::vector<std::string> History(size_t limit);

// --- push listeners ----------------------------------------------------------
//
// on_log(fn) registers fn(level_letter, message) to be invoked for every
// log line (from any thread). Returns a listener id for off_log(id), or 0
// when listeners are disabled (re-entrant logging) or at capacity.
// A listener that logs is safe: its own output is not re-delivered.
using LogListener = std::function<void(char level, const std::string& message)>;
uint64_t AddListener(LogListener fn);
bool RemoveListener(uint64_t id);
// drop every listener (hot-reload teardown: script listeners hold Lua refs
// into the dying state and must never be invoked afterwards)
void ClearListeners();

} // namespace ule::log

// ---------------------------------------------------------------------------
// Engine-side logging macros (single definition for the whole project)
// ---------------------------------------------------------------------------
#define ULE_LOG_TAG "UnityLua"

#define LOGV(...) ::ule::log::Write(ANDROID_LOG_VERBOSE, __VA_ARGS__)
#define LOGD(...) ::ule::log::Write(ANDROID_LOG_DEBUG,    __VA_ARGS__)
#define LOGI(...) ::ule::log::Write(ANDROID_LOG_INFO,     __VA_ARGS__)
#define LOGW(...) ::ule::log::Write(ANDROID_LOG_WARN,     __VA_ARGS__)
#define LOGE(...) ::ule::log::Write(ANDROID_LOG_ERROR,    __VA_ARGS__)
