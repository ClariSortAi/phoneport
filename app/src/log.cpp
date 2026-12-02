#include "log.h"

#include <windows.h>

#include <atomic>
#include <clocale>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace applog {
namespace {

// Start a fresh file once the old one passes this size, so the log cannot grow without bound.
constexpr long long kMaxLogBytes = 4 * 1024 * 1024;
constexpr ULONGLONG kReopenBackoffMs = 5000;

// Heap-allocated and intentionally immortal: detached shutdown threads (e.g. a
// Store license thread timed out at close or a cancelled WinRT callback) may
// still log while CRT statics are tearing down.
struct LogState {
    std::mutex mutex;
    FILE* file = nullptr;
    std::wstring path;
    std::atomic<bool> closed{false};
    ULONGLONG lastReopenAttempt = 0;
};

LogState& State() {
    static LogState* const state = new LogState();
    return *state;
}

// Wide strings (%ls) are written as UTF-8. With the default "C" locale a
// receiver, phone or folder name outside ASCII would cut the line short.
// Null on a Windows version without UTF-8 locales, where the default is used.
_locale_t Utf8Locale() {
    static const _locale_t locale = _create_locale(LC_CTYPE, ".UTF8");
    return locale;
}

// debug.txt -> debug.old.txt
std::wstring PreviousPath(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
        return path + L".old";
    }
    return path.substr(0, dot) + L".old" + path.substr(dot);
}

// Opens a fresh log and keeps the full one as the previous file, so the events
// that led up to a problem survive the rotation. If the full file cannot be
// moved (another program holds it open) it is emptied instead. Mutex held,
// file closed.
void OpenFresh(LogState& state) {
    const bool kept = MoveFileExW(state.path.c_str(), PreviousPath(state.path).c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    state.file = _wfsopen(state.path.c_str(), kept ? L"a" : L"w", _SH_DENYNO);
}

void Format(char* line, size_t size, const char* level, const char* message) {
    SYSTEMTIME now;
    GetLocalTime(&now);
    snprintf(line, size, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] [%s] %s\n",
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
             level, message);
}

void AppendRawWin32(const std::wstring& path, const char* line) {
    if (path.empty()) return;
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    CloseHandle(file);
}

}  // namespace

void Init(const std::wstring& path) {
    LogState& state = State();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.file) {
        fclose(state.file);
        state.file = nullptr;
    }
    state.path = path;
    state.closed.store(false, std::memory_order_release);
    state.lastReopenAttempt = 0;

    WIN32_FILE_ATTRIBUTE_DATA info{};
    bool full = false;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
        const long long size = (static_cast<long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        full = size > kMaxLogBytes;
    }
    if (full) {
        OpenFresh(state);
    } else {
        state.file = _wfsopen(path.c_str(), L"a", _SH_DENYNO);
    }
    if (!state.file) OutputDebugStringW((L"[applog] could not open " + path + L"\n").c_str());
}

void Shutdown() {
    LogState& state = State();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.closed.store(true, std::memory_order_release);
    if (state.file) {
        fclose(state.file);
        state.file = nullptr;
    }
}

const std::wstring& Path() {
    return State().path;
}

void Write(const char* level, const char* fmt, ...) {
    LogState& state = State();
    if (state.closed.load(std::memory_order_acquire)) {
        return;
    }

    char message[2048];
    message[0] = '\0';
    va_list args;
    va_start(args, fmt);
    int written = -1;
    if (const _locale_t utf8 = Utf8Locale()) {
        // Not the _s form: that one ends the program on a line it cannot format.
        written = _vsnprintf_l(message, sizeof(message) - 1, fmt, utf8, args);
        message[sizeof(message) - 1] = '\0';
    } else {
        written = vsnprintf(message, sizeof(message), fmt, args);
    }
    va_end(args);
    if (written < 0 && message[0] == '\0') {
        strcpy_s(message, "[log format error]");
    }

    char line[2200];
    Format(line, sizeof(line), level, message);

    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.closed.load(std::memory_order_acquire)) {
        return;
    }
    if (!state.file && !state.path.empty()) {
        const ULONGLONG now = GetTickCount64();
        if (now - state.lastReopenAttempt >= kReopenBackoffMs) {
            state.lastReopenAttempt = now;
            state.file = _wfsopen(state.path.c_str(), L"a", _SH_DENYNO);
        }
    }
    if (state.file && _ftelli64(state.file) > kMaxLogBytes) {
        fclose(state.file);
        state.file = nullptr;
        OpenFresh(state);
        if (!state.file) {
            state.lastReopenAttempt = GetTickCount64();
            OutputDebugStringA("[applog] could not reopen the log after rotation\n");
        }
    }
    if (state.file) {
        fputs(line, state.file);
        fflush(state.file);
    }
    OutputDebugStringA(line);
}

void Emergency(const char* message) {
    LogState& state = State();
    char line[2200];
    Format(line, sizeof(line), "FATAL", message);
    // The failing thread may hold the log mutex or CRT FILE lock; never block on it
    // and never touch CRT FILE* without holding the mutex.
    if (state.mutex.try_lock()) {
        if (state.file) {
            fputs(line, state.file);
            fflush(state.file);
        } else {
            AppendRawWin32(state.path, line);
        }
        state.mutex.unlock();
    } else {
        AppendRawWin32(state.path, line);
    }
    OutputDebugStringA(line);
}

}  // namespace applog
