// What the iPhone's keyboard report carries for each character PhonePort can type.
// Pure and header-only so the receiver's queue, the BLE backend and the policy checks
// share one table. The report map is not changed: report 1 already carries a modifier
// byte (Ctrl 0x01, Shift 0x02, Option 0x04, Command 0x08) and usages 0x00 to 0x65.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace keys {

constexpr uint8_t kCtrl = 0x01, kShift = 0x02, kOption = 0x04, kCommand = 0x08;
constexpr uint8_t kModifierMask = 0x0F; // left-hand modifiers only

// HID keyboard usages (Usage Page 0x07).
constexpr uint8_t kA = 0x04, kH = 0x0B, kV = 0x19, kZ = 0x1D, k1 = 0x1E, k0 = 0x27;
constexpr uint8_t kEnter = 0x28, kEscape = 0x29, kBackspace = 0x2A, kTab = 0x2B, kSpace = 0x2C;
constexpr uint8_t kMinus = 0x2D, kEqual = 0x2E, kLeftBracket = 0x2F, kRightBracket = 0x30;
constexpr uint8_t kComma = 0x36, kPeriod = 0x37;
constexpr uint8_t kPageUp = 0x4B, kDelete = 0x4C, kPageDown = 0x4E;
constexpr uint8_t kRight = 0x4F, kLeft = 0x50, kDown = 0x51, kUp = 0x52;

struct Stroke {
    uint8_t modifiers = 0, usage = 0;
    bool operator==(const Stroke& other) const { return modifiers == other.modifiers && usage == other.usage; }
    bool operator!=(const Stroke& other) const { return !(*this == other); }
};

// One character typed with Option on the iPhone's U.S. hardware keyboard layout, which is
// the macOS U.S. layout. `dead` is the Option key of a dead accent: pressed and released
// first, then `usage` (with Shift for a capital) gives the letter. Otherwise Option, plus
// Shift when `shift` is set, goes with `usage` in one report.
struct OptionEntry {
    char32_t character;
    uint8_t usage;
    bool shift;
    uint8_t dead; // 0 for a direct Option character
};

constexpr uint8_t kAcute = 0x08 /*e*/, kGrave = 0x35 /*`*/, kCircumflex = 0x0C /*i*/,
                  kDiaeresis = 0x18 /*u*/, kTilde = 0x11 /*n*/;

// Letters: a=0x04 ... z=0x1D. Digits: 1=0x1E ... 9=0x26, 0=0x27.
inline const std::vector<OptionEntry>& OptionTable() {
    static const std::vector<OptionEntry> table = {
        // Dead accents, then the base letter.
        {0xE1, 0x04, false, kAcute}, {0xE9, 0x08, false, kAcute}, {0xED, 0x0C, false, kAcute},
        {0xF3, 0x12, false, kAcute}, {0xFA, 0x18, false, kAcute},
        {0xC1, 0x04, true, kAcute}, {0xC9, 0x08, true, kAcute}, {0xCD, 0x0C, true, kAcute},
        {0xD3, 0x12, true, kAcute}, {0xDA, 0x18, true, kAcute},
        {0xE0, 0x04, false, kGrave}, {0xE8, 0x08, false, kGrave}, {0xEC, 0x0C, false, kGrave},
        {0xF2, 0x12, false, kGrave}, {0xF9, 0x18, false, kGrave},
        {0xC0, 0x04, true, kGrave}, {0xC8, 0x08, true, kGrave}, {0xCC, 0x0C, true, kGrave},
        {0xD2, 0x12, true, kGrave}, {0xD9, 0x18, true, kGrave},
        {0xE2, 0x04, false, kCircumflex}, {0xEA, 0x08, false, kCircumflex}, {0xEE, 0x0C, false, kCircumflex},
        {0xF4, 0x12, false, kCircumflex}, {0xFB, 0x18, false, kCircumflex},
        {0xC2, 0x04, true, kCircumflex}, {0xCA, 0x08, true, kCircumflex}, {0xCE, 0x0C, true, kCircumflex},
        {0xD4, 0x12, true, kCircumflex}, {0xDB, 0x18, true, kCircumflex},
        {0xE4, 0x04, false, kDiaeresis}, {0xEB, 0x08, false, kDiaeresis}, {0xEF, 0x0C, false, kDiaeresis},
        {0xF6, 0x12, false, kDiaeresis}, {0xFC, 0x18, false, kDiaeresis}, {0xFF, 0x1C, false, kDiaeresis},
        {0xC4, 0x04, true, kDiaeresis}, {0xCB, 0x08, true, kDiaeresis}, {0xCF, 0x0C, true, kDiaeresis},
        {0xD6, 0x12, true, kDiaeresis}, {0xDC, 0x18, true, kDiaeresis}, {0x178, 0x1C, true, kDiaeresis},
        {0xE3, 0x04, false, kTilde}, {0xF1, 0x11, false, kTilde}, {0xF5, 0x12, false, kTilde},
        {0xC3, 0x04, true, kTilde}, {0xD1, 0x11, true, kTilde}, {0xD5, 0x12, true, kTilde},
        // Direct Option characters.
        {0xE7, 0x06, false, 0}, {0xC7, 0x06, true, 0},     // ç Ç  c
        {0xE5, 0x04, false, 0}, {0xC5, 0x04, true, 0},     // å Å  a
        {0xF8, 0x12, false, 0}, {0xD8, 0x12, true, 0},     // ø Ø  o
        {0xE6, 0x34, false, 0}, {0xC6, 0x34, true, 0},     // æ Æ  '
        {0x153, 0x14, false, 0}, {0x152, 0x14, true, 0},   // œ Œ  q
        {0xDF, 0x16, false, 0},                            // ß    s
        {0xA1, 0x1E, false, 0},                            // ¡    1
        {0xBF, 0x38, true, 0},                             // ¿    Shift+/
        {0x20AC, 0x1F, true, 0},                           // €    Shift+2
        {0xA3, 0x20, false, 0},                            // £    3
        {0xA5, 0x1C, false, 0},                            // ¥    y
        {0xA2, 0x21, false, 0},                            // ¢    4
        {0xA9, 0x0A, false, 0},                            // ©    g
        {0xAE, 0x15, false, 0},                            // ®    r
        {0x2122, 0x1F, false, 0},                          // ™    2
        {0xB0, 0x25, true, 0},                             // °    Shift+8
        {0xA7, 0x23, false, 0},                            // §    6
        {0xB6, 0x24, false, 0},                            // ¶    7
        {0x2022, 0x25, false, 0},                          // •    8
        {0x2026, 0x33, false, 0},                          // …    ;
        {0x2013, 0x2D, false, 0}, {0x2014, 0x2D, true, 0}, // – —  -
        {0x201C, 0x2F, false, 0}, {0x201D, 0x2F, true, 0}, // “ ”  [
        {0x2018, 0x30, false, 0}, {0x2019, 0x30, true, 0}, // ‘ ’  ]
        {0xAB, 0x31, false, 0}, {0xBB, 0x31, true, 0},     // « »  backslash
        {0xB1, 0x2E, true, 0},                             // ±    Shift+=
        {0x2260, 0x2E, false, 0},                          // ≠    =
        {0xB5, 0x10, false, 0},                            // µ    m
        {0x3C0, 0x13, false, 0},                           // π    p
        {0xF7, 0x38, false, 0},                            // ÷    /
        {0x2264, 0x36, false, 0},                          // ≤    ,
        {0x2265, 0x37, false, 0},                          // ≥    .
    };
    return table;
}

// The strokes for printable US ASCII, tab and newline.
inline bool AsciiStroke(char32_t c, Stroke& out) {
    if (c >= 'a' && c <= 'z') { out = {0, uint8_t(kA + (c - 'a'))}; return true; }
    if (c >= 'A' && c <= 'Z') { out = {kShift, uint8_t(kA + (c - 'A'))}; return true; }
    if (c >= '1' && c <= '9') { out = {0, uint8_t(k1 + (c - '1'))}; return true; }
    if (c == '0') { out = {0, k0}; return true; }
    static const std::u32string normal = U"\n\t -=[]\\;'`,./";
    static const uint8_t normalCodes[] = {0x28,0x2B,0x2C,0x2D,0x2E,0x2F,0x30,0x31,0x33,0x34,0x35,0x36,0x37,0x38};
    static const std::u32string shifted = U"!@#$%^&*()_+{}|:\"~<>?";
    static const uint8_t shiftedCodes[] = {0x1E,0x1F,0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x2D,0x2E,0x2F,0x30,0x31,0x33,0x34,0x35,0x36,0x37,0x38};
    auto position = normal.find(c);
    if (position != std::u32string::npos) { out = {0, normalCodes[position]}; return true; }
    position = shifted.find(c);
    if (position != std::u32string::npos) { out = {kShift, shiftedCodes[position]}; return true; }
    return false;
}

// Appends the one or two strokes that type `c` and returns true, or returns false and
// appends nothing when the U.S. layout cannot type it. A no-break space types a space.
inline bool CharStrokes(char32_t c, std::vector<Stroke>& out) {
    if (c == 0xA0) c = ' ';
    Stroke stroke;
    if (AsciiStroke(c, stroke)) { out.push_back(stroke); return true; }
    for (const auto& entry : OptionTable()) {
        if (entry.character != c) continue;
        if (entry.dead) {
            out.push_back({kOption, entry.dead});
            out.push_back({uint8_t(entry.shift ? kShift : 0), entry.usage});
        } else {
            out.push_back({uint8_t(kOption | (entry.shift ? kShift : 0)), entry.usage});
        }
        return true;
    }
    return false;
}

// Keyboard report 1 as the phone reads it: modifier byte, reserved byte, six key slots.
using Report = std::vector<uint8_t>;
inline Report StrokeReport(const Stroke& stroke) { return {stroke.modifiers, 0, stroke.usage, 0, 0, 0, 0, 0}; }
inline Report ReleaseReport() { return Report(8, 0); }
// Typing: every stroke is one press report, modifiers included, then a release of everything.
inline std::vector<Report> TypingReports(const std::vector<Stroke>& strokes) {
    std::vector<Report> reports;
    for (const auto& stroke : strokes) { reports.push_back(StrokeReport(stroke)); reports.push_back(ReleaseReport()); }
    return reports;
}
// A shortcut goes as a hand plays it: modifiers down, key down, key up, then everything up.
inline std::vector<Report> ShortcutReports(const Stroke& stroke) {
    if (!stroke.modifiers) return {StrokeReport(stroke), ReleaseReport()};
    const Report held = {stroke.modifiers, 0, 0, 0, 0, 0, 0, 0};
    return {held, StrokeReport(stroke), held, ReleaseReport()};
}

// Strokes needed for `c`, or 0 when it cannot be typed.
inline size_t StrokeCount(char32_t c) {
    std::vector<Stroke> strokes;
    return CharStrokes(c, strokes) ? strokes.size() : 0;
}

// Decodes one UTF-8 code point starting at `pos` and advances `pos`. Rejects overlong
// sequences, UTF-16 surrogates and values above U+10FFFF (returning U+FFFD and advancing 1 byte).
inline char32_t NextUtf8(std::string_view text, size_t& pos) {
    if (pos >= text.size()) return 0;
    const auto lead = static_cast<unsigned char>(text[pos]);
    const int length = lead < 0x80 ? 1 : (lead >> 5) == 6 ? 2 : (lead >> 4) == 14 ? 3 : (lead >> 3) == 30 ? 4 : 0;
    if (length == 0 || pos + static_cast<size_t>(length) > text.size()) { ++pos; return 0xFFFD; }
    char32_t value = length == 1 ? lead : length == 2 ? (lead & 0x1F) : length == 3 ? (lead & 0x0F) : (lead & 0x07);
    for (int k = 1; k < length; ++k) {
        const auto next = static_cast<unsigned char>(text[pos + static_cast<size_t>(k)]);
        if ((next & 0xC0) != 0x80) { ++pos; return 0xFFFD; }
        value = (value << 6) | (next & 0x3F);
    }
    const char32_t minValue = length == 1 ? 0 : length == 2 ? 0x80 : length == 3 ? 0x800 : 0x10000;
    if (value < minValue || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        ++pos;
        return 0xFFFD;
    }
    pos += static_cast<size_t>(length);
    return value;
}

// UTF-8 as the queue carries text. Invalid bytes decode to U+FFFD, which cannot be typed.
inline std::u32string DecodeUtf8(std::string_view text) {
    std::u32string out;
    size_t i = 0;
    while (i < text.size()) {
        out.push_back(NextUtf8(text, i));
    }
    return out;
}

inline void AppendUtf8(std::string& out, char32_t c) {
    if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
    if (c < 0x80) out += char(c);
    else if (c < 0x800) { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { out += char(0xE0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
    else { out += char(0xF0 | (c >> 18)); out += char(0x80 | ((c >> 12) & 0x3F)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
}

// Bytes in the UTF-8 sequence that starts with `lead`.
inline size_t Utf8Length(unsigned char lead) {
    return lead < 0x80 ? 1 : (lead >> 5) == 6 ? 2 : (lead >> 4) == 14 ? 3 : (lead >> 3) == 30 ? 4 : 1;
}

// The status line's words for a character that stopped text, quoted when it is visible.
inline std::string RefusalMessage(char32_t c) {
    const bool invisibleOrCombining =
        c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xAD || c == 0xFFFD || c == 0xFEFF ||
        (c >= 0x0300 && c <= 0x036F) || (c >= 0x200B && c <= 0x200F) ||
        (c >= 0x2028 && c <= 0x202F) || (c >= 0x2060 && c <= 0x206F) ||
        (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF;
    std::string shown;
    if (invisibleOrCombining) {
        static const char digits[] = "0123456789ABCDEF";
        shown = "U+";
        bool started = false;
        for (int shift = 28; shift >= 0; shift -= 4) {
            const unsigned nibble = (c >> shift) & 0xF;
            if (nibble || started || shift < 16) { shown += digits[nibble]; started = true; }
        }
    } else {
        shown = "\"";
        AppendUtf8(shown, c);
        shown += "\"";
    }
    return "Text not sent: " + shown + " cannot be typed on the iPhone's U.S. keyboard layout.";
}

} // namespace keys
