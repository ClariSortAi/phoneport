#include "control_queue.h"
#include "backend_status.h"
#include "guide_steps.h"
#include "absolute_buttons.h"
#include "subscriber_selection.h"
#include "peer_state.h"
#include "phone_pairs.h"
#include "pc_keys.h"
#include "key_strokes.h"
#include <iostream>
#include <set>
#include <stdexcept>
#include <vector>
int main(){
    unsigned checks=0;
    const auto check=[&](bool ok){++checks;if(!ok)throw std::runtime_error("control policy check failed");};
    {
        GuideProgress steps;
        GuideState phone;
        check(steps.Current(phone)==GuidePage::Network);
        phone.addresses=L"connected";
        phone.networkBlocking=true;
        check(steps.Current(phone)==GuidePage::Network);
        phone.networkBlocking=false;
        check(steps.Current(phone)==GuidePage::Wifi);
        steps.Confirm(GuidePage::Wifi);
        check(steps.Current(phone)==GuidePage::Mirror);
        steps.Review(GuidePage::Mirror);
        check(steps.Current(phone)==GuidePage::Wifi);
        phone.mirroring=true;  // the picture can arrive before the person presses Next
        steps.Changed({},phone);
        check(steps.Current(phone)==GuidePage::Bluetooth);
        phone.pairingOpen=true;
        check(steps.Current(phone)==GuidePage::Pair);
        // An iPhone can show Connected before subscribing to mouse reports.
        // Let the user add the PC, without implying that control works.
        GuideProgress early=steps;
        early.Confirm(GuidePage::Pair);
        check(early.Current(phone)==GuidePage::Touch);
        early.Confirm(GuidePage::Touch);
        check(early.Current(phone)==GuidePage::Devices);
        early.Review(GuidePage::Devices);
        check(early.Current(phone)==GuidePage::Touch);
        early.Confirm(GuidePage::Touch);
        early.Confirm(GuidePage::Devices);
        check(early.Current(phone)==GuidePage::Choose && !phone.ready);
        early.Review(GuidePage::Choose);
        check(early.Current(phone)==GuidePage::Devices);
        phone.pairingOpen=false;  // two-minute window expired
        check(steps.Current(phone)==GuidePage::Bluetooth);
        check(early.Current(phone)==GuidePage::Devices);
        phone.phones={L"Phone"};
        check(steps.Current(phone)==GuidePage::Touch);
        steps.Confirm(GuidePage::Touch);
        check(steps.Current(phone)==GuidePage::Devices);
        steps.Confirm(GuidePage::Devices);
        check(steps.Current(phone)==GuidePage::Choose);
        phone.waiting=true;  // another phone in the list is not the remembered one
        check(steps.Current(phone)==GuidePage::Bluetooth);
        GuideProgress reconnect;
        reconnect.Confirm(GuidePage::Bluetooth);
        check(reconnect.Current(phone)==GuidePage::Touch);
        reconnect.Confirm(GuidePage::Touch);
        check(reconnect.Current(phone)==GuidePage::Devices);
        phone.waiting=false;
        phone.chosen=phone.ready=true;
        check(reconnect.Current(phone)==GuidePage::Devices);  // even a saved pairing needs the device check
        check(GuideProgress{}.Current(phone)==GuidePage::Touch);
        check(steps.Current(phone)==GuidePage::Test);
        steps.Review(GuidePage::Test);
        check(steps.Current(phone)==GuidePage::Touch);  // pairing cannot confirm AssistiveTouch
        steps.Confirm(GuidePage::Touch);
        check(steps.Current(phone)==GuidePage::Devices);
        steps.Confirm(GuidePage::Devices);
        check(steps.Current(phone)==GuidePage::Test);
        steps.Confirm(GuidePage::Test);
        check(steps.Current(phone)==GuidePage::Finish);
        GuideState other=phone;
        other.ready=false;
        GuideProgress lost=steps;
        lost.Changed(phone,other);
        check(!lost.device && !lost.click);
        other=phone;
        other.mirrorDevice=L"Another phone";
        steps.Changed(phone,other);
        check(steps.Current(other)==GuidePage::Touch);
        other.mirroring=false;
        steps.Changed(phone,other);
        check(steps.Current(other)==GuidePage::Mirror);
    }
    ControlQueue queue;
    check(!queue.Push({ControlKind::Click,1,2},0));
    queue.Focus(true);
    queue.Push({ControlKind::Point,1,2},100);
    queue.Push({ControlKind::Point,3,4},101);
    check(queue.Size()==1);
    queue.Push({ControlKind::Click,5,6},102);
    queue.Push({ControlKind::Point,7,8},103);
    check(queue.Size()==3);
    const auto first=queue.Pop(110);check(first&&first->x==3);
    const auto click=queue.Pop(110);check(click&&click->kind==ControlKind::Click&&click->x==5);
    queue.Focus(false);check(!queue.Valid(*click,111)&&queue.Size()==0);
    queue.Focus(true);check(!queue.Valid(*click,111)); // a new focus cannot revive an old action
    queue.Push({ControlKind::Key,0,0,40},200);check(!queue.Pop(2201)&&!queue.Armed());
    queue.Focus(true);
    for(int i=0;i<32;++i)check(queue.Push({ControlKind::Key,0,0,40},300));
    check(!queue.Push({ControlKind::Click,1,1},301)&&!queue.Armed()&&queue.Size()==0&&queue.LastFailure()==ControlQueue::Failure::QueueFull);
    check(!MirrorPoint(10,500,1000,1000,498,1080)); // left bar
    check(!MirrorPoint(500,10,1000,1000,1080,498)); // top bar
    const auto exact=MirrorPoint(249,540,498,1080,498,1080);
    check(exact&&exact->first==16416&&exact->second==16399);
    const auto scaled=MirrorPoint(500,500,1000,1000,498,1080);
    check(scaled&&scaled->first>16300&&scaled->first<16500&&scaled->second>16300&&scaled->second<16500);
    check(!MirrorPoint(0,0,0,0,498,1080));
    // A fitted window leaves a ~0.08 px "bar"; pixel 0 is drawn with phone content, so it is a target.
    const auto fractional=MirrorPoint(0,0,433,938,886,1920);check(fractional&&fractional->first==0&&fractional->second==0);
    // Bezel: in a 269 px side bar, 10 px from the picture snaps to the edge; 40 px does not.
    const auto bezel=MirrorPoint(259,500,1000,1000,498,1080,16);check(bezel&&bezel->first==0);
    check(!MirrorPoint(229,500,1000,1000,498,1080,16) && !MirrorPoint(259,500,1000,1000,498,1080));
    const auto pinned=MirrorPoint(-500,-500,1000,1000,498,1080,2000);check(pinned&&pinned->first==0&&pinned->second==0);
    queue.Focus(true);
    for(int i=0;i<80;++i)check(queue.Push({ControlKind::Text,0,0,static_cast<unsigned char>('a'+i%26)},1000+i));
    check(queue.Size()==1); // an injected burst is one ordered text job, not80 actions
    queue.Push({ControlKind::Click,10,20},1100);
    std::string received;
    while(queue.Size()>1){const auto part=queue.Pop(1200);check(part&&part->kind==ControlKind::Text);received+=part->text;}
    check(received.size()==80 && received.substr(0,26)=="abcdefghijklmnopqrstuvwxyz");
    check(queue.Pop(1200)->kind==ControlKind::Click);
    // A key queued behind a long text job gets deadline room for the text ahead of it.
    queue.Focus(true);
    ControlAction longText{ControlKind::Text};longText.text=std::string(200,'a');
    check(queue.Push(longText,1000));
    check(queue.Push({ControlKind::Key,0,0,keys::kEnter},1005));
    while(queue.Size()>1)check(queue.Pop(1000+200*kTextMsPerStroke-100).has_value());
    const auto enterAfterText=queue.Pop(1000+200*kTextMsPerStroke);
    check(enterAfterText && enterAfterText->kind==ControlKind::Key && enterAfterText->key==keys::kEnter);
    // An expired hover Point is silently dropped without disarming the queue.
    queue.Focus(true);
    check(queue.Push({ControlKind::Point,10,20},1000));
    check(queue.Push({ControlKind::Click,30,40},2500));
    const auto afterStalePoint=queue.Pop(3200);
    check(afterStalePoint && afterStalePoint->kind==ControlKind::Click && afterStalePoint->x==30 && queue.Armed());
    ControlAction paste{ControlKind::Text};paste.text=std::string(kTextLimit,'x');
    check(queue.Push(paste,2000));check(!queue.Push({ControlKind::Text,0,0,'y'},2001));
    check(queue.LastFailure()==ControlQueue::Failure::TextLimit && queue.Size()==0);
    queue.Focus(true);queue.Push(paste,2000);const auto part=queue.Pop(2100);check(part&&part->text.size()==4&&part->strokes==4);
    queue.Focus(false);check(!queue.Valid(*part,2101) && queue.Size()==0);
    // 4,096 keystrokes get kTextMsPerStroke each, not a flat 30 s.
    queue.Focus(true);queue.Push(paste,3000);check(queue.Pop(3000+30001).has_value());
    check(queue.Pop(3000+kTextLimit*kTextMsPerStroke).has_value());
    check(!queue.Pop(3000+kTextLimit*kTextMsPerStroke+1) && queue.LastFailure()==ControlQueue::Failure::Expired);
    // Notches of the same scroll at the same point join the last queued action.
    queue.Focus(true);for(int i=0;i<4;++i)check(queue.Push({ControlKind::ScrollDown,10,20},4000+i));
    check(queue.Size()==1 && queue.DroppedScrolls()==0);
    check(queue.Push({ControlKind::ScrollUp,10,20},4010) && queue.Size()==2); // another direction is a second action
    {const size_t drops=queue.DroppedScrolls();
     check(queue.Push({ControlKind::ScrollDown,10,20},4011) && queue.Size()==2 && queue.DroppedScrolls()==drops+1); // a third waiting action: dropped and counted
     check(queue.Push({ControlKind::ScrollUp,10,20},4012) && queue.Size()==2 && queue.DroppedScrolls()==drops+1);} // the same as the last joins it
    {const auto down=queue.Pop(4013);check(down && down->kind==ControlKind::ScrollDown && down->notches==4);
     const auto up=queue.Pop(4013);check(up && up->kind==ControlKind::ScrollUp && up->notches==2);}
    queue.Focus(true);check(queue.Push({ControlKind::ScrollDown,10,20},4020) && queue.Push({ControlKind::ScrollDown,11,20},4021) && queue.Size()==2); // another point: its own action
    check(MaxNotches(ControlKind::ScrollUp)==6 && MaxNotches(ControlKind::ScrollDown)==6 && MaxNotches(ControlKind::ScrollRight)==2 && MaxNotches(ControlKind::Click)==0);
    {ControlAction one{ControlKind::ScrollDown};check(one.notches==1);}
    // Horizontal notches share the same cap, in any mix with vertical ones; two join per action.
    queue.Focus(true);for(int i=0;i<5;++i)check(queue.Push({ControlKind::ScrollRight,10,20},4100+i));
    check(queue.Size()==2);
    {const auto a=queue.Pop(4105);const auto b=queue.Pop(4105);check(a && b && a->notches==2 && b->notches==2);} // the fifth was dropped
    check(queue.Push({ControlKind::ScrollDown,10,20},4110) && queue.Push({ControlKind::ScrollLeft,10,20},4111) && queue.Size()==2);
    // A 12-notch iosctl flick, one notch posted every 120 ms, reaches the phone whole while a
    // worker sends each popped action notch by notch, at 250 ms a notch and at the slow end of
    // BLE (NotchMs, 760 ms). No action passes its deadline before its last notch is sent.
    for(const uint64_t perNotch : {uint64_t(250),NotchMs(ControlKind::ScrollDown)}){
        queue.Focus(true);int ticks=0,pushed=0;uint64_t busyUntil=0;bool valid=true;
        for(uint64_t t=10000;t<40000 && (pushed<12 || queue.Size() || t<busyUntil);t+=10){
            if(pushed<12 && t>=10000+uint64_t(pushed)*120){check(queue.Push({ControlKind::ScrollDown,10,20},t));++pushed;}
            if(t>=busyUntil && queue.Size()){
                const auto a=queue.Pop(t);if(!a){valid=false;break;}
                busyUntil=t+(t==10000?kScrollSettleMs:0)+perNotch*uint64_t(a->notches);
                valid=valid && queue.Valid(*a,busyUntil);ticks+=a->notches*TicksFor(a->kind).count;
            }
        }
        check(valid && ticks==12*kWheelTicksPerNotch && queue.Armed());
    }
    // Horizontal notches at the slow end, the first after a long pointer jump (800 ms settle):
    // the third notch is still inside its deadline when its last pan tick goes.
    {queue.Focus(true);const uint64_t pan=NotchMs(ControlKind::ScrollRight);
     check(queue.Push({ControlKind::ScrollRight,10,20},20000));const auto firstPan=queue.Pop(20000);
     check(queue.Push({ControlKind::ScrollRight,10,20},20100) && queue.Push({ControlKind::ScrollRight,10,20},20200) && queue.Size()==1);
     const uint64_t firstDone=20000+kScrollSettleMs+pan;check(firstPan && queue.Valid(*firstPan,firstDone));
     const auto rest=queue.Pop(firstDone);check(rest && rest->notches==2 && queue.Valid(*rest,firstDone+2*pan));}
    // Input queued behind a long scroll gets room for it, so a click after a wheel spin does not expire.
    {queue.Focus(true);for(int i=0;i<6;++i)queue.Push({ControlKind::ScrollDown,10,20},30000);
     check(queue.Push({ControlKind::Click,5,5},30001));
     const auto spin=queue.Pop(30002);check(spin && spin->notches==6);
     const uint64_t spinDone=30002+ScrollMs(*spin);
     const auto after=queue.Pop(spinDone);check(after && after->kind==ControlKind::Click && queue.Valid(*after,spinDone+500));}
    check(WheelKind(true,1)==ControlKind::ScrollUp && WheelKind(true,-2)==ControlKind::ScrollDown &&
          WheelKind(false,1)==ControlKind::ScrollRight && WheelKind(false,-1)==ControlKind::ScrollLeft); // positive Windows delta: up, right
    // Queued text is zeroed as it goes; the helpers keep the text right.
    {std::string s="abcdef";EraseFrontWiped(s,2);check(s=="cdef");EraseFrontWiped(s,9);check(s.empty());
     std::string grow="ab";grow.shrink_to_fit();AppendWiped(grow,std::string(40,'c'));check(grow=="ab"+std::string(40,'c'));
     AppendWiped(grow,"d");check(grow.back()=='d' && grow.size()==43);
     const size_t capacity=grow.capacity();WipeQueuedText(grow);check(grow.empty() && grow.capacity()==capacity);
     check(TextChars("caf\xC3\xA9")==4 && TextStrokes("caf\xC3\xA9")==5 && TextChars("")==0);}
    queue.Focus(true);check(queue.Push({ControlKind::ScrollLeft,10,20},4200) && queue.Push({ControlKind::ScrollUp,10,20},4201));
    check(queue.Push({ControlKind::Click,1,1},4202) && queue.Size()==3); // other input still queues
    {const auto left=queue.Pop(4203);check(left && left->kind==ControlKind::ScrollLeft && left->x==10 && left->y==20);}
    {const auto up=queue.Pop(4203);check(up && up->kind==ControlKind::ScrollUp);}
    check(queue.Pop(4203)->kind==ControlKind::Click);
    for(const auto kind : {ControlKind::ScrollUp,ControlKind::ScrollDown,ControlKind::ScrollLeft,ControlKind::ScrollRight})check(IsScroll(kind));
    for(const auto kind : {ControlKind::Point,ControlKind::Click,ControlKind::Down,ControlKind::Up,ControlKind::Text,ControlKind::Key,ControlKind::Home,ControlKind::Secondary})
        check(!IsScroll(kind) && TicksFor(kind).count==0 && TicksFor(kind).wheel==0 && TicksFor(kind).pan==0);
    // Ticks per notch. PC wheel up (ScrollUp) is wheel byte -1, three ticks; horizontal is eight pan
    // ticks, right and left opposite, with no wheel.
    {const auto t=TicksFor(ControlKind::ScrollUp);check(t.wheel==-1 && t.pan==0 && t.count==3);}
    {const auto t=TicksFor(ControlKind::ScrollDown);check(t.wheel==1 && t.pan==0 && t.count==3);}
    {const auto t=TicksFor(ControlKind::ScrollRight);check(t.wheel==0 && t.pan==kPanRightSign && t.count==8);}
    {const auto t=TicksFor(ControlKind::ScrollLeft);check(t.wheel==0 && t.pan==-kPanRightSign && t.count==8);}
    check(kPanRightSign==1 || kPanRightSign==-1);
    check(kWheelTicksPerNotch==3 && kPanTicksPerNotch==8);
    const auto normalized=TypableText(L"first\r\nsecond\tline\rthird");check(normalized.Ok()&&normalized.text=="first\nsecond\tline\nthird");
    check(TypableText(L"caf\u00e9").text=="caf\xC3\xA9");                     // UTF-8 on the queue
    check(TypableText(L"\u201Cquoted\u201D \u2014 it\u2019s \u2013 fine\u2026").Ok()); // typographic quotes and dashes never refuse a paste
    check(TypableText(L"a\u00A0b").text=="a b");                               // a no-break space types a space
    const auto cyrillic=TypableText(L"ok \u0416 no");check(!cyrillic.Ok()&&cyrillic.refused==0x416&&cyrillic.text.empty());
    const auto emoji=TypableText(L"hi \xD83D\xDE00");check(emoji.refused==0x1F600);   // a surrogate pair is one character
    check(TypableText(L"x\xD83D").refused==0xD83D);                            // a lone half is refused
    check(TypableText(L"bell\x07").refused==7);
    check(TypableText(std::wstring(kTextLimit+1,L'a')).tooLong && TypableText(std::wstring(kTextLimit,L'a')).text.size()==kTextLimit);
    check(TypableText(std::wstring(kTextLimit,L'\u00e9')).Ok());                 // the limit counts characters, not bytes
    check(TypableText(L"ab",1).tooLong && TypableText(L"\r\n",1).Ok());     // a CRLF is one character
    ControlFrameGate gate;
    check(gate.Accept(5));check(!gate.Await(5)); // decoder wins the scheduling race
    check(gate.Await(6));check(!gate.Accept(5));check(gate.Accept(6));
    check(!gate.Await(5));check(gate.Accept(7));check(!gate.Await(7));
    // The phone locks, and its mirror ends before it unlocks: the next mirror is not paused.
    MirrorFlags flags;
    check(!flags.Live() && flags.SetRunning(true) && flags.Live() && !flags.SetRunning(true));
    check(flags.SetPaused(true) && !flags.Live() && !flags.SetPaused(true)); // locked: no input
    check(flags.SetPaused(false) && flags.Live());                           // unlocked in the same mirror
    flags.SetPaused(true);
    check(flags.SetRunning(false) && !flags.paused && !flags.Live());        // the mirror ends while locked
    check(flags.SetRunning(true) && flags.Live());                           // and the next one takes input
    flags.SetRunning(false);flags.SetPaused(true);                           // a late pause after the end
    check(flags.SetRunning(true) && flags.Live());
    const std::vector<uint8_t> last{1,0x34,0x12,0x78,0x56};
    const auto homeDown=AbsoluteButtons(last,true,2);
    check(homeDown==std::vector<uint8_t>({2,0x34,0x12,0x78,0x56})); // button2, never button1
    const auto homeUp=AbsoluteButtons(homeDown,true,0);
    check(homeUp==std::vector<uint8_t>({0,0x34,0x12,0x78,0x56}));
    check(AbsoluteButtons(homeUp,true,0)==homeUp); // retry unknown-delivery release, retain XY
    const auto centered=AbsoluteButtons({},false,0);
    check(centered==std::vector<uint8_t>({0,0,64,0,64}));
    check(AbsoluteButtons(centered,true,2)==std::vector<uint8_t>({2,0,64,0,64}));
    bool badMask=false;try{AbsoluteButtons(last,true,8);}catch(const std::invalid_argument&){badMask=true;}check(badMask);
    bool badSize=false;try{AbsoluteButtons({0,0,0,0},true,2);}catch(const std::invalid_argument&){badSize=true;}check(badSize);
    bool badRange=false;try{AbsoluteButtons({0,0,128,0,0},true,2);}catch(const std::invalid_argument&){badRange=true;}check(badRange);
    queue.Focus(true);queue.Push({ControlKind::Text,0,0,'a'},4000);const auto oldText=queue.Pop(4001);
    queue.Push({ControlKind::Down,100,200},4002);
    queue.Focus(false);queue.Focus(true); // toolbar Home cancels earlier input before refocusing
    check(!queue.Valid(*oldText,4003) && queue.Size()==0);
    check(queue.Push({ControlKind::Home},4004));
    check(!queue.CancelIfCurrent(*oldText) && queue.Size()==1 && queue.Armed()); // old in-flight catch must not erase Home
    const auto home=queue.Pop(4005);
    check(home&&home->kind==ControlKind::Home&&queue.Valid(*home,4005));
    queue.Focus(false);check(!queue.Valid(*home,4006));
    queue.Focus(true);queue.Push({ControlKind::Home},5000);check(!queue.Pop(7001));
    queue.Focus(true);queue.Push({ControlKind::Home},8000);const auto sameEpoch=queue.Pop(8001);
    check(queue.CancelIfCurrent(*sameEpoch) && !queue.Armed()); // current action failure still disarms
    const auto portraitFit=FitMirrorClient(1104,660,498,1080,1904,1000,634,72);
    check(portraitFit&&portraitFit->first>=634&&portraitFit->second<=1000&&portraitFit->second>72);
    const auto landscapeFit=FitMirrorClient(1104,660,1080,498,1264,680,634,72);
    check(landscapeFit&&landscapeFit->first>=634&&landscapeFit->first<=1264&&landscapeFit->second<=680);
    const auto dpiFit=FitMirrorClient(2208,1320,498,1080,1888,940,1268,144);
    check(dpiFit&&dpiFit->first>=1268&&dpiFit->second<=940);
    const auto shortMonitor=FitMirrorClient(1104,660,498,1080,784,400,634,72);
    check(shortMonitor&&shortMonitor->first>=634&&shortMonitor->second<=400);
    check(!FitMirrorClient(1104,660,498,1080,100,50,634,72));
    // A fitted portrait keeps its toolbar width and still rejects its side bars.
    check(portraitFit&&!MirrorPoint(0,100,portraitFit->first,portraitFit->second-72,498,1080));
    queue.Focus(true);check(queue.Push({ControlKind::Secondary,16416,16399},9000));
    const auto secondary=queue.Pop(9001);check(secondary&&secondary->kind==ControlKind::Secondary&&secondary->x==16416);
    queue.Focus(false);check(!queue.Valid(*secondary,9002));
    std::vector<std::string> subscribers{"selected"};
    const auto selected=[](const auto& peer){return peer=="selected";};
    check(UniqueSubscriber(subscribers,selected)!=subscribers.end());
    subscribers.insert(subscribers.begin(),"other");
    check(*UniqueSubscriber(subscribers,selected)=="selected"); // extra peer never takes over
    subscribers.push_back("third");check(*UniqueSubscriber(subscribers,selected)=="selected");
    subscribers.erase(subscribers.begin()+1);check(UniqueSubscriber(subscribers,selected)==subscribers.end()); // loss does not pick a fallback
    subscribers.push_back("selected");check(*UniqueSubscriber(subscribers,selected)=="selected"); // exact reconnect
    subscribers.push_back("selected");check(UniqueSubscriber(subscribers,selected)==subscribers.end()); // ambiguous identity
    subscribers.clear();check(UniqueSubscriber(subscribers,selected)==subscribers.end());
    WheelSteps wheel;
    for(int i=0;i<7;++i)check(wheel.Add(15,1,100+i*10)==0);
    check(wheel.Add(15,1,170)==1); // eight trackpad packets are ONE swipe
    check(wheel.Add(-240,1,180)==-2); // two conventional notches
    check(wheel.Add(0,1,190)==0);
    check(wheel.Add(60,1,200)==0);check(wheel.Add(-60,1,210)==0);
    check(wheel.Add(-120,1,220)==-1); // reverse without an extra swipe
    check(wheel.Add(60,1,230)==0);wheel.Reset();check(wheel.Add(60,1,240)==0);
    check(wheel.Add(60,2,250)==0); // new picture discards old remainder
    check(wheel.Add(60,2,800)==0); // separate gestures do not accumulate
    check(wheel.Add(60,2,810)==1);
    check(wheel.Add(32767,2,820)==4);check(wheel.Add(-32768,2,830)==-4);
    // Two phones. A is locked on the desk, B is the one mirroring and selected.
    const std::string phoneA="7753000000000001",phoneB="01ba000000000002",none;
    PeerHidStates<std::string> hid;
    check(!hid.Suspended(phoneB) && hid.Protocol(phoneB)==1); // a phone never heard from is awake, in report mode
    check(!hid.Suspend(phoneA,true,phoneB));                  // A locking is not the selected phone's business
    check(hid.Suspended(phoneA) && !hid.Suspended(phoneB));   // and must not stop B's input
    check(hid.Suspend(phoneB,true,phoneB) && hid.Suspended(phoneB)); // the selected phone locking does stop it
    check(!hid.Suspend(phoneB,false,phoneB) && !hid.Suspended(phoneB)); // waking does not cancel in-flight input
    check(!hid.Suspend(phoneA,true,none));                    // nothing selected: nothing to cancel
    check(!hid.SetProtocol(phoneA,0,phoneB) && hid.Protocol(phoneA)==0 && hid.Protocol(phoneB)==1);
    check(hid.SetProtocol(phoneB,0,phoneB) && !hid.SetProtocol(phoneB,1,phoneB));
    check(hid.SuspendedCount()==1);
    hid.Retain(std::set<std::string>{phoneB});                // A disconnects
    check(!hid.Suspended(phoneA) && hid.Protocol(phoneA)==1 && hid.SuspendedCount()==0); // and comes back fresh
    hid.Suspend(phoneB,true,phoneB);hid.Retain(std::set<std::string>{phoneA,phoneB});check(hid.Suspended(phoneB));

    const std::string senderA="92870000000000aa",senderB="62340000000000bb",senderC="36600000000000cc";
    PhonePairs pairs;
    check(pairs.Empty() && pairs.Phone(senderA).empty() && pairs.Serialize().empty());
    pairs.Set(senderA,phoneA);pairs.Set(senderB,phoneB);
    check(pairs.Phone(senderA)==phoneA && pairs.Phone(senderB)==phoneB);
    check(pairs.Serialize()==senderB+"="+phoneB+";"+senderA+"="+phoneA); // newest first
    check(PhonePairs::Parse(pairs.Serialize()).Serialize()==pairs.Serialize());
    pairs.Set(senderA,phoneA);check(pairs.Serialize().substr(0,16)==senderA); // used again: back to the front
    pairs.Set(senderB,phoneA);check(pairs.Phone(senderB)==phoneA);          // a corrected choice replaces the old one
    pairs.Set("not-a-token",phoneA);pairs.Set(senderC,"short");check(pairs.Phone("not-a-token").empty() && pairs.Phone(senderC).empty());
    check(PhonePairs::Parse("garbage;"+senderA+"="+phoneA+";;"+senderA+"="+phoneB+";"+senderB+"=XYZ").Serialize()==senderA+"="+phoneA);
    check(PhonePairs::Parse("").Empty() && PhonePairs::Parse(";;;").Empty());
    PhonePairs many;
    for(int i=0;i<20;++i){std::string sender=senderA;sender[15]=char('a'+i%6);sender[14]=char('0'+i/6);many.Set(sender,phoneA);}
    check(PhonePairs::Parse(many.Serialize()).Serialize()==many.Serialize() && many.Serialize().size()<511); // fits the settings reader
    PhonePairs two;two.Set(senderA,phoneA);two.Set(senderB,phoneB);
    check(two.Elsewhere(phoneA,senderB) && !two.Elsewhere(phoneA,senderA)); // A's phone is not the one B mirrors
    check(!two.Elsewhere("ffff000000000003",senderB));                      // a phone never chosen could be anyone's
    two.Set(senderC,phoneA);check(!two.Elsewhere(phoneA,senderC));          // one phone, two networks, two senders

    // First phone, set up the way the guide says: mirror, then choose.
    PhoneLink link;
    link.Start("","","",false);
    check(link.wanted.empty() && !link.Matches(phoneA));
    check(!link.OnSender(senderA));                 // unknown sender: nothing to open Bluetooth for
    check(link.wanted.empty() && link.session);
    link.OnChoose(phoneA);
    check(link.Matches(phoneA) && link.pairs.Phone(senderA)==phoneA);
    link.OnMirrorEnded();check(link.Matches(phoneA)); // the phone stays selected between mirrors
    // The second phone mirrors: A is let go, nothing is closed, and the user is asked once.
    check(!link.OnSender(senderB));
    check(link.MustRelease(phoneA) && !link.Matches(phoneA) && link.wanted.empty());
    check(link.Elsewhere(phoneA) && !link.Elsewhere(phoneB)); // the list marks A as a different iPhone
    link.OnChoose(phoneB);
    check(link.Matches(phoneB) && !link.MustRelease(phoneB) && link.pairs.Phone(senderA)==phoneA);
    // From here on, switching needs no choice in either direction.
    link.OnMirrorEnded();
    check(link.OnSender(senderA));                  // true: make sure A's Bluetooth can reach the PC
    check(link.wanted==phoneA && link.MustRelease(phoneB) && !link.Matches(phoneB) && link.Matches(phoneA));
    link.OnMirrorEnded();
    check(link.OnSender(senderB) && link.wanted==phoneB && link.MustRelease(phoneA) && link.Matches(phoneB));
    check(link.OnSender(senderB) && link.Matches(phoneB) && !link.MustRelease(phoneB)); // the same phone reconnecting
    // The morning that prompted this: A's Bluetooth was chosen for B's mirror. Choosing B corrects it.
    link.OnChoose(phoneA);check(link.pairs.Phone(senderB)==phoneA && link.Matches(phoneA));
    link.OnChoose(phoneB);check(link.pairs.Phone(senderB)==phoneB && link.Matches(phoneB) && link.MustRelease(phoneA));
    // A restart keeps every pair, and the phone last used is the one to reconnect.
    PhoneLink restarted;
    restarted.Start(link.pairs.Serialize(),phoneB,senderB,false);
    check(restarted.wanted==phoneB && !restarted.Matches(phoneB) && !restarted.MustRelease(phoneB)); // no mirror yet
    check(restarted.OnSender(senderA) && restarted.wanted==phoneA && restarted.MustRelease(phoneB));
    // Settings from a version that kept one pair become the first entry.
    PhoneLink migrated;
    migrated.Start("",phoneA,senderA,false);
    check(migrated.pairs.Phone(senderA)==phoneA && migrated.wanted==phoneA);
    check(migrated.OnSender(senderA) && migrated.Matches(phoneA));
    // A phone chosen while nothing mirrors belongs to the next new sender, never to a remembered one.
    PhoneLink early;
    early.Start(senderA+"="+phoneA,"","",false);
    early.OnChoose(phoneB);
    check(early.wanted==phoneB && !early.Matches(phoneB) && !early.MustRelease(phoneB));
    check(early.OnSender(senderA) && early.wanted==phoneA && early.MustRelease(phoneB) && early.pairs.Phone(senderA)==phoneA);
    early.OnMirrorEnded();early.OnChoose(phoneB);
    check(early.OnSender(senderB) && early.Matches(phoneB) && early.pairs.Phone(senderB)==phoneB);
    // A sender with no identity is never remembered and never matches.
    PhoneLink anonymous;
    anonymous.Start(senderA+"="+phoneA,phoneA,senderA,false);
    check(!anonymous.OnSender("") && anonymous.MustRelease(phoneA) && !anonymous.Matches(phoneA));
    anonymous.OnChoose(phoneA);check(!anonymous.Matches(phoneA) && anonymous.pairs.Serialize()==senderA+"="+phoneA);
    // Disconnect keeps Bluetooth closed through later mirrors until the user asks again.
    PhoneLink detached;
    detached.Start(senderA+"="+phoneA,phoneA,senderA,false);
    detached.OnDisconnect();
    check(detached.wanted.empty() && !detached.OnSender(senderA) && detached.wanted==phoneA);
    detached.OnPair();detached.OnMirrorEnded();check(detached.OnSender(senderA));
    // --control-phone: the first sender is that phone's, whatever was remembered before.
    PhoneLink forced;
    forced.Start(senderA+"="+phoneA,phoneB,"",true);
    check(forced.wanted==phoneB && forced.OnSender(senderA) && forced.Matches(phoneB) && forced.pairs.Phone(senderA)==phoneB);
    forced.OnMirrorEnded();check(!forced.OnSender(senderC) && forced.wanted.empty()); // only the first
    // Every Option character, from the macOS/iOS U.S. layout, written here independently of
    // key_strokes.h: dead accents (key, then the base letter) and direct characters.
    struct Dead { uint8_t key; std::u32string lower, upper; std::string base; };
    const Dead deads[] = {
        {0x08, U"\u00E1\u00E9\u00ED\u00F3\u00FA", U"\u00C1\u00C9\u00CD\u00D3\u00DA", "aeiou"},               // Option+e, acute
        {0x35, U"\u00E0\u00E8\u00EC\u00F2\u00F9", U"\u00C0\u00C8\u00CC\u00D2\u00D9", "aeiou"},               // Option+`, grave
        {0x0C, U"\u00E2\u00EA\u00EE\u00F4\u00FB", U"\u00C2\u00CA\u00CE\u00D4\u00DB", "aeiou"},               // Option+i, circumflex
        {0x18, U"\u00E4\u00EB\u00EF\u00F6\u00FC\u00FF", U"\u00C4\u00CB\u00CF\u00D6\u00DC\u0178", "aeiouy"}, // Option+u, diaeresis
        {0x11, U"\u00E3\u00F1\u00F5", U"\u00C3\u00D1\u00D5", "ano"},                                     // Option+n, tilde
    };
    struct Direct { char32_t character; char key; bool shift; };
    const Direct directs[] = {
        {0xE7,'c',false},{0xC7,'c',true},{0xE5,'a',false},{0xC5,'a',true},{0xF8,'o',false},{0xD8,'o',true},
        {0xE6,'\'',false},{0xC6,'\'',true},{0x153,'q',false},{0x152,'q',true},{0xDF,'s',false},
        {0xA1,'1',false},{0xBF,'/',true},{0x20AC,'2',true},{0xA3,'3',false},{0xA5,'y',false},{0xA2,'4',false},
        {0xA9,'g',false},{0xAE,'r',false},{0x2122,'2',false},{0xB0,'8',true},{0xA7,'6',false},{0xB6,'7',false},
        {0x2022,'8',false},{0x2026,';',false},{0x2013,'-',false},{0x2014,'-',true},{0x201C,'[',false},{0x201D,'[',true},
        {0x2018,']',false},{0x2019,']',true},{0xAB,'\\',false},{0xBB,'\\',true},{0xB1,'=',true},{0x2260,'=',false},
        {0xB5,'m',false},{0x3C0,'p',false},{0xF7,'/',false},{0x2264,',',false},{0x2265,'.',false},
    };
    using keys::Stroke;
    const auto strokesOf=[](char32_t c){std::vector<Stroke> out;keys::CharStrokes(c,out);return out;};
    const auto plain=[](char key){Stroke stroke;keys::AsciiStroke(char32_t(key),stroke);return stroke.usage;};
    size_t expected=0;
    std::set<char32_t> seen;
    for(const auto& dead : deads){
        check(dead.lower.size()==dead.base.size() && dead.upper.size()==dead.base.size());
        for(size_t i=0;i<dead.base.size();++i){
            const uint8_t base=plain(dead.base[i]);
            // Dead key first, released, then the letter; Shift on the letter for a capital.
            check(strokesOf(dead.lower[i])==std::vector<Stroke>({{keys::kOption,dead.key},{0,base}}));
            check(strokesOf(dead.upper[i])==std::vector<Stroke>({{keys::kOption,dead.key},{keys::kShift,base}}));
            seen.insert(dead.lower[i]);seen.insert(dead.upper[i]);expected+=2;
        }
    }
    for(const auto& direct : directs){
        check(strokesOf(direct.character)==std::vector<Stroke>({{uint8_t(keys::kOption|(direct.shift?keys::kShift:0)),plain(direct.key)}}));
        seen.insert(direct.character);++expected;
    }
    check(expected==88 && seen.size()==88 && keys::OptionTable().size()==88); // no entry missing, none extra
    for(const auto& entry : keys::OptionTable())check(seen.count(entry.character)==1);
    // ASCII as before: Shift for capitals and shifted symbols.
    Stroke ascii;
    check(keys::AsciiStroke(U'a',ascii)&&ascii==Stroke{0,0x04});check(keys::AsciiStroke(U'Z',ascii)&&ascii==Stroke{keys::kShift,0x1D});
    check(keys::AsciiStroke(U'!',ascii)&&ascii==Stroke{keys::kShift,0x1E});check(keys::AsciiStroke(U'~',ascii)&&ascii==Stroke{keys::kShift,0x35});
    check(keys::AsciiStroke(U'\n',ascii)&&ascii==Stroke{0,0x28});check(keys::AsciiStroke(U'0',ascii)&&ascii==Stroke{0,0x27});
    check(!keys::AsciiStroke(U'\x7f',ascii)&&!keys::AsciiStroke(U'\r',ascii));
    check(strokesOf(0xA0)==std::vector<Stroke>({{0,0x2C}}));
    check(strokesOf(0x416).empty()&&strokesOf(0x1F600).empty()&&strokesOf(7).empty()&&strokesOf(0xFFFD).empty());
    check(keys::RefusalMessage(0x416)=="Text not sent: \"\xD0\x96\" cannot be typed on the iPhone's U.S. keyboard layout.");
    check(keys::RefusalMessage(7)=="Text not sent: U+0007 cannot be typed on the iPhone's U.S. keyboard layout.");
    check(keys::RefusalMessage(0x1F600).find("\"\xF0\x9F\x98\x80\"")!=std::string::npos);
    // Reports: every press is followed by a release of everything.
    std::vector<Stroke> typed;for(char32_t c:std::u32string(U"\u00C9a\u00F1"))keys::CharStrokes(c,typed);
    const auto reports=keys::TypingReports(typed);
    const keys::Report up(8,0);
    check(reports==std::vector<keys::Report>({{4,0,0x08,0,0,0,0,0},up,{2,0,0x08,0,0,0,0,0},up,{0,0,0x04,0,0,0,0,0},up,
                                               {4,0,0x11,0,0,0,0,0},up,{0,0,0x11,0,0,0,0,0},up}));
    check(keys::ShortcutReports({keys::kCommand,keys::kH})==std::vector<keys::Report>({{8,0,0,0,0,0,0,0},{8,0,0x0B,0,0,0,0,0},{8,0,0,0,0,0,0,0},up}));
    check(keys::ShortcutReports({0,keys::kEscape})==std::vector<keys::Report>({{0,0,0x29,0,0,0,0,0},up}));
    // UTF-8 on the queue.
    std::string utf8;for(char32_t c:std::u32string(U"a\u00E9\u20AC\U0001F600"))keys::AppendUtf8(utf8,c);
    check(utf8=="a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80" && keys::DecodeUtf8(utf8)==U"a\u00E9\u20AC\U0001F600");
    check(keys::DecodeUtf8("\xC3")==U"\uFFFD" && keys::DecodeUtf8("\xC3(")==U"\uFFFD(");
    check(keys::DecodeUtf8("\xC0\xAF")==U"\uFFFD\uFFFD" && keys::DecodeUtf8("\xED\xA0\x80")==U"\uFFFD\uFFFD\uFFFD" &&
          keys::DecodeUtf8("\xF4\x90\x80\x80")==U"\uFFFD\uFFFD\uFFFD\uFFFD");
    check(keys::RefusalMessage(0x200B).find("U+200B")!=std::string::npos && keys::RefusalMessage(0x0301).find("U+0301")!=std::string::npos);
    // Chunks end on a character and hold at most four keystrokes; a dead accent costs two.
    queue.Focus(true);
    ControlAction accents{ControlKind::Text};accents.text=TypableText(L"\u00E9a\u00E9b\u00E9\u00E9\u00E9").text;
    check(queue.Push(accents,20000));
    std::vector<std::string> chunks;
    while(queue.Size()){const auto chunk=queue.Pop(20001);check(chunk.has_value());chunks.push_back(chunk->text);check(chunk->strokes<=kChunkStrokes);}
    check(chunks==std::vector<std::string>({"\xC3\xA9" "a","\xC3\xA9" "b","\xC3\xA9\xC3\xA9","\xC3\xA9"}));
    // Capacity counts characters, and the deadline counts keystrokes.
    queue.Focus(true);ControlAction wide{ControlKind::Text};wide.text=TypableText(std::wstring(kTextLimit,L'\u00e9')).text;
    check(wide.text.size()==2*kTextLimit && queue.Push(wide,0) && !queue.Push({ControlKind::Text,0,0,'a'},1));
    queue.Focus(true);ControlAction hundred{ControlKind::Text};hundred.text=TypableText(std::wstring(100,L'\u00e9')).text;
    queue.Push(hundred,0);check(queue.Pop(200*kTextMsPerStroke).has_value());check(!queue.Pop(200*kTextMsPerStroke+1));
    queue.Focus(true);queue.Push({ControlKind::Text,0,0,'a'},0);check(queue.Pop(30000).has_value()); // the 30 s floor stays
    queue.Focus(true);for(int i=0;i<50;++i)queue.Push({ControlKind::Text,0,0,static_cast<unsigned char>('a')},0);
    ControlAction more{ControlKind::Text};more.text=TypableText(std::wstring(150,L'\u00e8')).text;queue.Push(more,100);
    check(queue.Size()==1 && queue.Pop(100+350*kTextMsPerStroke).has_value() && !queue.Pop(100+350*kTextMsPerStroke+1)); // a merged job: 350 keystrokes from the last push
    // Shortcuts keep their modifiers through the queue.
    queue.Focus(true);check(queue.Push({ControlKind::Key,0,0,keys::kH,keys::kCommand},50000));
    const auto chordAction=queue.Pop(50001);check(chordAction&&chordAction->key==0x0B&&chordAction->modifiers==keys::kCommand);
    // PC keys: Ctrl acts as Command; editing keys work as in Windows; AltGr is text.
    using pc_keys::Translate;using pc_keys::Route;
    const auto is=[&](unsigned vk,bool ctrl,bool shift,bool alt,uint8_t modifiers,uint8_t usage){
        const auto decision=Translate(vk,ctrl,shift,alt);
        return decision.route==Route::Stroke && decision.stroke==Stroke{modifiers,usage};
    };
    const uint8_t C=keys::kCommand,S=keys::kShift,O=keys::kOption;
    check(is('C',true,false,false,C,0x06) && is('X',true,false,false,C,0x1B) && is('A',true,false,false,C,0x04));
    check(is('Z',true,false,false,C,0x1D) && is('Z',true,true,false,C|S,0x1D) && is('Y',true,false,false,C|S,0x1D));
    check(is('F',true,false,false,C,0x09) && is('H',true,false,false,C,0x0B) && is('1',true,false,false,C,0x1E) && is('0',true,false,false,C,0x27));
    check(is(0x60,true,false,false,C,keys::k0) && is(0x61,true,false,false,C,0x1E) && is(0x69,true,false,false,C,0x26)); // Ctrl+Numpad 0..9
    check(is(0xBB,true,false,false,C,keys::kEqual) && is(0xBD,true,false,false,C,keys::kMinus));                        // Ctrl+=, Ctrl+-
    check(is(0xBC,true,false,false,C,keys::kComma) && is(0xBE,true,false,false,C,keys::kPeriod));                       // Ctrl+,, Ctrl+.
    check(is(0xDB,true,false,false,C,keys::kLeftBracket) && is(0xDD,true,false,false,C,keys::kRightBracket));           // Ctrl+[, Ctrl+]
    check(is(pc_keys::kSpace,true,false,false,C,0x2C) && is(pc_keys::kTab,true,false,false,C,0x2B) && is(pc_keys::kTab,true,true,false,C|S,0x2B));
    check(Translate('V',true,false,false).route==Route::Paste);                         // Ctrl+V types the PC clipboard
    check(is('V',true,true,false,C,0x19));                                              // Ctrl+Shift+V pastes the phone's
    check(is(pc_keys::kLeft,false,true,false,S,0x50) && is(pc_keys::kRight,false,true,false,S,0x4F));   // select
    check(is(pc_keys::kUp,false,true,false,S,0x52) && is(pc_keys::kDown,false,false,false,0,0x51));
    check(is(pc_keys::kLeft,true,false,false,O,0x50) && is(pc_keys::kRight,true,true,false,O|S,0x4F));  // word jump, word select
    check(is(pc_keys::kBack,true,false,false,O,0x2A) && is(pc_keys::kBack,false,false,false,0,0x2A));
    check(is(pc_keys::kDelete,false,false,false,0,0x4C) && is(pc_keys::kDelete,true,false,false,O,0x4C));
    check(is(pc_keys::kHome,false,false,false,C,0x50) && is(pc_keys::kEnd,false,true,false,C|S,0x4F)); // line ends
    check(is(pc_keys::kHome,true,false,false,C,0x52) && is(pc_keys::kEnd,true,true,false,C|S,0x51));   // document ends
    check(is(pc_keys::kEscape,false,false,false,0,0x29) && is(pc_keys::kPrior,false,false,false,0,0x4B) && is(pc_keys::kNext,false,true,false,S,0x4E));
    check(is(pc_keys::kReturn,false,false,false,0,0x28) && is(pc_keys::kTab,false,true,false,S,0x2B));
    for(unsigned vk : {unsigned('E'),unsigned('V'),unsigned('Q'),unsigned('2'),pc_keys::kLeft,pc_keys::kReturn})
        for(bool shift : {false,true})check(Translate(vk,true,shift,true).route==Route::None); // AltGr: never a shortcut or a paste
    check(Translate(pc_keys::kReturn,false,false,true).route==Route::None);              // Alt+Enter stays full screen
    check(Translate('A',false,false,false).route==Route::None && Translate('A',false,true,false).route==Route::None); // letters are WM_CHAR text
    check(Translate(pc_keys::kSpace,false,false,false).route==Route::None);
    check(Translate(0x77,false,false,false).route==Route::None && Translate(0x7A,false,false,false).route==Route::None); // F8, F11
    check(Translate(0xBA,true,false,false).route==Route::None);                          // Ctrl+; is nothing on the phone

    // Ignored input is logged with the first reason that applies: focus, mirror, pause, picture, Bluetooth.
    MirrorFlags off,live,locked;
    live.SetRunning(true);locked.SetRunning(true);locked.SetPaused(true);
    check(WhyIgnored(false,off,false,false)==IgnoredReason::NotFocused);                 // everything wrong: focus is named
    check(WhyIgnored(false,live,true,true)==IgnoredReason::NotFocused);                  // everything else fine
    check(WhyIgnored(true,off,false,false)==IgnoredReason::NoMirror);
    check(WhyIgnored(true,off,true,true)==IgnoredReason::NoMirror);
    check(WhyIgnored(true,locked,false,false)==IgnoredReason::MirrorPaused);              // paused before picture and Bluetooth
    check(WhyIgnored(true,locked,true,true)==IgnoredReason::MirrorPaused);
    check(WhyIgnored(true,live,false,false)==IgnoredReason::WaitingForPicture);           // picture before Bluetooth
    check(WhyIgnored(true,live,false,true)==IgnoredReason::WaitingForPicture);
    check(WhyIgnored(true,live,true,false)==IgnoredReason::BluetoothNotReady);
    check(WhyIgnored(true,live,true,true)==IgnoredReason::Stopped);                       // every flag holds: the queue was stopped
    check(std::string(IgnoredText(IgnoredReason::NotFocused))=="not focused" && std::string(IgnoredText(IgnoredReason::NoMirror))=="no mirror" &&
          std::string(IgnoredText(IgnoredReason::MirrorPaused))=="mirror paused" && std::string(IgnoredText(IgnoredReason::WaitingForPicture))=="waiting for picture" &&
          std::string(IgnoredText(IgnoredReason::BluetoothNotReady))=="Bluetooth not ready" && *IgnoredText(IgnoredReason::Stopped)!='\0');
    for(const auto kind : {ControlKind::Down,ControlKind::Secondary,ControlKind::Key,ControlKind::Text,ControlKind::Home,
                           ControlKind::ScrollUp,ControlKind::ScrollDown,ControlKind::ScrollLeft,ControlKind::ScrollRight})check(LogsIgnored(kind));
    for(const auto kind : {ControlKind::Point,ControlKind::Up,ControlKind::Click})check(!LogsIgnored(kind));
    {IgnoredLog wheelNotes;                                                               // a flick of notches: one line a second
     check(wheelNotes.ShouldLog(ControlKind::ScrollDown,IgnoredReason::BluetoothNotReady,100));
     check(!wheelNotes.ShouldLog(ControlKind::ScrollDown,IgnoredReason::BluetoothNotReady,220) && !wheelNotes.ShouldLog(ControlKind::ScrollUp,IgnoredReason::BluetoothNotReady,1099));
     check(wheelNotes.ShouldLog(ControlKind::ScrollDown,IgnoredReason::BluetoothNotReady,1100));}
    IgnoredLog notes;
    const auto notFocused=IgnoredReason::NotFocused,noMirror=IgnoredReason::NoMirror;
    check(!notes.ShouldLog(ControlKind::Point,notFocused,100) && !notes.ShouldLog(ControlKind::Up,notFocused,100)); // moves and releases: never
    check(notes.ShouldLog(ControlKind::Down,notFocused,100) && notes.ShouldLog(ControlKind::Down,notFocused,101) && notes.ShouldLog(ControlKind::Down,notFocused,102)); // three presses, three lines
    check(notes.ShouldLog(ControlKind::Secondary,notFocused,103) && notes.ShouldLog(ControlKind::Home,notFocused,104));
    check(notes.ShouldLog(ControlKind::Key,notFocused,1000));                             // a held key: one line, then one a second
    check(!notes.ShouldLog(ControlKind::Key,notFocused,1033) && !notes.ShouldLog(ControlKind::Key,notFocused,1999));
    check(!notes.ShouldLog(ControlKind::Text,notFocused,1500));                           // typed text shares the key's line
    check(notes.ShouldLog(ControlKind::Down,notFocused,1600) && !notes.ShouldLog(ControlKind::Key,notFocused,1700)); // a press does not reset it
    check(notes.ShouldLog(ControlKind::Key,notFocused,2000));                             // a second after the last line
    check(notes.ShouldLog(ControlKind::Key,noMirror,2010));                               // another reason is news
    check(notes.ShouldLog(ControlKind::Key,notFocused,2020));                             // and so is going back to the first

    // The status bar gets a sentence about what to do; the raw text stays in the log.
    const auto plainOf=[](const char* raw){return PlainInputFailure(raw);};
    const std::vector<std::pair<std::string,std::string>> internal={
        {"Bind the intended phone first","no connected iPhone is selected"},
        {"Enable one action while watching the bound phone","control had already stopped"},
        {"Bound client lost report subscriptions; observe and bind again","Bluetooth dropped"},
        {"Notification timeout; outcome unknown, do not replay","did not confirm"},
        {"Notification failed; outcome unknown, do not replay","did not confirm"},
        {"Report exceeds notification size","Details are in the log"},                    // anything else: the general sentence
        {"Pointer coordinates are 0..32767","Details are in the log"},
        {"","Details are in the log"},
    };
    for(const auto& entry : internal){
        const auto shown=plainOf(entry.first.c_str());
        check(shown.find(entry.second)!=std::string::npos && shown!=entry.first && !shown.empty() && shown.back()=='.');
        // What the person reads never carries the backend's words, and never says anything was retried.
        for(const char* word : {"Bind","bind","subscriptions","outcome unknown","replay","retried","resent","sent again","exception"})check(shown.find(word)==std::string::npos);
        check(shown.size()<=120);                                                           // fits a status bar before it is cut
    }
    check(plainOf("Bound client lost report subscriptions; observe and bind again").find("may not have arrived")!=std::string::npos); // a partly sent action is not called unsent
    check(plainOf("Notification timeout; outcome unknown, do not replay").find("may not have arrived")!=std::string::npos);
    check(plainOf("Bind the intended phone first").find("was not sent")!=std::string::npos && plainOf("Enable one action while watching the bound phone").find("was not sent")!=std::string::npos);
    for(const char* sentence : {"The selected iPhone is asleep. Wake it, or choose the phone that is on screen.",
                                "Input was canceled before it was sent. Click the phone picture to try again.",
                                "No Bluetooth adapter found. Turn Bluetooth on in Windows, then click Pair Bluetooth."})
        check(PlainInputFailure(sentence)==sentence);                                      // already written for the status line
    check(PlainInputFailure(keys::RefusalMessage(0x416))==keys::RefusalMessage(0x416));

    // Backend status in the log: a battery read must not make a new line, a real change must.
    const auto backendStatus=[](int battery,int remaining,int reads,int writes,int subscriptions,int batteryReads,const char* diagnostics){
        return std::string("{\"backend\":\"native_cpp_winrt\",\"characteristics\":9,\"battery_level\":")+std::to_string(battery)+
            ",\"battery_source\":\"GetSystemPowerStatus\",\"battery_present\":true,\"discovery_active\":true,\"discovery_remaining_ms\":"+std::to_string(remaining)+
            ",\"publication_stop_failed\":false,\"keyboard_subscriptions\":"+std::to_string(subscriptions)+",\"read_callbacks\":"+std::to_string(reads)+
            ",\"write_callbacks\":"+std::to_string(writes)+",\"subscription_callbacks\":8,\"input_enabled\":false,\"bound\":\"0000000000000000\",\"candidates\":[],"
            "\"diagnostic_count\":0,\"diagnostics\":["+diagnostics+"],\"diagnostic_reads\":true,\"reads_by_characteristic\":{\"battery\":"+std::to_string(batteryReads)+
            ",\"info\":6,\"map\":6}}";
    };
    const auto stable=StableBackendStatus(backendStatus(80,90000,1223,9416,2,1211,""));
    check(stable==StableBackendStatus(backendStatus(79,88000,1224,9417,2,1212,"")));      // a battery read, a poll, a write: same line
    check(stable!=StableBackendStatus(backendStatus(80,90000,1223,9416,3,1211,"")));      // a subscription: a new line
    check(stable!=StableBackendStatus(backendStatus(80,90000,1223,9416,2,1211,"{\"stage\":\"release_mouse\",\"hresult\":\"0x80004005\"}"))); // a diagnostic too
    check(stable.find("reads_by_characteristic")==std::string::npos && stable.find("read_callbacks")==std::string::npos &&
          stable.find("write_callbacks")==std::string::npos && stable.find("battery_level")==std::string::npos &&
          stable.find("discovery_remaining_ms")==std::string::npos && stable.find("battery_present")==std::string::npos);
    check(stable.find("keyboard_subscriptions")!=std::string::npos && stable.find("subscription_callbacks")!=std::string::npos &&
          stable.find("diagnostics")!=std::string::npos && stable.find("\"bound\"")!=std::string::npos);
    check(stable.size()>2 && stable.front()=='{' && stable.back()=='}' && stable.find(",}")==std::string::npos && stable.find(",,")==std::string::npos); // still valid JSON text
    std::cout<<checks<<" control queue, coordinate, keyboard and phone selection checks passed\n";
}
