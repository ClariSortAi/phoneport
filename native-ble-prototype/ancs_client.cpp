// ANCS reader: the only code that talks to the iPhone's notification service. See ancs_client.h.
// State machine: design-A section 5 with the contracts-A addendum (consent_needed until the first
// event, re-subscribe schedule, one uncached service lookup that is kept and closed once).
#include "ancs_client.h"
#include "ancs_session_logic.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace winrt;
using namespace Windows::Devices::Bluetooth;
using namespace Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace Windows::Storage::Streams;
using ancs::GattOutcome;
using ancs::InputBusy;
using ancs::StepError;
using ancs::StopRequested;
using ancs::TargetChanged;
using ancs::WaitInterrupt;

namespace {
// Apple ANCS specification, Appendix.
const guid kAncsService{0x7905F431, 0xB5CE, 0x4E99, {0xA4, 0x0F, 0x4B, 0x1E, 0x12, 0x2D, 0x00, 0xD0}};
const guid kNotificationSource{0x9FBF120D, 0x6301, 0x42D9, {0x8C, 0x58, 0x25, 0xE6, 0x99, 0xA2, 0x1D, 0xBD}};
const guid kControlPoint{0x69D1D8F3, 0x45E1, 0x49A8, {0x98, 0x21, 0x9B, 0xBD, 0xFD, 0xAA, 0xD9, 0xD9}};
const guid kDataSource{0x22EAC6E9, 0x24D6, 0x4BB5, {0xBE, 0x44, 0xB3, 0x6A, 0xCE, 0x7C, 0x7B, 0xFB}};

constexpr uint64_t kSettleMs = 3000;          // after the input link is up, before the first lookup
constexpr uint32_t kDeviceTimeoutMs = 3000;   // BluetoothLEDevice::FromIdAsync, as Inspect()
constexpr uint32_t kLookupTimeoutMs = 5000;   // service and characteristic lookups, OpenAsync
constexpr uint32_t kWriteTimeoutMs = 3000;    // CCCD and Control Point writes
constexpr uint32_t kTeardownWriteMs = 1000;   // CCCD None at teardown; two fit in Stop's 3 s
constexpr uint64_t kServicesDebounceMs = 1000;
constexpr uint64_t kCounterLogEveryMs = 10000;
constexpr unsigned kMaxTimeoutLines = 10, kMaxRequestFailureLines = 10;
constexpr size_t kInboxMax = 1024, kChunkMax = 1024;
constexpr uint32_t kFailHr = 0x80004005;      // E_FAIL
constexpr uint32_t kClosedHr = 0x80000013;    // RO_E_CLOSED

enum class InKind : uint8_t { NotificationSource, DataSource, Link, Services };

struct InItem {
    uint64_t gen = 0;
    InKind kind = InKind::Link;
    std::vector<uint8_t> bytes;
};

void WipeItems(std::deque<InItem>& items) {
    for (auto& item : items) ancs::Wipe(item.bytes.data(), item.bytes.size());
    items.clear();
}

std::string Hex32(uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08x", v);
    return text;
}

std::string Hex8(uint8_t v) {
    char text[8];
    std::snprintf(text, sizeof text, "0x%02X", static_cast<unsigned>(v));
    return text;
}

std::string SafeFingerprint(const std::string& fp) {
    if (fp.size() != 16) return "unknown";
    for (char c : fp) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) return "unknown";
    }
    return fp;
}

GattOutcome Outcome(GattCommunicationStatus s) {
    switch (s) {
    case GattCommunicationStatus::Unreachable: return GattOutcome::Unreachable;
    case GattCommunicationStatus::ProtocolError: return GattOutcome::ProtocolError;
    case GattCommunicationStatus::AccessDenied: return GattOutcome::AccessDenied;
    default: return GattOutcome::Failed;
    }
}

uint8_t AttError(Windows::Foundation::IReference<uint8_t> const& error) {
    return error ? error.Value() : uint8_t(0);
}

std::string StatusText(GattCommunicationStatus s, uint8_t att) {
    switch (s) {
    case GattCommunicationStatus::Success: return "Success";
    case GattCommunicationStatus::Unreachable: return "Unreachable";
    case GattCommunicationStatus::ProtocolError: return "ProtocolError(" + Hex8(att) + ")";
    case GattCommunicationStatus::AccessDenied: return "AccessDenied";
    default: return "Status(" + std::to_string(static_cast<int>(s)) + ")";
    }
}

const char* OpenStatusName(GattOpenStatus s) {
    switch (s) {
    case GattOpenStatus::Success: return "Success";
    case GattOpenStatus::AlreadyOpened: return "AlreadyOpened";
    case GattOpenStatus::NotFound: return "NotFound";
    case GattOpenStatus::SharingViolation: return "SharingViolation";
    case GattOpenStatus::AccessDenied: return "AccessDenied";
    default: return "Unspecified";
    }
}

IBuffer MakeBuffer(const std::vector<uint8_t>& bytes) {
    DataWriter writer;
    writer.WriteBytes(bytes);
    return writer.DetachBuffer();
}
}  // namespace

struct AncsClient::Impl : std::enable_shared_from_this<Impl> {
    Impl(std::shared_ptr<NotificationStore> s, LogFn l)
        : store(std::move(s)), log(std::move(l)), wake(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
    ~Impl() {
        if (wake) CloseHandle(wake);
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    std::shared_ptr<NotificationStore> store;
    LogFn log;
    // Auto-reset: set by Stop and by a change of target, so a Bluetooth step that is waiting
    // looks at the stop flag and the target at once.
    HANDLE wake = nullptr;

    // Leaf lock: guards the inbox, the target and the exit flag. Nothing is called while held.
    mutable std::mutex m;
    std::condition_variable cv, exitCv;
    std::deque<InItem> inbox;
    std::wstring targetId;
    std::string targetFp;
    uint64_t targetVersion = 0;
    bool exited = false;

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> generation{0};  // events from another generation are dropped
    std::shared_ptr<const std::atomic<bool>> busy;  // std::atomic_load / std::atomic_store only
    std::atomic<uint32_t> dropped{0}, handlerErrors{0}, lastHandlerHr{0};

    void Log(const char* level, const std::string& line) const {
        try {
            if (log) log(level, line);
        } catch (...) {
            OutputDebugStringA("[NOTIFY] the log callback threw; line not written\n");
        }
    }

    // Called from Bluetooth event threads: copies and queues, never blocks on Bluetooth.
    void Push(uint64_t gen, InKind kind, std::vector<uint8_t> bytes) {
        {
            std::lock_guard<std::mutex> lock(m);
            if (stop.load() || gen != generation.load()) {
                ancs::Wipe(bytes.data(), bytes.size());
                return;
            }
            if (inbox.size() >= kInboxMax) {
                ancs::Wipe(bytes.data(), bytes.size());
                ++dropped;
                return;
            }
            inbox.push_back(InItem{gen, kind, std::move(bytes)});
        }
        cv.notify_one();
    }

    void HandlerFailed(uint32_t hr) {
        ++handlerErrors;
        lastHandlerHr = hr;
    }

    void RunWorker();
};

namespace {

// Owns every WinRT object of the reader. Lives on the worker thread's stack.
class Worker {
 public:
    explicit Worker(AncsClient::Impl& impl) : s_(impl), session_(*impl.store) {}
    ~Worker() { session_.End(); }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    void Run();

 private:
    enum class Phase { Idle, Waiting, Open };

    // One wait per operation (ancs::AwaitOperation sets Completed once). An interruptible wait
    // ends early on Stop (StopRequested) or a change of target (TargetChanged); a teardown write
    // is not interruptible. On a timeout, a stop or a change of target the operation is cancelled.
    template <typename Op>
    auto Await(Op const& op, uint32_t timeoutMs, const char* what, bool interruptible = true) {
        stage_ = what;  // names the step if GetResults throws
        return ancs::AwaitOperation(
            op, timeoutMs, what, interruptible ? s_.wake : nullptr, [this] { return Interrupted(); },
            [this, &op, what] {
                try {
                    op.Cancel();
                } catch (hresult_error const& e) {
                    s_.Log("W", Prefix() + std::string(what) + ": cancel failed (hr=" +
                                    Hex32(static_cast<uint32_t>(e.code())) + ")");
                }
            });
    }

    WaitInterrupt Interrupted() const {
        if (s_.stop.load()) return WaitInterrupt::Stop;
        std::lock_guard<std::mutex> lock(s_.m);
        return s_.targetVersion != version_ ? WaitInterrupt::TargetChanged : WaitInterrupt::None;
    }

    std::string Prefix() const { return "[NOTIFY] " + fp_ + ": "; }
    bool Busy() const {
        const std::shared_ptr<const std::atomic<bool>> flag = std::atomic_load(&s_.busy);
        return flag && flag->load();
    }
    // Before each radio step of a lookup, subscribe or re-subscribe: input that started gives the
    // attempt up (it stays due) before the step, never in the middle of one.
    void CheckBusy(const char* step) const {
        if (Busy()) {
            InputBusy busy;
            busy.step = step;
            throw busy;
        }
    }
    void LogPaused(const char* what, const InputBusy& b);
    bool Connected();
    uint64_t WaitMs(uint64_t now) const;

    void ChangeTarget(std::wstring id, std::string fp, uint64_t version);
    void Handle(const InItem& item);
    void Step();
    void OpenAll();
    void OpenLink();
    GattCharacteristic FindCharacteristic(const guid& uuid, const char* what);
    void Register(GattCharacteristic const& ch, InKind kind, event_token& token);
    std::string WriteCccd(GattCharacteristic const& ch, GattClientCharacteristicConfigurationDescriptorValue value,
                          const char* what, uint32_t timeoutMs, bool interruptible, GattOutcome& outcome, uint8_t& att);
    void Subscribe(std::string& statuses);
    void Resubscribe(const ancs::ResubscribeStep& step);
    void SendRequest(std::vector<uint8_t>& request);
    void CheckServices();
    void LinkDropped();
    std::string Teardown(bool writeNone);
    void ReleaseLinkObjects();
    void Fail(const StepError& e);
    void ReportCounters(uint64_t now);

    AncsClient::Impl& s_;
    ancs::AncsSession session_;
    ancs::ReaderBackoff backoff_;

    std::wstring id_;
    std::string fp_ = "none";
    uint64_t version_ = 0;
    Phase phase_ = Phase::Idle;
    uint64_t retryAt_ = 0;

    BluetoothLEDevice device_{nullptr};
    event_token connectionToken_{}, servicesToken_{};
    GattDeviceService service_{nullptr};
    GattCharacteristic ns_{nullptr}, cp_{nullptr}, ds_{nullptr};
    event_token nsToken_{}, dsToken_{};
    uint64_t gen_ = 0;
    uint16_t serviceHandle_ = 0;
    uint16_t pdu_ = 0;
    bool opened_ = false;  // service_ was opened (OpenAsync) in this link session
    // Each CCCD that may be set to Notify on the phone: set before a Notify write, cleared by a
    // write that the phone refused and by a None write that succeeded. Teardown writes None to each.
    bool nsSubscribed_ = false, dsSubscribed_ = false;
    bool sessionBegun_ = false, caughtUpLogged_ = false;
    bool pauseLogged_ = false;       // one "paused for input" line per attempt
    bool stepInterrupted_ = false;   // a change of target ended a step that was waiting
    unsigned resumeAttempt_ = 0;     // the re-subscribe attempt that input interrupted, if any
    bool resumeReopened_ = false;    // and its full reopen is already done
    uint64_t servicesCheckAt_ = 0;
    unsigned timeoutLines_ = 0, requestFailureLines_ = 0;
    uint32_t loggedDropped_ = 0, loggedHandlerErrors_ = 0;
    uint64_t countersLoggedAt_ = 0;
    const char* stage_ = "reader step";  // fixed text: the last Bluetooth step started
};

bool Worker::Connected() {
    if (!device_) return false;
    try {
        return device_.ConnectionStatus() == BluetoothConnectionStatus::Connected;
    } catch (hresult_error const& e) {
        s_.Log("W", Prefix() + "connection status unreadable (hr=" + Hex32(static_cast<uint32_t>(e.code())) +
                        "); treated as not connected");
        return false;
    }
}

uint64_t Worker::WaitMs(uint64_t now) const {
    switch (phase_) {
    case Phase::Open: return 100;  // fetch pacing, timeouts and the re-subscribe schedule
    case Phase::Waiting: return retryAt_ > now ? (retryAt_ - now < 1000 ? retryAt_ - now : 1000) : 50;
    default: return 1000;
    }
}

void Worker::Run() {
    try {
        init_apartment(apartment_type::multi_threaded);
    } catch (hresult_error const& e) {
        const uint32_t hr = static_cast<uint32_t>(e.code());
        s_.Log("E", "[NOTIFY] COM could not start on the reader thread (hr=" + Hex32(hr) + "); state error");
        s_.store->SetState(NotifyState::Error, hr);
        std::unique_lock<std::mutex> lock(s_.m);
        s_.cv.wait(lock, [this] { return s_.stop.load(); });
        WipeItems(s_.inbox);
        return;
    }
    s_.Log("I", "[NOTIFY] reader started; no phone yet");
    for (;;) {
        std::deque<InItem> items;
        bool stop = false, changed = false;
        std::wstring newId;
        std::string newFp;
        uint64_t newVersion = 0;
        {
            std::unique_lock<std::mutex> lock(s_.m);
            if (s_.inbox.empty() && !s_.stop.load() && s_.targetVersion == version_)
                s_.cv.wait_for(lock, std::chrono::milliseconds(WaitMs(GetTickCount64())));
            stop = s_.stop.load();
            items.swap(s_.inbox);
            if (s_.targetVersion != version_) {
                changed = true;
                newId = s_.targetId;
                newFp = s_.targetFp;
                newVersion = s_.targetVersion;
            }
        }
        if (stop) {
            WipeItems(items);
            ancs::Wipe(&newId[0], newId.size() * sizeof(wchar_t));
            break;
        }
        bool stopNow = false;
        stage_ = "reader step";
        try {
            if (changed) ChangeTarget(std::move(newId), std::move(newFp), newVersion);
            for (const auto& item : items) Handle(item);
            WipeItems(items);
            Step();
        } catch (StopRequested const&) {
            stopNow = true;
        } catch (TargetChanged const&) {
            stepInterrupted_ = true;  // the next pass ends this session and says so in its log line
        } catch (StepError const& e) {
            Fail(e);
        } catch (hresult_error const& e) {
            StepError error;
            error.hr = static_cast<uint32_t>(e.code());
            error.outcome = error.hr == kClosedHr ? GattOutcome::Closed : GattOutcome::Failed;
            error.step = stage_;
            Fail(error);
        } catch (std::exception const&) {
            StepError error;
            error.hr = kFailHr;
            error.step = stage_;
            error.detail = std::string(stage_) + " C++ exception";
            Fail(error);
        } catch (...) {
            StepError error;
            error.hr = kFailHr;
            error.step = stage_;
            error.detail = std::string(stage_) + " unknown exception";
            Fail(error);
        }
        WipeItems(items);
        if (stopNow) break;
        ReportCounters(GetTickCount64());
    }
    const bool hadLink = device_ || sessionBegun_;
    std::string text;
    try {
        text = Teardown(true);
    } catch (...) {
        text = "; teardown raised an exception";
    }
    try {
        s_.store->Reset();
        s_.store->SetState(NotifyState::Off);
    } catch (...) {
        s_.Log("W", "[NOTIFY] store reset at stop raised an exception");
    }
    s_.Log("I", std::string("[NOTIFY] reader stopped") + (hadLink ? " (" + fp_ + ")" : "") + text);
    {
        std::lock_guard<std::mutex> lock(s_.m);
        WipeItems(s_.inbox);
    }
}

void Worker::ChangeTarget(std::wstring id, std::string fp, uint64_t version) {
    const bool hadLink = device_ || sessionBegun_ || phase_ != Phase::Idle;
    if (hadLink) {
        const std::string text = Teardown(true);
        s_.Log("I", Prefix() + (id.empty() ? "phone no longer selected or its input link is down; state no_phone"
                                           : "another phone selected") +
                        (stepInterrupted_ ? "; the Bluetooth step under way was interrupted" : "") + text);
    }
    stepInterrupted_ = false;
    if (!id_.empty()) ancs::Wipe(&id_[0], id_.size() * sizeof(wchar_t));
    id_ = std::move(id);
    fp_ = id_.empty() ? std::string("none") : SafeFingerprint(fp);
    version_ = version;
    backoff_.Reset();
    if (id_.empty()) {
        phase_ = Phase::Idle;
        s_.store->SetState(NotifyState::NoPhone);
        return;
    }
    phase_ = Phase::Waiting;
    retryAt_ = GetTickCount64() + kSettleMs;
    s_.store->SetState(NotifyState::Starting);
    s_.Log("I", Prefix() + "phone selected with its input link up; state starting; first lookup in 3 s");
}

void Worker::Handle(const InItem& item) {
    if (item.gen != gen_ || gen_ == 0) return;  // from released objects
    const uint64_t now = GetTickCount64();
    switch (item.kind) {
    case InKind::NotificationSource: {
        // An event that was already on its way when a re-subscribe unsubscribed (and input then
        // paused that re-subscribe) must not end the schedule: the phone would stay unsubscribed
        // while the state said active. It is dropped; the phone replays it on the new subscription.
        if (phase_ != Phase::Open || !nsSubscribed_ || !dsSubscribed_) return;
        const unsigned attempts = session_.Resubscribe().Attempts();
        const auto result = session_.OnNotificationSource(item.bytes.data(), item.bytes.size(), now);
        if (result.first) {
            backoff_.Reset();
            s_.store->SetState(NotifyState::Active);
            s_.Log("I", Prefix() + "active; first event after " + std::to_string(attempts) + " re-subscribes");
        }
        return;
    }
    case InKind::DataSource:
        if (phase_ == Phase::Open && dsSubscribed_) session_.OnDataSource(item.bytes.data(), item.bytes.size(), now);
        return;
    case InKind::Link:
        if (device_ && !Connected()) LinkDropped();
        return;
    case InKind::Services:
        if (phase_ == Phase::Open && !servicesCheckAt_) servicesCheckAt_ = now + kServicesDebounceMs;
        return;
    }
}

void Worker::Step() {
    const uint64_t now = GetTickCount64();
    if (phase_ == Phase::Waiting) {
        if (now >= retryAt_ && !Busy()) {
            try {
                OpenAll();
            } catch (InputBusy const& b) {
                LogPaused("lookup", b);  // retryAt_ is unchanged: due again when input stops
            }
        }
        return;
    }
    if (phase_ != Phase::Open) return;
    // Input interrupted a full reopen after the objects were released: there is no device to ask
    // about the link and nothing to fetch with. The re-subscribe attempt (due again) reopens them.
    const bool reopening = !device_ || !service_ || !cp_;
    if (!reopening) {
        if (servicesCheckAt_ && now >= servicesCheckAt_) {
            servicesCheckAt_ = 0;
            CheckServices();
            if (phase_ != Phase::Open) return;
        }
        if (!Connected()) {
            LinkDropped();
            return;
        }
    }
    if (session_.Tick(now)) {
        if (timeoutLines_ < kMaxTimeoutLines) {
            ++timeoutLines_;
            s_.Log("W", Prefix() + "attribute reply timed out after 3 s; published without text (" +
                            std::to_string(session_.ReplyCounters().timeouts) + " this session)");
        }
    }
    const bool busy = Busy();
    if (session_.Resubscribe().Due(now, busy)) {
        const ancs::ResubscribeStep step = session_.Resubscribe().Take(now);
        try {
            Resubscribe(step);
        } catch (InputBusy const& b) {
            session_.Resubscribe().Abandon();  // the same attempt is due again when input stops
            LogPaused("re-subscribe", b);
        }
        return;  // fetching resumes on the next wake
    }
    if (reopening) return;
    std::vector<uint8_t> request;
    if (session_.NextRequest(GetTickCount64(), busy, request)) SendRequest(request);
    if (!caughtUpLogged_ && session_.EventSeen() && session_.Queue().Empty() && !session_.RequestOutstanding() &&
        session_.HeldRecords() == 0) {
        caughtUpLogged_ = true;
        s_.Log("I", Prefix() + "caught up; " + session_.Summary());
    }
}

void Worker::LogPaused(const char* what, const InputBusy& b) {
    if (pauseLogged_) return;
    pauseLogged_ = true;
    s_.Log("I", Prefix() + what + " paused before " + b.step + ": input is being sent; it goes on when input stops");
}

void Worker::OpenAll() {
    std::string statuses;
    OpenLink();
    Subscribe(statuses);
    session_.Begin();  // calls End(), which stops the schedule: Begin first, then Start
    session_.Resubscribe().Start(GetTickCount64());
    sessionBegun_ = true;
    caughtUpLogged_ = false;
    pauseLogged_ = false;
    resumeAttempt_ = 0;
    resumeReopened_ = false;
    timeoutLines_ = requestFailureLines_ = 0;
    phase_ = Phase::Open;
    s_.store->SetState(NotifyState::ConsentNeeded);
    s_.Log("I", Prefix() + "subscribed (" + statuses + "); pdu " + std::to_string(pdu_) +
                    "; state consent_needed until the first event");
}

// Opens what is not open yet. An attempt that input interrupted (InputBusy) keeps the objects it
// has, and the next call goes on from there. Every radio step checks the input-busy flag first.
void Worker::OpenLink() {
    if (!device_) {
        CheckBusy("device lookup");
        {
            std::lock_guard<std::mutex> lock(s_.m);
            gen_ = ++s_.generation;
            WipeItems(s_.inbox);  // everything queued so far belongs to released objects
        }
        device_ = Await(BluetoothLEDevice::FromIdAsync(hstring(std::wstring_view(id_))), kDeviceTimeoutMs, "device lookup");
        if (!device_) {
            StepError e;
            e.outcome = GattOutcome::DeviceMissing;
            e.step = "device lookup";
            throw e;
        }
        std::weak_ptr<AncsClient::Impl> weak = s_.weak_from_this();
        const uint64_t gen = gen_;
        connectionToken_ = device_.ConnectionStatusChanged([weak, gen](BluetoothLEDevice const&, auto const&) {
            auto self = weak.lock();
            if (!self) return;
            try {
                self->Push(gen, InKind::Link, {});
            } catch (...) {
                self->HandlerFailed(kFailHr);
            }
        });
        servicesToken_ = device_.GattServicesChanged([weak, gen](BluetoothLEDevice const&, auto const&) {
            auto self = weak.lock();
            if (!self) return;
            try {
                self->Push(gen, InKind::Services, {});
            } catch (...) {
                self->HandlerFailed(kFailHr);
            }
        });
    }
    if (!Connected()) {
        StepError e;
        e.outcome = GattOutcome::NotConnected;
        e.step = "link check";
        throw e;
    }

    // One uncached lookup by UUID. Its result is kept and closed once, at teardown: another
    // lookup can hand back the same service object, and closing a copy closes the kept one.
    if (!service_) {
        CheckBusy("service lookup");
        auto found = Await(device_.GetGattServicesForUuidAsync(kAncsService, BluetoothCacheMode::Uncached),
                           kLookupTimeoutMs, "service lookup");
        if (found.Status() != GattCommunicationStatus::Success) {
            StepError e;
            e.outcome = Outcome(found.Status());
            e.att = AttError(found.ProtocolError());
            e.step = "service lookup";
            throw e;
        }
        auto services = found.Services();
        if (services.Size() == 0) {
            StepError e;
            e.outcome = GattOutcome::NotFound;
            e.step = "service lookup";
            throw e;
        }
        service_ = services.GetAt(0);  // extra entries are dropped, never closed
        serviceHandle_ = service_.AttributeHandle();
        opened_ = false;
        backoff_.ServiceFound();
    }

    if (!opened_) {
        if (!Connected()) {
            StepError e;
            e.outcome = GattOutcome::NotConnected;
            e.step = "service open";
            throw e;
        }
        CheckBusy("service open");
        const GattOpenStatus open = Await(service_.OpenAsync(GattSharingMode::SharedReadAndWrite), kLookupTimeoutMs,
                                          "service open");
        if (open != GattOpenStatus::Success && open != GattOpenStatus::AlreadyOpened) {
            StepError e;
            e.step = "service open";
            e.outcome = open == GattOpenStatus::AccessDenied     ? GattOutcome::AccessDenied
                        : open == GattOpenStatus::SharingViolation ? GattOutcome::SharingViolation
                        : open == GattOpenStatus::NotFound         ? GattOutcome::NotFound
                                                                   : GattOutcome::Failed;
            e.detail = std::string("service open ") + OpenStatusName(open);
            throw e;
        }
        opened_ = true;
    }
    if (!ns_) ns_ = FindCharacteristic(kNotificationSource, "Notification Source lookup");
    if (!cp_) cp_ = FindCharacteristic(kControlPoint, "Control Point lookup");
    if (!ds_) ds_ = FindCharacteristic(kDataSource, "Data Source lookup");
    try {
        const auto session = service_.Session();  // read only; MaintainConnection is never touched
        pdu_ = session ? session.MaxPduSize() : 0;
    } catch (hresult_error const& e) {
        pdu_ = 0;
        s_.Log("W", Prefix() + "pdu size unreadable (hr=" + Hex32(static_cast<uint32_t>(e.code())) + ")");
    }
    // Handlers before the CCCD writes: events may come as soon as Notification Source is subscribed.
    if (!dsToken_.value) Register(ds_, InKind::DataSource, dsToken_);
    if (!nsToken_.value) Register(ns_, InKind::NotificationSource, nsToken_);
}

GattCharacteristic Worker::FindCharacteristic(const guid& uuid, const char* what) {
    if (!Connected()) {
        StepError e;
        e.outcome = GattOutcome::NotConnected;
        e.step = what;
        throw e;
    }
    CheckBusy(what);
    auto result = Await(service_.GetCharacteristicsForUuidAsync(uuid, BluetoothCacheMode::Uncached), kLookupTimeoutMs, what);
    if (result.Status() != GattCommunicationStatus::Success) {
        StepError e;
        e.outcome = Outcome(result.Status());
        e.att = AttError(result.ProtocolError());
        e.step = what;
        throw e;
    }
    auto list = result.Characteristics();
    if (list.Size() == 0) {
        StepError e;
        e.outcome = GattOutcome::NotFound;
        e.step = what;
        throw e;
    }
    return list.GetAt(0);
}

void Worker::Register(GattCharacteristic const& ch, InKind kind, event_token& token) {
    std::weak_ptr<AncsClient::Impl> weak = s_.weak_from_this();
    const uint64_t gen = gen_;
    token = ch.ValueChanged([weak, gen, kind](GattCharacteristic const&, GattValueChangedEventArgs const& args) {
        auto self = weak.lock();
        if (!self) return;
        try {
            auto buffer = args.CharacteristicValue();
            const uint32_t length = buffer ? buffer.Length() : 0;
            if (length > kChunkMax) {
                ++self->dropped;
                return;
            }
            std::vector<uint8_t> bytes(length);
            if (length) DataReader::FromBuffer(buffer).ReadBytes(bytes);
            self->Push(gen, kind, std::move(bytes));
        } catch (hresult_error const& e) {
            self->HandlerFailed(static_cast<uint32_t>(e.code()));
        } catch (...) {
            self->HandlerFailed(kFailHr);
        }
    });
}

std::string Worker::WriteCccd(GattCharacteristic const& ch, GattClientCharacteristicConfigurationDescriptorValue value,
                              const char* what, uint32_t timeoutMs, bool interruptible, GattOutcome& outcome, uint8_t& att) {
    outcome = GattOutcome::Failed;
    att = 0;
    if (!ch) return "NotOpen";
    if (!Connected()) {
        outcome = GattOutcome::NotConnected;
        return "NotConnected";
    }
    auto result = Await(ch.WriteClientCharacteristicConfigurationDescriptorWithResultAsync(value), timeoutMs, what, interruptible);
    att = AttError(result.ProtocolError());
    const auto status = result.Status();
    if (status == GattCommunicationStatus::Success) {
        return "Success";
    }
    outcome = Outcome(status);
    return StatusText(status, att);
}

// Data Source first, then Notification Source, each unless it is already subscribed (an attempt
// that input interrupted). Throws on the first write that fails.
void Worker::Subscribe(std::string& statuses) {
    const auto notify = GattClientCharacteristicConfigurationDescriptorValue::Notify;
    auto add = [&statuses](const std::string& s) { statuses += (statuses.empty() ? "" : ", ") + s; };
    GattOutcome outcome = GattOutcome::Failed;
    uint8_t att = 0;
    std::string text = "Success";
    if (dsSubscribed_) {
        add("DS notify earlier");
    } else {
        CheckBusy("Data Source subscribe");
        dsSubscribed_ = true;  // until the phone answers, it may be set: teardown writes None
        text = WriteCccd(ds_, notify, "Data Source subscribe", kWriteTimeoutMs, true, outcome, att);
        if (text != "Success") dsSubscribed_ = false;
        add("DS notify " + text);
    }
    if (text == "Success") {
        if (nsSubscribed_) {
            add("NS notify earlier");
        } else {
            CheckBusy("Notification Source subscribe");
            nsSubscribed_ = true;
            text = WriteCccd(ns_, notify, "Notification Source subscribe", kWriteTimeoutMs, true, outcome, att);
            if (text != "Success") nsSubscribed_ = false;
            add("NS notify " + text);
        }
    }
    if (text != "Success") {
        StepError e;
        e.outcome = outcome;
        e.att = att;
        e.step = "subscribe";
        e.detail = "subscribe: " + statuses;
        throw e;
    }
}

// While consent_needed: CCCD None to Notification Source then Data Source, then Notify to Data
// Source then Notification Source. Every fourth attempt (after 10 minutes: at most every 20
// minutes) releases and reopens the service objects. One log line per attempt, with the write
// status names. Input that starts during the attempt gives it up before the next radio step
// (InputBusy); the schedule gives the same attempt back, and it goes on from where it stopped.
void Worker::Resubscribe(const ancs::ResubscribeStep& step) {
    const std::string label = "re-subscribe " + std::to_string(step.attempt) + (step.fullReopen ? " (full reopen)" : "");
    if (step.attempt != resumeAttempt_) {
        resumeAttempt_ = step.attempt;
        resumeReopened_ = false;
    }
    const auto none = GattClientCharacteristicConfigurationDescriptorValue::None;
    std::string statuses;
    auto add = [&statuses](const std::string& s) { statuses += (statuses.empty() ? "" : ", ") + s; };
    // The objects are gone when an interrupted full reopen released them.
    const bool released = !service_ || !ns_ || !cp_ || !ds_;
    if (!released) {
        GattOutcome outcome = GattOutcome::Failed;
        uint8_t att = 0;
        std::string text = "Success";
        if (nsSubscribed_) {
            CheckBusy("Notification Source unsubscribe");
            text = WriteCccd(ns_, none, "Notification Source unsubscribe", kWriteTimeoutMs, true, outcome, att);
            if (text == "Success") nsSubscribed_ = false;
            add("NS none " + text);
        }
        if (text == "Success" && dsSubscribed_) {
            CheckBusy("Data Source unsubscribe");
            text = WriteCccd(ds_, none, "Data Source unsubscribe", kWriteTimeoutMs, true, outcome, att);
            if (text == "Success") dsSubscribed_ = false;
            add("DS none " + text);
        }
        if (text != "Success") {
            StepError e;
            e.outcome = outcome;
            e.att = att;
            e.step = "re-subscribe";
            e.detail = label + ": " + statuses;
            throw e;
        }
    }
    if ((step.fullReopen && !resumeReopened_) || released) {
        if (!released) {
            ReleaseLinkObjects();
            add("released");
        }
        try {
            OpenLink();
        } catch (StepError& e) {
            e.detail = label + ": " + statuses + (statuses.empty() ? "" : ", ") + "reopen " +
                       (e.detail.empty() ? std::string(e.step) + " " + ancs::OutcomeName(e.outcome) : e.detail);
            throw;
        }
        resumeReopened_ = true;
        add("reopened");
    }
    try {
        Subscribe(statuses);
    } catch (StepError& e) {
        e.detail = label + ": " + statuses;
        throw;
    }
    resumeAttempt_ = 0;
    resumeReopened_ = false;
    pauseLogged_ = false;
    s_.Log("I", Prefix() + label + ": " + statuses);
}

void Worker::SendRequest(std::vector<uint8_t>& request) {
    struct WipeOnExit {
        std::vector<uint8_t>& bytes;
        ~WipeOnExit() { ancs::Wipe(bytes.data(), bytes.size()); bytes.clear(); }
    } wipe{request};
    if (!Connected()) {
        session_.OnRequestFailed(GetTickCount64());
        StepError e;
        e.outcome = GattOutcome::NotConnected;
        e.step = "attribute request";
        throw e;
    }
    GattWriteResult result{nullptr};
    try {
        result = Await(cp_.WriteValueWithResultAsync(MakeBuffer(request), GattWriteOption::WriteWithResponse),
                       kWriteTimeoutMs, "attribute request");
    } catch (StepError const& e) {
        if (e.outcome != GattOutcome::TimedOut) throw;
        session_.OnRequestFailed(GetTickCount64());
        if (requestFailureLines_ < kMaxRequestFailureLines) {
            ++requestFailureLines_;
            s_.Log("W", Prefix() + "attribute request write timed out; published without text");
        }
        return;
    }
    const auto status = result.Status();
    if (status == GattCommunicationStatus::Success) {
        session_.OnRequestSent(GetTickCount64());  // the 3 s for the reply start now
        return;
    }
    const uint8_t att = AttError(result.ProtocolError());
    session_.OnRequestFailed(GetTickCount64());  // 0xA0..0xA3 and every other status end this request only
    if (requestFailureLines_ < kMaxRequestFailureLines) {
        ++requestFailureLines_;
        s_.Log("W", Prefix() + "attribute request " + StatusText(status, att) + "; published without text (" +
                        std::to_string(session_.Counters().failedWrites) + " this session)");
    }
    if (status == GattCommunicationStatus::Unreachable) {
        StepError e;
        e.outcome = GattOutcome::Unreachable;
        e.step = "attribute request";
        throw e;
    }
}

// Windows reported a services change. Compare the cached lookup's handle with the kept service
// (no radio traffic, nothing closed); look the service up again only if it moved or went away.
void Worker::CheckServices() {
    if (!Connected()) {
        LinkDropped();
        return;
    }
    auto found = Await(device_.GetGattServicesForUuidAsync(kAncsService, BluetoothCacheMode::Cached), kLookupTimeoutMs,
                       "service check");
    bool same = false;
    if (found.Status() == GattCommunicationStatus::Success) {
        auto services = found.Services();
        same = services.Size() > 0 && services.GetAt(0).AttributeHandle() == serviceHandle_;
    }
    if (same) {
        s_.Log("I", Prefix() + "services changed; the notification service is unchanged");
        return;
    }
    const std::string text = Teardown(true);
    phase_ = Phase::Waiting;
    retryAt_ = GetTickCount64() + kSettleMs;
    s_.store->SetState(NotifyState::Starting);
    s_.Log("I", Prefix() + "services changed; state starting; looking the notification service up again in 3 s" + text);
}

void Worker::LinkDropped() {
    const std::string text = Teardown(false);  // no writes: the link is gone
    const ancs::FailurePlan plan = backoff_.Plan(GattOutcome::NotConnected);
    phase_ = Phase::Waiting;
    retryAt_ = GetTickCount64() + plan.retryMs;
    s_.store->SetState(plan.state);
    s_.Log("I", Prefix() + "link not connected; released without writes; state " + notify::StateName(plan.state) +
                    "; next look in " + std::to_string(plan.retryMs / 1000) + " s" + text);
}

void Worker::Fail(const StepError& e) {
    const ancs::FailurePlan plan = backoff_.Plan(e.outcome, e.att);
    std::string text;
    try {
        text = Teardown(!plan.linkGone);
    } catch (StopRequested const&) {
        text = "; stop requested during release";
    }
    phase_ = id_.empty() ? Phase::Idle : Phase::Waiting;
    retryAt_ = GetTickCount64() + plan.retryMs;
    s_.store->SetState(plan.state, e.hr, e.att);
    std::string what = e.detail.empty() ? std::string(e.step) + " " + ancs::OutcomeName(e.outcome) : e.detail;
    if (e.detail.empty() && e.outcome == GattOutcome::ProtocolError) what += "(" + Hex8(e.att) + ")";
    if (e.hr) what += " hr=" + Hex32(e.hr);
    const bool quiet = e.outcome == GattOutcome::NotConnected || plan.state == NotifyState::Starting;
    s_.Log(quiet ? "I" : "W", Prefix() + what + "; state " + notify::StateName(plan.state) + "; next try in " +
                                  std::to_string(plan.retryMs / 1000) + " s" + text);
}

// Ends the link session. With writeNone, and only while the phone is connected, writes CCCD None
// to Notification Source then Data Source, each one that may be subscribed (also after a subscribe
// that stopped half way). Returns log text (counts and status names only).
std::string Worker::Teardown(bool writeNone) {
    {
        std::lock_guard<std::mutex> lock(s_.m);
        ++s_.generation;  // late events from the objects below are dropped
        WipeItems(s_.inbox);
    }
    gen_ = 0;
    std::string text;
    if (writeNone && (nsSubscribed_ || dsSubscribed_) && Connected()) {
        const auto none = GattClientCharacteristicConfigurationDescriptorValue::None;
        auto writeNoneTo = [&](GattCharacteristic const& ch, const char* what) {
            GattOutcome outcome;
            uint8_t att;
            try {
                return WriteCccd(ch, none, what, kTeardownWriteMs, false, outcome, att);
            } catch (StepError const& e) {
                return std::string(ancs::OutcomeName(e.outcome));
            } catch (hresult_error const& e) {
                return "hr=" + Hex32(static_cast<uint32_t>(e.code()));
            }
        };
        std::string written;
        if (nsSubscribed_) written += "NS " + writeNoneTo(ns_, "Notification Source unsubscribe");
        if (dsSubscribed_) written += (written.empty() ? "DS " : ", DS ") + writeNoneTo(ds_, "Data Source unsubscribe");
        text += "; CCCD none: " + written;
    }
    nsSubscribed_ = dsSubscribed_ = false;
    pauseLogged_ = false;
    resumeAttempt_ = 0;
    resumeReopened_ = false;
    ReleaseLinkObjects();
    if (sessionBegun_) {
        text += "; " + session_.Summary();
        session_.End();
        sessionBegun_ = false;
        s_.store->Reset();  // phone uids are valid for one session only
    } else {
        session_.End();
    }
    servicesCheckAt_ = 0;
    phase_ = Phase::Idle;
    return text;
}

void Worker::ReleaseLinkObjects() {
    {
        std::lock_guard<std::mutex> lock(s_.m);
        ++s_.generation;
        WipeItems(s_.inbox);
    }
    gen_ = 0;
    auto revoke = [this](const char* what, auto& object, event_token& token, auto remove) {
        if (!object || !token.value) {
            token = {};
            return;
        }
        try {
            remove(object, token);
        } catch (hresult_error const& e) {
            s_.Log("W", Prefix() + "removing the " + what + " handler failed (hr=" + Hex32(static_cast<uint32_t>(e.code())) + ")");
        }
        token = {};
    };
    revoke("Notification Source", ns_, nsToken_, [](GattCharacteristic const& c, event_token t) { c.ValueChanged(t); });
    revoke("Data Source", ds_, dsToken_, [](GattCharacteristic const& c, event_token t) { c.ValueChanged(t); });
    ns_ = nullptr;
    cp_ = nullptr;
    ds_ = nullptr;
    if (service_) {
        try {
            service_.Close();  // the one kept service, closed exactly once
        } catch (hresult_error const& e) {
            s_.Log("W", Prefix() + "closing the notification service failed (hr=" + Hex32(static_cast<uint32_t>(e.code())) + ")");
        }
        service_ = nullptr;
    }
    opened_ = false;
    serviceHandle_ = 0;
    revoke("connection", device_, connectionToken_, [](BluetoothLEDevice const& d, event_token t) { d.ConnectionStatusChanged(t); });
    revoke("services", device_, servicesToken_, [](BluetoothLEDevice const& d, event_token t) { d.GattServicesChanged(t); });
    // Released without Close(): the input code holds its own device object for the same phone, and
    // a Close() on a shared underlying object would close that too. The last reference closes it.
    device_ = nullptr;
}

void Worker::ReportCounters(uint64_t now) {
    const uint32_t dropped = s_.dropped.load(), errors = s_.handlerErrors.load();
    if (dropped == loggedDropped_ && errors == loggedHandlerErrors_) return;
    if (countersLoggedAt_ && now - countersLoggedAt_ < kCounterLogEveryMs) return;
    countersLoggedAt_ = now;
    s_.Log("W", Prefix() + std::to_string(dropped - loggedDropped_) + " event copies dropped, " +
                    std::to_string(errors - loggedHandlerErrors_) + " handler errors (last hr=" +
                    Hex32(s_.lastHandlerHr.load()) + ")");
    loggedDropped_ = dropped;
    loggedHandlerErrors_ = errors;
}
}  // namespace

void AncsClient::Impl::RunWorker() {
    try {
        Worker worker(*this);
        worker.Run();
    } catch (hresult_error const& e) {
        Log("E", "[NOTIFY] reader thread ended on an error (hr=" + Hex32(static_cast<uint32_t>(e.code())) + "); state error");
        try { store->SetState(NotifyState::Error, static_cast<uint32_t>(e.code())); }
        catch (...) { Log("E", "[NOTIFY] could not set the error state"); }
    } catch (...) {
        Log("E", "[NOTIFY] reader thread ended on an unknown exception; state error");
        try { store->SetState(NotifyState::Error, kFailHr); }
        catch (...) { Log("E", "[NOTIFY] could not set the error state"); }
    }
    {
        std::lock_guard<std::mutex> lock(m);
        exited = true;
    }
    exitCv.notify_all();
}

AncsClient::AncsClient(std::shared_ptr<NotificationStore> store, LogFn log) {
    if (!store) throw std::invalid_argument("AncsClient needs a notification store");
    impl_ = std::make_shared<Impl>(std::move(store), std::move(log));
    if (!impl_->wake) {
        throw std::runtime_error("AncsClient could not create its wake event (error " +
                                 std::to_string(GetLastError()) + ")");
    }
    impl_->store->SetState(NotifyState::NoPhone);
    std::shared_ptr<Impl> impl = impl_;
    worker_ = std::thread([impl] { impl->RunWorker(); });
}

AncsClient::~AncsClient() {
    try {
        Stop();
    } catch (...) {
        OutputDebugStringA("[NOTIFY] stopping the reader raised an exception\n");
    }
    if (!worker_.joinable()) return;
    if (worker_.get_id() != std::this_thread::get_id() && Finished()) {
        worker_.join();
        return;
    }
    // Never waits here. The worker holds its own references to Impl, the store, the busy flag
    // and the log callback, finishes its teardown (bounded by the step timeouts) and exits.
    worker_.detach();
    impl_->Log("I", "[NOTIFY] the reader was still finishing when it was released; it ends on its own");
}

void AncsClient::SetTarget(std::wstring deviceId, std::string fingerprint) {
    if (deviceId.empty()) fingerprint.clear();
    {
        std::lock_guard<std::mutex> lock(impl_->m);
        if (impl_->stop.load()) return;
        if (deviceId == impl_->targetId && fingerprint == impl_->targetFp) return;
        if (!impl_->targetId.empty()) ancs::Wipe(&impl_->targetId[0], impl_->targetId.size() * sizeof(wchar_t));
        impl_->targetId = std::move(deviceId);
        impl_->targetFp = std::move(fingerprint);
        ++impl_->targetVersion;
    }
    impl_->cv.notify_all();
    SetEvent(impl_->wake);  // a Bluetooth step that is waiting gives up for the new target
}

void AncsClient::SetInputBusy(std::shared_ptr<const std::atomic<bool>> busy) {
    std::atomic_store(&impl_->busy, std::move(busy));
}

void AncsClient::Stop() {
    if (stopped_) return;
    stopped_ = true;
    {
        std::lock_guard<std::mutex> lock(impl_->m);
        impl_->stop = true;
    }
    impl_->cv.notify_all();
    SetEvent(impl_->wake);  // a Bluetooth step that is waiting gives up now
}

bool AncsClient::Finished() const {
    if (!worker_.joinable()) return true;
    std::lock_guard<std::mutex> lock(impl_->m);
    return impl_->exited;
}

bool AncsClient::Join(unsigned timeoutMs) {
    Stop();
    if (!worker_.joinable()) return true;
    if (worker_.get_id() == std::this_thread::get_id()) return false;
    bool exited;
    {
        std::unique_lock<std::mutex> lock(impl_->m);
        exited = impl_->exitCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return impl_->exited; });
    }
    if (!exited) return false;
    worker_.join();
    return true;
}
