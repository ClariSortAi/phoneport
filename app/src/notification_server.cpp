#include "notification_server.h"

#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "log.h"
#include "notification_store.h"
#include "notification_wire.h"

namespace {

constexpr int kInstances = 4;
constexpr DWORD kReadMs = 2000;    // the whole request must arrive within this
constexpr DWORD kWriteMs = 1500;   // the whole response must leave within this
constexpr DWORD kAckMs = 500;      // then the client's acknowledgement byte, or the pipe disconnects
// While the pipe is being removed, the last answer and its acknowledgement get these instead, so
// Stop stays within about 1 s.
constexpr DWORD kStopWriteMs = 500;
constexpr DWORD kStopAckMs = 300;
constexpr uint64_t kClientCheckMs = 250;  // a waiting request checks this often that its client is still there
constexpr uint64_t kSummaryMs = 5 * 60 * 1000;
constexpr size_t kMaxClientsTracked = 256;

// The same descriptor as the frame pipe (frame_server.cpp): full access for this user only.
PSECURITY_DESCRIPTOR UserOnlySecurity() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return nullptr;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<uint8_t> bytes(size);
    const bool ok = size && GetTokenInformation(token, TokenUser, bytes.data(), size, &size) != FALSE;
    CloseHandle(token);
    if (!ok) return nullptr;
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid, &sid)) return nullptr;
    const std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return nullptr;
    return descriptor;
}

// The client's program file name (no folder), printable ASCII only, for the log.
std::string ImageName(DWORD pid) {
    if (!pid) return "unknown";
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return "unknown";
    wchar_t path[MAX_PATH * 2] = L"";
    DWORD length = ARRAYSIZE(path);
    const bool ok = QueryFullProcessImageNameW(process, 0, path, &length) != FALSE;
    CloseHandle(process);
    if (!ok) return "unknown";
    const std::wstring full(path, length);
    const size_t slash = full.find_last_of(L"\\/");
    const std::wstring file = slash == std::wstring::npos ? full : full.substr(slash + 1);
    std::string name;
    for (wchar_t c : file) {
        if (name.size() >= 64) break;
        name.push_back(c >= 0x20 && c < 0x7F ? static_cast<char>(c) : '?');
    }
    return name.empty() ? "unknown" : name;
}

uint64_t UnixMsNow() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

}  // namespace

struct NotificationServer::Impl {
    std::shared_ptr<NotificationStore> store;
    std::function<bool(unsigned long, unsigned long&)> sessionOf;
    HANDLE stopEvent = nullptr;
    std::atomic<bool> stopping{false};
    std::vector<std::thread> workers;
    unsigned long ownSession = 0;

    // Who used the pipe: counts, process ids and program file names only. Each program name gets
    // at most one "first connection" line per summary period.
    std::mutex statsMutex;
    std::set<DWORD> windowClients;       // client processes since the last summary
    std::set<std::string> windowNames;   // program names already logged since the last summary
    uint64_t requests = 0, refused = 0, left = 0, windowStart = 0;

    // `watchStop`: the stop event ends the wait too. The last answer of a pipe being removed is
    // written without it, so the waiting client still gets it.
    bool Complete(HANDLE pipe, OVERLAPPED& ov, BOOL immediate, DWORD timeout, DWORD* count, bool watchStop = true) {
        if (immediate) return GetOverlappedResult(pipe, &ov, count, FALSE) != FALSE;
        if (GetLastError() != ERROR_IO_PENDING) return false;
        HANDLE events[] = {ov.hEvent, stopEvent};
        if (WaitForMultipleObjects(watchStop ? 2 : 1, events, FALSE, timeout) == WAIT_OBJECT_0)
            return GetOverlappedResult(pipe, &ov, count, FALSE) != FALSE;
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, count, TRUE);  // keep OVERLAPPED alive until the cancellation completes
        return false;
    }

    // Reads or writes exactly `size` bytes before `deadline` (a GetTickCount64 value).
    bool Transfer(HANDLE pipe, OVERLAPPED& ov, bool write, uint8_t* data, size_t size, uint64_t deadline,
                  bool watchStop = true) {
        size_t offset = 0;
        while (offset < size) {
            const uint64_t now = GetTickCount64();
            if (now >= deadline) return false;
            ResetEvent(ov.hEvent);
            DWORD done = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(65536, size - offset));
            const BOOL immediate = write ? WriteFile(pipe, data + offset, chunk, &done, &ov)
                                         : ReadFile(pipe, data + offset, chunk, &done, &ov);
            if (!Complete(pipe, ov, immediate, static_cast<DWORD>(deadline - now), &done, watchStop) || !done) return false;
            offset += done;
        }
        return true;
    }

    // Sends one framed response, then waits for the client's acknowledgement: DisconnectNamedPipe
    // throws away whatever the client has not read yet. Neither step stops for the stop event:
    // while the pipe is being removed they get shorter limits instead.
    void Respond(HANDLE pipe, OVERLAPPED& ov, const std::string& json) {
        std::vector<uint8_t> frame(4 + json.size());
        const uint32_t length = static_cast<uint32_t>(json.size());
        std::memcpy(frame.data(), &length, 4);  // x64 Windows is little-endian
        if (!json.empty()) std::memcpy(frame.data() + 4, json.data(), json.size());
        if (Transfer(pipe, ov, true, frame.data(), frame.size(), GetTickCount64() + (stopping.load() ? kStopWriteMs : kWriteMs),
                     false)) {
            // The acknowledgement is the last byte the client sends. Bytes before it (a request
            // that was refused before it was read) are skipped.
            const uint64_t deadline = GetTickCount64() + (stopping.load() ? kStopAckMs : kAckMs);
            uint8_t seen[256];
            for (;;) {
                const uint64_t now = GetTickCount64();
                if (now >= deadline) break;
                ResetEvent(ov.hEvent);
                DWORD count = 0;
                if (!Complete(pipe, ov, ReadFile(pipe, seen, sizeof seen, &count, &ov), static_cast<DWORD>(deadline - now), &count, false) ||
                    !count || seen[count - 1] == notify_wire::kAck) break;
            }
        }
        SecureZeroMemory(frame.data(), frame.size());
    }

    void Note(DWORD pid, bool wasRefused) {
        bool summary = false, newClient = false;
        uint64_t sumRequests = 0, sumRefused = 0, sumLeft = 0;
        size_t sumClients = 0;
        const uint64_t now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lock(statsMutex);
            if (now - windowStart >= kSummaryMs) {
                summary = true;
                sumRequests = requests; sumRefused = refused; sumLeft = left; sumClients = windowClients.size();
                requests = refused = left = 0; windowClients.clear(); windowNames.clear(); windowStart = now;
            }
            if (wasRefused) ++refused; else ++requests;
            if (windowClients.size() < kMaxClientsTracked) newClient = windowClients.insert(pid).second;
        }
        if (summary) {
            LOGI("[NOTIFY] pipe: %llu requests from %zu clients in the last 5 minutes; %llu refused; %llu waits ended because the client left",
                 static_cast<unsigned long long>(sumRequests), sumClients, static_cast<unsigned long long>(sumRefused),
                 static_cast<unsigned long long>(sumLeft));
        }
        if (!newClient) return;
        // A script that runs iosctl once a minute is one program, not a new client each time.
        const std::string name = ImageName(pid);
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(statsMutex);
            if (windowNames.size() < kMaxClientsTracked) first = windowNames.insert(name + (wasRefused ? "|refused" : "")).second;
        }
        if (first) {
            LOGI("[NOTIFY] pipe: first connection from pid %lu (%s)%s", static_cast<unsigned long>(pid), name.c_str(),
                 wasRefused ? "; refused: not this Windows session" : "");
        }
    }

    // True while the client still holds its end of the pipe. Any failure counts as gone.
    static bool ClientPresent(HANDLE pipe) {
        DWORD available = 0;
        return PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) != FALSE;
    }

    // A list request with after and wait_ms: waits in steps of at most kClientCheckMs, so a client
    // that has gone (cancelled, closed, killed) frees this instance within that time. Returns as the
    // store's Wait does; `clientLeft` is set when the client went first.
    NotificationPage WaitForChange(HANDLE pipe, const NotificationQuery& q, uint64_t deadline, bool& clientLeft) {
        NotificationPage page = store->Read(q, GetTickCount64());
        if (!page.records.empty() || page.reset || page.gap) return page;
        const NotifyState startState = page.state;
        const std::string startInstance = page.instance;
        for (;;) {
            const uint64_t now = GetTickCount64();
            if (stopping.load() || now >= deadline) return page;
            page = store->Wait(q, (std::min)(deadline, now + kClientCheckMs), stopping);
            if (!page.records.empty() || page.reset || page.gap || page.state != startState ||
                page.instance != startInstance || stopping.load()) {
                return page;
            }
            if (!ClientPresent(pipe)) {
                clientLeft = true;
                return page;
            }
        }
    }

    // The answer while the pipe is being removed (sharing turned off, notifications turned off, the
    // licence ended or the receiver exits): state off, nothing new, the cursor where it was.
    static void TurnIntoOff(NotificationPage& page, const NotificationQuery& q) {
        for (auto& r : page.records) notify::WipeRecordText(r);
        page.records.clear();
        page.state = NotifyState::Off;
        page.gap = false;
        page.more = false;
        // A reset answer stays a reset answer, with its own cursor: the client must not keep the
        // new instance together with a cursor from another list.
        if (q.hasAfter && !page.reset) page.cursor = q.after;
    }

    // Empty when the client left during its wait: there is no one to answer.
    std::string Answer(HANDLE pipe, const notify_wire::Request& request) {
        NotificationQuery q = request.query;
        const bool status = request.op == "status";
        if (status) q.limit = 1;
        bool clientLeft = false;
        NotificationPage page = !status && q.hasAfter && request.waitMs
            ? WaitForChange(pipe, q, GetTickCount64() + request.waitMs, clientLeft)
            : store->Read(q, GetTickCount64());
        if (clientLeft) {
            for (auto& r : page.records) notify::WipeRecordText(r);
            std::lock_guard<std::mutex> lock(statsMutex);
            ++left;
            return std::string();
        }
        if (stopping.load()) TurnIntoOff(page, q);
        if (status) {
            for (auto& r : page.records) notify::WipeRecordText(r);
            page.records.clear();
            page.more = false;
            if (!page.reset) page.cursor = page.head;  // a reset answer keeps the cursor to continue from
        }
        std::string json = notify_wire::PageResponse(page, GetCurrentProcessId(), UnixMsNow(), !q.hasAfter);
        for (auto& r : page.records) notify::WipeRecordText(r);
        return json;
    }

    void Serve(HANDLE pipe, OVERLAPPED& ov) {
        DWORD pid = 0;
        unsigned long session = 0;
        const bool sameSession = GetNamedPipeClientProcessId(pipe, &pid) != FALSE && sessionOf && sessionOf(pid, session) &&
                                 session == ownSession;
        Note(pid, !sameSession);
        // The request is read before any answer, refusals included: the answer then never races
        // the client's own write, and the acknowledgement that follows is the client's last byte.
        const uint64_t deadline = GetTickCount64() + kReadMs;
        uint8_t header[4] = {};
        if (!Transfer(pipe, ov, false, header, 4, deadline)) return;  // the client sent nothing in time, or left
        uint32_t length = 0;
        std::memcpy(&length, header, 4);
        std::vector<uint8_t> body(length <= notify_wire::kMaxRequestBytes ? length : 0);
        if (!body.empty() && !Transfer(pipe, ov, false, body.data(), body.size(), deadline)) return;
        if (!sameSession) {
            Respond(pipe, ov, notify_wire::ErrorResponse("wrong_session", "only programs in this Windows session can read notifications"));
            return;
        }
        if (length > notify_wire::kMaxRequestBytes) {
            Respond(pipe, ov, notify_wire::ErrorResponse("request_too_large", "requests are at most 4096 bytes"));
            return;
        }
        if (length == 0) {
            Respond(pipe, ov, notify_wire::ErrorResponse("bad_request", "the request is empty"));
            return;
        }
        notify_wire::Request request;
        notify_wire::Failure failure;
        if (!notify_wire::ParseRequest(reinterpret_cast<const char*>(body.data()), body.size(), request, failure)) {
            Respond(pipe, ov, notify_wire::ErrorResponse(failure.error, failure.detail));
            return;
        }
        std::string json;
        try {
            json = Answer(pipe, request);
            if (json.empty()) return;  // the client left during its wait; Loop disconnects
        } catch (const std::exception&) {
            // The exception's own text is not logged: nothing here may carry a record's text.
            LOGE("[NOTIFY] pipe: a request from pid %lu failed inside the receiver", static_cast<unsigned long>(pid));
            json = notify_wire::ErrorResponse("internal", "the receiver could not answer this request");
        }
        Respond(pipe, ov, json);
        notify::WipeText(json);
    }

    void Loop(HANDLE pipe) {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event) {
            LOGE("[NOTIFY] pipe: event creation failed (error %lu); one instance is not served", GetLastError());
            CloseHandle(pipe);
            return;
        }
        while (!stopping.load()) {
            OVERLAPPED ov{};
            ov.hEvent = event;
            ResetEvent(event);
            DWORD transferred = 0;
            const BOOL connected = ConnectNamedPipe(pipe, &ov);
            const DWORD connectError = connected ? ERROR_SUCCESS : GetLastError();
            bool ready = connected || connectError == ERROR_PIPE_CONNECTED;
            if (!ready && connectError == ERROR_IO_PENDING) {
                SetLastError(connectError);
                ready = Complete(pipe, ov, FALSE, INFINITE, &transferred);
            }
            if (ready && !stopping.load()) {
                Serve(pipe, ov);
            } else if (!ready && connectError != ERROR_IO_PENDING && connectError != ERROR_NO_DATA) {
                // An unexpected answer from ConnectNamedPipe: do not spin on it.
                WaitForSingleObject(stopEvent, 50);
            }
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(event);
        CloseHandle(pipe);
    }
};

NotificationServer::NotificationServer() : impl_(std::make_unique<Impl>()) {
    impl_->sessionOf = [](unsigned long pid, unsigned long& session) {
        DWORD value = 0;
        if (!ProcessIdToSessionId(pid, &value)) return false;
        session = value;
        return true;
    };
}

NotificationServer::~NotificationServer() { Stop(); }

void NotificationServer::SetSessionLookup(std::function<bool(unsigned long, unsigned long&)> lookup) {
    if (!impl_->workers.empty()) {
        LOGW("[NOTIFY] pipe: the session lookup cannot change while the pipe runs");
        return;
    }
    impl_->sessionOf = std::move(lookup);
}

bool NotificationServer::Running() const { return !impl_->workers.empty(); }

bool NotificationServer::Start(std::shared_ptr<NotificationStore> store) {
    auto& s = *impl_;
    if (!s.workers.empty()) return true;
    if (!store) {
        LOGE("[NOTIFY] pipe: not started: no notification store");
        return false;
    }
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) {
        LOGE("[NOTIFY] pipe: not started: this process's Windows session is unknown (error %lu)", GetLastError());
        return false;
    }
    PSECURITY_DESCRIPTOR security = UserOnlySecurity();
    if (!security) {
        LOGE("[NOTIFY] pipe: not started: the user-only security descriptor failed (error %lu)", GetLastError());
        return false;
    }
    s.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!s.stopEvent) {
        LOGE("[NOTIFY] pipe: not started: event creation failed (error %lu)", GetLastError());
        LocalFree(security);
        return false;
    }
    const DWORD pid = GetCurrentProcessId();
    const std::wstring name = L"\\\\.\\pipe\\AirWindows.Notifications." + std::to_wstring(pid);
    SECURITY_ATTRIBUTES sa{sizeof(sa), security, FALSE};
    std::vector<HANDLE> pipes;
    for (int i = 0; i < kInstances; ++i) {
        // All four exist from the start, so a client that waits does not keep others out.
        const DWORD open = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (i == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        HANDLE pipe = CreateNamedPipeW(name.c_str(), open,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, kInstances, 65536, 4096, 1000, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            for (HANDLE made : pipes) CloseHandle(made);
            LocalFree(security);
            CloseHandle(s.stopEvent);
            s.stopEvent = nullptr;
            LOGE("[NOTIFY] pipe: not started: instance %d of %d could not be created (error %lu)", i + 1, kInstances, error);
            return false;
        }
        pipes.push_back(pipe);
    }
    LocalFree(security);  // each instance keeps its own copy of the descriptor
    s.store = std::move(store);
    s.ownSession = session;
    s.stopping = false;
    {
        std::lock_guard<std::mutex> lock(s.statsMutex);
        s.windowClients.clear(); s.windowNames.clear();
        s.requests = s.refused = s.left = 0; s.windowStart = GetTickCount64();
    }
    size_t started = 0;
    try {
        for (; started < pipes.size(); ++started) {
            HANDLE pipe = pipes[started];
            s.workers.emplace_back([&s, pipe] { s.Loop(pipe); });
        }
    } catch (const std::system_error& error) {
        LOGE("[NOTIFY] pipe: not started: a thread could not start (code %d)", error.code().value());
        for (size_t k = started; k < pipes.size(); ++k) CloseHandle(pipes[k]);
        if (!s.workers.empty()) {
            Stop();
        } else {
            CloseHandle(s.stopEvent);
            s.stopEvent = nullptr;
            s.store.reset();
        }
        return false;
    }
    LOGI("[NOTIFY] pipe: local user-only pipe AirWindows.Notifications.%lu, %d instances", static_cast<unsigned long>(pid), kInstances);
    return true;
}

void NotificationServer::Stop() {
    auto& s = *impl_;
    if (s.workers.empty()) return;
    s.stopping = true;
    SetEvent(s.stopEvent);
    for (auto& worker : s.workers) {
        if (worker.joinable()) worker.join();
    }
    s.workers.clear();
    CloseHandle(s.stopEvent);
    s.stopEvent = nullptr;
    s.store.reset();
    uint64_t requests = 0, refused = 0, left = 0;
    size_t clients = 0;
    {
        std::lock_guard<std::mutex> lock(s.statsMutex);
        requests = s.requests; refused = s.refused; left = s.left; clients = s.windowClients.size();
        s.requests = s.refused = s.left = 0; s.windowClients.clear(); s.windowNames.clear();
    }
    LOGI("[NOTIFY] pipe: removed; %llu requests from %zu clients since the last summary; %llu refused; %llu waits ended because the client left",
         static_cast<unsigned long long>(requests), clients, static_cast<unsigned long long>(refused),
         static_cast<unsigned long long>(left));
}
