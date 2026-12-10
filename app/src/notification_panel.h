// The notification panel: a list beside the picture that shows every notification the store
// holds, in full, newest first by the phone's own time. A click on one selects it and offers to
// open its app on the iPhone or to copy its text. It shares the side column with the setup guide (main.cpp decides
// which of the two shows). It reads the store only when asked to refresh, keeps only the text it
// draws, and wipes that text when cleared. Nothing it shows is ever logged.
#pragma once

#include <windows.h>

#include <memory>
#include <string>

class NotificationStore;

class NotificationPanel {
public:
    NotificationPanel();
    ~NotificationPanel();
    NotificationPanel(const NotificationPanel&) = delete;
    NotificationPanel& operator=(const NotificationPanel&) = delete;

    // `closeCommand`: the WM_COMMAND id sent to the parent when the person closes the panel.
    // `openCommand`: the id sent when the person asks to open the clicked notification's app on
    // the phone; the parent then reads SelectedApp(). 0 leaves that menu item out.
    bool Create(HWND parent, HINSTANCE instance, int closeCommand, int openCommand = 0);
    HWND Window() const;
    // Fonts stay owned by the caller and must outlive the panel or be replaced first.
    void SetFonts(HFONT text, HFONT bold, HFONT title, HFONT icons);
    // The app name of the clicked notification as the panel shows it, or empty.
    std::wstring SelectedApp() const;
    // Reads every record the store holds (removed ones included) and lays them out, newest first
    // by the phone's time.
    // A notification unchanged since the last call keeps its text and measured layout; only new
    // and changed ones are converted and measured. `status` is the header's state sentence;
    // `warn` draws it in the warning colour.
    void Refresh(NotificationStore& store, const std::wstring& status, bool warn);
    // Wipes every text the panel holds and shows an empty list.
    void Clear();
    // Number of live (not removed) notifications drawn now.
    size_t Count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
