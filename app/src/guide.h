// The setup guide sits beside the picture. The user confirms the settings
// PhonePort cannot see. Connection events advance the rest of the guide.
#pragma once

#include <windows.h>

#include <memory>

#include "guide_steps.h"
#include "help_link.h"

class Guide {
public:
    // The support links the guide shows beside a step that is not done, or beside the network
    // or adapter warning. Each is a link the person clicks; the parent builds its address
    // (help_link::GuideStep). The order is pinned in help_link.h.
    using Help = help_link::GuidePlace;

    // WM_COMMAND ids sent to the parent: pair, choose phone N (firstPhone + N),
    // close (the user is done with the guide or wants it out of the way), open
    // Windows' network settings (the network is Public), and open the support link
    // for a Help place (firstHelp + the place's number; 0: no links).
    struct Commands {
        int pair = 0;
        int firstPhone = 0;
        int close = 0;
        int network = 0;
        int firstHelp = 0;
    };
    static constexpr int kMaxPhones = 3;

    Guide();
    ~Guide();
    Guide(const Guide&) = delete;
    Guide& operator=(const Guide&) = delete;

    bool Create(HWND parent, HINSTANCE instance, const Commands& commands);
    HWND Window() const;
    // Fonts stay owned by the caller and must outlive the panel or be replaced first.
    void SetFonts(HFONT text, HFONT bold, HFONT title, HFONT icons);
    void Update(const GuideState& state, bool restart = false);
    // True after the user verifies a click on the connected iPhone.
    bool Complete() const;

    // Panel width for `reference`'s DPI.
    static int Width(HWND reference);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
