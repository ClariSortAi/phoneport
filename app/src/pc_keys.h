// What a key pressed on the PC means on the iPhone. A Windows user's habits carry over:
// Ctrl acts as Command, and the editing keys move and select the way they do in Windows.
// Pure, so the policy checks cover it; the window procedure reads the modifier state.
#pragma once
#include "key_strokes.h"

namespace pc_keys {

// Windows virtual-key codes used here (winuser.h values).
constexpr unsigned kBack = 0x08, kTab = 0x09, kReturn = 0x0D, kEscape = 0x1B, kSpace = 0x20,
                   kPrior = 0x21, kNext = 0x22, kEnd = 0x23, kHome = 0x24,
                   kLeft = 0x25, kUp = 0x26, kRight = 0x27, kDown = 0x28, kDelete = 0x2E,
                   kNumpad0 = 0x60, kNumpad1 = 0x61, kNumpad9 = 0x69,
                   kOemPlus = 0xBB, kOemComma = 0xBC, kOemMinus = 0xBD, kOemPeriod = 0xBE,
                   kOem4 = 0xDB, kOem6 = 0xDD;

enum class Route {
    None,   // not a phone key here: the character, if any, arrives as WM_CHAR
    Paste,  // Ctrl+V: type the PC clipboard's text
    Stroke, // send `stroke` as one key press and release
};
struct Decision {
    Route route = Route::None;
    keys::Stroke stroke;
};

// `ctrl` and `alt` both down is AltGr on international layouts (Windows reports AltGr as
// Ctrl+Alt): its characters arrive as WM_CHAR and are typed as text, never as shortcuts.
inline Decision Translate(unsigned vk, bool ctrl, bool shift, bool alt) {
    using namespace keys;
    Decision none;
    if (alt) return none; // AltGr, or an Alt combination for the PhonePort window
    const uint8_t shifted = shift ? kShift : 0;
    const auto stroke = [](int modifiers, uint8_t usage) {
        Decision decision;
        decision.route = Route::Stroke;
        decision.stroke = {uint8_t(modifiers), usage};
        return decision;
    };
    if (ctrl) {
        if (vk == 'V') {
            if (!shift) { Decision paste; paste.route = Route::Paste; return paste; }
            return stroke(kCommand, kV); // the phone's own clipboard
        }
        if (vk == 'Y' && !shift) return stroke(kCommand | kShift, kZ); // redo, as in Windows
        if (vk >= 'A' && vk <= 'Z') return stroke(kCommand | shifted, uint8_t(kA + (vk - 'A')));
        if (vk >= '1' && vk <= '9') return stroke(kCommand | shifted, uint8_t(k1 + (vk - '1')));
        if (vk == '0') return stroke(kCommand | shifted, k0);
        if (vk >= kNumpad1 && vk <= kNumpad9) return stroke(kCommand | shifted, uint8_t(k1 + (vk - kNumpad1)));
        if (vk == kNumpad0) return stroke(kCommand | shifted, k0);
        switch (vk) {
        case kSpace: return stroke(kCommand | shifted, keys::kSpace);
        case kTab: return stroke(kCommand | shifted, keys::kTab);
        case kReturn: return stroke(kCommand | shifted, kEnter);
        case kOemPlus: return stroke(kCommand | shifted, keys::kEqual);
        case kOemMinus: return stroke(kCommand | shifted, keys::kMinus);
        case kOemComma: return stroke(kCommand | shifted, keys::kComma);
        case kOemPeriod: return stroke(kCommand | shifted, keys::kPeriod);
        case kOem4: return stroke(kCommand | shifted, keys::kLeftBracket);
        case kOem6: return stroke(kCommand | shifted, keys::kRightBracket);
        case kLeft: return stroke(kOption | shifted, keys::kLeft);   // word left
        case kRight: return stroke(kOption | shifted, keys::kRight); // word right
        case kUp: return stroke(kOption | shifted, keys::kUp);       // paragraph up
        case kDown: return stroke(kOption | shifted, keys::kDown);   // paragraph down
        case kBack: return stroke(kOption | shifted, kBackspace);    // delete word
        case kDelete: return stroke(kOption | shifted, keys::kDelete);
        case kHome: return stroke(kCommand | shifted, keys::kUp);    // start of document
        case kEnd: return stroke(kCommand | shifted, keys::kDown);   // end of document
        default: return none;
        }
    }
    switch (vk) {
    case kReturn: return stroke(shifted, kEnter);
    case kBack: return stroke(shifted, kBackspace);
    case kTab: return stroke(shifted, keys::kTab);
    case kEscape: return stroke(shifted, keys::kEscape);
    case kDelete: return stroke(shifted, keys::kDelete);
    case kPrior: return stroke(shifted, kPageUp);
    case kNext: return stroke(shifted, kPageDown);
    case kLeft: return stroke(shifted, keys::kLeft);
    case kRight: return stroke(shifted, keys::kRight);
    case kUp: return stroke(shifted, keys::kUp);
    case kDown: return stroke(shifted, keys::kDown);
    case kHome: return stroke(kCommand | shifted, keys::kLeft);  // start of line
    case kEnd: return stroke(kCommand | shifted, keys::kRight);  // end of line
    default: return none; // letters, digits and Space arrive as WM_CHAR
    }
}

} // namespace pc_keys
