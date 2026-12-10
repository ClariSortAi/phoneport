#pragma once
// In-memory store of iPhone notifications (ANCS). No Bluetooth API, no disk, no log.
// All methods are thread-safe. The store mutex is a leaf lock: nothing is called while it is held.
// Ticks are GetTickCount64() milliseconds, the clock the rest of the receiver uses.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

enum class NotifyState { Off, NoPhone, Starting, ConsentNeeded, Active, NotSupported, AccessDenied, Error, SelfTest };

struct NotificationRecord {
    uint64_t seq = 0, firstSeq = 0;      // seq rises by one per published change; firstSeq identifies the notification ("n" + firstSeq)
    uint32_t uid = 0;                    // phone's id, valid for one session only; never logged, never sent on the pipe
    uint8_t event = 0, flags = 0, category = 0, categoryCount = 0;
    std::string appId, appName, title, subtitle, message, phoneDate;   // UTF-8, already cleaned
    uint32_t messageSize = 0;
    uint64_t receivedUnixMs = 0;
    bool removed = false, attributesMissing = false, textHiddenByPhone = false;
};

struct NotificationQuery {
    std::string instance; uint64_t after = 0; bool hasAfter = false;
    size_t limit = 20; std::string app, category;
    bool includePreexisting = true, includeRemoved = false, includeSilent = true;
};

struct NotificationPage {
    std::string instance; NotifyState state = NotifyState::Off;
    uint64_t cursor = 0, head = 0, oldest = 0;
    bool reset = false, gap = false, more = false;
    std::vector<NotificationRecord> records;
};

// ANCS numbers kept in NotificationRecord (Apple ANCS specification, Appendix).
namespace notify {
constexpr uint8_t kEventAdded = 0, kEventModified = 1, kEventRemoved = 2;
constexpr uint8_t kFlagSilent = 1u << 0, kFlagImportant = 1u << 1, kFlagPreExisting = 1u << 2,
                  kFlagPositiveAction = 1u << 3, kFlagNegativeAction = 1u << 4;
constexpr uint8_t kCategoryIncomingCall = 1;
constexpr uint8_t kCategoryCount = 12;

// State names used by the status bar, the pipe and iosctl.
inline const char* StateName(NotifyState s) {
    switch (s) {
    case NotifyState::Off: return "off";
    case NotifyState::NoPhone: return "no_phone";
    case NotifyState::Starting: return "starting";
    case NotifyState::ConsentNeeded: return "consent_needed";
    case NotifyState::Active: return "active";
    case NotifyState::NotSupported: return "not_supported";
    case NotifyState::AccessDenied: return "access_denied";
    case NotifyState::Error: return "error";
    case NotifyState::SelfTest: return "selftest";
    }
    return "error";
}

// Category names for the pipe and the MCP enum. Unknown numbers map to "other".
inline const char* CategoryName(uint8_t category) {
    static const char* const names[kCategoryCount] = {
        "other", "incoming_call", "missed_call", "voicemail", "social", "schedule",
        "email", "news", "health_and_fitness", "business_and_finance", "location", "entertainment"};
    return category < kCategoryCount ? names[category] : names[0];
}

inline const char* EventName(uint8_t event) {
    return event == kEventRemoved ? "removed" : event == kEventModified ? "modified" : "added";
}

// Zeroes every byte of the string's buffer (size grows to capacity), keeping the allocation.
inline void ZeroText(std::string& s) {
    if (!s.capacity()) return;
    s.resize(s.capacity());
    SecureZeroMemory(&s[0], s.size());
}

// Zeroes the buffer, then empties the string.
inline void WipeText(std::string& s) {
    ZeroText(s);
    s.clear();
}

inline void WipeRecordText(NotificationRecord& r) {
    WipeText(r.appId); WipeText(r.appName); WipeText(r.title);
    WipeText(r.subtitle); WipeText(r.message); WipeText(r.phoneDate);
    r.messageSize = 0;
}

inline bool EqualsNoCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char x = static_cast<unsigned char>(a[i]), y = static_cast<unsigned char>(b[i]);
        if (x >= 'A' && x <= 'Z') x = static_cast<unsigned char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<unsigned char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

inline uint64_t TickNow() { return GetTickCount64(); }
}  // namespace notify

class NotificationStore {
 public:
    explicit NotificationStore(size_t cap = 200, uint64_t ttlMs = 60 * 60 * 1000)
        : cap_(cap ? cap : 1), ttlMs_(ttlMs), instance_(NewInstance(std::string())) {}

    ~NotificationStore() {
        {
            std::lock_guard<std::mutex> lk(lm_);
            lstop_ = true;
        }
        lcv_.notify_all();
        if (notifier_.joinable()) notifier_.join();
        std::lock_guard<std::mutex> lock(m_);
        for (auto& e : entries_) notify::WipeRecordText(e.r);
    }

    NotificationStore(const NotificationStore&) = delete;
    NotificationStore& operator=(const NotificationStore&) = delete;

    std::string Instance() const {
        std::lock_guard<std::mutex> lock(m_);
        return instance_;
    }

    // Wipes text (zeroed), new instance, wakes waiters, notifies listener. State and app filter stay.
    // seq keeps counting; the head at this moment becomes the cursor of every reset answer.
    void Reset() {
        {
            std::lock_guard<std::mutex> lock(m_);
            for (auto& e : entries_) notify::WipeRecordText(e.r);
            entries_.clear();
            for (auto& a : appsSeen_) { notify::WipeText(a.first); notify::WipeText(a.second); }
            appsSeen_.clear();
            if (head_ > droppedMax_) droppedMax_ = head_;
            resetBase_ = head_;
            instance_ = NewInstance(instance_);
        }
        cv_.notify_all();
        Changed();
    }

    // Empty = all apps. Drops stored records of other apps (tombstones carry no app and stay).
    void SetAppFilter(std::vector<std::string> appIds) {
        bool dropped = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            for (auto& id : filter_) notify::WipeText(id);
            filter_.clear();
            for (auto& id : appIds) if (!id.empty()) filter_.push_back(id);
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (!it->r.removed && !AllowedLocked(it->r.appId)) {
                    if (it->r.seq > droppedMax_) droppedMax_ = it->r.seq;
                    notify::WipeRecordText(it->r);
                    it = entries_.erase(it);
                    dropped = true;
                } else {
                    ++it;
                }
            }
        }
        if (dropped) { cv_.notify_all(); Changed(); }
    }

    // Adds a notification, or replaces the live record with the same uid (keeping firstSeq).
    // Ignored if the app is filtered out. A record with removed set acts as MarkRemoved.
    void Publish(NotificationRecord r, uint64_t nowTick) {
        if (r.removed) {
            const uint32_t uid = r.uid;
            notify::WipeRecordText(r);
            MarkRemoved(uid, nowTick);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!AllowedLocked(r.appId)) { notify::WipeRecordText(r); return; }
            ExpireLocked(nowTick);
            uint64_t firstSeq = 0;
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (!it->r.removed && it->r.uid == r.uid) {
                    firstSeq = it->r.firstSeq;
                    notify::WipeRecordText(it->r);
                    entries_.erase(it);
                    break;
                }
            }
            r.seq = ++head_;
            r.firstSeq = firstSeq ? firstSeq : r.seq;
            r.removed = false;
            if (!r.receivedUnixMs) r.receivedUnixMs = UnixMsNow();
            NoteAppLocked(r.appId, r.appName);
            entries_.push_back(Entry{std::move(r), nowTick});
            while (entries_.size() > cap_) DropFrontLocked();
        }
        cv_.notify_all();
        Changed();
    }

    // Turns the live record into a tombstone with no text and a new seq. Unknown uid: ignored.
    void MarkRemoved(uint32_t uid, uint64_t nowTick) {
        {
            std::lock_guard<std::mutex> lock(m_);
            ExpireLocked(nowTick);
            auto it = entries_.begin();
            for (; it != entries_.end(); ++it) if (!it->r.removed && it->r.uid == uid) break;
            if (it == entries_.end()) return;
            // Wiped in place first: moving a short string copies its inline bytes and leaves them
            // in the slot that erase() frees.
            notify::WipeRecordText(it->r);
            Entry e = std::move(*it);
            entries_.erase(it);
            e.r.removed = true;
            e.r.event = notify::kEventRemoved;
            e.r.attributesMissing = false;
            e.r.textHiddenByPhone = false;
            e.r.seq = ++head_;
            e.tick = nowTick;
            entries_.push_back(std::move(e));
        }
        cv_.notify_all();
        Changed();
    }

    void SetState(NotifyState s, uint32_t hresult = 0, uint8_t attError = 0) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            changed = state_ != s || hresult_ != hresult || attError_ != attError;
            state_ = s; hresult_ = hresult; attError_ = attError;
        }
        if (changed) { cv_.notify_all(); Changed(); }
    }

    NotifyState State() const {
        std::lock_guard<std::mutex> lock(m_);
        return state_;
    }

    NotificationPage Read(const NotificationQuery& q, uint64_t nowTick) {
        bool expired = false;
        NotificationPage page;
        {
            std::lock_guard<std::mutex> lock(m_);
            expired = ExpireLocked(nowTick);
            page = ReadLocked(q);
        }
        if (expired) Changed();
        return page;
    }

    // Returns when a matching change exists, the instance or state changes, stop is set, or the
    // deadline (a GetTickCount64 value) passes.
    NotificationPage Wait(const NotificationQuery& q, uint64_t deadlineTick, const std::atomic<bool>& stop) {
        bool expired = false;
        NotificationPage page;
        {
            std::unique_lock<std::mutex> lock(m_);
            const NotifyState startState = state_;
            const std::string startInstance = instance_;
            for (;;) {
                const uint64_t now = notify::TickNow();
                if (ExpireLocked(now)) expired = true;
                page = ReadLocked(q);
                if (!page.records.empty() || page.reset || page.gap || state_ != startState ||
                    instance_ != startInstance || stop.load() || now >= deadlineTick) break;
                const uint64_t left = deadlineTick - now;
                cv_.wait_for(lock, std::chrono::milliseconds(left < 50 ? left : 50));
            }
        }
        if (expired) Changed();
        return page;
    }

    // Called on the store's notifier thread, outside every store lock, at most once per 100 ms.
    // A change inside the 100 ms still produces one later call. The listener must not block.
    void SetListener(std::function<void()> changed) {
        std::lock_guard<std::mutex> lk(lm_);
        listener_ = std::move(changed);
        if (listener_ && !notifier_.joinable()) notifier_ = std::thread([this] { NotifierLoop(); });
    }

    std::vector<std::pair<std::string, std::string>> AppsSeen() const {
        std::lock_guard<std::mutex> lock(m_);
        return appsSeen_;
    }

 private:
    struct Entry { NotificationRecord r; uint64_t tick = 0; };
    static constexpr size_t kMaxAppsSeen = 256;
    static constexpr uint64_t kListenerSpacingMs = 100;

    static std::string NewInstance(const std::string& previous) {
        std::random_device rd;
        for (;;) {
            const uint64_t v = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
            char text[17] = {};
            std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
            if (previous != text) return text;
        }
    }

    static uint64_t UnixMsNow() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    }

    bool AllowedLocked(const std::string& appId) const {
        if (filter_.empty()) return true;
        for (const auto& id : filter_) if (notify::EqualsNoCase(id, appId)) return true;
        return false;
    }

    void NoteAppLocked(const std::string& appId, const std::string& appName) {
        if (appId.empty()) return;
        for (auto& a : appsSeen_) {
            if (a.first == appId) {
                if (!appName.empty() && a.second != appName) { notify::WipeText(a.second); a.second = appName; }
                return;
            }
        }
        if (appsSeen_.size() < kMaxAppsSeen) appsSeen_.emplace_back(appId, appName);
    }

    void DropFrontLocked() {
        Entry& e = entries_.front();
        if (e.r.seq > droppedMax_) droppedMax_ = e.r.seq;
        notify::WipeRecordText(e.r);
        entries_.pop_front();
    }

    bool ExpireLocked(uint64_t nowTick) {
        // Entries are in rising seq order, and a replaced or removed record moves to the back with
        // its new tick, so ticks rise too; the sweep stays simple and covers any caller tick order.
        bool any = false;
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (nowTick >= it->tick && nowTick - it->tick >= ttlMs_) {
                if (it->r.seq > droppedMax_) droppedMax_ = it->r.seq;
                notify::WipeRecordText(it->r);
                it = entries_.erase(it);
                any = true;
            } else {
                ++it;
            }
        }
        return any;
    }

    bool MatchesLocked(const NotificationRecord& r, const NotificationQuery& q) const {
        if (r.removed && !q.includeRemoved) return false;
        if (!q.includePreexisting && (r.flags & notify::kFlagPreExisting)) return false;
        if (!q.includeSilent && (r.flags & notify::kFlagSilent)) return false;
        if (!q.category.empty() && q.category != notify::CategoryName(r.category)) return false;
        // A tombstone carries no app; it passes the app filter and reveals only its id.
        if (!q.app.empty() && !r.removed && !notify::EqualsNoCase(q.app, r.appId) &&
            !notify::EqualsNoCase(q.app, r.appName)) return false;
        return true;
    }

    // Reset answer (reset true, no records, cursor = the head at the last Reset, 0 for a new store):
    // a query for another instance; a query with after and no instance (the cursor may belong to
    // another store); a cursor ahead of head. Continuing from that cursor with the page's instance
    // returns every record published since the reset.
    NotificationPage ReadLocked(const NotificationQuery& q) const {
        NotificationPage page;
        page.instance = instance_;
        page.state = state_;
        page.head = head_;
        page.oldest = entries_.empty() ? head_ : entries_.front().r.seq;  // entries are in rising seq order
        page.cursor = head_;
        const bool otherInstance = !q.instance.empty() && q.instance != instance_;
        const bool unanchored = q.hasAfter && q.instance.empty();
        if (otherInstance || unanchored || (q.hasAfter && q.after > head_)) {
            page.reset = true;
            page.cursor = resetBase_;
            return page;
        }
        const size_t limit = (std::max)(static_cast<size_t>(1), (std::min)(q.limit, cap_));
        if (!q.hasAfter) {
            std::vector<const NotificationRecord*> picked;
            size_t matched = 0;
            for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
                if (!MatchesLocked(it->r, q)) continue;
                ++matched;
                if (picked.size() < limit) picked.push_back(&it->r);
            }
            page.more = matched > picked.size();
            for (auto it = picked.rbegin(); it != picked.rend(); ++it) page.records.push_back(**it);
            return page;
        }
        page.gap = q.after < droppedMax_;
        for (const auto& e : entries_) {
            if (e.r.seq <= q.after || !MatchesLocked(e.r, q)) continue;
            if (page.records.size() == limit) { page.more = true; break; }
            page.records.push_back(e.r);
        }
        if (page.more) page.cursor = page.records.back().seq;
        return page;
    }

    void Changed() {
        {
            std::lock_guard<std::mutex> lk(lm_);
            if (!listener_) return;
            pending_ = true;
        }
        lcv_.notify_all();
    }

    void NotifierLoop() {
        using clock = std::chrono::steady_clock;
        std::unique_lock<std::mutex> lk(lm_);
        bool called = false;
        clock::time_point last{};
        for (;;) {
            lcv_.wait(lk, [this] { return lstop_ || pending_; });
            if (lstop_) return;
            if (called) {
                const auto due = last + std::chrono::milliseconds(kListenerSpacingMs);
                if (clock::now() < due) {
                    lcv_.wait_until(lk, due, [this] { return lstop_; });
                    if (lstop_) return;
                    if (clock::now() < due) continue;
                }
            }
            pending_ = false;
            std::function<void()> fn = listener_;
            last = clock::now();
            called = true;
            lk.unlock();
            if (fn) fn();
            lk.lock();
        }
    }

    const size_t cap_;
    const uint64_t ttlMs_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<Entry> entries_;
    std::vector<std::string> filter_;
    std::vector<std::pair<std::string, std::string>> appsSeen_;
    std::string instance_;
    uint64_t head_ = 0, droppedMax_ = 0, resetBase_ = 0;
    NotifyState state_ = NotifyState::Off;
    uint32_t hresult_ = 0;
    uint8_t attError_ = 0;

    std::mutex lm_;
    std::condition_variable lcv_;
    std::function<void()> listener_;
    bool pending_ = false, lstop_ = false;
    std::thread notifier_;
};
