#include "native_control.h"
#include "native_hid_backend.h"
#include "ancs_client.h"
#include "notification_store.h"
#include "backend_status.h"
#include "phone_pairs.h"
#include "subscriber_selection.h"
#include "log.h"
#include <windows.h>
#include <winrt/base.h>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <chrono>
#include <sstream>
#include <iomanip>
#include <atomic>

namespace {
// Home. Command+H goes Home as soon as the phone is paired; Button 2 goes Home only after
// the user maps it in AssistiveTouch. If the device test shows Command+H does not go Home,
// return to Button 2 here: hid.HomeButton(); and the log line says so.
void SendHome(NativeHidBackend& hid) {
    hid.PressKey(keys::kH, keys::kCommand, false);
    LOGI("[CONTROL] Home submitted as Command+H");
}
}

struct NativeControl::Impl {
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    std::shared_ptr<NativeHidBackend> backend;
    ControlQueue queue;
    NativeControlState state;
    bool quitting=false, pair=false, disconnect=false, stop=false;
    bool focused=false, picture=false;
    MirrorFlags mirror;  // what the sender last said: mirroring, and paused or not
    bool live=false; // the chosen phone was on screen, unpaused, at the last inspection
    int width=0,height=0;
    ControlFrameGate frameGate;
    std::string bind;
    PhoneLink link;      // which phone the mirror on screen belongs to
    bool reopen=false;   // a remembered phone started mirroring: publish so its Bluetooth can connect
    bool refresh=false;  // the sender changed: inspect now, not at the next quarter second
    bool selectRefused=false; // worker only: the last attempt to select the saved phone failed; logged once
    bool held=false;
    int pointerX=0,pointerY=0;
    uint64_t pressedAt=0, holdLimit=0;
    uint64_t inspectAt=0;
    uint64_t pairBannerUntil=0;
    uint64_t lostBannerUntil=0;
    std::string loggedStatus; // last backend status written to the log while pairing
    std::atomic<bool> processing{false};
    // Set while HID reports may be going out: an action, a release, or a press still held. The
    // notification reader starts no Bluetooth request while it is set. Worker writes; lock-free.
    // Shared with the reader, which can outlive this object while it finishes its teardown.
    std::shared_ptr<std::atomic<bool>> sendingFlag=std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool>& sending=*sendingFlag;
    // iPhone notifications: what the UI asked for (mutex), and the reader (worker only), which
    // exists only while a store is set.
    std::shared_ptr<NotificationStore> notifyStore;
    AncsClient::LogFn notifyLog;
    bool notifyChanged=false;
    std::unique_ptr<AncsClient> ancs;
    // Readers asked to stop that may still be finishing (worker only; Shutdown after the join).
    std::vector<std::unique_ptr<AncsClient>> retiredReaders;
    // Every reader logs through this gate. Shutdown closes it, so a reader still finishing after
    // PhonePort has shut its log down writes nothing.
    struct NotifyLogGate { std::mutex m; bool open=true; };
    std::shared_ptr<NotifyLogGate> notifyGate=std::make_shared<NotifyLogGate>();
    IgnoredLog ignoredLog;    // which ignored inputs get a log line

    // Input that PhonePort ignores or throws away is logged, so a press that did nothing can be traced.
    void NoteIgnored(ControlKind kind) { // mutex held
        const auto reason=WhyIgnored(focused,mirror,picture,state.ready);
        if(ignoredLog.ShouldLog(kind,reason,GetTickCount64()))LOGI("[INPUT] ignored: %s",IgnoredText(reason));
    }
    // A scroll notch the full queue dropped: one line a second at most, with the count since the last line.
    size_t scrollDrops=0; uint64_t scrollDropLoggedAt=0;
    void NoteDroppedScroll() { // mutex held
        ++scrollDrops;
        const uint64_t now=GetTickCount64();
        if(scrollDropLoggedAt && now-scrollDropLoggedAt<1000)return;
        LOGI("[INPUT] %zu scroll notch(es) dropped: two scroll actions were already waiting",scrollDrops);
        scrollDrops=0;scrollDropLoggedAt=now;
    }
    void LogDiscarded(size_t count = 0) { // mutex held
        const size_t dropped = count ? count : queue.Size();
        if(dropped)LOGI("[INPUT] discarded %zu queued",dropped);
    }
    void RefreshFocus() { // mutex held
        const bool usable = focused && mirror.Live() && picture && state.ready;
        // Taking control again clears an earlier complaint ("Paste rejected...") from the status line.
        if (usable && !queue.Armed()) state.message="Click the mirrored phone to control it; click elsewhere to return";
        if (usable != queue.Armed()) {
            if (!usable) LogDiscarded();
            queue.Focus(usable);
            if (!usable) stop=true;
        }
        state.focused = usable;
    }
    void Cancel() {
        auto current = std::atomic_load(&backend);
        if (current) current->CancelInput();
        wake.notify_one();
    }
    void DropInput(size_t preDiscarded = 0) { // mutex held
        LogDiscarded(preDiscarded);
        queue.Focus(false); state.focused=false; stop=true;
    }
    // Worker only. Asks the reader to stop without waiting for it (it finishes its teardown on its
    // own thread; ReapReaders and Shutdown join it), and starts a new one for `store`, or none
    // for nullptr. Queued input never waits on a reader.
    void ApplyNotifications(std::shared_ptr<NotificationStore> store, AncsClient::LogFn log) {
        if (ancs) { ancs->Stop(); retiredReaders.push_back(std::move(ancs)); }
        if (!store) return;
        try {
            auto gate=notifyGate;
            AncsClient::LogFn gated=[gate,sink=std::move(log)](const char* level,const std::string& line){
                std::lock_guard<std::mutex> lock(gate->m);
                if(gate->open && sink)sink(level,line);
            };
            ancs=std::make_unique<AncsClient>(store,std::move(gated));
            ancs->SetInputBusy(sendingFlag);
            inspectAt=0; // give it the selected phone at the next pass
        } catch (const std::exception& error) {
            LOGE("[NOTIFY] the notification reader could not start (%s); state error",error.what());
            store->SetState(NotifyState::Error);
        }
    }
    // Worker only. Joins the readers that have ended; one still finishing is left alone (no wait).
    void ReapReaders() {
        for(auto it=retiredReaders.begin();it!=retiredReaders.end();){
            if((*it)->Finished())it=retiredReaders.erase(it); else ++it;
        }
    }
    void Close() { // worker only
        if (ancs) ancs->SetTarget(std::wstring(),std::string());
        sending=true;
        auto current = std::atomic_exchange(&backend,std::shared_ptr<NativeHidBackend>{});
        if (current) current->Shutdown(); // releases precede withdrawal
        held=false;
        loggedStatus.clear();
        std::lock_guard<std::mutex> lock(mutex);
        DropInput(); state.ready=false; state.published=false; state.waiting=false; state.bound.clear(); state.peers.clear();
    }
    void FailedAction(const std::optional<ControlAction>& action,const std::string& message) {
        {std::lock_guard<std::mutex> lock(mutex);
          if(!action || queue.CancelIfCurrent(*action)){
              if(!action)queue.Focus(false);
              state.focused=false;stop=true;focused=false;state.message=message;
          } else LOGI("[CONTROL] Older action canceled; preserving newer focused input");}
        // A newer epoch may be queued, but its action has not run yet. Release
        // only the old held state before the worker starts that new action.
        auto current=std::atomic_load(&backend);if(current){sending=true;current->Stop();}held=false;
    }
    void Loop() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error& error) {
            LOGE("[CONTROL] COM could not start on control thread (hr=0x%08x)", static_cast<uint32_t>(error.code()));
            return;
        }
        for (;;) {
            bool doPair,doDisconnect,doStop,quit,doReopen,doRefresh,doNotify;
            std::string doBind;
            std::optional<ControlAction> action;
            // A popped text chunk can be notification text: zero it when this pass ends, however it ends.
            struct TextWipe { std::optional<ControlAction>& a; ~TextWipe(){if(a)WipeQueuedText(a->text);} } textWipe{action};
            std::shared_ptr<NotificationStore> notifyWanted;
            AncsClient::LogFn notifyLogWanted;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if(queue.Size()==0)wake.wait_for(lock,std::chrono::milliseconds(30));
                quit=quitting; doPair=pair; pair=false; doDisconnect=disconnect; disconnect=false;
                doReopen=reopen; reopen=false; doRefresh=refresh; refresh=false;
                doStop=stop; stop=false; doBind.swap(bind);
                doNotify=notifyChanged; notifyChanged=false;
                if(doNotify){notifyWanted=notifyStore;notifyLogWanted=notifyLog;}
            }
            // After each pass, the reader may send again unless a press is still held.
            struct ActionDone { std::atomic<bool>& flag; std::atomic<bool>& sending; const bool& held;
                ~ActionDone(){flag=false;sending=held;} } actionDone{processing,sending,held};
            try {
                ReapReaders();
                if (quit) { Close(); ApplyNotifications(nullptr,{}); break; } // Close releases held keys first
                {
                    // Held keys are released first in each pass, before the reader is changed.
                    auto holder=std::atomic_load(&backend);
                    if (holder && (doStop || (held && (!queue.Armed() || GetTickCount64()>=holdLimit)))) {
                        sending=true; holder->Stop(); held=false;
                    }
                }
                if (doNotify) ApplyNotifications(std::move(notifyWanted),std::move(notifyLogWanted));
                if (doDisconnect) {
                    Close();
                    {std::lock_guard<std::mutex> lock(mutex); state.message="Bluetooth control disconnected"; pairBannerUntil=0; lostBannerUntil=0;}
                    // A Pair, Start or choice that arrived with the Disconnect still runs, on a fresh backend.
                    if (!doPair && !doReopen && doBind.empty()) continue;
                }
                auto current=std::atomic_load(&backend);
                // doReopen: a remembered phone began to mirror. Its Bluetooth can only reach a
                // published service, and the window from the last Pair click may have closed.
                if (doPair || doReopen) {
                    if (!current) {
                        current=std::make_shared<NativeHidBackend>(); current->Initialize(true);
                        current->SetTrace([](const std::string& line){LOGI("[BLE] %s",line.c_str());});
                        std::atomic_store(&backend,current);
                    }
                    const bool open=current->Inspect().published;
                    current->OpenDiscovery(120);
                    if (!open) LOGI("[CONTROL] Native Bluetooth publication opened for 120 seconds");
                    else LOGI("[CONTROL] Native Bluetooth publication already open; extended to 120 seconds from now");
                    if (doPair) {
                        std::lock_guard<std::mutex> lock(mutex);
                        state.message="Pairing is open for two minutes: on the iPhone, open Settings > Bluetooth and tap this PC";
                        pairBannerUntil=GetTickCount64()+6000;
                    }
                }
                if (!current) continue;
                if (!doBind.empty()) {
                    current->Bind(doBind); current->KeepPublishedWhileBound(true);
                    std::lock_guard<std::mutex> lock(mutex);
                    link.OnChoose(doBind);
                    LOGI("[CONTROL] Selected phone %s; persistent publication; %s",doBind.c_str(),
                         link.wantedSender.empty()?"its mirror is not known yet":("remembered for mirror "+link.wantedSender).c_str());
                    state.pairs=link.pairs.Serialize();
                    state.bound=doBind; pairBannerUntil=0; lostBannerUntil=0;
                    state.message="Click the mirrored phone to control it; click elsewhere to return";
                }
                current->Poll();
                if (current->PublicationStopFailed()) {
                    // Throwing here repeated every 30 ms and never ended the backend.
                    LOGW("[CONTROL] Bluetooth publication could not stop; disconnecting");
                    Close(); std::lock_guard<std::mutex> lock(mutex);
                    state.message="Bluetooth publication could not stop; disconnected"; continue;
                }
                if (GetTickCount64() >= inspectAt || !doBind.empty() || doPair || doReopen || doRefresh) {
                    inspectAt=GetTickCount64()+250;
                    // While control is not ready, log every change in the backend's Bluetooth state
                    // at the 250 ms inspect cadence instead of 33 Hz.
                    bool readyNow; {std::lock_guard<std::mutex> lock(mutex); readyNow=state.ready;}
                    if (!readyNow) {
                        auto status = StableBackendStatus(current->Status());
                        if (status != loggedStatus) { loggedStatus = status; LOGI("[CONTROL] backend %s", status.c_str()); }
                    }
                    auto view=current->Inspect();
                    std::string remembered;
                    bool release;
                    {std::lock_guard<std::mutex> lock(mutex);remembered=link.wanted;release=link.MustRelease(view.bound);}
                    if(release) {
                        // The mirror now comes from another iPhone. Let go of this one without closing
                        // Bluetooth: it stays connected, so switching back needs no pairing.
                        const std::string left=view.bound;
                        sending=true; current->Unbind(); held=false; view=current->Inspect();
                        LOGI("[CONTROL] Released phone %s; the mirror comes from another iPhone",left.c_str());
                        std::lock_guard<std::mutex> lock(mutex);
                        state.bound.clear();state.ready=false;
                    }
                    const auto savedPeer=UniqueSubscriber(view.peers,[&](const auto& peer){return peer.absolute && peer.fingerprint==remembered;});
                    if(view.bound.empty() && !remembered.empty() && savedPeer!=view.peers.end()) {
                        try {
                            current->Bind(remembered); current->KeepPublishedWhileBound(true); view=current->Inspect();
                            LOGI("[CONTROL] Reconnected saved phone %s",remembered.c_str());
                            selectRefused=false;
                            std::lock_guard<std::mutex> lock(mutex);
                            state.bound=remembered; pairBannerUntil=0; lostBannerUntil=0;
                            state.message="Click the mirrored phone to control it; click elsewhere to return";
                        } catch (const winrt::hresult_error& error) {
                            // Windows can refuse for a moment while it restores the phone's link (seen as
                            // 0x80070057 a third of a second after a drop). The next inspection tries again.
                            if(!selectRefused)LOGW("[CONTROL] Saved phone %s cannot be selected yet (hr=0x%08x); trying again",
                                remembered.c_str(),static_cast<uint32_t>(error.code()));
                            selectRefused=true;
                        } catch (const std::exception& error) {
                            if(!selectRefused)LOGW("[CONTROL] Saved phone %s cannot be selected yet (%s); trying again",
                                remembered.c_str(),error.what());
                            selectRefused=true;
                        }
                    }
                    bool lost=false;
                    bool linkUp=false;      // the selected phone's input link is subscribed (for the reader)
                    std::string selectedNow;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        const size_t prevPeerCount = state.peers.size();
                        state.peers.clear();
                        bool candidate=false; // a listed phone that could be the one on screen
                        for (auto& peer:view.peers) if (peer.absolute) {
                            const bool elsewhere=link.Elsewhere(peer.fingerprint);
                            candidate=candidate || !elsewhere;
                            state.peers.push_back({peer.fingerprint,peer.name,elsewhere});
                        }
                        if (state.peers.size() > prevPeerCount) pairBannerUntil = 0;
                        state.published=view.published;
                        const auto selected=UniqueSubscriber(state.peers,[&](const auto& peer){return peer.token==state.bound;});
                        const bool subscribed=!state.bound.empty() && view.bound==state.bound && selected!=state.peers.end();
                        linkUp=subscribed; selectedNow=state.bound;
                        const bool ready=subscribed && link.Matches(state.bound);
                        if(ready!=state.ready)LOGI("[CONTROL] Ready=%d; matching Bluetooth and AirPlay identities",ready?1:0);
                        state.ready=ready;
                        state.sender=state.ready?link.wantedSender:"";
                        lost=!state.bound.empty()&&!subscribed;
                        state.waiting=!lost && state.bound.empty() && !link.wanted.empty() && view.published;
                        // "Live": the chosen phone is the one on screen right now. The status line follows
                        // that rather than the identity match alone, which outlives a mirror that stopped.
                        const bool nowLive=state.ready && mirror.Live() && picture;
                        const bool becameLive=nowLive && !live;
                        live=nowLive;
                        const uint64_t nowTick = GetTickCount64();
                        const bool keepPairBanner = nowTick < pairBannerUntil;
                        const bool keepLostBanner = nowTick < lostBannerUntil && state.waiting;
                        if (lost) {
                            state.message="Phone disconnected. Waiting for the saved phone.";
                            lostBannerUntil = nowTick + 4000;
                        }
                        else if(becameLive) { pairBannerUntil=0; lostBannerUntil=0; state.message="Click the mirrored phone to control it; click elsewhere to return"; }
                        else if(keepPairBanner) {}
                        else if(keepLostBanner) {}
                        else if(subscribed && state.ready && mirror.running && mirror.paused)state.message="Mirroring is paused. Unlock the iPhone to continue.";
                        else if(subscribed && state.ready && mirror.running && !mirror.paused && !picture)state.message="Mirroring resumed; waiting for picture.";
                        else if(subscribed && !nowLive)state.message="Bluetooth connected; mirror the selected iPhone";
                        // The phone on screen is a remembered one whose Bluetooth has not arrived. Do not
                        // ask for a choice: the phones listed meanwhile are other phones.
                        else if(state.waiting)state.message=std::string("Waiting for ")+(link.session?"this":"the saved")+
                            " iPhone's Bluetooth. If it does not connect, open Settings > Bluetooth on the iPhone and tap this PC.";
                        // A phone has paired and nothing is chosen yet: say what the next click is.
                        else if(state.bound.empty() && !state.peers.empty())state.message=
                            !link.session ? "iPhone paired. Click the phone button and choose it to connect."
                            : candidate ? "Click the phone button and choose the iPhone you are mirroring."
                            : "This iPhone has no Bluetooth link yet. Click the phone button, then Pair Bluetooth.";
                        else if (!view.published) state.message="Pairing closed after two minutes. Click the phone button to open it again.";
                        RefreshFocus();
                    }
                    if (lost) {
                        // The selected phone's Bluetooth dropped. The service stays up: the phone comes
                        // back to it by itself, and the other phones never notice. Closing and reopening
                        // the service here made every phone reconnect, and on 2026-11-11 that reconnection
                        // dropped the link again, five times in a row.
                        LOGI("[CONTROL] The selected phone's Bluetooth dropped; keeping the service open for its return");
                        // Pending input is dropped, but the phone window keeps the keyboard: when the same
                        // phone is selected again a moment later, control resumes without another click.
                        {std::lock_guard<std::mutex> lock(mutex); DropInput(); state.bound.clear(); state.ready=false;}
                        if (ancs) ancs->SetTarget(std::wstring(),std::string());
                        sending=true; current->Unbind(); held=false;
                        current->OpenDiscovery(120); // while no phone is connected, wait two minutes, as after Pair
                        inspectAt=0;
                        continue;
                    }
                    // The notification reader follows the selected phone while its input link is up
                    // ("subscribed", not "ready": a mirror that stops must not end it). An unchanged
                    // phone is ignored by SetTarget; another phone or none ends the session and
                    // wipes the store. SelectedPhone makes no Bluetooth call.
                    if (ancs) {
                        const NativeHidSelected selected=current->SelectedPhone();
                        const bool want=linkUp && selected.connected && selected.fingerprint==selectedNow;
                        ancs->SetTarget(want?selected.deviceId:std::wstring(),want?selected.fingerprint:std::string());
                    }
                }
                // Pop the next queued action AFTER Poll/Inspect so a slow BLE inspection never
                // expires an already-popped action out of order.
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    action = queue.Pop(GetTickCount64());
                    processing = action.has_value();
                    if (action) sending = true;
                    if (queue.LastFailure() == ControlQueue::Failure::Expired) {
                        LOGW("[INPUT] a queued action expired before it was sent; remaining input was discarded");
                        DropInput(queue.LastDiscarded());
                        focused = false;
                        state.message = "Input stopped: queued action expired. Remaining input was discarded.";
                        doStop = true;
                    }
                }
                if (doStop) {
                    sending = true; current->Stop(); held = false;
                }
                if (action) {
                    const uint64_t now = GetTickCount64();
                    if (!queue.Valid(*action, now)) {
                        if (now > action->deadline) {
                            LOGW("[INPUT] action expired before dispatch; remaining input was discarded");
                            FailedAction(action, "Input stopped: queued action expired. Remaining input was discarded.");
                        }
                        continue;
                    }
                    const ControlAction& command=*action;
                    // The guard needs only the epoch and deadline: no copy of the text is kept.
                    ControlAction guard{command.kind};guard.epoch=command.epoch;guard.deadline=command.deadline;
                    current->SetActionGuard([this,guard]{return queue.Valid(guard,GetTickCount64());});
                    if(held && (command.kind==ControlKind::Text || command.kind==ControlKind::Key || command.kind==ControlKind::Home || command.kind==ControlKind::Secondary || IsScroll(command.kind))) {current->Stop();held=false;}
                    current->EnableOneAction();
                    switch (command.kind) {
                    case ControlKind::Point:
                        pointerX=command.x;pointerY=command.y;
                        current->Pointer(pointerX,pointerY,held,false);
                        break;
                    case ControlKind::Click:
                        current->TapAbsolute(command.x,command.y); held=false; break;
                    case ControlKind::Down:
                        LOGI("[CONTROL] Pointer down at %d,%d",command.x,command.y);
                        pointerX=command.x;pointerY=command.y;
                        current->Pointer(pointerX,pointerY,true,true); held=true;
                        pressedAt=GetTickCount64();holdLimit=pressedAt+10000; break;
                    case ControlKind::Up:
                        {const auto upNow=GetTickCount64();if(held && upNow<pressedAt+80)std::this_thread::sleep_for(std::chrono::milliseconds(pressedAt+80-upNow));}
                        if(command.x>=0 && command.y>=0){pointerX=command.x;pointerY=command.y;}
                        current->Pointer(pointerX,pointerY,false,false);held=false;LOGI("[CONTROL] Pointer released"); break;
                    case ControlKind::ScrollUp: case ControlKind::ScrollDown:
                    case ControlKind::ScrollLeft: case ControlKind::ScrollRight: {
                        // Wheel and pan ticks at the pointer: no press, so the screen edges are safe.
                        // Joined notches go one by one, each its own hover and ticks, as single notches do.
                        const auto ticks=TicksFor(command.kind);
                        for(int i=0;i<command.notches;++i){
                            if(i>0){
                                if(!queue.Valid(guard,GetTickCount64())){
                                    LOGI("[CONTROL] scroll stopped after %d of %d notches: control left the picture or the action expired",i,command.notches);
                                    break;
                                }
                                current->EnableOneAction();
                            }
                            current->Wheel(command.x,command.y,ticks.wheel,ticks.pan,ticks.count);
                        }
                        break;
                    }
                    case ControlKind::Text: current->Type(command.text,false); break;
                    case ControlKind::Key: current->PressKey(command.key,command.modifiers,false); break;
                    case ControlKind::Home: SendHome(*current); break;
                    case ControlKind::Secondary: current->HomeButton(command.x,command.y);LOGI("[CONTROL] Right-click button2 pulse submitted");break;
                    }
                }
            } catch (const winrt::hresult_error& error) {
                const auto code=static_cast<uint32_t>(error.code());
                LOGW("[CONTROL] Bluetooth failure hr=0x%08x; input stopped",code);
                // Opening the service fails like this when the radio is off; say so instead of blaming an action.
                FailedAction(action,(doPair || doReopen) && !action
                    ? "Bluetooth could not start. Check that Bluetooth is on in Windows, then click Pair Bluetooth."
                    : "Bluetooth action failed. Click the mirror to retry; actions are never replayed.");
            } catch (const std::exception& error) {
                // The raw text stays in the log; the status bar gets a sentence about what to do.
                LOGW("[CONTROL] %s",error.what());
                FailedAction(action,PlainInputFailure(error.what()));
            }
        }
        winrt::uninit_apartment();
    }
};
NativeControl::NativeControl():impl_(std::make_unique<Impl>()){}
NativeControl::~NativeControl(){Shutdown();}
void NativeControl::Start(const std::string& pairs,std::string rememberedPhone,std::string rememberedSender,bool bootstrap){
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->link.Start(pairs,rememberedPhone,rememberedSender,bootstrap);
      impl_->state.pairs=impl_->link.pairs.Serialize();impl_->pair=!impl_->link.wanted.empty();}
    if(!impl_->worker.joinable())impl_->worker=std::thread([this]{impl_->Loop();});
    else impl_->wake.notify_one();
}
void NativeControl::Shutdown(){
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->quitting=true;impl_->DropInput();}
    impl_->Cancel();if(impl_->worker.joinable())impl_->worker.join();
    // The control thread has ended. A notification reader it let go of may still be writing CCCD
    // None to the phone (two writes of at most 1 s each): wait for it here, at most 3 s in all,
    // then close the log gate so a reader still running writes nothing after the log has ended.
    const uint64_t end=GetTickCount64()+3000;
    for(auto& reader:impl_->retiredReaders){
        const uint64_t now=GetTickCount64();
        reader->Join(now<end?static_cast<unsigned>(end-now):0u);
    }
    impl_->retiredReaders.clear(); // one still running is left to finish on its own and says so
    {std::lock_guard<std::mutex> lock(impl_->notifyGate->m);impl_->notifyGate->open=false;}
}
void NativeControl::Pair(){
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->DropInput();impl_->focused=false;impl_->pair=true;impl_->link.OnPair();}
    impl_->Cancel();
}
void NativeControl::Bind(std::string token){
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->DropInput();impl_->focused=false;impl_->bind=std::move(token);}
    impl_->Cancel();
}
void NativeControl::Disconnect(){
    // Requests made before the Disconnect go with it: a Pair still pending, or a reopen set
    // by a mirror request just before the license locked, must not publish again afterwards.
    // Only what arrives after this call (Start, Pair, a choice) runs.
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->DropInput();impl_->focused=false;
      impl_->pair=false;impl_->reopen=false;impl_->bind.clear();
      impl_->disconnect=true;impl_->link.OnDisconnect();}
    impl_->Cancel();
}
void NativeControl::Focus(bool value){
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->focused=value;impl_->RefreshFocus();}
    if(!value)impl_->Cancel();else impl_->wake.notify_one();
}
void NativeControl::Mirror(bool value){
    // A session that starts or ends also clears a pause left by the session before it.
    bool changed=false;
    {std::lock_guard<std::mutex> lock(impl_->mutex);
      changed=impl_->mirror.SetRunning(value);
      if(changed){impl_->DropInput();impl_->focused=false;}
      if(!value)impl_->link.OnMirrorEnded();
      impl_->RefreshFocus();}
    if(changed || !value)impl_->Cancel();
}
void NativeControl::Pause(bool value){
    bool changed=false;
    {std::lock_guard<std::mutex> lock(impl_->mutex);
      changed=impl_->mirror.SetPaused(value);
      if(changed){impl_->DropInput();impl_->focused=false;}
      impl_->RefreshFocus();}
    if(changed)impl_->Cancel();
}
void NativeControl::Picture(bool present,int width,int height,uint64_t generation){
    bool changed;
    {std::lock_guard<std::mutex> lock(impl_->mutex);if(present && !impl_->frameGate.Accept(generation))return;
      changed=present!=impl_->picture||width!=impl_->width||height!=impl_->height;
      if(changed)impl_->DropInput();impl_->picture=present;impl_->width=width;impl_->height=height;impl_->RefreshFocus();}
    if(changed)impl_->Cancel();
}
void NativeControl::AwaitPicture(uint64_t generation){
    {std::lock_guard<std::mutex> lock(impl_->mutex);if(!impl_->frameGate.Await(generation))return;
      impl_->picture=false;impl_->DropInput();impl_->RefreshFocus();}
    impl_->Cancel();
}
// Geometry and picture changes drop pending input (its coordinates are stale) but keep
// control on while the phone window still has focus; input waits for a valid picture.
// Failures and queue expiry still clear focus, so they need a fresh click.
void NativeControl::Invalidate(){
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->DropInput();impl_->RefreshFocus();}
    impl_->Cancel();
}
void NativeControl::Submit(ControlKind kind,int x,int y,unsigned char key,unsigned char modifiers){
    bool failed;
    {std::lock_guard<std::mutex> lock(impl_->mutex);if(!impl_->queue.Armed()){impl_->NoteIgnored(kind);return;}
      const size_t droppedBefore=impl_->queue.DroppedScrolls();
      failed=!impl_->queue.Push({kind,x,y,key,modifiers},GetTickCount64());
      if(!failed && impl_->queue.DroppedScrolls()!=droppedBefore)impl_->NoteDroppedScroll();
      if(failed){
        impl_->DropInput(impl_->queue.LastDiscarded());impl_->focused=false;
        impl_->state.message="Input stopped: queue capacity exceeded. Remaining input was discarded.";
        LOGW("[INPUT] input queue full: input stopped and the remaining input was discarded");
      }}
    if(failed)impl_->Cancel();
    impl_->wake.notify_one();
}
void NativeControl::SubmitText(std::string text){
    if(text.empty())return;
    bool failed;
    {std::lock_guard<std::mutex> lock(impl_->mutex);if(!impl_->queue.Armed()){impl_->NoteIgnored(ControlKind::Text);return;}
      ControlAction action{ControlKind::Text};action.text=std::move(text);
      failed=!impl_->queue.Push(std::move(action),GetTickCount64());
      if(failed){
        const bool textLimit = impl_->queue.LastFailure() == ControlQueue::Failure::TextLimit;
        impl_->DropInput(impl_->queue.LastDiscarded());impl_->focused=false;
        impl_->state.message = textLimit
            ? "Input stopped: more than 4,096 characters were waiting to be typed. The rest was discarded."
            : "Input stopped: queue capacity exceeded. Remaining input was discarded.";
        LOGW("[INPUT] input stopped: %s; the rest was discarded",
             textLimit ? "more than 4096 characters were waiting to be typed" : "input queue full");
      }}
    if(failed)impl_->Cancel();impl_->wake.notify_one();
}
void NativeControl::NoteIgnored(ControlKind kind){
    std::lock_guard<std::mutex> lock(impl_->mutex);impl_->NoteIgnored(kind);
}
void NativeControl::RejectInput(const std::string& message){
    {std::lock_guard<std::mutex> lock(impl_->mutex);impl_->DropInput();impl_->focused=false;impl_->state.message=message;}
    impl_->Cancel();
}
void NativeControl::NotifyInputError(const std::string& message){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->state.message = message;
}
void NativeControl::Sender(const std::string& identity){
    uint64_t hash=14695981039346656037ull;for(unsigned char c:identity){hash^=c;hash*=1099511628211ull;}
    std::ostringstream out;out<<std::hex<<std::setfill('0')<<std::setw(16)<<hash;
    const std::string token=identity.empty()?"":out.str();
    std::string wanted;
    bool changed,known;
    {std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->DropInput();impl_->focused=false;
      changed=token!=impl_->link.sender;
      // A different iPhone no longer closes Bluetooth. The worker lets go of the phone that was
      // selected and selects this sender's phone, which normally is still connected.
      if(impl_->link.OnSender(token))impl_->reopen=true;
      wanted=impl_->link.wanted;known=!wanted.empty();
      if(!impl_->link.Matches(impl_->state.bound))impl_->state.ready=false; // no input until the worker has switched
      impl_->state.pairs=impl_->link.pairs.Serialize();
      impl_->refresh=true;}
    if(changed)LOGI("[CONTROL] Mirror sender %s; %s",token.empty()?"unknown":token.c_str(),
        known?("its phone is "+wanted).c_str():"no phone is remembered for it");
    impl_->Cancel();
}
void NativeControl::ShowNotifications(std::shared_ptr<NotificationStore> store,
                                      std::function<void(const char*,const std::string&)> log){
    {std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->notifyStore=std::move(store);impl_->notifyLog=std::move(log);impl_->notifyChanged=true;}
    impl_->wake.notify_one();
}
NativeControlState NativeControl::State()const{
    std::lock_guard<std::mutex>lock(impl_->mutex);
    auto result=impl_->state;result.busy=impl_->processing || impl_->queue.Size()!=0;return result;
}
