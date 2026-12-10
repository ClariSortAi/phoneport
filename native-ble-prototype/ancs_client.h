// Reads the selected iPhone's notifications over the Apple Notification Center Service (ANCS)
// as a GATT client on the link the phone already opened for input. Off unless the app
// constructs it. Nothing here asks Windows to connect, and MaintainConnection is never set.
//
// Threading: one worker thread per client owns every WinRT object (multi-threaded apartment).
// Bluetooth event handlers only copy bytes into an inbox and never block. No public method
// blocks, except Join, which waits at most as long as it is told to. The worker owns shared
// references to everything it uses (store, busy flag, log callback), so it may outlive this
// object. Log lines go through the callback only and never hold a device id, app id, title,
// subtitle, message, phone date or notification uid: only counts, state and status names,
// HRESULTs and the 16-hex phone fingerprint.
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>

class NotificationStore;

class AncsClient {
 public:
    // level is "I", "W" or "E"; line starts with "[NOTIFY] ". Called on the worker thread, and
    // once from the destructor if the worker is still finishing. It must not block or throw. The
    // worker keeps its own copy, which can be called after this object is gone: a caller that
    // can end first must make the callback safe for that (NativeControl closes a shared gate).
    using LogFn = std::function<void(const char* level, const std::string& line)>;

    AncsClient(std::shared_ptr<NotificationStore> store, LogFn log);
    // Stop(), then joins the worker if it has ended; otherwise leaves it to finish on its own
    // (detached, with its shared references) and logs one line. Never waits.
    ~AncsClient();
    AncsClient(const AncsClient&) = delete;
    AncsClient& operator=(const AncsClient&) = delete;

    // The phone to read: its Windows device id and 16-hex fingerprint. Give an id only while that
    // phone is selected and its input link is connected; an empty id means no phone. A change of
    // id ends the current session (the store is reset), and interrupts a Bluetooth step that is
    // waiting. Never blocks; never logs the id.
    void SetTarget(std::wstring deviceId, std::string fingerprint);

    // Lock-free flag shared with the caller (NativeControl's "an input action is running"). While
    // it is set no attribute request, re-subscribe, service lookup or subscribe step starts; a
    // lookup or re-subscribe that is under way gives up before its next radio step and stays due.
    // The worker holds its own reference, so the flag lives as long as either side needs it.
    void SetInputBusy(std::shared_ptr<const std::atomic<bool>> busy);

    // Asks the worker to end the session and returns at once. The worker then interrupts the step
    // it is waiting on, writes CCCD None to Notification Source, then Data Source, for each one it
    // subscribed while the phone is still connected (at most 1 s each), resets the store, sets the
    // state to off and exits. Safe to call twice.
    void Stop();

    // True once the worker has ended (after Stop). Never blocks.
    bool Finished() const;

    // Stop(), then waits at most timeoutMs for the worker to end and joins it. True when it has
    // ended (or there is none). Blocks the caller: never call it on a thread that sends phone input.
    bool Join(unsigned timeoutMs);

    struct Impl;  // opaque; defined in ancs_client.cpp

 private:
    std::shared_ptr<Impl> impl_;
    std::thread worker_;
    bool stopped_ = false;
};
