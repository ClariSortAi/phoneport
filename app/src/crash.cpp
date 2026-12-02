#include "crash.h"

#include <windows.h>
#include <dbghelp.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "settings.h"
#include "version.h"

namespace crash {
namespace {

constexpr size_t kReportsKept = 5;

std::atomic<bool> g_handling{false};
bool g_interactive = true;
// Fixed at install time: a failing process should allocate as little as it can.
wchar_t g_directory[MAX_PATH] = L"";
wchar_t g_appDataDir[MAX_PATH] = L"";

struct Report {
    EXCEPTION_POINTERS* exception;
    DWORD threadId;
    const char* reason;
    HANDLE started;
};

// Paths go into the log as UTF-8, so a profile folder outside ASCII does not cut the line short.
void Narrow(const wchar_t* text, char* out, int size) {
    if (!WideCharToMultiByte(CP_UTF8, 0, text, -1, out, size, nullptr, nullptr)) {
        out[0] = 0;
    }
}

// Describes where the failure happened as module+offset, which stays meaningful
// across runs even though the load address changes.
void DescribeAddress(const void* address, char* text, size_t size) {
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH] = L"";
    if (address &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(address), &module) &&
        GetModuleFileNameW(module, path, ARRAYSIZE(path))) {
        const wchar_t* name = wcsrchr(path, L'\\');
        char module8[MAX_PATH * 3];
        Narrow(name ? name + 1 : path, module8, sizeof(module8));
        snprintf(text, size, "%s+0x%llX", module8,
                 static_cast<unsigned long long>(static_cast<const char*>(address) - reinterpret_cast<const char*>(module)));
    } else {
        snprintf(text, size, "%p", address);
    }
}

// Runs on its own thread: the failing thread may have no stack left, and a
// dialog must not pump messages for the windows of a thread that has failed.
DWORD WINAPI WriteReport(LPVOID parameter) {
    const Report& report = *static_cast<const Report*>(parameter);
    if (report.started) SetEvent(report.started);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t path[MAX_PATH] = L"";
    _snwprintf_s(path, ARRAYSIZE(path), _TRUNCATE, L"%ls\\PhonePort-%hs-%04d%02d%02d-%02d%02d%02d.dmp", g_directory,
                 APP_VERSION_STRING, now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);

    bool written = false;
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION info{report.threadId, report.exception, FALSE};
        // Thread stacks and the module list, without the heap: small enough to
        // send, and it leaves out most of what the program had in memory.
        const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
        written = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                                    report.exception ? &info : nullptr, nullptr, nullptr) != FALSE;
        CloseHandle(file);
        if (!written) DeleteFileW(path);
    }

    char where[900] = "";
    char line[2000];
    char path8[MAX_PATH * 3];
    Narrow(path, path8, sizeof(path8));
    if (report.exception && report.exception->ExceptionRecord) {
        DescribeAddress(report.exception->ExceptionRecord->ExceptionAddress, where, sizeof(where));
        snprintf(line, sizeof(line), "[CRASH] %s: exception 0x%08lX at %s on thread %lu; report %s: %s", report.reason,
                 report.exception->ExceptionRecord->ExceptionCode, where, report.threadId,
                 written ? "saved" : "could not be saved", path8);
    } else {
        snprintf(line, sizeof(line), "[CRASH] %s on thread %lu; report %s: %s", report.reason, report.threadId,
                 written ? "saved" : "could not be saved", path8);
    }
    applog::Emergency(line);

    if (g_interactive) {
        const wchar_t* openFolder = written ? g_directory : g_appDataDir;
        wchar_t text[900] = L"";
        if (written) {
            _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE,
                         L"PhonePort has stopped working.\n\n"
                         L"A crash report was saved in:\n%ls\n\n"
                         L"Start PhonePort again to continue. If this keeps happening, send the newest .dmp file "
                         L"from that folder, together with debug.txt from the folder above it, when you report the "
                         L"problem.\n\nOpen the folder now?",
                         g_directory);
        } else {
            _snwprintf_s(text, ARRAYSIZE(text), _TRUNCATE,
                         L"PhonePort has stopped working, and a crash report could not be saved.\n\n"
                         L"Start PhonePort again to continue. The log is in:\n%ls\n\nOpen that folder now?",
                         g_appDataDir);
        }
        if (MessageBoxW(nullptr, text, L"PhonePort", MB_YESNO | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST) == IDYES &&
            openFolder[0] != L'\0') {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            ShellExecuteW(nullptr, L"open", openFolder, nullptr, nullptr, SW_SHOWNORMAL);
            if (SUCCEEDED(hr)) CoUninitialize();
        }
    }
    return 0;
}

void Handle(EXCEPTION_POINTERS* exception, const char* reason) {
    if (g_handling.exchange(true)) {
        // Another thread is already reporting; a second failure adds nothing.
        Sleep(INFINITE);
    }
    HANDLE started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Report report{exception, GetCurrentThreadId(), reason, started};
    HANDLE thread = CreateThread(nullptr, 0, WriteReport, &report, 0, nullptr);
    if (thread) {
        // If this thread crashed while holding the Windows loader lock, the helper
        // thread blocks in LdrInitializeThunk and never signals `started`. Bound that
        // wait so the process does not hang invisibly forever.
        const bool entered = !started || WaitForSingleObject(started, 5000) == WAIT_OBJECT_0;
        if (entered) {
            WaitForSingleObject(thread, g_interactive ? INFINITE : 25000);
        } else {
            char fallback[512];
            snprintf(fallback, sizeof(fallback), "[CRASH] %s on thread %lu (report thread blocked, likely loader lock)",
                     reason, report.threadId);
            applog::Emergency(fallback);
        }
        CloseHandle(thread);
    } else {
        char fallback[512];
        snprintf(fallback, sizeof(fallback), "[CRASH] %s on thread %lu (could not start report thread, error %lu)",
                 reason, report.threadId, GetLastError());
        applog::Emergency(fallback);
    }
    if (started) CloseHandle(started);
}

LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* exception) {
    Handle(exception, "unhandled exception");
    // Let Windows record the failure in the Event Log and end the process.
    return EXCEPTION_CONTINUE_SEARCH;
}

[[noreturn]] void Fail(const char* reason) {
    CONTEXT context{};
    RtlCaptureContext(&context);
    EXCEPTION_RECORD record{};
    record.ExceptionCode = 0xE0000001u;
#if defined(_M_AMD64)
    record.ExceptionAddress = reinterpret_cast<PVOID>(context.Rip);
#elif defined(_M_ARM64)
    record.ExceptionAddress = reinterpret_cast<PVOID>(context.Pc);
#endif
    EXCEPTION_POINTERS pointers{&record, &context};
    Handle(&pointers, reason);
    TerminateProcess(GetCurrentProcess(), 3);
    for (;;) Sleep(INFINITE);
}

// std::terminate and abort() end here on every thread: an exception that
// escaped a thread, a failed noexcept, a broken invariant in the C runtime.
void OnAbort(int) { Fail("abnormal termination (abort or an uncaught C++ exception)"); }
void OnPureCall() { Fail("pure virtual function call"); }
void OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    Fail("invalid parameter passed to a C runtime function");
}

void RemoveOldReports() {
    struct Entry {
        std::wstring name;
        ULONGLONG written;
    };
    std::vector<Entry> entries;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((std::wstring(g_directory) + L"\\*.dmp").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        entries.push_back({found.cFileName, (static_cast<ULONGLONG>(found.ftLastWriteTime.dwHighDateTime) << 32) |
                                                found.ftLastWriteTime.dwLowDateTime});
    } while (FindNextFileW(search, &found));
    FindClose(search);
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.written > b.written; });
    // Leave room for the next report.
    for (size_t i = kReportsKept - 1; i < entries.size(); ++i) {
        const std::wstring path = std::wstring(g_directory) + L"\\" + entries[i].name;
        if (!DeleteFileW(path.c_str())) LOGW("[CRASH] could not remove old report %ls (error %lu)", path.c_str(), GetLastError());
    }
}

}  // namespace

void Install(bool interactive) {
    g_interactive = interactive;
    const std::wstring appData = AppDataDir();
    if (appData.size() < ARRAYSIZE(g_appDataDir)) {
        wcscpy_s(g_appDataDir, appData.c_str());
    }
    const std::wstring directory = appData + L"\\crashes";
    if (directory.size() >= ARRAYSIZE(g_directory) - 64) {
        LOGW("[CRASH] report folder path is too long; crash reports are off");
        return;
    }
    wcscpy_s(g_directory, directory.c_str());
    if (!CreateDirectoryW(g_directory, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        LOGW("[CRASH] could not create %ls (error %lu); crash reports are off", g_directory, GetLastError());
        return;
    }
    RemoveOldReports();

    SetUnhandledExceptionFilter(OnUnhandledException);
    // abort() would otherwise go straight to Windows without calling the filter above.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, OnAbort);
    _set_purecall_handler(OnPureCall);
    _set_invalid_parameter_handler(OnInvalidParameter);
    // Keep enough stack on the UI thread to start the report after a stack overflow.
    ULONG reserve = 64 * 1024;
    SetThreadStackGuarantee(&reserve);
}

void TestAccessViolation() {
    LOGI("[SELFTEST] deliberate access violation");
    volatile int* nowhere = nullptr;
    *nowhere = 1;
    for (;;) Sleep(INFINITE);
}

void TestTerminate() {
    LOGI("[SELFTEST] deliberate uncaught C++ exception on a worker thread");
    std::thread([] { throw std::runtime_error("deliberate self-test failure"); }).join();
    for (;;) Sleep(INFINITE);
}

}  // namespace crash
