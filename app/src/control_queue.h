#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <cmath>
#include "key_strokes.h"

enum class ControlKind { Point, Click, Down, Up, ScrollUp, ScrollDown, Text, Key, Home, Secondary, ScrollLeft, ScrollRight };
inline bool IsScroll(ControlKind kind) {
    return kind == ControlKind::ScrollUp || kind == ControlKind::ScrollDown || kind == ControlKind::ScrollLeft || kind == ControlKind::ScrollRight;
}
// One PC wheel notch goes to the phone as HID ticks on the relative mouse report (wheel byte and
// AC pan byte), which scroll with AssistiveTouch's Perform Touch Gestures on or off (seen on iOS
// 26; on iOS 27.2.1 seen with it off). Seen on an
// iPhone 11 on 2026-12-10: wheel byte -1 moves the content down (towards the top of a list), as
// a PC wheel turned up; 5 ticks moved a list about 170 to 240 px of a 1080 px picture; 8 pan
// ticks turned a Home Screen page.
constexpr int kWheelTicksPerNotch = 3;
constexpr int kPanTicksPerNotch = 8;
// The pan sign for "scroll right" (WM_MOUSEHWHEEL positive). Confirmed on an iPhone 15 Pro Max,
// iOS 27.2.1, on 2026-12-10: iosctl page right showed the next Home Screen page and page left
// came back to the first.
constexpr int kPanRightSign = +1;
struct ScrollTicks { int wheel = 0, pan = 0, count = 0; };
// The ticks for one notch of a scroll kind; count 0 for any other kind.
inline ScrollTicks TicksFor(ControlKind kind) {
    switch (kind) {
    case ControlKind::ScrollUp: return {-1, 0, kWheelTicksPerNotch};
    case ControlKind::ScrollDown: return {+1, 0, kWheelTicksPerNotch};
    case ControlKind::ScrollRight: return {0, kPanRightSign, kPanTicksPerNotch};
    case ControlKind::ScrollLeft: return {0, -kPanRightSign, kPanTicksPerNotch};
    default: return {};
    }
}
// The scroll kind for whole notches from WM_MOUSEWHEEL (vertical) or WM_MOUSEHWHEEL: a positive
// Windows delta is a wheel turned up (ScrollUp) or a scroll to the right.
inline ControlKind WheelKind(bool vertical, int notches) {
    return vertical ? (notches > 0 ? ControlKind::ScrollUp : ControlKind::ScrollDown)
                    : (notches > 0 ? ControlKind::ScrollRight : ControlKind::ScrollLeft);
}
// Notches that arrive while a scroll of the same kind at the same point still waits join it, so
// a 12-notch iosctl flick posted 120 ms apart fits in the two scroll actions that may wait. One
// action holds up to 18 ticks: 6 vertical notches or 2 horizontal ones. Each notch still goes to
// the phone as its own hover and ticks (native_control.cpp), as a single notch always did.
constexpr int kScrollTicksPerAction = 18;
inline int MaxNotches(ControlKind kind) {
    const int count = TicksFor(kind).count;
    return count ? std::max(1, kScrollTicksPerAction / count) : 0;
}
// Deadline budget for scrolling at the slow end of BLE (about 10 reports a second): per notch
// the hover, the ticks and Stop's three releases, plus the 60 ms dwell; once per action a long
// pointer jump may settle for up to 800 ms (native_hid_backend.cpp kSettleCapMs).
constexpr uint64_t kScrollReportMs = 100, kScrollSettleMs = 800;
inline uint64_t NotchMs(ControlKind kind) { return 60 + kScrollReportMs * uint64_t(TicksFor(kind).count + 4); }
// WM_MOUSEWHEEL may deliver fractions of a 120-unit notch. Carry only the
// current focused picture's short-lived remainder, never a previous gesture.
class WheelSteps {
public:
    void Reset() { remainder_=0; generation_=0; last_=0; }
    int Add(int delta,uint64_t generation,uint64_t now) {
        if(generation!=generation_ || now<last_ || now-last_>500)remainder_=0;
        generation_=generation;last_=now;
        // ponytail: bound a single event to four notches; no new gesture queue.
        remainder_+=std::clamp(delta,-480,480);
        const int steps=remainder_/120;remainder_%=120;return steps;
    }
private:
    int remainder_=0;
    uint64_t generation_=0,last_=0;
};
struct ControlAction {
    ControlKind kind;
    int x = 0, y = 0;
    unsigned char key = 0;
    unsigned char modifiers = 0; // Key only: keys::kCtrl, kShift, kOption, kCommand
    uint64_t epoch = 0, deadline = 0;
    std::string text; // Text only: UTF-8
    size_t strokes = 0; // Text only: keystrokes in text, kept by the queue
    int notches = 1; // scroll kinds only: notches joined into this action, kept by the queue
};
inline uint64_t ScrollMs(const ControlAction& action) {
    return kScrollSettleMs + uint64_t(std::max(1, action.notches)) * NotchMs(action.kind);
}
// Queued text can be notification text (the app's name in "Open <app> on the iPhone"), so the
// queue zeroes a text buffer before it is freed or reused. Volatile stores are not optimized away.
inline void WipeQueuedText(std::string& s) {
    if (s.capacity()) {
        s.resize(s.capacity());
        volatile char* p = &s[0];
        for (size_t i = 0; i < s.size(); ++i) p[i] = 0;
    }
    s.clear();
}
// Removes the first n bytes and zeroes the bytes the shorter text no longer uses.
inline void EraseFrontWiped(std::string& s, size_t n) {
    n = std::min(n, s.size());
    const size_t old = s.size();
    s.erase(0, n);
    s.resize(old);
    volatile char* p = &s[0];
    for (size_t i = old - n; i < old; ++i) p[i] = 0;
    s.resize(old - n);
}
// Appends src; when dst must grow, its old buffer is zeroed before it is freed.
inline void AppendWiped(std::string& dst, const std::string& src) {
    if (dst.capacity() - dst.size() >= src.size()) { dst += src; return; }
    std::string grown;
    grown.reserve(std::max(dst.size() + src.size(), dst.capacity() * 2));
    grown.append(dst).append(src);
    WipeQueuedText(dst);
    dst.swap(grown);
}
// Pending text the queue holds, in characters. A character costs one or two keystrokes
// (a dead accent is two), and each keystroke is a press and a release report.
constexpr size_t kTextLimit = 4096;
// Budget per keystroke for a text job's deadline. BLE was seen at about 10 to 16 reports
// a second plus inter-report pacing (~224 ms per 2-report keystroke at the slow end);
// 320 ms covers slow links so a long paste is not cut off half typed. Focus loss still drops it at once.
constexpr uint64_t kTextMsPerStroke = 320;
// Keystrokes per chunk. Each chunk takes a fresh two-second backend lease, and eight
// reports fit in it at the slow end, as four ASCII characters always did.
constexpr size_t kChunkStrokes = 4;
// Both walk the text in place: no decoded copy is left on the heap.
inline size_t TextStrokes(std::string_view utf8) {
    size_t strokes = 0;
    for (size_t pos = 0; pos < utf8.size();) strokes += std::max<size_t>(1, keys::StrokeCount(keys::NextUtf8(utf8, pos)));
    return strokes;
}
inline size_t TextChars(std::string_view utf8) {
    size_t chars = 0;
    for (size_t pos = 0; pos < utf8.size(); ++chars) keys::NextUtf8(utf8, pos);
    return chars;
}
// Queue mutation is serialized by its owner. Valid() is also used by the BLE
// send path and reads only atomics, allowing focus loss to invalidate an action.
class ControlQueue {
public:
    enum class Failure { None, QueueFull, TextLimit, Expired };
    void Focus(bool enabled) {
        armed_.store(false);
        epoch_.fetch_add(1);
        lastDiscarded_ = actions_.size();
        for (auto& queued : actions_) WipeQueuedText(queued.text);
        actions_.clear();
        textChars_=0;failure_=Failure::None;scrollBusyUntil_=0;
        armed_.store(enabled);
    }
    bool Armed() const { return armed_.load(); }
    bool Push(ControlAction action, uint64_t now) {
        // The caller's copy of any text is zeroed on every return path.
        struct ArgWipe { std::string& text; ~ArgWipe() { WipeQueuedText(text); } } argWipe{action.text};
        if (!Armed()) return false;
        size_t queuedTextStrokes = 0, queuedScrolls = 0;
        // Scrolling ahead of this action: the one being sent, then the queued ones.
        uint64_t scrollAhead = now < scrollBusyUntil_ ? scrollBusyUntil_ - now : 0;
        for (const auto& queued : actions_) {
            if (queued.kind == ControlKind::Text) queuedTextStrokes += queued.strokes;
            if (IsScroll(queued.kind)) { scrollAhead += ScrollMs(queued); ++queuedScrolls; }
        }
        // A text job's deadline grows with all queued keystrokes ahead of and inside it, never less than 30 s.
        const auto textDeadline=[now,scrollAhead](size_t totalStrokes){return now+scrollAhead+std::max<uint64_t>(30000,kTextMsPerStroke*totalStrokes);};
        const uint64_t aheadBudget = kTextMsPerStroke * queuedTextStrokes + scrollAhead;
        action.epoch = epoch_.load();
        action.deadline = now + 2000 + aheadBudget;
        if(action.kind==ControlKind::Text){
            if(action.text.empty())action.text.assign(1,char(action.key));
            const size_t chars=TextChars(action.text);
            if(textChars_+chars>kTextLimit){Focus(false);failure_=Failure::TextLimit;return false;}
            textChars_+=chars;
            action.strokes=TextStrokes(action.text);
            const size_t totalStrokes = queuedTextStrokes + action.strokes;
            if(!actions_.empty() && actions_.back().kind==ControlKind::Text){
                auto& back=actions_.back();AppendWiped(back.text,action.text);back.strokes+=action.strokes;
                back.deadline=std::max(back.deadline,textDeadline(totalStrokes));return true;
            }
            action.deadline=textDeadline(totalStrokes);
        }
        if(IsScroll(action.kind)){
            // A notch of wheel or pan ticks takes ~0.3-1 s over BLE. A notch joins the last
            // queued action when it is the same scroll at the same point; otherwise at most two
            // scroll actions wait (any directions) and a notch beyond them is dropped and counted.
            action.notches=1;
            if(!actions_.empty()){
                auto& back=actions_.back();
                if(back.kind==action.kind && back.x==action.x && back.y==action.y && back.notches<MaxNotches(action.kind)){
                    ++back.notches;back.deadline+=NotchMs(action.kind);return true;
                }
            }
            if(queuedScrolls>=2){++droppedScrolls_;return true;}
            action.deadline+=ScrollMs(action);
        }
        if (action.kind == ControlKind::Point && !actions_.empty() && actions_.back().kind == ControlKind::Point)
            actions_.back() = action;
        else {
            if (actions_.size() >= 32) { Focus(false);failure_=Failure::QueueFull; return false; }
            actions_.push_back(std::move(action));
        }
        return true;
    }
    bool Valid(const ControlAction& action, uint64_t now) const {
        return Armed() && action.epoch == epoch_.load() && now <= action.deadline;
    }
    bool CancelIfCurrent(const ControlAction& failed) {
        if(failed.epoch!=epoch_.load())return false;
        Focus(false);return true;
    }
    std::optional<ControlAction> Pop(uint64_t now) {
        while (!actions_.empty()) {
            auto& front=actions_.front();
            if (!Valid(front,now)) {
                // Drop an expired hover move silently instead of killing control after a long paste.
                if (front.kind == ControlKind::Point && Armed() && front.epoch == epoch_.load()) {
                    actions_.pop_front();
                    continue;
                }
                Focus(false);failure_=Failure::Expired; return {};
            }
            // Copy everything but the text, which is copied only as far as this chunk goes.
            std::string whole;whole.swap(front.text);
            auto value = front;
            front.text.swap(whole);
            // What is sent next decides how long the sender stays busy with scrolling.
            scrollBusyUntil_ = IsScroll(value.kind) ? now + ScrollMs(value) : 0;
            if(value.kind==ControlKind::Text){
                // Short chunks retain the original job deadline and ordering. Each
                // chunk acquires a fresh backend action lease, never an input replay.
                // A chunk ends on a character boundary and holds at most kChunkStrokes
                // keystrokes, but always at least one character.
                size_t bytes=0,strokes=0,chars=0;
                while(bytes<front.text.size()){
                    size_t next=bytes;
                    const char32_t ch=keys::NextUtf8(front.text,next);
                    const size_t cost=std::max<size_t>(1,keys::StrokeCount(ch));
                    if(chars>0 && strokes+cost>kChunkStrokes)break;
                    bytes=next;strokes+=cost;++chars;
                }
                value.text.assign(front.text,0,bytes);value.strokes=strokes;textChars_-=std::min(textChars_,chars);
                front.strokes-=std::min(front.strokes,strokes);
                if(front.text.size()>bytes)EraseFrontWiped(front.text,bytes);
                else {WipeQueuedText(front.text);actions_.pop_front();}
            } else actions_.pop_front();
            return value;
        }
        return {};
    }
    size_t Size() const { return actions_.size(); }
    size_t LastDiscarded() const { return lastDiscarded_; }
    Failure LastFailure()const{return failure_;}
    // Scroll notches dropped because two scroll actions already waited, since the queue was made.
    size_t DroppedScrolls() const { return droppedScrolls_; }
private:
    std::atomic<uint64_t> epoch_{1};
    std::atomic<bool> armed_{false};
    std::deque<ControlAction> actions_;
    size_t textChars_=0;
    size_t lastDiscarded_=0;
    size_t droppedScrolls_=0;
    uint64_t scrollBusyUntil_=0; // the scroll action last popped is expected to be sent by then
    Failure failure_=Failure::None;
};

// Decode may notify the UI before the protocol thread reaches Await(). A newer
// decoded generation is safe to adopt; Await of that same generation cannot
// discard the only notification. The UI also checks FrameServer's current generation.
class ControlFrameGate {
public:
    bool Await(uint64_t generation){if(generation<=generation_)return false;generation_=generation;return true;}
    bool Accept(uint64_t generation){if(generation<generation_)return false;generation_=generation;return true;}
private:
    uint64_t generation_=0;
};

// What the sender last said about its mirror. A pause belongs to the session that sent it:
// a session that ends while paused never sends the resume, so the next session starts
// unpaused. On 2026-11-14 a phone locked and its mirror ended a minute later; the pause
// stayed, and the next mirror took no click or key until the receiver was restarted.
struct MirrorFlags {
    bool running=false, paused=false;
    // Both return true when the value changed, so the caller can drop pending input.
    bool SetRunning(bool value){const bool changed=running!=value;running=value;if(changed)paused=false;return changed;}
    bool SetPaused(bool value){const bool changed=paused!=value;paused=value;return changed;}
    bool Live() const {return running && !paused;}
};

// Why input from the person at the PC is not being sent, for the log. The queue only takes input
// while focus, a live mirror, a picture and a ready Bluetooth link all hold (NativeControl's
// RefreshFocus); this names the first one that does not, in the order a person would fix them.
// Stopped: every flag holds but the queue is off, because an earlier failure turned it off and the
// mirror has not been clicked since.
enum class IgnoredReason { NotFocused, NoMirror, MirrorPaused, WaitingForPicture, BluetoothNotReady, Stopped };
inline IgnoredReason WhyIgnored(bool focused, const MirrorFlags& mirror, bool picture, bool ready) {
    if (!focused) return IgnoredReason::NotFocused;
    if (!mirror.running) return IgnoredReason::NoMirror;
    if (mirror.paused) return IgnoredReason::MirrorPaused;
    if (!picture) return IgnoredReason::WaitingForPicture;
    if (!ready) return IgnoredReason::BluetoothNotReady;
    return IgnoredReason::Stopped;
}
inline const char* IgnoredText(IgnoredReason reason) {
    switch (reason) {
    case IgnoredReason::NotFocused: return "not focused";
    case IgnoredReason::NoMirror: return "no mirror";
    case IgnoredReason::MirrorPaused: return "mirror paused";
    case IgnoredReason::WaitingForPicture: return "waiting for picture";
    case IgnoredReason::BluetoothNotReady: return "Bluetooth not ready";
    case IgnoredReason::Stopped: return "control stopped by an earlier failure";
    }
    return "";
}
// Presses, right-clicks, keys, text, Home and scroll notches are worth a line when they are ignored.
// Mouse moves and releases are not: they follow every press, and hover alone would fill the log.
inline bool LogsIgnored(ControlKind kind) {
    return kind == ControlKind::Down || kind == ControlKind::Secondary || kind == ControlKind::Key ||
           kind == ControlKind::Text || kind == ControlKind::Home || IsScroll(kind);
}
// Decides which ignored inputs get their line. Every press, right-click and Home does. A key or text
// repeats at 30 a second while held, and a flick is many notches, so these log again for the same
// reason only after a second.
class IgnoredLog {
public:
    static constexpr uint64_t kRepeatMs = 1000;
    bool ShouldLog(ControlKind kind, IgnoredReason reason, uint64_t now) {
        if (!LogsIgnored(kind)) return false;
        if (kind == ControlKind::Key || kind == ControlKind::Text || IsScroll(kind)) {
            if (typed_ && reason == reason_ && now >= at_ && now - at_ < kRepeatMs) return false;
            typed_ = true; reason_ = reason; at_ = now;
        }
        return true;
    }
private:
    bool typed_ = false;
    IgnoredReason reason_ = IgnoredReason::NotFocused;
    uint64_t at_ = 0;
};

// The status bar's words for a Bluetooth action that stopped, from the backend's exception text.
// The raw text goes to the log; the person gets what happened and what to do. Texts the backend
// already wrote for the status line (a full sentence ending in a stop) pass through, and any other
// text gets the general sentence. A press is never retried, so no message says it was.
inline std::string PlainInputFailure(std::string_view raw) {
    if (raw == "Bind the intended phone first")
        return "That input was not sent: no connected iPhone is selected. Choose yours from the phone button.";
    if (raw == "Enable one action while watching the bound phone")
        return "That input was not sent: control had already stopped. Click the mirror to take control again.";
    if (raw == "Bound client lost report subscriptions; observe and bind again")
        return "The iPhone's Bluetooth dropped, so the last input may not have arrived. Click the mirror once it is back.";
    if (raw == "Notification timeout; outcome unknown, do not replay" || raw == "Notification failed; outcome unknown, do not replay")
        return "The iPhone did not confirm the last input, so it may not have arrived. Check the phone, then click the mirror.";
    if (raw == "Complete Windows/iPhone pairing first")
        return "Finish pairing this PC in Settings > Bluetooth on your iPhone, then choose the phone again.";
    if (raw == "Cannot inspect subscribed peer" || raw == "Select one unambiguous keyboard/mouse subscriber by fingerprint")
        return "That iPhone is no longer connected over Bluetooth. Choose your phone again once it reconnects.";
    if (!raw.empty() && raw.back() == '.') return std::string(raw);
    return "Bluetooth control stopped because of a problem. Details are in the log. Click the mirror to try again.";
}

// Text from the clipboard or the keyboard, as the phone can type it: line endings become
// newlines, a no-break space becomes a space, and every other character must be one the
// iPhone's U.S. hardware keyboard layout types (keys::CharStrokes). Otherwise `refused` is
// the first character that cannot be typed, or `tooLong` says the text has more than `limit`
// characters, and `text` is empty.
struct PhoneText {
    std::string text;      // UTF-8
    char32_t refused = 0;
    bool tooLong = false;
    bool Ok() const { return refused == 0 && !tooLong; }
};
inline PhoneText TypableText(std::wstring_view input, size_t limit = kTextLimit){
    PhoneText result;
    size_t count=0;
    std::vector<keys::Stroke> strokes;
    for(size_t i=0;i<input.size();++i){
        char32_t c=input[i];
        if(c>=0xD800 && c<0xDC00 && i+1<input.size() && input[i+1]>=0xDC00 && input[i+1]<0xE000){
            c=0x10000+((c-0xD800)<<10)+(input[i+1]-0xDC00);++i;
        }
        if(c==0x0D){if(i+1<input.size() && input[i+1]==0x0A)++i;c=0x0A;}
        if(c==0xA0)c=0x20;
        strokes.clear();
        if(!keys::CharStrokes(c,strokes)){result.text.clear();result.refused=c;return result;}
        if(++count>limit){result.text.clear();result.tooLong=true;return result;}
        keys::AppendUtf8(result.text,c);
    }
    return result;
}

// Aspect-fit geometry matches VideoPipeline's centered viewport. A pixel is part of the
// picture when its centre is inside it, which is how Direct3D draws it. Within `bezel`
// pixels of the picture a point snaps to the nearest edge, like starting a gesture on
// the phone's bezel; further out in the bars it is not a target.
inline std::optional<std::pair<int,int>> MirrorPoint(int x, int y, int viewWidth, int viewHeight, int imageWidth, int imageHeight, int bezel = 0) {
    if (viewWidth <= 1 || viewHeight <= 1 || imageWidth <= 1 || imageHeight <= 1) return {};
    const double scale = std::min(double(viewWidth)/imageWidth,double(viewHeight)/imageHeight);
    const double width = imageWidth*scale, height = imageHeight*scale;
    const double left = (viewWidth-width)/2, top = (viewHeight-height)/2;
    const double cx = x+.5, cy = y+.5;
    if (cx < left-bezel || cy < top-bezel || cx >= left+width+bezel || cy >= top+height+bezel) return {};
    const auto normalize = [](double coordinate, double extent) {
        return std::clamp(int(coordinate * 32767 / std::max(1.0,extent-1) + .5),0,32767);
    };
    return std::make_pair(normalize(x-left,width),normalize(y-top,height));
}

// Fit the video plus toolbar within the monitor. A portrait picture may retain
// side bars when the toolbar minimum is wider than the available image height.
inline std::optional<std::pair<int,int>> FitMirrorClient(int currentWidth,int currentHeight,int imageWidth,int imageHeight,
    int maximumWidth,int maximumHeight,int minimumWidth,int toolbarHeight){
    if(imageWidth<=0 || imageHeight<=0 || maximumWidth<=0 || maximumHeight<=toolbarHeight)return {};
    const double aspect=double(imageWidth)/imageHeight;
    const double area=double(std::max(1,currentWidth))*std::max(1,currentHeight-toolbarHeight);
    double width=std::sqrt(area*aspect),height=width/aspect;
    const double scale=std::min({1.0,double(maximumWidth)/width,double(maximumHeight-toolbarHeight)/height});
    width*=scale;height*=scale;
    const int fitWidth=std::clamp(std::max(minimumWidth,int(std::ceil(width))),1,maximumWidth);
    const int fitHeight=std::clamp(int(std::ceil(height))+toolbarHeight,toolbarHeight+1,maximumHeight);
    return std::make_pair(fitWidth,fitHeight);
}
