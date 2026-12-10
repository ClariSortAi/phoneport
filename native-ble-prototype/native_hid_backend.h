// Experimental C++/WinRT BLE HID backend; no window hooks or automatic input.
#pragma once
#include <memory>
#include <string>
#include <vector>
#include <functional>

struct NativeHidPeer { std::string fingerprint, name; bool absolute = false; };
struct NativeHidView {
    std::vector<NativeHidPeer> peers;
    std::string bound;
    bool published = false, persistent = false;
};
// The selected phone, for the in-process notification reader (AncsClient::SetTarget).
// deviceId is the raw Windows device id: never log it, never write it anywhere.
// connected: keyboard, mouse and absolute reports are subscribed on active sessions and the
// device reports Connected (the control worker's "subscribed").
struct NativeHidSelected {
    std::wstring deviceId;
    std::string fingerprint;
    bool connected = false;
};

class NativeHidBackend {
public:
    NativeHidBackend();
    ~NativeHidBackend();
    NativeHidBackend(const NativeHidBackend&) = delete;
    NativeHidBackend& operator=(const NativeHidBackend&) = delete;

    void Initialize(bool diagnosticReads = false); // local service only, never advertises
    void Advertise(unsigned seconds);   // bounded 1..120 second discovery
    void ExtendDiscovery(unsigned seconds); // keep an open window at least this long; 10-minute cap
    void OpenDiscovery(unsigned seconds);   // Advertise, or restart the window of an open publication
    void SetTrace(std::function<void(const std::string&)> trace); // pointer reports with a button down or changing
    void Poll();                       // expire discovery; invoke at least 10 Hz
    bool PublicationStopFailed() const; // caller must end this backend/process
    std::string Status() const;         // JSON; no raw peer identifiers
    void Bind(const std::string& fingerprint); // select a subscribed phone; releases the one it replaces
    void Unbind();                     // release and deselect; the service and every subscription stay
    void EnableOneAction();            // expires in two seconds
    NativeHidView Inspect();           // worker only; resolves names without pairing
    NativeHidSelected SelectedPhone() const; // worker only, after Inspect; no Bluetooth calls or waits
    void KeepPublishedWhileBound(bool keep); // GUI connected mode; CLI defaults false
    void SetActionGuard(std::function<bool()> guard); // checks queued action lease before each send
    void CancelInput();               // thread safe; no Bluetooth calls or waits
    void PressKey(unsigned char usage, unsigned char modifiers = 0, bool releaseAll = true); // one key or shortcut (key_strokes.h), then release
    void Move(int dx, int dy);
    void Point(int x, int y);          // absolute 0..32767; report3, no button press
    void Tap(int x, int y);            // atomic absolute position, relative press/release
    void TapAbsolute(int x, int y);    // diagnostic: same-coordinate absolute buttons only
    void Pointer(int x, int y, bool down, bool transition); // focused GUI gesture; caller bounds hold and releases
    // Hover at absolute x,y (no button), then `ticks` (1..16) relative reports, each with wheel
    // (byte 3) and pan (byte 4) of -1, 0 or +1. Wheel -1 moves the content down, as a PC wheel up.
    void Wheel(int x, int y, int wheel, int pan, int ticks);
    void HomeButton(int x=-1,int y=-1); // button2 at optional absolute XY (right-click); Home only if the user maps it
    void Click();
    void Type(const std::string& text, bool releaseAll=true); // UTF-8 the U.S. layout types (key_strokes.h), 1..80 keystrokes, bounded two seconds
    void Stop();                       // cancel input and send release reports
    void Shutdown();                    // Stop, stop advertising, unregister events
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
