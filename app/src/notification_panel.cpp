#include "notification_panel.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "notification_store.h"
#include "ui.h"

namespace {

constexpr wchar_t kPanelClass[] = L"AirWindowsNotifications";
constexpr int kCloseButton = 1;
// Every notification text wraps at word boundaries; a word longer than the line (a link, a code)
// is broken too, so nothing is cut off at the panel's edge.
constexpr UINT kWrap = DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX | DT_EXPANDTABS;
constexpr UINT kLine = DT_SINGLELINE | DT_NOPREFIX;

constexpr wchar_t kTitle[] = L"iPhone notifications";
constexpr wchar_t kEmpty[] = L"Notifications from the iPhone show here, newest first.";
constexpr wchar_t kHiddenText[] =
    L"The iPhone hid this text. Unlock it or change Show Previews in its Notifications settings.";
constexpr wchar_t kMissingText[] = L"PhonePort could not read the text of this notification.";
constexpr wchar_t kShortenedText[] = L"The iPhone sent only the start of this message.";
constexpr wchar_t kRemovedText[] = L"Cleared on the iPhone";
constexpr wchar_t kEarlier[] = L"earlier";
constexpr wchar_t kCopyText[] = L"Copy text";
constexpr COLORREF kSelected = RGB(0x30, 0x30, 0x30);  // the notification the person clicked
constexpr UINT kMenuOpen = 1, kMenuCopy = 2;

void WipeWide(std::wstring& s) {
    if (s.capacity()) {
        s.resize(s.capacity());
        SecureZeroMemory(&s[0], s.size() * sizeof(wchar_t));
    }
    s.clear();
}

// UTF-8 to UTF-16, written straight into `out` (wiped first), so no temporary copy of the text is
// left behind. Bytes that are not UTF-8 become U+FFFD. The line and paragraph separators (U+2028,
// U+2029) become line breaks, which is what they mean and what GDI draws.
void WideInto(std::wstring& out, const std::string& text) {
    WipeWide(out);
    if (text.empty()) {
        return;
    }
    const int size = static_cast<int>(std::min<size_t>(text.size(), 0x7FFFFFFF));
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), size, nullptr, 0);
    if (needed <= 0) {
        return;
    }
    out.resize(static_cast<size_t>(needed));
    MultiByteToWideChar(CP_UTF8, 0, text.data(), size, &out[0], needed);
    for (wchar_t& c : out) {
        if (c == 0x2028 || c == 0x2029) {
            c = L'\n';
        }
    }
}

// The phone's own clock, "2026-12-09T14:03:00" (ANCS sends "20261209T140300"), into `shown`
// after `prefix`: the time alone when that is today on this PC, else the date and the time, in
// the PC's format. Anything else shows as the phone sent it.
void PhoneTimeInto(std::wstring& shown, const wchar_t* prefix, const std::string& date) {
    WipeWide(shown);
    shown.reserve(80);
    if (prefix) {
        shown = prefix;
    }
    std::string digits;
    digits.reserve(date.size());
    for (char c : date) {
        if (c >= '0' && c <= '9') {
            digits.push_back(c);
        }
    }
    bool done = false;
    if (digits.size() >= 12) {
        const auto field = [&](size_t at, size_t width) {
            int value = 0;
            for (size_t i = at; i < at + width && i < digits.size(); ++i) {
                value = value * 10 + (digits[i] - '0');
            }
            return value;
        };
        SYSTEMTIME t{};
        t.wYear = static_cast<WORD>(field(0, 4));
        t.wMonth = static_cast<WORD>(field(4, 2));
        t.wDay = static_cast<WORD>(field(6, 2));
        t.wHour = static_cast<WORD>(field(8, 2));
        t.wMinute = static_cast<WORD>(field(10, 2));
        t.wSecond = digits.size() >= 14 ? static_cast<WORD>(field(12, 2)) : 0;
        const bool valid = t.wYear >= 1601 && t.wMonth >= 1 && t.wMonth <= 12 && t.wDay >= 1 && t.wDay <= 31 &&
                           t.wHour <= 23 && t.wMinute <= 59 && t.wSecond <= 59;
        wchar_t clock[64] = {};
        if (valid && GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, nullptr, clock, 64) > 0) {
            SYSTEMTIME now{};
            GetLocalTime(&now);
            wchar_t day[64] = {};
            if (!(now.wYear == t.wYear && now.wMonth == t.wMonth && now.wDay == t.wDay) &&
                GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &t, nullptr, day, 64, nullptr) > 0) {
                shown.append(day).append(L" ");
            }
            shown.append(clock);
            done = true;
            SecureZeroMemory(day, sizeof(day));
        }
        SecureZeroMemory(clock, sizeof(clock));
        SecureZeroMemory(&t, sizeof(t));
    }
    std::fill(digits.begin(), digits.end(), '\0');
    if (!done && !date.empty()) {
        std::wstring raw;
        WideInto(raw, date);
        shown.append(raw);
        WipeWide(raw);
    }
}

// The time label of one notification. "earlier" marks one that was on the phone before the reader
// started, so it is not taken for news.
void TimeLabelInto(std::wstring& shown, const NotificationRecord& record) {
    const bool earlier = (record.flags & notify::kFlagPreExisting) != 0;
    PhoneTimeInto(shown, earlier ? L"earlier \u00B7 " : nullptr, record.phoneDate);
    if (earlier && record.phoneDate.empty()) {
        shown = kEarlier;
    }
}

// A run of text placed by Measure. `text` points into the Item that owns the block (items live
// on the heap and never move), a header string or a constant, so the layout holds no copy of its own.
struct TextBlock {
    RECT rect;
    const wchar_t* text;
    HFONT font;
    COLORREF color;
    UINT format;
};

// One notification as drawn. Only the text shown is kept, and it is wiped when replaced. Its
// layout is measured once per (wrap width, DPI, fonts) and kept: a store change re-measures only
// new or changed notifications.
struct Item {
    uint64_t order = 0;  // the notification's first seq: a changed or cleared one keeps its place
    uint64_t seq = 0;    // the change it shows: another seq means the text changed
    bool removed = false;
    bool earlier = false;  // it was on the phone before the reader started
    std::string when;      // the phone's own date and time, digits that sort as text; may be empty
    std::wstring app, time, title, subtitle, message;
    const wchar_t* note = nullptr;  // PhonePort's own words about the text, if any
    bool noteWarn = false;

    // The layout: blocks with y relative to the line above the notification.
    int measuredWidth = -1;
    UINT measuredDpi = 0;
    uint32_t measuredFonts = 0;
    int height = 0;
    std::vector<TextBlock> blocks;
    int top = 0;  // y of the line above it in the whole list, set by Relayout

    void Wipe() {
        blocks.clear();
        measuredWidth = -1;
        std::fill(when.begin(), when.end(), '\0');
        when.clear();
        WipeWide(app);
        WipeWide(time);
        WipeWide(title);
        WipeWide(subtitle);
        WipeWide(message);
    }
};

// Newest first by the phone's own time, so the list reads as a timeline whatever order the phone
// sent it in (it replays the ones it already holds app by app). One without a time goes by
// arrival: above the dated ones when it arrived while PhonePort watched, below them otherwise.
bool ShownBefore(const Item& a, const Item& b) {
    static const std::string kNewest = "~", kOldest;
    const std::string& ka = a.when.empty() ? (a.earlier ? kOldest : kNewest) : a.when;
    const std::string& kb = b.when.empty() ? (b.earlier ? kOldest : kNewest) : b.when;
    if (ka != kb) {
        return ka > kb;
    }
    return a.order > b.order;
}

}  // namespace

struct NotificationPanel::Impl {
    HWND window = nullptr;
    HWND closeButton = nullptr;
    int closeCommand = 0;
    int openCommand = 0;
    uint64_t selected = 0;  // the `order` of the clicked notification; 0 = none
    HFONT text = nullptr, bold = nullptr, title = nullptr, icons = nullptr;
    uint32_t fontsVersion = 1;  // a font change invalidates every measured notification
    std::vector<std::unique_ptr<Item>> items;  // newest first; heap items, so blocks may point into them
    std::wstring status, count;
    bool warn = false;
    size_t live = 0;
    std::vector<TextBlock> header;  // the title, the state line, the count, or the empty-list text
    int scrollY = 0;
    int contentHeight = 0;
    bool layingOut = false;

    int Dip(int value) const { return ui::Dip(window, value); }

    // The close button sits beside the title and scrolls with it, so it never covers a notification.
    void PlaceClose() {
        if (!closeButton) {
            return;
        }
        RECT client{};
        GetClientRect(window, &client);
        MoveWindow(closeButton, client.right - Dip(42), Dip(10) - scrollY, Dip(32), Dip(32), TRUE);
        ShowWindow(closeButton, SW_SHOWNA);
    }

    void WipeAll() {
        header.clear();
        for (auto& item : items) {
            item->Wipe();
        }
        items.clear();
        WipeWide(status);
        WipeWide(count);
        live = 0;
    }

    void ScrollTo(int nextY) {
        RECT client{};
        GetClientRect(window, &client);
        const int maxScroll = std::max(0, contentHeight - static_cast<int>(client.bottom));
        const int clamped = std::clamp(nextY, 0, maxScroll);
        if (clamped == scrollY) {
            return;
        }
        scrollY = clamped;
        SCROLLINFO info{sizeof(info), SIF_POS};
        info.nPos = scrollY;
        SetScrollInfo(window, SB_VERT, &info, TRUE);
        PlaceClose();
        InvalidateRect(window, nullptr, FALSE);
    }

    // Measures `words` wrapped to `width` and queues them at `y` in `into`. Returns their height.
    int Add(std::vector<TextBlock>& into, HDC dc, const wchar_t* words, HFONT font, COLORREF color, int x, int y, int width) {
        if (!words || !*words) {
            return 0;
        }
        const int safeWidth = std::max(Dip(60), width);
        HGDIOBJ old = SelectObject(dc, font);
        RECT measured{x, y, x + safeWidth, y};
        DrawTextW(dc, words, -1, &measured, DT_CALCRECT | kWrap);
        SelectObject(dc, old);
        into.push_back({RECT{x, y, x + safeWidth, measured.bottom}, words, font, color, kWrap});
        return measured.bottom - y;
    }

    // Width and height of `words` on one line.
    SIZE Measure(HDC dc, const wchar_t* words, HFONT font) {
        HGDIOBJ old = SelectObject(dc, font);
        RECT measured{0, 0, 0, 0};
        DrawTextW(dc, words, -1, &measured, DT_CALCRECT | kLine);
        SelectObject(dc, old);
        return SIZE{measured.right, measured.bottom};
    }

    // Lays one notification out at `fullWidth` from y 0 (the line above it) and keeps the result.
    void MeasureItem(HDC dc, Item& item, int margin, int fullWidth, UINT dpi) {
        item.blocks.clear();
        std::vector<TextBlock>& b = item.blocks;
        int y = Dip(12);
        if (item.removed) {
            y += Add(b, dc, kRemovedText, text, ui::kTextOff, margin, y, fullWidth) + Dip(12);
        } else {
            // App name on the left, the phone's time on the right; a time too wide for that goes
            // on its own line under the name.
            const int gap = Dip(10);
            const SIZE when = item.time.empty() ? SIZE{0, 0} : Measure(dc, item.time.c_str(), text);
            int head = 0;
            if (when.cx > 0 && when.cx <= fullWidth / 2) {
                const int appWidth = fullWidth - when.cx - gap;
                head = std::max<int>(Add(b, dc, item.app.c_str(), text, ui::kTextDim, margin, y, appWidth), when.cy);
                b.push_back({RECT{margin + fullWidth - when.cx, y, margin + fullWidth, y + when.cy}, item.time.c_str(), text,
                             ui::kTextFaint, kLine | DT_RIGHT});
            } else {
                head = Add(b, dc, item.app.c_str(), text, ui::kTextDim, margin, y, fullWidth);
                head += Add(b, dc, item.time.c_str(), text, ui::kTextFaint, margin, y + head, fullWidth);
            }
            y += head + Dip(4);
            if (const int h = Add(b, dc, item.title.c_str(), bold, ui::kText, margin, y, fullWidth)) {
                y += h + Dip(2);
            }
            if (const int h = Add(b, dc, item.subtitle.c_str(), bold, ui::kTextDim, margin, y, fullWidth)) {
                y += h + Dip(2);
            }
            if (const int h = Add(b, dc, item.message.c_str(), text, ui::kText, margin, y, fullWidth)) {
                y += h + Dip(2);
            }
            if (item.note) {
                y += Dip(2);
                y += Add(b, dc, item.note, text, item.noteWarn ? ui::kWarn : ui::kTextFaint, margin, y, fullWidth) + Dip(2);
            }
            y += Dip(10);
        }
        item.height = y;
        item.measuredWidth = fullWidth;
        item.measuredDpi = dpi;
        item.measuredFonts = fontsVersion;
    }

    // Places the header and every notification. Only notifications that are new, changed, or were
    // measured at another wrap width, DPI or font are measured again.
    void Relayout() {
        if (!window || !text || layingOut) {
            return;
        }
        layingOut = true;
        for (int pass = 0; pass < 3; ++pass) {
            header.clear();
            RECT client{};
            GetClientRect(window, &client);
            // Without a scroll bar yet, the first pass stops as soon as the list is taller than the
            // panel: the bar then appears and narrows the text, and measuring the rest at the old
            // width would be wasted.
            const bool mayStopEarly = pass == 0 && (GetWindowLongPtrW(window, GWL_STYLE) & WS_VSCROLL) == 0;
            bool stoppedEarly = false;
            const UINT dpi = GetDpiForWindow(window);
            const int margin = Dip(18);
            const int fullWidth = std::max(Dip(60), static_cast<int>(client.right) - margin * 2);
            const int titleWidth = std::max(Dip(60), static_cast<int>(client.right) - margin * 2 - Dip(36));
            HDC dc = GetDC(window);

            int y = Dip(16);
            y += Add(header, dc, kTitle, title, ui::kText, margin, y, titleWidth) + Dip(4);
            y += Add(header, dc, status.c_str(), text, warn ? ui::kWarn : ui::kTextDim, margin, y, fullWidth) + Dip(2);
            y += Add(header, dc, count.c_str(), text, ui::kTextFaint, margin, y, fullWidth) + Dip(14);
            if (items.empty()) {
                y += Add(header, dc, kEmpty, text, ui::kTextFaint, margin, y, fullWidth) + Dip(12);
            }
            for (auto& item : items) {
                if (mayStopEarly && y > client.bottom) {
                    stoppedEarly = true;
                    break;
                }
                if (item->measuredWidth != fullWidth || item->measuredDpi != dpi || item->measuredFonts != fontsVersion) {
                    MeasureItem(dc, *item, margin, fullWidth, dpi);
                }
                item->top = y;
                y += item->height;
            }
            contentHeight = y + Dip(8);
            ReleaseDC(window, dc);

            const int pageHeight = std::max(1, static_cast<int>(client.bottom));
            const int maxScroll = std::max(0, contentHeight - pageHeight);
            scrollY = std::clamp(scrollY, 0, maxScroll);
            SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS};
            info.nMin = 0;
            info.nMax = std::max(0, contentHeight - 1);
            info.nPage = static_cast<UINT>(pageHeight);
            info.nPos = scrollY;
            SetScrollInfo(window, SB_VERT, &info, TRUE);

            RECT after{};
            GetClientRect(window, &after);
            if (!stoppedEarly && after.right == client.right) {
                break;  // the scroll bar did not come or go, so the wrap width holds
            }
        }
        PlaceClose();
        layingOut = false;
        InvalidateRect(window, nullptr, FALSE);
    }

    static void DrawBlock(HDC dc, const TextBlock& block, int dy, const RECT& client) {
        RECT rect = block.rect;
        OffsetRect(&rect, 0, dy);
        if (rect.bottom < 0 || rect.top > client.bottom) {
            return;
        }
        HGDIOBJ old = SelectObject(dc, block.font);
        SetTextColor(dc, block.color);
        DrawTextW(dc, block.text, -1, &rect, block.format);
        SelectObject(dc, old);
    }

    // Draws only what is in view: notifications above or below it are skipped whole.
    void Paint() {
        PAINTSTRUCT paint;
        HDC target = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);
        HDC dc = CreateCompatibleDC(target);
        HBITMAP bitmap = CreateCompatibleBitmap(target, std::max<LONG>(1, client.right), std::max<LONG>(1, client.bottom));
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
        HBRUSH background = CreateSolidBrush(ui::kPanel);
        FillRect(dc, &client, background);
        DeleteObject(background);
        HBRUSH line = CreateSolidBrush(ui::kDivider);
        const RECT edge{0, 0, 1, client.bottom};
        FillRect(dc, &edge, line);
        SetBkMode(dc, TRANSPARENT);
        for (const TextBlock& block : header) {
            DrawBlock(dc, block, -scrollY, client);
        }
        const int margin = Dip(18);
        for (const auto& item : items) {
            const int top = item->top - scrollY;
            if (top > client.bottom) {
                break;  // newest first, top to bottom: the rest is below the view
            }
            if (top + item->height < 0) {
                continue;
            }
            if (selected && item->order == selected) {
                HBRUSH chosen = CreateSolidBrush(kSelected);
                const RECT whole{1, top, client.right, top + item->height};
                FillRect(dc, &whole, chosen);
                DeleteObject(chosen);
            }
            const RECT rule{margin, top, client.right - margin, top + 1};
            if (rule.top >= 0) {
                FillRect(dc, &rule, line);
            }
            for (const TextBlock& block : item->blocks) {
                DrawBlock(dc, block, top, client);
            }
        }
        DeleteObject(line);
        BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
        EndPaint(window, &paint);
    }

    // The live notification under a point of the panel, or null.
    Item* ItemAt(int y) const {
        for (const auto& item : items) {
            const int top = item->top - scrollY;
            if (y >= top && y < top + item->height) {
                return item->removed ? nullptr : item.get();
            }
        }
        return nullptr;
    }

    Item* Selected() const {
        for (const auto& item : items) {
            if (selected && item->order == selected && !item->removed) {
                return item.get();
            }
        }
        return nullptr;
    }

    // The person asked for it: the clicked notification's words go to the clipboard, nowhere else.
    void CopySelected() {
        const Item* item = Selected();
        if (!item || !OpenClipboard(window)) {
            return;
        }
        // Reserved up front: a buffer that grows leaves the text it held behind, unwiped.
        std::wstring words;
        words.reserve(item->app.size() + item->title.size() + item->subtitle.size() + item->message.size() + 8);
        words = item->app;
        for (const std::wstring* part : {&item->title, &item->subtitle, &item->message}) {
            if (!part->empty()) {
                words.append(L"\r\n").append(*part);
            }
        }
        EmptyClipboard();
        const size_t bytes = (words.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            if (void* target = GlobalLock(memory)) {
                memcpy(target, words.c_str(), bytes);
                GlobalUnlock(memory);
                if (!SetClipboardData(CF_UNICODETEXT, memory)) {
                    GlobalFree(memory);
                }
            } else {
                GlobalFree(memory);
            }
        }
        CloseClipboard();
        WipeWide(words);
    }

    // A click or right-click on a notification selects it and offers what can be done with it.
    void Clicked(int x, int y) {
        Item* item = ItemAt(y);
        const uint64_t next = item ? item->order : 0;
        if (next != selected) {
            selected = next;
            InvalidateRect(window, nullptr, FALSE);
        }
        if (!item) {
            return;
        }
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return;
        }
        std::wstring label;  // holds the app's name: wiped below, reserved so it never regrows
        if (openCommand && !item->app.empty()) {
            label.reserve(item->app.size() * 2 + 20);
            label = L"Open ";
            for (wchar_t ch : item->app) {
                label.push_back(ch);
                if (ch == L'&') {
                    label.push_back(L'&');  // a lone & would underline the next letter
                }
            }
            label.append(L" on the iPhone");
            AppendMenuW(menu, MF_STRING, kMenuOpen, label.c_str());
        }
        AppendMenuW(menu, MF_STRING, kMenuCopy, kCopyText);
        POINT at{x, y};
        ClientToScreen(window, &at);
        item = nullptr;  // the menu's modal loop runs timers: a Refresh there may free the Item
        const UINT chosen = static_cast<UINT>(
            TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, at.x, at.y, 0, window, nullptr));
        DestroyMenu(menu);
        WipeWide(label);
        // Both choices look the notification up again by `selected`: it may have changed or gone.
        if (chosen == kMenuCopy) {
            CopySelected();
        } else if (chosen == kMenuOpen) {
            SendMessageW(GetParent(window), WM_COMMAND, MAKEWPARAM(openCommand, BN_CLICKED), 0);
        }
    }

    static LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->window = window;
        }
        if (!self) {
            return DefWindowProcW(window, message, wParam, lParam);
        }
        switch (message) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            self->Paint();
            return 0;
        case WM_SIZE:
            self->Relayout();
            return 0;
        case WM_VSCROLL: {
            SCROLLINFO info{sizeof(info), SIF_ALL};
            GetScrollInfo(window, SB_VERT, &info);
            int next = self->scrollY;
            const int step = self->Dip(28);
            switch (LOWORD(wParam)) {
            case SB_LINEUP: next -= step; break;
            case SB_LINEDOWN: next += step; break;
            case SB_PAGEUP: next -= static_cast<int>(info.nPage); break;
            case SB_PAGEDOWN: next += static_cast<int>(info.nPage); break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: next = info.nTrackPos; break;
            case SB_TOP: next = 0; break;
            case SB_BOTTOM: next = info.nMax; break;
            default: break;
            }
            self->ScrollTo(next);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            self->ScrollTo(self->scrollY - MulDiv(delta, self->Dip(48), WHEEL_DELTA));
            return 0;
        }
        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
            self->Clicked(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)));
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT && reinterpret_cast<HWND>(wParam) == window) {
                POINT at{};
                GetCursorPos(&at);
                ScreenToClient(window, &at);
                if (self->ItemAt(at.y)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
            break;
        case WM_DRAWITEM: {
            ui::ButtonLook look;
            look.kind = ui::ButtonKind::Subtle;
            look.glyph = ui::kGlyphClose;
            look.showLabel = false;
            ui::DrawButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(lParam), look, self->text, self->icons);
            return TRUE;
        }
        case WM_COMMAND:
            if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == kCloseButton && self->closeCommand) {
                SendMessageW(GetParent(window), WM_COMMAND, MAKEWPARAM(self->closeCommand, BN_CLICKED), 0);
            }
            return 0;
        case WM_NCDESTROY:
            self->window = nullptr;
            break;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }
};

NotificationPanel::NotificationPanel() : impl_(std::make_unique<Impl>()) {}

NotificationPanel::~NotificationPanel() {
    impl_->WipeAll();
    if (impl_->window) {
        DestroyWindow(impl_->window);
    }
}

bool NotificationPanel::Create(HWND parent, HINSTANCE instance, int closeCommand, int openCommand) {
    Impl& s = *impl_;
    s.closeCommand = closeCommand;
    s.openCommand = openCommand;
    WNDCLASSEXW panel{sizeof(WNDCLASSEXW)};
    panel.lpfnWndProc = Impl::Proc;
    panel.hInstance = instance;
    panel.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    panel.lpszClassName = kPanelClass;
    RegisterClassExW(&panel);  // fails harmlessly when a second panel registers it again
    if (!CreateWindowExW(0, kPanelClass, kTitle, WS_CHILD | WS_CLIPCHILDREN | WS_VSCROLL, 0, 0, 10, 10, parent,
                         nullptr, instance, &s)) {
        return false;
    }
    s.closeButton = CreateWindowExW(0, L"BUTTON", L"Close notifications panel", WS_CHILD | BS_OWNERDRAW, 0, 0, 1, 1,
                                    s.window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCloseButton)), instance,
                                    nullptr);
    if (s.closeButton) {
        ui::TrackHover(s.closeButton, ui::kPanel);
    }
    return true;
}

HWND NotificationPanel::Window() const {
    return impl_->window;
}

void NotificationPanel::SetFonts(HFONT text, HFONT bold, HFONT title, HFONT icons) {
    impl_->text = text;
    impl_->bold = bold;
    impl_->title = title;
    impl_->icons = icons;
    ++impl_->fontsVersion;
    impl_->Relayout();
}

void NotificationPanel::Refresh(NotificationStore& store, const std::wstring& status, bool warn) {
    Impl& s = *impl_;
    NotificationQuery query;
    query.limit = SIZE_MAX;  // the store caps it at what it holds (200)
    query.includePreexisting = true;
    query.includeRemoved = true;
    query.includeSilent = true;
    NotificationPage page = store.Read(query, GetTickCount64());

    // Keep every notification that has not changed since the last refresh, with its layout; make
    // the new and changed ones; wipe the ones the store no longer has.
    std::unordered_map<uint64_t, std::unique_ptr<Item>> before;
    before.reserve(s.items.size());
    for (auto& item : s.items) {
        before[item->order] = std::move(item);
    }
    s.items.clear();
    s.items.reserve(page.records.size());
    s.live = 0;
    for (NotificationRecord& record : page.records) {
        const uint64_t order = record.firstSeq ? record.firstSeq : record.seq;
        const auto kept = before.find(order);
        std::unique_ptr<Item> item;
        if (kept != before.end() && kept->second->seq == record.seq) {
            item = std::move(kept->second);
            if (!item->removed) {
                // The label leaves the date out only for today, so it can change at midnight.
                std::wstring label;
                TimeLabelInto(label, record);
                if (label != item->time) {
                    item->blocks.clear();  // the blocks point into the old string
                    item->measuredWidth = -1;
                    WipeWide(item->time);
                    item->time = label;
                }
                WipeWide(label);
            }
        } else {
            item = std::make_unique<Item>();
            item->order = order;
            item->seq = record.seq;
            item->removed = record.removed || record.event == notify::kEventRemoved;
            item->earlier = (record.flags & notify::kFlagPreExisting) != 0;
            item->when = record.phoneDate;
            if (item->when.empty() && kept != before.end() && kept->second) {
                item->when = kept->second->when;  // a cleared one keeps its place in the timeline
                item->earlier = kept->second->earlier;
            }
            if (!item->removed) {
                WideInto(item->app, record.appName.empty() ? record.appId : record.appName);
                TimeLabelInto(item->time, record);
                WideInto(item->title, record.title);
                WideInto(item->subtitle, record.subtitle);
                WideInto(item->message, record.message);
                if (record.textHiddenByPhone) {
                    item->note = kHiddenText;
                    item->noteWarn = true;
                } else if (record.attributesMissing && record.title.empty() && record.message.empty()) {
                    item->note = kMissingText;
                } else if (record.messageSize > record.message.size()) {
                    item->note = kShortenedText;
                }
            }
        }
        if (kept != before.end()) {
            if (kept->second) {
                kept->second->Wipe();  // replaced by the changed notification
            }
            before.erase(kept);
        }
        if (!item->removed) {
            ++s.live;
        }
        notify::WipeRecordText(record);
        s.items.push_back(std::move(item));
    }
    for (auto& gone : before) {
        if (gone.second) {
            gone.second->Wipe();
        }
    }
    before.clear();
    std::sort(s.items.begin(), s.items.end(),
              [](const std::unique_ptr<Item>& a, const std::unique_ptr<Item>& b) { return ShownBefore(*a, *b); });
    if (s.selected && !s.Selected()) {
        s.selected = 0;  // the clicked notification was cleared or has left the store
    }

    WipeWide(s.status);
    s.status = status;
    s.warn = warn;
    s.count = s.live == 0 ? L"No notifications"
              : s.live == 1 ? L"1 notification"
                            : std::to_wstring(s.live) + L" notifications";
    s.Relayout();
}

std::wstring NotificationPanel::SelectedApp() const {
    const Item* item = impl_->Selected();
    return item ? item->app : std::wstring();
}

void NotificationPanel::Clear() {
    Impl& s = *impl_;
    s.selected = 0;
    s.WipeAll();
    s.scrollY = 0;
    s.contentHeight = 0;
    if (s.window) {
        SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS};
        SetScrollInfo(s.window, SB_VERT, &info, FALSE);
        InvalidateRect(s.window, nullptr, FALSE);
    }
}

size_t NotificationPanel::Count() const {
    return impl_->live;
}
