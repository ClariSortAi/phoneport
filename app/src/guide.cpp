#include "guide.h"

#include <algorithm>

#include "ui.h"

namespace {

constexpr wchar_t kGuideClass[] = L"AirWindowsGuide";
constexpr int kCloseButton = 1, kPairButton = 2, kDoneButton = 3, kNetworkButton = 4, kPhoneButton = 10;
constexpr int kNextButton = 5, kBackButton = 6;
constexpr int kHelpButton = 20;  // one per Guide::Help place, in order
constexpr int kHelpPlaces = static_cast<int>(Guide::Help::Count);
constexpr wchar_t kHelpLabel[] = L"Get help with this step";

struct TextBlock {
    RECT rect;
    std::wstring text;
    HFONT font;
    COLORREF color;
};

struct Badge {
    int centerX, centerY;
    int number;
};

struct ButtonSlot {
    HWND button;
    int x, y, width, height;
};

}  // namespace

bool GuideState::operator==(const GuideState& other) const {
    return receiverName == other.receiverName && addresses == other.addresses && mirroring == other.mirroring &&
           mirrorDevice == other.mirrorDevice && pairingOpen == other.pairingOpen && phones == other.phones &&
           boundPhone == other.boundPhone && chosen == other.chosen && ready == other.ready &&
           waiting == other.waiting && bluetoothStatus == other.bluetoothStatus && terms == other.terms &&
           adapterProblem == other.adapterProblem && networkNote == other.networkNote &&
           networkBlocking == other.networkBlocking && packaged == other.packaged &&
           firewallReady == other.firewallReady;
}

struct Guide::Impl {
    HWND window = nullptr;
    HWND closeButton = nullptr, pairButton = nullptr, doneButton = nullptr, networkButton = nullptr;
    HWND nextButton = nullptr, backButton = nullptr;
    HWND phoneButtons[Guide::kMaxPhones] = {};
    HWND helpButtons[kHelpPlaces] = {};  // support links; none when commands.firstHelp is 0
    Guide::Commands commands;
    GuideState state;
    HFONT text = nullptr, bold = nullptr, title = nullptr, icons = nullptr;
    std::vector<TextBlock> blocks;
    std::vector<Badge> badges;
    std::vector<ButtonSlot> buttons;
    GuideProgress progress;
    GuidePage page = GuidePage::Network;
    std::wstring pcName;
    int stepNumber = 0, stepCount = 0, progressY = 0;
    int scrollY = 0;
    int contentHeight = 0;
    bool layingOut = false;

    int Dip(int value) const { return ui::Dip(window, value); }

    void Place(HWND button, int x, int y, int width, int height) {
        buttons.push_back({button, x, y, width, height});
    }

    // Queues the support link for `place` under what is already at `y`. Returns the height used.
    int PlaceHelp(Guide::Help place, int x, int y, int width) {
        HWND button = helpButtons[static_cast<int>(place)];
        if (!button) {
            return 0;
        }
        Place(button, x, y + Dip(4), std::min(width, Dip(220)), Dip(28));
        return Dip(4) + Dip(28);
    }

    void ApplyButtons() {
        for (const ButtonSlot& slot : buttons) {
            MoveWindow(slot.button, slot.x, slot.y - scrollY, slot.width, slot.height, TRUE);
            ShowWindow(slot.button, SW_SHOWNA);
        }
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
        ApplyButtons();
        InvalidateRect(window, nullptr, FALSE);
    }

    // Measures `words` wrapped to `width` and queues them at `y`. Returns their height.
    int Add(HDC dc, const std::wstring& words, HFONT font, COLORREF color, int x, int y, int width) {
        if (words.empty()) {
            return 0;
        }
        const int safeWidth = std::max(Dip(80), width);
        HGDIOBJ old = SelectObject(dc, font);
        RECT measured{x, y, x + safeWidth, y};
        DrawTextW(dc, words.c_str(), -1, &measured, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
        blocks.push_back({RECT{x, y, x + safeWidth, measured.bottom}, words, font, color});
        return measured.bottom - y;
    }

    // One task fills the panel. The numbered lines are taps or clicks, in order.
    int LayoutPage(HDC dc, int width) {
        const int margin = Dip(20);
        const int full = std::max(Dip(120), width - margin * 2);
        const int indent = Dip(32);
        int y = Dip(18);
        const auto line = [&](const std::wstring& words, COLORREF color = ui::kTextDim) {
            if (!words.empty()) y += Add(dc, words, text, color, margin, y, full) + Dip(14);
        };
        const auto heading = [&](const wchar_t* phase, int number, int count, const wchar_t* task) {
            stepNumber = number;
            stepCount = count;
            std::wstring label = phase;
            if (count) label += L"  ·  " + std::to_wstring(number) + L" of " + std::to_wstring(count);
            y += Add(dc, label, bold, ui::kAccent, margin, y, full - Dip(30)) + Dip(14);
            progressY = y;
            if (count) y += Dip(18);
            y += Add(dc, task, title, ui::kText, margin, y, full) + Dip(10);
        };
        const auto instruction = [&](const std::wstring& words) {
            const int number = static_cast<int>(badges.size()) + 1;
            badges.push_back({margin + Dip(11), y + Dip(11), number});
            const int height = Add(dc, words, text, ui::kText, margin + indent, y + Dip(2), full - indent);
            y += std::max(Dip(22), height + Dip(2)) + Dip(14);
        };
        const auto button = [&](HWND handle, const wchar_t* label) {
            SetWindowTextW(handle, label);
            Place(handle, margin, y, full, Dip(36));
            y += Dip(44);
        };
        const auto help = [&](Guide::Help place) { y += PlaceHelp(place, margin, y, full) + Dip(8); };
        const auto network = [&] {
            line(state.networkNote, ui::kWarn);
            button(networkButton, L"Open network settings");
            help(Guide::Help::Network);
        };
        const std::wstring receiver = state.receiverName.empty() ? L"this PC" : L"“" + state.receiverName + L"”";
        const std::wstring computer = pcName.empty() ? L"this PC" : L"“" + pcName + L"”";

        switch (page) {
        case GuidePage::Network:
            heading(L"Screen mirroring", 1, 2, L"Connect this PC");
            if (state.networkBlocking) {
                network();
            } else {
                line(L"Connect this PC to Wi-Fi or plug in an Ethernet cable. We’ll move on when Windows connects.");
            }
            break;
        case GuidePage::Wifi:
            heading(L"Screen mirroring", 1, 2, L"Connect your iPhone");
            line(L"Your iPhone and PC need to be on the same network. A wired PC works too.");
            instruction(L"On your iPhone, open Settings and tap Wi-Fi.");
            instruction(L"Turn on Wi-Fi and choose the network this PC uses.");
            instruction(L"Look for a checkmark next to the network name.");
            button(nextButton, L"I’m on the same network");
            break;
        case GuidePage::Mirror:
            heading(L"Screen mirroring", 2, 2, L"Show your screen");
            instruction(L"Swipe down from the top-right corner of your iPhone to open Control Center. If it has a Home button, swipe up from the bottom instead.");
            instruction(L"Tap Screen Mirroring. Look for two overlapping rectangles.");
            instruction(L"Tap " + receiver + L" in the list.");
            line(L"Waiting for your iPhone’s picture…", ui::kAccent);
            if (!state.packaged && !state.firewallReady)
                line(L"Missing from the list? Allow PhonePort through Windows Firewall on private networks.");
            button(backButton, L"Back to Wi-Fi");
            help(Guide::Help::Mirror);
            break;
        case GuidePage::Bluetooth:
            heading(L"Mouse and keyboard", 1, 6, L"Turn on Bluetooth");
            line(L"Your screen is visible. To click and type from this PC, start on your iPhone.");
            if (!state.adapterProblem.empty()) {
                line(state.adapterProblem, ui::kWarn);
                button(doneButton, L"Just mirror my screen");
                help(Guide::Help::Adapter);
            }
            instruction(L"Open Settings on your iPhone.");
            instruction(L"Tap Bluetooth.");
            instruction(L"Turn Bluetooth on and leave this screen open.");
            if (state.waiting) {
                instruction(L"Tap " + computer + L" under My Devices to reconnect.");
                line(L"Waiting for your iPhone to reconnect…", ui::kAccent);
                line(L"Already connected or can’t see your PC? Check AssistiveTouch next.");
                button(nextButton, L"Continue to AssistiveTouch");
            } else {
                instruction(L"On this PC, click Pair Bluetooth below. You’ll have two minutes to pair.");
                if (state.bluetoothStatus != L"Bluetooth control disconnected")
                    line(state.bluetoothStatus, ui::kWarn);
                button(pairButton, L"Pair Bluetooth");
            }
            if (state.adapterProblem.empty()) button(doneButton, L"Just mirror my screen");
            help(Guide::Help::Pair);
            break;
        case GuidePage::Pair:
            heading(L"Mouse and keyboard", 2, 6, L"Pair with this PC");
            instruction(L"On your iPhone, open Settings › Bluetooth.");
            instruction(L"Tap " + computer + L" under Other Devices. If it’s under My Devices, tap it to reconnect.");
            instruction(L"If a code appears, compare it on both screens. Cancel if the codes differ.");
            instruction(L"If they match, tap Pair on your iPhone and click Yes in Windows.");
            line(L"Waiting for your iPhone…", ui::kAccent);
            if (state.mirroring) {
                line(L"If your PC is missing or already says Connected, continue below.");
                button(nextButton, L"Continue to AssistiveTouch");
            }
            help(Guide::Help::Pair);
            break;
        case GuidePage::Touch:
            heading(L"Mouse and keyboard", 3, 6, L"Turn on AssistiveTouch");
            line(state.ready ? L"Bluetooth is connected. Let’s check the two mouse settings on your iPhone."
                             : L"This lets your PC mouse tap the screen. Turn it on from your iPhone.");
            instruction(L"On your iPhone, go to the main Settings screen.");
            instruction(L"Tap Accessibility.");
            instruction(L"Tap Touch.");
            instruction(L"Tap AssistiveTouch.");
            instruction(L"Turn on the top switch. Stay on this screen.");
            line(L"A floating button may appear. That’s normal.");
            button(nextButton, L"AssistiveTouch is on");
            button(doneButton, L"Just mirror my screen");
            help(Guide::Help::Pair);
            break;
        case GuidePage::Devices:
            heading(L"Mouse and keyboard", 4, 6, L"Add your PC to AssistiveTouch");
            instruction(L"On the AssistiveTouch screen, scroll down to Pointer Devices.");
            instruction(L"Tap Devices.");
            instruction(L"Look for " + computer + L". Already there? Click “My PC is listed in Devices” below.");
            instruction(L"If it’s missing, tap Bluetooth Devices.");
            instruction(L"Tap " + computer + L". If asked to pair, confirm only if both codes match.");
            line(L"Use the Bluetooth name. It can differ from the name you chose for Screen Mirroring.");
            button(nextButton, L"My PC is listed in Devices");
            button(backButton, L"Back to AssistiveTouch");
            if (!state.ready && state.phones.empty()) {
                line(L"Can’t find your PC? Click Pair Bluetooth to make it visible for two minutes, then look again.");
                button(pairButton, L"Pair Bluetooth");
            }
            help(Guide::Help::Pair);
            break;
        case GuidePage::Choose:
            heading(L"Mouse and keyboard", 5, 6, L"Choose your iPhone");
            if (state.chosen) {
                line(L"Waiting for the selected iPhone. Keep it unlocked and make sure it’s the phone you’re mirroring.");
                line(state.bluetoothStatus);
            } else if (state.waiting || state.phones.empty()) {
                line(L"Your iPhone hasn’t connected to PhonePort yet.", ui::kWarn);
                instruction(L"Click Pair Bluetooth below.");
                instruction(L"On the iPhone, open Settings › Bluetooth and tap " + computer + L".");
                instruction(L"If prompted, approve pairing on both screens only if the codes match.");
                button(pairButton, L"Pair Bluetooth");
            } else {
                line(L"On this PC, click the name of the iPhone you’re mirroring. Its dot will turn green when it’s connected.");
                for (size_t i = 0; i < state.phones.size() && i < Guide::kMaxPhones; ++i)
                    button(phoneButtons[i], state.phones[i].c_str());
                if (state.phones.size() > Guide::kMaxPhones)
                    line(L"Use the phone menu above to see every paired phone.");
                line(L"Missing your iPhone? Open the phone menu above and choose Pair Bluetooth.");
            }
            button(backButton, L"Check AssistiveTouch devices");
            help(Guide::Help::ChoosePhone);
            break;
        case GuidePage::Test:
            heading(L"Mouse and keyboard", 6, 6, L"Try a click");
            instruction(L"On your iPhone, go back to the main Settings screen. Scroll until you see General.");
            instruction(L"On this PC, click General inside the iPhone picture.");
            line(L"Did General open on your iPhone?", ui::kText);
            button(nextButton, L"Yes, the click worked");
            button(backButton, L"No, check AssistiveTouch");
            help(Guide::Help::Pair);
            break;
        case GuidePage::Finish: {
            heading(L"Setup complete", 0, 0, L"You’re ready");
            line(L"Click a text field in the picture to type. Click another window to use the keyboard in Windows again.");
            line(L"Click Home in the toolbar to return to your iPhone’s Home Screen.");
            const std::wstring rightClickHome =
                L"Want right-click to go Home too? On the iPhone, open AssistiveTouch › Pointer Devices › Devices › this PC › "
                L"Customize Additional Buttons. Right-click the picture and assign Button 2 to Home.";
            line(rightClickHome);
            button(doneButton, L"Finish");
            break;
        }
        }

        if (page != GuidePage::Network && !state.mirroring && !state.networkNote.empty()) network();
        if (page != GuidePage::Bluetooth && !state.adapterProblem.empty() && !state.ready) {
            line(state.adapterProblem, ui::kWarn);
            help(Guide::Help::Adapter);
        }
        if (!state.terms.empty()) {
            y += Dip(10);
            line(state.terms);
        }
        Place(closeButton, width - Dip(42), Dip(10), Dip(32), Dip(32));
        return y + Dip(12);
    }

    void Relayout() {
        if (!window || !text || layingOut) return;
        layingOut = true;
        const GuidePage next = progress.Current(state);
        if (page != next) scrollY = 0;
        page = next;
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& slot : buttons) ShowWindow(slot.button, SW_HIDE);
            blocks.clear();
            badges.clear();
            buttons.clear();
            RECT client{};
            GetClientRect(window, &client);
            HDC dc = GetDC(window);
            contentHeight = LayoutPage(dc, client.right);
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
            if (after.right == client.right) {
                break;
            }
        }
        ApplyButtons();
        layingOut = false;
        InvalidateRect(window, nullptr, FALSE);
    }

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
        const RECT divider{0, 0, 1, client.bottom};
        HBRUSH line = CreateSolidBrush(ui::kDivider);
        FillRect(dc, &divider, line);
        DeleteObject(line);
        SetBkMode(dc, TRANSPARENT);

        for (const TextBlock& block : blocks) {
            HGDIOBJ old = SelectObject(dc, block.font);
            SetTextColor(dc, block.color);
            RECT rect = block.rect;
            OffsetRect(&rect, 0, -scrollY);
            DrawTextW(dc, block.text.c_str(), -1, &rect, DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, old);
        }
        if (stepCount) {
            const int gap = Dip(4);
            const int segment = (client.right - Dip(40) + gap) / stepCount;
            const int top = progressY - scrollY;
            for (int i = 0; i < stepCount; ++i) {
                const int x = Dip(20) + i * segment;
                const RECT part{x, top, x + segment - gap, top + Dip(3)};
                ui::FillRounded(dc, part, Dip(1), i < stepNumber ? ui::kAccent : ui::kControlLine);
            }
        }
        const int radius = Dip(11);
        for (const Badge& badge : badges) {
            const int centerY = badge.centerY - scrollY;
            ui::FillCircle(dc, badge.centerX, centerY, radius, ui::kControlLine);
            HGDIOBJ old = SelectObject(dc, bold);
            SetTextColor(dc, ui::kText);
            const wchar_t digit[2] = {static_cast<wchar_t>(L'0' + badge.number), 0};
            RECT rect{badge.centerX - radius, centerY - radius, badge.centerX + radius, centerY + radius};
            DrawTextW(dc, digit, 1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, old);
        }

        BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
        EndPaint(window, &paint);
    }

    void DrawItem(const DRAWITEMSTRUCT& item) {
        ui::ButtonLook look;
        if (item.hwndItem == closeButton) {
            look.kind = ui::ButtonKind::Subtle;
            look.glyph = ui::kGlyphClose;
            look.showLabel = false;
        } else if (item.hwndItem == pairButton) {
            look.kind = ui::ButtonKind::Accent;
            look.glyph = ui::kGlyphBluetooth;
        } else if (item.hwndItem == networkButton) {
            look.kind = ui::ButtonKind::Accent;
            look.glyph = ui::kGlyphSettings;
        } else if (std::find(std::begin(helpButtons), std::end(helpButtons), item.hwndItem) != std::end(helpButtons)) {
            look.kind = ui::ButtonKind::Subtle;  // a link to the support page
            look.alignLeft = true;
        } else if (item.hwndItem == nextButton || item.hwndItem == doneButton || item.hwndItem == backButton) {
            look.kind = item.hwndItem == nextButton || page == GuidePage::Finish
                            ? ui::ButtonKind::Accent : ui::ButtonKind::Plain;
        } else {
            look.kind = ui::ButtonKind::Plain;
            look.glyph = ui::kGlyphPhone;
            look.alignLeft = true;
        }
        ui::DrawButton(item, look, text, icons);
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
        case WM_DRAWITEM:
            self->DrawItem(*reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
            return TRUE;
        case WM_COMMAND: {
            if (HIWORD(wParam) != BN_CLICKED) {
                break;
            }
            const int id = LOWORD(wParam);
            int command = 0;
            if (id == kNextButton || id == kBackButton) {
                if (id == kNextButton) self->progress.Confirm(self->page);
                else self->progress.Review(self->page);
                self->Relayout();
                return 0;
            } else if (id == kPairButton) {
                command = self->commands.pair;
            } else if (id == kNetworkButton) {
                command = self->commands.network;
            } else if (id == kCloseButton || id == kDoneButton) {
                command = self->commands.close;
            } else if (id >= kPhoneButton && id < kPhoneButton + Guide::kMaxPhones) {
                command = self->commands.firstPhone + (id - kPhoneButton);
            } else if (id >= kHelpButton && id < kHelpButton + kHelpPlaces && self->commands.firstHelp) {
                command = self->commands.firstHelp + (id - kHelpButton);
            }
            if (command) {
                SendMessageW(GetParent(window), WM_COMMAND, MAKEWPARAM(command, BN_CLICKED), 0);
            }
            return 0;
        }
        case WM_NCDESTROY:
            self->window = nullptr;
            break;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }
};

Guide::Guide() : impl_(std::make_unique<Impl>()) {}

Guide::~Guide() {
    if (impl_->window) {
        DestroyWindow(impl_->window);
    }
}

bool Guide::Create(HWND parent, HINSTANCE instance, const Commands& commands) {
    Impl& s = *impl_;
    s.commands = commands;
    // The user may have renamed the AirPlay receiver independently of Windows.
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD length = ARRAYSIZE(computer);
    if (GetComputerNameW(computer, &length)) s.pcName = computer;
    WNDCLASSEXW panel{sizeof(WNDCLASSEXW)};
    panel.lpfnWndProc = Impl::Proc;
    panel.hInstance = instance;
    panel.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    panel.lpszClassName = kGuideClass;
    RegisterClassExW(&panel);  // fails harmlessly when a second panel registers it again
    if (!CreateWindowExW(0, kGuideClass, L"Setup guide", WS_CHILD | WS_CLIPCHILDREN | WS_VSCROLL, 0, 0, 10, 10, parent,
                         nullptr, instance, &s)) {
        return false;
    }
    const auto button = [&](const wchar_t* label, int id) {
        HWND handle = CreateWindowExW(0, L"BUTTON", label, WS_CHILD | BS_OWNERDRAW, 0, 0, 1, 1, s.window,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        ui::TrackHover(handle, ui::kPanel);
        return handle;
    };
    s.closeButton = button(L"Close setup guide", kCloseButton);
    s.pairButton = button(L"Pair Bluetooth", kPairButton);
    s.doneButton = button(L"Close guide", kDoneButton);
    s.nextButton = button(L"Next", kNextButton);
    s.backButton = button(L"Back", kBackButton);
    s.networkButton = button(L"Open network settings", kNetworkButton);
    for (int i = 0; i < kMaxPhones; ++i) {
        s.phoneButtons[i] = button(L"", kPhoneButton + i);
    }
    if (commands.firstHelp) {
        for (int i = 0; i < kHelpPlaces; ++i) {
            s.helpButtons[i] = button(kHelpLabel, kHelpButton + i);
        }
    }
    ShowWindow(s.closeButton, SW_SHOWNA);
    return true;
}

HWND Guide::Window() const {
    return impl_->window;
}

void Guide::SetFonts(HFONT text, HFONT bold, HFONT title, HFONT icons) {
    impl_->text = text;
    impl_->bold = bold;
    impl_->title = title;
    impl_->icons = icons;
    impl_->Relayout();
}

void Guide::Update(const GuideState& state, bool restart) {
    if (restart) {
        impl_->progress = {};
        impl_->scrollY = 0;
    } else if (impl_->state == state && !impl_->blocks.empty()) {
        return;
    }
    impl_->progress.Changed(impl_->state, state);
    impl_->state = state;
    impl_->Relayout();
}

bool Guide::Complete() const {
    return impl_->page == GuidePage::Finish;
}

int Guide::Width(HWND reference) {
    return ui::Dip(reference, 340);
}
