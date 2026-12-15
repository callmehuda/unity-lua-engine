// ---------------------------------------------------------------------------
// Unified logging: logcat and an optional script-controlled file sink.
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

namespace ule::log {

// Open (append) `path` as the log file. Returns false when the file cannot
// be opened. `alsoLogcat` keeps mirroring every line to logcat.
bool SetFile(const char* path, bool alsoLogcat);

// Close the current log file (if any). Logging continues to logcat.
void CloseFile();

bool FileOpen();
const char* FilePath();      // "" when no file is open
bool AlsoLogcat();

// Core writers (thread-safe). `Write` formats printf-style; `WriteLine`
// takes an already formatted message (used by the Lua bindings, which
// format with Lua values).
__attribute__((format(printf, 2, 3)))
void Write(int prio, const char* fmt, ...);
void WriteLine(int prio, const char* line);

// Level letter for file lines: V/D/I/W/E.
const char* LevelLetter(int prio);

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
