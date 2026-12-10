#pragma once
// Apple Notification Center Service (ANCS) byte formats: pure code, no Bluetooth API, no log.
// Source: Apple ANCS specification (Specification and Appendix pages, 2014-10-20).
//   Notification Source: EventID u8 | EventFlags u8 | CategoryID u8 | CategoryCount u8 | NotificationUID u32 LE
//   Get Notification Attributes: 0x00 | uid u32 LE | 0x00 | 0x01 <256 LE> | 0x02 <256 LE> | 0x03 <1024 LE> | 0x04 | 0x05
//   Get App Attributes: 0x01 | appId UTF-8 | 0x00 | 0x00 (DisplayName)
//   Data Source reply: command | uid u32 LE (or appId NUL) | { attrId u8 | len u16 LE | value[len] }*
// One request is outstanding at a time. A reply is accepted only if it matches it.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ancs {

constexpr uint8_t kEventAdded = 0, kEventModified = 1, kEventRemoved = 2;
constexpr uint8_t kFlagSilent = 1u << 0, kFlagImportant = 1u << 1, kFlagPreExisting = 1u << 2;
constexpr uint8_t kCategoryIncomingCall = 1;
constexpr uint8_t kCommandGetNotificationAttributes = 0, kCommandGetAppAttributes = 1;
constexpr uint8_t kAttrAppIdentifier = 0, kAttrTitle = 1, kAttrSubtitle = 2, kAttrMessage = 3,
                  kAttrMessageSize = 4, kAttrDate = 5;
constexpr uint8_t kAppAttrDisplayName = 0;
constexpr uint16_t kMaxTitle = 256, kMaxSubtitle = 256, kMaxMessage = 1024;
constexpr size_t kMaxPlainAttr = 256;   // AppIdentifier, MessageSize, Date, DisplayName (no max in the request)
constexpr size_t kMaxAppIdBytes = 255;  // longest app id sent in a Get App Attributes request
constexpr size_t kMaxReplyBytes = 4096; // a longer reply is a protocol error
constexpr uint64_t kReassemblyTimeoutMs = 3000;

// Overwrites memory so it cannot be optimised away.
inline void Wipe(void* p, size_t n) {
    volatile unsigned char* v = static_cast<volatile unsigned char*>(p);
    while (n--) *v++ = 0;
}

inline void WipeString(std::string& s) {
    if (s.capacity()) { s.resize(s.capacity()); Wipe(&s[0], s.size()); }
    s.clear();
}

// ---- Notification Source ----

struct NotificationEvent {
    uint8_t eventId = 0, flags = 0, categoryId = 0, categoryCount = 0;
    uint32_t uid = 0;
};

enum class EventParse { Ok, BadLength, UnknownEvent };

inline EventParse ParseNotificationSource(const uint8_t* p, size_t n, NotificationEvent& out) {
    if (!p || n != 8) return EventParse::BadLength;
    NotificationEvent e;
    e.eventId = p[0]; e.flags = p[1]; e.categoryId = p[2]; e.categoryCount = p[3];
    e.uid = static_cast<uint32_t>(p[4]) | static_cast<uint32_t>(p[5]) << 8 |
            static_cast<uint32_t>(p[6]) << 16 | static_cast<uint32_t>(p[7]) << 24;
    if (e.eventId > kEventRemoved) return EventParse::UnknownEvent;
    out = e;  // an unknown category keeps its number; names map it to "other"
    return EventParse::Ok;
}

// ---- Control Point requests ----

inline void PutU16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>(x >> 8));
}

inline std::vector<uint8_t> BuildGetNotificationAttributes(uint32_t uid) {
    std::vector<uint8_t> v;
    v.reserve(17);
    v.push_back(kCommandGetNotificationAttributes);
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(uid >> (8 * i)));
    v.push_back(kAttrAppIdentifier);
    v.push_back(kAttrTitle); PutU16(v, kMaxTitle);
    v.push_back(kAttrSubtitle); PutU16(v, kMaxSubtitle);
    v.push_back(kAttrMessage); PutU16(v, kMaxMessage);
    v.push_back(kAttrMessageSize);
    v.push_back(kAttrDate);
    return v;
}

// Empty result when the app id is empty, too long or contains a NUL: such a request cannot be framed.
inline std::vector<uint8_t> BuildGetAppAttributes(const std::string& appId) {
    std::vector<uint8_t> v;
    if (appId.empty() || appId.size() > kMaxAppIdBytes || appId.find('\0') != std::string::npos) return v;
    v.reserve(appId.size() + 3);
    v.push_back(kCommandGetAppAttributes);
    v.insert(v.end(), appId.begin(), appId.end());
    v.push_back(0);
    v.push_back(kAppAttrDisplayName);
    return v;
}

// ---- Text cleaning ----

struct CleanStats {
    uint32_t removed = 0;          // invisible, direction, filler, tag and control characters (see below)
    uint32_t replaced = 0;         // invalid UTF-8 sequences turned into U+FFFD
    uint32_t trimmedPartial = 0;   // an incomplete character at the end (the phone cuts at a byte limit)
    uint32_t cut = 0;              // output stopped at maxBytes, at a character boundary
};

// Always removed: characters that draw as nothing (or are not text) and so could carry text the
// panel does not show. U+00AD, U+034F, U+061C, U+115F, U+1160, U+17B4, U+17B5, U+180B..U+180F,
// U+200B, U+200E, U+200F, U+202A..U+202E, U+2060..U+206F, U+3164, U+FE00..U+FE0D, U+FEFF, U+FFA0,
// U+FFF0..U+FFFB, U+1BCA0..U+1BCA3, U+1D173..U+1D17A, U+E0000..U+E0FFF (tags and variation
// selectors supplement), every noncharacter, controls below 0x20 except tab and newline, DEL and
// the C1 controls U+0080..U+009F. Private-use characters stay (the Apple logo is U+F8FF).
// U+200C, U+200D, U+FE0E and U+FE0F are decided by CleanText from their neighbours.
inline bool IsRemovedCodePoint(uint32_t cp) {
    if (cp < 0x20) return cp != 0x09 && cp != 0x0A;
    if (cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) return true;
    if (cp == 0x00AD || cp == 0x034F || cp == 0x061C || cp == 0x115F || cp == 0x1160) return true;
    if (cp == 0x17B4 || cp == 0x17B5 || (cp >= 0x180B && cp <= 0x180F)) return true;
    if (cp == 0x200B || cp == 0x200E || cp == 0x200F) return true;
    if (cp >= 0x202A && cp <= 0x202E) return true;
    if (cp >= 0x2060 && cp <= 0x206F) return true;
    if (cp == 0x3164 || (cp >= 0xFE00 && cp <= 0xFE0D) || cp == 0xFEFF || cp == 0xFFA0) return true;
    if (cp >= 0xFFF0 && cp <= 0xFFFB) return true;
    if (cp >= 0x1BCA0 && cp <= 0x1BCA3) return true;
    if (cp >= 0x1D173 && cp <= 0x1D17A) return true;
    if (cp >= 0xE0000 && cp <= 0xE0FFF) return true;
    if (cp >= 0xFDD0 && cp <= 0xFDEF) return true;   // noncharacters
    return (cp & 0xFFFE) == 0xFFFE;                  // U+xFFFE and U+xFFFF in every plane
}

// Zero-width non-joiner and joiner: kept (Persian, Indic scripts, joined emoji), but a run of them
// becomes one, and one at the very start or end of a field is removed.
inline bool IsJoiner(uint32_t cp) { return cp == 0x200C || cp == 0x200D; }

// Text and emoji presentation selectors: kept only directly after a kept character that is not
// itself a variation selector.
inline bool IsPresentationSelector(uint32_t cp) { return cp == 0xFE0E || cp == 0xFE0F; }

inline size_t EncodeUtf8(uint32_t cp, char out[4]) {
    if (cp < 0x80) { out[0] = static_cast<char>(cp); return 1; }
    if (cp < 0x800) {
        out[0] = static_cast<char>(0xC0 | (cp >> 6));
        out[1] = static_cast<char>(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = static_cast<char>(0xE0 | (cp >> 12));
        out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = static_cast<char>(0xF0 | (cp >> 18));
    out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[3] = static_cast<char>(0x80 | (cp & 0x3F));
    return 4;
}

// Decodes UTF-8 strictly (no overlongs, no surrogates, nothing above U+10FFFF), replaces invalid
// sequences with U+FFFD, trims an incomplete character at the end, removes the characters above
// (joiners and presentation selectors by their rules), and stops at maxBytes on a character
// boundary. Never reads outside p[0..n).
inline std::string CleanText(const uint8_t* p, size_t n, size_t maxBytes, CleanStats* stats = nullptr) {
    CleanStats local;
    CleanStats& st = stats ? *stats : local;
    std::string out;
    if (!p || !n || !maxBytes) return out;
    out.reserve(maxBytes < n * 3 ? maxBytes : n * 3);  // no reallocation, so no stray copies of text
    char enc[4] = {};
    uint32_t joiner = 0;        // a joiner held back until a kept character follows it
    bool prevKept = false;      // the previous input character went to the output
    bool prevSelector = false;  // and it was a presentation selector
    size_t i = 0;
    while (i < n) {
        const uint8_t b = p[i];
        uint32_t cp = 0;
        size_t need = 0;
        uint8_t lo = 0x80, hi = 0xBF;
        if (b < 0x80) { cp = b; }
        else if (b >= 0xC2 && b <= 0xDF) { need = 1; cp = b & 0x1Fu; }
        else if (b >= 0xE0 && b <= 0xEF) {
            need = 2; cp = b & 0x0Fu;
            if (b == 0xE0) lo = 0xA0;
            if (b == 0xED) hi = 0x9F;
        } else if (b >= 0xF0 && b <= 0xF4) {
            need = 3; cp = b & 0x07u;
            if (b == 0xF0) lo = 0x90;
            if (b == 0xF4) hi = 0x8F;
        } else {
            need = SIZE_MAX;  // never a lead byte
        }
        size_t used = 1;
        bool valid = need != SIZE_MAX;
        if (valid && need) {
            for (size_t k = 1; k <= need; ++k) {
                if (i + k >= n) {  // ran out of input inside a character
                    ++st.trimmedPartial;
                    if (joiner) ++st.removed;  // it would end the field
                    Wipe(enc, sizeof enc);
                    return out;
                }
                const uint8_t c = p[i + k];
                const uint8_t l = k == 1 ? lo : 0x80, h = k == 1 ? hi : 0xBF;
                if (c < l || c > h) { valid = false; break; }
                cp = (cp << 6) | (c & 0x3Fu);
                ++used;
            }
        }
        if (!valid) { cp = 0xFFFD; ++st.replaced; }
        i += used;
        if (IsRemovedCodePoint(cp)) { ++st.removed; prevKept = false; continue; }
        if (IsJoiner(cp)) {
            // At the start of the field, or after another joiner (also with removed characters
            // between them): removed. Otherwise held until a kept character follows.
            if (out.empty() || joiner) ++st.removed;
            else joiner = cp;
            prevKept = false;
            continue;
        }
        const bool selector = IsPresentationSelector(cp);
        if (selector && (!prevKept || prevSelector)) { ++st.removed; prevKept = false; continue; }
        const size_t len = EncodeUtf8(cp, enc);
        const size_t joinerLen = joiner ? 3 : 0;  // U+200C and U+200D are 3 bytes in UTF-8
        if (out.size() + joinerLen + len > maxBytes) {
            ++st.cut;
            if (joiner) ++st.removed;  // it would end the field
            joiner = 0;
            break;
        }
        if (joiner) {
            char j[4];
            out.append(j, EncodeUtf8(joiner, j));
            joiner = 0;
        }
        out.append(enc, len);
        prevKept = true;
        prevSelector = selector;
    }
    if (joiner) ++st.removed;  // a joiner at the very end of the field
    Wipe(enc, sizeof enc);
    return out;
}

// ---- Values ----

// "yyyyMMdd'T'HHmmss" (phone local time) -> "yyyy-MM-ddTHH:mm:ss". False and empty out on anything else.
inline bool PhoneDateToIso(const char* s, size_t n, std::string& out) {
    out.clear();
    if (!s || n != 15 || s[8] != 'T') return false;
    for (size_t i = 0; i < 15; ++i) if (i != 8 && (s[i] < '0' || s[i] > '9')) return false;
    auto num = [s](size_t at, size_t len) {
        unsigned v = 0;
        for (size_t i = 0; i < len; ++i) v = v * 10 + static_cast<unsigned>(s[at + i] - '0');
        return v;
    };
    const unsigned month = num(4, 2), day = num(6, 2), hour = num(9, 2), minute = num(11, 2), second = num(13, 2);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) return false;
    out.reserve(19);
    out.append(s, 4); out += '-'; out.append(s + 4, 2); out += '-'; out.append(s + 6, 2);
    out += 'T'; out.append(s + 9, 2); out += ':'; out.append(s + 11, 2); out += ':'; out.append(s + 13, 2);
    return true;
}

// MessageSize is "a string that represents the integral value of the message size".
// False for an empty value, a non-digit or more than 10 digits; the value saturates at 2^32-1.
inline bool ParseMessageSize(const uint8_t* p, size_t n, uint32_t& out) {
    out = 0;
    if (!p || !n || n > 10) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9') return false;
        v = v * 10 + (p[i] - '0');
    }
    out = v > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(v);
    return true;
}

// ---- Data Source replies ----

struct NotificationAttributes {
    uint32_t uid = 0;
    std::string appId, title, subtitle, message, phoneDate;  // cleaned; phoneDate in ISO form or empty
    uint32_t messageSize = 0;
    bool hasMessageSize = false;
    size_t rawTitleLen = 0, rawSubtitleLen = 0, rawMessageLen = 0;  // lengths as the phone sent them
    CleanStats stats;
};

struct AppAttributes {
    std::string appId, displayName;
    CleanStats stats;
};

inline void WipeAttributes(NotificationAttributes& a) {
    WipeString(a.appId); WipeString(a.title); WipeString(a.subtitle);
    WipeString(a.message); WipeString(a.phoneDate);
    a.uid = 0; a.messageSize = 0; a.hasMessageSize = false;
    a.rawTitleLen = a.rawSubtitleLen = a.rawMessageLen = 0;
}

inline void WipeAttributes(AppAttributes& a) {
    WipeString(a.appId); WipeString(a.displayName);
}

enum class RequestKind { None, Notification, App };
enum class FeedStatus { Ignored, Pending, Resync, Complete, Failed };
enum class FailReason { None, Timeout, Protocol, Cancelled };

struct ReassemblerCounters {
    uint32_t completed = 0, resyncs = 0, protocolErrors = 0, timeouts = 0, cancelled = 0, ignoredChunks = 0,
             trailingBytes = 0;
};

class Reassembler {
 public:
    Reassembler() { buffer_.reserve(kMaxReplyBytes); }
    ~Reassembler() { Clear(); WipeAttributes(notification_); WipeAttributes(app_); WipeString(appId_); }
    Reassembler(const Reassembler&) = delete;
    Reassembler& operator=(const Reassembler&) = delete;

    bool Busy() const { return kind_ != RequestKind::None; }
    RequestKind Kind() const { return kind_; }
    uint32_t Uid() const { return uid_; }
    const std::string& AppId() const { return appId_; }
    size_t BufferedBytes() const { return buffer_.size(); }
    size_t BufferCapacity() const { return buffer_.capacity(); }
    FailReason LastFailure() const { return failure_; }
    const ReassemblerCounters& Counters() const { return counters_; }

    // Starts the one outstanding request. A request still outstanding is cancelled first.
    void ExpectNotification(uint32_t uid, uint64_t nowTick) {
        Begin(nowTick);
        kind_ = RequestKind::Notification;
        uid_ = uid;
    }

    void ExpectApp(const std::string& appId, uint64_t nowTick) {
        Begin(nowTick);
        if (appId.empty() || appId.size() > kMaxAppIdBytes) { kind_ = RequestKind::None; return; }
        kind_ = RequestKind::App;
        appId_ = appId;
    }

    // The Control Point write of the outstanding request completed: the 3 s reply clock starts
    // again from here, so a slow write does not use up the time the phone has to answer.
    void RequestSent(uint64_t nowTick) {
        if (Busy()) started_ = nowTick;
    }

    // For checks: parses n bytes at b as a whole reply buffer for the outstanding request, the
    // way Feed parses its own buffer, reading only b[0..n). Nothing is kept: the request stays
    // outstanding and a parsed record is wiped. Ignored when no request is outstanding.
    FeedStatus ProbeParse(const uint8_t* b, size_t n) const {
        if (!Busy() || !b || !n) return FeedStatus::Ignored;
        if (n > kMaxReplyBytes) return FeedStatus::Failed;
        size_t consumed = 0;
        NotificationAttributes na;
        AppAttributes aa;
        const Parse p = kind_ == RequestKind::Notification ? ParseNotification(b, n, na, consumed)
                                                           : ParseApp(b, n, aa, consumed);
        WipeAttributes(na);
        WipeAttributes(aa);
        switch (p) {
        case Parse::NeedMore: return FeedStatus::Pending;
        case Parse::Mismatch: return FeedStatus::Resync;
        case Parse::Error: return FeedStatus::Failed;
        case Parse::Complete: return FeedStatus::Complete;
        }
        return FeedStatus::Pending;
    }

    // Forgets everything, including counters and an untaken record (new link session).
    void Reset() {
        Clear();
        kind_ = RequestKind::None;
        WipeString(appId_);
        uid_ = 0;
        started_ = 0;
        failure_ = FailReason::None;
        WipeAttributes(notification_);
        WipeAttributes(app_);
        haveNotification_ = haveApp_ = false;
        counters_ = ReassemblerCounters();
    }

    // The request failed outside the Data Source (the Control Point write failed or the phone
    // answered 0xA0..0xA3, after which no Data Source data follows).
    void Cancel() {
        if (!Busy()) return;
        ++counters_.cancelled;
        Fail(FailReason::Cancelled);
    }

    // True once when the outstanding request has run past the 3 s timeout; the request is then over.
    bool CheckTimeout(uint64_t nowTick) {
        if (!Busy() || nowTick < started_ || nowTick - started_ < kReassemblyTimeoutMs) return false;
        ++counters_.timeouts;
        Fail(FailReason::Timeout);
        return true;
    }

    // One Data Source value (one GATT notification).
    FeedStatus Feed(const uint8_t* data, size_t len, uint64_t nowTick) {
        if (CheckTimeout(nowTick)) return FeedStatus::Failed;
        if (!Busy() || !data || !len) { ++counters_.ignoredChunks; return FeedStatus::Ignored; }
        const bool hadBytes = !buffer_.empty();
        FeedStatus s = Append(data, len);
        // Bytes left from a foreign chunk can hide the start of ours: retry this chunk alone.
        if (s == FeedStatus::Resync && hadBytes) s = Append(data, len);
        return s;
    }

    // After Complete: moves the parsed record out (the reassembler keeps no copy).
    bool TakeNotification(NotificationAttributes& out) {
        if (!haveNotification_) return false;
        WipeAttributes(out);
        out = std::move(notification_);
        WipeAttributes(notification_);
        haveNotification_ = false;
        return true;
    }

    bool TakeApp(AppAttributes& out) {
        if (!haveApp_) return false;
        WipeAttributes(out);
        out = std::move(app_);
        WipeAttributes(app_);
        haveApp_ = false;
        return true;
    }

 private:
    enum class Parse { NeedMore, Mismatch, Error, Complete };

    void Begin(uint64_t nowTick) {
        if (Busy()) { ++counters_.cancelled; Fail(FailReason::Cancelled); }
        Clear();
        WipeString(appId_);
        uid_ = 0;
        started_ = nowTick;
        failure_ = FailReason::None;
    }

    void Clear() {
        if (!buffer_.empty()) Wipe(buffer_.data(), buffer_.size());
        buffer_.clear();
    }

    void Fail(FailReason why) {
        Clear();
        kind_ = RequestKind::None;
        WipeString(appId_);
        uid_ = 0;
        failure_ = why;
    }

    FeedStatus Append(const uint8_t* data, size_t len) {
        if (buffer_.size() + len > kMaxReplyBytes) {
            ++counters_.protocolErrors;
            Fail(FailReason::Protocol);
            return FeedStatus::Failed;
        }
        buffer_.insert(buffer_.end(), data, data + len);
        size_t consumed = 0;
        Parse p;
        if (kind_ == RequestKind::Notification) {
            p = ParseNotification(buffer_.data(), buffer_.size(), notification_, consumed);
            if (p == Parse::Complete) haveNotification_ = true;
        } else {
            p = ParseApp(buffer_.data(), buffer_.size(), app_, consumed);
            if (p == Parse::Complete) haveApp_ = true;
        }
        switch (p) {
        case Parse::NeedMore: return FeedStatus::Pending;
        case Parse::Mismatch:
            ++counters_.resyncs;
            Clear();
            return FeedStatus::Resync;
        case Parse::Error:
            ++counters_.protocolErrors;
            Fail(FailReason::Protocol);
            return FeedStatus::Failed;
        case Parse::Complete:
            if (consumed < buffer_.size()) counters_.trailingBytes += static_cast<uint32_t>(buffer_.size() - consumed);
            ++counters_.completed;
            Clear();
            kind_ = RequestKind::None;
            WipeString(appId_);
            uid_ = 0;
            return FeedStatus::Complete;
        }
        return FeedStatus::Pending;
    }

    struct Tuple { uint8_t id; size_t at, len; };

    // Reads {attrId | len u16 LE | value} tuples of b[0..n) from pos until every wanted id is seen.
    // Any order, each id once; an unwanted id or a length over its maximum is an error.
    static Parse ReadTuples(const uint8_t* b, size_t n, size_t pos, const uint8_t* ids, const size_t* maxLens,
                            size_t count, Tuple* found, size_t& consumed) {
        uint32_t seen = 0;
        const uint32_t all = (1u << count) - 1;
        while (seen != all) {
            if (n - pos < 3) return Parse::NeedMore;
            const uint8_t id = b[pos];
            const size_t len = static_cast<size_t>(b[pos + 1]) | static_cast<size_t>(b[pos + 2]) << 8;
            size_t slot = count;
            for (size_t k = 0; k < count; ++k) if (ids[k] == id) { slot = k; break; }
            if (slot == count || (seen & (1u << slot)) || len > maxLens[slot]) return Parse::Error;
            if (n - pos - 3 < len) return Parse::NeedMore;
            found[slot] = Tuple{id, pos + 3, len};
            seen |= 1u << slot;
            pos += 3 + len;
        }
        consumed = pos;
        return Parse::Complete;
    }

    // Parses b[0..n) (n >= 1) as the reply to the outstanding notification request; on Complete
    // the record is written to a. Reads only b[0..n).
    Parse ParseNotification(const uint8_t* b, size_t n, NotificationAttributes& a, size_t& consumed) const {
        if (b[0] != kCommandGetNotificationAttributes) return Parse::Mismatch;
        for (size_t i = 1; i < 5 && i < n; ++i)
            if (b[i] != static_cast<uint8_t>(uid_ >> (8 * (i - 1)))) return Parse::Mismatch;
        if (n < 5) return Parse::NeedMore;
        static const uint8_t ids[6] = {kAttrAppIdentifier, kAttrTitle, kAttrSubtitle, kAttrMessage, kAttrMessageSize, kAttrDate};
        static const size_t maxLens[6] = {kMaxPlainAttr, kMaxTitle, kMaxSubtitle, kMaxMessage, kMaxPlainAttr, kMaxPlainAttr};
        Tuple t[6] = {};
        const Parse p = ReadTuples(b, n, 5, ids, maxLens, 6, t, consumed);
        if (p != Parse::Complete) return p;
        WipeAttributes(a);
        a.uid = uid_;
        a.stats = CleanStats();
        a.appId = CleanText(b + t[0].at, t[0].len, kMaxPlainAttr, &a.stats);
        a.title = CleanText(b + t[1].at, t[1].len, kMaxTitle, &a.stats);
        a.subtitle = CleanText(b + t[2].at, t[2].len, kMaxSubtitle, &a.stats);
        a.message = CleanText(b + t[3].at, t[3].len, kMaxMessage, &a.stats);
        a.rawTitleLen = t[1].len; a.rawSubtitleLen = t[2].len; a.rawMessageLen = t[3].len;
        a.hasMessageSize = ParseMessageSize(b + t[4].at, t[4].len, a.messageSize);
        PhoneDateToIso(reinterpret_cast<const char*>(b + t[5].at), t[5].len, a.phoneDate);
        return Parse::Complete;
    }

    // As ParseNotification, for the outstanding app request; on Complete the name goes to app.
    Parse ParseApp(const uint8_t* b, size_t n, AppAttributes& app, size_t& consumed) const {
        if (b[0] != kCommandGetAppAttributes) return Parse::Mismatch;
        // The bytes after the command must spell our app id followed by a NUL.
        const size_t idEnd = 1 + appId_.size();  // index of the NUL
        for (size_t i = 1; i < n && i <= idEnd; ++i) {
            const uint8_t want = i == idEnd ? 0 : static_cast<uint8_t>(appId_[i - 1]);
            if (b[i] != want) return Parse::Mismatch;
        }
        if (n <= idEnd) return Parse::NeedMore;
        static const uint8_t ids[1] = {kAppAttrDisplayName};
        static const size_t maxLens[1] = {kMaxPlainAttr};
        Tuple t[1] = {};
        const Parse p = ReadTuples(b, n, idEnd + 1, ids, maxLens, 1, t, consumed);
        if (p != Parse::Complete) return p;
        WipeAttributes(app);
        app.stats = CleanStats();
        app.appId = appId_;
        app.displayName = CleanText(b + t[0].at, t[0].len, kMaxPlainAttr, &app.stats);
        return Parse::Complete;
    }

    std::vector<uint8_t> buffer_;
    RequestKind kind_ = RequestKind::None;
    uint32_t uid_ = 0;
    std::string appId_;
    uint64_t started_ = 0;
    FailReason failure_ = FailReason::None;
    NotificationAttributes notification_;
    AppAttributes app_;
    bool haveNotification_ = false, haveApp_ = false;
    ReassemblerCounters counters_;
};

}  // namespace ancs
