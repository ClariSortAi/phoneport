// Input for one batch, adapted from Claude Code's iosctl. No Bluetooth service is created
// here: PhonePort retains identity, queue and HID ownership.
//
// Two ways to deliver it:
//   background (default)  the window messages a mouse and keyboard produce are posted to the
//                         receiver's video window. The PC's pointer, keyboard and foreground
//                         window are not used, so the person at the PC keeps working.
//   foreground            real mouse and keyboard events while PhonePort is in front.
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Runtime.InteropServices;
using System.Threading;

sealed class Desktop : IDisposable {
    [StructLayout(LayoutKind.Sequential)] internal struct Rect { public int Left,Top,Right,Bottom; }
    [StructLayout(LayoutKind.Sequential)] internal struct Mouse { public int x,y;public uint data,flags,time;public IntPtr extra; }
    [StructLayout(LayoutKind.Sequential)] internal struct Keyboard { public ushort vk,scan;public uint flags,time;public IntPtr extra; }
    [StructLayout(LayoutKind.Explicit,Size=40)] internal struct Input {
        [FieldOffset(0)] public uint type;
        [FieldOffset(8)] public Mouse mouse;
        [FieldOffset(8)] public Keyboard keyboard;
    }
    [StructLayout(LayoutKind.Sequential)] struct GuiInfo { public uint size,flags; public IntPtr active,focus,capture,menu,move,caret;public Rect caretRect; }
    [StructLayout(LayoutKind.Sequential)] struct LastInput { public uint size,tick; }
    [DllImport("user32.dll")] static extern bool GetLastInputInfo(ref LastInput info);
    [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern IntPtr FindWindowEx(IntPtr parent,IntPtr after,string name,string title);
    [DllImport("user32.dll")] static extern bool GetClientRect(IntPtr window,out Rect rect);
    [DllImport("user32.dll")] static extern bool ClientToScreen(IntPtr window,ref Point point);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] static extern bool IsIconic(IntPtr window);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window,out uint pid);
    [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr window);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern IntPtr WindowFromPoint(Point point);
    [DllImport("user32.dll")] static extern IntPtr GetAncestor(IntPtr window,uint flags);
    [DllImport("user32.dll")] static extern bool GetCursorPos(out Point point);
    [DllImport("user32.dll")] static extern bool GetGUIThreadInfo(uint thread,ref GuiInfo info);
    [DllImport("user32.dll")] static extern int GetSystemMetrics(int index);
    [DllImport("user32.dll")] static extern short GetAsyncKeyState(int key);
    [DllImport("user32.dll",SetLastError=true)] static extern uint SendInput(uint count,Input[] inputs,int size);
    // The wide entry points, by name. Without CharSet the runtime binds PostMessageA, and Windows then
    // converts a posted character from the ANSI code page: every character above U+00FF (the euro sign,
    // curly quotes, dashes) reached PhonePort as a different character and the text was refused.
    [DllImport("user32.dll",CharSet=CharSet.Unicode,ExactSpelling=true,EntryPoint="PostMessageW",SetLastError=true)] static extern bool PostMessage(IntPtr window,uint message,IntPtr wParam,IntPtr lParam);
    [DllImport("user32.dll",CharSet=CharSet.Unicode,ExactSpelling=true,EntryPoint="SendMessageTimeoutW",SetLastError=true)] static extern IntPtr SendMessageTimeout(IntPtr window,uint message,IntPtr wParam,IntPtr lParam,uint flags,uint timeout,out IntPtr result);
    [DllImport("user32.dll")] static extern bool AttachThreadInput(uint from,uint to,bool attach);
    [DllImport("user32.dll")] static extern IntPtr SetFocus(IntPtr window);
    [DllImport("kernel32.dll")] static extern uint GetCurrentThreadId();
    internal const uint MoveFlag=1,LeftDown=2,LeftUp=4,RightDown=8,RightUp=16;
    const uint KeyUp=2,Unicode=4;
    const uint CharMessage=0x0102,KeyDownMessage=0x0100,KeyUpMessage=0x0101;
    // PhonePort 1.0.3 and later take Home and key shortcuts as this message on the video window
    // (WM_APP + 40; main.cpp). wParam 0 asks, and the receiver answers InputReply; an older one
    // answers 0. wParam 1 is Home; 2 is a key, lParam = HID usage | modifiers << 8;
    // 3 (from 1.0.4) is a Unicode codepoint submitted as ControlKind::Text (lParam 0 probes support).
    internal const uint InputMessage=0x8000+40;
    internal const long InputReply=0x50503031;
    bool? takesInput;
    bool? takesTextInput;
    readonly Process process;
    readonly long started;
    readonly IntPtr main,video,previous;
    readonly uint thread;
    readonly bool keepFocus,background;
    Rectangle rectangle;
    int width,height;
    uint heldMouse;
    Keyboard? heldKey;
    bool acquired;
    // Background only: the focus PhonePort had inside its own window before this batch, and
    // whether this batch changed it. The last posted pointer position is where a release goes.
    IntPtr priorFocus;
    bool armed;
    Point last;
    readonly Stopwatch heldClock=new Stopwatch();
    // Background only: runs from the moment this batch was let through.
    readonly Stopwatch batchClock=new Stopwatch();
    internal string RestoreWarning;
    internal bool Submitted { get; private set; }
    internal bool Holding { get { return heldMouse!=0; } }

    static IntPtr FindMainWindow(int pid) {
        IntPtr current=IntPtr.Zero;
        while((current=FindWindowEx(IntPtr.Zero,current,"AirWindowsMainWindow",null))!=IntPtr.Zero) {
            uint actual;GetWindowThreadProcessId(current,out actual);
            if(actual==pid)return current;
        }
        return IntPtr.Zero;
    }

    internal Desktop(int pid,bool keep,bool foreground) {
        process=Process.GetProcessById(pid);
        try {
            started=process.StartTime.ToFileTimeUtc();
            if(!Receiver.IsReceiverName(process.ProcessName)) throw new ArgumentException("PID is not a PhonePort receiver");
            main=FindMainWindow(pid);
            if(main==IntPtr.Zero)main=process.MainWindowHandle;
            if(main==IntPtr.Zero) throw new InvalidOperationException("Receiver window not found");
            video=FindWindowEx(main,IntPtr.Zero,"AirWindowsVideoWindow",null);
            uint actual;thread=GetWindowThreadProcessId(video,out actual);
            if(video==IntPtr.Zero || actual!=pid) throw new InvalidOperationException("Receiver video window not found");
            previous=GetForegroundWindow();keepFocus=keep;background=!foreground;
        } catch {
            process.Dispose();
            throw;
        }
    }
    // Foreground: where the picture area is on the desktop. Background: its own client area,
    // which stays the same wherever the window is and whatever covers it.
    Rectangle VideoRect() {
        if(process.HasExited || process.StartTime.ToFileTimeUtc()!=started) throw new InvalidOperationException("Receiver exited or changed");
        uint actual;GetWindowThreadProcessId(video,out actual);
        Rect r;
        if(background) {
            if(actual!=process.Id) throw new InvalidOperationException("Receiver window was replaced");
            // Windows gives no focus to a minimized or hidden window, and the receiver turns
            // phone control on only with it. Behind other windows is fine.
            if(IsIconic(main)) throw new InvalidOperationException("PhonePort is minimized; restore its window, which does not need to be in front");
            if(!IsWindowVisible(video)) throw new InvalidOperationException("PhonePort's window is hidden; show it, which does not need to be in front");
            if(!GetClientRect(video,out r) || r.Right<1 || r.Bottom<1) throw new InvalidOperationException("Invalid video rectangle");
            return new Rectangle(0,0,r.Right,r.Bottom);
        }
        if(actual!=process.Id || !IsWindowVisible(video) || IsIconic(main)) throw new InvalidOperationException("Receiver is hidden, minimized or replaced");
        Point origin=new Point(0,0);
        if(!GetClientRect(video,out r) || !ClientToScreen(video,ref origin) || r.Right<1 || r.Bottom<1) throw new InvalidOperationException("Invalid video rectangle");
        return new Rectangle(origin.X,origin.Y,r.Right,r.Bottom);
    }
    internal static Point Map(Rectangle rect,int w,int h,double x,double y) {
        if(w<1 || h<1 || rect.Width<1 || rect.Height<1 || Double.IsNaN(x) || Double.IsNaN(y) || x<0 || y<0 || x>=w || y>=h) throw new ArgumentException("Coordinates are outside the current phone image");
        double scale=Math.Min(rect.Width/(double)w,rect.Height/(double)h);
        double left=rect.Left+(rect.Width-w*scale)/2,top=rect.Top+(rect.Height-h*scale)/2;
        return new Point((int)Math.Floor(left+(x+.5)*scale),(int)Math.Floor(top+(y+.5)*scale));
    }
    // A client point as a mouse message carries it: x in the low word, y in the high word.
    internal static IntPtr Pack(Point point) { return new IntPtr(((point.Y&0xFFFF)<<16)|(point.X&0xFFFF)); }
    // The window message for one pointer event; 0 for a flag that has none.
    internal static uint MouseMessage(uint flags) {
        switch(flags) {
            case MoveFlag:return 0x0200;case LeftDown:return 0x0201;case LeftUp:return 0x0202;
            case RightDown:return 0x0204;case RightUp:return 0x0205;default:return 0;
        }
    }
    IntPtr ReceiverFocus() {
        var info=new GuiInfo{size=(uint)Marshal.SizeOf(typeof(GuiInfo))};
        if(!GetGUIThreadInfo(thread,ref info)) throw new InvalidOperationException("Could not read PhonePort's focus; no input was sent");
        return info.focus;
    }
    // Sets the focus inside PhonePort's own window. This is not the desktop's foreground
    // window, which stays where the person left it.
    void SetReceiverFocus(IntPtr target) {
        uint self=GetCurrentThreadId();
        if(!AttachThreadInput(self,thread,true))throw new InvalidOperationException("Could not reach the receiver's input queue; no press was sent");
        try { SetFocus(target); } finally { AttachThreadInput(self,thread,false); }
    }
    // A receiver older than 1.0.5 cannot say when the person last used its window. For it the
    // phone counts as the person's for a minute after any mouse or keyboard use of the PC, with
    // PhonePort in front.
    internal const int PersonHoldMs=60000;
    // Pure rule, covered by the self-test: PhonePort is the front window and the person used
    // it within the wait time. Background input sends no real input events, so the idle clock
    // measures only the person.
    internal static bool PersonHasPhone(bool phonePortInFront,long idleMs,int waitMs=PersonHoldMs) { return phonePortInFront && idleMs>=0 && idleMs<waitMs; }
    // From 1.0.5 PhonePort keeps both numbers itself: the wait its owner chose (Receiver > Agent
    // wait after my input) and the time since their last real mouse or keyboard input to its
    // window. InputMessage with wParam 4 asks; main.cpp has the layout of the answer.
    internal const long PersonReply=0x5050000000000000L;
    internal const long NoPersonInput=0xFFFFFFFFL;
    // False for an answer that is not one (an older receiver answers 0). idleMs is -1 when the
    // person has not used the window in this run.
    internal static bool ParsePerson(long reply,out long idleMs,out int waitMs) {
        idleMs=-1;waitMs=0;
        if((reply&unchecked((long)0xFFFF000000000000UL))!=PersonReply)return false;
        long idle=reply&0xFFFFFFFFL;
        idleMs=idle==NoPersonInput?-1:idle;
        waitMs=(int)Math.Min(3600L,(reply>>32)&0xFFFFL)*1000;
        return true;
    }
    // The person used the window after this batch began: they have taken the phone, whatever
    // the wait is set to. The same clock difference decides it on both sides of the start.
    internal static bool PersonTookPhone(long idleMs,long batchMs) { return idleMs>=0 && idleMs<batchMs; }
    bool AskPerson(out long idleMs,out int waitMs) {
        idleMs=-1;waitMs=0;
        IntPtr result;
        if(IntPtr.Size<8 || SendMessageTimeout(video,InputMessage,new IntPtr(4),IntPtr.Zero,0x22,1000,out result)==IntPtr.Zero) {
            int code=IntPtr.Size<8?0:Marshal.GetLastWin32Error();
            if(code!=0)throw new Win32Exception(code,"PhonePort did not answer; input stopped without replay");
            return false;
        }
        return ParsePerson(result.ToInt64(),out idleMs,out waitMs);
    }
    // From 1.0.5 InputMessage with wParam 5 asks for the licence state; it sends no input and
    // takes no focus. Works without a Desktop, so a status check opens no input session. Any
    // failure is logged to standard error and reads as unknown.
    internal static LicenseState AskLicense(int pid) {
        if(IntPtr.Size<8) { LicenseState.Log("this iosctl is a 32-bit process and cannot read PhonePort's licence answer");return LicenseState.Unknown; }
        IntPtr owner=FindMainWindow(pid);
        IntPtr window=owner==IntPtr.Zero?IntPtr.Zero:FindWindowEx(owner,IntPtr.Zero,"AirWindowsVideoWindow",null);
        uint actual=0;
        if(window!=IntPtr.Zero)GetWindowThreadProcessId(window,out actual);
        if(window==IntPtr.Zero || actual!=(uint)pid) { LicenseState.Log("licence not asked: no PhonePort video window for pid "+pid);return LicenseState.Unknown; }
        IntPtr result;
        if(SendMessageTimeout(window,InputMessage,new IntPtr(5),IntPtr.Zero,0x22,1000,out result)==IntPtr.Zero) {
            LicenseState.Log("licence query to pid "+pid+" failed or timed out (error "+Marshal.GetLastWin32Error()+")");
            return LicenseState.Unknown;
        }
        return LicenseState.Parse(result.ToInt64());
    }
    static long PersonIdleMs() {
        var info=new LastInput{size=(uint)Marshal.SizeOf(typeof(LastInput))};
        if(!GetLastInputInfo(ref info))throw new InvalidOperationException("Could not read when the mouse or keyboard was last used; input stopped without replay");
        // Signed 32-bit difference fails closed (0 ms idle) if the tick clock skews slightly ahead.
        int delta=unchecked(Environment.TickCount-(int)info.tick);
        return delta<0?0:delta;
    }
    // The person at the PC comes first. On 2026-11-20 a scripted tap and Home landed while
    // the owner was using the mirrored phone himself, six seconds after his last click.
    // Scripted input now stands back while PhonePort is the front window and the person is
    // using it, and while a mouse button is held on the PhonePort window. A batch that has
    // begun stops as soon as the person uses the window.
    void PersonCheck() {
        if((GetAsyncKeyState(1)&0x8000)!=0 || (GetAsyncKeyState(2)&0x8000)!=0) {
            Point cursor;
            if(!GetCursorPos(out cursor))throw new InvalidOperationException("A mouse button is pressed and the pointer could not be located; input stopped without replay");
            IntPtr under=WindowFromPoint(cursor);
            if(under!=IntPtr.Zero) {
                uint underPid;GetWindowThreadProcessId(under,out underPid);
                if(GetAncestor(under,2)==main || underPid==(uint)process.Id)
                    throw new InvalidOperationException("A mouse button is pressed on the PhonePort window: someone is using the phone. Input stopped without replay");
            }
        }
        long idleMs;int waitMs;
        if(!AskPerson(out idleMs,out waitMs)) {
            if(PersonHasPhone(GetForegroundWindow()==main,PersonIdleMs()))
                throw new InvalidOperationException("The PhonePort window is in front and the mouse or keyboard was used in the last minute: someone is using the phone. Input stopped without replay");
            return;
        }
        if(batchClock.IsRunning) {
            if(PersonTookPhone(idleMs,batchClock.ElapsedMilliseconds))
                throw new InvalidOperationException("The mouse or keyboard was used on the PhonePort window during this input: someone is using the phone. Input stopped without replay");
            return;
        }
        if(PersonHasPhone(GetForegroundWindow()==main,idleMs,waitMs))
            throw new InvalidOperationException(HeldMessage(idleMs,waitMs));
    }
    // At the end of a batch: whether the person used the window while it ran.
    bool PersonTookOver() {
        long idleMs;int waitMs;
        if(!AskPerson(out idleMs,out waitMs))return PersonHasPhone(GetForegroundWindow()==main,PersonIdleMs());
        return PersonTookPhone(idleMs,batchClock.ElapsedMilliseconds);
    }
    // Says when to come back, so an agent can wait and go on without asking its user.
    internal static string HeldMessage(long idleMs,int waitMs) {
        long left=Math.Max(1,(waitMs-idleMs+999)/1000);
        return "The PhonePort window is in front and was used "+(idleMs/1000)+" s ago: someone is using the phone. PhonePort is set to hold an agent back for "+(waitMs/1000)
            +" s after that (its menu: Receiver > Agent wait after my input). Free in about "+left+" s, or at once when another window is in front. Input stopped without replay";
    }
    // Background: turn phone control on in the receiver without taking the desktop's
    // foreground. The receiver arms control when its video window gets the focus message.
    void Arm() {
        IntPtr focus=ReceiverFocus();
        // PhonePort was left in front with control on and nobody is at the PC (PersonCheck
        // has passed): use it as it is and change nothing.
        if(focus==video && GetForegroundWindow()==main)return;
        // Focus left on the video window by an earlier run tells the receiver nothing new;
        // take it away first so the receiver sees a fresh focus message.
        priorFocus=focus==video?IntPtr.Zero:focus;
        armed=true;
        if(focus==video)SetReceiverFocus(IntPtr.Zero);
        SetReceiverFocus(video);
        var timer=Stopwatch.StartNew();
        while(ReceiverFocus()!=video) {
            if(timer.ElapsedMilliseconds>500)throw new InvalidOperationException("PhonePort did not turn phone control on; no input was sent");
            Thread.Sleep(10);
        }
    }
    internal void Prepare(PhoneFrame frame) {
        if(heldMouse==0) { rectangle=VideoRect();width=frame.Width;height=frame.Height; }
        else if(width!=frame.Width || height!=frame.Height) throw new InvalidOperationException("Phone rotated during held input");
        if(!acquired) {
            if(background) { PersonCheck();batchClock.Start();acquired=true;Arm(); }
            else {
                if((GetAsyncKeyState(1)&0x8000)!=0 || (GetAsyncKeyState(2)&0x8000)!=0)throw new InvalidOperationException("Release the mouse buttons before starting scripted input");
                acquired=true;
                if(GetForegroundWindow()!=main && !SetForegroundWindow(main)) throw new InvalidOperationException("Windows denied focus; click PhonePort and try a new action");
                var timer=Stopwatch.StartNew();while(GetForegroundWindow()!=main && timer.ElapsedMilliseconds<500)Thread.Sleep(10);
            }
        }
        Guard(false,false);
    }
    void Guard(bool requireFocus,bool checkModifiers) {
        if(background) {
            PersonCheck();
            if(VideoRect()!=rectangle) throw new InvalidOperationException("PhonePort's picture area changed size during input; observe again");
            if(heldMouse!=0 && heldClock.ElapsedMilliseconds>1500) throw new TimeoutException("Held input exceeded 1.5 seconds");
            // Moves and keys reach the phone only while control is on in the receiver.
            if(requireFocus && ReceiverFocus()!=video) throw new InvalidOperationException("Phone control was turned off in PhonePort during input; input stopped without replay");
            return;
        }
        if(GetForegroundWindow()!=main) throw new InvalidOperationException("Focus changed; input stopped without replay");
        if(VideoRect()!=rectangle) throw new InvalidOperationException("Window moved or resized during input; observe again");
        if(heldMouse!=0 && heldClock.ElapsedMilliseconds>1500) throw new TimeoutException("Held input exceeded 1.5 seconds");
        if(checkModifiers) {
            foreach(int key in new[]{16,17,18,91,92})if((GetAsyncKeyState(key)&0x8000)!=0)throw new InvalidOperationException("A modifier key is held; typing stopped");
        }
        if(requireFocus && ReceiverFocus()!=video) throw new InvalidOperationException("Click the intended phone text field before typing");
    }
    void Emit(Input input) {
        Submitted=true;
        if(SendInput(1,new[]{input},Marshal.SizeOf(typeof(Input)))!=1) throw new Win32Exception(Marshal.GetLastWin32Error(),"Windows did not accept input; outcome unknown, do not replay");
    }
    void Post(uint message,IntPtr wParam,IntPtr lParam) {
        Submitted=true;
        if(PostMessage(video,message,wParam,lParam))return;
        int code=Marshal.GetLastWin32Error();
        // 5: Windows blocks messages from a normal process to one running as administrator.
        throw new Win32Exception(code,code==5?"Windows refused to deliver input to PhonePort, which may be running as administrator; outcome unknown, do not replay"
            :"PhonePort did not accept input; outcome unknown, do not replay");
    }
    void Pointer(uint flags,double x,double y) {
        Guard(false,false);Point p=Map(rectangle,width,height,x,y);
        if(background) {
            last=p;
            // The button word says which button is down, as it does for a real mouse.
            int buttons=flags==LeftDown || (flags==MoveFlag && heldMouse==LeftUp)?1:flags==RightDown || (flags==MoveFlag && heldMouse==RightUp)?2:0;
            Post(MouseMessage(flags),new IntPtr(buttons),Pack(p));
            return;
        }
        if(WindowFromPoint(p)!=video) throw new InvalidOperationException("Another window covers the phone target");
        int left=GetSystemMetrics(76),top=GetSystemMetrics(77),w=GetSystemMetrics(78),h=GetSystemMetrics(79);
        if(w<2 || h<2 || p.X<left || p.Y<top || p.X>=left+w || p.Y>=top+h) throw new InvalidOperationException("Phone target lies outside the desktop");
        var input=new Input{type=0};
        input.mouse.x=(int)Math.Round((p.X-left)*65535.0/(w-1));input.mouse.y=(int)Math.Round((p.Y-top)*65535.0/(h-1));
        input.mouse.flags=flags|0x8000|0x4000;
        Emit(input);
    }
    internal void Move(double x,double y) { Guard(true,false);Pointer(MoveFlag,x,y); }
    // Moves the phone's pointer with no button so a static screen produces new
    // frames. The receiver forwards moves only while the video has focus.
    internal void Wake() {
        if(!background)SetReceiverFocus(video); // background: Prepare has already done it
        Guard(true,false);
        Pointer(MoveFlag,width/2.0,height/2.0);Thread.Sleep(60);
        Pointer(MoveFlag,width/2.0+16,height/2.0);
    }
    internal void Down(double x,double y,bool right=false) {
        if(heldMouse!=0)throw new InvalidOperationException("A mouse button is already held");
        Pointer(MoveFlag,x,y);Thread.Sleep(40);
        Pointer(right?RightDown:LeftDown,x,y);
        heldMouse=right?RightUp:LeftUp;heldClock.Restart();
    }
    internal void Up(double x,double y) {
        if(heldMouse==0)throw new InvalidOperationException("No mouse button is held");
        Pointer(MoveFlag,x,y);Release();
    }
    // This finally is shared by taps, drags and key events and is tested without
    // sending any desktop input. Release also runs if a press only partly fails,
    // without masking the primary exception.
    internal static void WithRelease(Action press,Action body,Action release) {
        Exception primary=null;
        try { press();body(); }
        catch(Exception e) { primary=e;throw; }
        finally {
            try { release(); }
            catch { if(primary==null)throw; }
        }
    }
    internal void Tap(double x,double y,bool right=false) {
        WithRelease(()=>Down(x,y,right),()=>Thread.Sleep(80),Release);
    }
    // From 1.1.0 the receiver turns WM_MOUSEWHEEL and WM_MOUSEHWHEEL on its video window into
    // HID wheel ticks and AC pan ticks (main.cpp), which scroll a list on the iPhone with Perform
    // Touch Gestures on or off (seen on iOS 26; on iOS 27.2.1 seen with it off); a drag scrolls
    // only when it is on. InputMessage with
    // wParam 6 asks, with no input in it: such a receiver answers WheelReply, an older one 0.
    internal const long WheelReply=0x50503057;
    internal const uint WheelMessage=0x020A,HorizontalWheelMessage=0x020E;
    internal const int Notch=120;
    internal const int NotchGapMs=120;
    bool? takesWheel;
    bool TakesWheel() {
        if(takesWheel.HasValue)return takesWheel.Value;
        IntPtr result;
        if(SendMessageTimeout(video,InputMessage,new IntPtr(6),IntPtr.Zero,0x22,1000,out result)==IntPtr.Zero) {
            int code=Marshal.GetLastWin32Error();
            if(code!=0)throw new Win32Exception(code,"PhonePort did not answer; no input was sent");
            takesWheel=false;
        } else takesWheel=result.ToInt64()==WheelReply;
        return takesWheel.Value;
    }
    // Pure rule, covered by the self-test: wheel notches only for the plain form (a flick with
    // four arguments, or page), background input, a straight flick and a receiver that takes
    // them. capable is asked last, so the receiver is not asked in any other case.
    internal static bool UseWheel(bool plainForm,bool background,bool straight,Func<bool> capable) {
        return plainForm && background && straight && capable();
    }
    // Pure arithmetic, covered by the self-test. A mostly vertical flick (|dy| >= 2|dx|) is
    // vertical notches, one per 6.5% of the picture's height, 1 to 12; a finger moving up
    // scrolls down (negative delta). A mostly horizontal one (|dx| >= 2|dy|) is one horizontal
    // notch; a finger moving left scrolls right (positive delta). False for anything else and
    // for a flick with no length: those go as the drag.
    internal static bool WheelPlan(double x1,double y1,double x2,double y2,int height,out uint message,out int delta,out int notches) {
        message=0;delta=0;notches=0;
        double dx=x2-x1,dy=y2-y1;
        if(height<1 || (dx==0 && dy==0))return false;
        if(Math.Abs(dy)>=2*Math.Abs(dx)) {
            message=WheelMessage;
            notches=(int)Math.Max(1,Math.Min(12,Math.Round(Math.Abs(dy)/(height*.065),MidpointRounding.AwayFromZero)));
            delta=dy<0?-Notch:Notch;
            return true;
        }
        if(Math.Abs(dx)>=2*Math.Abs(dy)) {
            message=HorizontalWheelMessage;notches=1;
            delta=dx<0?Notch:-Notch;
            return true;
        }
        return false;
    }
    // page right shows the Home Screen page to the right, as a finger moving left does.
    internal static int PageDelta(bool right) { return right?Notch:-Notch; }
    // Pure, covered by the self-test: what Flick (page false) and Page (page true) post, in phone
    // pixels. A page is one horizontal notch at 50% width, 78% height; a flick is WheelPlan at its
    // START point. False when a flick is not straight: then it goes as the drag.
    internal static bool WheelPost(bool page,bool right,double x1,double y1,double x2,double y2,int width,int height,
        out uint message,out int delta,out int notches,out double x,out double y) {
        if(page) { message=HorizontalWheelMessage;delta=PageDelta(right);notches=1;x=width*.5;y=height*.78;return true; }
        x=x1;y=y1;
        return WheelPlan(x1,y1,x2,y2,height,out message,out delta,out notches);
    }
    // How long to wait for the receiver to finish posted notches: its slow-link budget
    // (control_queue.h NotchMs and kScrollSettleMs: a vertical notch up to 760 ms, a horizontal
    // one, always alone, up to 1260 ms, one settle up to 800 ms) plus 2 s.
    internal static int WheelIdleMs(int notches) { return 3300+notches*800; }
    // The signed delta in the high word, as Windows puts it in a wheel message's wParam.
    internal static IntPtr WheelParam(int delta) { return new IntPtr(((long)(delta&0xFFFF))<<16); }
    // One notch per message, NotchGapMs apart, at a phone point given in SCREEN coordinates as
    // a real wheel message carries it. A person at the PC still stops the rest.
    void Wheel(uint message,int delta,int notches,double x,double y) {
        for(int i=0;i<notches;i++) {
            if(i>0)Thread.Sleep(NotchGapMs);
            Guard(true,false);
            Point screen=Map(rectangle,width,height,x,y);
            if(!ClientToScreen(video,ref screen))
                throw new InvalidOperationException("Could not place the scroll point on the screen; "+(i==0?"no input was sent":"input stopped without replay"));
            Post(message,WheelParam(delta),Pack(screen));
        }
    }
    // A flick: wheel notches at the start point when UseWheel allows it, else the fast drag it
    // always was. Returns the notch count, 0 when it went as the drag.
    internal int Flick(double x1,double y1,double x2,double y2,bool plainForm,int duration,int dwell) {
        uint message;int delta,notches;double x,y;
        bool straight=WheelPost(false,false,x1,y1,x2,y2,width,height,out message,out delta,out notches,out x,out y);
        if(!UseWheel(plainForm,background,straight,TakesWheel)) { Swipe(x1,y1,x2,y2,duration,dwell,true);return 0; }
        Map(rectangle,width,height,x2,y2); // the end point must be on the picture, as for a drag
        Wheel(message,delta,notches,x,y);
        return notches;
    }
    // page left|right: one horizontal notch at 50% width, 78% height when the receiver takes
    // it, else the drag it always was. Returns the notch count, 0 when it went as the drag.
    internal int Page(bool right,int dwell) {
        if(!UseWheel(true,background,true,TakesWheel)) {
            Swipe(width*(right?.88:.12),height*.78,width*(right?.12:.88),height*.78,180,dwell,true);
            return 0;
        }
        uint message;int delta,notches;double x,y;
        WheelPost(true,right,0,0,0,0,width,height,out message,out delta,out notches,out x,out y);
        Wheel(message,delta,notches,x,y);
        return notches;
    }
    internal void Swipe(double x1,double y1,double x2,double y2,int duration,int dwell,bool linear) {
        // Validate the destination before the first press.
        Map(rectangle,width,height,x2,y2);
        WithRelease(()=>Down(x1,y1),()=>{
            Thread.Sleep(dwell);int steps=Math.Max(6,duration/35);
            for(int i=1;i<=steps;i++) {
                double t=i/(double)steps,e=linear?t:Math.Sin(t*Math.PI/2);
                Pointer(MoveFlag,x1+(x2-x1)*e,y1+(y2-y1)*e);Thread.Sleep(Math.Max(1,duration/steps));
            }
        },Release);
    }
    void Key(ushort vk,ushort scan,uint flags) {
        Guard(true,!background);
        if(background) {
            // A character goes as the message a pressed key ends up as. Enter, Tab, Backspace
            // and the arrows go as key down and up, which the receiver maps itself.
            if((flags&Unicode)!=0 || vk==32) { Post(CharMessage,new IntPtr((flags&Unicode)!=0?scan:(ushort)32),new IntPtr(1));return; }
            WithRelease(()=>Post(KeyDownMessage,new IntPtr(vk),new IntPtr(1)),()=>Thread.Sleep(12),()=>Post(KeyUpMessage,new IntPtr(vk),new IntPtr(0xC0000001L)));
            return;
        }
        var key=new Keyboard{vk=vk,scan=scan,flags=flags};
        WithRelease(()=>{heldKey=key;Emit(new Input{type=1,keyboard=key});},()=>Thread.Sleep(12),ReleaseKey);
    }
    bool TakesTextInput() {
        if(takesTextInput.HasValue)return takesTextInput.Value;
        IntPtr result;
        if(SendMessageTimeout(video,InputMessage,new IntPtr(3),IntPtr.Zero,0x22,1000,out result)==IntPtr.Zero) {
            int code=Marshal.GetLastWin32Error();
            if(code!=0)throw new Win32Exception(code,"PhonePort did not answer; no input was sent");
            takesTextInput=false;
        } else takesTextInput=result.ToInt64()==InputReply;
        return takesTextInput.Value;
    }
    internal void Type(string text) {
        bool textCtrl=background && TakesTextInput();
        foreach(char ch in text) {
            if(ch=='\n' || ch=='\t') {
                if(textCtrl) { Guard(true,false);Post(InputMessage,new IntPtr(3),new IntPtr((int)ch)); }
                else Key(ch=='\n'?(ushort)13:(ushort)9,0,0);
            } else Key(0,ch,Unicode);
            Thread.Sleep(30);
        }
    }
    internal void Press(ushort vk) { Key(vk,0,0); }
    internal void PressOrShortcut(PhoneKeys.Press press) {
        if(press.Vk!=0 && (!background || !TakesInput())) { Press(press.Vk);return; }
        Shortcut(press.Usage,press.Modifiers);
    }
    // Whether this receiver takes InputMessage. Asked once, with no input in it.
    bool TakesInput() {
        if(takesInput.HasValue)return takesInput.Value;
        IntPtr result;
        // 0x22: SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT.
        if(SendMessageTimeout(video,InputMessage,IntPtr.Zero,IntPtr.Zero,0x22,1000,out result)==IntPtr.Zero) {
            int code=Marshal.GetLastWin32Error();
            if(code!=0)throw new Win32Exception(code,"PhonePort did not answer; no input was sent");
            takesInput=false;
        } else takesInput=result.ToInt64()==InputReply;
        return takesInput.Value;
    }
    // A key with modifiers, or a key only PhonePort 1.0.3 names (escape, delete, page up and down).
    internal void Shortcut(byte usage,byte modifiers) {
        Guard(true,false);
        if(!TakesInput())throw new InvalidOperationException("This PhonePort is older than 1.0.3 and takes no key shortcuts or escape, delete, pageup and pagedown from iosctl; nothing was sent. Update PhonePort.");
        Post(InputMessage,new IntPtr(2),new IntPtr(usage|(modifiers<<8)));
    }
    // Home: Command+H in PhonePort 1.0.3 and later, which needs no setup on the iPhone. An older
    // receiver gets the right-button press it always had, which goes Home only after Button 2
    // is mapped to Home. True when Command+H went.
    internal bool Home(double x,double y) {
        if(!background && ReceiverFocus()!=video)SetReceiverFocus(video); // background: Prepare has already done it
        if(!TakesInput()) { Tap(x,y,true);return false; }
        Guard(true,false);
        Post(InputMessage,new IntPtr(1),IntPtr.Zero);
        return true;
    }
    void ReleaseKey() {
        if(!heldKey.HasValue)return;
        var key=heldKey.Value;key.flags|=KeyUp;Emit(new Input{type=1,keyboard=key});heldKey=null;
    }
    internal void Release() {
        if(heldMouse==0)return;
        if(background)Post(MouseMessage(heldMouse),IntPtr.Zero,Pack(last));
        else { var input=new Input{type=0};input.mouse.flags=heldMouse;Emit(input); }
        heldMouse=0;heldClock.Reset();
    }
    public void Dispose() {
        try { Release();ReleaseKey(); }
        catch(Exception e) { RestoreWarning="Button/key release was not confirmed: "+e.Message; }
        if(background) {
            // Put PhonePort's own focus back where it was, which turns phone control off
            // again. Not if the person has taken the phone meanwhile: the focus is theirs.
            try { if(armed && ReceiverFocus()==video && !PersonTookOver())SetReceiverFocus(priorFocus); }
            catch(Exception e) { RestoreWarning=(RestoreWarning==null?"":RestoreWarning+" ")+"Input finished; phone control stayed on in PhonePort: "+e.Message; }
        }
        else if(acquired && !keepFocus && previous!=IntPtr.Zero && previous!=main && GetForegroundWindow()==main) {
            if(!SetForegroundWindow(previous))RestoreWarning="Input finished; Windows refused to restore the previous foreground window. Click it to return.";
        }
        process.Dispose();
    }
}

// PhonePort's licence state as the receiver reports it (main.cpp, wParam 5), told to an agent
// as plain facts. The answer: 0x5050304C in the high 32 bits, bits 17 to 31 reserved (ignored),
// bit 16 set when this copy cannot offer Buy (it runs as administrator), the kind in bits 8 to
// 15 and the trial's days left in bits 0 to 7 (255: unknown).
sealed class LicenseState {
    internal const long Tag=0x5050304CL;
    // Kinds 1 to 4 follow store_license::Kind; 0 is a packaged run still waiting for the Store.
    internal const int Pending=0,NotStore=1,Full=2,Trial=3,Inactive=4;
    internal const int DaysUnknown=255;
    internal const long NoBuyBit=1L<<16;
    internal static readonly LicenseState Unknown=new LicenseState("unknown",-1,true);
    // full, trial, trial_ended, no_store_licence or unknown.
    internal readonly string Name;
    // Trial only: whole days left, 0 to 254; -1 when unknown or not a trial.
    internal readonly int DaysLeft;
    // False when PhonePort runs as administrator: it then hides its Buy item, because the
    // Microsoft Store does not sell to an app running as administrator. A receiver that never
    // sets bit 16 reads as true.
    internal readonly bool CanBuy;
    LicenseState(string name,int days,bool canBuy) { Name=name;DaysLeft=days;CanBuy=canBuy; }
    internal bool Ended { get { return Name=="trial_ended"; } }

    internal const string BuyWhere="To buy, open PhonePort's Menu, Help, Buy PhonePort.";
    // The receiver's own words for this state are on its unlock panel (main.cpp, LayoutUnlock).
    internal const string BuyAsAdministrator="PhonePort is running as administrator, so its Buy item is hidden: the Microsoft Store does not sell to an app running as administrator. "+
        "To buy, start PhonePort without administrator rights, then open Menu, Help, Buy PhonePort.";
    internal string BuyLine() { return CanBuy?BuyWhere:BuyAsAdministrator; }
    // Replaces the setup advice once the trial has ended (main.cpp: a locked receiver keeps
    // AirPlay and Bluetooth off until PhonePort is bought).
    internal string EndedNext() { return "The free trial or subscription has ended. Mirroring and phone control are off until access resumes. "+BuyLine(); }

    // Set by the self-test, which asks a process that has no PhonePort window on purpose.
    internal static bool Quiet;
    internal static void Log(string message) { if(!Quiet)Console.Error.WriteLine("iosctl: "+message); }

    // An answer without the tag (an older receiver answers 0) is unknown, with nothing else said.
    internal static LicenseState Parse(long reply) {
        if(((ulong)reply>>32)!=(ulong)Tag)return Unknown;
        int kind=(int)((reply>>8)&0xFF),days=(int)(reply&0xFF);
        bool canBuy=(reply&NoBuyBit)==0;
        switch(kind) {
            case NotStore:return new LicenseState("no_store_licence",-1,canBuy);
            case Full:return new LicenseState("full",-1,canBuy);
            case Trial:return new LicenseState("trial",days==DaysUnknown?-1:days,canBuy);
            case Inactive:return new LicenseState("trial_ended",-1,canBuy);
            default:return Unknown; // Pending, or a kind this iosctl does not know
        }
    }
    // The one fact line for a running trial whose days are known; null otherwise.
    internal string Note() {
        if(Name!="trial" || DaysLeft<0)return null;
        string left=DaysLeft==0?"Less than 24 hours remain in the free trial.":"Free trial: "+DaysLeft+(DaysLeft==1?" day left.":" days left.");
        return left+" "+BuyLine();
    }
    // Adds license, and for a trial with known days trial_days_left and license_note.
    internal void AddTo(IDictionary<string,object> report) {
        report["license"]=Name;
        string note=Note();
        if(note!=null) { report["trial_days_left"]=DaysLeft;report["license_note"]=note; }
    }
    // Licence facts for any status result. Once the trial has ended, the next step is that,
    // not setup advice: mirroring and control stay off until PhonePort is bought.
    internal Dictionary<string,object> Apply(Dictionary<string,object> report) {
        AddTo(report);
        if(Ended)report["next"]=EndedNext();
        return report;
    }
}
