#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "control_queue.h"

class NotificationStore;

struct ControlPeer {
    std::string token, name;
    bool elsewhere = false; // chosen for another mirror, so probably not the phone on screen
};
struct NativeControlState {
    std::vector<ControlPeer> peers;
    std::string bound, sender, message = "Bluetooth control disconnected";
    std::string pairs;      // every remembered sender and phone, as settings.ini stores them
    bool ready = false, focused = false, published = false, busy = false;
    bool waiting = false;   // the phone for this mirror is known; its Bluetooth has not connected yet
};
class NativeControl {
public:
    NativeControl();
    ~NativeControl();
    // `pairs` is every remembered sender and phone; the other two are the pair last in use.
    // With `bootstrap`, the first sender to mirror is taken as rememberedPhone's.
    void Start(const std::string& pairs = {}, std::string rememberedPhone = {}, std::string rememberedSender = {}, bool bootstrap = false);
    void Shutdown();
    void Pair();
    void Bind(std::string token);
    void Disconnect();
    void Focus(bool focused);
    void Mirror(bool active);
    void Pause(bool paused);
    void Picture(bool present, int width, int height, uint64_t generation=0);
    void AwaitPicture(uint64_t generation);
    void Invalidate();
    void Sender(const std::string& identity);
    void Submit(ControlKind kind, int x=0, int y=0, unsigned char key=0, unsigned char modifiers=0);
    void SubmitText(std::string text);
    // Logs why a press, key or text that the caller found control not ready for is being ignored.
    // Submit and SubmitText do this themselves; this is for a caller that checks State() first.
    void NoteIgnored(ControlKind kind);
    void RejectInput(const std::string& message);
    // Reports a pre-submission text refusal without disarming focus or dropping queued input.
    void NotifyInputError(const std::string& message);
    NativeControlState State() const;
    // iPhone notifications. A store makes the control thread run the notification reader
    // (AncsClient) on the selected phone while its input link is up, and pause it while input is
    // sent; nullptr asks the reader to stop. The control thread never waits for a reader: it
    // finishes its teardown on its own thread, and Shutdown waits at most 3 s for one still
    // finishing. `log` gets "[NOTIFY] ..." lines on the reader's thread, until Shutdown returns.
    // Returns at once; the control thread applies it within about 30 ms.
    void ShowNotifications(std::shared_ptr<NotificationStore> store,
                           std::function<void(const char* level, const std::string& line)> log = {});
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
