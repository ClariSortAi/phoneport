#pragma once
// Decisions of the ANCS reader that need no Bluetooth: the re-subscribe schedule while waiting for
// the person to tap Allow, the paced fetch queue, the textHiddenByPhone rule and the mapping from
// Notification Source events and Data Source replies to NotificationStore calls, and the bounded
// wait for one Bluetooth step (AwaitOperation, a template that names no Bluetooth type).
// Single-threaded: the reader's worker thread owns these objects. Every time is a tick the caller
// passes in (GetTickCount64 milliseconds). Nothing here logs; Summary() gives counts only.
#include "ancs_protocol.h"
#include "notification_store.h"

#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ancs {

// ---- Re-subscribe while consent_needed (contracts-A addendum, review decisions) ----
// First attempt 5 s after the first subscribe, then every 5 s for the first 60 s, then every 30 s
// until 10 minutes; in that time every fourth attempt is a full release and reopen of the service
// objects. After 10 minutes (Don't Allow, or a phone with no notifications): every 5 minutes, with
// a full reopen at most every 20 minutes. Stops at the first Notification Source event. Not due
// while input is busy; the next step counts from the real attempt. An attempt that input
// interrupts is given back with Abandon() and is due again at once.
struct ResubscribeStep {
    unsigned attempt = 0;
    bool fullReopen = false;
};

class ResubscribeSchedule {
 public:
    static constexpr uint64_t kFirstDelayMs = 5000, kFastIntervalMs = 5000, kFastWindowMs = 60000,
                              kSlowIntervalMs = 30000, kLongWindowMs = 10 * 60 * 1000,
                              kLongIntervalMs = 5 * 60 * 1000, kLongReopenSpacingMs = 20 * 60 * 1000;
    static constexpr unsigned kFullReopenEvery = 4;

    void Start(uint64_t firstSubscribeTick) {
        active_ = true;
        start_ = firstSubscribeTick;
        next_ = firstSubscribeTick + kFirstDelayMs;
        attempts_ = 0;
        lastReopen_ = firstSubscribeTick;
        taken_ = false;
    }
    void Stop() { active_ = false; taken_ = false; }
    bool Active() const { return active_; }
    unsigned Attempts() const { return attempts_; }
    uint64_t NextDue() const { return next_; }
    bool Due(uint64_t nowTick, bool inputBusy) const { return active_ && !inputBusy && nowTick >= next_; }

    // Call when Due() is true, just before the attempt.
    ResubscribeStep Take(uint64_t nowTick) {
        before_ = Saved{next_, lastReopen_, attempts_};
        taken_ = true;
        ResubscribeStep step;
        step.attempt = ++attempts_;
        const uint64_t elapsed = nowTick < start_ ? 0 : nowTick - start_;
        if (elapsed < kLongWindowMs) {
            step.fullReopen = attempts_ % kFullReopenEvery == 0;
        } else {
            step.fullReopen = nowTick < lastReopen_ || nowTick - lastReopen_ >= kLongReopenSpacingMs;
        }
        if (step.fullReopen) lastReopen_ = nowTick;
        next_ = nowTick + (elapsed < kFastWindowMs ? kFastIntervalMs
                           : elapsed < kLongWindowMs ? kSlowIntervalMs : kLongIntervalMs);
        return step;
    }

    // The attempt from the last Take did not run to its end because input started: the schedule
    // is as it was before that Take, so the same attempt is due again as soon as input stops.
    void Abandon() {
        if (!taken_) return;
        next_ = before_.next;
        lastReopen_ = before_.lastReopen;
        attempts_ = before_.attempts;
        taken_ = false;
    }

 private:
    struct Saved { uint64_t next = 0, lastReopen = 0; unsigned attempts = 0; };
    bool active_ = false, taken_ = false;
    uint64_t start_ = 0, next_ = 0, lastReopen_ = 0;
    unsigned attempts_ = 0;
    Saved before_;
};

// ---- Fetch queue ----
// App names first (records wait for them), then new events, then pre-existing events in arrival
// order. Pre-existing events are capped at the last 200 to arrive (the store's capacity); earlier
// arrivals are skipped. The phone replays them grouped by app, not by time, so a lower cap dropped
// recent ones: an iPhone 11 replayed 68 on 2026-12-10 and the old cap of 50 skipped 17.
// One request outstanding, at most one request start per 100 ms, nothing while input is busy.
struct FetchJob {
    RequestKind kind = RequestKind::None;
    NotificationEvent event;  // kind Notification
    std::string appId;        // kind App
};

class FetchQueue {
 public:
    static constexpr size_t kMaxPreexisting = 200, kMaxNew = 200, kMaxApps = 64;
    static constexpr uint64_t kMinSpacingMs = 100;

    void Clear() {
        for (auto& a : apps_) WipeString(a);
        apps_.clear();
        new_.clear();
        pre_.clear();
        anyRequest_ = false;
        lastRequest_ = 0;
        skippedPreexisting_ = droppedNew_ = 0;
    }

    // An Added or Modified event. A queued fetch for the same uid is updated in place.
    void Add(const NotificationEvent& e) {
        const bool pre = (e.flags & kFlagPreExisting) != 0;
        for (auto& q : new_) if (q.uid == e.uid) { q = e; return; }
        for (auto it = pre_.begin(); it != pre_.end(); ++it) {
            if (it->uid != e.uid) continue;
            if (pre) { *it = e; return; }
            pre_.erase(it);  // a change now: fetch it with the new events
            break;
        }
        if (pre) {
            if (pre_.size() >= kMaxPreexisting) { pre_.pop_front(); ++skippedPreexisting_; }
            pre_.push_back(e);
        } else {
            if (new_.size() >= kMaxNew) { new_.pop_front(); ++droppedNew_; }
            new_.push_back(e);
        }
    }

    void Remove(uint32_t uid) {
        for (auto it = new_.begin(); it != new_.end(); ++it) if (it->uid == uid) { new_.erase(it); break; }
        for (auto it = pre_.begin(); it != pre_.end(); ++it) if (it->uid == uid) { pre_.erase(it); break; }
    }

    // Returns false when the app is already queued or the app queue is full.
    bool AddApp(const std::string& appId) {
        for (const auto& a : apps_) if (a == appId) return false;
        if (apps_.size() >= kMaxApps) return false;
        apps_.push_back(appId);
        return true;
    }

    bool Next(uint64_t nowTick, bool inputBusy, bool outstanding, FetchJob& out) {
        if (outstanding || inputBusy || Empty()) return false;
        if (anyRequest_ && nowTick >= lastRequest_ && nowTick - lastRequest_ < kMinSpacingMs) return false;
        WipeString(out.appId);
        out = FetchJob();
        if (!apps_.empty()) {
            out.kind = RequestKind::App;
            out.appId = std::move(apps_.front());
            apps_.pop_front();
        } else if (!new_.empty()) {
            out.kind = RequestKind::Notification;
            out.event = new_.front();
            new_.pop_front();
        } else {
            out.kind = RequestKind::Notification;
            out.event = pre_.front();
            pre_.pop_front();
        }
        anyRequest_ = true;
        lastRequest_ = nowTick;
        return true;
    }

    bool Empty() const { return apps_.empty() && new_.empty() && pre_.empty(); }
    size_t Size() const { return apps_.size() + new_.size() + pre_.size(); }
    size_t AppsQueued() const { return apps_.size(); }
    size_t NewQueued() const { return new_.size(); }
    size_t PreexistingQueued() const { return pre_.size(); }
    uint32_t SkippedPreexisting() const { return skippedPreexisting_; }
    uint32_t DroppedNew() const { return droppedNew_; }

 private:
    std::deque<std::string> apps_;
    std::deque<NotificationEvent> new_, pre_;
    bool anyRequest_ = false;
    uint64_t lastRequest_ = 0;
    uint32_t skippedPreexisting_ = 0, droppedNew_ = 0;
};

// ---- textHiddenByPhone (contracts-A, Reader) ----
// Title and Message both empty, MessageSize absent or "0", on an Added event that is not an
// incoming call. Gate A0b must confirm on a locked phone that iOS sends exactly this.
inline bool TextHiddenByPhone(const NotificationEvent& e, const NotificationAttributes& a) {
    return e.eventId == kEventAdded && e.categoryId != kCategoryIncomingCall && a.rawTitleLen == 0 &&
           a.rawMessageLen == 0 && (!a.hasMessageSize || a.messageSize == 0);
}

// ---- Session: events and replies to store calls ----

struct SessionCounters {
    uint32_t events = 0, added = 0, modified = 0, removed = 0, preexisting = 0, badEvents = 0,
             unknownEvents = 0, unknownCategories = 0, requests = 0, records = 0, attributesMissing = 0,
             appNames = 0, appNamesMissing = 0, textHidden = 0, droppedRemoved = 0, failedWrites = 0;
};

class AncsSession {
 public:
    static constexpr size_t kMaxHeld = FetchQueue::kMaxNew + FetchQueue::kMaxPreexisting;
    static constexpr size_t kMaxAppNames = 256, kMaxStickyPreexisting = 1024;

    explicit AncsSession(NotificationStore& store) : store_(store) {}
    ~AncsSession() { End(); }
    AncsSession(const AncsSession&) = delete;
    AncsSession& operator=(const AncsSession&) = delete;

    // A new link session (after the CCCD writes). Forgets everything from the previous one.
    // The caller decides about store.Reset(); the reader resets the store at teardown.
    void Begin() {
        End();
        counters_ = SessionCounters();
        reply_.Reset();
    }

    // Wipes every piece of text this object holds. Safe to call twice.
    void End() {
        for (auto& r : held_) notify::WipeRecordText(r);
        held_.clear();
        for (auto& kv : appNames_) { WipeString(kv.first); WipeString(kv.second); }
        appNames_.clear();
        sticky_.clear();
        queue_.Clear();
        reply_.Reset();
        WipeString(pendingAppId_);
        pendingKind_ = RequestKind::None;
        pendingRemoved_ = false;
        pendingEvent_ = NotificationEvent();
        seen_ = false;
        resubscribe_.Stop();
    }

    struct EventResult {
        EventParse parse = EventParse::BadLength;
        bool first = false;  // the first event of this session: the subscription works, state is active
        uint8_t eventId = 0;
    };

    EventResult OnNotificationSource(const uint8_t* p, size_t n, uint64_t nowTick) {
        EventResult result;
        NotificationEvent e;
        result.parse = ParseNotificationSource(p, n, e);
        if (result.parse == EventParse::BadLength) { ++counters_.badEvents; return result; }
        if (!seen_) { seen_ = true; result.first = true; resubscribe_.Stop(); }
        ++counters_.events;
        if (result.parse == EventParse::UnknownEvent) { ++counters_.unknownEvents; return result; }
        result.eventId = e.eventId;
        if (e.categoryId >= notify::kCategoryCount) ++counters_.unknownCategories;
        if (e.flags & kFlagPreExisting) {
            ++counters_.preexisting;
            if (sticky_.size() < kMaxStickyPreexisting) sticky_.insert(e.uid);
        }
        if (e.eventId == kEventRemoved) {
            ++counters_.removed;
            queue_.Remove(e.uid);
            DropHeld(e.uid);
            if (pendingKind_ == RequestKind::Notification && pendingEvent_.uid == e.uid) pendingRemoved_ = true;
            store_.MarkRemoved(e.uid, nowTick);
            return result;
        }
        if (e.eventId == kEventAdded) ++counters_.added; else ++counters_.modified;
        queue_.Add(e);
        return result;
    }

    void OnDataSource(const uint8_t* p, size_t n, uint64_t nowTick) {
        const FeedStatus s = reply_.Feed(p, n, nowTick);
        if (s == FeedStatus::Complete) Completed(nowTick);
        else if (s == FeedStatus::Failed) Failed(nowTick);
    }

    // The next Control Point write, if one is due. The reply clock starts now and starts again at
    // OnRequestSent, when the write has completed.
    bool NextRequest(uint64_t nowTick, bool inputBusy, std::vector<uint8_t>& bytes) {
        bytes.clear();
        Tick(nowTick);
        if (reply_.Busy()) return false;
        FetchJob job;
        if (queue_.Next(nowTick, inputBusy, false, job)) {
            if (job.kind == RequestKind::App) {
                bytes = BuildGetAppAttributes(job.appId);
                if (bytes.empty()) {  // cannot be framed: no name for this app this session
                    CacheAppName(job.appId, std::string());
                    ++counters_.appNamesMissing;
                    ReleaseHeld(job.appId, nowTick);
                    WipeString(job.appId);
                    return false;  // the spacing slot is used; try again on the next call
                }
                reply_.ExpectApp(job.appId, nowTick);
                pendingKind_ = RequestKind::App;
                WipeString(pendingAppId_);
                pendingAppId_ = std::move(job.appId);
            } else {
                bytes = BuildGetNotificationAttributes(job.event.uid);
                reply_.ExpectNotification(job.event.uid, nowTick);
                pendingKind_ = RequestKind::Notification;
                pendingEvent_ = job.event;
                pendingRemoved_ = false;
            }
            ++counters_.requests;
            return true;
        }
        return false;
    }

    // The Control Point write of the outstanding request completed with Success: the 3 s for the
    // reply count from now, not from NextRequest.
    void OnRequestSent(uint64_t nowTick) { reply_.RequestSent(nowTick); }

    // The Control Point write did not succeed (any status other than Success, including the ATT
    // errors 0xA0..0xA3). No Data Source data follows; the request ends now.
    void OnRequestFailed(uint64_t nowTick) {
        if (!reply_.Busy()) return;
        ++counters_.failedWrites;
        reply_.Cancel();
        Failed(nowTick);
    }

    // Ends a request that has waited 3 s. True when one timed out.
    bool Tick(uint64_t nowTick) {
        if (!reply_.CheckTimeout(nowTick)) return false;
        Failed(nowTick);
        return true;
    }

    bool EventSeen() const { return seen_; }
    bool RequestOutstanding() const { return reply_.Busy(); }
    ResubscribeSchedule& Resubscribe() { return resubscribe_; }
    const SessionCounters& Counters() const { return counters_; }
    const ReassemblerCounters& ReplyCounters() const { return reply_.Counters(); }
    const FetchQueue& Queue() const { return queue_; }
    size_t HeldRecords() const { return held_.size(); }
    size_t CachedAppNames() const { return appNames_.size(); }

    // Counts only; safe for the log.
    std::string Summary() const {
        const ReassemblerCounters& r = reply_.Counters();
        char text[400];
        std::snprintf(text, sizeof text,
                      "events %u (added %u, modified %u, removed %u, pre-existing %u, bad %u), requests %u, "
                      "records %u, attributes missing %u, text hidden %u, app names %u (missing %u), "
                      "pre-existing skipped %u, queued %u, resyncs %u, protocol errors %u, timeouts %u, "
                      "failed writes %u",
                      counters_.events, counters_.added, counters_.modified, counters_.removed,
                      counters_.preexisting, counters_.badEvents, counters_.requests, counters_.records,
                      counters_.attributesMissing, counters_.textHidden, counters_.appNames,
                      counters_.appNamesMissing, queue_.SkippedPreexisting(),
                      static_cast<unsigned>(queue_.Size()), r.resyncs, r.protocolErrors, r.timeouts,
                      counters_.failedWrites);
        return text;
    }

 private:
    void Completed(uint64_t nowTick) {
        const RequestKind kind = pendingKind_;
        pendingKind_ = RequestKind::None;
        if (kind == RequestKind::App) {
            AppAttributes app;
            if (reply_.TakeApp(app)) {
                ++counters_.appNames;
                CacheAppName(app.appId, app.displayName);
                ReleaseHeld(app.appId, nowTick);
            }
            WipeAttributes(app);
            WipeString(pendingAppId_);
            return;
        }
        NotificationAttributes a;
        if (reply_.TakeNotification(a)) PublishFetched(a, nowTick);
        WipeAttributes(a);
    }

    void Failed(uint64_t nowTick) {
        const RequestKind kind = pendingKind_;
        pendingKind_ = RequestKind::None;
        if (kind == RequestKind::App) {
            ++counters_.appNamesMissing;
            CacheAppName(pendingAppId_, std::string());
            ReleaseHeld(pendingAppId_, nowTick);
            WipeString(pendingAppId_);
            return;
        }
        if (kind != RequestKind::Notification) return;
        if (pendingRemoved_) { ++counters_.droppedRemoved; pendingRemoved_ = false; return; }
        NotificationRecord r = RecordFor(pendingEvent_);
        r.attributesMissing = true;
        ++counters_.attributesMissing;
        ++counters_.records;
        store_.Publish(std::move(r), nowTick);
    }

    NotificationRecord RecordFor(const NotificationEvent& e) const {
        NotificationRecord r;
        r.uid = e.uid;
        r.event = e.eventId;
        r.flags = e.flags;
        if (sticky_.count(e.uid)) r.flags = static_cast<uint8_t>(r.flags | kFlagPreExisting);
        r.category = e.categoryId;
        r.categoryCount = e.categoryCount;
        return r;
    }

    void PublishFetched(NotificationAttributes& a, uint64_t nowTick) {
        if (pendingRemoved_ || a.uid != pendingEvent_.uid) {
            ++counters_.droppedRemoved;
            pendingRemoved_ = false;
            return;
        }
        NotificationRecord r = RecordFor(pendingEvent_);
        r.textHiddenByPhone = TextHiddenByPhone(pendingEvent_, a);
        if (r.textHiddenByPhone) ++counters_.textHidden;
        r.appId = std::move(a.appId);
        r.title = std::move(a.title);
        r.subtitle = std::move(a.subtitle);
        r.message = std::move(a.message);
        r.phoneDate = std::move(a.phoneDate);
        r.messageSize = a.hasMessageSize ? a.messageSize : 0;
        if (r.appId.empty()) { Publish(r, nowTick); return; }
        if (const std::string* name = CachedName(r.appId)) { r.appName = *name; Publish(r, nowTick); return; }
        if (BuildGetAppAttributes(r.appId).empty() || held_.size() >= kMaxHeld) {
            Publish(r, nowTick);
            return;
        }
        const bool asking = pendingKind_ == RequestKind::App && pendingAppId_ == r.appId;
        if (!asking) queue_.AddApp(r.appId);  // false when already queued: the record waits anyway
        held_.push_back(std::move(r));
    }

    void Publish(NotificationRecord& r, uint64_t nowTick) {
        ++counters_.records;
        store_.Publish(std::move(r), nowTick);
        notify::WipeRecordText(r);
    }

    const std::string* CachedName(const std::string& appId) const {
        for (const auto& kv : appNames_) if (kv.first == appId) return &kv.second;
        return nullptr;
    }

    // An empty name is cached too, so a failed lookup is not repeated this session.
    void CacheAppName(const std::string& appId, const std::string& name) {
        if (appId.empty()) return;
        for (auto& kv : appNames_) {
            if (kv.first == appId) { WipeString(kv.second); kv.second = name; return; }
        }
        if (appNames_.size() < kMaxAppNames) appNames_.emplace_back(appId, name);
    }

    // Publishes every record that waited for this app's name. Without a cached name they go out
    // with an empty app name.
    void ReleaseHeld(const std::string& appId, uint64_t nowTick) {
        const std::string* cached = CachedName(appId);
        for (auto it = held_.begin(); it != held_.end();) {
            if (it->appId != appId) { ++it; continue; }
            NotificationRecord r = std::move(*it);
            notify::WipeRecordText(*it);
            it = held_.erase(it);
            if (cached) r.appName = *cached;
            Publish(r, nowTick);
        }
    }

    void DropHeld(uint32_t uid) {
        for (auto it = held_.begin(); it != held_.end();) {
            if (it->uid == uid) {
                notify::WipeRecordText(*it);
                it = held_.erase(it);
                ++counters_.droppedRemoved;
            } else {
                ++it;
            }
        }
    }

    NotificationStore& store_;
    Reassembler reply_;
    FetchQueue queue_;
    ResubscribeSchedule resubscribe_;
    SessionCounters counters_;
    RequestKind pendingKind_ = RequestKind::None;
    NotificationEvent pendingEvent_;
    bool pendingRemoved_ = false;
    std::string pendingAppId_;
    std::vector<NotificationRecord> held_;
    std::vector<std::pair<std::string, std::string>> appNames_;  // (app id, display name), bounded
    std::unordered_set<uint32_t> sticky_;
    bool seen_ = false;
};

// ---- Reader failure plan ----
// What the Bluetooth reader (ancs_client.cpp) does when a step does not succeed: which state the
// store shows, how long until the next attempt, and whether the link is gone (release without
// writes). The reader maps each Windows status to a GattOutcome and follows the plan.
enum class GattOutcome {
    Unreachable,       // GattCommunicationStatus::Unreachable
    ProtocolError,     // GattCommunicationStatus::ProtocolError; the ATT error byte goes with it
    AccessDenied,      // GattCommunicationStatus::AccessDenied, GattOpenStatus::AccessDenied
    SharingViolation,  // GattOpenStatus::SharingViolation (another program opened it exclusively)
    NotFound,          // no notification service, or one of its three characteristics is missing
    NotConnected,      // the device does not report Connected
    DeviceMissing,     // BluetoothLEDevice::FromIdAsync gave no device
    Closed,            // RO_E_CLOSED: an object was closed under the reader
    TimedOut,          // a bounded wait ran out
    Failed             // GattOpenStatus::Unspecified, any other status, any other exception
};

inline const char* OutcomeName(GattOutcome o) {
    switch (o) {
    case GattOutcome::Unreachable: return "Unreachable";
    case GattOutcome::ProtocolError: return "ProtocolError";
    case GattOutcome::AccessDenied: return "AccessDenied";
    case GattOutcome::SharingViolation: return "SharingViolation";
    case GattOutcome::NotFound: return "NotFound";
    case GattOutcome::NotConnected: return "NotConnected";
    case GattOutcome::DeviceMissing: return "DeviceMissing";
    case GattOutcome::Closed: return "Closed";
    case GattOutcome::TimedOut: return "TimedOut";
    case GattOutcome::Failed: return "Failed";
    }
    return "Failed";
}

// ATT errors that mean the phone wants authentication, authorization or encryption first.
inline bool IsConsentAttError(uint8_t attError) {
    return attError == 0x05 || attError == 0x08 || attError == 0x0F;
}

struct FailurePlan {
    NotifyState state = NotifyState::Error;
    uint64_t retryMs = 0;
    bool linkGone = false;  // release everything without writing to the phone
};

class ReaderBackoff {
 public:
    static constexpr uint64_t kErrorStepsMs[4] = {2000, 5000, 15000, 60000};
    static constexpr unsigned kNotFoundTries = 3;
    static constexpr uint64_t kNotFoundRetryMs = 5000, kNotSupportedRetryMs = 5 * 60 * 1000,
                              kAccessDeniedRetryMs = 60000, kConsentRetryMs = 30000, kLinkWaitMs = 5000;

    // Reached active: every count starts again.
    void Reset() { errors_ = 0; notFound_ = 0; }
    // The notification service was found; only errors keep counting.
    void ServiceFound() { notFound_ = 0; }
    unsigned Errors() const { return errors_; }
    unsigned NotFound() const { return notFound_; }

    FailurePlan Plan(GattOutcome o, uint8_t attError = 0) {
        FailurePlan p;
        switch (o) {
        case GattOutcome::NotFound:
            ++notFound_;
            if (notFound_ < kNotFoundTries) { p.state = NotifyState::Starting; p.retryMs = kNotFoundRetryMs; }
            else { p.state = NotifyState::NotSupported; p.retryMs = kNotSupportedRetryMs; }
            return p;
        case GattOutcome::AccessDenied:
        case GattOutcome::SharingViolation:
            p.state = NotifyState::AccessDenied;
            p.retryMs = kAccessDeniedRetryMs;
            return p;
        case GattOutcome::ProtocolError:
            if (IsConsentAttError(attError)) {
                p.state = NotifyState::ConsentNeeded;
                p.retryMs = kConsentRetryMs;
                return p;
            }
            break;
        case GattOutcome::NotConnected:
            // Waiting for the link is not an error: the input link and Windows decide when it is up.
            p.state = NotifyState::Starting;
            p.retryMs = kLinkWaitMs;
            p.linkGone = true;
            return p;
        case GattOutcome::Unreachable: {
            p.state = NotifyState::Starting;
            p.linkGone = true;
            const uint64_t step = NextError();
            p.retryMs = step > kLinkWaitMs ? step : kLinkWaitMs;
            return p;
        }
        default:
            break;
        }
        p.state = NotifyState::Error;
        p.retryMs = NextError();
        return p;
    }

 private:
    uint64_t NextError() {
        const unsigned i = errors_ < 3 ? errors_ : 3;
        if (errors_ < 1000) ++errors_;
        return kErrorStepsMs[i];
    }

    unsigned errors_ = 0, notFound_ = 0;
};

// ---- Waiting for one Bluetooth step ----
// Thrown out of a wait when Stop is called; the worker then tears down and exits.
struct StopRequested {};
// Thrown out of a wait when the target phone changed; the worker then ends the session.
struct TargetChanged {};
// Thrown before a radio step when input started; the attempt is given up and stays due.
struct InputBusy {
    const char* step = "";
};

// A step that did not succeed. step and detail are fixed text or status names, never phone data.
struct StepError {
    GattOutcome outcome = GattOutcome::Failed;
    const char* step = "";
    uint8_t att = 0;
    uint32_t hr = 0;
    std::string detail;  // replaces "<step> <outcome>" in the log line when set
};

enum class WaitInterrupt { None, Stop, TargetChanged };

constexpr uint32_t kWaitTimeoutHr = 0x800705B4;  // HRESULT_FROM_WIN32(ERROR_TIMEOUT)

// Waits for one WinRT async operation (IAsyncAction or IAsyncOperation<T>). Its Completed handler
// is set exactly once (a second assignment throws E_ILLEGAL_DELEGATE_ASSIGNMENT, so wait_for must
// never be called in a loop), and the handler only sets an event. Then waits on {that event,
// wake} for at most timeoutMs in all. wake is an auto-reset event that Stop and a change of target
// set; nullptr makes a wait that nothing interrupts. After each wake interrupted() says whether to
// give up. On a timeout or an interruption cancel() is called (it must not throw) and StepError
// TimedOut, StopRequested or TargetChanged is thrown. Otherwise returns op.GetResults(), which
// throws the operation's own error.
template <typename Op, typename Interrupted, typename Cancel>
auto AwaitOperation(Op const& op, uint32_t timeoutMs, const char* what, HANDLE wake, Interrupted&& interrupted,
                    Cancel&& cancel) -> decltype(op.GetResults()) {
    std::shared_ptr<void> done(CreateEventW(nullptr, TRUE, FALSE, nullptr), [](void* h) {
        if (h) CloseHandle(h);
    });
    if (!done.get()) {
        StepError e;
        e.step = what;
        e.hr = HRESULT_FROM_WIN32(GetLastError());
        e.detail = std::string(what) + ": no wait event";
        throw e;
    }
    // The handler keeps the event alive: it can run after this function has returned.
    op.Completed([done](auto const&, auto) { SetEvent(done.get()); });
    const uint64_t end = GetTickCount64() + timeoutMs;
    const HANDLE handles[2] = {done.get(), wake};
    const DWORD count = wake ? 2 : 1;
    for (;;) {
        const WaitInterrupt why = wake ? interrupted() : WaitInterrupt::None;
        const uint64_t now = GetTickCount64();
        if (why == WaitInterrupt::None && now < end) {
            const DWORD left = static_cast<DWORD>(end - now);
            const DWORD r = WaitForMultipleObjects(count, handles, FALSE, left);
            if (r == WAIT_OBJECT_0) return op.GetResults();
            if (r == WAIT_OBJECT_0 + 1 || r == WAIT_TIMEOUT) continue;  // check why, or the deadline
            StepError e;
            e.step = what;
            e.hr = HRESULT_FROM_WIN32(GetLastError());
            e.detail = std::string(what) + ": wait failed";
            cancel();
            throw e;
        }
        cancel();
        if (why == WaitInterrupt::Stop) throw StopRequested();
        if (why == WaitInterrupt::TargetChanged) throw TargetChanged();
        StepError e;
        e.outcome = GattOutcome::TimedOut;
        e.step = what;
        e.hr = kWaitTimeoutHr;
        throw e;
    }
}

}  // namespace ancs
